#include "idf_config.h"
#include "idf_iccid.h"

#include <algorithm>
#include <cstring>
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <regex.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <vector>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "idf_log.h"
#include "idf_util.h"
#include "nvs.h"
#include "nvs_flash.h"

#if IDF_HAS_WIFI_CONFIG_H
#include "wifi_config.h"
#else
#define WIFI_SSID ""
#define WIFI_PASS ""
#endif

static const char* TAG = "idf_config";
static IdfConfig s_config;
static SemaphoreHandle_t s_config_mutex = nullptr;
static SemaphoreHandle_t s_persist_mutex = nullptr;

static esp_err_t save_config_to_nvs(const IdfConfig& c);
static esp_err_t commit_config_update(IdfConfig& next, const IdfConfig& base);

static esp_err_t ensure_config_mutex()
{
    if (!s_config_mutex) {
        s_config_mutex = xSemaphoreCreateMutex();
        if (!s_config_mutex) return ESP_ERR_NO_MEM;
    }
    if (!s_persist_mutex) {
        s_persist_mutex = xSemaphoreCreateMutex();
        if (!s_persist_mutex) return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

static IdfConfig config_snapshot()
{
    if (ensure_config_mutex() != ESP_OK) return IdfConfig();
    xSemaphoreTake(s_config_mutex, portMAX_DELAY);
    IdfConfig copy = s_config;
    xSemaphoreGive(s_config_mutex);
    return copy;
}

static esp_err_t replace_config(const IdfConfig& next)
{
    esp_err_t err = ensure_config_mutex();
    if (err != ESP_OK) return err;
    xSemaphoreTake(s_config_mutex, portMAX_DELAY);
    s_config = next;
    xSemaphoreGive(s_config_mutex);
    return ESP_OK;
}

static std::string channel_default_name(int idx)
{
    char buf[20];
    snprintf(buf, sizeof(buf), "通道%d", idx + 1);
    return std::string(buf);
}

static bool is_blank(const std::string& value)
{
    return value.find_first_not_of(" \t\r\n") == std::string::npos;
}

static void limit_utf8_bytes(std::string& value, size_t max_len)
{
    if (value.size() <= max_len) return;
    size_t end = max_len;
    while (end > 0 && (static_cast<unsigned char>(value[end]) & 0xC0) == 0x80) --end;
    value.resize(end);
}

static std::string read_str(nvs_handle_t nvs, const char* key, const char* fallback, size_t max_len = 1024)
{
    size_t len = 0;
    esp_err_t err = nvs_get_str(nvs, key, nullptr, &len);
    if (err == ESP_ERR_NVS_NOT_FOUND) return fallback ? std::string(fallback) : std::string();
    if (err != ESP_OK || len == 0) {
        if (err != ESP_OK) ESP_LOGW(TAG, "读取 NVS 字符串 %s 失败: %s", key, esp_err_to_name(err));
        return fallback ? std::string(fallback) : std::string();
    }
    std::string value(len, '\0');
    err = nvs_get_str(nvs, key, value.data(), &len);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "读取 NVS 字符串 %s 内容失败: %s", key, esp_err_to_name(err));
        return fallback ? std::string(fallback) : std::string();
    }
    if (!value.empty() && value.back() == '\0') value.pop_back();
    if (value.size() > max_len) {
        // 截断保留历史超长文本配置，避免整项被静默清空
        limit_utf8_bytes(value, max_len);
        ESP_LOGE(TAG, "NVS 字符串 %s 超长，已截断保留前 %u 字节", key, static_cast<unsigned>(value.size()));
        idf_logf("配置项 %s 超长，已截断保留(建议在网页里检查该项)", key);
    }
    return value;
}

static int32_t read_i32(nvs_handle_t nvs, const char* key, int32_t fallback)
{
    int32_t value = fallback;
    esp_err_t err = nvs_get_i32(nvs, key, &value);
    return err == ESP_OK ? value : fallback;
}

static uint32_t read_u32(nvs_handle_t nvs, const char* key, uint32_t fallback)
{
    uint32_t value = fallback;
    esp_err_t err = nvs_get_u32(nvs, key, &value);
    return err == ESP_OK ? value : fallback;
}

static uint8_t read_u8(nvs_handle_t nvs, const char* key, uint8_t fallback)
{
    uint8_t value = fallback;
    esp_err_t err = nvs_get_u8(nvs, key, &value);
    return err == ESP_OK ? value : fallback;
}

static bool read_bool(nvs_handle_t nvs, const char* key, bool fallback)
{
    return read_u8(nvs, key, fallback ? 1 : 0) != 0;
}

static esp_err_t write_str(nvs_handle_t nvs, const char* key, const std::string& value)
{
    return nvs_set_str(nvs, key, value.c_str());
}

static int clamp_int(int value, int lo, int hi)
{
    return value < lo ? lo : (value > hi ? hi : value);
}

// 凭据主键必须完整读取；通用字符串读取的截断策略不能用于 ICCID。
static std::string read_iccid(nvs_handle_t nvs, const char* key)
{
    size_t len = 0;
    if (nvs_get_str(nvs, key, nullptr, &len) != ESP_OK || len < 19 || len > 23) return {};
    std::string value(len, '\0');
    if (nvs_get_str(nvs, key, value.data(), &len) != ESP_OK ||
        len != value.size() || value.back() != '\0') return {};
    value.pop_back();
    return idf_normalize_iccid(value);
}

static bool digits_only(const std::string& value, size_t min_len, size_t max_len)
{
    if (value.size() < min_len || value.size() > max_len) return false;
    return std::all_of(value.begin(), value.end(), [](unsigned char ch) { return isdigit(ch); });
}

// SIM PIN/PUK 严格完整读取：绝不截断异常超长值，防止误把截断后的前缀送去解锁消耗次数
static std::string read_sim_secret(nvs_handle_t nvs, const char* key, size_t min_len, size_t max_len)
{
    size_t len = 0;
    if (nvs_get_str(nvs, key, nullptr, &len) != ESP_OK) return {};
    if (len <= min_len || len > max_len + 1) return {};
    std::string value(len, '\0');
    if (nvs_get_str(nvs, key, value.data(), &len) != ESP_OK ||
        len != value.size() || value.back() != '\0') return {};
    value.pop_back();
    return digits_only(value, min_len, max_len) ? value : std::string();
}

static void sanitize_sim_credentials(IdfConfig& c)
{
    int w = 0;
    for (int i = 0; i < IDF_MAX_SIM_CREDENTIALS; ++i) {
        IdfSimCredential item = c.simCredentials[i];
        item.iccid = idf_normalize_iccid(item.iccid);
        if (item.iccid.empty()) continue;
        if (!item.pin.empty() && !digits_only(item.pin, 4, 8)) item.pin.clear();
        if (!item.puk.empty() && !digits_only(item.puk, 8, 8)) item.puk.clear();
        item.pinMaxAttempts = static_cast<uint8_t>(clamp_int(item.pinMaxAttempts, 1, 2));
        item.pukMaxAttempts = static_cast<uint8_t>(clamp_int(item.pukMaxAttempts, 1, 5));
        item.pinFailedAttempts = std::min(item.pinFailedAttempts, item.pinMaxAttempts);
        item.pukFailedAttempts = std::min(item.pukFailedAttempts, item.pukMaxAttempts);
        bool duplicate = false;
        for (int j = 0; j < w; ++j) duplicate = duplicate || c.simCredentials[j].iccid == item.iccid;
        if (!duplicate) c.simCredentials[w++] = std::move(item);
    }
    for (; w < IDF_MAX_SIM_CREDENTIALS; ++w) c.simCredentials[w] = IdfSimCredential();
}

static constexpr bool wifi_tx_power_valid(uint8_t power)
{
    return power == 8 || power == 20 || power == 28 || power == 34 || power == 44 ||
           power == 52 || power == 56 || power == 60 || power == 66 || power == 72 || power == 80;
}
static_assert(wifi_tx_power_valid(34) && wifi_tx_power_valid(80) && !wifi_tx_power_valid(40),
              "WiFi 功率档位必须与 ESP-IDF 映射表一致");

