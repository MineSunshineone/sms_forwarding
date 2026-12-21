#!/usr/bin/env python3
"""编译真实 idf_inbox.cpp 与 idf_config.cpp 关键函数，回归 Issue #41/#44 与配置安全修复。"""
from pathlib import Path
import os
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]

INBOX_TEST_CPP = r'''
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "idf_inbox.h"

extern void test_reset_nvs(bool keep_flash);
extern void test_seed_legacy_inbox_blob(uint32_t id, uint8_t flag, const std::string& sender, const std::string& text);
extern size_t test_nvs_key_count(const char* ns);

int main() {
    // 1. 兼容旧版 0/1 blob，并验证开机续传列表仅含 pending 且按 id 升序
    test_reset_nvs(false);
    test_seed_legacy_inbox_blob(10, 1, "10086", "旧版已转发短信");
    test_seed_legacy_inbox_blob(12, 0, "10010", "旧版待处理2");
    test_seed_legacy_inbox_blob(11, 0, "10000", "旧版待处理1");
    idf_inbox_init();

    auto pending = idf_inbox_list_pending();
    assert(pending.size() == 2);
    assert(pending[0].id == 11 && pending[0].sender == "10000");
    assert(pending[1].id == 12 && pending[1].sender == "10010");

    // 2. 多状态流转：dropped / failed / forwarded 均不再出现在开机 pending 列表
    idf_inbox_set_status(11, IDF_INBOX_DROPPED);
    idf_inbox_set_status(12, IDF_INBOX_FAILED);
    assert(idf_inbox_list_pending().empty());

    uint32_t id13 = idf_inbox_add("AUTH", "验证码 123456", "2026-07-03 12:00:00");
    assert(id13 == 13);
    assert(idf_inbox_list_pending().size() == 1);

    std::string json = idf_inbox_json(false, 10);
    assert(json.find("\"status\":\"pending\"") != std::string::npos);
    assert(json.find("\"status\":\"failed\"") != std::string::npos);
    assert(json.find("\"status\":\"dropped\"") != std::string::npos);
    assert(json.find("\"status\":\"forwarded\"") != std::string::npos);

    // 3. 长短信 512 字节 UTF-8 安全截断（超过 320 字节且不超过 512 字节不再截断）
    std::string medium(150 * 3, '\0');
    for (int i = 0; i < 150; ++i) {
        medium[i * 3 + 0] = static_cast<char>(0xE4);
        medium[i * 3 + 1] = static_cast<char>(0xB8);
        medium[i * 3 + 2] = static_cast<char>(0xAD);
    }
    uint32_t id14 = idf_inbox_add("10086", medium.c_str(), "2026-07-03 12:01:00");
    IdfInboxEntry e14;
    assert(idf_inbox_get_by_id(id14, e14));
    assert(e14.text.size() == 450);

    // 4. Issue #44：已发信删除（同时从内存、JSON 与 NVS 移除）
    idf_sent_add("10086", "CXLL", true);
    idf_sent_add("10010", "YE", false);
    assert(test_nvs_key_count("sent") == 2);
    std::string sent_before = idf_inbox_json(true, 10);
    assert(sent_before.find("\"target\":\"10086\"") != std::string::npos);
    assert(sent_before.find("\"target\":\"10010\"") != std::string::npos);
    assert(idf_sent_delete(1));
    assert(!idf_sent_delete(1));  // 重复删除返回 false
    assert(test_nvs_key_count("sent") == 1);
    std::string sent_after = idf_inbox_json(true, 10);
    assert(sent_after.find("\"target\":\"10086\"") == std::string::npos);
    assert(sent_after.find("\"target\":\"10010\"") != std::string::npos);

    std::puts("inbox status, boot pending recovery and sent delete regressions passed");
    return 0;
}
'''

