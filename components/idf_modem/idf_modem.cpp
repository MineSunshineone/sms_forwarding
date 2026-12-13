#include "idf_iccid.h"
#include "idf_modem.h"
#include "idf_modem_sampling.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <atomic>

#include "driver/gpio.h"
#include "driver/uart.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "idf_log.h"
#include "idf_util.h"
#include "nvs.h"
#include "sdkconfig.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"

#ifndef CONFIG_SMS_MODEM_UART_TXD
#define CONFIG_SMS_MODEM_UART_TXD 3
#endif
#ifndef CONFIG_SMS_MODEM_UART_RXD
#define CONFIG_SMS_MODEM_UART_RXD 4
#endif
#ifndef CONFIG_SMS_MODEM_EN_PIN
#define CONFIG_SMS_MODEM_EN_PIN 5
#endif

static const char* TAG = "idf_modem";

static constexpr uart_port_t MODEM_UART = UART_NUM_1;
static constexpr gpio_num_t MODEM_TXD = static_cast<gpio_num_t>(CONFIG_SMS_MODEM_UART_TXD);
static constexpr gpio_num_t MODEM_RXD = static_cast<gpio_num_t>(CONFIG_SMS_MODEM_UART_RXD);
static constexpr gpio_num_t MODEM_EN = static_cast<gpio_num_t>(CONFIG_SMS_MODEM_EN_PIN);
static constexpr int MODEM_BAUD = 115200;
static constexpr int UART_RX_BUF = 4096;
static constexpr int MODEM_POWERDOWN_MS = 1200;
static constexpr int MODEM_POWERUP_MIN_MS = 1500;
static constexpr int MODEM_POWERUP_MAX_MS = 6000;
static constexpr uint32_t CELLULAR_KEEPALIVE_MIN_BYTES = 48UL * 1024UL;
static constexpr uint32_t CELLULAR_HTTP_TIMEOUT_MS = 90000UL;
static constexpr uint32_t CELLULAR_PDP_READY_TIMEOUT_MS = 12000UL;
static constexpr uint32_t MODEM_DATA_MODE_RETRY_GAP_MS = 10000UL;
static constexpr uint8_t MODEM_DATA_MODE_RETRY_MAX = 3;
// SIM 锁状态与身份字段首次缺失时快速补采，连续无变化后逐步退避；既照顾启动较慢的卡，
// 也避免不支持 ICCID/COPS/CNUM 等命令的卡长期高频占用 AT 通道。
static constexpr uint32_t MODEM_RETRY_DELAYS_MS[] = {
    30000UL, 60000UL, 120000UL, 300000UL, 600000UL,
};
static constexpr size_t MODEM_RETRY_DELAY_COUNT =
    sizeof(MODEM_RETRY_DELAYS_MS) / sizeof(MODEM_RETRY_DELAYS_MS[0]);

static constexpr uint32_t modem_retry_delay_ms(uint8_t level)
{
    size_t index = level < MODEM_RETRY_DELAY_COUNT ? level : MODEM_RETRY_DELAY_COUNT - 1;
    return MODEM_RETRY_DELAYS_MS[index];
}
static_assert(modem_retry_delay_ms(0) == 30000UL, "首次补采应在 30 秒后执行");
static_assert(modem_retry_delay_ms(99) == 600000UL, "补采退避上限应为 10 分钟");
// 用户显式刷新概览模组信息后才做展示型采样：启动期不主动读取身份/信号；
// 采样仍受 at_channel_idle 门控，不与收发/保号抢 AT 通道
static constexpr uint32_t SIGNAL_INTERVAL_WEB_MS = 10000UL;
static constexpr uint32_t SIGNAL_DETAIL_INTERVAL_WEB_MS = 30000UL;
static constexpr uint32_t SIM_CHECK_INTERVAL_MS = 15000UL;  // SIM 热插拔检测轮询间隔
static constexpr uint32_t SIM_STARTUP_WAIT_MS = 8000UL;  // 启动/重启后等待 SIM 初始化稳定的窗口
static constexpr int64_t WEB_POLL_ACTIVE_WINDOW_US = 15LL * 1000LL * 1000LL;
static constexpr size_t URC_BUFFER_MAX = 8192;

static SemaphoreHandle_t s_at_mutex = nullptr;
static SemaphoreHandle_t s_status_mutex = nullptr;
static SemaphoreHandle_t s_urc_mutex = nullptr;
// UART 驱动事件队列：URC 一到就唤醒模组任务抓取，替代固定 500ms 轮询延时
static QueueHandle_t s_uart_evt_queue = nullptr;
// 模组事件信号：新 URC 入缓冲/网页短信入队时唤醒短信任务，消除轮询等待
static SemaphoreHandle_t s_event_sem = nullptr;
static IdfModemStatus s_status;
static std::string s_urc_buffer;
// 普通 AT 响应与异步 URC 共用 UART。按行持续提取短信/来电 URC，避免 +CMT 头和
// 后续 PDU 落在两个读取周期时，PDU 被误吞进下一条 AT 响应。
static std::string s_uart_line_carry;
static int64_t s_uart_line_started_us = 0;
static bool s_uart_wait_cmt_pdu = false;
static int64_t s_uart_wait_cmt_until_us = 0;
static bool s_started = false;
static std::atomic<int> s_reset_request{0};  // 1=AT软重启，2=EN硬重启；由模组任务执行
static std::atomic<uint32_t> s_reset_completed_seq{0};  // 每次重启流程结束递增，消除 phase 竞态
static bool s_data_mode_retry_pending = false;
static uint8_t s_data_mode_retry_count = 0;
static TickType_t s_next_data_mode_retry = 0;
static bool s_cgact_deactivate_detaches = false;  // 检测到 CGACT=0,1 导致去附着后本轮不再重复下发
static std::atomic<int> s_logged_sms_storage_code{-1};  // -1=未知，0=MT，1=ME，2=SM
static bool s_identity_static_attempted = false;
static bool s_identity_network_attempted = false;
static std::atomic<int64_t> s_last_web_poll_us{-WEB_POLL_ACTIVE_WINDOW_US};
static IdfModemSampling s_status_sampling;
static std::atomic<uint32_t> s_esim_operation_depth{0};
static std::atomic<int> s_sim_unlock_request{0};  // 1=重查/自动 PIN，2=用户确认后的单次 PUK
static std::string s_last_pin_attempt_key;

void idf_modem_signal_event(void);

static void cleanup_start_resources()
{
    if (s_at_mutex) {
        vSemaphoreDelete(s_at_mutex);
        s_at_mutex = nullptr;
    }
    if (s_status_mutex) {
        vSemaphoreDelete(s_status_mutex);
        s_status_mutex = nullptr;
    }
    if (s_urc_mutex) {
        vSemaphoreDelete(s_urc_mutex);
        s_urc_mutex = nullptr;
    }
    if (s_event_sem) {
        vSemaphoreDelete(s_event_sem);
        s_event_sem = nullptr;
    }
    s_urc_buffer.clear();
    s_uart_line_carry.clear();
    s_uart_wait_cmt_pdu = false;
    s_uart_wait_cmt_until_us = 0;
}

static bool parse_long_token(const std::string& value, long& out)
{
    std::string text = idf_util_trim_copy(value);
    if (text.empty()) return false;
    errno = 0;
    char* end = nullptr;
    long parsed = strtol(text.c_str(), &end, 10);
    if (end == text.c_str() || errno == ERANGE) return false;
    while (*end && isspace(static_cast<unsigned char>(*end))) ++end;
    if (*end != '\0') return false;
    out = parsed;
    return true;
}

static bool parse_comma_longs(const std::string& text, long* values, int max_values, int& count)
{
    count = 0;
    size_t start = 0;
    while (start < text.size() && count < max_values) {
        size_t comma = text.find(',', start);
        std::string part = text.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
        part = idf_util_trim_copy(part);
        long value = 0;
        if (part.empty() || !parse_long_token(part, value)) return false;
        values[count++] = value;
        if (comma == std::string::npos) break;
        start = comma + 1;
    }
    return count > 0;
}

// tick 回绕安全的超时窗口：`now + timeout` 在 49.7 天(1000Hz tick)回绕时会溢出，
// 使 `now < deadline` 永远为假，所有 AT 读循环瞬间退出。统一改用无符号差值判断。
struct TickDeadline {
    TickType_t start;
    TickType_t span;
    explicit TickDeadline(uint32_t ms) : start(xTaskGetTickCount()), span(pdMS_TO_TICKS(ms)) {}
    bool expired() const { return static_cast<TickType_t>(xTaskGetTickCount() - start) >= span; }
    void restart(uint32_t ms) { start = xTaskGetTickCount(); span = pdMS_TO_TICKS(ms); }
};

// AT 最终结果码：1=OK，-1=ERROR/+CMS ERROR/+CME ERROR(27.005/27.007 定义的失败终结码)，0=未结束。
// 不要求末尾必须再跟 CRLF：部分长命令的最后一个 UART 块可能恰好止于 "OK"。
static int at_final_result(const std::string& resp)
{
    size_t pos = 0;
    while (pos < resp.size()) {
        size_t end = resp.find_first_of("\r\n", pos);
        if (end == std::string::npos) end = resp.size();
        std::string line = idf_util_trim_copy(resp.substr(pos, end - pos));
        if (line == "OK") return 1;
        if (line == "ERROR" || line.rfind("+CMS ERROR", 0) == 0 ||
            line.rfind("+CME ERROR", 0) == 0) return -1;
        pos = end;
        while (pos < resp.size() && (resp[pos] == '\r' || resp[pos] == '\n')) ++pos;
    }
    return 0;
}

static bool has_cmgs_result(const std::string& resp)
{
    size_t pos = resp.find("+CMGS:");
    if (pos == std::string::npos) return false;
    pos += strlen("+CMGS:");
    while (pos < resp.size() && isspace(static_cast<unsigned char>(resp[pos]))) ++pos;
    if (pos >= resp.size() || !isdigit(static_cast<unsigned char>(resp[pos]))) return false;
    while (pos < resp.size() && isdigit(static_cast<unsigned char>(resp[pos]))) ++pos;
    return true;
}

// 取包含 token 的那一整行(不同 URC 混在同一段响应里时不能只取"第一有效行")
static std::string line_containing(const std::string& resp, size_t pos)
{
    size_t start = resp.rfind('\n', pos);
    start = (start == std::string::npos) ? 0 : start + 1;
    size_t end = resp.find('\n', pos);
    if (end == std::string::npos) end = resp.size();
    std::string line = resp.substr(start, end - start);
    return idf_util_trim_copy(line);
}

static bool line_is_payload(const std::string& line, const char* cmd)
{
    if (line.empty() || line == "OK" || line == "ERROR") return false;
    if (cmd && line == cmd) return false;
    return true;
}

static std::string first_payload_line(const std::string& resp, const char* cmd = nullptr)
{
    size_t pos = 0;
    while (pos < resp.size()) {
        size_t end = resp.find('\n', pos);
        if (end == std::string::npos) end = resp.size();
        std::string line = idf_util_trim_copy(resp.substr(pos, end - pos));
        if (line_is_payload(line, cmd)) return line;
        pos = end + 1;
    }
    return {};
}

static std::string first_digits_line(const std::string& resp, size_t min_len, size_t max_len)
{
    size_t pos = 0;
    while (pos < resp.size()) {
        size_t end = resp.find('\n', pos);
        if (end == std::string::npos) end = resp.size();
        std::string line = idf_util_trim_copy(resp.substr(pos, end - pos));
        bool digits = !line.empty();
        for (char ch : line) digits = digits && isdigit(static_cast<unsigned char>(ch));
        if (digits && line.size() >= min_len && line.size() <= max_len) return line;
        pos = end + 1;
    }
    return {};
}

static std::string first_digit_run(const std::string& resp, size_t min_len, size_t max_len)
{
    size_t start = std::string::npos;
    for (size_t i = 0; i <= resp.size(); ++i) {
        bool digit = i < resp.size() && isdigit(static_cast<unsigned char>(resp[i]));
        if (digit && start == std::string::npos) {
            start = i;
        } else if (!digit && start != std::string::npos) {
            size_t len = i - start;
            if (len >= min_len && len <= max_len) return resp.substr(start, len);
            start = std::string::npos;
        }
    }
    return {};
}

static bool is_iccid_text(const std::string& value)
{
    return !idf_normalize_iccid(value).empty();
}

static bool is_imei_text(const std::string& value)
{
    if (value.size() < 14 || value.size() > 17) return false;
    for (char ch : value) {
        if (!isdigit(static_cast<unsigned char>(ch))) return false;
    }
    return true;
}

static std::string parse_imei_response(const std::string& resp)
{
    size_t pos = 0;
    while (pos < resp.size()) {
        size_t end = resp.find('\n', pos);
        if (end == std::string::npos) end = resp.size();
        std::string line = idf_util_trim_copy(resp.substr(pos, end - pos));
        std::string candidate;
        if (line.rfind("+CGSN:", 0) == 0 || line.rfind("+GSN:", 0) == 0) {
            candidate = idf_util_trim_copy(line.substr(line.find(':') + 1));
            if (candidate.size() >= 2U && candidate.front() == '"' && candidate.back() == '"') {
                candidate = candidate.substr(1, candidate.size() - 2U);
            }
        } else if (is_imei_text(line)) {
            candidate = line;
        }
        if (is_imei_text(candidate)) return candidate;
        pos = end + 1U;
    }
    return {};
}

static bool is_imsi_text(const std::string& value)
{
    if (value.size() < 14 || value.size() > 16) return false;
    for (char ch : value) {
        if (!isdigit(static_cast<unsigned char>(ch))) return false;
    }
    return true;
}

static std::string first_quoted(const std::string& line, size_t start = 0)
{
    size_t q1 = line.find('"', start);
    if (q1 == std::string::npos) return {};
    size_t q2 = line.find('"', q1 + 1);
    if (q2 == std::string::npos) return {};
    return line.substr(q1 + 1, q2 - q1 - 1);
}

static void set_phase(const char* phase)
{
    if (xSemaphoreTake(s_status_mutex, pdMS_TO_TICKS(200)) == pdTRUE) {
        s_status.phase = phase;
        if (strcmp(phase, "powering") == 0 || strcmp(phase, "failed") == 0) {
            s_status.atReady = false;
            s_status.modemReady = false;
        } else if (strcmp(phase, "at_ready") == 0 || strcmp(phase, "registering") == 0 ||
                   strcmp(phase, "sim_locked") == 0) {
            s_status.atReady = true;
            s_status.modemReady = false;
        } else if (strcmp(phase, "ready") == 0) {
            s_status.atReady = true;
            s_status.modemReady = true;
        }
        xSemaphoreGive(s_status_mutex);
    }
}

static void update_status(const IdfModemStatus& patch, bool identity = false, bool signal = false)
{
    if (xSemaphoreTake(s_status_mutex, pdMS_TO_TICKS(500)) != pdTRUE) return;
    s_status.started = patch.started || s_status.started;
    bool phase_patch = !patch.phase.empty() && patch.phase != "off";
    if (phase_patch) {
        s_status.phase = patch.phase;
        if (patch.phase == "powering" || patch.phase == "failed") {
            s_status.atReady = false;
            s_status.modemReady = false;
        } else if (patch.phase == "at_ready" || patch.phase == "registering" || patch.phase == "sim_locked") {
            s_status.atReady = true;
            s_status.modemReady = false;
        } else if (patch.phase == "ready") {
            s_status.atReady = true;
            s_status.modemReady = true;
        }
    }
    if (patch.atReady) s_status.atReady = true;
    bool carries_registration = patch.ceregStat >= 0 || patch.modemReady ||
                                patch.phase == "ready" || patch.phase == "registering" ||
                                patch.phase == "sim_locked" || patch.phase == "failed";
    if (carries_registration) s_status.modemReady = patch.modemReady;
    if (patch.ceregStat >= 0) s_status.ceregStat = patch.ceregStat;
    if (patch.csq >= 0) s_status.csq = patch.csq;
    if (patch.csq >= 0 || patch.ber != 99) s_status.ber = patch.ber;
    if (patch.rsrp != 999) s_status.rsrp = patch.rsrp;
    if (patch.rsrq != 999) s_status.rsrq = patch.rsrq;
    if (patch.sinr != 999) s_status.sinr = patch.sinr;
    if (!patch.mfr.empty()) s_status.mfr = patch.mfr;
    if (!patch.model.empty()) s_status.model = patch.model;
    if (!patch.fwver.empty()) s_status.fwver = patch.fwver;
    if (!patch.imei.empty() && is_imei_text(patch.imei)) s_status.imei = patch.imei;
    if (!patch.iccid.empty() && is_iccid_text(patch.iccid)) s_status.iccid = idf_normalize_iccid(patch.iccid);
    if (!patch.imsi.empty() && is_imsi_text(patch.imsi)) s_status.imsi = patch.imsi;
    if (!patch.operatorName.empty()) s_status.operatorName = patch.operatorName;
    if (!patch.apnSim.empty()) s_status.apnSim = patch.apnSim;
    if (!patch.cellIp.empty()) s_status.cellIp = patch.cellIp;
    if (!patch.phone.empty()) s_status.phone = patch.phone;
    if (patch.simState != "unknown") {
        s_status.simState = patch.simState;
        s_status.simCredentialMatched = patch.simCredentialMatched;
        s_status.simUnlockMessage = patch.simUnlockMessage;
    }
    if (identity) s_status.identityFresh = true;
    if (signal) s_status.signalFresh = true;
    xSemaphoreGive(s_status_mutex);
}