// mDNS 主机名规范化：只保留 DNS 标签合法字符(小写字母/数字/连字符)，大写转小写；
// 容忍用户误填 http:// 前缀或 .local 后缀，自动剥离；结果为空回退默认 "sms"
static void sanitize_mdns_host(std::string& host)
{
    std::string src = idf_util_trim_copy(host);
    if (src.rfind("http://", 0) == 0) src = src.substr(7);
    else if (src.rfind("https://", 0) == 0) src = src.substr(8);
    size_t dot = src.find('.');
    if (dot != std::string::npos) src = src.substr(0, dot);
    std::string out;
    for (char ch : src) {
        if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
        bool ok = (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '-';
        if (ok) out += ch;
        if (out.size() >= 32) break;  // DNS 标签上限 63，收紧到 32 足够且省应答缓冲
    }
    while (!out.empty() && out.front() == '-') out.erase(out.begin());
    while (!out.empty() && out.back() == '-') out.pop_back();
    host = out.empty() ? "sms" : out;
}

static void normalize_config(IdfConfig& c)
{
    // 历史 WiFi 列表：按 802.11 上限截断、去掉空槽/同名重复并前移，保持槽位连续
    {
        int w = 0;
        for (int i = 0; i < IDF_MAX_WIFI_NETWORKS; ++i) {
            limit_utf8_bytes(c.wifiNetworks[i].ssid, 32);
            limit_utf8_bytes(c.wifiNetworks[i].pass, 64);
            if (is_blank(c.wifiNetworks[i].ssid)) continue;
            bool dup = false;
            for (int j = 0; j < w; ++j) {
                if (c.wifiNetworks[j].ssid == c.wifiNetworks[i].ssid) { dup = true; break; }
            }
            if (dup) continue;
            if (w != i) c.wifiNetworks[w] = c.wifiNetworks[i];
            ++w;
        }
        for (; w < IDF_MAX_WIFI_NETWORKS; ++w) c.wifiNetworks[w] = IdfWifiNetwork();
    }
    if (!wifi_tx_power_valid(c.wifiTxPowerQuarterDbm)) c.wifiTxPowerQuarterDbm = 34;
    limit_utf8_bytes(c.smtpServer, 128);
    c.smtpPort = (c.smtpPort > 0 && c.smtpPort <= 65535) ? c.smtpPort : 465;
    limit_utf8_bytes(c.smtpUser, 128);
    limit_utf8_bytes(c.smtpPass, 256);
    limit_utf8_bytes(c.smtpSendTo, 256);
    limit_utf8_bytes(c.adminPhone, 64);
    limit_utf8_bytes(c.webUser, 64);
    limit_utf8_bytes(c.webPass, 128);
    if (is_blank(c.webUser)) c.webUser = IDF_DEFAULT_WEB_USER;
    if (is_blank(c.webPass)) c.webPass = IDF_DEFAULT_WEB_PASS;
    limit_utf8_bytes(c.numberBlackList, 1024);
    limit_utf8_bytes(c.forwardRules, 2048);

    c.kaIntervalDays = clamp_int(c.kaIntervalDays, 1, 3650);
    if (c.kaAction > 3) c.kaAction = 1;
    limit_utf8_bytes(c.kaTarget, 64);
    limit_utf8_bytes(c.kaUrl, 256);
    if (c.kaUrl.empty()) c.kaUrl = IDF_KEEPALIVE_DEFAULT_URL;
    limit_utf8_bytes(c.kaProfile, 64);

    c.tzOffsetMin = clamp_int(c.tzOffsetMin, -720, 840);
    limit_utf8_bytes(c.ntpServer, 128);
    sanitize_mdns_host(c.mdnsHost);
    c.rebootHour = clamp_int(c.rebootHour, 0, 23);
    c.hbHour = clamp_int(c.hbHour, 0, 23);
    c.smsHealthHour = clamp_int(c.smsHealthHour, 0, 23);

    limit_utf8_bytes(c.apn, 96);
    limit_utf8_bytes(c.operatorPlmn, 16);
    limit_utf8_bytes(c.phoneNumber, 64);

    sanitize_sim_credentials(c);

    for (int i = 0; i < IDF_MAX_PUSH_CHANNELS; ++i) {
        IdfPushChannel& ch = c.pushChannels[i];
        ch.type = (ch.type >= 1 && ch.type <= 10) ? ch.type : 1;
        limit_utf8_bytes(ch.name, 64);
        if (ch.name.empty()) ch.name = channel_default_name(i);
        limit_utf8_bytes(ch.url, 512);
        limit_utf8_bytes(ch.key1, 256);
        limit_utf8_bytes(ch.key2, 512);
        limit_utf8_bytes(ch.customBody, 1024);
    }

    for (int i = 0; i < IDF_MAX_SCHED_TASKS; ++i) {
        IdfSchedTask& t = c.schedTasks[i];
        limit_utf8_bytes(t.name, 32);
        limit_utf8_bytes(t.profile, 64);
        t.intervalDays = clamp_int(t.intervalDays, 1, 3650);
        if (t.action > 3) t.action = 0;
        limit_utf8_bytes(t.target, 128);
        limit_utf8_bytes(t.payload, 128);
        t.startMinute = clamp_int(t.startMinute, -1, 1439);
        t.replyTimeoutSec = clamp_int(t.replyTimeoutSec, 5, 3600);
        limit_utf8_bytes(t.replySender, 128);
        limit_utf8_bytes(t.replyBody, 128);
    }
}

static bool looks_like_url(const std::string& value)
{
    return value.rfind("http://", 0) == 0 || value.rfind("https://", 0) == 0;
}

static std::string cfg_escape(const std::string& value)
{
    std::string out;
    out.reserve(value.size() + 8);
    for (char ch : value) {
        if (ch == '\\') out += "\\\\";
        else if (ch == '\n') out += "\\n";
        else if (ch == '\r') out += "\\r";
        else out += ch;
    }
    return out;
}

static std::string cfg_unescape(const std::string& value)
{
    std::string out;
    out.reserve(value.size());
    for (size_t i = 0; i < value.size(); ++i) {
        char ch = value[i];
        if (ch == '\\' && i + 1 < value.size()) {
            char next = value[i + 1];
            if (next == 'n') { out += '\n'; ++i; }
            else if (next == 'r') { out += '\r'; ++i; }
            else if (next == '\\') { out += '\\'; ++i; }
            else out += ch;
        } else {
            out += ch;
        }
    }
    return out;
}

static bool bool_from_text(const std::string& value)
{
    return value == "1" || value == "true" || value == "on" || value == "yes";
}

static bool parse_int_strict(const std::string& value, int& out)
{
    const char* start = value.c_str();
    while (isspace(static_cast<unsigned char>(*start))) ++start;
    if (*start == '\0') return false;
    errno = 0;
    char* end = nullptr;
    long parsed = strtol(start, &end, 10);
    if (end == start || errno == ERANGE || parsed < INT_MIN || parsed > INT_MAX) return false;
    while (isspace(static_cast<unsigned char>(*end))) ++end;
    if (*end != '\0') return false;
    out = static_cast<int>(parsed);
    return true;
}

static bool parse_u32_strict(const std::string& value, uint32_t& out)
{
    const char* p = value.c_str();
    while (isspace(static_cast<unsigned char>(*p))) ++p;
    if (!isdigit(static_cast<unsigned char>(*p))) return false;
    uint64_t parsed = 0;
    while (isdigit(static_cast<unsigned char>(*p))) {
        parsed = parsed * 10ULL + static_cast<unsigned>(*p - '0');
        if (parsed > 0xffffffffULL) return false;
        ++p;
    }
    while (isspace(static_cast<unsigned char>(*p))) ++p;
    if (*p != '\0') return false;
    out = static_cast<uint32_t>(parsed);
    return true;
}

static bool import_int_field(int& target, const std::string& value)
{
    int parsed = 0;
    if (!parse_int_strict(value, parsed)) return false;
    target = parsed;
    return true;
}

static bool import_u8_field(uint8_t& target, const std::string& value)
{
    int parsed = 0;
    if (!parse_int_strict(value, parsed) || parsed < 0 || parsed > 255) return false;
    target = static_cast<uint8_t>(parsed);
    return true;
}

static bool import_u32_field(uint32_t& target, const std::string& value)
{
    uint32_t parsed = 0;
    if (!parse_u32_strict(value, parsed)) return false;
    target = parsed;
    return true;
}

static void append_kv(std::string& out, const char* key, const std::string& value)
{
    out += key;
    out += "=";
    out += cfg_escape(value);
    out += "\n";
}

static void append_kv_i(std::string& out, const char* key, int value)
{
    char buf[32];
    snprintf(buf, sizeof(buf), "%d", value);
    append_kv(out, key, buf);
}

static void append_kv_u32(std::string& out, const char* key, uint32_t value)
{
    char buf[32];
    snprintf(buf, sizeof(buf), "%lu", static_cast<unsigned long>(value));
    append_kv(out, key, buf);
}

static const char* redact_secret(const std::string& value)
{
    return value.empty() ? "" : "__REDACTED__";
}

static bool is_redacted_secret(const std::string& value)
{
    return value == "__REDACTED__";
}

// POSIX ERE 不认识 Perl 风格 \d \w \s；翻译成 POSIX 字符类后再编译。
// 返回 pos 处合法 UTF-8 字符的字节长度（非法或孤立字节按 1 处理）
static size_t utf8_char_len(const std::string& s, size_t pos)
{
    if (pos >= s.size()) return 0;
    const uint8_t b0 = static_cast<uint8_t>(s[pos]);
    if (b0 < 0x80) return 1;
    if ((b0 & 0xE0) == 0xC0 && b0 >= 0xC2 && pos + 1 < s.size()) {
        const uint8_t b1 = static_cast<uint8_t>(s[pos + 1]);
        if ((b1 & 0xC0) == 0x80) return 2;
    } else if ((b0 & 0xF0) == 0xE0 && pos + 2 < s.size()) {
        const uint8_t b1 = static_cast<uint8_t>(s[pos + 1]);
        const uint8_t b2 = static_cast<uint8_t>(s[pos + 2]);
        if ((b1 & 0xC0) == 0x80 && (b2 & 0xC0) == 0x80 &&
            !(b0 == 0xE0 && b1 < 0xA0) && !(b0 == 0xED && b1 >= 0xA0)) {
            return 3;
        }
    } else if ((b0 & 0xF8) == 0xF0 && b0 <= 0xF4 && pos + 3 < s.size()) {
        const uint8_t b1 = static_cast<uint8_t>(s[pos + 1]);
        const uint8_t b2 = static_cast<uint8_t>(s[pos + 2]);
        const uint8_t b3 = static_cast<uint8_t>(s[pos + 3]);
        if ((b1 & 0xC0) == 0x80 && (b2 & 0xC0) == 0x80 && (b3 & 0xC0) == 0x80 &&
            !(b0 == 0xF0 && b1 < 0x90) && !(b0 == 0xF4 && b1 >= 0x90)) {
            return 4;
        }
    }
    return 1;
}

// 将用户正则转译为 newlib/POSIX ERE（单字节引擎）：
// 1. 展开 Perl 风格 \d/\D/\w/\W/\s/\S；
// 2. 正向字符类 [...] 中包含 UTF-8 多字节字符时，自动展开为分组交替 (a|b|...)，避免被拆成单字节误匹配；
// 3. 字符类外单个 UTF-8 多字节字符紧跟量词 (* + ? {) 时自动加括号，避免量词仅作用于末字节；
// 4. 显式拒绝 POSIX 字节引擎无法等价表达的 UTF-8 否定字符类（[^中文]）与非 ASCII 范围（[一-龥]）。
bool idf_config_translate_regex(const std::string& pattern, std::string& out, std::string* error)
{
    out.clear();
    out.reserve(pattern.size() + 32);
    if (error) error->clear();

    auto is_quantifier = [](char c) {
        return c == '*' || c == '+' || c == '?' || c == '{';
    };

    for (size_t i = 0; i < pattern.size(); ++i) {
        const char ch = pattern[i];

        // 1. 字符类外的转义序列
        if (ch == '\\' && i + 1 < pattern.size()) {
            const char next = pattern[i + 1];
            const char* body = nullptr;
            const char* neg = nullptr;
            switch (next) {
                case 'd': body = "0-9"; break;
                case 'D': neg = "0-9"; break;
                case 'w': body = "A-Za-z0-9_"; break;
                case 'W': neg = "A-Za-z0-9_"; break;
                case 's': body = " \t\r\n\f\v"; break;
                case 'S': neg = " \t\r\n\f\v"; break;
                default: break;
            }
            if (body || neg) {
                out += '[';
                if (neg) { out += '^'; out += neg; }
                else out += body;
                out += ']';
                ++i;
                continue;
            }
            const size_t next_len = utf8_char_len(pattern, i + 1);
            if (next_len > 1) {
                const bool quant = (i + 1 + next_len < pattern.size()) && is_quantifier(pattern[i + 1 + next_len]);
                if (quant) out += '(';
                out.append(pattern, i + 1, next_len);
                if (quant) out += ')';
                i += next_len;
                continue;
            }
            out += ch;
            out += next;
            ++i;
            continue;
        }

        // 2. 字符类 [...]：分离 ASCII 部分与 UTF-8 多字节字符
        if (ch == '[') {
            size_t j = i + 1;
            const bool negated = (j < pattern.size() && pattern[j] == '^');
            if (negated) ++j;
            const size_t content_start = j;

            std::string ascii_core;
            bool has_rbracket = false;
            bool has_caret = false;
            bool has_hyphen = false;
            std::vector<std::string> utf8_alts;
            bool closed = false;

            auto add_utf8_alt = [&](const std::string& tok) {
                for (const auto& existing : utf8_alts) {
                    if (existing == tok) return;
                }
                utf8_alts.push_back(tok);
            };

            while (j < pattern.size()) {
                const char c = pattern[j];
                if (c == ']' && j > content_start) {
                    closed = true;
                    break;
                }
                // 嵌套 POSIX 字符类 [:...:] / [=...=] / [....] 整体透传，避免其末尾 ']' 提前结束外层 '['
                if (c == '[' && j + 1 < pattern.size() &&
                    (pattern[j + 1] == ':' || pattern[j + 1] == '=' || pattern[j + 1] == '.')) {
                    const char delim = pattern[j + 1];
                    const size_t close = pattern.find(std::string(1, delim) + "]", j + 2);
                    if (close != std::string::npos) {
                        ascii_core.append(pattern, j, close + 2 - j);
                        j = close + 2;
                        continue;
                    }
                }
                // 字符类内 Perl 简写 \d \w \s 展开；\D \W \S 原样保留
                if (c == '\\' && j + 1 < pattern.size()) {
                    const char next = pattern[j + 1];
                    const char* body = nullptr;
                    bool keep_pair = false;
                    switch (next) {
                        case 'd': body = "0-9"; break;
                        case 'w': body = "A-Za-z0-9_"; break;
                        case 's': body = " \t\r\n\f\v"; break;
                        case 'D': case 'W': case 'S': keep_pair = true; break;
                        default: break;
                    }
                    if (body) {
                        ascii_core += body;
                        j += 2;
                        continue;
                    }
                    if (keep_pair) {
                        ascii_core += c;
                        ascii_core += next;
                        j += 2;
                        continue;
                    }
                }
                const size_t len = utf8_char_len(pattern, j);
                if (len > 1) {
                    if (j + len + 1 < pattern.size() && pattern[j + len] == '-' && pattern[j + len + 1] != ']') {
                        if (error) *error = "字符类不支持中文等非 ASCII 字符范围（如 [一-龥]），请改为列举字符或分支 (a|b)";
                        return false;
                    }
                    add_utf8_alt(pattern.substr(j, len));
                    j += len;
                    continue;
                }
                // 单字节 ASCII 范围起点：c-rhs（rhs 非闭合 ']'）
                if (j + 2 < pattern.size() && pattern[j + 1] == '-' && pattern[j + 2] != ']') {
                    if (utf8_char_len(pattern, j + 2) > 1) {
                        if (error) *error = "字符类不支持中文等非 ASCII 字符范围（如 [一-龥]），请改为列举字符或分支 (a|b)";
                        return false;
                    }
                    const char rhs = pattern[j + 2];
                    if (c == '^' && ascii_core.empty() && !has_rbracket) {
                        // 避免 '^' 落在重构后 [...] 首位被误判为否定字符类
                        if (static_cast<unsigned char>(rhs) < static_cast<unsigned char>('^')) {
                            if (error) *error = "字符类范围无效";
                            return false;
                        }
                        has_caret = true;
                        if (rhs > '^') {
                            ascii_core += '_';
                            ascii_core += '-';
                            ascii_core += rhs;
                        }
                    } else {
                        ascii_core += c;
                        ascii_core += '-';
                        ascii_core += rhs;
                    }
                    j += 3;
                    continue;
                }
                if (c == ']' && j == content_start) has_rbracket = true;
                else if (c == '^') has_caret = true;
                else if (c == '-') has_hyphen = true;
                else ascii_core += c;
                ++j;
            }

            // 未闭合 '[' 原样保留，交由 regcomp 返回标准语法错误
            if (!closed) {
                out.append(pattern, i, pattern.size() - i);
                break;
            }

            if (utf8_alts.empty()) {
                out += '[';
                if (negated) out += '^';
                if (has_rbracket) out += ']';
                out += ascii_core;
                if (has_caret) out += '^';
                if (has_hyphen) out += '-';
                out += ']';
                i = j;
                continue;
            }

            if (negated) {
                if (error) *error = "否定字符类 [^...] 不支持中文等非 ASCII 字符";
                return false;
            }

            const bool has_ascii = has_rbracket || !ascii_core.empty() || has_caret || has_hyphen;
            out += '(';
            bool first_alt = true;
            if (has_ascii) {
                if (!has_rbracket && ascii_core.empty() && has_caret && !has_hyphen) {
                    // 仅剩单个字面 '^' 时不可写成 [^]，改用转义字面量
                    out += "\\^";
                } else {
                    out += '[';
                    if (has_rbracket) out += ']';
                    if (ascii_core.empty() && !has_rbracket && has_caret && has_hyphen) {
                        // 仅剩 '^' 和 '-' 时先放 '-'，避免 '^' 位于首位
                        out += "-^";
                    } else {
                        out += ascii_core;
                        if (has_caret) out += '^';
                        if (has_hyphen) out += '-';
                    }
                    out += ']';
                }
                first_alt = false;
            }
            for (const auto& alt : utf8_alts) {
                if (!first_alt) out += '|';
                out += alt;
                first_alt = false;
            }
            out += ')';
            i = j;
            continue;
        }

        // 3. 字符类外的多字节 UTF-8 字符：若紧跟量词则自动加括号，确保量词作用于完整字符
        const size_t len = utf8_char_len(pattern, i);
        if (len > 1) {
            const bool quant = (i + len < pattern.size()) && is_quantifier(pattern[i + len]);
            if (quant) out += '(';
            out.append(pattern, i, len);
            if (quant) out += ')';
            i += len - 1;
            continue;
        }

        out += ch;
    }
    return true;
}

// 兼容旧调用；保存时校验(本文件)与运行时匹配(idf_push)优先调用 idf_config_translate_regex。
std::string idf_config_translate_perl_classes(const std::string& pattern)
{
    std::string out;
    if (!idf_config_translate_regex(pattern, out, nullptr)) return pattern;
    return out;
}

esp_err_t idf_config_validate_forward_rules(const std::string& rules, std::string* message)
{
    size_t pos = 0;
    int line_no = 0;
    while (pos < rules.size()) {
        size_t end = rules.find('\n', pos);
        if (end == std::string::npos) end = rules.size();
        std::string line = idf_util_trim_copy(rules.substr(pos, end - pos));
        pos = end + (end < rules.size() ? 1 : 0);
        ++line_no;
        if (line.empty()) continue;

        size_t t1 = line.find('\t');
        size_t t2 = t1 == std::string::npos ? std::string::npos : line.find('\t', t1 + 1);
        if (t1 == std::string::npos || t2 == std::string::npos) continue;
        size_t t3 = line.find('\t', t2 + 1);
        std::string type = line.substr(0, t1);
        std::string pat = line.substr(t1 + 1, t2 - t1 - 1);
        std::string enabled = t3 == std::string::npos ? "1" : idf_util_trim_copy(line.substr(t3 + 1));
        if (enabled == "0" || pat.empty() || type == "kw") continue;
        if (type != "from" && type != "re") continue;

        std::string posix;
        std::string trans_err;
        if (!idf_config_translate_regex(pat, posix, &trans_err)) {
            if (message) *message = "第 " + std::to_string(line_no) + " 行正则不支持: " + trans_err;
            return ESP_ERR_INVALID_ARG;
        }
        regex_t re = {};
        int rc = regcomp(&re, posix.c_str(), REG_EXTENDED | REG_ICASE | REG_NOSUB);
        if (rc != 0) {
            if (message) {
                char errbuf[96] = {};
                regerror(rc, &re, errbuf, sizeof(errbuf));
                *message = "第 " + std::to_string(line_no) + " 行正则无效: " + errbuf;
            }
            return ESP_ERR_INVALID_ARG;
        }
        regfree(&re);
    }
    if (message) message->clear();
    return ESP_OK;
}

esp_err_t idf_config_load(void)
{
    esp_err_t mutex_err = ensure_config_mutex();
    if (mutex_err != ESP_OK) return mutex_err;

    IdfConfig next;

    nvs_handle_t nvs = 0;
    esp_err_t err = nvs_open("sms_config", NVS_READONLY, &nvs);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGW(TAG, "NVS 配置不存在，使用默认值");
        idf_log_line("NVS 配置不存在，使用默认值");
    } else if (err != ESP_OK) {
        // 不提前返回：继续走默认值+编译期 WiFi 回退，至少保证设备能上网可救
        ESP_LOGE(TAG, "打开 NVS 配置失败: %s，使用默认值", esp_err_to_name(err));
        idf_logf("打开 NVS 配置失败: %s，使用默认值", esp_err_to_name(err));
    }

    if (err == ESP_OK) {
        // 槽位 0 沿用旧键，其余槽位用 wifiNSsid/wifiNPass(N=1..4)，旧固件配置无缝升级
        next.wifiNetworks[0].ssid = read_str(nvs, "wifiSsid", "", 32);
        next.wifiNetworks[0].pass = read_str(nvs, "wifiPass", "", 64);
        for (int i = 1; i < IDF_MAX_WIFI_NETWORKS; ++i) {
            char key[16];
            snprintf(key, sizeof(key), "wifi%dSsid", i);
            next.wifiNetworks[i].ssid = read_str(nvs, key, "", 32);
            snprintf(key, sizeof(key), "wifi%dPass", i);
            next.wifiNetworks[i].pass = read_str(nvs, key, "", 64);
        }
        next.wifiTxPowerQuarterDbm = read_u8(nvs, "wifiTxPwr", 34);
        next.smtpServer = read_str(nvs, "smtpServer", "", 128);
        next.smtpPort = read_i32(nvs, "smtpPort", 465);
        next.smtpUser = read_str(nvs, "smtpUser", "", 128);
        next.smtpPass = read_str(nvs, "smtpPass", "", 256);
        next.smtpSendTo = read_str(nvs, "smtpSendTo", "", 256);
        next.adminPhone = read_str(nvs, "adminPhone", "", 64);
        next.webUser = read_str(nvs, "webUser", IDF_DEFAULT_WEB_USER, 64);
        next.webPass = read_str(nvs, "webPass", IDF_DEFAULT_WEB_PASS, 128);
        next.numberBlackList = read_str(nvs, "numBlkList", "", 1024);
        next.forwardRules = read_str(nvs, "fwdRules", "", 2048);
        next.emailEnabled = read_bool(nvs, "emailEn", true);
        next.pushEnabled = read_bool(nvs, "pushEn", true);

        next.kaEnabled = read_bool(nvs, "kaEn", false);
        next.kaIntervalDays = read_i32(nvs, "kaDays", 175);
        next.kaAction = read_u8(nvs, "kaAct", 1);
        next.kaTarget = read_str(nvs, "kaTarget", "", 64);
        next.kaUrl = read_str(nvs, "kaUrl", IDF_KEEPALIVE_DEFAULT_URL, 256);
        next.kaProfile = read_str(nvs, "kaProfile", "", 64);
        next.kaLastTime = read_u32(nvs, "kaLast", 0);

        next.tzOffsetMin = read_i32(nvs, "tzMin", 480);
        next.ntpServer = read_str(nvs, "ntpSrv", "ntp.aliyun.com", 128);
        next.mdnsHost = read_str(nvs, "mdnsHost", "sms", 32);
        next.rebootEnabled = read_bool(nvs, "rbEn", false);
        next.rebootHour = read_i32(nvs, "rbHour", 4);
        next.hbEnabled = read_bool(nvs, "hbEn", false);
        next.hbHour = read_i32(nvs, "hbHour", 9);
        next.smsHealthEnabled = read_bool(nvs, "smsHlthEn", false);
        next.smsHealthHour = read_i32(nvs, "smsHlthHr", 10);
        next.smsHealthNotify = read_bool(nvs, "smsHlthNt", true);

        next.netLedEnabled = read_bool(nvs, "netLed", true);
        next.callNotifyEnabled = read_bool(nvs, "callNotify", true);
        next.dataEnabled = read_bool(nvs, "dataEn", false);
        next.roamingEnabled = read_bool(nvs, "roamEn", true);
        next.apn = read_str(nvs, "apn", "", 96);
        next.operatorPlmn = read_str(nvs, "opPlmn", "", 16);
        next.phoneNumber = read_str(nvs, "phoneNum", "", 64);
        for (int i = 0; i < IDF_MAX_SIM_CREDENTIALS; ++i) {
            char key[20];
            IdfSimCredential& item = next.simCredentials[i];
            snprintf(key, sizeof(key), "sim%dIccid", i); item.iccid = read_iccid(nvs, key);
            snprintf(key, sizeof(key), "sim%dPin", i); item.pin = read_sim_secret(nvs, key, 4, 8);
            snprintf(key, sizeof(key), "sim%dPuk", i); item.puk = read_sim_secret(nvs, key, 8, 8);
            snprintf(key, sizeof(key), "sim%dPinMax", i); item.pinMaxAttempts = read_u8(nvs, key, 1);
            snprintf(key, sizeof(key), "sim%dPukMax", i); item.pukMaxAttempts = read_u8(nvs, key, 1);
            snprintf(key, sizeof(key), "sim%dPinFail", i); item.pinFailedAttempts = read_u8(nvs, key, 0);
            snprintf(key, sizeof(key), "sim%dPukFail", i); item.pukFailedAttempts = read_u8(nvs, key, 0);
        }

        for (int i = 0; i < IDF_MAX_PUSH_CHANNELS; ++i) {
            char key[24];
            IdfPushChannel& ch = next.pushChannels[i];
            snprintf(key, sizeof(key), "push%den", i); ch.enabled = read_bool(nvs, key, false);
            snprintf(key, sizeof(key), "push%dtype", i); ch.type = read_u8(nvs, key, 1);
            snprintf(key, sizeof(key), "push%durl", i); ch.url = read_str(nvs, key, "", 512);
            snprintf(key, sizeof(key), "push%dname", i); ch.name = read_str(nvs, key, channel_default_name(i).c_str(), 64);
            snprintf(key, sizeof(key), "push%dk1", i); ch.key1 = read_str(nvs, key, "", 256);
            snprintf(key, sizeof(key), "push%dk2", i); ch.key2 = read_str(nvs, key, "", 512);
            snprintf(key, sizeof(key), "push%dbody", i); ch.customBody = read_str(nvs, key, "", 1024);
        }

        for (int i = 0; i < IDF_MAX_SCHED_TASKS; ++i) {
            char key[16];
            IdfSchedTask& t = next.schedTasks[i];
            snprintf(key, sizeof(key), "st%dEn", i); t.enabled = read_bool(nvs, key, false);
            snprintf(key, sizeof(key), "st%dName", i); t.name = read_str(nvs, key, "", 32);
            snprintf(key, sizeof(key), "st%dProf", i); t.profile = read_str(nvs, key, "", 64);
            snprintf(key, sizeof(key), "st%dBack", i); t.switchBack = read_bool(nvs, key, true);
            snprintf(key, sizeof(key), "st%dDays", i); t.intervalDays = read_i32(nvs, key, 30);
            snprintf(key, sizeof(key), "st%dAct", i); t.action = read_u8(nvs, key, 0);
            snprintf(key, sizeof(key), "st%dTgt", i); t.target = read_str(nvs, key, "", 128);
            snprintf(key, sizeof(key), "st%dPay", i); t.payload = read_str(nvs, key, "", 128);
            snprintf(key, sizeof(key), "st%dTime", i); t.startMinute = read_i32(nvs, key, -1);
            snprintf(key, sizeof(key), "st%dSys", i); t.checkSystem = read_bool(nvs, key, false);
            snprintf(key, sizeof(key), "st%dReply", i); t.checkReply = read_bool(nvs, key, false);
            snprintf(key, sizeof(key), "st%dSender", i); t.replySender = read_str(nvs, key, "", 128);
            snprintf(key, sizeof(key), "st%dBody", i); t.replyBody = read_str(nvs, key, "", 128);
            snprintf(key, sizeof(key), "st%dTimeout", i); t.replyTimeoutSec = read_i32(nvs, key, 300);
            snprintf(key, sizeof(key), "st%dLast", i); t.lastRun = read_u32(nvs, key, 0);
        }

        // 旧版(多通道之前)单通道配置一次性迁移：httpUrl/barkMode → 通道1
        if (!next.pushChannels[0].enabled && next.pushChannels[0].url.empty()) {
            std::string legacy_url = read_str(nvs, "httpUrl", "", 512);
            if (!legacy_url.empty()) {
                next.pushChannels[0].enabled = true;
                next.pushChannels[0].type = read_bool(nvs, "barkMode", false) ? 2 : 1;  // 2=Bark 1=POST JSON
                next.pushChannels[0].url = legacy_url;
                idf_log_line("已迁移旧版单通道推送配置到通道1");
            }
        }
        nvs_close(nvs);
    }

    bool has_any_wifi = false;
    for (int i = 0; i < IDF_MAX_WIFI_NETWORKS; ++i) {
        if (!is_blank(next.wifiNetworks[i].ssid)) { has_any_wifi = true; break; }
    }
    if (!has_any_wifi && WIFI_SSID[0]) {
        next.wifiNetworks[0].ssid = WIFI_SSID;
        next.wifiNetworks[0].pass = WIFI_PASS;
        next.wifiFromFallback = true;
    }
    normalize_config(next);

    std::string log_wifi = next.wifiNetworks[0].ssid;
    int log_wifi_extra = 0;
    for (int i = 1; i < IDF_MAX_WIFI_NETWORKS; ++i) {
        if (!next.wifiNetworks[i].ssid.empty()) ++log_wifi_extra;
    }
    if (log_wifi_extra > 0) {
        char extra[24];
        snprintf(extra, sizeof(extra), " (+%d组备用)", log_wifi_extra);
        log_wifi += extra;
    }
    bool log_fallback = next.wifiFromFallback;
    std::string log_web_user = next.webUser;
    esp_err_t set_err = replace_config(next);
    if (set_err != ESP_OK) return set_err;
    ESP_LOGI(TAG, "配置已加载: wifi=%s%s, webUser=%s",
             log_wifi.empty() ? "(none)" : log_wifi.c_str(),
             log_fallback ? " (fallback)" : "",
             log_web_user.c_str());
    idf_logf("配置已加载: wifi=%s%s, webUser=%s",
             log_wifi.empty() ? "(none)" : log_wifi.c_str(),
             log_fallback ? " (fallback)" : "",
             log_web_user.c_str());
    return ESP_OK;
}