NVS_STUB_HEADERS = {
    'esp_err.h': '''#pragma once
using esp_err_t = int;
constexpr int ESP_OK = 0;
constexpr int ESP_FAIL = -1;
constexpr int ESP_ERR_NVS_NOT_FOUND = 0x1102;
constexpr int ESP_ERR_NVS_NO_FREE_PAGES = 0x110d;
constexpr int ESP_ERR_NVS_NEW_VERSION_FOUND = 0x1110;
inline const char* esp_err_to_name(esp_err_t) { return "mock"; }
''',
    'esp_log.h': '''#pragma once
#define ESP_LOGI(tag, ...) do { (void)(tag); } while (0)
#define ESP_LOGW(tag, ...) do { (void)(tag); } while (0)
#define ESP_LOGE(tag, ...) do { (void)(tag); } while (0)
''',
    'freertos/FreeRTOS.h': '''#pragma once
#include <stdint.h>
using TickType_t = uint32_t;
constexpr int pdTRUE = 1;
constexpr TickType_t portMAX_DELAY = 0xffffffffu;
inline TickType_t pdMS_TO_TICKS(uint32_t ms) { return ms; }
''',
    'freertos/semphr.h': '''#pragma once
#include "freertos/FreeRTOS.h"
using SemaphoreHandle_t = void*;
inline SemaphoreHandle_t xSemaphoreCreateMutex() { static int m; return &m; }
inline int xSemaphoreTake(SemaphoreHandle_t, TickType_t) { return pdTRUE; }
inline void xSemaphoreGive(SemaphoreHandle_t) {}
''',
    'nvs.h': '''#pragma once
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
using nvs_handle_t = int;
enum nvs_open_mode_t { NVS_READONLY = 0, NVS_READWRITE = 1 };
enum nvs_type_t { NVS_TYPE_BLOB = 0x42 };
struct nvs_entry_info_t { char namespace_name[16]; char key[16]; nvs_type_t type; };
using nvs_iterator_t = void*;
esp_err_t nvs_open_from_partition(const char* part, const char* ns, nvs_open_mode_t mode, nvs_handle_t* out);
esp_err_t nvs_set_blob(nvs_handle_t h, const char* key, const void* data, size_t len);
esp_err_t nvs_get_blob(nvs_handle_t h, const char* key, void* out, size_t* len);
esp_err_t nvs_erase_key(nvs_handle_t h, const char* key);
esp_err_t nvs_commit(nvs_handle_t h);
void nvs_close(nvs_handle_t h);
esp_err_t nvs_entry_find(const char* part, const char* ns, nvs_type_t type, nvs_iterator_t* out);
esp_err_t nvs_entry_info(nvs_iterator_t it, nvs_entry_info_t* out);
esp_err_t nvs_entry_next(nvs_iterator_t* it);
void nvs_release_iterator(nvs_iterator_t it);
''',
    'nvs_flash.h': '''#pragma once
#include "esp_err.h"
inline esp_err_t nvs_flash_init_partition(const char*) { return ESP_OK; }
inline esp_err_t nvs_flash_erase_partition(const char*) { return ESP_OK; }
''',
}

