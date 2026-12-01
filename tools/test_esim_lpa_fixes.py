#!/usr/bin/env python3
"""完整编译真实 idf_esim_codec.cpp、idf_lpa.cpp 与 idf_esim.cpp ICCID 逻辑，回归全部协议与资源修复。"""
from pathlib import Path
import os
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]

STUB_HEADERS = {
    'esp_err.h': r'''#pragma once
#include <stdint.h>
using esp_err_t = int;
constexpr int ESP_OK = 0;
constexpr int ESP_FAIL = -1;
constexpr int ESP_ERR_NO_MEM = 0x101;
constexpr int ESP_ERR_INVALID_ARG = 0x102;
constexpr int ESP_ERR_INVALID_STATE = 0x103;
constexpr int ESP_ERR_INVALID_SIZE = 0x104;
constexpr int ESP_ERR_NOT_FOUND = 0x105;
constexpr int ESP_ERR_NOT_SUPPORTED = 0x106;
constexpr int ESP_ERR_TIMEOUT = 0x107;
constexpr int ESP_ERR_INVALID_RESPONSE = 0x108;
constexpr int ESP_ERR_HTTP_EAGAIN = 0x7007;
constexpr int ESP_ERR_HTTP_WRITE_DATA = 0x7005;
constexpr int ESP_ERR_HTTP_FETCH_HEADER = 0x7006;
constexpr int ESP_ERR_HTTP_INCOMPLETE_DATA = 0x7008;
inline const char* esp_err_to_name(esp_err_t) { return "mock"; }
''',
    'esp_crt_bundle.h': r'''#pragma once
#include "esp_err.h"
inline esp_err_t esp_crt_bundle_attach(void*) { return ESP_OK; }
''',
    'esp_heap_caps.h': r'''#pragma once
#include <stddef.h>
#include "esp_err.h"
constexpr int MALLOC_CAP_8BIT = 1;
inline size_t esp_get_free_heap_size() { return 200000; }
inline size_t esp_get_minimum_free_heap_size() { return 180000; }
inline size_t heap_caps_get_free_size(int) { return 200000; }
inline size_t heap_caps_get_minimum_free_size(int) { return 180000; }
inline size_t heap_caps_get_largest_free_block(int) { return 120000; }
inline esp_err_t heap_caps_monitor_local_minimum_free_size_start() { return ESP_OK; }
inline esp_err_t heap_caps_monitor_local_minimum_free_size_stop() { return ESP_OK; }
''',
    'esp_timer.h': r'''#pragma once
#include <stdint.h>
inline int64_t esp_timer_get_time() { return 1000000LL; }
''',
    'esp_tls_errors.h': r'''#pragma once
constexpr int ESP_TLS_ERR_SSL_WANT_READ = -0x6900;
constexpr int ESP_TLS_ERR_SSL_WANT_WRITE = -0x6980;
''',
    'freertos/FreeRTOS.h': r'''#pragma once
#include <stdint.h>
using TickType_t = uint32_t;
inline TickType_t pdMS_TO_TICKS(uint32_t ms) { return ms; }
''',
    'freertos/task.h': r'''#pragma once
#include "freertos/FreeRTOS.h"
inline void vTaskDelay(TickType_t) {}
''',
    'esp_http_client.h': r'''#pragma once
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
struct esp_http_client;
using esp_http_client_handle_t = esp_http_client*;
enum esp_http_client_event_id_t {
    HTTP_EVENT_ERROR = 0,
    HTTP_EVENT_ON_CONNECTED,
    HTTP_EVENT_HEADERS_SENT,
    HTTP_EVENT_ON_HEADER,
    HTTP_EVENT_ON_DATA,
    HTTP_EVENT_ON_FINISH,
    HTTP_EVENT_DISCONNECTED,
    HTTP_EVENT_ON_STATUS_CODE,
};
enum esp_http_client_method_t { HTTP_METHOD_GET = 0, HTTP_METHOD_POST };
struct esp_http_client_event_t {
    esp_http_client_event_id_t event_id;
    esp_http_client_handle_t client;
    void* data;
    int data_len;
    void* user_data;
    char* header_key;
    char* header_value;
};
using http_event_handle_cb = esp_err_t (*)(esp_http_client_event_t*);
struct esp_http_client_config_t {
    const char* url;
    esp_http_client_method_t method;
    int timeout_ms;
    int buffer_size;
    int buffer_size_tx;
    bool disable_auto_redirect;
    bool is_async;
    bool skip_cert_common_name_check;
    esp_err_t (*crt_bundle_attach)(void*);
    http_event_handle_cb event_handler;
    void* user_data;
    bool keep_alive_enable;
    int max_redirection_count;
};
inline esp_http_client_handle_t esp_http_client_init(const esp_http_client_config_t*) { return nullptr; }
inline esp_err_t esp_http_client_set_method(esp_http_client_handle_t, esp_http_client_method_t) { return ESP_OK; }
inline esp_err_t esp_http_client_set_header(esp_http_client_handle_t, const char*, const char*) { return ESP_OK; }
inline esp_err_t esp_http_client_set_timeout_ms(esp_http_client_handle_t, int) { return ESP_OK; }
inline esp_err_t esp_http_client_open(esp_http_client_handle_t, int) { return ESP_FAIL; }
inline int esp_http_client_write(esp_http_client_handle_t, const char*, int) { return -1; }
inline int64_t esp_http_client_fetch_headers(esp_http_client_handle_t) { return -1; }
inline int esp_http_client_read(esp_http_client_handle_t, char*, int) { return -1; }
inline bool esp_http_client_is_complete_data_received(esp_http_client_handle_t) { return true; }
inline int esp_http_client_get_status_code(esp_http_client_handle_t) { return 200; }
inline int esp_http_client_get_errno(esp_http_client_handle_t) { return 0; }
inline esp_err_t esp_http_client_get_and_clear_last_tls_error(esp_http_client_handle_t, int*, int*) { return ESP_OK; }
inline esp_err_t esp_http_client_close(esp_http_client_handle_t) { return ESP_OK; }
inline esp_err_t esp_http_client_cleanup(esp_http_client_handle_t) { return ESP_OK; }
''',
    'mbedtls/base64.h': r'''#pragma once
#include <stddef.h>
#include <stdint.h>
inline int mbedtls_base64_encode(unsigned char*, size_t, size_t* olen, const unsigned char*, size_t) {
    if (olen) *olen = 0;
    return 0;
}
inline int mbedtls_base64_decode(unsigned char*, size_t, size_t* olen, const unsigned char*, size_t) {
    if (olen) *olen = 0;
    return 0;
}
''',
    'psa/crypto.h': r'''#pragma once
#include <stddef.h>
#include <stdint.h>
using psa_status_t = int;
using psa_algorithm_t = uint32_t;
constexpr psa_status_t PSA_SUCCESS = 0;
constexpr psa_algorithm_t PSA_ALG_SHA_256 = 0x02000009;
constexpr size_t PSA_HASH_LENGTH(psa_algorithm_t) { return 32; }
inline psa_status_t psa_crypto_init() { return PSA_SUCCESS; }
inline psa_status_t psa_hash_compute(psa_algorithm_t, const uint8_t*, size_t, uint8_t* out, size_t cap, size_t* len) {
    if (cap < 32) return -1;
    for (size_t i = 0; i < 32; ++i) out[i] = static_cast<uint8_t>(i);
    if (len) *len = 32;
    return PSA_SUCCESS;
}
''',
}