std::string idf_config_export_text(bool full_export)
{
    IdfConfig c = idf_config_get();
    std::string out;
    out.reserve(4096);

    // 槽位 0 用旧键名导出，旧固件也能导入最近配网的网络；其余槽位用 wifiNSsid/Pass
    append_kv(out, "wifiSsid", c.wifiNetworks[0].ssid);
    append_kv(out, "wifiPass", full_export ? c.wifiNetworks[0].pass : redact_secret(c.wifiNetworks[0].pass));
    for (int i = 1; i < IDF_MAX_WIFI_NETWORKS; ++i) {
        char key[16];
        snprintf(key, sizeof(key), "wifi%dSsid", i);
        append_kv(out, key, c.wifiNetworks[i].ssid);
        snprintf(key, sizeof(key), "wifi%dPass", i);
        append_kv(out, key, full_export ? c.wifiNetworks[i].pass : redact_secret(c.wifiNetworks[i].pass));
    }
    append_kv_i(out, "wifiTxPowerQuarterDbm", c.wifiTxPowerQuarterDbm);
    append_kv(out, "smtpServer", c.smtpServer);
    append_kv_i(out, "smtpPort", c.smtpPort);
    append_kv(out, "smtpUser", c.smtpUser);
    append_kv(out, "smtpPass", full_export ? c.smtpPass : redact_secret(c.smtpPass));
    append_kv(out, "smtpSendTo", c.smtpSendTo);
    append_kv(out, "adminPhone", c.adminPhone);
    append_kv(out, "webUser", c.webUser);
    append_kv(out, "webPass", full_export ? c.webPass : redact_secret(c.webPass));
    append_kv(out, "numBlkList", c.numberBlackList);
    append_kv(out, "fwdRules", c.forwardRules);
    append_kv_i(out, "emailEnabled", c.emailEnabled ? 1 : 0);
    append_kv_i(out, "pushEnabled", c.pushEnabled ? 1 : 0);

    append_kv_i(out, "tzOffsetMin", c.tzOffsetMin);
    append_kv(out, "ntpServer", c.ntpServer);
    append_kv(out, "mdnsHost", c.mdnsHost);
    append_kv_i(out, "rebootEnabled", c.rebootEnabled ? 1 : 0);
    append_kv_i(out, "rebootHour", c.rebootHour);
    append_kv_i(out, "hbEnabled", c.hbEnabled ? 1 : 0);
    append_kv_i(out, "hbHour", c.hbHour);
    append_kv_i(out, "smsHealthEnabled", c.smsHealthEnabled ? 1 : 0);
    append_kv_i(out, "smsHealthHour", c.smsHealthHour);
    append_kv_i(out, "smsHealthNotify", c.smsHealthNotify ? 1 : 0);

    append_kv_i(out, "kaEnabled", c.kaEnabled ? 1 : 0);
    append_kv_i(out, "kaIntervalDays", c.kaIntervalDays);
    append_kv_i(out, "kaAction", c.kaAction);
    append_kv(out, "kaTarget", c.kaTarget);
    append_kv(out, "kaUrl", c.kaUrl);
    append_kv(out, "kaProfile", c.kaProfile);
    append_kv_u32(out, "kaLastTime", c.kaLastTime);

    append_kv_i(out, "netLedEnabled", c.netLedEnabled ? 1 : 0);
    append_kv_i(out, "callNotifyEnabled", c.callNotifyEnabled ? 1 : 0);
    append_kv_i(out, "dataEnabled", c.dataEnabled ? 1 : 0);
    append_kv_i(out, "roamingEnabled", c.roamingEnabled ? 1 : 0);
    append_kv(out, "apn", c.apn);
    append_kv(out, "operatorPlmn", c.operatorPlmn);
    append_kv(out, "phoneNumber", c.phoneNumber);
    for (int i = 0; i < IDF_MAX_SIM_CREDENTIALS; ++i) {
        char key[20];
        const IdfSimCredential& item = c.simCredentials[i];
        snprintf(key, sizeof(key), "sim%dIccid", i); append_kv(out, key, item.iccid);
        snprintf(key, sizeof(key), "sim%dPin", i); append_kv(out, key, full_export ? item.pin : redact_secret(item.pin));
        snprintf(key, sizeof(key), "sim%dPuk", i); append_kv(out, key, full_export ? item.puk : redact_secret(item.puk));
        snprintf(key, sizeof(key), "sim%dPinMax", i); append_kv_i(out, key, item.pinMaxAttempts);
        snprintf(key, sizeof(key), "sim%dPukMax", i); append_kv_i(out, key, item.pukMaxAttempts);
        snprintf(key, sizeof(key), "sim%dPinFail", i); append_kv_i(out, key, item.pinFailedAttempts);
        snprintf(key, sizeof(key), "sim%dPukFail", i); append_kv_i(out, key, item.pukFailedAttempts);
    }

    for (int i = 0; i < IDF_MAX_PUSH_CHANNELS; ++i) {
        char key[24];
        const IdfPushChannel& ch = c.pushChannels[i];
        snprintf(key, sizeof(key), "push%den", i);
        append_kv_i(out, key, ch.enabled ? 1 : 0);
        snprintf(key, sizeof(key), "push%dtype", i);
        append_kv_i(out, key, ch.type);
        snprintf(key, sizeof(key), "push%durl", i);
        append_kv(out, key, full_export ? ch.url : redact_secret(ch.url));
        snprintf(key, sizeof(key), "push%dname", i);
        append_kv(out, key, ch.name);
        snprintf(key, sizeof(key), "push%dk1", i);
        append_kv(out, key, full_export ? ch.key1 : redact_secret(ch.key1));
        snprintf(key, sizeof(key), "push%dk2", i);
        append_kv(out, key, full_export ? ch.key2 : redact_secret(ch.key2));
        snprintf(key, sizeof(key), "push%dbody", i);
        append_kv(out, key, full_export ? ch.customBody : redact_secret(ch.customBody));
    }

    for (int i = 0; i < IDF_MAX_SCHED_TASKS; ++i) {
        char key[24];
        const IdfSchedTask& t = c.schedTasks[i];
        snprintf(key, sizeof(key), "st%dEn", i);
        append_kv_i(out, key, t.enabled ? 1 : 0);
        snprintf(key, sizeof(key), "st%dName", i);
        append_kv(out, key, t.name);
        snprintf(key, sizeof(key), "st%dProf", i);
        append_kv(out, key, t.profile);
        snprintf(key, sizeof(key), "st%dBack", i);
        append_kv_i(out, key, t.switchBack ? 1 : 0);
        snprintf(key, sizeof(key), "st%dDays", i);
        append_kv_i(out, key, t.intervalDays);
        snprintf(key, sizeof(key), "st%dAct", i);
        append_kv_i(out, key, t.action);
        snprintf(key, sizeof(key), "st%dTgt", i);
        append_kv(out, key, t.target);
        snprintf(key, sizeof(key), "st%dPay", i);
        append_kv(out, key, t.payload);
        snprintf(key, sizeof(key), "st%dTime", i);
        append_kv_i(out, key, t.startMinute);
        snprintf(key, sizeof(key), "st%dSys", i);
        append_kv_i(out, key, t.checkSystem ? 1 : 0);
        snprintf(key, sizeof(key), "st%dReply", i);
        append_kv_i(out, key, t.checkReply ? 1 : 0);
        snprintf(key, sizeof(key), "st%dSender", i);
        append_kv(out, key, t.replySender);
        snprintf(key, sizeof(key), "st%dBody", i);
        append_kv(out, key, t.replyBody);
        snprintf(key, sizeof(key), "st%dTimeout", i);
        append_kv_i(out, key, t.replyTimeoutSec);
        snprintf(key, sizeof(key), "st%dLast", i);
        append_kv_u32(out, key, t.lastRun);
    }
    return out;
}