NVS_STUB_CPP = r'''
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>
#include "nvs.h"

namespace {
std::map<std::string, std::map<std::string, std::vector<uint8_t>>> g_store;
struct Iter {
    std::string ns;
    std::vector<std::string> keys;
    size_t idx = 0;
};
}  // namespace

void test_reset_nvs(bool keep_flash) {
    if (!keep_flash) g_store.clear();
}

void test_seed_legacy_inbox_blob(uint32_t id, uint8_t flag, const std::string& sender, const std::string& text) {
    std::vector<uint8_t> b;
    auto put_u8 = [&](uint8_t v) { b.push_back(v); };
    auto put_u16 = [&](uint16_t v) { b.push_back(v & 0xff); b.push_back(v >> 8); };
    auto put_u32 = [&](uint32_t v) { for (int i = 0; i < 4; ++i) b.push_back((v >> (i * 8)) & 0xff); };
    auto put_str = [&](const std::string& s, bool u16) {
        if (u16) put_u16(static_cast<uint16_t>(s.size())); else put_u8(static_cast<uint8_t>(s.size()));
        b.insert(b.end(), s.begin(), s.end());
    };
    put_u8(1);
    put_u8(flag);
    put_u32(id);
    put_u32(1780000000u + id);
    put_str(sender, false);
    put_str("2026-07-03 10:00:00", false);
    put_str(text, true);
    char key[16];
    snprintf(key, sizeof(key), "m%u", static_cast<unsigned>(id));
    g_store["inbox"][key] = std::move(b);
}

size_t test_nvs_key_count(const char* ns) {
    return g_store[ns].size();
}

static std::string handle_ns(nvs_handle_t h) { return h == 1 ? "inbox" : "sent"; }

esp_err_t nvs_open_from_partition(const char*, const char* ns, nvs_open_mode_t, nvs_handle_t* out) {
    *out = (std::string(ns) == "inbox") ? 1 : 2;
    return ESP_OK;
}
esp_err_t nvs_set_blob(nvs_handle_t h, const char* key, const void* data, size_t len) {
    const auto* p = static_cast<const uint8_t*>(data);
    g_store[handle_ns(h)][key].assign(p, p + len);
    return ESP_OK;
}
esp_err_t nvs_get_blob(nvs_handle_t h, const char* key, void* out, size_t* len) {
    auto& m = g_store[handle_ns(h)];
    auto it = m.find(key);
    if (it == m.end()) return ESP_ERR_NVS_NOT_FOUND;
    if (!out) { *len = it->second.size(); return ESP_OK; }
    std::memcpy(out, it->second.data(), it->second.size());
    *len = it->second.size();
    return ESP_OK;
}
esp_err_t nvs_erase_key(nvs_handle_t h, const char* key) {
    g_store[handle_ns(h)].erase(key);
    return ESP_OK;
}
esp_err_t nvs_commit(nvs_handle_t) { return ESP_OK; }
void nvs_close(nvs_handle_t) {}

esp_err_t nvs_entry_find(const char*, const char* ns, nvs_type_t, nvs_iterator_t* out) {
    auto& m = g_store[ns];
    if (m.empty()) { *out = nullptr; return ESP_ERR_NVS_NOT_FOUND; }
    auto* it = new Iter();
    it->ns = ns;
    for (const auto& kv : m) it->keys.push_back(kv.first);
    *out = it;
    return ESP_OK;
}
esp_err_t nvs_entry_info(nvs_iterator_t raw, nvs_entry_info_t* out) {
    auto* it = static_cast<Iter*>(raw);
    std::memset(out, 0, sizeof(*out));
    std::strncpy(out->namespace_name, it->ns.c_str(), sizeof(out->namespace_name) - 1);
    std::strncpy(out->key, it->keys[it->idx].c_str(), sizeof(out->key) - 1);
    out->type = NVS_TYPE_BLOB;
    return ESP_OK;
}
esp_err_t nvs_entry_next(nvs_iterator_t* raw) {
    auto* it = static_cast<Iter*>(*raw);
    if (++it->idx >= it->keys.size()) {
        delete it;
        *raw = nullptr;
        return ESP_ERR_NVS_NOT_FOUND;
    }
    return ESP_OK;
}
void nvs_release_iterator(nvs_iterator_t raw) {
    delete static_cast<Iter*>(raw);
}
'''

# 第 2 部分：测试 idf_config_translate_perl_classes 与 apply_import_key 溢出/计数修复
cfg_src = (ROOT / 'components/idf_config/idf_config.cpp').read_text(encoding='utf-8')


def extract_cfg_fn(name: str) -> str:
    m = re.search(rf'^(?:static )?[\w:<>]+\s+{re.escape(name)}\([^;]*?\)\s*\n\{{', cfg_src, re.MULTILINE)
    if not m:
        raise RuntimeError(f'未找到函数: {name}')
    return cfg_src[m.start():cfg_src.index('\n}', m.end()) + 2]


cfg_fns = '\n\n'.join(extract_cfg_fn(n) for n in [
    'channel_default_name', 'is_blank', 'bool_from_text',
    'parse_int_strict', 'parse_u32_strict',
    'import_int_field', 'import_u8_field', 'import_u32_field',
    'is_redacted_secret', 'utf8_char_len', 'idf_config_translate_regex',
    'idf_config_translate_perl_classes',
    'apply_import_key',
])