esim_src = (ROOT / 'components/idf_esim/idf_esim.cpp').read_text(encoding='utf-8')


def extract_esim_fn(name: str) -> str:
    m = re.search(rf'^(?:static )?[\w:<>\s*&]+{re.escape(name)}\([^;]*?\)\s*\n\{{', esim_src, re.MULTILINE)
    if not m:
        raise RuntimeError(f'未找到 idf_esim 函数: {name}')
    return esim_src[m.start():esim_src.index('\n}', m.end()) + 2]


esim_iccid_fns = '\n\n'.join(extract_esim_fn(n) for n in [
    'hex_value', 'gsm_bcd_decode', 'gsm_bcd_encode', 'is_iccid_candidate',
])

TEST_CPP = r'''
#include <array>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "idf_esim_lpa.h"
#include "idf_esim_codec.h"
#include "idf_log.h"
#include "idf_modem.h"

// 记录 BPP 会话开关次数，验证 BppSegmentWriter::finish 立即关闭会话且无泄漏
static int g_bpp_open_count = 0;
static int g_bpp_close_count = 0;
static int g_bpp_active_sessions = 0;
static std::vector<std::vector<uint8_t>> g_bpp_segments;
static std::vector<uint8_t> g_bpp_cur;

void idf_log_line(const char*) {}
void idf_logf(const char*, ...) {}
esp_err_t idf_modem_get_imei(std::string& imei) { imei = "860000000000001"; return ESP_OK; }
esp_err_t idf_esim_lpa_get_auth_material(std::vector<uint8_t>&, std::array<uint8_t, 16>&, std::string&) { return ESP_FAIL; }
esp_err_t idf_esim_lpa_authenticate_server(const std::vector<uint8_t>&, std::vector<uint8_t>&, std::string&) { return ESP_FAIL; }
esp_err_t idf_esim_lpa_prepare_download(const std::vector<uint8_t>&, std::vector<uint8_t>&, std::string&) { return ESP_FAIL; }
esp_err_t idf_esim_lpa_retrieve_notifications(std::vector<uint8_t>&, size_t&, size_t&, std::string&) { return ESP_FAIL; }
esp_err_t idf_esim_lpa_remove_notification(uint32_t, std::string&) { return ESP_OK; }

IdfEsimLpaBppSession::IdfEsimLpaBppSession() : impl_(nullptr) {}
IdfEsimLpaBppSession::~IdfEsimLpaBppSession() { close(); }
esp_err_t IdfEsimLpaBppSession::begin_segment(std::string&) {
    if (!impl_) {
        impl_ = reinterpret_cast<void*>(1);
        ++g_bpp_open_count;
        ++g_bpp_active_sessions;
    }
    g_bpp_cur.clear();
    return ESP_OK;
}
esp_err_t IdfEsimLpaBppSession::write_block(const uint8_t* data, size_t len, bool last,
                                            uint8_t, std::vector<uint8_t>& resp, std::string&) {
    g_bpp_cur.insert(g_bpp_cur.end(), data, data + len);
    resp.clear();
    if (last) g_bpp_segments.push_back(g_bpp_cur);
    return ESP_OK;
}
void IdfEsimLpaBppSession::close() {
    if (impl_) {
        impl_ = nullptr;
        ++g_bpp_close_count;
        --g_bpp_active_sessions;
    }
}

// 直接引入完整 idf_lpa.cpp 进行真编译与白盒测试
#include "idf_lpa.cpp"

namespace esim_iccid_test {
// @ESIM_ICCID_FNS@
}  // namespace esim_iccid_test

static std::string base64_encode_std(const std::vector<uint8_t>& data) {
    static constexpr char kTable[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    for (size_t i = 0; i < data.size(); i += 3) {
        uint32_t v = static_cast<uint32_t>(data[i]) << 16;
        if (i + 1 < data.size()) v |= static_cast<uint32_t>(data[i + 1]) << 8;
        if (i + 2 < data.size()) v |= static_cast<uint32_t>(data[i + 2]);
        out.push_back(kTable[(v >> 18) & 0x3F]);
        out.push_back(kTable[(v >> 12) & 0x3F]);
        out.push_back(i + 1 < data.size() ? kTable[(v >> 6) & 0x3F] : '=');
        out.push_back(i + 2 < data.size() ? kTable[v & 0x3F] : '=');
    }
    return out;
}

static std::vector<uint8_t> make_tlv(std::initializer_list<uint8_t> tag, const std::vector<uint8_t>& val) {
    std::vector<uint8_t> out;
    std::vector<uint8_t> t(tag);
    idf_esim_internal::append_tlv(out, t.data(), t.size(), val);
    return out;
}

int main() {
    // 1. 含 A-F 的 20 位中国移动 ICCID 编解码对称，且不误判为 ISD-P AID；拒绝 21 位非法 ICCID
    {
        std::vector<uint8_t> bcd;
        assert(esim_iccid_test::is_iccid_candidate("898600D6991330004146", false));
        assert(!esim_iccid_test::is_iccid_candidate("A0000005591010FFFFFFFF8900000100", false));
        assert(!esim_iccid_test::is_iccid_candidate("898600123456789012345", true));  // 21 位超 10 字节
        assert(esim_iccid_test::gsm_bcd_encode("898600D6991330004146", bcd));
        assert(bcd.size() == 10);
        assert(esim_iccid_test::gsm_bcd_decode(bcd) == "898600d6991330004146");
        // 19 位含十六进制也固定编为 10 字节(尾补 0xF)
        assert(esim_iccid_test::gsm_bcd_encode("898600d699133000414", bcd));
        assert(bcd.size() == 10);
        assert(esim_iccid_test::gsm_bcd_decode(bcd) == "898600d699133000414");
    }

    // 2. append_tlv 支持 >65535 字节(3 字节长度 0x83)且与 parse_tlv_span 往返一致
    {
        std::vector<uint8_t> big(70000, 0x55);
        std::vector<uint8_t> encoded;
        static constexpr uint8_t tag[] = {0x86};
        idf_esim_internal::append_tlv(encoded, tag, 1, big);
        assert(encoded[0] == 0x86 && encoded[1] == 0x83);
        size_t pos = 0;
        idf_esim_internal::TlvSpan span;
        std::string err;
        assert(idf_esim_internal::parse_tlv_span(encoded, encoded.size(), pos, span, err));
        assert(pos == encoded.size() && span.valueLength == 70000);
    }

    // 3. 激活码允许省略可选字段(LPA:1$host$matchingId$$1)并支持小写/下划线 MatchingID
    {
        LpaActivationCode ac;
        std::string msg;
        assert(idf_lpa_parse_activation_code("LPA:1$smdp.example.com$Abc_123-xyz$$1", ac, msg));
        assert(ac.smdpHost == "smdp.example.com");
        assert(ac.matchingId == "Abc_123-xyz");
    }

    // 4. json_get_string 支持 \uXXXX 且不受字符串值内部伪造 key 干扰
    {
        std::string json = R"({"note":"fake \"status\":\"Failed\" here","status":"Executed\u002DSuccess"})";
        std::string st;
        assert(json_get_string(json, "status", st, true));
        assert(st == "Executed-Success");
    }

    // 5. BppStreamParser 支持 firstSequenceOf87 / secondSequenceOf87 多个 87 TLV，
    //    BppJsonStreamScanner 支持 "\/" 转义与数组长字符串，且每个 segment 结束即释放卡会话！
    {
        std::vector<uint8_t> init_sc = make_tlv({0xBF, 0x23}, {0x01, 0x02});
        std::vector<uint8_t> f87_body;
        auto e87_1 = make_tlv({0x87}, {0xAA, 0xBB});
        auto e87_2 = make_tlv({0x87}, {0xCC, 0xDD});
        f87_body.insert(f87_body.end(), e87_1.begin(), e87_1.end());
        f87_body.insert(f87_body.end(), e87_2.begin(), e87_2.end());
        auto a0 = make_tlv({0xA0}, f87_body);

        auto e88 = make_tlv({0x88}, {0x11, 0x22});
        auto a1 = make_tlv({0xA1}, e88);

        std::vector<uint8_t> s87_body;
        auto s87_1 = make_tlv({0x87}, {0x33});
        auto s87_2 = make_tlv({0x87}, {0x44});
        s87_body.insert(s87_body.end(), s87_1.begin(), s87_1.end());
        s87_body.insert(s87_body.end(), s87_2.begin(), s87_2.end());
        auto a2 = make_tlv({0xA2}, s87_body);

        auto e86 = make_tlv({0x86}, {0xFF, 0xFE, 0xFD});  // 含 0xFF 迫使 Base64 出现 '/'
        auto a3 = make_tlv({0xA3}, e86);

        std::vector<uint8_t> bpp_inner;
        for (const auto* part : {&init_sc, &a0, &a1, &a2, &a3}) {
            bpp_inner.insert(bpp_inner.end(), part->begin(), part->end());
        }
        auto bpp = make_tlv({0xBF, 0x36}, bpp_inner);
        std::string b64 = base64_encode_std(bpp);
        // 把 Base64 中的 '/' 替换为 JSON 标准转义 "\/"，验证流扫描器兼容
        std::string escaped_b64;
        for (char c : b64) {
            if (c == '/') escaped_b64 += "\\/";
            else escaped_b64.push_back(c);
        }
        assert(escaped_b64.find("\\/") != std::string::npos);

        // 构造含超长字符串数组的 ES9+ JSON 响应
        std::string long_arr_item(200, 'x');
        std::string resp_json =
            "{\"header\":{\"functionExecutionStatus\":{\"status\":\"Executed-Success\"}},"
            "\"extraArray\":[\"" + long_arr_item + "\"],"
            "\"transactionId\":\"0102\","
            "\"boundProfilePackage\":\"" + escaped_b64 + "\"}";

        g_bpp_open_count = g_bpp_close_count = g_bpp_active_sessions = 0;
        g_bpp_segments.clear();
        std::string msg;
        BppStreamParser parser;
        BppJsonStreamScanner scanner(parser, msg);
        assert(scanner.feed(resp_json.data(), resp_json.size()) == ESP_OK);
        assert(scanner.finish() == ESP_OK);
        assert(scanner.status() == "Executed-Success");
        assert(scanner.transaction_id() == "0102");
        // 每个 segment 结束即释放会话，最终活跃会话数必须归零（绝不泄漏至通知阶段！）
        assert(g_bpp_open_count > 0);
        assert(g_bpp_open_count == g_bpp_close_count);
        assert(g_bpp_active_sessions == 0);
    }

    // 6. BppBase64Decoder 拒绝非规范 padding（末位有效字符非零填充位）
    {
        std::string msg;
        BppStreamParser parser;
        BppBase64Decoder dec(parser);
        // "AB==" -> quartet_[1] = 1 (低 4 bit 非 0，非规范编码)
        assert(dec.feed('A', msg) == ESP_OK);
        assert(dec.feed('B', msg) == ESP_OK);
        assert(dec.feed('=', msg) == ESP_OK);
        assert(dec.feed('=', msg) != ESP_OK);
    }

    // 7. parse_notification_metadata 兼容 07 80 / 04 80 / 00 80 等标准 BIT STRING 编码
    {
        for (uint8_t unused : {static_cast<uint8_t>(7), static_cast<uint8_t>(4), static_cast<uint8_t>(0)}) {
            std::vector<uint8_t> body;
            auto s = make_tlv({0x80}, {0x05});
            auto op = make_tlv({0x81}, {unused, 0x80});
            std::string host = "notify.example.com";
            auto addr = make_tlv({0x0C}, std::vector<uint8_t>(host.begin(), host.end()));
            body.insert(body.end(), s.begin(), s.end());
            body.insert(body.end(), op.begin(), op.end());
            body.insert(body.end(), addr.begin(), addr.end());
            auto raw = make_tlv({0xBF, 0x2F}, body);
            idf_esim_internal::Tlv tlv;
            std::string msg, parsed_addr;
            uint32_t seq = 0;
            assert(idf_esim_internal::parse_tlv(raw, tlv, msg));
            assert(parse_notification_metadata(tlv, true, parsed_addr, seq, msg));
            assert(parsed_addr == "notify.example.com" && seq == 5);
        }
    }

    std::puts("eSIM ICCID/codec and LPA BPP/SGP.22 regressions passed");
    return 0;
}
'''.replace('// @ESIM_ICCID_FNS@', esim_iccid_fns)

with tempfile.TemporaryDirectory(prefix='sms-esim-lpa-') as temp:
    d = Path(temp)
    for rel, content in STUB_HEADERS.items():
        p = d / rel
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text(content, encoding='utf-8')
    cpp = d / 'test.cpp'
    binary = d / 'test'
    cpp.write_text(TEST_CPP, encoding='utf-8')
    subprocess.run([
        os.environ.get('CXX', 'g++'), '-std=c++17', '-Wall', '-Wextra', '-Werror',
        '-I', str(d),
        '-I', str(ROOT / 'components/idf_lpa'),
        '-I', str(ROOT / 'components/idf_lpa/include'),
        '-I', str(ROOT / 'components/idf_esim/include'),
        '-I', str(ROOT / 'components/idf_logbuf/include'),
        '-I', str(ROOT / 'components/idf_modem/include'),
        '-I', str(ROOT / 'components/idf_config/include'),
        str(ROOT / 'components/idf_esim/idf_esim_codec.cpp'),
        str(ROOT / 'components/idf_logbuf/idf_util.cpp'),
        str(cpp), '-o', str(binary),
    ], check=True)
    subprocess.run([str(binary)], check=True)