static bool apply_import_key(IdfConfig& c, const std::string& key, const std::string& value)
{
    if (key == "wifiSsid") { c.wifiNetworks[0].ssid = value; return true; }
    if (key == "wifiPass") {
        if (is_redacted_secret(value)) return false;
        c.wifiNetworks[0].pass = value;
        return true;
    }
    if (key.size() == 9 && key.rfind("wifi", 0) == 0 &&
        isdigit(static_cast<unsigned char>(key[4]))) {
        // wifi1Ssid / wifi1Pass … 备用槽位(脱敏导出的密码占位跳过，保留原值)
        int idx = key[4] - '0';
        if (idx < 1 || idx >= IDF_MAX_WIFI_NETWORKS) return false;
        std::string suffix = key.substr(5);
        if (suffix == "Ssid") { c.wifiNetworks[idx].ssid = value; return true; }
        if (suffix == "Pass" && !is_redacted_secret(value)) { c.wifiNetworks[idx].pass = value; return true; }
        return false;
    }
    if (key == "wifiTxPowerQuarterDbm") return import_u8_field(c.wifiTxPowerQuarterDbm, value);
    if (key == "smtpServer") { c.smtpServer = value; return true; }
    if (key == "smtpPort") return import_int_field(c.smtpPort, value);
    if (key == "smtpUser") { c.smtpUser = value; return true; }
    if (key == "smtpPass") {
        if (is_redacted_secret(value)) return false;
        c.smtpPass = value;
        return true;
    }
    if (key == "smtpSendTo") { c.smtpSendTo = value; return true; }
    if (key == "adminPhone") { c.adminPhone = value; return true; }
    if (key == "webUser") {
        if (is_blank(value)) return false;
        c.webUser = value;
        return true;
    }
    if (key == "webPass") {
        if (is_blank(value) || is_redacted_secret(value)) return false;
        c.webPass = value;
        return true;
    }
    if (key == "numBlkList" || key == "numberBlackList") { c.numberBlackList = value; return true; }
    if (key == "fwdRules" || key == "forwardRules") { c.forwardRules = value; return true; }
    if (key == "emailEnabled") { c.emailEnabled = bool_from_text(value); return true; }
    if (key == "pushEnabled") { c.pushEnabled = bool_from_text(value); return true; }
    if (key == "tzOffsetMin") return import_int_field(c.tzOffsetMin, value);
    if (key == "ntpServer") { c.ntpServer = value; return true; }
    if (key == "mdnsHost") { c.mdnsHost = value; return true; }
    if (key == "rebootEnabled") { c.rebootEnabled = bool_from_text(value); return true; }
    if (key == "rebootHour") return import_int_field(c.rebootHour, value);
    if (key == "hbEnabled") { c.hbEnabled = bool_from_text(value); return true; }
    if (key == "hbHour") return import_int_field(c.hbHour, value);
    if (key == "smsHealthEnabled") { c.smsHealthEnabled = bool_from_text(value); return true; }
    if (key == "smsHealthHour") return import_int_field(c.smsHealthHour, value);
    if (key == "smsHealthNotify") { c.smsHealthNotify = bool_from_text(value); return true; }
    if (key == "kaEnabled") { c.kaEnabled = bool_from_text(value); return true; }
    if (key == "kaIntervalDays") return import_int_field(c.kaIntervalDays, value);
    if (key == "kaAction") return import_u8_field(c.kaAction, value);
    if (key == "kaTarget") { c.kaTarget = value; return true; }
    if (key == "kaUrl") { c.kaUrl = value.empty() ? IDF_KEEPALIVE_DEFAULT_URL : value; return true; }
    if (key == "kaProfile") { c.kaProfile = value; return true; }
    if (key == "kaLastTime") return import_u32_field(c.kaLastTime, value);
    if (key == "netLedEnabled") { c.netLedEnabled = bool_from_text(value); return true; }
    if (key == "callNotifyEnabled") { c.callNotifyEnabled = bool_from_text(value); return true; }
    if (key == "dataEnabled") { c.dataEnabled = bool_from_text(value); return true; }
    if (key == "roamingEnabled") { c.roamingEnabled = bool_from_text(value); return true; }
    if (key == "apn") { c.apn = value; return true; }
    if (key == "operatorPlmn") { c.operatorPlmn = value; return true; }
    if (key == "phoneNumber") { c.phoneNumber = value; return true; }
    if (key.rfind("sim", 0) == 0 && key.size() > 4 && isdigit(static_cast<unsigned char>(key[3]))) {
        int idx = key[3] - '0';
        if (idx < 0 || idx >= IDF_MAX_SIM_CREDENTIALS) return false;
        std::string suffix = key.substr(4);
        IdfSimCredential& item = c.simCredentials[idx];
        if (suffix == "Iccid") { item.iccid = value; return true; }
        if (suffix == "Pin" && !is_redacted_secret(value)) { item.pin = value; return true; }
        if (suffix == "Puk" && !is_redacted_secret(value)) { item.puk = value; return true; }
        if (suffix == "PinMax") return import_u8_field(item.pinMaxAttempts, value);
        if (suffix == "PukMax") return import_u8_field(item.pukMaxAttempts, value);
        if (suffix == "PinFail") return import_u8_field(item.pinFailedAttempts, value);
        if (suffix == "PukFail") return import_u8_field(item.pukFailedAttempts, value);
        return false;
    }
    if (key.rfind("st", 0) == 0 && key.size() > 3 && isdigit(static_cast<unsigned char>(key[2]))) {
        int idx = key[2] - '0';
        if (idx < 0 || idx >= IDF_MAX_SCHED_TASKS) return false;
        std::string suffix = key.substr(3);
        IdfSchedTask& t = c.schedTasks[idx];
        if (suffix == "En") { t.enabled = bool_from_text(value); return true; }
        if (suffix == "Name") { t.name = value; return true; }
        if (suffix == "Prof") { t.profile = value; return true; }
        if (suffix == "Back") { t.switchBack = bool_from_text(value); return true; }
        if (suffix == "Days") return import_int_field(t.intervalDays, value);
        if (suffix == "Act") return import_u8_field(t.action, value);
        if (suffix == "Tgt") { t.target = value; return true; }
        if (suffix == "Pay") { t.payload = value; return true; }
        if (suffix == "Time") return import_int_field(t.startMinute, value);
        if (suffix == "Sys") { t.checkSystem = bool_from_text(value); return true; }
        if (suffix == "Reply") { t.checkReply = bool_from_text(value); return true; }
        if (suffix == "Sender") { t.replySender = value; return true; }
        if (suffix == "Body") { t.replyBody = value; return true; }
        if (suffix == "Timeout") return import_int_field(t.replyTimeoutSec, value);
        if (suffix == "Last") return import_u32_field(t.lastRun, value);
        return false;
    }
    if (key.rfind("push", 0) == 0) {
        size_t pos = 4;
        int idx = 0;
        bool has_digit = false;
        while (pos < key.size() && isdigit(static_cast<unsigned char>(key[pos]))) {
            has_digit = true;
            if (idx >= IDF_MAX_PUSH_CHANNELS) return false;  // 提前截断，杜绝超长数字触发 int 溢出 UB
            idx = idx * 10 + (key[pos] - '0');
            ++pos;
        }
        if (!has_digit || idx < 0 || idx >= IDF_MAX_PUSH_CHANNELS) return false;
        std::string suffix = key.substr(pos);
        IdfPushChannel& ch = c.pushChannels[idx];
        if (suffix == "en") { ch.enabled = bool_from_text(value); return true; }
        if (suffix == "type") return import_u8_field(ch.type, value);
        if (suffix == "url" && !is_redacted_secret(value)) { ch.url = value; return true; }
        if (suffix == "name") { ch.name = value.empty() ? channel_default_name(idx) : value; return true; }
        if (suffix == "k1" && !is_redacted_secret(value)) { ch.key1 = value; return true; }
        if (suffix == "k2" && !is_redacted_secret(value)) { ch.key2 = value; return true; }
        if (suffix == "body" && !is_redacted_secret(value)) { ch.customBody = value; return true; }
        return false;
    }
    return false;
}

esp_err_t idf_config_import_text(const std::string& text, int* applied_count)
{
    if (text.empty()) return ESP_ERR_INVALID_ARG;
    IdfConfig base = idf_config_get();
    IdfConfig next = base;
    int applied = 0;
    size_t pos = 0;
    while (pos <= text.size()) {
        size_t end = text.find('\n', pos);
        if (end == std::string::npos) end = text.size();
        std::string line = text.substr(pos, end - pos);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        size_t eq = line.find('=');
        if (eq != std::string::npos && eq > 0) {
            std::string key = idf_util_trim_copy(line.substr(0, eq));
            std::string value = cfg_unescape(line.substr(eq + 1));
            if (!key.empty() && apply_import_key(next, key, value)) {
                ++applied;
            }
        }
        if (end == text.size()) break;
        pos = end + 1;
    }

    if (idf_config_validate_forward_rules(next.forwardRules, nullptr) != ESP_OK) {
        return ESP_ERR_INVALID_ARG;
    }
    for (const auto& task : next.schedTasks) {
        if (!idf_config_validate_sched_task(task)) return ESP_ERR_INVALID_ARG;
    }
    next.wifiFromFallback = false;
    esp_err_t err = commit_config_update(next, base);
    if (err == ESP_OK && applied_count) *applied_count = applied;
    return err;
}

esp_err_t idf_config_factory_reset(void)
{
    esp_err_t err = ensure_config_mutex();
    if (err != ESP_OK) return err;
    if (xSemaphoreTake(s_persist_mutex, portMAX_DELAY) != pdTRUE) return ESP_ERR_TIMEOUT;

    nvs_handle_t nvs = 0;
    err = nvs_open("sms_config", NVS_READWRITE, &nvs);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        err = replace_config(IdfConfig());
        xSemaphoreGive(s_persist_mutex);
        return err;
    }
    if (err != ESP_OK) {
        xSemaphoreGive(s_persist_mutex);
        return err;
    }
    err = nvs_erase_all(nvs);
    if (err == ESP_OK) err = nvs_commit(nvs);
    nvs_close(nvs);
    if (err == ESP_OK) {
        esp_err_t set_err = replace_config(IdfConfig());
        if (set_err != ESP_OK) {
            err = set_err;
        } else {
            idf_log_line("配置已恢复出厂设置");
        }
    }
    xSemaphoreGive(s_persist_mutex);
    return err;
}

esp_err_t idf_config_set_keepalive_last(uint32_t epoch)
{
    // 只改这一个字段并只写这一个 NVS key：
    // 1) 快照-改-回写会和并发的 /save 互相覆盖(丢失更新)；2) 全量回写浪费 NVS 寿命
    esp_err_t err = ensure_config_mutex();
    if (err != ESP_OK) return err;
    if (xSemaphoreTake(s_persist_mutex, portMAX_DELAY) != pdTRUE) return ESP_ERR_TIMEOUT;

    nvs_handle_t nvs = 0;
    err = nvs_open("sms_config", NVS_READWRITE, &nvs);
    if (err == ESP_OK) {
        err = nvs_set_u32(nvs, "kaLast", epoch);
        if (err == ESP_OK) err = nvs_commit(nvs);
        nvs_close(nvs);
    }

    // 同 idf_config_set_sched_last：NVS 写失败也保留本次运行标记，防止每小时重复保号扣费
    xSemaphoreTake(s_config_mutex, portMAX_DELAY);
    s_config.kaLastTime = epoch;
    xSemaphoreGive(s_config_mutex);
    if (err != ESP_OK) idf_logf("保号执行时间保存失败，仅保留本次运行标记: %s", esp_err_to_name(err));
    xSemaphoreGive(s_persist_mutex);
    return err;
}

esp_err_t idf_config_set_sched_last(int index, uint32_t epoch)
{
    if (index < 0 || index >= IDF_MAX_SCHED_TASKS) return ESP_ERR_INVALID_ARG;
    // 同 idf_config_set_keepalive_last：单字段单 key 更新，避免丢失更新与全量回写
    esp_err_t err = ensure_config_mutex();
    if (err != ESP_OK) return err;
    if (xSemaphoreTake(s_persist_mutex, portMAX_DELAY) != pdTRUE) return ESP_ERR_TIMEOUT;

    nvs_handle_t nvs = 0;
    err = nvs_open("sms_config", NVS_READWRITE, &nvs);
    char key[16];
    snprintf(key, sizeof(key), "st%dLast", index);
    if (err == ESP_OK) {
        err = nvs_set_u32(nvs, key, epoch);
        if (err == ESP_OK) err = nvs_commit(nvs);
        nvs_close(nvs);
    }

    // 已尝试的动作必须留在本次运行的状态里；NVS 满/写失败不能触发每 5s 重发收费短信。
    // 仍向调用者返回持久化错误，断电后的保护无法替代损坏存储上的真实落盘。
    xSemaphoreTake(s_config_mutex, portMAX_DELAY);
    s_config.schedTasks[index].lastRun = epoch;
    xSemaphoreGive(s_config_mutex);
    if (err != ESP_OK) idf_logf("定时任务%d执行时间保存失败，仅保留本次运行标记: %s", index + 1, esp_err_to_name(err));
    xSemaphoreGive(s_persist_mutex);
    return err;
}

esp_err_t idf_config_set_net_led_enabled(bool enabled);