CONFIG_TEST_CPP = r'''
#include <cassert>
#include <cctype>
#include <cerrno>
#include <climits>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <regex.h>
#include <string>
#include <vector>

#include "idf_config.h"

// @配置函数@

static bool posix_match(const std::string& pattern, const std::string& text, int flags = REG_EXTENDED | REG_ICASE | REG_NOSUB) {
    std::string posix;
    assert(idf_config_translate_regex(pattern, posix));
    regex_t re = {};
    assert(regcomp(&re, posix.c_str(), flags) == 0);
    bool hit = regexec(&re, text.c_str(), 0, nullptr, 0) == 0;
    regfree(&re);
    return hit;
}

int main() {
    // 嵌套 POSIX 字符类不应提前关闭外层 '['，后续 \d 应展开为 0-9 而非 [0-9]
    std::string p1 = idf_config_translate_perl_classes("[[:alpha:]\\d]+");
    assert(p1 == "[[:alpha:]0-9]+");
    regex_t re = {};
    assert(regcomp(&re, p1.c_str(), REG_EXTENDED | REG_NOSUB) == 0);
    assert(regexec(&re, "abc123", 0, nullptr, 0) == 0);
    regfree(&re);

    // '[]\d]' 中紧跟 '[' 的 ']' 是字面量，不提前结束字符类
    std::string p2 = idf_config_translate_perl_classes("[]\\d]");
    assert(p2 == "[]0-9]");

    // Issue #30 回归：UTF-8 中文字符类必须展开为多字节分支，避免按单字节误命中普通中文短信
    const std::string issue30_pat = "[师班课辅教育].*[师班课辅教育].*(咨询|收费|预约|试听|回复|拒收)";
    const std::string issue30_sms =
        "【费用提醒】尊敬的客户，您的本月实时费用已超过往期实际消费的5倍，请您关注号码消费情况。"
        "如有疑问，请拨打10086进行咨询。如需查询话费账单，可点击 https://dx.10086.cn/A/LwqUHA "
        "直达中国移动APP查看。【中国移动】";
    // 验证未转译时 C locale POSIX 引擎确实会按字节误命中（复现 Issue #30 根因）
    assert(regcomp(&re, issue30_pat.c_str(), REG_EXTENDED | REG_ICASE | REG_NOSUB) == 0);
    assert(regexec(&re, issue30_sms.c_str(), 0, nullptr, 0) == 0);
    regfree(&re);
    // 经转译后不再误命中，但仍能准确命中真实教培广告短信
    std::string translated;
    std::string err;
    assert(idf_config_translate_regex(issue30_pat, translated, &err));
    assert(translated == "(师|班|课|辅|教|育).*(师|班|课|辅|教|育).*(咨询|收费|预约|试听|回复|拒收)");
    assert(posix_match(issue30_pat, issue30_sms) == false);
    assert(posix_match(issue30_pat, "秋季辅导班开课啦，欢迎来电咨询试听") == true);

    // 混合 ASCII + 中文字符类、特殊字符位置与转义处理
    assert(idf_config_translate_regex("[0-9元块]+", translated, &err));
    assert(translated == "([0-9]|元|块)+");
    assert(posix_match("^[0-9元块]+$", "100元") == true);
    assert(posix_match("^[0-9元块]+$", "费用") == false);

    assert(idf_config_translate_regex("[师^]", translated, &err));
    assert(translated == "(\\^|师)");
    assert(posix_match("^[师^]$", "^") == true);
    assert(posix_match("^[师^]$", "师") == true);
    assert(posix_match("^[师^]$", "费") == false);

    assert(idf_config_translate_regex("[师^a]", translated, &err));
    assert(translated == "([a^]|师)");
    assert(posix_match("^[师^a]$", "A") == true);
    assert(posix_match("^[师^a]$", "^") == true);
    assert(posix_match("^[师^a]$", "师") == true);
    assert(posix_match("^[师^a]$", "费") == false);

    assert(idf_config_translate_regex("[师-]", translated, &err));
    assert(translated == "([-]|师)");
    assert(posix_match("^[师-]$", "-") == true);
    assert(posix_match("^[师-]$", "师") == true);

    assert(idf_config_translate_regex("[]师]", translated, &err));
    assert(translated == "([]]|师)");
    assert(posix_match("^[]师]$", "]") == true);
    assert(posix_match("^[]师]$", "师") == true);

    assert(idf_config_translate_regex("[师师班]", translated, &err));
    assert(translated == "(师|班)");

    assert(idf_config_translate_regex("\\[师班\\]", translated, &err));
    assert(translated == "\\[师班\\]");
    assert(posix_match("\\[师班\\]", "[师班]") == true);
    assert(posix_match("\\[师班\\]", "师") == false);

    assert(idf_config_translate_regex("\\\\[师班]", translated, &err));
    assert(translated == "\\\\(师|班)");
    assert(posix_match("\\\\[师班]", "\\师") == true);

    // 字符类外多字节 UTF-8 字符紧跟量词时自动加括号
    assert(idf_config_translate_regex("中国?", translated, &err));
    assert(translated == "中(国)?");
    assert(posix_match("^中国?$", "中") == true);
    assert(posix_match("^中国?$", "中国") == true);
    assert(posix_match("^中国?$", "中国国") == false);

    assert(idf_config_translate_regex("育{2}", translated, &err));
    assert(translated == "(育){2}");
    assert(posix_match("^育{2}$", "育育") == true);
    assert(posix_match("^育{2}$", "育") == false);

    // 显式拒绝 POSIX 字节引擎无法等价表达的 UTF-8 否定字符类和非 ASCII 范围
    assert(idf_config_translate_regex("[^师班]", translated, &err) == false);
    assert(!err.empty());
    assert(idf_config_translate_regex("[一-龥]", translated, &err) == false);
    assert(!err.empty());
    assert(idf_config_translate_regex("[a-师]", translated, &err) == false);
    assert(!err.empty());
    assert(idf_config_translate_regex("[师-z]", translated, &err) == false);
    assert(!err.empty());

    // 未闭合 '[' 仍交给 regcomp 报错
    assert(idf_config_translate_regex("[师班", translated, &err) == true);
    assert(regcomp(&re, translated.c_str(), REG_EXTENDED | REG_NOSUB) != 0);

    // apply_import_key：未知键、__REDACTED__ 与超长溢出数字 push 键均应返回 false 且不触发 UB
    IdfConfig cfg;
    assert(apply_import_key(cfg, "smtpPort", "587") == true);
    assert(cfg.smtpPort == 587);
    assert(apply_import_key(cfg, "smtpPort", "not-a-number") == false);
    assert(apply_import_key(cfg, "smtpPass", "__REDACTED__") == false);
    assert(apply_import_key(cfg, "unknownKey", "123") == false);
    assert(apply_import_key(cfg, "push99999999999999999999en", "1") == false);
    assert(apply_import_key(cfg, "push2en", "1") == true);
    assert(cfg.pushChannels[2].enabled == true);

    std::puts("config perl-class regex and import safety regressions passed");
    return 0;
}
'''.replace('// @配置函数@', cfg_fns)