static bool startup_info_complete(void)
{
    bool complete = false;
    if (xSemaphoreTake(s_status_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        complete = s_status.signalFresh &&
                   s_status.identityFresh &&
                   !s_status.mfr.empty() &&
                   !s_status.model.empty() &&
                   !s_status.fwver.empty() &&
                   is_imei_text(s_status.imei) &&
                   is_iccid_text(s_status.iccid) &&
                   is_imsi_text(s_status.imsi) &&
                   !s_status.operatorName.empty() &&
                   s_identity_network_attempted;
        xSemaphoreGive(s_status_mutex);
    }
    return complete;
}

// ICCID/运营商等字段可能被 SIM 或网络长期拒绝返回；完成一轮采样后即可进入 ready，
// 缺失字段仍由 startup_info_complete() 驱动后台补采，不能让概览永远停在“读取中”。
static bool startup_sampling_done(void)
{
    IdfModemStatus status = idf_modem_get_status();
    return status.signalFresh && status.identityFresh;
}

static void reset_identity_sampling_state(void)
{
    s_identity_static_attempted = false;
    s_identity_network_attempted = false;
}

static void set_status_cell_ip(const std::string& ip)
{
    if (xSemaphoreTake(s_status_mutex, pdMS_TO_TICKS(500)) != pdTRUE) return;
    s_status.cellIp = ip;
    xSemaphoreGive(s_status_mutex);
}

static std::string read_nvs_string(nvs_handle_t nvs, const char* key, size_t max_len)
{
    size_t len = 0;
    esp_err_t err = nvs_get_str(nvs, key, nullptr, &len);
    if (err != ESP_OK || len == 0 || len > max_len + 1) return {};
    std::string value(len, '\0');
    err = nvs_get_str(nvs, key, value.data(), &len);
    if (err != ESP_OK) return {};
    if (!value.empty() && value.back() == '\0') value.pop_back();
    return value;
}

static void save_identity_cache(const std::string& imei, const std::string& iccid)
{
    bool valid_imei = is_imei_text(imei);
    const std::string canonical_iccid = idf_normalize_iccid(iccid);
    bool valid_iccid = !canonical_iccid.empty();
    if (!valid_imei && !valid_iccid) return;
    nvs_handle_t nvs = 0;
    if (nvs_open("sms_config", NVS_READWRITE, &nvs) != ESP_OK) return;
    std::string old_imei = read_nvs_string(nvs, "modemImei", 32);
    std::string old_iccid = read_nvs_string(nvs, "modemIccid", 32);
    esp_err_t err = ESP_OK;
    bool changed = false;
    if (valid_imei && imei != old_imei) {
        err = nvs_set_str(nvs, "modemImei", imei.c_str());
        changed = err == ESP_OK;
    }
    if (err == ESP_OK && valid_iccid && canonical_iccid != old_iccid) {
        err = nvs_set_str(nvs, "modemIccid", canonical_iccid.c_str());
        changed = changed || err == ESP_OK;
    }
    if (err == ESP_OK && changed) err = nvs_commit(nvs);
    nvs_close(nvs);
    if (err == ESP_OK && changed) idf_log_line("模组身份信息已写入缓存");
}

static void append_urc_text(const std::string& raw, int64_t received_us = 0)
{
    if (raw.empty() || !s_urc_mutex) return;
    // 内部元数据随 URC 一起排队，避免旧短信稍后处理时被误认为探测发送后的新回复。
    char stamp[48];
    snprintf(stamp, sizeof(stamp), "@RXUS:%lld\n", static_cast<long long>(received_us ? received_us : esp_timer_get_time()));
    std::string text = std::string(stamp) + raw;
    if (xSemaphoreTake(s_urc_mutex, pdMS_TO_TICKS(100)) != pdTRUE) return;
    if (text.size() >= URC_BUFFER_MAX) {
        // 长 AT 响应里夹 URC 时，整段转存会突破缓冲上限；保留尾部且尽量从完整行开始。
        size_t start = text.size() - URC_BUFFER_MAX;
        size_t nl = text.find('\n', start);
        if (nl != std::string::npos && nl + 1 < text.size()) start = nl + 1;
        s_urc_buffer.assign(text.data() + start, text.size() - start);
    } else {
        size_t need = s_urc_buffer.size() + text.size();
        if (need > URC_BUFFER_MAX) {
            size_t drop = need - URC_BUFFER_MAX;
            s_urc_buffer.erase(0, std::min(drop, s_urc_buffer.size()));
            size_t nl = s_urc_buffer.find('\n');
            if (nl != std::string::npos && nl + 1 < s_urc_buffer.size()) s_urc_buffer.erase(0, nl + 1);
        }
        s_urc_buffer += text;
    }
    xSemaphoreGive(s_urc_mutex);
    idf_modem_signal_event();  // 立即唤醒短信任务处理，不等它的轮询周期
}

static void append_capped(std::string& out, const uint8_t* data, size_t len, size_t cap);

static bool looks_like_pdu_line(const std::string& line)
{
    // 最短合法空 SCA + 1~2 位号码 + 空/单字符 SMS-DELIVER TPDU 约 28~30 个 hex 字符
    if (line.size() < 28 || (line.size() & 1) != 0) return false;
    return std::all_of(line.begin(), line.end(), [](unsigned char ch) { return isxdigit(ch); });
}

static void preserve_uart_urc_line(const std::string& raw, int64_t received_us)
{
    std::string line = idf_util_trim_copy(raw);
    if (line.empty()) return;
    if (s_uart_wait_cmt_pdu && esp_timer_get_time() > s_uart_wait_cmt_until_us) {
        s_uart_wait_cmt_pdu = false;
    }

    bool cmt = line.rfind("+CMT:", 0) == 0;
    bool standalone = line.rfind("+CMTI:", 0) == 0 || line.rfind("+CLIP:", 0) == 0 || line == "RING";
    bool is_pdu = s_uart_wait_cmt_pdu && looks_like_pdu_line(line);
    if (cmt || standalone || is_pdu) {
        append_urc_text(line + "\r\n", received_us);
    }
    if (cmt) {
        s_uart_wait_cmt_pdu = true;
        s_uart_wait_cmt_until_us = esp_timer_get_time() + 3LL * 1000LL * 1000LL;
    } else if (is_pdu) {
        s_uart_wait_cmt_pdu = false;
    } else if (s_uart_wait_cmt_pdu && !standalone && line != "OK" && line != "ERROR") {
        // 遇到非 PDU 行立即关闭等待态，防止 3 秒内其他 AT 命令返回的长 HEX 响应被误收为 +CMT PDU
        s_uart_wait_cmt_pdu = false;
    }
}

static void preserve_uart_urcs(const uint8_t* data, size_t len)
{
    for (size_t i = 0; i < len; ++i) {
        char ch = static_cast<char>(data[i]);
        if (ch == '\r' || ch == '\n') {
            if (!s_uart_line_carry.empty()) preserve_uart_urc_line(s_uart_line_carry, s_uart_line_started_us);
            s_uart_line_carry.clear();
        } else if (s_uart_line_carry.size() < 768) {
            if (s_uart_line_carry.empty()) s_uart_line_started_us = esp_timer_get_time();
            s_uart_line_carry += ch;
        } else {
            s_uart_line_carry.clear();
            s_uart_wait_cmt_pdu = false;
        }
    }
}

static void capture_pending_uart_locked(uint32_t max_ms)
{
    // RX 缓冲为空时立即返回：该函数在每条 AT 命令前都会执行，
    // 空转等待 20ms×2 会拖慢所有 AT 操作(健康探测/补收批量删除/身份采样)
    size_t buffered = 0;
    if (uart_get_buffered_data_len(MODEM_UART, &buffered) == ESP_OK && buffered == 0) return;

    uint8_t buf[128];
    // 静默窗口(有数据就续期)之上必须再加总时长硬上限：模组连续吐数据
    // (下载中途中止的 MHTTP 载荷、复位横幅、错误波特率乱码)时，纯续期
    // 循环会长期占住 AT 通道；按行提取器本身已有固定长度上限，不在这里重复缓存。
    TickDeadline hard_deadline(std::max<uint32_t>(max_ms, 1000));
    TickDeadline quiet(max_ms);
    do {
        int got = uart_read_bytes(MODEM_UART, buf, sizeof(buf), pdMS_TO_TICKS(20));
        if (got > 0) {
            preserve_uart_urcs(buf, static_cast<size_t>(got));
            quiet.restart(40);
        }
    } while (!quiet.expired() && !hard_deadline.expired());
}

// 返回是否成功抢到 AT 通道锁并完成抓取；false=通道正被长任务占用
static bool poll_unsolicited_uart(uint32_t max_ms)
{
    if (!s_at_mutex) return false;
    if (xSemaphoreTakeRecursive(s_at_mutex, 0) != pdTRUE) return false;
    capture_pending_uart_locked(max_ms);
    xSemaphoreGiveRecursive(s_at_mutex);
    return true;
}

static void handle_uart_event_error(const uart_event_t& evt)
{
    if (evt.type == UART_FIFO_OVF || evt.type == UART_BUFFER_FULL) {
        idf_log_line(evt.type == UART_FIFO_OVF
                         ? "模组 UART 硬件 FIFO 溢出，本次接收数据可能不完整"
                         : "模组 UART 接收缓冲已满，本次接收数据可能不完整");
    } else if (evt.type == UART_PARITY_ERR) {
        idf_log_line("模组 UART 奇偶校验错误，本次接收数据可能损坏");
    } else if (evt.type == UART_FRAME_ERR) {
        idf_log_line("模组 UART 帧错误，本次接收数据可能损坏");
    }
}

static bool at_channel_idle_now(void)
{
    if (idf_modem_esim_operation_active()) return false;
    if (!s_at_mutex) return false;
    if (xSemaphoreTakeRecursive(s_at_mutex, 0) != pdTRUE) return false;
    xSemaphoreGiveRecursive(s_at_mutex);
    return true;
}

static void append_capped(std::string& out, const uint8_t* data, size_t len, size_t cap)
{
    if (!data || len == 0 || cap == 0) return;
    if (len >= cap) {
        out.assign(reinterpret_cast<const char*>(data + len - cap), cap);
        return;
    }
    size_t need = out.size() + len;
    if (need > cap) out.erase(0, need - cap);
    out.append(reinterpret_cast<const char*>(data), len);
}

esp_err_t idf_modem_send_at(const std::string& cmd, uint32_t timeout_ms, std::string& response)
{
    if (!s_started) return ESP_ERR_INVALID_STATE;
    if (xSemaphoreTakeRecursive(s_at_mutex, pdMS_TO_TICKS(timeout_ms + 500)) != pdTRUE) return ESP_ERR_TIMEOUT;

    capture_pending_uart_locked(30);
    std::string wire = cmd;
    wire += "\r\n";
    uart_write_bytes(MODEM_UART, wire.data(), wire.size());

    response.clear();
    response.reserve(512);
    // 响应上限 8KB：满存储的 AT+CMGL 可达十几 KB，无上限会造成堆峰值风险；
    // 截断后 OK/ERROR 终结符仍通过重叠扫描窗口检测，漏收的短信由下轮轮询补齐。
    constexpr size_t MAX_RESPONSE = 8192;
    TickDeadline deadline(timeout_ms);
    uint8_t buf[128];
    std::string scan;  // 跨块重叠扫描窗口，保证被截断/跨块的终结符也能被识别
    esp_err_t ret = ESP_ERR_TIMEOUT;
    while (!deadline.expired()) {
        int got = uart_read_bytes(MODEM_UART, buf, sizeof(buf), pdMS_TO_TICKS(80));
        if (got > 0) {
            preserve_uart_urcs(buf, static_cast<size_t>(got));
            size_t room = MAX_RESPONSE > response.size() ? MAX_RESPONSE - response.size() : 0;
            if (room > 0) response.append(reinterpret_cast<const char*>(buf), std::min<size_t>(room, got));
            scan.append(reinterpret_cast<const char*>(buf), got);
            int final_code = at_final_result(scan);
            if (final_code != 0) {
                ret = final_code > 0 ? ESP_OK : ESP_FAIL;
                break;
            }
            if (scan.size() > 32) scan.erase(0, scan.size() - 32);
        }
    }
    // 兼容部分 ML307A 固件对查询类命令先回 OK、随后延迟吐出数据行的行为：
    // 仅在“预期必有数据行的查询命令”已返回 OK 却尚无任何有效载荷行时短暂补收，
    // 常规先回数据后回 OK 的 ML307R/Y 不会进入此分支(零额外耗时)。
    if (ret == ESP_OK && !deadline.expired()) {
        auto expects_payload = [](const std::string& command) {
            if (command.find('?') != std::string::npos) return true;
            static constexpr const char* kExact[] = {
                "AT+CSQ", "AT+CESQ", "AT+CIMI", "AT+CGMM", "AT+CGMI", "AT+CGMR",
                "AT+MCCID", "AT+ICCID", "AT+CCID", "AT+CGSN=1", "AT+GSN=1",
            };
            for (const char* item : kExact) {
                if (command == item) return true;
            }
            return command.rfind("AT+CRSM=", 0) == 0;
        };
        auto has_payload_line = [&](const std::string& text) {
            size_t pos = 0;
            while (pos < text.size()) {
                size_t end = text.find_first_of("\r\n", pos);
                if (end == std::string::npos) end = text.size();
                std::string line = idf_util_trim_copy(text.substr(pos, end - pos));
                if (!line.empty() && line != "OK" && line != "ERROR" && line != cmd &&
                    line.rfind("+CMT:", 0) != 0 && line.rfind("+CMTI:", 0) != 0 &&
                    line.rfind("+CLIP:", 0) != 0 && line != "RING") {
                    return true;
                }
                pos = end;
                while (pos < text.size() && (text[pos] == '\r' || text[pos] == '\n')) ++pos;
            }
            return false;
        };
        if (expects_payload(cmd) && !has_payload_line(response)) {
            TickDeadline drain_deadline(350);
            TickDeadline quiet_deadline(40);
            bool got_payload = false;
            while (!deadline.expired() && !drain_deadline.expired()) {
                if (got_payload && quiet_deadline.expired()) break;
                int got = uart_read_bytes(MODEM_UART, buf, sizeof(buf), pdMS_TO_TICKS(40));
                if (got > 0) {
                    preserve_uart_urcs(buf, static_cast<size_t>(got));
                    size_t room = MAX_RESPONSE > response.size() ? MAX_RESPONSE - response.size() : 0;
                    if (room > 0) response.append(reinterpret_cast<const char*>(buf), std::min<size_t>(room, got));
                    if (has_payload_line(response)) {
                        got_payload = true;
                        quiet_deadline.restart(40);
                    }
                }
            }
        }
    }
    xSemaphoreGiveRecursive(s_at_mutex);
    return ret;
}

esp_err_t idf_modem_send_at_until(const std::string& cmd, const char* token, uint32_t timeout_ms, std::string& response)
{
    if (!s_started || !token || !*token) return ESP_ERR_INVALID_STATE;
    if (xSemaphoreTakeRecursive(s_at_mutex, pdMS_TO_TICKS(timeout_ms + 500)) != pdTRUE) return ESP_ERR_TIMEOUT;

    capture_pending_uart_locked(30);
    std::string wire = cmd;
    wire += "\r\n";
    uart_write_bytes(MODEM_UART, wire.data(), wire.size());

    response.clear();
    response.reserve(512);
    constexpr size_t MAX_RESPONSE = 4096;
    TickDeadline deadline(timeout_ms);
    uint8_t buf[128];
    std::string scan;
    esp_err_t ret = ESP_ERR_TIMEOUT;
    while (!deadline.expired()) {
        int got = uart_read_bytes(MODEM_UART, buf, sizeof(buf), pdMS_TO_TICKS(100));
        if (got > 0) {
            preserve_uart_urcs(buf, static_cast<size_t>(got));
            append_capped(response, buf, static_cast<size_t>(got), MAX_RESPONSE);
            scan.append(reinterpret_cast<const char*>(buf), got);
            if (response.find(token) != std::string::npos || scan.find(token) != std::string::npos) {
                ret = ESP_OK;
                break;
            }
            if (at_final_result(scan) < 0) {
                ret = ESP_FAIL;
                break;
            }
            if (scan.size() > 64) scan.erase(0, scan.size() - 64);
        }
    }
    xSemaphoreGiveRecursive(s_at_mutex);
    return ret;
}

esp_err_t idf_modem_send_pdu(const std::string& cmgs_cmd, const char* pdu, uint32_t timeout_ms, std::string& response, void (*on_submit)())
{
    if (!s_started || !pdu) return ESP_ERR_INVALID_STATE;
    if (xSemaphoreTakeRecursive(s_at_mutex, pdMS_TO_TICKS(timeout_ms + 2000)) != pdTRUE) return ESP_ERR_TIMEOUT;

    capture_pending_uart_locked(30);
    std::string wire = cmgs_cmd;
    wire += "\r\n";
    uart_write_bytes(MODEM_UART, wire.data(), wire.size());

    response.clear();
    response.reserve(512);
    constexpr size_t MAX_RESPONSE = 4096;
    uint8_t buf[128];
    TickDeadline prompt_deadline(5000);
    bool got_prompt = false;
    esp_err_t ret = ESP_ERR_TIMEOUT;
    std::string scan;
    while (!prompt_deadline.expired()) {
        int got = uart_read_bytes(MODEM_UART, buf, sizeof(buf), pdMS_TO_TICKS(80));
        if (got > 0) {
            preserve_uart_urcs(buf, static_cast<size_t>(got));
            append_capped(response, buf, static_cast<size_t>(got), MAX_RESPONSE);
            scan.append(reinterpret_cast<const char*>(buf), got);
            if (response.find('>') != std::string::npos || scan.find('>') != std::string::npos) {
                got_prompt = true;
                break;
            }
            if (at_final_result(scan) < 0) {
                ret = ESP_FAIL;  // 提示符阶段就报错(如未注册的 +CMS ERROR)，按失败而非超时上报
                break;
            }
            if (scan.size() > 64) scan.erase(0, scan.size() - 64);
        }
    }

    if (got_prompt) {
        size_t pdu_len = strlen(pdu);
        uart_write_bytes(MODEM_UART, pdu, pdu_len);
        // Ctrl+Z 提交 PDU；encodePDU 生成的缓冲已自带 0x1A 结尾，
        // 避免重复发送在命令模式下多注入一个孤立控制字符
        if (pdu_len == 0 || static_cast<uint8_t>(pdu[pdu_len - 1]) != 0x1A) {
            const uint8_t end = 0x1A;
            uart_write_bytes(MODEM_UART, &end, 1);
        }
        // 通知调用方实际提交边界，早于 +CMGS 应答，且不把等待提示符算作已发送。
        if (on_submit) on_submit();
        TickDeadline deadline(timeout_ms);
        TickDeadline final_deadline(1000);
        bool submitted = false;
        scan.clear();
        while (submitted ? !final_deadline.expired() : !deadline.expired()) {
            int got = uart_read_bytes(MODEM_UART, buf, sizeof(buf), pdMS_TO_TICKS(120));
            if (got > 0) {
                preserve_uart_urcs(buf, static_cast<size_t>(got));
                append_capped(response, buf, static_cast<size_t>(got), MAX_RESPONSE);
                scan.append(reinterpret_cast<const char*>(buf), got);
                // +CMGS 已确认提交，但仍需在持锁期间收完最终结果码。
                // 否则分块/延迟到达的 OK 会被下一条身份查询误认为自己的成功响应。
                // 缺少尾随 OK 最多额外等 1 秒，保留提交成功，避免重发或长期占用通道。
                if (!submitted && (has_cmgs_result(response) || has_cmgs_result(scan))) {
                    submitted = true;
                    final_deadline.restart(1000);
                    ret = ESP_OK;
                }
                int final_code = at_final_result(scan);
                if (final_code != 0) {
                    ret = submitted || final_code > 0 ? ESP_OK : ESP_FAIL;
                    break;
                }
                if (scan.size() > 64) scan.erase(0, scan.size() - 64);
            }
        }
    }

    xSemaphoreGiveRecursive(s_at_mutex);
    return ret;
}

static bool send_ok(const char* cmd, uint32_t timeout_ms = 1000, std::string* out = nullptr)
{
    std::string resp;
    esp_err_t err = idf_modem_send_at(cmd, timeout_ms, resp);
    if (out) *out = resp;
    return err == ESP_OK;
}

static std::string query_imei_from_modem(void)
{
    // ML307R 的裸 AT+CGSN 可能返回模组序列号；只有带参数的标准 IMEI 查询才作为候选。
    static constexpr const char* kCommands[] = {"AT+CGSN=1", "AT+GSN=1"};
    for (const char* command : kCommands) {
        std::string response;
        if (!send_ok(command, 1000, &response)) continue;
        std::string imei = parse_imei_response(response);
        if (!imei.empty()) return imei;
    }
    return {};
}

// 只从 ICCID 响应行或完整裸卡号读取，不能把夹杂的短信 PDU/IMSI 数字段当成凭据主键。
static std::string parse_iccid_response(const std::string& raw)
{
    size_t pos = 0;
    bool skip_sms_payload = false;
    while (pos < raw.size()) {
        size_t end = raw.find_first_of("\r\n", pos);
        if (end == std::string::npos) end = raw.size();
        std::string line = idf_util_trim_copy(raw.substr(pos, end - pos));
        pos = end + 1;
        if (line.empty()) continue;
        if (skip_sms_payload) { skip_sms_payload = false; continue; }
        if (line.rfind("+CMT:", 0) == 0 || line.rfind("+CDS:", 0) == 0 ||
            line.rfind("+CBM:", 0) == 0) {
            skip_sms_payload = true;
            continue;
        }
        bool tagged = line.rfind("+MCCID:", 0) == 0 || line.rfind("+ICCID:", 0) == 0 ||
                      line.rfind("+CCID:", 0) == 0;
        if (tagged) line = line.substr(line.find(':') + 1);
        // 带槽位/状态的响应按完整逗号字段验证；不截取不合法卡号的数字子串。
        size_t field = 0;
        do {
            size_t comma = tagged ? line.find(',', field) : std::string::npos;
            std::string value = idf_util_trim_copy(line.substr(field, comma == std::string::npos ? comma : comma - field));
            if (value.size() >= 2 && value.front() == '"' && value.back() == '"') {
                value = value.substr(1, value.size() - 2);
            }
            value = idf_normalize_iccid(value);
            if (!value.empty()) return value;
            if (comma == std::string::npos) break;
            field = comma + 1;
        } while (field < line.size());
    }
    return {};
}

// 失败时只记响应形状，不输出卡号、短信正文或任何原始响应片段。
// 区分只有 OK、缺少目标行、非十进制字符和字段长度，便于真机反馈定位。
static void log_identity_response_shape(const char* query, const std::string& raw, const char* token)
{
    size_t marker = raw.find(token);
    std::string payload;
    if (marker != std::string::npos) {
        size_t end = raw.find_first_of("\r\n", marker);
        payload = raw.substr(marker + strlen(token), end == std::string::npos ? end : end - marker - strlen(token));
    }
    size_t digits = 0, hex_letters = 0, other = 0, commas = 0, quotes = 0;
    for (unsigned char ch : payload) {
        if (isdigit(ch)) ++digits;
        else if ((ch >= 'A' && ch <= 'F') || (ch >= 'a' && ch <= 'f')) ++hex_letters;
        else if (ch == ',') ++commas;
        else if (ch == '"') ++quotes;
        else if (!isspace(ch)) ++other;
    }
    idf_logf("身份响应诊断 %s: bytes=%u target=%u len=%u digits=%u hex=%u other=%u commas=%u quotes=%u",
             query, static_cast<unsigned>(raw.size()), marker != std::string::npos ? 1U : 0U,
             static_cast<unsigned>(payload.size()), static_cast<unsigned>(digits),
             static_cast<unsigned>(hex_letters), static_cast<unsigned>(other),
             static_cast<unsigned>(commas), static_cast<unsigned>(quotes));
    if (marker != std::string::npos && strcmp(token, "+CRSM:") == 0) {
        int sw1 = -1, sw2 = -1;
        int count = sscanf(payload.c_str(), " %d , %d", &sw1, &sw2);
        idf_logf("EF_ICCID 状态诊断: fields=%d sw1=%d sw2=%d", count, sw1, sw2);
    } else if (marker != std::string::npos && strcmp(token, "+COPS:") == 0) {
        int mode = -1, format = -1;
        int count = sscanf(payload.c_str(), " %d , %d", &mode, &format);
        idf_logf("COPS 状态诊断: fields=%d mode=%d format=%d", count, mode, format);
    }
}
static std::string parse_iccid_crsm_response(const std::string& raw)
{
    size_t marker = raw.find("+CRSM:");
    if (marker == std::string::npos) return {};
    std::string line = line_containing(raw, marker);
    long sw1 = 0;
    long sw2 = 0;
    // ETSI TS 102 221 10.2.1.1：91 XX 同样表示成功，XX 是待取的主动命令长度。
    int payload_start = 0;
    if (sscanf(line.c_str(), "+CRSM: %3ld , %3ld , %n", &sw1, &sw2, &payload_start) != 2 ||
        payload_start == 0 ||
        !((sw1 == 144 && sw2 == 0) || (sw1 == 145 && sw2 >= 0 && sw2 <= 255))) return {};
    // 必须是完整的二十半字节字段，不能从损坏的响应中截取可用子串。
    std::string payload = idf_util_trim_copy(line.substr(payload_start));
    if (payload.size() != 22 || payload.front() != '"' || payload.back() != '"') return {};
    std::string encoded = payload.substr(1, 20);

    std::string value;
    value.reserve(encoded.size());
    for (size_t i = 0; i < encoded.size(); i += 2) {
        char low = static_cast<char>(toupper(static_cast<unsigned char>(encoded[i + 1])));
        char high = static_cast<char>(toupper(static_cast<unsigned char>(encoded[i])));
        value += low;
        value += high;
    }
    return idf_normalize_iccid(value);
}

static std::string query_current_iccid(void)
{
    static constexpr const char* kCommands[] = {"AT+MCCID", "AT+ICCID", "AT+CCID"};
    std::string response;
    for (const char* command : kCommands) {
        esp_err_t err = idf_modem_send_at(command, IDF_MODEM_IDENTITY_TIMEOUT_MS, response);
        std::string iccid = err == ESP_OK ? parse_iccid_response(response) : std::string();
        idf_logf("ICCID 查询 %s: %s", command,
                 err != ESP_OK ? esp_err_to_name(err) : (iccid.empty() ? "响应无有效卡号" : "已读取"));
        if (!iccid.empty()) return iccid;
        if (err == ESP_OK) {
            std::string token = std::string(command + 2) + ":";
            log_identity_response_shape(command, response, token.c_str());
        }
    }
    // EF_ICCID 可在部分 PIN 锁卡或厂商 ICCID 命令不可用时通过标准受限 SIM 访问读取。
    esp_err_t err = idf_modem_send_at("AT+CRSM=176,12258,0,0,10", IDF_MODEM_IDENTITY_TIMEOUT_MS, response);
    std::string iccid = err == ESP_OK ? parse_iccid_crsm_response(response) : std::string();
    idf_logf("ICCID 查询 EF_ICCID: %s",
             err != ESP_OK ? esp_err_to_name(err) : (iccid.empty() ? "响应无有效卡号" : "已读取"));
    if (err == ESP_OK && iccid.empty()) log_identity_response_shape("EF_ICCID", response, "+CRSM:");
    return iccid;
}

static std::string parse_sim_state_response(bool ok, const std::string& resp)
{
    std::string compact;
    compact.reserve(resp.size());
    for (unsigned char ch : resp) {
        if (!isspace(ch)) compact += static_cast<char>(toupper(ch));
    }
    if (!ok) {
        if (compact.find("+CMEERROR:10") != std::string::npos ||
            compact.find("SIMNOTINSERTED") != std::string::npos) return "absent";
        return "unknown";
    }
    // 部分 ML307A 固件在 SIM 初始化阶段返回 +CPIN: NOT READY 或 +CPIN: NOT INSERTED；
    // 不能落入 "other" 被误判为 sim_locked/在位，否则会卡住启动流程并误导热插拔基线。
    if (compact.find("+CPIN:NOTINSERTED") != std::string::npos) return "absent";
    if (compact.find("+CPIN:NOTREADY") != std::string::npos) return "unknown";
    if (compact.find("+CPIN:READY") != std::string::npos) return "ready";
    if (compact.find("+CPIN:SIMPIN2") != std::string::npos ||
        compact.find("+CPIN:SIMPUK2") != std::string::npos) return "other";
    if (compact.find("+CPIN:SIMPUK") != std::string::npos) return "puk";
    if (compact.find("+CPIN:SIMPIN") != std::string::npos) return "pin";
    if (compact.find("+CPIN:") == std::string::npos) return "unknown";
    return "other";
}

static std::string query_sim_state(void)
{
    std::string resp;
    bool ok = send_ok("AT+CPIN?", 1500, &resp);
    return parse_sim_state_response(ok, resp);
}

static void set_sim_status(const std::string& state, bool matched, const std::string& message,
                           const std::string& iccid = {})
{
    IdfModemStatus patch;
    patch.simState = state;
    patch.simCredentialMatched = matched;
    patch.simUnlockMessage = message;
    patch.iccid = iccid;
    if (state == "pin" || state == "puk" || state == "other") patch.phase = "sim_locked";
    update_status(patch, !iccid.empty());
}

static constexpr bool sim_unlock_allowed(bool has_secret, uint8_t failed, uint8_t limit,
                                         bool puk, bool user_confirmed)
{
    return has_secret && failed < limit && (!puk || user_confirmed);
}
static_assert(sim_unlock_allowed(true, 0, 1, false, false), "PIN 应允许自动首次尝试");
static_assert(!sim_unlock_allowed(true, 1, 1, false, false), "达到上限后必须停止 PIN");
static_assert(!sim_unlock_allowed(true, 0, 1, true, false), "PUK 不得自动尝试");

static bool try_unlock_sim(bool allow_puk)
{
    send_ok("ATE0", 1000);
    send_ok("AT+CMEE=1", 1200);
    std::string state = query_sim_state();
    if (state == "ready") {
        // ICCID 是 PIN 凭据的主键，不应依赖注册完成后的概览采样；部分 CMCC 卡在
        // 启动早期采样窗口拿不到 ICCID，但 CPIN READY 后厂商命令已经可稳定读取。
        IdfModemStatus status = idf_modem_get_status();
        std::string iccid = is_iccid_text(status.iccid) ? status.iccid : query_current_iccid();
        set_sim_status("ready", false, "SIM 已就绪", iccid);
        if (!iccid.empty()) save_identity_cache(std::string(), iccid);
        return true;
    }
    if (state != "pin" && state != "puk") {
        set_sim_status(state, false, state == "absent" ? "未检测到 SIM" : "无法自动处理该 SIM 状态");
        return false;
    }
    if (allow_puk && state != "puk") {
        set_sim_status(state, false, "当前 SIM 等待 PIN，未执行 PUK");
        return false;
    }

    std::string iccid = query_current_iccid();
    if (iccid.empty()) {
        set_sim_status(state, false, "锁卡状态下无法读取 ICCID，未尝试任何密码");
        return false;
    }
    IdfSimUnlockView view = idf_config_get_sim_unlock_view(iccid);
    if (!view.found) {
        set_sim_status(state, false, "当前 ICCID 没有匹配的凭据", iccid);
        return false;
    }
    const IdfSimCredential& item = view.credential;
    bool puk = state == "puk";
    const std::string& secret = puk ? item.puk : item.pin;
    uint8_t failed = puk ? item.pukFailedAttempts : item.pinFailedAttempts;
    uint8_t limit = puk ? item.pukMaxAttempts : item.pinMaxAttempts;
    bool has_secret = !secret.empty() && (!puk || !item.pin.empty());
    if (!sim_unlock_allowed(has_secret, failed, limit, puk, allow_puk) && !has_secret) {
        set_sim_status(state, true, puk ? "需要同时保存 PUK 和新 PIN" : "未保存 PIN", iccid);
        return false;
    }
    if (!sim_unlock_allowed(has_secret, failed, limit, puk, allow_puk) && failed >= limit) {
        set_sim_status(state, true, std::string(puk ? "PUK" : "PIN") + " 已达到本机失败次数上限", iccid);
        return false;
    }
    if (!sim_unlock_allowed(has_secret, failed, limit, puk, allow_puk)) {
        set_sim_status(state, true, "PUK 只允许在网页中手动确认执行", iccid);
        return false;
    }
    std::string attempt_key = iccid;
    if (!puk && s_last_pin_attempt_key == attempt_key) {
        set_sim_status(state, true, "本次运行已尝试该 PIN，等待修改凭据", iccid);
        return false;
    }
    if (!puk) s_last_pin_attempt_key = attempt_key;

    std::string cmd = puk ? "AT+CPIN=\"" + item.puk + "\",\"" + item.pin + "\""
                          : "AT+CPIN=\"" + item.pin + "\"";
    std::string resp;
    esp_err_t submit_err = idf_modem_send_at(cmd, 5000, resp);
    bool ready = false;
    for (int i = 0; i < 10 && !ready; ++i) {
        vTaskDelay(pdMS_TO_TICKS(500));
        ready = query_sim_state() == "ready";
    }
    if (ready) {
        idf_config_record_sim_unlock_result(iccid, puk, true);
        if (puk) idf_config_record_sim_unlock_result(iccid, false, true);
        s_last_pin_attempt_key.clear();
        set_sim_status("ready", true, puk ? "PUK 解锁成功" : "PIN 自动解锁成功", iccid);
        idf_log_line(puk ? "SIM PUK 手动解锁成功" : "SIM PIN 自动解锁成功");
        return true;
    }
    if (submit_err == ESP_FAIL) idf_config_record_sim_unlock_result(iccid, puk, false);
    set_sim_status(state, true, std::string(puk ? "PUK" : "PIN") +
                   (submit_err == ESP_FAIL ? " 被模组拒绝，已停止继续尝试" : " 提交超时，未计入密码错误"), iccid);
    idf_log_line(puk ? "SIM PUK 解锁未成功，已停止继续尝试" : "SIM PIN 解锁未成功，已停止继续尝试");
    return false;
}

static bool parse_csq(const std::string& resp, int& csq, int& ber)
{
    size_t p = resp.find("+CSQ:");
    if (p == std::string::npos) return false;
    std::string line = line_containing(resp, p);
    const char* token = strstr(line.c_str(), "+CSQ:");
    if (!token) return false;
    long values[2] = {};
    int count = 0;
    if (!parse_comma_longs(token + strlen("+CSQ:"), values, 2, count) || count < 2) return false;
    if (!((values[0] >= 0 && values[0] <= 31) || values[0] == 99)) return false;
    if (!((values[1] >= 0 && values[1] <= 7) || values[1] == 99)) return false;
    csq = static_cast<int>(values[0]);
    ber = static_cast<int>(values[1]);
    return true;
}

static bool parse_cereg(const std::string& resp, int& stat)
{
    size_t p = resp.find("+CEREG:");
    if (p == std::string::npos) return false;
    std::string line = line_containing(resp, p);
    const char* token = strstr(line.c_str(), "+CEREG:");
    if (!token) return false;
    std::string rest = token + strlen("+CEREG:");
    size_t comma = rest.find(',');
    std::string first = idf_util_trim_copy(rest.substr(0, comma));
    long first_value = -1;
    if (!parse_long_token(first, first_value)) return false;

    long status_value = first_value;
    if (comma != std::string::npos) {
        size_t second_end = rest.find(',', comma + 1);
        std::string second = idf_util_trim_copy(rest.substr(
            comma + 1, second_end == std::string::npos ? std::string::npos : second_end - comma - 1));
        long second_value = -1;
        // 查询响应是 +CEREG: <n>,<stat>；URC 是 +CEREG: <stat>[,<tac>,...]，
        // 后者第二字段通常是带引号的 TAC，不能把它当注册状态。
        if (parse_long_token(second, second_value)) status_value = second_value;
    }
    if (status_value < 0 || status_value > 5) return false;
    stat = static_cast<int>(status_value);
    return true;
}

static bool parse_cfun(const std::string& resp, int& fun)
{
    size_t p = resp.find("+CFUN:");
    if (p == std::string::npos) return false;
    std::string line = line_containing(resp, p);
    const char* token = strstr(line.c_str(), "+CFUN:");
    if (!token) return false;
    std::string rest = token + strlen("+CFUN:");
    size_t comma = rest.find(',');
    long value = -1;
    if (!parse_long_token(rest.substr(0, comma), value) || value < 0 || value > 10) return false;
    fun = static_cast<int>(value);
    return true;
}

// 只接受独立的 COPS 查询行；空名称合法，格式未知时绝不猜测或改写模组状态。
static bool parse_cops(const std::string& resp, int& format, std::string& oper)
{
    format = -1;
    oper.clear();
    std::string line;
    for (size_t pos = 0; pos < resp.size();) {
        size_t end = resp.find('\n', pos);
        if (end == std::string::npos) end = resp.size();
        std::string candidate = idf_util_trim_copy(resp.substr(pos, end - pos));
        if (candidate.compare(0, 6, "+COPS:") == 0) {
            if (!line.empty()) return false;
            line = candidate;
        }
        pos = end + 1;
    }
    if (line.empty()) return false;
    size_t pos = 6;
    auto spaces = [&]() { while (pos < line.size() && (line[pos] == ' ' || line[pos] == '\t')) ++pos; };
    auto number = [&](int& value) {
        spaces();
        size_t start = pos;
        value = 0;
        while (pos < line.size() && line[pos] >= '0' && line[pos] <= '9') {
            if (value > 1000) return false;
            value = value * 10 + line[pos++] - '0';
        }
        bool found = pos > start;
        spaces();
        return found;
    };
    auto comma = [&]() { spaces(); return pos < line.size() && line[pos++] == ','; };
    int mode = -1, parsed_format = -1;
    if (!number(mode) || !(mode == 0 || mode == 1 || mode == 2 || mode == 4)) return false;
    if (pos == line.size()) return true;
    if (!comma() || !number(parsed_format) || parsed_format > 2 || !comma()) return false;
    spaces();
    if (pos == line.size() || line[pos++] != '"') return false;
    size_t begin = pos, end = line.find('"', pos);
    if (end == std::string::npos) return false;
    std::string value = line.substr(begin, end - begin);
    for (unsigned char ch : value) if (ch < 0x20 || ch == 0x7f) return false;
    pos = end + 1;
    spaces();
    for (int field = 0; pos < line.size() && field < 2; ++field) {
        int ignored = 0;
        if (!comma() || !number(ignored)) return false;
    }
    if (pos != line.size()) return false;
    format = parsed_format;
    oper = parsed_format == 2 ? value : idf_util_trim_copy(value);
    return true;
}

static std::string cops_display(int format, const std::string& oper)
{
    if (format == 0 || format == 1) return oper;
    if (format != 2 || (oper.size() != 5 && oper.size() != 6)) return {};
    for (char ch : oper) if (ch < '0' || ch > '9') return {};
    // 当前驻网 PLMN，不能用 IMSI 的归属运营商冒充漫游时的服务网络。
    return "PLMN " + oper;
}

esp_err_t idf_modem_get_operator(std::string& name)
{
    name.clear();
    if (!s_started || !s_at_mutex) return ESP_ERR_INVALID_STATE;
    // 查询是低优先级展示工作；整组命令独占递归锁，避免终端/采样改写查询格式。
    // 总预算 20 秒，为恢复预留 6.5 秒；每条命令额外预留 1.2 秒用于
    // UART 捕获(最长约 1 秒)及响应读轮询，避免收尾超过整个查询预算。
    const int64_t deadline = esp_timer_get_time() + 20000000;
    if (xSemaphoreTakeRecursive(s_at_mutex, pdMS_TO_TICKS(100)) != pdTRUE) return ESP_ERR_TIMEOUT;
    std::string response;
    auto send = [&](const std::string& cmd, bool restoring = false) -> esp_err_t {
        int64_t remaining = (deadline - esp_timer_get_time()) / 1000 - 1200;
        if (!restoring) remaining -= 6500;
        if (remaining <= 0) return ESP_ERR_TIMEOUT;
        return idf_modem_send_at(cmd, static_cast<uint32_t>(std::min<int64_t>(5000, remaining)), response);
    };
    int original_format = -1;
    std::string oper;
    esp_err_t err = send("AT+COPS?");
    bool changed = false;
    if (err == ESP_OK) {
        if (!parse_cops(response, original_format, oper) || original_format < 0) {
            log_identity_response_shape("COPS", response, "+COPS:");
            err = ESP_FAIL;
        } else {
            name = cops_display(original_format, oper);
            if (name.empty() && original_format != 2) {
                // 中移 AT 手册 V1.8.1 §5.2：mode=3 仅改查询格式，不触发注册/注销。
                // 超时也可能已执行设置，因此从尝试设置起就必须恢复。
                changed = true;
                err = send("AT+COPS=3,2");
                if (err == ESP_OK) {
                    err = send("AT+COPS?");
                    int numeric_format = -1;
                    if (err == ESP_OK && parse_cops(response, numeric_format, oper) && numeric_format == 2)
                        name = cops_display(numeric_format, oper);
                }
            }
            if (err == ESP_OK && name.empty()) {
                log_identity_response_shape("COPS", response, "+COPS:");
                err = ESP_FAIL;
            }
        }
    }
    if (changed) {
        esp_err_t restore_err = send("AT+COPS=3," + std::to_string(original_format), true);
        if (restore_err != ESP_OK) {
            idf_logf("运营商查询格式恢复失败: %s", esp_err_to_name(restore_err));
            name.clear();
            err = restore_err;
        }
    }
    xSemaphoreGiveRecursive(s_at_mutex);
    if (err != ESP_OK) name.clear();
    return err;
}

static std::string query_operator_from_modem(void)
{
    std::string name;
    esp_err_t err = idf_modem_get_operator(name);
    idf_logf("运营商查询 AT+COPS?: %s", err == ESP_OK ? "已读取" : esp_err_to_name(err));
    return name;
}

static std::string parse_apn(const std::string& resp)
{
    size_t pos = 0;
    while (true) {
        size_t p = resp.find("+CGDCONT:", pos);
        if (p == std::string::npos) return {};
        std::string line = line_containing(resp, p);
        size_t q1 = line.find('"');
        if (q1 != std::string::npos) {
            size_t q2 = line.find('"', q1 + 1);
            if (q2 != std::string::npos) {
                std::string apn = first_quoted(line, q2 + 1);
                if (!apn.empty()) return apn;
            }
        }
        pos = p + strlen("+CGDCONT:");
    }
}

// 部分模组/卡会把国际 TOA 字节 0x91 误解成 BCD 数字，导致 CNUM 号码出现
// "+19..." 前缀，例如 +1944756... 实际应为 +44756...。这里只在 "19" 后
// 紧跟常见国家/地区码时剥离，避免误伤真实 NANP 号码。
static std::string normalize_msisdn(std::string phone)
{
    size_t start = 0;
    while (start < phone.size() && isspace(static_cast<unsigned char>(phone[start]))) ++start;
    size_t end = phone.size();
    while (end > start && isspace(static_cast<unsigned char>(phone[end - 1]))) --end;
    if (start >= end) return {};
    phone = phone.substr(start, end - start);

    bool had_plus = !phone.empty() && phone[0] == '+';
    std::string digits;
    digits.reserve(phone.size());
    for (size_t i = had_plus ? 1 : 0; i < phone.size(); ++i) {
        unsigned char ch = static_cast<unsigned char>(phone[i]);
        if (isdigit(ch)) digits += static_cast<char>(ch);
        else if (!isspace(ch) && ch != '-' && ch != '(' && ch != ')') {
            return phone;
        }
    }
    if (digits.size() < 8) return phone;
    if (had_plus && digits.size() == 11 && digits[0] == '1') {
        return std::string("+") + digits;
    }

    static const char* kCountryCodes[] = {
        "44", "86", "33", "49", "81", "61", "91", "39", "34", "82", "65",
        "852", "886", "853", "855", "856", "60", "62", "63", "66", "84",
        "90", "971", "966", "974", "973", "968", "965", "962", "961",
        "20", "27", "234", "254", "255", "256", "233", "212",
        "7", "380", "48", "40", "36", "30", "31", "32",
        "41", "43", "45", "46", "47", "351", "352", "353", "354", "358",
        "420", "421", "370", "371", "372", "373", "374", "375", "376",
        "52", "55", "54", "56", "57", "51", "58",
        "1",
    };
    if (digits.rfind("19", 0) == 0) {
        std::string rest = digits.substr(2);
        for (const char* cc : kCountryCodes) {
            size_t n = strlen(cc);
            if (rest.size() < n + 6) continue;
            if (rest.compare(0, n, cc) != 0) continue;
            if (strcmp(cc, "1") == 0) continue;
            return std::string("+") + rest;
        }
    }
    if (had_plus) return std::string("+") + digits;
    return phone;
}

static std::string parse_cnum_phone(const std::string& resp)
{
    size_t p = resp.find("+CNUM:");
    if (p == std::string::npos) return {};
    std::string line = line_containing(resp, p);
    std::string alpha = first_quoted(line);
    size_t after_alpha = line.find('"');
    if (after_alpha == std::string::npos) return {};
    after_alpha = line.find('"', after_alpha + 1);
    if (after_alpha == std::string::npos) return {};
    std::string phone = first_quoted(line, after_alpha + 1);
    if (phone.empty()) phone = alpha;
    return normalize_msisdn(phone);
}

static bool starts_with(const std::string& text, const char* prefix)
{
    return text.rfind(prefix, 0) == 0;
}

static char hex_nibble(uint8_t value)
{
    value &= 0x0f;
    return value < 10 ? static_cast<char>('0' + value)
                      : static_cast<char>('A' + value - 10);
}

static std::string hex_encode_ascii(const std::string& text)
{
    std::string out;
    out.reserve(text.size() * 2);
    for (unsigned char ch : text) {
        out += hex_nibble(ch >> 4);
        out += hex_nibble(ch);
    }
    return out;
}

static bool parse_http_url(const std::string& raw_url, std::string& protocol,
                           std::string& host, std::string& path, std::string& error)
{
    std::string url = idf_util_trim_copy(raw_url);
    if (url.empty()) url = IDF_KEEPALIVE_DEFAULT_URL;
    if (url.size() > 2048) {
        error = "蜂窝HTTP URL过长";
        return false;
    }

    size_t proto_end = url.find("://");
    if (proto_end == std::string::npos || proto_end == 0) {
        error = "蜂窝HTTP URL格式无效，需要 http:// 或 https://";
        return false;
    }

    protocol = url.substr(0, proto_end);
    std::transform(protocol.begin(), protocol.end(), protocol.begin(),
                   [](unsigned char ch) { return static_cast<char>(tolower(ch)); });
    if (protocol != "http" && protocol != "https") {
        error = "蜂窝HTTP URL仅支持 http/https";
        return false;
    }

    size_t host_start = proto_end + 3;
    size_t path_start = url.find('/', host_start);
    if (path_start == std::string::npos) {
        host = url.substr(host_start);
        path = "/";
    } else {
        host = url.substr(host_start, path_start - host_start);
        path = url.substr(path_start);
    }
    size_t hash = path.find('#');
    if (hash != std::string::npos) path.resize(hash);
    host = idf_util_trim_copy(host);
    if (host.empty() || host.find('"') != std::string::npos ||
        host.find(' ') != std::string::npos || path.find('"') != std::string::npos ||
        path.find(' ') != std::string::npos) {
        error = "蜂窝HTTP URL包含非法字符";
        return false;
    }
    return true;
}

static void normalize_keepalive_url(std::string& protocol, const std::string& host,
                                    std::string& path)
{
    if (host != "gg.incrafttime.top") return;
    // 内置首页使用默认下载；显式配置的路径和查询参数原样保留。
    if (path == "/") path = "/api/payload?size=64342";
    // 内置下载接口 HTTP 会重定向到 HTTPS，模组需直接请求 HTTPS。
    if (path == "/api/payload" || starts_with(path, "/api/payload?")) {
        protocol = "https";
    }
}

static void append_no_cache_query(std::string& path)
{
    path += (path.find('?') == std::string::npos) ? '?' : '&';
    char buf[48];
    snprintf(buf, sizeof(buf), "t=%llu&r=%08x",
             static_cast<unsigned long long>(esp_timer_get_time() / 1000ULL),
             static_cast<unsigned>(esp_random()));
    path += buf;
}

static esp_err_t send_at_locked(const std::string& cmd, uint32_t timeout_ms,
                                std::string& response, size_t max_capture = 1400,
                                uint32_t extra_read_ms = 50)
{
    capture_pending_uart_locked(30);
    std::string wire = cmd;
    wire += "\r\n";
    uart_write_bytes(MODEM_UART, wire.data(), wire.size());

    response.clear();
    response.reserve(std::min<size_t>(max_capture, 512));
    TickDeadline deadline(timeout_ms);
    uint8_t buf[128];
    esp_err_t ret = ESP_ERR_TIMEOUT;
    while (!deadline.expired()) {
        int got = uart_read_bytes(MODEM_UART, buf, sizeof(buf), pdMS_TO_TICKS(80));
        if (got > 0) {
            preserve_uart_urcs(buf, static_cast<size_t>(got));
            size_t room = max_capture > response.size() ? max_capture - response.size() : 0;
            if (room > 0) response.append(reinterpret_cast<const char*>(buf), std::min<size_t>(room, got));
            int final_code = at_final_result(response);
            if (final_code != 0) {
                ret = final_code > 0 ? ESP_OK : ESP_FAIL;
                // 静默续期之上加总时长硬上限：URC 持续刷屏(如下载进度)时
                // 纯续期循环会无限占住 AT 通道锁，拖死所有 AT 使用方
                TickDeadline extra_hard(extra_read_ms * 4 + 200);
                TickDeadline extra_deadline(extra_read_ms);
                while (!extra_deadline.expired() && !extra_hard.expired()) {
                    int more = uart_read_bytes(MODEM_UART, buf, sizeof(buf), pdMS_TO_TICKS(15));
                    if (more <= 0) continue;
                    preserve_uart_urcs(buf, static_cast<size_t>(more));
                    room = max_capture > response.size() ? max_capture - response.size() : 0;
                    if (room > 0) response.append(reinterpret_cast<const char*>(buf), std::min<size_t>(room, more));
                    extra_deadline.restart(extra_read_ms);
                }
                break;
            }
        }
    }
    return ret;
}

static bool send_at_data_locked(const std::string& cmd, const std::string& data, std::string& response)
{
    if (send_at_locked(cmd, 3000, response) != ESP_OK) return false;
    if (uart_write_bytes(MODEM_UART, data.data(), data.size()) != static_cast<int>(data.size())) return false;

    response.clear();
    TickDeadline deadline(5000);
    uint8_t buf[128];
    while (!deadline.expired()) {
        int got = uart_read_bytes(MODEM_UART, buf, sizeof(buf), pdMS_TO_TICKS(80));
        if (got <= 0) continue;
        preserve_uart_urcs(buf, static_cast<size_t>(got));
        response.append(reinterpret_cast<const char*>(buf), static_cast<size_t>(got));
        int final_code = at_final_result(response);
        if (final_code != 0) return final_code > 0;
        if (response.size() > 512) response.erase(0, response.size() - 512);
    }
    return false;
}

static int parse_mhttp_create_id(const std::string& resp)
{
    size_t p = resp.find("+MHTTPCREATE:");
    if (p == std::string::npos) return -1;
    p += strlen("+MHTTPCREATE:");
    size_t end = resp.find_first_of("\r\n", p);
    std::string token = resp.substr(p, end == std::string::npos ? std::string::npos : end - p);
    size_t comma = token.find(',');
    if (comma != std::string::npos) token.resize(comma);
    long id = -1;
    if (!parse_long_token(token, id) || id < 0 || id > 255) return -1;
    return static_cast<int>(id);
}

// ML307 MHTTP 错误码；PDP 有地址不代表 DNS 或目标服务器可达。
static const char* mhttp_error_detail(int code)
{
    switch (code) {
    case 1: return "域名解析失败，请检查域名及蜂窝 APN/DNS";
    case 2: return "连接服务器失败";
    case 3: return "连接服务器超时";
    case 4: return "SSL握手失败";
    case 5: return "连接异常断开";
    case 6: return "请求响应超时";
    case 7: return "接收数据解析失败";
    case 8: return "缓存空间不足";
    case 9: return "数据丢包";
    case 10: return "文件写入失败";
    default: return "未知错误";
    }
}

static void parse_mhttp_head(const std::string& head, int http_id, IdfCellularHttpResult& result,
                             bool& complete, bool& error)
{
    size_t comma = head.find(',');
    if (comma == std::string::npos) return;
    if (starts_with(head, "+MHTTPURC: \"header\"")) {
        long nums[4];
        int n = 0;
        if (parse_comma_longs(head.substr(comma + 1), nums, 4, n) && n >= 2 && nums[0] == http_id) {
            result.httpStatus = static_cast<int>(nums[1]);
            idf_logf("蜂窝HTTP响应状态: %d", result.httpStatus);
        }
    } else if (starts_with(head, "+MHTTPURC: \"content\"")) {
        long nums[5];
        int n = 0;
        if (parse_comma_longs(head.substr(comma + 1), nums, 5, n) && n >= 4 && nums[0] == http_id) {
            result.expectedBytes = static_cast<uint32_t>(std::max<long>(0, nums[1]));
            result.bytesRead = static_cast<uint32_t>(std::max<long>(0, nums[2]));
            uint32_t current = static_cast<uint32_t>(std::max<long>(0, nums[3]));
            if ((result.expectedBytes > 0 && result.bytesRead >= result.expectedBytes) || current == 0) {
                complete = true;
            }
        }
    } else if (starts_with(head, "+MHTTPURC: \"err\"")) {
        long nums[3];
        int n = 0;
        if (parse_comma_longs(head.substr(comma + 1), nums, 3, n) && n >= 2 && nums[0] == http_id) {
            result.mhttpError = static_cast<int>(nums[1]);
            result.message = "蜂窝HTTP错误码 " + std::to_string(result.mhttpError) +
                             "：" + mhttp_error_detail(result.mhttpError);
            idf_log_line(result.message.c_str());
            error = true;
            complete = true;
        }
    }
}

static int comma_count(const std::string& text)
{
    int count = 0;
    for (char ch : text) {
        if (ch == ',') ++count;
    }
    return count;
}

static bool send_mhttp_header_locked(int http_id, bool more, const std::string& line)
{
    char head[64];
    snprintf(head, sizeof(head), "AT+MHTTPHEADER=%d,%d,%u,\"",
             http_id, more ? 1 : 0, static_cast<unsigned>(line.size()));
    std::string cmd = head;
    cmd += line;
    cmd += "\"";
    std::string resp;
    return send_at_locked(cmd, 3000, resp) == ESP_OK;
}

static bool wait_mhttp_download_locked(int http_id, uint32_t timeout_ms, uint32_t min_bytes,
                                       IdfCellularHttpResult& result,
                                       const std::string& initial_response)
{
    TickDeadline deadline(timeout_ms);
    std::string head;
    head.reserve(280);
    bool skipping_data = false;
    bool complete = false;
    bool error = false;
    uint8_t buf[128];
    size_t initial_pos = 0;

    while (!deadline.expired() && !complete) {
        // 请求的 OK 与首个 HTTP URC 可能同包到达，先消费命令阶段已读的字节。
        bool from_initial = initial_pos < initial_response.size();
        int got;
        if (from_initial) {
            got = static_cast<int>(std::min(sizeof(buf), initial_response.size() - initial_pos));
            memcpy(buf, initial_response.data() + initial_pos, static_cast<size_t>(got));
            initial_pos += static_cast<size_t>(got);
        } else {
            got = uart_read_bytes(MODEM_UART, buf, sizeof(buf), pdMS_TO_TICKS(120));
            // 与命令接收阶段共用跨包状态，避免短信头/PDU 跨阶段时丢失或重复。
            if (got > 0) preserve_uart_urcs(buf, static_cast<size_t>(got));
        }
        if (got <= 0) continue;
        for (int i = 0; i < got && !complete; ++i) {
            char ch = static_cast<char>(buf[i]);
            if (skipping_data) {
                if (ch == '\n') {
                    skipping_data = false;
                    head.clear();
                }
                continue;
            }
            if (ch == '\r' || ch == '\n') {
                std::string line = idf_util_trim_copy(head);
                if (!line.empty()) {
                    if (starts_with(line, "+MHTTPURC: \"err\"")) {
                        parse_mhttp_head(line, http_id, result, complete, error);
                    }
                }
                head.clear();
                continue;
            }
            if (head.size() < 620) head += ch;

            int need_commas = 0;
            if (starts_with(head, "+MHTTPURC: \"content\"")) need_commas = 5;
            else if (starts_with(head, "+MHTTPURC: \"header\"")) need_commas = 4;
            if (need_commas > 0 && comma_count(head) >= need_commas) {
                parse_mhttp_head(head, http_id, result, complete, error);
                skipping_data = true;
                head.clear();
            }
        }
    }

    if (!complete) {
        result.message = "蜂窝HTTP响应等待超时";
        idf_log_line(result.message.c_str());
    } else if (!error && (result.httpStatus < 200 || result.httpStatus >= 400)) {
        result.message = "蜂窝HTTP状态异常：" + std::to_string(result.httpStatus);
    } else if (!error && result.bytesRead < min_bytes) {
        result.message = "蜂窝HTTP下载量不足：" + std::to_string(result.bytesRead) +
                         "/" + std::to_string(min_bytes) + " 字节";
    }
    return !error && complete && result.httpStatus >= 200 && result.httpStatus < 400 &&
           result.bytesRead >= min_bytes;
}

static bool valid_ip_address(const std::string& value)
{
    uint8_t address[16] = {};
    int family = value.find(':') == std::string::npos ? AF_INET : AF_INET6;
    if (inet_pton(family, value.c_str(), address) != 1) return false;
    size_t size = family == AF_INET ? 4 : 16;
    return std::any_of(address, address + size, [](uint8_t byte) { return byte != 0; });
}

static bool parse_cgpaddr_ip(const std::string& resp, std::string& ip)
{
    size_t p = resp.find("+CGPADDR:");
    if (p == std::string::npos) return false;
    size_t eol = resp.find('\n', p);
    if (eol == std::string::npos) eol = resp.size();
    p = resp.find(',', p);
    while (p != std::string::npos && p < eol) {
        size_t next = resp.find(',', p + 1);
        if (next == std::string::npos || next > eol) next = eol;
        std::string candidate = idf_util_trim_copy(resp.substr(p + 1, next - p - 1));
        candidate.erase(std::remove(candidate.begin(), candidate.end(), '"'), candidate.end());
        if (valid_ip_address(candidate)) {
            ip = candidate;
            return true;
        }
        p = next < eol ? next : std::string::npos;
    }
    return false;
}

static bool apn_valid_for_at(const std::string& apn)
{
    return apn.size() <= 96 && apn.find('"') == std::string::npos &&
           apn.find('\r') == std::string::npos && apn.find('\n') == std::string::npos;
}

static bool sample_cell_ip_once(void)
{
    std::string resp;
    std::string ip;
    if (send_ok("AT+CGPADDR=1", 3000, &resp) && parse_cgpaddr_ip(resp, ip)) {
        set_status_cell_ip(ip);
        idf_logf("蜂窝PDP IP: %s", ip.c_str());
        return true;
    }
    set_status_cell_ip("");
    return false;
}

static bool wait_pdp_ready_locked(uint32_t timeout_ms, std::string& ip)
{
    TickDeadline deadline(timeout_ms);
    while (!deadline.expired()) {
        std::string resp;
        if (send_at_locked("AT+CGPADDR=1", 3000, resp) == ESP_OK && parse_cgpaddr_ip(resp, ip)) {
            IdfModemStatus patch;
            patch.cellIp = ip;
            update_status(patch);
            idf_logf("蜂窝PDP已就绪，IP: %s", ip.c_str());
            return true;
        }
        vTaskDelay(pdMS_TO_TICKS(700));
    }
    idf_log_line("蜂窝PDP等待超时：未取得有效IP");
    return false;
}

static bool parse_muestats_cell(const std::string& resp, IdfModemStatus& patch)
{
    size_t line_pos = resp.find("\"scell\"");
    if (line_pos == std::string::npos) return false;
    size_t line_end = resp.find('\n', line_pos);
    if (line_end == std::string::npos) line_end = resp.size();
    std::string line = resp.substr(line_pos, line_end - line_pos);

    std::string parts[12];
    int count = 0;
    size_t pos = 0;
    while (pos <= line.size() && count < 12) {
        size_t comma = line.find(',', pos);
        if (comma == std::string::npos) comma = line.size();
        parts[count++] = idf_util_trim_copy(line.substr(pos, comma - pos));
        if (comma == line.size()) break;
        pos = comma + 1;
    }
    if (count <= 10) return false;

    bool got = false;
    if (!parts[7].empty()) {
        long value = 0;
        if (parse_long_token(parts[7], value) && value > -32768) {
            patch.rsrp = static_cast<int>(value / 10);
            got = true;
        }
    }
    if (!parts[8].empty()) {
        long value = 0;
        if (parse_long_token(parts[8], value) && value > -32768) {
            patch.rsrq = static_cast<int>(value / 10);
            got = true;
        }
    }
    if (!parts[10].empty()) {
        long value = 0;
        if (parse_long_token(parts[10], value) && value > -32768) {
            patch.sinr = static_cast<int>(value / 10);
            got = true;
        }
    }
    return got;
}

static bool parse_cesq_signal(const std::string& resp, IdfModemStatus& patch)
{
    size_t p = resp.find("+CESQ:");
    if (p == std::string::npos) return false;
    long values[6] = {};
    int count = 0;
    size_t value_start = p + strlen("+CESQ:");
    size_t line_end = resp.find_first_of("\r\n", value_start);
    std::string line = resp.substr(
        value_start, line_end == std::string::npos ? std::string::npos : line_end - value_start);
    if (!parse_comma_longs(line, values, 6, count) || count < 6) return false;
    bool got = false;
    if (values[4] >= 0 && values[4] <= 34) {
        patch.rsrq = static_cast<int>(values[4] / 2 - 20);
        got = true;
    }
    if (values[5] >= 0 && values[5] <= 97) {
        patch.rsrp = static_cast<int>(values[5] - 141);
        got = true;
    }
    return got;
}

static void sample_signal_detail_once(void)
{
    IdfModemStatus current = idf_modem_get_status();
    if (!current.modemReady) return;
    std::string resp;
    IdfModemStatus patch;
    bool got = false;
    if (send_ok("AT+MUESTATS=\"cell\"", 2000, &resp)) {
        got = parse_muestats_cell(resp, patch);
    }
    if (!got && send_ok("AT+CESQ", 2000, &resp)) {
        got = parse_cesq_signal(resp, patch);
    }
    if (!got) return;
    int next_rsrp = patch.rsrp != 999 ? patch.rsrp : current.rsrp;
    int next_rsrq = patch.rsrq != 999 ? patch.rsrq : current.rsrq;
    int next_sinr = patch.sinr != 999 ? patch.sinr : current.sinr;
    if (next_rsrp == 999 && next_rsrq == 999 && next_sinr == 999) return;

    update_status(patch, false, true);
}

static bool model_skips_cgact(void)
{
    IdfModemStatus status = idf_modem_get_status();
    if (status.model == "ML307Y") return true;
    std::string resp;
    if (!send_ok("AT+CGMM", 1000, &resp)) return false;
    std::string model = first_payload_line(resp, "AT+CGMM");
    if (!model.empty()) {
        IdfModemStatus patch;
        patch.model = model;
        update_status(patch);
    }
    return model == "ML307Y";
}

static bool apply_configured_data_mode_once(const IdfSimSettingsView& cfg, uint32_t active_timeout_ms,
                                            uint32_t inactive_timeout_ms)
{
    std::string resp;
    std::string apn = idf_util_trim_copy(cfg.apn);
    // 数据漫游策略：未勾选"允许数据漫游"且当前处于漫游(CEREG=5)时不激活蜂窝数据。
    // 启动阶段注册状态未知(stat=-1)会乐观激活，注册完成后由 enforce_roaming_data_policy 兜底关闭。
    bool want_data = cfg.dataEnabled &&
                     (cfg.roamingEnabled || idf_modem_get_status().ceregStat != 5);
    if (want_data) {
        if (!apn.empty() && apn_valid_for_at(apn)) {
            std::string cmd = "AT+CGDCONT=1,\"IP\",\"";
            cmd += apn;
            cmd += "\"";
            send_ok(cmd.c_str(), 3000, &resp);
        } else if (!apn.empty()) {
            idf_log_line("APN 包含非法字符，启动时未下发 CGDCONT");
        }
        send_ok("AT+CGACT=1,1", active_timeout_ms, &resp);
        // 已激活的 PDP 在部分固件上会对重复 CGACT 返回 ERROR；实际拿到 IP 才算可用。
        return sample_cell_ip_once();
    }

    if (s_cgact_deactivate_detaches) return true;
    bool was_registered = idf_modem_get_status().modemReady;
    bool ok = send_ok("AT+CGACT=0,1", inactive_timeout_ms, &resp);
    if (ok) {
        set_status_cell_ip("");
        if (was_registered) {
            // 部分严格遵循 3GPP LTE 的模组/固件去激活默认承载(CID=1)会直接触发 EPS 去附着；
            // 一旦确认去激活后立即掉网，本轮不再反复下发 CGACT=0,1，并尝试恢复网络附着。
            vTaskDelay(pdMS_TO_TICKS(500));
            std::string reg_resp;
            int stat = -1;
            if (send_ok("AT+CEREG?", 1200, &reg_resp) && parse_cereg(reg_resp, stat) &&
                stat != 1 && stat != 5) {
                s_cgact_deactivate_detaches = true;
                s_data_mode_retry_pending = false;
                idf_log_line("检测到 AT+CGACT=0,1 导致网络去附着，后续跳过数据去激活并恢复附着");
                send_ok("AT+CGATT=1", 3000);
            }
        }
    }
    return ok;
}

// 数据漫游策略兜底：未勾选"允许数据漫游"且当前漫游(stat=5)时确保蜂窝数据关闭。
// 启动阶段拿不到注册状态会先乐观激活，注册完成后在此关闭，避免漫游误跑流量。
// 此开关只控制数据 PDP；短信是否可用由 SIM、模组和运营商短信承载共同决定，
// 不能仅凭 CEREG/CREG 中的某一个状态判断。归属网络(stat=1)不干预，按常规激活。
static void enforce_roaming_data_policy(const IdfSimSettingsView& cfg, int stat)
{
    if (!cfg.dataEnabled || cfg.roamingEnabled) return;  // 未开数据或允许漫游数据：无需干预
    if (stat != 5) return;                                // 非漫游：归属网络按常规激活即可
    if (idf_modem_get_status().cellIp.empty()) return;    // 数据本就未激活，无需再关
    std::string resp;
    if (send_ok("AT+CGACT=0,1", 3000, &resp)) {
        set_status_cell_ip("");
        idf_log_line("数据漫游已关闭：检测到漫游，已停用蜂窝数据(不跑流量)");
    }
}

static void schedule_data_mode_retry(void)
{
    s_data_mode_retry_pending = true;
    s_data_mode_retry_count = 0;
    s_next_data_mode_retry = xTaskGetTickCount() + pdMS_TO_TICKS(MODEM_DATA_MODE_RETRY_GAP_MS);
}

static void apply_startup_data_mode(void)
{
    if (model_skips_cgact()) {
        idf_log_line("该型号跳过启动 CGACT 配置");
        return;
    }
    IdfSimSettingsView cfg = idf_config_get_sim_settings_view();
    bool ok = apply_configured_data_mode_once(cfg, 6000, 2500);
    if (ok) {
        idf_log_line(cfg.dataEnabled ? "已按配置启用蜂窝数据(AT+CGACT=1,1)"
                                     : "已禁用数据连接(AT+CGACT=0,1)，防止流量消耗");
    } else {
        idf_log_line(cfg.dataEnabled ? "启动时激活数据连接未成功，转入后台重试"
                                     : "启动时禁用数据连接未确认，转入后台重试");
        schedule_data_mode_retry();
    }
}

static bool plmn_valid(const std::string& plmn)
{
    if (plmn.empty()) return true;
    if (plmn.size() < 5 || plmn.size() > 6) return false;
    for (char ch : plmn) {
        if (!isdigit(static_cast<unsigned char>(ch))) return false;
    }
    return true;
}

static void apply_operator_if_configured(const IdfSimSettingsView& cfg)
{
    if (cfg.operatorPlmn.empty()) return;
    if (!plmn_valid(cfg.operatorPlmn)) {
        idf_log_line("运营商 PLMN 非法，启动时未下发 COPS");
        return;
    }
    std::string cmd = "AT+COPS=1,2,\"";
    cmd += cfg.operatorPlmn;
    cmd += "\"";
    std::string resp;
    esp_err_t err = idf_modem_send_at(cmd, 30000, resp);
    idf_logf("运营商: 锁定 PLMN %s %s", cfg.operatorPlmn.c_str(),
             err == ESP_OK ? "成功" : "失败(可能不可达)");
}

static bool process_data_mode_retry(void)
{
    if (!s_data_mode_retry_pending) return false;
    if (static_cast<int32_t>(xTaskGetTickCount() - s_next_data_mode_retry) < 0) return false;  // 回绕安全
    if (!at_channel_idle_now()) return false;

    ++s_data_mode_retry_count;
    IdfSimSettingsView cfg = idf_config_get_sim_settings_view();
    bool ok = apply_configured_data_mode_once(cfg, 8000, 3000);
    if (ok) {
        s_data_mode_retry_pending = false;
        idf_log_line(cfg.dataEnabled ? "后台重试：蜂窝数据已启用" : "后台重试：蜂窝数据已禁用");
    } else if (s_data_mode_retry_count >= MODEM_DATA_MODE_RETRY_MAX) {
        s_data_mode_retry_pending = false;
        idf_log_line("后台重试 CGACT 仍失败，保留当前模组状态");
    } else {
        s_next_data_mode_retry = xTaskGetTickCount() + pdMS_TO_TICKS(MODEM_DATA_MODE_RETRY_GAP_MS);
        idf_log_line("后台重试 CGACT 未成功，稍后再试");
    }
    return true;
}

static bool fetch_mhttp_once_locked(const std::string& protocol, const std::string& host,
                                    const std::string& path, const char* method,
                                    const char* content_type, const std::string& body,
                                    uint32_t min_response_bytes, IdfCellularHttpResult& result)
{
    for (int i = 0; i < 4; ++i) {
        std::string ignored;
        char cmd[24];
        snprintf(cmd, sizeof(cmd), "AT+MHTTPDEL=%d", i);
        send_at_locked(cmd, 1000, ignored, 256, 10);
    }

    std::string create_cmd = "AT+MHTTPCREATE=\"" + protocol + "://" + host + "\"";
    std::string resp;
    if (send_at_locked(create_cmd, 10000, resp, 1600, 1200) != ESP_OK) {
        result.message = "蜂窝HTTP创建失败";
        idf_logf("蜂窝HTTP创建失败: %s", resp.c_str());
        return false;
    }

    int http_id = parse_mhttp_create_id(resp);
    if (http_id < 0) {
        result.message = "蜂窝HTTP创建失败：未返回连接ID";
        return false;
    }

    char cmd[128];
    if (protocol == "https") {
        snprintf(cmd, sizeof(cmd), "AT+MHTTPCFG=\"ssl\",%d,1,0", http_id);
        send_at_locked(cmd, 5000, resp);
    }
    snprintf(cmd, sizeof(cmd), "AT+MHTTPCFG=\"encoding\",%d,0,0", http_id);
    send_at_locked(cmd, 3000, resp);
    if (min_response_bytes > 0) {
        send_mhttp_header_locked(http_id, true, "Cache-Control: no-cache, no-store, must-revalidate");
        send_mhttp_header_locked(http_id, false, "Pragma: no-cache");
    } else if (content_type && *content_type) {
        send_mhttp_header_locked(http_id, false, std::string("Content-Type: ") + content_type);
    }

    int method_value = strcmp(method, "POST") == 0 ? 2 : 1;
    if (method_value == 2 && !body.empty()) {
        snprintf(cmd, sizeof(cmd), "AT+MHTTPCONTENT=%d,0,%u", http_id,
                 static_cast<unsigned>(body.size()));
        if (!send_at_data_locked(cmd, body, resp)) {
            result.message = "蜂窝HTTP请求正文发送失败";
            snprintf(cmd, sizeof(cmd), "AT+MHTTPDEL=%d", http_id);
            send_at_locked(cmd, 2000, resp, 256, 20);
            return false;
        }
    }

    snprintf(cmd, sizeof(cmd), "AT+MHTTPCFG=\"encoding\",%d,1,1", http_id);
    send_at_locked(cmd, 3000, resp);
    std::string request_cmd = "AT+MHTTPREQUEST=" + std::to_string(http_id) + "," +
                              std::to_string(method_value) + ",0," + hex_encode_ascii(path);
    // 不额外排空下载数据；同包 URC 交给下载解析器，避免丢失快速错误/响应。
    if (send_at_locked(request_cmd, 10000, resp, 1400, 0) != ESP_OK) {
        result.message = "蜂窝HTTP请求发送失败";
        snprintf(cmd, sizeof(cmd), "AT+MHTTPDEL=%d", http_id);
        send_at_locked(cmd, 2000, resp, 256, 20);
        return false;
    }

    bool ok = wait_mhttp_download_locked(http_id, CELLULAR_HTTP_TIMEOUT_MS,
                                         min_response_bytes, result, resp);
    snprintf(cmd, sizeof(cmd), "AT+MHTTPDEL=%d", http_id);
    send_at_locked(cmd, 3000, resp, 256, 20);
    result.ok = ok;
    if (result.message.empty()) result.message = ok ? "蜂窝HTTP请求完成" : "蜂窝HTTP请求失败";
    return ok;
}

// 保号只临时激活 PDP，不写入持久配置；关闭失败必须让调用方看见。
static bool restore_cellular_data_locked(bool data_enabled, IdfCellularHttpResult& result)
{
    if (data_enabled) return true;
    std::string resp;
    for (int attempt = 0; attempt < 2; ++attempt) {
        if (send_at_locked("AT+CGACT=0,1", 5000, resp) == ESP_OK) {
            set_status_cell_ip("");
            idf_log_line("保号结束，已恢复蜂窝数据关闭状态");
            return true;
        }
    }
    if (!result.message.empty()) result.message += "；";
    result.message += "恢复蜂窝数据关闭状态失败，请检查模组，数据可能仍开启";
    result.ok = false;
    idf_log_line("恢复蜂窝数据关闭状态失败，数据可能仍开启");
    return false;
}

static esp_err_t cellular_http_request_impl(const std::string& url, const char* method,
                                            const char* content_type, const std::string& body,
                                            const IdfCellularHttpConfig& config,
                                            uint32_t min_response_bytes, bool keepalive,
                                            IdfCellularHttpResult& result)
{
    result = IdfCellularHttpResult();
    if (!s_started) {
        result.message = "模组尚未启动";
        return ESP_ERR_INVALID_STATE;
    }
    if (!method || (strcmp(method, "GET") != 0 && strcmp(method, "POST") != 0) ||
        body.size() > 4096 ||
        (content_type && (strchr(content_type, '\r') || strchr(content_type, '\n')))) {
        result.message = "蜂窝HTTP请求参数无效";
        return ESP_ERR_INVALID_ARG;
    }
    if (!keepalive && !config.dataEnabled) {
        result.message = "蜂窝数据未启用";
        return ESP_ERR_INVALID_STATE;
    }

    std::string protocol;
    std::string host;
    std::string path;
    if (!parse_http_url(url, protocol, host, path, result.message)) return ESP_ERR_INVALID_ARG;
    if (keepalive) {
        normalize_keepalive_url(protocol, host, path);
        append_no_cache_query(path);
    }

    if (xSemaphoreTakeRecursive(s_at_mutex,
                                pdMS_TO_TICKS(CELLULAR_HTTP_TIMEOUT_MS + 45000UL)) != pdTRUE) {
        result.message = "模组串口忙，蜂窝HTTP未执行";
        return ESP_ERR_TIMEOUT;
    }

    idf_logf("蜂窝HTTP请求: %s %s://%s", method, protocol.c_str(), host.c_str());
    std::string resp;
    std::string apn = idf_util_trim_copy(config.apn);
    if (!apn.empty() && apn_valid_for_at(apn)) {
        std::string cmd = "AT+CGDCONT=1,\"IP\",\"" + apn + "\"";
        send_at_locked(cmd, 3000, resp);
    }

    if (send_at_locked("AT+CGACT=1,1", 10000, resp) != ESP_OK) {
        idf_log_line("CGACT激活未返回OK，继续检查PDP地址");
    }
    std::string ip;
    if (!wait_pdp_ready_locked(CELLULAR_PDP_READY_TIMEOUT_MS, ip)) {
        set_status_cell_ip("");
        result.message = "蜂窝PDP未取得有效IP，请查看日志";
        restore_cellular_data_locked(config.dataEnabled, result);
        xSemaphoreGiveRecursive(s_at_mutex);
        return ESP_FAIL;
    }
    result.cellIp = ip;

    bool ok = fetch_mhttp_once_locked(protocol, host, path, method, content_type, body,
                                      min_response_bytes, result);
    if (keepalive && !ok && protocol == "https" && result.mhttpError == 4) {
        idf_log_line("保号HTTPS握手失败，改用HTTP重试一次");
        IdfCellularHttpResult retry;
        retry.cellIp = result.cellIp;
        ok = fetch_mhttp_once_locked("http", host, path, method, content_type, body,
                                     min_response_bytes, retry);
        result = retry;
    }

    if (!restore_cellular_data_locked(config.dataEnabled, result)) ok = false;
    result.ok = ok;
    xSemaphoreGiveRecursive(s_at_mutex);
    return ok ? ESP_OK : ESP_FAIL;
}

esp_err_t idf_modem_cellular_http_get(const std::string& url, const IdfCellularHttpConfig& config,
                                      IdfCellularHttpResult& result)
{
    return cellular_http_request_impl(url, "GET", nullptr, std::string(), config,
                                      CELLULAR_KEEPALIVE_MIN_BYTES, true, result);
}

esp_err_t idf_modem_cellular_http_request(const std::string& url, const char* method,
                                           const char* content_type, const std::string& body,
                                           const IdfCellularHttpConfig& config,
                                           IdfCellularHttpResult& result)
{
    return cellular_http_request_impl(url, method, content_type, body, config, 0, false, result);
}

static void sample_signal_once(void)
{
    std::string resp;
    if (!send_ok("AT+CSQ", 1000, &resp)) return;
    int csq = -1;
    int ber = 99;
    if (!parse_csq(resp, csq, ber)) return;
    IdfModemStatus patch;
    patch.csq = csq;
    patch.ber = ber;
    update_status(patch, false, true);
}

static bool sample_identity_once(bool log_summary = false, bool include_network_fields = true,
                                 bool refresh_missing_phone = false)
{
    IdfModemStatus before = idf_modem_get_status();
    bool need_static = !s_identity_static_attempted ||
                       before.mfr.empty() ||
                       before.model.empty() ||
                       before.fwver.empty();
    std::string resp;
    IdfModemStatus patch;

    // 固件/厂家信息基本不变；启动采样未完整前允许补采，完整后不再反复查询。
    if (need_static && before.mfr.empty()) {
        if (send_ok("AT+CGMI", 1000, &resp)) patch.mfr = first_payload_line(resp, "AT+CGMI");
        vTaskDelay(pdMS_TO_TICKS(150));
    }
    if (need_static && before.model.empty()) {
        if (send_ok("AT+CGMM", 1000, &resp)) patch.model = first_payload_line(resp, "AT+CGMM");
        vTaskDelay(pdMS_TO_TICKS(150));
    }
    if (need_static && before.fwver.empty()) {
        if (send_ok("AT+CGMR", 1000, &resp)) patch.fwver = first_payload_line(resp, "AT+CGMR");
        vTaskDelay(pdMS_TO_TICKS(150));
    }

    if (before.imei.size() < 14) {
        patch.imei = query_imei_from_modem();
        vTaskDelay(pdMS_TO_TICKS(150));
    }

    if (before.iccid.size() < 15) {
        patch.iccid = query_current_iccid();
        vTaskDelay(pdMS_TO_TICKS(150));
    }

    if (before.imsi.empty()) {
        if (send_ok("AT+CIMI", 1000, &resp)) {
            patch.imsi = first_digits_line(resp, 14, 16);
            if (patch.imsi.empty()) patch.imsi = first_digit_run(resp, 14, 16);
        }
        vTaskDelay(pdMS_TO_TICKS(150));
    }

    // 运营商/APN 是启动展示字段，注册完成后至少要拿到运营商；本机号码很多 SIM 不返回，不阻塞启动。
    bool need_network = include_network_fields &&
                        (!s_identity_network_attempted || before.operatorName.empty());
    if (need_network) {
        if (before.operatorName.empty()) {
            patch.operatorName = query_operator_from_modem();
            vTaskDelay(pdMS_TO_TICKS(150));
        }
        if (before.apnSim.empty()) {
            if (send_ok("AT+CGDCONT?", 1500, &resp)) patch.apnSim = parse_apn(resp);
            vTaskDelay(pdMS_TO_TICKS(150));
        }
    }
    // 本机号码是可选字段：显式刷新允许补查一次，不受已读取运营商影响。
    // 普通网页轮询不持续重试 CNUM；已读取的号码保留，换卡时由身份失效流程清除。
    if (include_network_fields && before.phone.empty() && (need_network || refresh_missing_phone)) {
        if (send_ok("AT+CNUM", 1500, &resp)) patch.phone = parse_cnum_phone(resp);
    }

    bool static_changed = (!patch.mfr.empty() && patch.mfr != before.mfr) ||
                          (!patch.model.empty() && patch.model != before.model) ||
                          (!patch.fwver.empty() && patch.fwver != before.fwver) ||
                          (!patch.imei.empty() && patch.imei != before.imei) ||
                          (!patch.iccid.empty() && patch.iccid != before.iccid) ||
                          (!patch.imsi.empty() && patch.imsi != before.imsi);
    bool network_changed = (!patch.operatorName.empty() && patch.operatorName != before.operatorName) ||
                           (!patch.apnSim.empty() && patch.apnSim != before.apnSim) ||
                           (!patch.phone.empty() && patch.phone != before.phone);
    bool material_static_change = (!patch.imei.empty() && !before.imei.empty() && patch.imei != before.imei) ||
                                  (!patch.iccid.empty() && !before.iccid.empty() && patch.iccid != before.iccid) ||
                                  (!patch.imsi.empty() && !before.imsi.empty() && patch.imsi != before.imsi);
    bool changed = static_changed || network_changed;
    update_status(patch, true, false);
    IdfModemStatus after = idf_modem_get_status();
    s_identity_static_attempted = !after.mfr.empty() && !after.model.empty() && !after.fwver.empty();
    if (include_network_fields) {
        s_identity_network_attempted = !after.operatorName.empty();
    }
    if (material_static_change) {
        ESP_LOGI(TAG, "identity changed imei=%s iccid=%s imsi=%s",
                 after.imei.empty() ? "-" : after.imei.c_str(),
                 after.iccid.empty() ? "-" : after.iccid.c_str(),
                 after.imsi.empty() ? "-" : after.imsi.c_str());
        idf_logf("模组身份变化 IMEI=%s ICCID=%s IMSI=%s",
                 after.imei.empty() ? "-" : after.imei.c_str(),
                 after.iccid.empty() ? "-" : after.iccid.c_str(),
                 after.imsi.empty() ? "-" : after.imsi.c_str());
    }
    save_identity_cache(patch.imei, patch.iccid);
    if (log_summary) {
        idf_logf("模组信息采样完成：ICCID %s，运营商 %s，本机号码 %s",
                 is_iccid_text(after.iccid) ? "已读取" : "未读到",
                 after.operatorName.empty() ? "未读到" : "已读取",
                 after.phone.empty() ? "未读到，可手动设置或再次刷新" : "已读取");
    }
    return changed;
}

static void modem_en_gpio_init(void)
{
    gpio_config_t io = {};
    io.pin_bit_mask = 1ULL << MODEM_EN;
    io.mode = GPIO_MODE_OUTPUT;
    io.pull_up_en = GPIO_PULLUP_DISABLE;
    io.pull_down_en = GPIO_PULLDOWN_DISABLE;
    io.intr_type = GPIO_INTR_DISABLE;
    gpio_config(&io);
}

// 只拉高 EN 保持/接通供电，不做断电周期(热启动探测用)。
// 先写输出寄存器再配方向：gpio_config 切到输出的瞬间即输出高，
// 避免默认输出 0 造成 EN 瞬时拉低、给在运行的模组一个断电毛刺
static void modem_power_hold_on(void)
{
    gpio_set_level(MODEM_EN, 1);
    modem_en_gpio_init();
    gpio_set_level(MODEM_EN, 1);
}

static void modem_power_cycle(void)
{
    modem_en_gpio_init();

    set_phase("powering");
    gpio_set_level(MODEM_EN, 0);
    vTaskDelay(pdMS_TO_TICKS(MODEM_POWERDOWN_MS - 250));
    // 部分 ML307A 开发板未接 EN 引脚或 EN 逻辑不切断模组供电；拉低后若仍能应答 AT，
    // 说明硬断电未生效，立即改用 AT+CFUN=1,1 软重启，避免“伪重启”后仍卡在异常状态。
    bool still_alive = send_ok("AT", 250);
    gpio_set_level(MODEM_EN, 1);
    if (still_alive) {
        idf_log_line("MODEM_EN 拉低后模组仍有 AT 响应，改用 AT+CFUN=1,1 软重启");
        send_ok("AT+CFUN=1,1", 15000);
        vTaskDelay(pdMS_TO_TICKS(5000));
        return;
    }
    vTaskDelay(pdMS_TO_TICKS(MODEM_POWERUP_MIN_MS));
}

static bool wait_at_ready(void)
{
    TickDeadline deadline(MODEM_POWERUP_MAX_MS);
    while (!deadline.expired()) {
        if (send_ok("AT", 700)) return true;
        vTaskDelay(pdMS_TO_TICKS(250));
    }
    return false;
}

static bool modem_hot_start_allowed(esp_reset_reason_t reason)
{
    switch (reason) {
        case ESP_RST_PANIC:
        case ESP_RST_INT_WDT:
        case ESP_RST_TASK_WDT:
        case ESP_RST_WDT:
        case ESP_RST_CPU_LOCKUP:
            return true;
        default:
            return false;
    }
}

static bool modem_quick_start_allowed(esp_reset_reason_t reason)
{
    switch (reason) {
        case ESP_RST_POWERON:
        case ESP_RST_SW:
        case ESP_RST_EXT:
            return true;
        default:
            return false;
    }
}

// 解析 AT+CPMS 设置命令的响应 "+CPMS: <used1>,<total1>,<used2>,<total2>,<used3>,<total3>"，
// 输出 <mem1> 总容量。查询响应(+CPMS: "SM",0,0,...)带引号存储名会解析失败，恰好只匹配设置响应。
static bool parse_cpms_total(const std::string& resp, long& total)
{
    size_t p = resp.find("+CPMS:");
    if (p == std::string::npos) return false;
    std::string line = line_containing(resp, p);
    const char* token = strstr(line.c_str(), "+CPMS:");
    if (!token) return false;
    long values[6] = {};
    int count = 0;
    if (!parse_comma_longs(token + strlen("+CPMS:"), values, 6, count) || count < 2) return false;
    total = values[1];
    return true;
}

static int sms_storage_code(const char* name)
{
    if (strcmp(name, "MT") == 0) return 0;
    if (strcmp(name, "ME") == 0) return 1;
    if (strcmp(name, "SM") == 0) return 2;
    return -1;
}

static void log_sms_storage_if_changed(const char* name)
{
    int current = sms_storage_code(name);
    int previous = s_logged_sms_storage_code.exchange(current, std::memory_order_relaxed);
    if (previous == current) return;
    // 首次 MT 是常规路径不提示；非 MT 或后续类型变化才记录，避免周期性 CPMS 重申刷屏。
    if (previous != -1 || current != 0) idf_logf("短信存储使用 %s", name);
}

// 按优先级选择短信存储：MT → ME → SM。部分可写 eSIM 的 SM 存储返回 OK 但容量为
// 0,0(issue #3)，此时短信实际无处可存，必须视为不可用并继续尝试下一候选；
// 响应里解析不出容量的按可用处理(不同固件设置命令可能只回 OK)。
static bool select_sms_storage(void)
{
    static const struct { const char* cmd; const char* name; } kCandidates[] = {
        {"AT+CPMS=\"MT\",\"MT\",\"MT\"", "MT"},
        {"AT+CPMS=\"ME\",\"ME\",\"ME\"", "ME"},
        {"AT+CPMS=\"SM\",\"SM\",\"SM\"", "SM"},
    };
    for (const auto& c : kCandidates) {
        std::string resp;
        if (!send_ok(c.cmd, 1500, &resp)) continue;
        long total = -1;
        if (parse_cpms_total(resp, total) && total <= 0) {
            idf_logf("短信存储 %s 容量为 0，尝试下一候选", c.name);
            continue;
        }
        log_sms_storage_if_changed(c.name);
        return true;
    }
    idf_log_line("警告: 无可用短信存储(MT/ME/SM 均不可用)，短信接收可能失败");
    return false;
}

void idf_modem_reassert_sms_storage(void)
{
    // 供短信任务周期性重申：模组自发复位(未被 ESP 侧察觉)后 CPMS 会回落到固件
    // 默认存储(常为 SM)；SM 容量为 0 的 eSIM 上短信从此无处可存，接收静默死亡，
    // 而 AT 探测/发送一切正常——"先能收后失效"的典型固件侧成因。
    // select_sms_storage 内部走加锁的 AT 通道，跨任务调用安全。
    select_sms_storage();
}

static bool configure_sms_and_registration(void)
{
    send_ok("ATE0", 1000);
    send_ok("AT+CMEE=1", 1200);  // 明确返回 +CMS/+CME 数字错误，避免只有笼统 ERROR
    // 直推 +CMT 使用 Phase 2+ 确认流程；收到每个 PDU 后由短信任务发送 AT+CNMA=0。
    // ML307R 手册明确指出可靠的 TA-TE 短信传输需要 +CNMA，否则连续长短信可能只上报一段。
    bool phase2_ok = send_ok("AT+CSMS=1", 1200);
    bool pdu_mode_ok = send_ok("AT+CMGF=0", 1200);
    // 统一补收路径的短信存储位置：特殊类别/启动期落盘后，+CMTI 与 CMGL/CMGR
    // 必须查看同一存储，否则兜底索引会指向另一块存储。
    bool storage_ok = select_sms_storage();
    // 普通短信直接以 +CMT 送到 ESP32，绕过部分 eSIM/模组存储只留下末段的问题；
    // +CMTI 与 CMGL 轮询仍保留，补收启动期或特殊类别落盘的短信。
    bool cnmi_ok = send_ok("AT+CNMI=2,2,0,0,0", 1200);
    send_ok("AT+CEREG=2", 1200);
    // 开启主叫号码上报：来电时模组主动上报 RING + +CLIP: "号码",...，供来电通知使用。
    // 无语音能力的卡/模组下该指令可能 ERROR，忽略即可(收不到来电就不会有 URC)。
    send_ok("AT+CLIP=1", 1200);
    // NET 指示灯开关(ML307R: AT+MLED=0,<0/1>)：每次初始化按保存的配置下发，
    // 覆盖模组记住的上次状态
    send_ok(idf_config_net_led_enabled() ? "AT+MLED=0,1" : "AT+MLED=0,0", 1200);
    bool sms_ready = phase2_ok && pdu_mode_ok && storage_ok && cnmi_ok;
    if (!sms_ready) idf_log_line("短信收发配置未完整生效，将在后续健康检查中重试");
    return sms_ready;
}

static bool response_has_compact(std::string response, const char* expected)
{
    response.erase(std::remove_if(response.begin(), response.end(), [](unsigned char ch) {
        return isspace(ch);
    }), response.end());
    return response.find(expected) != std::string::npos;
}

static void query_sms_receive_config(bool& phase2, bool& pdu, bool& cnmi)
{
    std::string resp;
    phase2 = send_ok("AT+CSMS?", 1200, &resp) && response_has_compact(resp, "+CSMS:1,");
    pdu = send_ok("AT+CMGF?", 1200, &resp) && response_has_compact(resp, "+CMGF:0");
    cnmi = send_ok("AT+CNMI?", 1200, &resp) &&
           response_has_compact(resp, "+CNMI:2,2,0,0,0");
}

bool idf_modem_sms_health_check(std::string& summary)
{
    summary.clear();
    if (!idf_modem_get_status().atReady) {
        idf_modem_request_reset(true);
        summary = "模组 AT 未就绪，已请求模组硬重启";
        idf_logf("每日短信体检异常: %s", summary.c_str());
        return false;
    }

    std::string resp;
    int stat = -1;
    bool registered = send_ok("AT+CEREG?", 1200, &resp) && parse_cereg(resp, stat) &&
                      (stat == 1 || stat == 5);
    bool phase2 = false;
    bool pdu = false;
    bool cnmi = false;
    query_sms_receive_config(phase2, pdu, cnmi);
    bool storage = select_sms_storage();
    bool initially_ok = registered && phase2 && pdu && cnmi && storage;

    if (!phase2 || !pdu || !cnmi || !storage) {
        configure_sms_and_registration();
        stat = -1;
        registered = send_ok("AT+CEREG?", 1200, &resp) && parse_cereg(resp, stat) &&
                     (stat == 1 || stat == 5);
        query_sms_receive_config(phase2, pdu, cnmi);
        storage = select_sms_storage();
    }

    bool final_ok = registered && phase2 && pdu && cnmi && storage;
    char state[192];
    snprintf(state, sizeof(state),
             "注册=%s，Phase2+=%s，PDU=%s，CNMI=%s，存储=%s（不含运营商端到端投递）",
             registered ? "正常" : "异常", phase2 ? "正常" : "异常", pdu ? "正常" : "异常",
             cnmi ? "正常" : "异常", storage ? "正常" : "异常");

    if (initially_ok) {
        summary = std::string("正常：") + state;
        idf_logf("每日短信体检通过: %s", summary.c_str());
        return true;
    }
    if (final_ok) {
        summary = std::string("发现异常，已修复：") + state;
    } else {
        idf_modem_request_reset(true);
        summary = std::string("异常未恢复，已请求模组硬重启：") + state;
    }
    idf_logf("每日短信体检异常: %s", summary.c_str());
    return false;
}

// 锁 PIN/PUK 的 SIM 仍然在位，热插拔检测不能把它当成拔卡并触发重启循环。
static bool query_sim_present(void)
{
    std::string state = query_sim_state();
    return state != "absent" && state != "unknown";
}

static bool sim_state_is_locked(const std::string& state)
{
    return state == "pin" || state == "puk" || state == "other";
}

// 确保模组处于全功能模式(CFUN=1)：若处于 CFUN=0/4（例如冷启动射频未开或异常留在飞行模式），
// 仅凭 AT/CPIN 可能看到卡在位但永远不会搜网注册。
static bool ensure_modem_full_functionality(void)
{
    std::string resp;
    int fun = -1;
    if (!send_ok("AT+CFUN?", 1500, &resp) || !parse_cfun(resp, fun)) return false;
    if (fun == 1) return true;
    idf_logf("模组当前处于 CFUN=%d，切回全功能模式(AT+CFUN=1)", fun);
    if (!send_ok("AT+CFUN=1", 5000)) return false;
    vTaskDelay(pdMS_TO_TICKS(1000));
    return true;
}

// 软件重置 SIM 供电与射频协议栈(AT+CFUN=0 -> 1)：等价于热插拔 SIM 卡触发的重读卡与重新入网，
// 且不依赖 MODEM_EN 硬件断电引脚，用于修复 ML307A 等模组冷启动后需热插拔 SIM 才能工作的问题。
static bool sim_rf_soft_reset(const char* reason)
{
    idf_logf("执行软件 SIM/射频重置(CFUN=0->1)：%s", reason ? reason : "状态恢复");
    send_ok("AT+CFUN=0", 5000);
    vTaskDelay(pdMS_TO_TICKS(1500));
    bool ok = send_ok("AT+CFUN=1", 5000);
    vTaskDelay(pdMS_TO_TICKS(1500));
    send_ok("ATE0", 1000);
    send_ok("AT+CMEE=1", 1200);
    return ok;
}

// 启动/重启后给 SIM 卡初始化留出短暂稳定窗口：AT 响应往往早于 SIM 就绪，单次 CPIN? 失败
// 不应直接落入 30 秒退避；若冷启动始终未读到 SIM(且非锁卡)，补做一次 CFUN=0->1 软件重读卡。
static bool wait_sim_ready_at_startup(bool allow_soft_reset)
{
    ensure_modem_full_functionality();
    auto poll_once_window = []() {
        TickDeadline deadline(SIM_STARTUP_WAIT_MS);
        while (true) {
            if (try_unlock_sim(false)) return true;
            std::string state = idf_modem_get_status().simState;
            if (sim_state_is_locked(state) || deadline.expired()) return false;
            vTaskDelay(pdMS_TO_TICKS(1000));
        }
    };
    if (poll_once_window()) return true;
    if (!allow_soft_reset) return false;
    if (sim_state_is_locked(idf_modem_get_status().simState)) return false;
    sim_rf_soft_reset("开机未检测到 SIM 就绪");
    return poll_once_window();
}

static bool wait_startup_registration(int max_checks, int& stat)
{
    stat = -1;
    for (int i = 0; i < max_checks; ++i) {
        std::string resp;
        if (send_ok("AT+CEREG?", 1200, &resp) && parse_cereg(resp, stat)) {
            IdfModemStatus reg_patch;
            reg_patch.ceregStat = stat;
            reg_patch.phase = (stat == 1 || stat == 5) ? "sampling" : "registering";
            reg_patch.modemReady = (stat == 1 || stat == 5);
            update_status(reg_patch);
            if (reg_patch.modemReady) return true;
        }
        vTaskDelay(pdMS_TO_TICKS(1500));
    }
    return false;
}

// 重启后 AT 握手失败时置位：一旦后续任何探测发现 AT 恢复，立即补跑完整初始化
// (ATE0/CMGF/CNMI/CEREG/CGACT)。否则模组以默认配置运行——回显开着、URC 不上报、
// 数据连接按模组默认自动激活(产生流量费，恰是本项目要防止的)。
static bool s_reinit_pending = false;

static bool handle_reset_request_if_any(void)
{
    // 逻辑通道尚未关闭时重启会把 eSIM 操作截断；切卡成功后 idf_esim 请求的软重启
    // 会等到 APDU 会话结束(深度归零)才执行。
    if (s_esim_operation_depth.load(std::memory_order_relaxed) != 0) return false;
    int request = s_reset_request.exchange(0, std::memory_order_relaxed);
    if (request == 0) return false;

    IdfModemStatus patch;
    patch.phase = "powering";
    patch.atReady = false;
    patch.modemReady = false;
    update_status(patch);
    reset_identity_sampling_state();
    if (request == 2) {
        idf_log_line("执行模组硬重启");
        modem_power_cycle();
    } else {
        idf_log_line("执行模组软重启");
        send_ok("AT+CFUN=1,1", 15000);
        vTaskDelay(pdMS_TO_TICKS(5000));
    }

    if (!wait_at_ready()) {
        set_phase("failed");
        idf_log_line("模组重启后 AT 握手失败，等待恢复后补跑初始化");
        s_reinit_pending = true;
        s_reset_completed_seq.fetch_add(1, std::memory_order_release);
        return true;
    }
    patch = {};
    patch.started = true;
    patch.atReady = true;
    patch.modemReady = false;
    patch.phase = "at_ready";
    update_status(patch);
    if (wait_sim_ready_at_startup(false)) {
        configure_sms_and_registration();
        set_phase("registering");
        apply_startup_data_mode();
    }
    s_reinit_pending = false;
    s_reset_completed_seq.fetch_add(1, std::memory_order_release);
    return true;
}

// AT 恢复后的补初始化（配合 s_reinit_pending）
static void run_pending_reinit_if_recovered(void)
{
    if (!s_reinit_pending) return;
    if (!at_channel_idle_now()) return;
    if (!send_ok("AT", 700)) return;
    idf_log_line("模组 AT 已恢复，补跑短信/注册/数据配置");
    IdfModemStatus patch;
    patch.started = true;
    patch.atReady = true;
    patch.modemReady = false;
    patch.phase = "at_ready";
    update_status(patch);
    if (wait_sim_ready_at_startup(false)) {
        configure_sms_and_registration();
        set_phase("registering");
        apply_startup_data_mode();
    }
    s_reinit_pending = false;
}

static void modem_task(void*)
{
    IdfModemStatus patch;
    patch.started = true;
    patch.phase = "powering";
    update_status(patch);
    reset_identity_sampling_state();

    bool at_ready = false;
    esp_reset_reason_t reset_reason = esp_reset_reason();
    // 热启动快路径只留给崩溃/看门狗等意外复位；正常上电/软件重启先快速拉高 EN 探测，
    // 能直接 AT 就省掉强制断电周期。USB/串口复位仍冷启动，避免烧录后沿用半初始化状态。
    if (modem_hot_start_allowed(reset_reason)) {
        modem_power_hold_on();
        if (wait_at_ready()) {
            at_ready = true;
            idf_log_line("模组已在运行，跳过断电上电(热启动)");
        } else {
            idf_log_line("意外复位后热启动探测失败，改为模组冷启动");
        }
    } else if (modem_quick_start_allowed(reset_reason)) {
        modem_power_hold_on();
        if (wait_at_ready()) {
            at_ready = true;
            idf_logf("复位原因 %d，模组快速上电完成", static_cast<int>(reset_reason));
        } else {
            idf_logf("复位原因 %d，模组快速上电超时，改为冷启动", static_cast<int>(reset_reason));
        }
    } else {
        idf_logf("复位原因 %d，模组执行冷启动", static_cast<int>(reset_reason));
    }

    if (!at_ready) {
        // 启动握手：失败绝不放弃(Arduino 版靠 modemHealthTick 无限恢复)。任务一旦退出，
        // 网页重启模组、URC 轮询、健康探测全部失效，设备只能整机断电才能恢复。
        modem_power_cycle();
        int round = 0;
        uint32_t retry_gap_ms = 5000;
        while (!wait_at_ready()) {
            set_phase("failed");
            ++round;
            ESP_LOGE(TAG, "AT 握手超时(第%d轮)", round);
            idf_logf("模组 AT 握手超时(第%d轮)，稍后重新上电重试", round);
            s_reset_request.store(0, std::memory_order_relaxed);  // 重启请求由本轮上电一并满足
            vTaskDelay(pdMS_TO_TICKS(retry_gap_ms));
            if (retry_gap_ms < 60000) retry_gap_ms *= 2;  // 5s→10s→…→60s 封顶，避免热循环
            modem_power_cycle();
        }
    }

    patch = {};
    patch.started = true;
    patch.atReady = true;
    patch.phase = "at_ready";
    update_status(patch);
    ESP_LOGI(TAG, "AT 已就绪");
    idf_log_line("模组 AT 已就绪");

    bool sim_ready = wait_sim_ready_at_startup(true);
    TickType_t last_sim_unlock_check = xTaskGetTickCount();
    uint8_t sim_unlock_retry_level = 0;
    bool sms_configured = false;
    if (sim_ready) {
        sms_configured = configure_sms_and_registration();
        set_phase("registering");
        apply_startup_data_mode();
    }

    int stat = -1;
    bool registered = sim_ready && wait_startup_registration(20, stat);
    // 开机已识别到 SIM 卡但迟迟未能入网时，自动执行一次软件 SIM/射频重置(CFUN=0->1)，
    // 等价于热插拔 SIM 卡重新初始化；恢复流程中先完成 CEREG 入网再应用 CGACT，
    // 避免部分 ML307A 固件因冷启动读卡异常或入网前 CGACT=0,1 干扰而卡死在未注册态。
    if (sim_ready && !registered) {
        s_data_mode_retry_pending = false;
        sim_rf_soft_reset("开机 SIM 已就绪但网络未注册");
        sim_ready = wait_sim_ready_at_startup(false);
        if (sim_ready) {
            sms_configured = configure_sms_and_registration();
            set_phase("registering");
            registered = wait_startup_registration(20, stat);
            if (registered) {
                apply_startup_data_mode();
                if (s_cgact_deactivate_detaches) registered = wait_startup_registration(15, stat);
            }
        }
    }
    bool post_register_done = false;
    TickType_t last_identity = 0;
    uint8_t identity_retry_level = 0;
    bool sms_reconfigure_pending = !registered || !sms_configured;
    if (!sim_ready) {
        // 锁卡/无卡状态由 try_unlock_sim 写入，后台按退避间隔重查。
    } else if (!registered) {
        set_phase("failed");
    } else {
        // 与热插拔/重启恢复保持一致：开机在 CPIN READY 阶段下发的 CSMS/CMGF/CPMS/CNMI
        // 可能在模组异步完成短信栈初始化时回落默认值，注册稳定后立即再重申一次。
        sms_reconfigure_pending = !configure_sms_and_registration();
        IdfSimSettingsView cfg = idf_config_get_sim_settings_view();
        apply_operator_if_configured(cfg);
        if (cfg.dataEnabled) sample_cell_ip_once();
        enforce_roaming_data_policy(cfg, stat);
        // 注册成功后立即做一轮首页基础信息采样；Web/WiFi 已先启动，不会阻塞页面打开。
        sample_signal_once();
        sample_signal_detail_once();
        sample_identity_once(false, true);
        last_identity = xTaskGetTickCount();
        post_register_done = startup_sampling_done();
        set_phase(post_register_done ? "ready" : "sampling");
    }

    TickType_t last_signal = 0;
    TickType_t last_detail = 0;
    TickType_t last_health = 0;
    TickType_t last_cell_ip = 0;
    int health_fail_count = 0;
    int dereg_count = 0;
    bool dereg_soft_reset_tried = false;
    TickType_t last_sim_check = 0;
    // 冷启动后同样给 SIM/CPIN 留出稳定窗口，避免开机早期抖动被误判为运行中插拔。
    int64_t sim_check_not_before_us = esp_timer_get_time() + 30LL * 1000LL * 1000LL;
    int sim_present = -1;  // -1=未知(仅记基线) 0=无卡 1=有卡
    while (true) {
        bool reset_handled = handle_reset_request_if_any();
        run_pending_reinit_if_recovered();
        if (!sim_ready && idf_modem_get_status().simState == "ready") sim_ready = true;
        TickType_t now = xTaskGetTickCount();
        if (reset_handled) {
            sim_ready = idf_modem_get_status().simState == "ready";
            // 运行中重启不能沿用重启前的局部注册状态；否则 status 已进入 registering，
            // 但本任务仍以 registered=true 按 60 秒慢周期探测，换卡后恢复会被无谓拖延。
            registered = false;
            post_register_done = false;
            health_fail_count = 0;
            dereg_count = 0;
            dereg_soft_reset_tried = false;
            last_health = 0;
            last_cell_ip = 0;
            last_identity = 0;
            identity_retry_level = 0;
            last_sim_unlock_check = now;
            sim_unlock_retry_level = 0;
            last_sim_check = now;  // 给 SIM 上电初始化留出一个完整检测周期
            sim_check_not_before_us = esp_timer_get_time() + 30LL * 1000LL * 1000LL;
            sim_present = -1;
            sms_reconfigure_pending = true;
        }
        int unlock_request = s_sim_unlock_request.exchange(0, std::memory_order_relaxed);
        bool sim_unlock_checked = false;
        const bool was_sim_ready = sim_ready;
        if (unlock_request != 0) {
            if (!at_channel_idle_now()) {
                s_sim_unlock_request.store(unlock_request, std::memory_order_relaxed);
            } else {
                if (unlock_request == 1) s_last_pin_attempt_key.clear();
                sim_ready = try_unlock_sim(unlock_request == 2);
                sim_unlock_checked = true;
                last_sim_unlock_check = now;
                sim_unlock_retry_level = 0;
            }
        }
        bool sim_unlock_retry_due = !sim_ready &&
                                    now - last_sim_unlock_check >= pdMS_TO_TICKS(
                                        modem_retry_delay_ms(sim_unlock_retry_level));
        if (!sim_unlock_checked && sim_unlock_retry_due && at_channel_idle_now()) {
            sim_ready = try_unlock_sim(false);
            sim_unlock_checked = true;
            last_sim_unlock_check = now;
            if (sim_ready) {
                sim_unlock_retry_level = 0;
            } else if (sim_unlock_retry_level + 1 < MODEM_RETRY_DELAY_COUNT) {
                ++sim_unlock_retry_level;
            }
        }
        // 仅在 SIM 从未就绪变为就绪，或当前本就尚未注册时重走注册流程；
        // 已在网状态下修改 SIM 凭据不应把正常在线的 registered 状态误重置为 registering
        if (sim_unlock_checked && sim_ready && (!was_sim_ready || !registered) && at_channel_idle_now()) {
            configure_sms_and_registration();
            set_phase("registering");
            apply_startup_data_mode();
            registered = false;
            post_register_done = false;
            last_identity = 0;
            identity_retry_level = 0;
            sms_reconfigure_pending = true;
            last_health = 0;
        }
        if (process_data_mode_retry()) {
            vTaskDelay(pdMS_TO_TICKS(200));
            continue;
        }
        // 用户手动刷新会绕过常规间隔并尽快跑一轮；若 AT 正忙，请求保留到下轮空闲时执行。
        bool force_sample = s_status_sampling.pending();
        bool web_active = force_sample ||
                          (esp_timer_get_time() -
                           s_last_web_poll_us.load(std::memory_order_relaxed)) < WEB_POLL_ACTIVE_WINDOW_US;
        bool startup_sampling = registered && !post_register_done;
        bool identity_retry_due = !startup_info_complete() &&
                                  (last_identity == 0 ||
                                   now - last_identity >= pdMS_TO_TICKS(
                                       modem_retry_delay_ms(identity_retry_level)));
        // 手动刷新仅查询状态，即使 SIM 尚未就绪也允许执行；绝不提交 PIN/PUK。
        // AT 未就绪或被短信/eSIM 占用时保留请求，不能把排队误报为完成。
        bool can_sample = sim_ready || (force_sample && idf_modem_get_status().atReady);
        if (can_sample && (web_active || startup_sampling || identity_retry_due) && at_channel_idle_now()) {
            uint32_t sample_request = 0;
            if (force_sample) {
                sample_request = s_status_sampling.begin();
                idf_log_line("模组信息刷新开始");
            }
            const IdfSimSettingsView sim_cfg = idf_config_get_sim_settings_view();
            if (sim_cfg.dataEnabled && idf_modem_get_status().cellIp.empty() &&
                (last_cell_ip == 0 ||
                 now - last_cell_ip > pdMS_TO_TICKS(MODEM_DATA_MODE_RETRY_GAP_MS))) {
                sample_cell_ip_once();
                last_cell_ip = now;
            }
            if (startup_sampling || force_sample || last_signal == 0 ||
                now - last_signal > pdMS_TO_TICKS(SIGNAL_INTERVAL_WEB_MS)) {
                sample_signal_once();
                last_signal = now;
            }
            if (startup_sampling || force_sample || last_detail == 0 ||
                now - last_detail > pdMS_TO_TICKS(SIGNAL_DETAIL_INTERVAL_WEB_MS)) {
                sample_signal_detail_once();
                last_detail = now;
            }
            if (startup_sampling || force_sample || identity_retry_due) {
                bool identity_changed = sample_identity_once(force_sample, sim_ready, force_sample);
                last_identity = now;
                if (startup_info_complete() || identity_changed) {
                    identity_retry_level = 0;
                } else if (identity_retry_level + 1 < MODEM_RETRY_DELAY_COUNT) {
                    ++identity_retry_level;
                }
            }
            if (startup_sampling && startup_sampling_done()) {
                set_phase("ready");
                post_register_done = true;
            }
            if (force_sample) s_status_sampling.finish(sample_request);
        }
        // 正常态按 60s 健康探测；未注册但并非已确认无卡时缩短到 5s，
        // 让热插拔/自动重启后的注册恢复不必最多再等一分钟。
        uint32_t health_interval_ms = 60000UL;
        if (!registered && sim_present != 0) health_interval_ms = 5000UL;
        else if (sms_reconfigure_pending && sim_present != 0) health_interval_ms = 15000UL;
        if (sim_ready && (reset_handled || now - last_health > pdMS_TO_TICKS(health_interval_ms)) &&
            at_channel_idle_now()) {
            last_health = now;
            std::string resp;
            if (send_ok("AT+CEREG?", 1200, &resp) && parse_cereg(resp, stat)) {
                health_fail_count = 0;
                bool now_ready = (stat == 1 || stat == 5);
                IdfModemStatus reg_patch;
                reg_patch.ceregStat = stat;
                reg_patch.modemReady = now_ready;
                reg_patch.phase = now_ready ? (post_register_done ? "ready" : "sampling") : "registering";
                update_status(reg_patch);
                if (now_ready) {
                    registered = true;
                    dereg_count = 0;
                    dereg_soft_reset_tried = false;
                    bool sms_reconfigured_now = false;
                    if (sms_reconfigure_pending) {
                        // CPIN READY 之后模组仍可能异步重建短信栈并回落默认设置；
                        // 必须在真正注册成功的稳定点再次写入 PDU/CNMI/CPMS。
                        idf_log_line("网络重新注册成功，重申短信收发配置");
                        sms_reconfigure_pending = !configure_sms_and_registration();
                        sms_reconfigured_now = true;
                    }
                    if (!post_register_done) {
                        // 迟到/恢复的注册也要补跑必须的网络配置和首页基础信息。
                        // 掉网后恢复可能意味着模组自发复位过：存储选择无条件重跑，
                        // 不能只看 pending 标志(初次成功后它恒为 false)
                        if (!sms_reconfigured_now && !select_sms_storage()) sms_reconfigure_pending = true;
                        IdfSimSettingsView cfg = idf_config_get_sim_settings_view();
                        apply_operator_if_configured(cfg);
                        if (cfg.dataEnabled) sample_cell_ip_once();
                        enforce_roaming_data_policy(cfg, stat);
                        sample_signal_once();
                        sample_signal_detail_once();
                        sample_identity_once(false, true);
                        last_identity = now;
                        identity_retry_level = 0;
                        post_register_done = startup_sampling_done();
                        set_phase(post_register_done ? "ready" : "sampling");
                    }
                } else {
                    registered = false;
                    post_register_done = false;
                    sms_reconfigure_pending = true;
                    // 未注册态改为 5 秒快探测后，仍保持约 5 分钟再重启，避免普通的小区
                    // 重选/漫游注册过程被过早打断；已确认无卡时不做无意义的周期重启。
                    if (sim_present == 0) {
                        dereg_count = 0;
                        dereg_soft_reset_tried = false;
                    } else if (++dereg_count == 12 && !dereg_soft_reset_tried) {
                        // 约 1 分钟未入网先尝试一次软件 SIM/射频重置(CFUN=0->1)，无需干等 5 分钟硬重启。
                        dereg_soft_reset_tried = true;
                        s_data_mode_retry_pending = false;
                        sim_rf_soft_reset("持续未注册网络，尝试软件重置 SIM/射频");
                        sim_ready = wait_sim_ready_at_startup(false);
                        if (sim_ready) {
                            configure_sms_and_registration();
                            set_phase("registering");
                        }
                        sim_check_not_before_us = esp_timer_get_time() + 30LL * 1000LL * 1000LL;
                        last_sim_check = now;
                    } else if (dereg_count >= 60) {
                        dereg_count = 0;
                        dereg_soft_reset_tried = false;
                        idf_log_line("模组长时间未注册网络，触发硬重启恢复");
                        s_reset_request.store(2, std::memory_order_relaxed);
                    }
                }
            } else if (++health_fail_count >= 3) {
                health_fail_count = 0;
                idf_log_line("模组健康探测连续失败，触发硬重启恢复");
                s_reset_request.store(2, std::memory_order_relaxed);
            }
        }
        // SIM 热插拔检测：低频轮询 AT+CPIN?，识别运行中插卡/拔卡。
        // 插入(无卡→有卡)：自动硬重启模组 + 作废旧身份，让新卡从干净状态初始化；
        // 拔出(有卡→无卡)：标记未就绪并清空身份，避免概览沿用旧卡信息。
        int64_t sim_check_now_us = esp_timer_get_time();
        if (sim_check_now_us >= sim_check_not_before_us &&
            (last_sim_check == 0 || now - last_sim_check > pdMS_TO_TICKS(SIM_CHECK_INTERVAL_MS)) &&
            at_channel_idle_now()) {
            last_sim_check = now;
            int present_now = query_sim_present() ? 1 : 0;
            if (sim_present == -1) {
                sim_present = present_now;  // 首次仅记基线，不当作插拔事件
            } else if (present_now != sim_present) {
                sim_present = present_now;
                if (present_now == 1) {
                    // 仅在 CPIN READY 时立即重发 CMGF/CNMI 不够可靠：部分 ML307 固件会在
                    // 换卡后继续异步重建协议栈，随后把短信模式恢复默认值。自动硬重启一次，
                    // 等价于用户手动断电恢复，同时保留“换卡无需重启 ESP32”的体验。
                    idf_log_line("检测到 SIM 卡插入，自动硬重启模组以完整初始化短信栈");
                    idf_modem_invalidate_sim_identity();
                    registered = false;
                    post_register_done = false;
                    dereg_count = 0;
                    sms_reconfigure_pending = true;
                    idf_modem_request_reset(true);
                } else {
                    idf_log_line("检测到 SIM 卡移除");
                    registered = false;
                    post_register_done = false;
                    sms_reconfigure_pending = true;
                    sim_ready = false;
                    idf_modem_invalidate_sim_identity();
                    set_sim_status("absent", false, "未检测到 SIM");
                    set_phase("registering");
                }
            }
        }
        for (int i = 0; i < 10; ++i) {
            // 采样请求只有 AT 空闲时才会被外层消费；通道被长任务(保号下载/eSIM)
            // 占用期间若无条件 break，外层 while 会变成无延时热自旋，饿死 idle 任务
            if (s_status_sampling.pending() &&
                idf_modem_get_status().atReady && at_channel_idle_now()) break;
            // 事件驱动等待：UART 一有数据(URC/短信直推)立刻醒来抓取；
            // 无事件时 500ms 超时兜底轮询，节奏与原轮询一致
            uart_event_t evt;
            if (s_uart_evt_queue) {
                if (xQueueReceive(s_uart_evt_queue, &evt, pdMS_TO_TICKS(500)) == pdTRUE) {
                    do {
                        handle_uart_event_error(evt);
                    } while (xQueueReceive(s_uart_evt_queue, &evt, 0) == pdTRUE);
                }
            } else {
                vTaskDelay(pdMS_TO_TICKS(500));
            }
            // AT 通道被长任务(保号下载/大批量 CMGL)占用时抢不到锁：小睡再试，
            // 避免下载期间每个 RX 块事件都空转唤醒(数据由持锁方消费，URC 也由其转存)
            if (!poll_unsolicited_uart(20)) vTaskDelay(pdMS_TO_TICKS(100));
            // 重启请求/AT恢复补初始化尽快响应，不等满 5s 轮询窗
            if (s_reset_request.load(std::memory_order_relaxed) != 0) break;
            if (s_status_sampling.pending() &&
                idf_modem_get_status().atReady && at_channel_idle_now()) break;
        }
    }
}

esp_err_t idf_modem_start(const IdfConfig& config)
{
    if (s_started) return ESP_OK;
    cleanup_start_resources();
    s_sim_unlock_request.store(0, std::memory_order_relaxed);
    s_last_pin_attempt_key.clear();
    s_cgact_deactivate_detaches = false;
    // eSIM 需跨多条 CCHO/CGLA/CCHC 独占 AT 通道，同任务内的单条 AT 再递归取锁。
    s_at_mutex = xSemaphoreCreateRecursiveMutex();
    s_status_mutex = xSemaphoreCreateMutex();
    s_urc_mutex = xSemaphoreCreateMutex();
    if (!s_event_sem) s_event_sem = xSemaphoreCreateBinary();
    if (!s_at_mutex || !s_status_mutex || !s_urc_mutex || !s_event_sem) {
        cleanup_start_resources();
        return ESP_ERR_NO_MEM;
    }
    if (!config.dataEnabled) set_status_cell_ip("");

    uart_config_t uart_cfg = {};
    uart_cfg.baud_rate = MODEM_BAUD;
    uart_cfg.data_bits = UART_DATA_8_BITS;
    uart_cfg.parity = UART_PARITY_DISABLE;
    uart_cfg.stop_bits = UART_STOP_BITS_1;
    uart_cfg.flow_ctrl = UART_HW_FLOWCTRL_DISABLE;
    uart_cfg.source_clk = UART_SCLK_DEFAULT;

    // 带事件队列安装：RX 数据到达即产生事件，模组任务空闲期可被立刻唤醒
    esp_err_t err = uart_driver_install(MODEM_UART, UART_RX_BUF, 0, 16, &s_uart_evt_queue, 0);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "UART driver install failed: %s", esp_err_to_name(err));
        idf_logf("模组 UART 驱动安装失败: %s", esp_err_to_name(err));
        cleanup_start_resources();
        return err;
    }
    err = uart_param_config(MODEM_UART, &uart_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "UART param config failed: %s", esp_err_to_name(err));
        idf_logf("模组 UART 参数配置失败: %s", esp_err_to_name(err));
        uart_driver_delete(MODEM_UART);
        s_uart_evt_queue = nullptr;
        cleanup_start_resources();
        return err;
    }
    err = uart_set_pin(MODEM_UART, MODEM_TXD, MODEM_RXD, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "UART pin config failed: %s", esp_err_to_name(err));
        idf_logf("模组 UART 引脚配置失败: %s", esp_err_to_name(err));
        uart_driver_delete(MODEM_UART);
        s_uart_evt_queue = nullptr;
        cleanup_start_resources();
        return err;
    }
    uart_flush_input(MODEM_UART);
    s_started = true;

    BaseType_t ok = xTaskCreate(modem_task, "idf_modem", 8192, nullptr, 4, nullptr);
    if (ok != pdPASS) {
        s_started = false;
        uart_driver_delete(MODEM_UART);
        s_uart_evt_queue = nullptr;
        cleanup_start_resources();
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

IdfModemStatus idf_modem_get_status(void)
{
    IdfModemStatus copy;
    if (!s_status_mutex) return copy;
    if (xSemaphoreTake(s_status_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        copy = s_status;
        xSemaphoreGive(s_status_mutex);
    }
    copy.sampleRequested = s_status_sampling.requested();
    copy.sampleCompleted = s_status_sampling.completed();
    copy.sampleRunning = s_status_sampling.running();
    copy.resetSeq = s_reset_completed_seq.load(std::memory_order_acquire);
    return copy;
}

esp_err_t idf_modem_get_imei(std::string& imei)
{
    imei.clear();
    IdfModemStatus status = idf_modem_get_status();
    if (is_imei_text(status.imei)) {
        imei = status.imei;
        return ESP_OK;
    }
    if (!s_started || !s_at_mutex) return ESP_ERR_INVALID_STATE;

    imei = query_imei_from_modem();
    if (!is_imei_text(imei)) {
        imei.clear();
        return ESP_ERR_NOT_FOUND;
    }

    IdfModemStatus patch;
    patch.imei = imei;
    update_status(patch, false, false);
    save_identity_cache(imei, std::string());
    return ESP_OK;
}

esp_err_t idf_modem_request_reset(bool hard_reset)
{
    if (!s_started) return ESP_ERR_INVALID_STATE;
    s_reset_request.store(hard_reset ? 2 : 1, std::memory_order_relaxed);
    set_phase("powering");
    return ESP_OK;
}

esp_err_t idf_modem_request_sim_unlock(bool allow_puk)
{
    if (!s_started) return ESP_ERR_INVALID_STATE;
    s_sim_unlock_request.store(allow_puk ? 2 : 1, std::memory_order_relaxed);
    return ESP_OK;
}

bool idf_modem_at_idle(void)
{
    return at_channel_idle_now();
}

void idf_modem_request_status_sample(void)
{
    s_last_web_poll_us.store(esp_timer_get_time(), std::memory_order_relaxed);
    bool already_pending = s_status_sampling.pending();
    s_status_sampling.request();
    if (!already_pending) idf_log_line("模组信息刷新已排队，等待 AT 通道就绪且空闲");
}

void idf_modem_begin_esim_operation(void)
{
    s_esim_operation_depth.fetch_add(1, std::memory_order_relaxed);
    if (s_at_mutex) xSemaphoreTakeRecursive(s_at_mutex, portMAX_DELAY);
}

void idf_modem_end_esim_operation(void)
{
    if (s_at_mutex) xSemaphoreGiveRecursive(s_at_mutex);
    s_esim_operation_depth.fetch_sub(1, std::memory_order_relaxed);
}

bool idf_modem_esim_operation_active(void)
{
    return s_esim_operation_depth.load(std::memory_order_relaxed) != 0;
}

static std::atomic<void (*)(void)> s_sim_identity_hook{nullptr};

void idf_modem_set_sim_identity_hook(void (*hook)(void))
{
    s_sim_identity_hook.store(hook, std::memory_order_relaxed);
}

void idf_modem_invalidate_sim_identity(void)
{
    // 清除随卡变化的身份字段：切/启/禁 eSIM Profile 后当前生效的卡已不同，
    // 但 sample_identity_once 对非空字段跳过重读，会一直沿用旧卡的号码/ICCID/运营商。
    if (s_status_mutex && xSemaphoreTake(s_status_mutex, pdMS_TO_TICKS(500)) == pdTRUE) {
        s_status.iccid.clear();
        s_status.imsi.clear();
        s_status.phone.clear();
        s_status.operatorName.clear();
        s_status.apnSim.clear();
        s_status.identityFresh = false;
        xSemaphoreGive(s_status_mutex);
    }
    // 复位采样"已尝试"标志，让网络字段(运营商/号码)重新查询；静态字段(型号/IMEI)非空仍跳过
    reset_identity_sampling_state();
    idf_modem_request_status_sample();
    // 通知上层(idf_esim)：热插拔换卡后 EID 等缓存也要失效
    void (*hook)(void) = s_sim_identity_hook.load(std::memory_order_relaxed);
    if (hook) hook();
}

void idf_modem_power_off_for_restart(void)
{
    // 先写输出寄存器再配方向，切到输出的瞬间即输出低
    gpio_set_level(MODEM_EN, 0);
    modem_en_gpio_init();
    gpio_set_level(MODEM_EN, 0);
    // 保证断电时间足够(与 modem_power_cycle 一致)，ESP 重启后是干净的模组冷启动
    vTaskDelay(pdMS_TO_TICKS(MODEM_POWERDOWN_MS));
}

bool idf_modem_wait_event(uint32_t timeout_ms)
{
    if (!s_event_sem) {
        vTaskDelay(pdMS_TO_TICKS(timeout_ms));
        return false;
    }
    return xSemaphoreTake(s_event_sem, pdMS_TO_TICKS(timeout_ms)) == pdTRUE;
}

void idf_modem_signal_event(void)
{
    if (s_event_sem) xSemaphoreGive(s_event_sem);
}

bool idf_modem_take_urc(std::string& out)
{
    out.clear();
    if (!s_urc_mutex) return false;
    if (xSemaphoreTake(s_urc_mutex, pdMS_TO_TICKS(100)) != pdTRUE) return false;
    if (!s_urc_buffer.empty()) {
        out.swap(s_urc_buffer);
    }
    xSemaphoreGive(s_urc_mutex);
    return !out.empty();
}