static esp_err_t save_single_bool_key(const char* key, bool IdfConfig::*field,
                                      bool enabled, const char* label)
{
    esp_err_t err = ensure_config_mutex();
    if (err != ESP_OK) return err;
    if (xSemaphoreTake(s_persist_mutex, portMAX_DELAY) != pdTRUE) return ESP_ERR_TIMEOUT;

    nvs_handle_t nvs = 0;
    err = nvs_open("sms_config", NVS_READWRITE, &nvs);
    if (err == ESP_OK) {
        err = nvs_set_u8(nvs, key, enabled ? 1 : 0);
        if (err == ESP_OK) err = nvs_commit(nvs);
        nvs_close(nvs);
    }

    if (err == ESP_OK) {
        xSemaphoreTake(s_config_mutex, portMAX_DELAY);
        s_config.*field = enabled;
        xSemaphoreGive(s_config_mutex);
    } else {
        ESP_LOGE(TAG, "保存 %s 配置失败: %s", label, esp_err_to_name(err));
        idf_logf("保存 %s 配置失败: %s", label, esp_err_to_name(err));
    }
    xSemaphoreGive(s_persist_mutex);
    return err;
}

esp_err_t idf_config_set_net_led_enabled(bool enabled)
{
    return save_single_bool_key("netLed", &IdfConfig::netLedEnabled, enabled, "NET 指示灯");
}

esp_err_t idf_config_set_call_notify_enabled(bool enabled)
{
    return save_single_bool_key("callNotify", &IdfConfig::callNotifyEnabled, enabled, "来电通知");
}

// 历史 WiFi 全槽位落盘：槽位 0 写旧键(OTA 回滚兼容)，其余写 wifiNSsid/wifiNPass
static esp_err_t write_wifi_networks(nvs_handle_t nvs, const IdfWifiNetwork nets[IDF_MAX_WIFI_NETWORKS])
{
    esp_err_t err = write_str(nvs, "wifiSsid", nets[0].ssid);
    if (err == ESP_OK) err = write_str(nvs, "wifiPass", nets[0].pass);
    for (int i = 1; err == ESP_OK && i < IDF_MAX_WIFI_NETWORKS; ++i) {
        char key[16];
        snprintf(key, sizeof(key), "wifi%dSsid", i);
        err = write_str(nvs, key, nets[i].ssid);
        if (err != ESP_OK) break;
        snprintf(key, sizeof(key), "wifi%dPass", i);
        err = write_str(nvs, key, nets[i].pass);
    }
    return err;
}

static esp_err_t write_sim_credentials(nvs_handle_t nvs, const IdfSimCredential creds[IDF_MAX_SIM_CREDENTIALS])
{
    esp_err_t err = ESP_OK;
    for (int i = 0; err == ESP_OK && i < IDF_MAX_SIM_CREDENTIALS; ++i) {
        char key[20];
        const IdfSimCredential& item = creds[i];
        snprintf(key, sizeof(key), "sim%dIccid", i); err = write_str(nvs, key, item.iccid);
        snprintf(key, sizeof(key), "sim%dPin", i); if (err == ESP_OK) err = write_str(nvs, key, item.pin);
        snprintf(key, sizeof(key), "sim%dPuk", i); if (err == ESP_OK) err = write_str(nvs, key, item.puk);
        snprintf(key, sizeof(key), "sim%dPinMax", i); if (err == ESP_OK) err = nvs_set_u8(nvs, key, item.pinMaxAttempts);
        snprintf(key, sizeof(key), "sim%dPukMax", i); if (err == ESP_OK) err = nvs_set_u8(nvs, key, item.pukMaxAttempts);
        snprintf(key, sizeof(key), "sim%dPinFail", i); if (err == ESP_OK) err = nvs_set_u8(nvs, key, item.pinFailedAttempts);
        snprintf(key, sizeof(key), "sim%dPukFail", i); if (err == ESP_OK) err = nvs_set_u8(nvs, key, item.pukFailedAttempts);
    }
    return err;
}

static esp_err_t write_push_channels(nvs_handle_t nvs, const IdfPushChannel channels[IDF_MAX_PUSH_CHANNELS])
{
    esp_err_t err = ESP_OK;
    for (int i = 0; err == ESP_OK && i < IDF_MAX_PUSH_CHANNELS; ++i) {
        char key[24];
        const IdfPushChannel& ch = channels[i];
        snprintf(key, sizeof(key), "push%den", i); err = nvs_set_u8(nvs, key, ch.enabled ? 1 : 0);
        snprintf(key, sizeof(key), "push%dtype", i); if (err == ESP_OK) err = nvs_set_u8(nvs, key, ch.type);
        snprintf(key, sizeof(key), "push%durl", i); if (err == ESP_OK) err = write_str(nvs, key, ch.url);
        snprintf(key, sizeof(key), "push%dname", i); if (err == ESP_OK) err = write_str(nvs, key, ch.name);
        snprintf(key, sizeof(key), "push%dk1", i); if (err == ESP_OK) err = write_str(nvs, key, ch.key1);
        snprintf(key, sizeof(key), "push%dk2", i); if (err == ESP_OK) err = write_str(nvs, key, ch.key2);
        snprintf(key, sizeof(key), "push%dbody", i); if (err == ESP_OK) err = write_str(nvs, key, ch.customBody);
    }
    return err;
}

static esp_err_t write_sched_tasks(nvs_handle_t nvs, const IdfSchedTask tasks[IDF_MAX_SCHED_TASKS])
{
    esp_err_t err = ESP_OK;
    for (int i = 0; err == ESP_OK && i < IDF_MAX_SCHED_TASKS; ++i) {
        char key[16];
        const IdfSchedTask& t = tasks[i];
        snprintf(key, sizeof(key), "st%dEn", i); err = nvs_set_u8(nvs, key, t.enabled ? 1 : 0);
        snprintf(key, sizeof(key), "st%dName", i); if (err == ESP_OK) err = write_str(nvs, key, t.name);
        snprintf(key, sizeof(key), "st%dProf", i); if (err == ESP_OK) err = write_str(nvs, key, t.profile);
        snprintf(key, sizeof(key), "st%dBack", i); if (err == ESP_OK) err = nvs_set_u8(nvs, key, t.switchBack ? 1 : 0);
        snprintf(key, sizeof(key), "st%dDays", i); if (err == ESP_OK) err = nvs_set_i32(nvs, key, t.intervalDays);
        snprintf(key, sizeof(key), "st%dAct", i); if (err == ESP_OK) err = nvs_set_u8(nvs, key, t.action);
        snprintf(key, sizeof(key), "st%dTgt", i); if (err == ESP_OK) err = write_str(nvs, key, t.target);
        snprintf(key, sizeof(key), "st%dPay", i); if (err == ESP_OK) err = write_str(nvs, key, t.payload);
        snprintf(key, sizeof(key), "st%dTime", i); if (err == ESP_OK) err = nvs_set_i32(nvs, key, t.startMinute);
        snprintf(key, sizeof(key), "st%dSys", i); if (err == ESP_OK) err = nvs_set_u8(nvs, key, t.checkSystem ? 1 : 0);
        snprintf(key, sizeof(key), "st%dReply", i); if (err == ESP_OK) err = nvs_set_u8(nvs, key, t.checkReply ? 1 : 0);
        snprintf(key, sizeof(key), "st%dSender", i); if (err == ESP_OK) err = write_str(nvs, key, t.replySender);
        snprintf(key, sizeof(key), "st%dBody", i); if (err == ESP_OK) err = write_str(nvs, key, t.replyBody);
        snprintf(key, sizeof(key), "st%dTimeout", i); if (err == ESP_OK) err = nvs_set_i32(nvs, key, t.replyTimeoutSec);
        snprintf(key, sizeof(key), "st%dLast", i); if (err == ESP_OK) err = nvs_set_u32(nvs, key, t.lastRun);
    }
    return err;
}

static esp_err_t save_config_to_nvs(const IdfConfig& c)
{
    nvs_handle_t nvs = 0;
    esp_err_t err = nvs_open("sms_config", NVS_READWRITE, &nvs);
    if (err != ESP_OK) return err;

    err = write_wifi_networks(nvs, c.wifiNetworks);
    if (err == ESP_OK) err = nvs_set_u8(nvs, "wifiTxPwr", c.wifiTxPowerQuarterDbm);
    if (err == ESP_OK) err = write_str(nvs, "smtpServer", c.smtpServer);
    if (err == ESP_OK) err = nvs_set_i32(nvs, "smtpPort", c.smtpPort);
    if (err == ESP_OK) err = write_str(nvs, "smtpUser", c.smtpUser);
    if (err == ESP_OK) err = write_str(nvs, "smtpPass", c.smtpPass);
    if (err == ESP_OK) err = write_str(nvs, "smtpSendTo", c.smtpSendTo);
    if (err == ESP_OK) err = write_str(nvs, "adminPhone", c.adminPhone);
    if (err == ESP_OK) err = write_str(nvs, "webUser", c.webUser);
    if (err == ESP_OK) err = write_str(nvs, "webPass", c.webPass);
    if (err == ESP_OK) err = write_str(nvs, "numBlkList", c.numberBlackList);
    if (err == ESP_OK) err = write_str(nvs, "fwdRules", c.forwardRules);
    if (err == ESP_OK) err = nvs_set_u8(nvs, "emailEn", c.emailEnabled ? 1 : 0);
    if (err == ESP_OK) err = nvs_set_u8(nvs, "pushEn", c.pushEnabled ? 1 : 0);

    if (err == ESP_OK) err = nvs_set_u8(nvs, "kaEn", c.kaEnabled ? 1 : 0);
    if (err == ESP_OK) err = nvs_set_i32(nvs, "kaDays", c.kaIntervalDays);
    if (err == ESP_OK) err = nvs_set_u8(nvs, "kaAct", c.kaAction);
    if (err == ESP_OK) err = write_str(nvs, "kaTarget", c.kaTarget);
    if (err == ESP_OK) err = write_str(nvs, "kaUrl", c.kaUrl.empty() ? IDF_KEEPALIVE_DEFAULT_URL : c.kaUrl);
    if (err == ESP_OK) err = write_str(nvs, "kaProfile", c.kaProfile);
    if (err == ESP_OK) err = nvs_set_u32(nvs, "kaLast", c.kaLastTime);

    if (err == ESP_OK) err = nvs_set_i32(nvs, "tzMin", c.tzOffsetMin);
    if (err == ESP_OK) err = write_str(nvs, "ntpSrv", c.ntpServer);
    if (err == ESP_OK) err = write_str(nvs, "mdnsHost", c.mdnsHost);
    if (err == ESP_OK) err = nvs_set_u8(nvs, "rbEn", c.rebootEnabled ? 1 : 0);
    if (err == ESP_OK) err = nvs_set_i32(nvs, "rbHour", c.rebootHour);
    if (err == ESP_OK) err = nvs_set_u8(nvs, "hbEn", c.hbEnabled ? 1 : 0);
    if (err == ESP_OK) err = nvs_set_i32(nvs, "hbHour", c.hbHour);
    if (err == ESP_OK) err = nvs_set_u8(nvs, "smsHlthEn", c.smsHealthEnabled ? 1 : 0);
    if (err == ESP_OK) err = nvs_set_i32(nvs, "smsHlthHr", c.smsHealthHour);
    if (err == ESP_OK) err = nvs_set_u8(nvs, "smsHlthNt", c.smsHealthNotify ? 1 : 0);

    if (err == ESP_OK) err = nvs_set_u8(nvs, "netLed", c.netLedEnabled ? 1 : 0);
    if (err == ESP_OK) err = nvs_set_u8(nvs, "callNotify", c.callNotifyEnabled ? 1 : 0);
    if (err == ESP_OK) err = nvs_set_u8(nvs, "dataEn", c.dataEnabled ? 1 : 0);
    if (err == ESP_OK) err = nvs_set_u8(nvs, "roamEn", c.roamingEnabled ? 1 : 0);
    if (err == ESP_OK) err = write_str(nvs, "apn", c.apn);
    if (err == ESP_OK) err = write_str(nvs, "opPlmn", c.operatorPlmn);
    if (err == ESP_OK) err = write_str(nvs, "phoneNum", c.phoneNumber);
    if (err == ESP_OK) err = write_sim_credentials(nvs, c.simCredentials);
    if (err == ESP_OK) err = write_push_channels(nvs, c.pushChannels);
    if (err == ESP_OK) err = write_sched_tasks(nvs, c.schedTasks);

    if (err == ESP_OK) err = nvs_commit(nvs);
    nvs_close(nvs);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "保存配置失败: %s", esp_err_to_name(err));
        idf_logf("保存配置失败: %s", esp_err_to_name(err));
    } else {
        idf_log_line("配置已保存");
    }
    return err;
}

static void merge_runtime_markers(IdfConfig& next, const IdfConfig& base)
{
    // kaLast/stXLast 是运行时进度。若本次保存没有主动改它们，就带上最新 RAM 值，
    // 避免慢速整包 NVS 保存把后台调度器刚写入的进度回滚。
    xSemaphoreTake(s_config_mutex, portMAX_DELAY);
    if (next.kaLastTime == base.kaLastTime) next.kaLastTime = s_config.kaLastTime;
    for (int i = 0; i < IDF_MAX_SCHED_TASKS; ++i) {
        if (next.schedTasks[i].lastRun == base.schedTasks[i].lastRun) {
            next.schedTasks[i].lastRun = s_config.schedTasks[i].lastRun;
        }
    }
    xSemaphoreGive(s_config_mutex);
}

static esp_err_t begin_field_save(nvs_handle_t* out)
{
    esp_err_t err = ensure_config_mutex();
    if (err != ESP_OK) return err;
    if (xSemaphoreTake(s_persist_mutex, portMAX_DELAY) != pdTRUE) return ESP_ERR_TIMEOUT;

    nvs_handle_t nvs = 0;
    err = nvs_open("sms_config", NVS_READWRITE, &nvs);
    if (err != ESP_OK) {
        xSemaphoreGive(s_persist_mutex);
        return err;
    }
    *out = nvs;
    return ESP_OK;
}

static esp_err_t commit_field_save(nvs_handle_t nvs, esp_err_t err, const char* label)
{
    if (err == ESP_OK) err = nvs_commit(nvs);
    nvs_close(nvs);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "保存%s失败: %s", label, esp_err_to_name(err));
        idf_logf("保存%s失败: %s", label, esp_err_to_name(err));
    }
    return err;
}

static esp_err_t commit_config_update(IdfConfig& next, const IdfConfig& base)
{
    esp_err_t err = ensure_config_mutex();
    if (err != ESP_OK) return err;
    normalize_config(next);

    if (xSemaphoreTake(s_persist_mutex, portMAX_DELAY) != pdTRUE) return ESP_ERR_TIMEOUT;
    merge_runtime_markers(next, base);
    err = save_config_to_nvs(next);
    if (err == ESP_OK) err = replace_config(next);
    xSemaphoreGive(s_persist_mutex);
    return err;
}