with tempfile.TemporaryDirectory(prefix='sms-inbox-cfg-') as temp:
    d = Path(temp)
    for rel, content in NVS_STUB_HEADERS.items():
        p = d / rel
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text(content, encoding='utf-8')
    (d / 'nvs_stub.cpp').write_text(NVS_STUB_CPP, encoding='utf-8')
    (d / 'inbox_test.cpp').write_text(INBOX_TEST_CPP, encoding='utf-8')
    inbox_bin = d / 'inbox_test'
    subprocess.run([
        os.environ.get('CXX', 'g++'), '-std=c++17', '-Wall', '-Wextra', '-Werror',
        '-I', str(d),
        '-I', str(ROOT / 'components/idf_inbox/include'),
        '-I', str(ROOT / 'components/idf_logbuf/include'),
        str(ROOT / 'components/idf_inbox/idf_inbox.cpp'),
        str(ROOT / 'components/idf_logbuf/idf_util.cpp'),
        str(d / 'nvs_stub.cpp'),
        str(d / 'inbox_test.cpp'),
        '-o', str(inbox_bin),
    ], check=True)
    subprocess.run([str(inbox_bin)], check=True)

    (d / 'cfg_test.cpp').write_text(CONFIG_TEST_CPP, encoding='utf-8')
    cfg_bin = d / 'cfg_test'
    subprocess.run([
        os.environ.get('CXX', 'g++'), '-std=c++17', '-Wall', '-Wextra', '-Werror',
        '-I', str(d),
        '-I', str(ROOT / 'components/idf_config/include'),
        str(d / 'cfg_test.cpp'),
        '-o', str(cfg_bin),
    ], check=True)
    subprocess.run([str(cfg_bin)], check=True)