esp_err_t idf_config_save_wifi(const std::string& ssid, const std::string& pass,
                               const std::string* mdns_host)
{
    if (ssid.empty() || ssid.size() > 32 || pass.size() > 64) return ESP_ERR_INVALID_ARG;
    std::string next_mdns;
    if (mdns_host) {
        next_mdns = *mdns_host;
        sanitize_mdns_host(next_mdns);
    }

    nvs_handle_t nvs = 0;
    esp_err_t err = begin_field_save(&nvs);
    if (err != ESP_OK) return err;

    // 上位插入历史列表：同名网络更新密码并提到槽位 0，新网络插入槽位 0 其余后移，
    // 满员时挤掉最旧一组。快照在 persist 锁内取，避免并发保存互相覆盖
    IdfWifiNetwork nets[IDF_MAX_WIFI_NETWORKS];
    xSemaphoreTake(s_config_mutex, portMAX_DELAY);
    for (int i = 0; i < IDF_MAX_WIFI_NETWORKS; ++i) nets[i] = s_config.wifiNetworks[i];
    xSemaphoreGive(s_config_mutex);

    int shift_from = IDF_MAX_WIFI_NETWORKS - 1;
    for (int i = 0; i < IDF_MAX_WIFI_NETWORKS; ++i) {
        if (nets[i].ssid == ssid) { shift_from = i; break; }
    }
    for (int i = shift_from; i > 0; --i) nets[i] = nets[i - 1];
    nets[0].ssid = ssid;
    nets[0].pass = pass;

    err = write_wifi_networks(nvs, nets);
    // 两项使用同一次 NVS 提交，写入失败时不更新内存配置或启动连接。
    if (err == ESP_OK && mdns_host) err = write_str(nvs, "mdnsHost", next_mdns);
    err = commit_field_save(nvs, err, "WiFi 配置");
    if (err == ESP_OK) {
        xSemaphoreTake(s_config_mutex, portMAX_DELAY);
        for (int i = 0; i < IDF_MAX_WIFI_NETWORKS; ++i) s_config.wifiNetworks[i] = nets[i];
        s_config.wifiFromFallback = false;
        if (mdns_host) s_config.mdnsHost = next_mdns;
        xSemaphoreGive(s_config_mutex);
    }
    xSemaphoreGive(s_persist_mutex);
    return err;
}

esp_err_t idf_config_note_wifi_connected(const std::string& ssid, const std::string& pass)
{
    if (ssid.empty() || ssid.size() > 32 || pass.size() > 64) return ESP_ERR_INVALID_ARG;
    esp_err_t err = ensure_config_mutex();
    if (err != ESP_OK) return err;

    // 列表顺序即"最近使用"序：已在首位(常驻网络重连的常态)直接返回零开销；
    // 在列表但不在首位 → 提到首位，满员时挤掉的末位自然是最久未用的一组(LRU)。
    // 只有真正换网/新网络才触发落盘，且 NVS 对值未变化的键会跳过实际写入
    int found = -1;
    xSemaphoreTake(s_config_mutex, portMAX_DELAY);
    for (int i = 0; i < IDF_MAX_WIFI_NETWORKS; ++i) {
        if (s_config.wifiNetworks[i].ssid == ssid && s_config.wifiNetworks[i].pass == pass) {
            found = i;
            break;
        }
    }
    xSemaphoreGive(s_config_mutex);
    if (found == 0) return ESP_OK;

    err = idf_config_save_wifi(ssid, pass);
    if (err == ESP_OK && found < 0) idf_logf("已连接新网络，自动加入历史 WiFi: %s", ssid.c_str());
    return err;
}

esp_err_t idf_config_save_wifi_networks(const IdfWifiNetwork nets_in[IDF_MAX_WIFI_NETWORKS],
                                         bool preserve_blank_pass, uint8_t wifi_tx_power_quarter_dbm)
{
    // 先校验整表再落盘，避免半程失败留下部分槽位
    if (!wifi_tx_power_valid(wifi_tx_power_quarter_dbm)) return ESP_ERR_INVALID_ARG;
    for (int i = 0; i < IDF_MAX_WIFI_NETWORKS; ++i) {
        if (is_blank(nets_in[i].ssid)) continue;
        if (nets_in[i].ssid.size() > 32 || nets_in[i].pass.size() > 64) return ESP_ERR_INVALID_ARG;
    }

    nvs_handle_t nvs = 0;
    esp_err_t err = begin_field_save(&nvs);
    if (err != ESP_OK) return err;

    // 压实：跳过空槽/同名重复；已存网络密码留空表示保持原密码(与 SMTP 密码同语义)，
    // 新网络密码留空则按开放网络保存
    IdfWifiNetwork nets[IDF_MAX_WIFI_NETWORKS];
    int w = 0;
    xSemaphoreTake(s_config_mutex, portMAX_DELAY);
    for (int i = 0; i < IDF_MAX_WIFI_NETWORKS; ++i) {
        if (is_blank(nets_in[i].ssid)) continue;
        bool dup = false;
        for (int j = 0; j < w; ++j) {
            if (nets[j].ssid == nets_in[i].ssid) { dup = true; break; }
        }
        if (dup) continue;
        nets[w] = nets_in[i];
        if (preserve_blank_pass && nets[w].pass.empty()) {
            for (int j = 0; j < IDF_MAX_WIFI_NETWORKS; ++j) {
                if (s_config.wifiNetworks[j].ssid == nets[w].ssid) {
                    nets[w].pass = s_config.wifiNetworks[j].pass;
                    break;
                }
            }
        }
        ++w;
    }
    xSemaphoreGive(s_config_mutex);

    err = write_wifi_networks(nvs, nets);
    if (err == ESP_OK) err = nvs_set_u8(nvs, "wifiTxPwr", wifi_tx_power_quarter_dbm);
    err = commit_field_save(nvs, err, "WiFi 网络列表");
    if (err == ESP_OK) {
        xSemaphoreTake(s_config_mutex, portMAX_DELAY);
        for (int i = 0; i < IDF_MAX_WIFI_NETWORKS; ++i) s_config.wifiNetworks[i] = nets[i];
        if (w > 0) s_config.wifiFromFallback = false;
        s_config.wifiTxPowerQuarterDbm = wifi_tx_power_quarter_dbm;
        xSemaphoreGive(s_config_mutex);
        if (w == 0) idf_log_line("WiFi 列表已清空，重启后将进入配网热点");
    }
    xSemaphoreGive(s_persist_mutex);
    return err;
}

esp_err_t idf_config_save_account(const std::string& user, const std::string& pass)
{
    std::string next_user = user;
    std::string next_pass = pass;
    limit_utf8_bytes(next_user, 64);
    limit_utf8_bytes(next_pass, 128);

    nvs_handle_t nvs = 0;
    esp_err_t err = begin_field_save(&nvs);
    if (err != ESP_OK) return err;
    if (is_blank(next_user) || is_blank(next_pass)) {
        xSemaphoreTake(s_config_mutex, portMAX_DELAY);
        if (is_blank(next_user)) next_user = s_config.webUser;
        if (is_blank(next_pass)) next_pass = s_config.webPass;
        xSemaphoreGive(s_config_mutex);
    }
    if (is_blank(next_user)) next_user = IDF_DEFAULT_WEB_USER;
    if (is_blank(next_pass)) next_pass = IDF_DEFAULT_WEB_PASS;

    err = write_str(nvs, "webUser", next_user);
    if (err == ESP_OK) err = write_str(nvs, "webPass", next_pass);
    err = commit_field_save(nvs, err, "管理账号");
    if (err == ESP_OK) {
        xSemaphoreTake(s_config_mutex, portMAX_DELAY);
        s_config.webUser = next_user;
        s_config.webPass = next_pass;
        xSemaphoreGive(s_config_mutex);
    }
    xSemaphoreGive(s_persist_mutex);
    return err;
}

esp_err_t idf_config_save_time(int tz_offset_min, const std::string& ntp_server)
{
    int next_tz = clamp_int(tz_offset_min, -720, 840);
    std::string next_ntp = ntp_server;
    limit_utf8_bytes(next_ntp, 128);

    nvs_handle_t nvs = 0;
    esp_err_t err = begin_field_save(&nvs);
    if (err != ESP_OK) return err;
    err = nvs_set_i32(nvs, "tzMin", next_tz);
    if (err == ESP_OK) err = write_str(nvs, "ntpSrv", next_ntp);
    err = commit_field_save(nvs, err, "时间设置");
    if (err == ESP_OK) {
        xSemaphoreTake(s_config_mutex, portMAX_DELAY);
        s_config.tzOffsetMin = next_tz;
        s_config.ntpServer = next_ntp;
        xSemaphoreGive(s_config_mutex);
    }
    xSemaphoreGive(s_persist_mutex);
    return err;
}

esp_err_t idf_config_save_mdns_host(const std::string& host)
{
    std::string next_host = host;
    sanitize_mdns_host(next_host);

    nvs_handle_t nvs = 0;
    esp_err_t err = begin_field_save(&nvs);
    if (err != ESP_OK) return err;
    err = write_str(nvs, "mdnsHost", next_host);
    err = commit_field_save(nvs, err, "mDNS 主机名");
    if (err == ESP_OK) {
        xSemaphoreTake(s_config_mutex, portMAX_DELAY);
        s_config.mdnsHost = next_host;
        xSemaphoreGive(s_config_mutex);
        idf_logf("mDNS 主机名已保存: http://%s.local", next_host.c_str());
    }
    xSemaphoreGive(s_persist_mutex);
    return err;
}

esp_err_t idf_config_save_email(bool enabled, const std::string& server, int port,
                                const std::string& user, const std::string& pass,
                                const std::string& send_to, bool preserve_blank_pass)
{
    std::string next_server = idf_util_trim_copy(server);
    std::string next_user = user;
    std::string next_pass = pass;
    std::string next_send_to = send_to;
    int next_port = (port > 0 && port <= 65535) ? port : 465;
    limit_utf8_bytes(next_server, 128);
    limit_utf8_bytes(next_user, 128);
    limit_utf8_bytes(next_pass, 256);
    limit_utf8_bytes(next_send_to, 256);

    nvs_handle_t nvs = 0;
    esp_err_t err = begin_field_save(&nvs);
    if (err != ESP_OK) return err;
    if (preserve_blank_pass && is_blank(next_pass)) {
        xSemaphoreTake(s_config_mutex, portMAX_DELAY);
        next_pass = s_config.smtpPass;
        xSemaphoreGive(s_config_mutex);
    }
    err = write_str(nvs, "smtpServer", next_server);
    if (err == ESP_OK) err = nvs_set_i32(nvs, "smtpPort", next_port);
    if (err == ESP_OK) err = write_str(nvs, "smtpUser", next_user);
    if (err == ESP_OK) err = write_str(nvs, "smtpPass", next_pass);
    if (err == ESP_OK) err = write_str(nvs, "smtpSendTo", next_send_to);
    if (err == ESP_OK) err = nvs_set_u8(nvs, "emailEn", enabled ? 1 : 0);
    err = commit_field_save(nvs, err, "邮件配置");
    if (err == ESP_OK) {
        xSemaphoreTake(s_config_mutex, portMAX_DELAY);
        s_config.smtpServer = next_server;
        s_config.smtpPort = next_port;
        s_config.smtpUser = next_user;
        s_config.smtpPass = next_pass;
        s_config.smtpSendTo = next_send_to;
        s_config.emailEnabled = enabled;
        xSemaphoreGive(s_config_mutex);
    }
    xSemaphoreGive(s_persist_mutex);
    return err;
}

static void normalize_push_channel_for_save(IdfPushChannel& ch, int index)
{
    ch.type = (ch.type >= 1 && ch.type <= 10) ? ch.type : 1;
    ch.url = idf_util_trim_copy(ch.url);
    ch.name = idf_util_trim_copy(ch.name);
    ch.key1 = idf_util_trim_copy(ch.key1);
    ch.key2 = idf_util_trim_copy(ch.key2);
    if (ch.name.empty()) ch.name = channel_default_name(index);
    if ((ch.type == 2 || ch.type == 6) && ch.key1.empty() && !ch.url.empty() && !looks_like_url(ch.url)) {
        ch.key1 = ch.url;
        ch.url.clear();
    }
    limit_utf8_bytes(ch.name, 64);
    limit_utf8_bytes(ch.url, 512);
    limit_utf8_bytes(ch.key1, 256);
    limit_utf8_bytes(ch.key2, 512);
    limit_utf8_bytes(ch.customBody, 1024);
}

esp_err_t idf_config_save_push(bool enabled, const IdfPushChannel channels[IDF_MAX_PUSH_CHANNELS])
{
    IdfPushChannel next[IDF_MAX_PUSH_CHANNELS];
    for (int i = 0; i < IDF_MAX_PUSH_CHANNELS; ++i) {
        next[i] = channels[i];
        normalize_push_channel_for_save(next[i], i);
    }

    nvs_handle_t nvs = 0;
    esp_err_t err = begin_field_save(&nvs);
    if (err != ESP_OK) return err;
    err = nvs_set_u8(nvs, "pushEn", enabled ? 1 : 0);
    if (err == ESP_OK) err = write_push_channels(nvs, next);
    err = commit_field_save(nvs, err, "推送通道");
    if (err == ESP_OK) {
        xSemaphoreTake(s_config_mutex, portMAX_DELAY);
        s_config.pushEnabled = enabled;
        for (int i = 0; i < IDF_MAX_PUSH_CHANNELS; ++i) s_config.pushChannels[i] = next[i];
        xSemaphoreGive(s_config_mutex);
    }
    xSemaphoreGive(s_persist_mutex);
    return err;
}

esp_err_t idf_config_save_filter(const std::string& admin_phone, const std::string& number_blacklist)
{
    std::string next_admin = admin_phone;
    std::string next_blacklist = number_blacklist;
    limit_utf8_bytes(next_admin, 64);
    limit_utf8_bytes(next_blacklist, 1024);

    nvs_handle_t nvs = 0;
    esp_err_t err = begin_field_save(&nvs);
    if (err != ESP_OK) return err;
    err = write_str(nvs, "adminPhone", next_admin);
    if (err == ESP_OK) err = write_str(nvs, "numBlkList", next_blacklist);
    err = commit_field_save(nvs, err, "权限与过滤");
    if (err == ESP_OK) {
        xSemaphoreTake(s_config_mutex, portMAX_DELAY);
        s_config.adminPhone = next_admin;
        s_config.numberBlackList = next_blacklist;
        xSemaphoreGive(s_config_mutex);
    }
    xSemaphoreGive(s_persist_mutex);
    return err;
}

esp_err_t idf_config_save_forward_rules(const std::string& rules)
{
    std::string next_rules = rules;
    limit_utf8_bytes(next_rules, 2048);
    esp_err_t valid = idf_config_validate_forward_rules(next_rules, nullptr);
    if (valid != ESP_OK) return valid;

    nvs_handle_t nvs = 0;
    esp_err_t err = begin_field_save(&nvs);
    if (err != ESP_OK) return err;
    err = write_str(nvs, "fwdRules", next_rules);
    err = commit_field_save(nvs, err, "转发规则");
    if (err == ESP_OK) {
        xSemaphoreTake(s_config_mutex, portMAX_DELAY);
        s_config.forwardRules = next_rules;
        xSemaphoreGive(s_config_mutex);
    }
    xSemaphoreGive(s_persist_mutex);
    return err;
}

esp_err_t idf_config_save_keepalive(bool enabled, int interval_days, uint8_t action,
                                    const std::string& target, const std::string& url,
                                    const std::string& profile)
{
    int next_days = interval_days;
    uint8_t next_action = action;
    std::string next_target = target;
    std::string next_url = url.empty() ? std::string(IDF_KEEPALIVE_DEFAULT_URL) : url;
    std::string next_profile = idf_util_trim_copy(profile);
    limit_utf8_bytes(next_target, 64);
    limit_utf8_bytes(next_url, 256);
    limit_utf8_bytes(next_profile, 64);

    nvs_handle_t nvs = 0;
    esp_err_t err = begin_field_save(&nvs);
    if (err != ESP_OK) return err;
    if (next_days < 1 || next_days > 3650 || next_action > 3) {
        xSemaphoreTake(s_config_mutex, portMAX_DELAY);
        if (next_days < 1 || next_days > 3650) next_days = s_config.kaIntervalDays;
        if (next_action > 3) next_action = s_config.kaAction <= 3 ? s_config.kaAction : 1;
        xSemaphoreGive(s_config_mutex);
    }
    err = nvs_set_u8(nvs, "kaEn", enabled ? 1 : 0);
    if (err == ESP_OK) err = nvs_set_i32(nvs, "kaDays", next_days);
    if (err == ESP_OK) err = nvs_set_u8(nvs, "kaAct", next_action);
    if (err == ESP_OK) err = write_str(nvs, "kaTarget", next_target);
    if (err == ESP_OK) err = write_str(nvs, "kaUrl", next_url);
    if (err == ESP_OK) err = write_str(nvs, "kaProfile", next_profile);
    err = commit_field_save(nvs, err, "保号任务");
    if (err == ESP_OK) {
        xSemaphoreTake(s_config_mutex, portMAX_DELAY);
        s_config.kaEnabled = enabled;
        s_config.kaIntervalDays = next_days;
        s_config.kaAction = next_action;
        s_config.kaTarget = next_target;
        s_config.kaUrl = next_url;
        s_config.kaProfile = next_profile;
        xSemaphoreGive(s_config_mutex);
    }
    xSemaphoreGive(s_persist_mutex);
    return err;
}

esp_err_t idf_config_save_system_schedule(bool reboot_enabled, int reboot_hour,
                                          bool hb_enabled, int hb_hour,
                                          bool sms_health_enabled, int sms_health_hour,
                                          bool sms_health_notify)
{
    int next_reboot_hour = clamp_int(reboot_hour, 0, 23);
    int next_hb_hour = clamp_int(hb_hour, 0, 23);
    int next_sms_health_hour = clamp_int(sms_health_hour, 0, 23);

    nvs_handle_t nvs = 0;
    esp_err_t err = begin_field_save(&nvs);
    if (err != ESP_OK) return err;
    err = nvs_set_u8(nvs, "rbEn", reboot_enabled ? 1 : 0);
    if (err == ESP_OK) err = nvs_set_i32(nvs, "rbHour", next_reboot_hour);
    if (err == ESP_OK) err = nvs_set_u8(nvs, "hbEn", hb_enabled ? 1 : 0);
    if (err == ESP_OK) err = nvs_set_i32(nvs, "hbHour", next_hb_hour);
    if (err == ESP_OK) err = nvs_set_u8(nvs, "smsHlthEn", sms_health_enabled ? 1 : 0);
    if (err == ESP_OK) err = nvs_set_i32(nvs, "smsHlthHr", next_sms_health_hour);
    if (err == ESP_OK) err = nvs_set_u8(nvs, "smsHlthNt", sms_health_notify ? 1 : 0);
    err = commit_field_save(nvs, err, "系统定时");
    if (err == ESP_OK) {
        xSemaphoreTake(s_config_mutex, portMAX_DELAY);
        s_config.rebootEnabled = reboot_enabled;
        s_config.rebootHour = next_reboot_hour;
        s_config.hbEnabled = hb_enabled;
        s_config.hbHour = next_hb_hour;
        s_config.smsHealthEnabled = sms_health_enabled;
        s_config.smsHealthHour = next_sms_health_hour;
        s_config.smsHealthNotify = sms_health_notify;
        xSemaphoreGive(s_config_mutex);
    }
    xSemaphoreGive(s_persist_mutex);
    return err;
}

bool idf_config_validate_sched_task(const IdfSchedTask& t, std::string* message)
{
    auto fail = [&](const char* text) { if (message) *message = text; return false; };
    if (t.startMinute < -1 || t.startMinute > 1439) return fail("任务发送时刻无效");
    if (t.replyTimeoutSec < 5 || t.replyTimeoutSec > 3600) return fail("回复超时应为 5–3600 秒");
    if (t.replySender.size() > 128 || t.replyBody.size() > 128) return fail("回复正则最长 128 字节");
    if (t.checkReply && t.action != 2) return fail("回复检测仅支持发送短信任务");
    if (t.checkReply && t.replySender.empty() && t.replyBody.empty()) return fail("至少填写一个回复正则");
    if (!t.checkReply) return true;
    for (const auto* pattern : {&t.replySender, &t.replyBody}) {
        if (pattern->empty()) continue;
        regex_t compiled;
        std::string translated;
        std::string trans_err;
        if (!idf_config_translate_regex(*pattern, translated, &trans_err)) {
            if (message) *message = "回复正则不支持: " + trans_err;
            return false;
        }
        if (regcomp(&compiled, translated.c_str(), REG_EXTENDED | REG_NOSUB) != 0)
            return fail("回复正则格式无效（使用 POSIX 扩展语法）");
        regfree(&compiled);
    }
    return true;
}

esp_err_t idf_config_save_sched_tasks(const IdfSchedTask tasks[IDF_MAX_SCHED_TASKS])
{
    for (int i = 0; i < IDF_MAX_SCHED_TASKS; ++i) {
        if (!idf_config_validate_sched_task(tasks[i])) return ESP_ERR_INVALID_ARG;
    }

    nvs_handle_t nvs = 0;
    esp_err_t err = begin_field_save(&nvs);
    if (err != ESP_OK) return err;

    // 必须在持有 s_persist_mutex 后再读 s_config.lastRun，避免覆盖后台调度器刚提交的新执行时间
    IdfSchedTask next[IDF_MAX_SCHED_TASKS];
    bool was_enabled[IDF_MAX_SCHED_TASKS] = {};
    uint32_t last_run[IDF_MAX_SCHED_TASKS] = {};
    xSemaphoreTake(s_config_mutex, portMAX_DELAY);
    for (int i = 0; i < IDF_MAX_SCHED_TASKS; ++i) {
        was_enabled[i] = s_config.schedTasks[i].enabled;
        last_run[i] = s_config.schedTasks[i].lastRun;
    }
    xSemaphoreGive(s_config_mutex);

    uint32_t now = static_cast<uint32_t>(time(nullptr));
    for (int i = 0; i < IDF_MAX_SCHED_TASKS; ++i) {
        next[i] = tasks[i];
        limit_utf8_bytes(next[i].name, 32);
        limit_utf8_bytes(next[i].profile, 64);
        next[i].intervalDays = clamp_int(next[i].intervalDays, 1, 3650);
        if (next[i].action > 3) next[i].action = 0;
        limit_utf8_bytes(next[i].target, 128);
        limit_utf8_bytes(next[i].payload, 128);
        next[i].lastRun = last_run[i];
        if (next[i].enabled && !was_enabled[i] && next[i].lastRun == 0 && now >= 1700000000u) {
            next[i].lastRun = now;
        }
    }

    err = write_sched_tasks(nvs, next);
    err = commit_field_save(nvs, err, "自定义定时任务");
    if (err == ESP_OK) {
        xSemaphoreTake(s_config_mutex, portMAX_DELAY);
        for (int i = 0; i < IDF_MAX_SCHED_TASKS; ++i) s_config.schedTasks[i] = next[i];
        xSemaphoreGive(s_config_mutex);
    }
    xSemaphoreGive(s_persist_mutex);
    return err;
}

esp_err_t idf_config_save_sim(bool data_enabled, bool roaming_enabled, const std::string& apn,
                              const std::string& operator_plmn, const std::string& phone_number,
                              const IdfSimCredential credentials[IDF_MAX_SIM_CREDENTIALS])
{
    std::string next_apn = apn;
    std::string next_operator = operator_plmn;
    std::string next_phone = phone_number;
    limit_utf8_bytes(next_apn, 96);
    limit_utf8_bytes(next_operator, 16);
    limit_utf8_bytes(next_phone, 64);
    IdfSimCredential next_credentials[IDF_MAX_SIM_CREDENTIALS];
    for (int i = 0; i < IDF_MAX_SIM_CREDENTIALS; ++i) {
        next_credentials[i] = credentials[i];
        if (next_credentials[i].iccid.empty()) {
            next_credentials[i] = IdfSimCredential();
            continue;
        }
        next_credentials[i].iccid = idf_normalize_iccid(next_credentials[i].iccid);
        if (next_credentials[i].iccid.empty() ||
            (!next_credentials[i].pin.empty() && !digits_only(next_credentials[i].pin, 4, 8)) ||
            (!next_credentials[i].puk.empty() && !digits_only(next_credentials[i].puk, 8, 8))) {
            return ESP_ERR_INVALID_ARG;
        }
        next_credentials[i].pinMaxAttempts = static_cast<uint8_t>(clamp_int(next_credentials[i].pinMaxAttempts, 1, 2));
        next_credentials[i].pukMaxAttempts = static_cast<uint8_t>(clamp_int(next_credentials[i].pukMaxAttempts, 1, 5));
        for (int j = 0; j < i; ++j) {
            if (next_credentials[j].iccid == next_credentials[i].iccid) return ESP_ERR_INVALID_ARG;
        }
    }

    nvs_handle_t nvs = 0;
    esp_err_t err = begin_field_save(&nvs);
    if (err != ESP_OK) return err;
    IdfSimSettingsView current = idf_config_get_sim_settings_view();
    for (int i = 0; i < IDF_MAX_SIM_CREDENTIALS; ++i) {
        if (next_credentials[i].iccid.empty()) continue;
        bool reset_pin = next_credentials[i].pinFailedAttempts == UINT8_MAX;
        bool reset_puk = next_credentials[i].pukFailedAttempts == UINT8_MAX;
        next_credentials[i].pinFailedAttempts = 0;
        next_credentials[i].pukFailedAttempts = 0;
        for (const auto& old : current.credentials) {
            if (old.iccid != next_credentials[i].iccid) continue;
            if (next_credentials[i].pin.empty()) next_credentials[i].pin = old.pin;
            if (next_credentials[i].puk.empty()) next_credentials[i].puk = old.puk;
            if (!reset_pin && next_credentials[i].pin == old.pin) next_credentials[i].pinFailedAttempts = old.pinFailedAttempts;
            if (!reset_puk && next_credentials[i].puk == old.puk) next_credentials[i].pukFailedAttempts = old.pukFailedAttempts;
            break;
        }
        next_credentials[i].pinFailedAttempts = std::min(next_credentials[i].pinFailedAttempts,
                                                          next_credentials[i].pinMaxAttempts);
        next_credentials[i].pukFailedAttempts = std::min(next_credentials[i].pukFailedAttempts,
                                                          next_credentials[i].pukMaxAttempts);
    }

    err = nvs_set_u8(nvs, "dataEn", data_enabled ? 1 : 0);
    if (err == ESP_OK) err = nvs_set_u8(nvs, "roamEn", roaming_enabled ? 1 : 0);
    if (err == ESP_OK) err = write_str(nvs, "apn", next_apn);
    if (err == ESP_OK) err = write_str(nvs, "opPlmn", next_operator);
    if (err == ESP_OK) err = write_str(nvs, "phoneNum", next_phone);
    if (err == ESP_OK) err = write_sim_credentials(nvs, next_credentials);
    err = commit_field_save(nvs, err, "蜂窝设置");
    if (err == ESP_OK) {
        xSemaphoreTake(s_config_mutex, portMAX_DELAY);
        s_config.dataEnabled = data_enabled;
        s_config.roamingEnabled = roaming_enabled;
        s_config.apn = next_apn;
        s_config.operatorPlmn = next_operator;
        s_config.phoneNumber = next_phone;
        for (int i = 0; i < IDF_MAX_SIM_CREDENTIALS; ++i) s_config.simCredentials[i] = next_credentials[i];
        xSemaphoreGive(s_config_mutex);
    }
    xSemaphoreGive(s_persist_mutex);
    return err;
}

esp_err_t idf_config_record_sim_unlock_result(const std::string& iccid, bool puk, bool success)
{
    const std::string key_iccid = idf_normalize_iccid(iccid);
    if (key_iccid.empty()) return ESP_ERR_INVALID_ARG;
    nvs_handle_t nvs = 0;
    esp_err_t err = begin_field_save(&nvs);
    if (err != ESP_OK) return err;
    // 直接锁内扫描 5 项凭据，避免在 8KB 栈的模组任务中全量深拷贝 IdfConfig
    int index = -1;
    uint8_t value = 0;
    xSemaphoreTake(s_config_mutex, portMAX_DELAY);
    for (int i = 0; i < IDF_MAX_SIM_CREDENTIALS; ++i) {
        if (s_config.simCredentials[i].iccid != key_iccid) continue;
        index = i;
        uint8_t old = puk ? s_config.simCredentials[i].pukFailedAttempts
                          : s_config.simCredentials[i].pinFailedAttempts;
        uint8_t limit = puk ? s_config.simCredentials[i].pukMaxAttempts
                            : s_config.simCredentials[i].pinMaxAttempts;
        value = success ? 0 : std::min<uint8_t>(static_cast<uint8_t>(old + 1), limit);
        break;
    }
    xSemaphoreGive(s_config_mutex);
    if (index < 0) {
        nvs_close(nvs);
        xSemaphoreGive(s_persist_mutex);
        return ESP_ERR_NOT_FOUND;
    }
    char key[20];
    snprintf(key, sizeof(key), "sim%d%sFail", index, puk ? "Puk" : "Pin");
    err = nvs_set_u8(nvs, key, value);
    err = commit_field_save(nvs, err, "SIM 解锁计数");
    if (err == ESP_OK) {
        xSemaphoreTake(s_config_mutex, portMAX_DELAY);
        if (s_config.simCredentials[index].iccid == key_iccid) {
            if (puk) s_config.simCredentials[index].pukFailedAttempts = value;
            else s_config.simCredentials[index].pinFailedAttempts = value;
        }
        xSemaphoreGive(s_config_mutex);
    }
    xSemaphoreGive(s_persist_mutex);
    return err;
}

IdfConfig idf_config_get(void)
{
    return config_snapshot();
}

static bool email_configured_locked()
{
    return !s_config.smtpServer.empty() && !s_config.smtpUser.empty() &&
           !s_config.smtpPass.empty() && !s_config.smtpSendTo.empty();
}

static int enabled_push_count_locked()
{
    int count = 0;
    for (const auto& ch : s_config.pushChannels) {
        if (ch.enabled) ++count;
    }
    return count;
}

IdfConfigStatusView idf_config_get_status_view(void)
{
    IdfConfigStatusView view;
    if (ensure_config_mutex() != ESP_OK) return view;
    xSemaphoreTake(s_config_mutex, portMAX_DELAY);
    view.tzOffsetMin = s_config.tzOffsetMin;
    view.dataEnabled = s_config.dataEnabled;
    view.emailEnabled = s_config.emailEnabled;
    view.pushEnabled = s_config.pushEnabled;
    view.adminPhone = s_config.adminPhone;
    view.phoneNumber = s_config.phoneNumber;
    view.apn = s_config.apn;
    // 一次持锁取齐 /status 所需派生值：既省两次锁往返，也保证同一快照内自洽
    view.emailConfigured = email_configured_locked();
    view.pushEnabledCount = enabled_push_count_locked();
    xSemaphoreGive(s_config_mutex);
    return view;
}

IdfConfigWebView idf_config_get_web_view(void)
{
    IdfConfigWebView view;
    if (ensure_config_mutex() != ESP_OK) return view;
    xSemaphoreTake(s_config_mutex, portMAX_DELAY);
    view.webUser = s_config.webUser;
    view.webPass = s_config.webPass;
    view.smtpServer = s_config.smtpServer;
    view.smtpPort = s_config.smtpPort;
    view.smtpUser = s_config.smtpUser;
    view.smtpPass = s_config.smtpPass;
    view.smtpSendTo = s_config.smtpSendTo;
    view.adminPhone = s_config.adminPhone;
    view.numberBlackList = s_config.numberBlackList;
    view.forwardRules = s_config.forwardRules;
    view.emailEnabled = s_config.emailEnabled;
    view.pushEnabled = s_config.pushEnabled;
    view.ntpServer = s_config.ntpServer;
    view.mdnsHost = s_config.mdnsHost;
    view.tzOffsetMin = s_config.tzOffsetMin;
    view.rebootEnabled = s_config.rebootEnabled;
    view.rebootHour = s_config.rebootHour;
    view.hbEnabled = s_config.hbEnabled;
    view.hbHour = s_config.hbHour;
    view.smsHealthEnabled = s_config.smsHealthEnabled;
    view.smsHealthHour = s_config.smsHealthHour;
    view.smsHealthNotify = s_config.smsHealthNotify;
    view.dataEnabled = s_config.dataEnabled;
    view.roamingEnabled = s_config.roamingEnabled;
    view.apn = s_config.apn;
    view.phoneNumber = s_config.phoneNumber;
    view.operatorPlmn = s_config.operatorPlmn;
    view.kaProfile = s_config.kaProfile;
    view.netLedEnabled = s_config.netLedEnabled;
    view.callNotifyEnabled = s_config.callNotifyEnabled;
    view.wifiTxPowerQuarterDbm = s_config.wifiTxPowerQuarterDbm;
    for (int i = 0; i < IDF_MAX_WIFI_NETWORKS; ++i) {
        view.wifiNetworks[i].ssid = s_config.wifiNetworks[i].ssid;
        view.wifiNetworks[i].passSet = !s_config.wifiNetworks[i].pass.empty();
    }
    for (int i = 0; i < IDF_MAX_SIM_CREDENTIALS; ++i) {
        const IdfSimCredential& item = s_config.simCredentials[i];
        view.simCredentials[i].iccid = item.iccid;
        view.simCredentials[i].pinSet = !item.pin.empty();
        view.simCredentials[i].pukSet = !item.puk.empty();
        view.simCredentials[i].pinMaxAttempts = item.pinMaxAttempts;
        view.simCredentials[i].pukMaxAttempts = item.pukMaxAttempts;
        view.simCredentials[i].pinFailedAttempts = item.pinFailedAttempts;
        view.simCredentials[i].pukFailedAttempts = item.pukFailedAttempts;
    }
    view.emailConfigured = email_configured_locked();
    for (int i = 0; i < IDF_MAX_PUSH_CHANNELS; ++i) {
        view.pushChannels[i] = s_config.pushChannels[i];
    }
    view.pushEnabledCount = enabled_push_count_locked();
    xSemaphoreGive(s_config_mutex);
    return view;
}

IdfKeepaliveRunView idf_config_get_keepalive_run_view(void)
{
    IdfKeepaliveRunView view;
    if (ensure_config_mutex() != ESP_OK) return view;
    xSemaphoreTake(s_config_mutex, portMAX_DELAY);
    view.kaEnabled = s_config.kaEnabled;
    view.kaIntervalDays = s_config.kaIntervalDays;
    view.kaAction = s_config.kaAction;
    view.kaTarget = s_config.kaTarget;
    view.kaUrl = s_config.kaUrl;
    view.kaProfile = s_config.kaProfile;
    view.kaLastTime = s_config.kaLastTime;
    view.tzOffsetMin = s_config.tzOffsetMin;
    view.emailEnabled = s_config.emailEnabled;
    view.dataEnabled = s_config.dataEnabled;
    view.apn = s_config.apn;
    xSemaphoreGive(s_config_mutex);
    return view;
}

IdfSchedRunView idf_config_get_sched_run_view(int index)
{
    IdfSchedRunView view;
    if (index < 0 || index >= IDF_MAX_SCHED_TASKS) return view;
    if (ensure_config_mutex() != ESP_OK) return view;
    xSemaphoreTake(s_config_mutex, portMAX_DELAY);
    view.valid = true;
    view.task = s_config.schedTasks[index];
    view.kaUrl = s_config.kaUrl;
    view.tzOffsetMin = s_config.tzOffsetMin;
    view.emailEnabled = s_config.emailEnabled;
    view.emailConfigured = email_configured_locked();
    view.dataEnabled = s_config.dataEnabled;
    view.apn = s_config.apn;
    xSemaphoreGive(s_config_mutex);
    return view;
}

IdfSimSettingsView idf_config_get_sim_settings_view(void)
{
    IdfSimSettingsView view;
    if (ensure_config_mutex() != ESP_OK) return view;
    xSemaphoreTake(s_config_mutex, portMAX_DELAY);
    view.dataEnabled = s_config.dataEnabled;
    view.roamingEnabled = s_config.roamingEnabled;
    view.apn = s_config.apn;
    view.operatorPlmn = s_config.operatorPlmn;
    for (int i = 0; i < IDF_MAX_SIM_CREDENTIALS; ++i) view.credentials[i] = s_config.simCredentials[i];
    xSemaphoreGive(s_config_mutex);
    return view;
}

IdfSimUnlockView idf_config_get_sim_unlock_view(const std::string& iccid)
{
    IdfSimUnlockView view;
    const std::string key_iccid = idf_normalize_iccid(iccid);
    if (key_iccid.empty()) return view;
    if (ensure_config_mutex() != ESP_OK) return view;
    xSemaphoreTake(s_config_mutex, portMAX_DELAY);
    for (const auto& item : s_config.simCredentials) {
        if (item.iccid == key_iccid) {
            view.found = true;
            view.credential = item;
            break;
        }
    }
    xSemaphoreGive(s_config_mutex);
    return view;
}

IdfSmsProcessView idf_config_get_sms_process_view(void)
{
    IdfSmsProcessView view;
    if (ensure_config_mutex() != ESP_OK) return view;
    xSemaphoreTake(s_config_mutex, portMAX_DELAY);
    view.adminPhone = s_config.adminPhone;
    view.numberBlackList = s_config.numberBlackList;
    view.tzOffsetMin = s_config.tzOffsetMin;
    xSemaphoreGive(s_config_mutex);
    return view;
}

IdfPushForwardView idf_config_get_push_forward_view(void)
{
    IdfPushForwardView view;
    if (ensure_config_mutex() != ESP_OK) return view;
    xSemaphoreTake(s_config_mutex, portMAX_DELAY);
    view.forwardRules = s_config.forwardRules;
    view.pushEnabled = s_config.pushEnabled;
    view.emailEnabled = s_config.emailEnabled;
    view.emailConfigured = email_configured_locked();
    for (int i = 0; i < IDF_MAX_PUSH_CHANNELS; ++i) view.pushChannels[i] = s_config.pushChannels[i];
    xSemaphoreGive(s_config_mutex);
    return view;
}

IdfPushNotifyView idf_config_get_push_notify_view(void)
{
    IdfPushNotifyView view;
    if (ensure_config_mutex() != ESP_OK) return view;
    xSemaphoreTake(s_config_mutex, portMAX_DELAY);
    view.pushEnabled = s_config.pushEnabled;
    view.tzOffsetMin = s_config.tzOffsetMin;
    for (int i = 0; i < IDF_MAX_PUSH_CHANNELS; ++i) view.pushChannels[i] = s_config.pushChannels[i];
    xSemaphoreGive(s_config_mutex);
    return view;
}

IdfEmailSettingsView idf_config_get_email_settings_view(void)
{
    IdfEmailSettingsView view;
    if (ensure_config_mutex() != ESP_OK) return view;
    xSemaphoreTake(s_config_mutex, portMAX_DELAY);
    view.emailEnabled = s_config.emailEnabled;
    view.emailConfigured = email_configured_locked();
    view.smtpServer = s_config.smtpServer;
    view.smtpPort = s_config.smtpPort;
    view.smtpUser = s_config.smtpUser;
    view.smtpPass = s_config.smtpPass;
    view.smtpSendTo = s_config.smtpSendTo;
    xSemaphoreGive(s_config_mutex);
    return view;
}

IdfSchedulerView idf_config_get_scheduler_view(void)
{
    IdfSchedulerView view;
    if (ensure_config_mutex() != ESP_OK) return view;
    xSemaphoreTake(s_config_mutex, portMAX_DELAY);
    view.kaEnabled = s_config.kaEnabled;
    view.kaIntervalDays = s_config.kaIntervalDays;
    view.kaLastTime = s_config.kaLastTime;
    view.tzOffsetMin = s_config.tzOffsetMin;
    view.rebootEnabled = s_config.rebootEnabled;
    view.rebootHour = s_config.rebootHour;
    view.hbEnabled = s_config.hbEnabled;
    view.hbHour = s_config.hbHour;
    view.smsHealthEnabled = s_config.smsHealthEnabled;
    view.smsHealthHour = s_config.smsHealthHour;
    view.smsHealthNotify = s_config.smsHealthNotify;
    view.emailEnabled = s_config.emailEnabled;
    for (int i = 0; i < IDF_MAX_SCHED_TASKS; ++i) view.schedTasks[i] = s_config.schedTasks[i];
    xSemaphoreGive(s_config_mutex);
    return view;
}

bool idf_config_get_push_channel(uint8_t channel, IdfPushChannel& out)
{
    if (channel >= IDF_MAX_PUSH_CHANNELS) return false;
    if (ensure_config_mutex() != ESP_OK) return false;
    xSemaphoreTake(s_config_mutex, portMAX_DELAY);
    out = s_config.pushChannels[channel];
    xSemaphoreGive(s_config_mutex);
    return true;
}

// 以下布尔/小字段访问器都在锁内直接求值：全量快照要深拷贝 42 个 std::string，
// 在每个 HTTP 请求上都做一次会造成持续的堆分配抖动与碎片化
std::vector<IdfWifiNetwork> idf_config_get_wifi_networks(void)
{
    std::vector<IdfWifiNetwork> nets;
    if (ensure_config_mutex() != ESP_OK) return nets;
    nets.reserve(IDF_MAX_WIFI_NETWORKS);
    xSemaphoreTake(s_config_mutex, portMAX_DELAY);
    for (int i = 0; i < IDF_MAX_WIFI_NETWORKS; ++i) {
        if (!s_config.wifiNetworks[i].ssid.empty()) nets.push_back(s_config.wifiNetworks[i]);
    }
    xSemaphoreGive(s_config_mutex);
    return nets;
}

int idf_config_wifi_network_count(void)
{
    if (ensure_config_mutex() != ESP_OK) return 0;
    xSemaphoreTake(s_config_mutex, portMAX_DELAY);
    int count = 0;
    for (int i = 0; i < IDF_MAX_WIFI_NETWORKS; ++i) {
        if (!s_config.wifiNetworks[i].ssid.empty()) ++count;
    }
    xSemaphoreGive(s_config_mutex);
    return count;
}

bool idf_config_net_led_enabled(void)
{
    if (ensure_config_mutex() != ESP_OK) return true;
    xSemaphoreTake(s_config_mutex, portMAX_DELAY);
    bool on = s_config.netLedEnabled;
    xSemaphoreGive(s_config_mutex);
    return on;
}

bool idf_config_call_notify_enabled(void)
{
    if (ensure_config_mutex() != ESP_OK) return true;
    xSemaphoreTake(s_config_mutex, portMAX_DELAY);
    bool on = s_config.callNotifyEnabled;
    xSemaphoreGive(s_config_mutex);
    return on;
}

// 时区/NTP 窄访问器：SNTP 同步回调跑在 tiT(lwip) 任务、事件回调跑在系统事件任务，
// 两者栈都很小(约 3.5KB / 4KB)。全量 idf_config_get() 会把含多个定时任务的大 IdfConfig
// 深拷贝上这些小栈——任务数上调后直接爆栈(Stack protection fault)。这里只锁内取所需字段。
int idf_config_get_tz_offset(void)
{
    if (ensure_config_mutex() != ESP_OK) return 480;
    xSemaphoreTake(s_config_mutex, portMAX_DELAY);
    int tz = s_config.tzOffsetMin;
    xSemaphoreGive(s_config_mutex);
    return tz;
}

std::string idf_config_get_ntp_server(void)
{
    if (ensure_config_mutex() != ESP_OK) return std::string();
    xSemaphoreTake(s_config_mutex, portMAX_DELAY);
    std::string server = s_config.ntpServer;
    xSemaphoreGive(s_config_mutex);
    return server;
}

void idf_config_copy_mdns_host(char* out, size_t cap)
{
    if (!out || cap == 0) return;
    out[0] = '\0';
    if (ensure_config_mutex() != ESP_OK) {
        snprintf(out, cap, "sms");
        return;
    }
    xSemaphoreTake(s_config_mutex, portMAX_DELAY);
    snprintf(out, cap, "%s", s_config.mdnsHost.c_str());
    xSemaphoreGive(s_config_mutex);
    if (out[0] == '\0') snprintf(out, cap, "sms");
}

bool idf_config_email_configured(void)
{
    if (ensure_config_mutex() != ESP_OK) return false;
    xSemaphoreTake(s_config_mutex, portMAX_DELAY);
    bool ok = email_configured_locked();
    xSemaphoreGive(s_config_mutex);
    return ok;
}

// 常数时间比对：逐字节累积差异，不因首字节不匹配提前返回，避免计时侧信道
static bool timing_safe_equals(const std::string& expected, const char* actual)
{
    size_t actual_len = strlen(actual);
    unsigned char diff = (expected.size() == actual_len) ? 0 : 1;
    for (size_t i = 0; i < expected.size(); ++i) {
        unsigned char b = actual_len ? static_cast<unsigned char>(actual[i % actual_len]) : 0;
        diff |= static_cast<unsigned char>(expected[i]) ^ b;
    }
    return diff == 0;
}

bool idf_config_check_web_auth(const char* user, const char* pass)
{
    if (!user || !pass) return false;
    if (ensure_config_mutex() != ESP_OK) return false;
    xSemaphoreTake(s_config_mutex, portMAX_DELAY);
    bool user_ok = timing_safe_equals(s_config.webUser, user);
    bool pass_ok = timing_safe_equals(s_config.webPass, pass);
    xSemaphoreGive(s_config_mutex);
    return user_ok && pass_ok;
}
