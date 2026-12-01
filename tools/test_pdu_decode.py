#!/usr/bin/env python3
"""编译真实 components/idf_pdu/pdulib.cpp，回归 Issue #42 与 3GPP TS 23.038/23.040 PDU 解码。"""
from pathlib import Path
import os
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]

TEST_CPP = r'''
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "pdulib.h"

static std::string to_hex(const std::vector<uint8_t>& bytes) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(bytes.size() * 2);
    for (uint8_t b : bytes) {
        out.push_back(kHex[(b >> 4) & 0x0F]);
        out.push_back(kHex[b & 0x0F]);
    }
    return out;
}

// 打包 7-bit GSM 字符，支持前面跳过 skip_septets 个 septet(填 0，随后由调用方写入 UDH 字节)
static std::vector<uint8_t> pack_gsm7_with_udh(const std::vector<uint8_t>& udh,
                                               const std::string& ascii,
                                               int& out_udl) {
    const size_t udh_bytes = udh.size();
    const size_t skip_septets = udh_bytes ? ((udh_bytes * 8 + 6) / 7) : 0;
    const size_t total_septets = skip_septets + ascii.size();
    out_udl = static_cast<int>(total_septets);
    const size_t total_bytes = (total_septets * 7 + 7) / 8;
    std::vector<uint8_t> out(total_bytes, 0);
    for (size_t i = 0; i < udh_bytes; ++i) out[i] = udh[i];
    for (size_t i = 0; i < ascii.size(); ++i) {
        uint8_t ch = static_cast<uint8_t>(ascii[i] == '@' ? 0 : ascii[i]) & 0x7F;
        size_t bit_pos = (skip_septets + i) * 7;
        for (size_t b = 0; b < 7; ++b) {
            if ((ch >> b) & 1U) {
                out[(bit_pos + b) / 8] |= static_cast<uint8_t>(1U << ((bit_pos + b) % 8));
            }
        }
    }
    return out;
}

// 构造完整 SMS-DELIVER PDU (SCA=00, sender="10086", SCTS=26-07-03 12:34:56+08)
static std::string build_deliver_pdu(uint8_t first_octet,
                                     uint8_t pid,
                                     uint8_t dcs,
                                     uint8_t udl,
                                     const std::vector<uint8_t>& ud) {
    std::vector<uint8_t> pdu = {
        0x00,        // SCA len = 0
        first_octet, // TP-FO (MTI=0 DELIVER, UDHI=bit6)
        0x05, 0x81, 0x01, 0x80, 0xF6,  // OA = "10086"
        pid,
        dcs,
        0x62, 0x70, 0x30, 0x21, 0x43, 0x65, 0x23,  // SCTS
        udl,
    };
    pdu.insert(pdu.end(), ud.begin(), ud.end());
    return to_hex(pdu);
}

int main() {
    PDU pdu(512);
    PduMeta meta;

    // 1. 普通 7-bit 短信（含 '@' = GSM7 码点 0）
    {
        int udl = 0;
        auto ud = pack_gsm7_with_udh({}, "@Hello123", udl);
        std::string hex = build_deliver_pdu(0x04, 0x00, 0x00, static_cast<uint8_t>(udl), ud);
        assert(pdu.decodePDUEx(hex.c_str(), &meta) == DECODE_OK);
        assert(std::string(pdu.getSender()) == "10086");
        assert(std::string(pdu.getText()) == "@Hello123");
        assert(pdu.getConcatInfo()[2] == 0);
    }

    // 2. 8-bit concat (udhl=5, IEI=0x00) 7-bit 长短信，且首字符为 '@'
    {
        int udl = 0;
        std::vector<uint8_t> udh = {0x05, 0x00, 0x03, 0xAB, 0x02, 0x01};
        auto ud = pack_gsm7_with_udh(udh, "@PartOne", udl);
        std::string hex = build_deliver_pdu(0x44, 0x00, 0x00, static_cast<uint8_t>(udl), ud);
        assert(pdu.decodePDUEx(hex.c_str(), &meta) == DECODE_OK);
        assert(std::string(pdu.getText()) == "@PartOne");
        assert(pdu.getConcatInfo()[0] == 0xAB);
        assert(pdu.getConcatInfo()[1] == 1);
        assert(pdu.getConcatInfo()[2] == 2);
    }

    // 3. 16-bit concat (udhl=6, IEI=0x08) 7-bit 长短信
    {
        int udl = 0;
        std::vector<uint8_t> udh = {0x06, 0x08, 0x04, 0x12, 0x34, 0x03, 0x02};
        auto ud = pack_gsm7_with_udh(udh, "SecondPart", udl);
        std::string hex = build_deliver_pdu(0x44, 0x00, 0x00, static_cast<uint8_t>(udl), ud);
        assert(pdu.decodePDUEx(hex.c_str(), &meta) == DECODE_OK);
        assert(std::string(pdu.getText()) == "SecondPart");
        assert(pdu.getConcatInfo()[0] == 0x1234);
        assert(pdu.getConcatInfo()[1] == 2);
        assert(pdu.getConcatInfo()[2] == 3);
    }

    // 4. Issue #42：udhl=6 且非 concat（16-bit 端口寻址 IEI=0x05, IEL=4）之前直接 return false 丢短信！
    {
        int udl = 0;
        std::vector<uint8_t> udh = {0x06, 0x05, 0x04, 0x0B, 0x84, 0x23, 0xF0};
        auto ud = pack_gsm7_with_udh(udh, "PortTextOK", udl);
        std::string hex = build_deliver_pdu(0x44, 0x00, 0x00, static_cast<uint8_t>(udl), ud);
        assert(pdu.decodePDUEx(hex.c_str(), &meta) == DECODE_OK);
        assert(std::string(pdu.getText()) == "PortTextOK");
        assert(pdu.getConcatInfo()[2] == 0);  // 不残留上条长短信引用号
    }

    // 5. 多 IE UDH（端口寻址 + 8-bit concat）+ 非 5/6 长度 UDH fill bits 对齐
    {
        int udl = 0;
        std::vector<uint8_t> udh = {
            0x0B,  // udhl = 11 (total 12 bytes -> 14 septets)
            0x05, 0x04, 0x0B, 0x84, 0x23, 0xF0,
            0x00, 0x03, 0x77, 0x02, 0x02,
        };
        auto ud = pack_gsm7_with_udh(udh, "MultiIE!", udl);
        std::string hex = build_deliver_pdu(0x44, 0x00, 0x00, static_cast<uint8_t>(udl), ud);
        assert(pdu.decodePDUEx(hex.c_str(), &meta) == DECODE_OK);
        assert(std::string(pdu.getText()) == "MultiIE!");
        assert(pdu.getConcatInfo()[0] == 0x77);
        assert(pdu.getConcatInfo()[1] == 2);
        assert(pdu.getConcatInfo()[2] == 2);
    }

    // 6. 非 5/6 长度 UDH (udhl=4) 的 7-bit 短信，验证 fill bits 精确对齐
    {
        int udl = 0;
        std::vector<uint8_t> udh = {0x04, 0x04, 0x02, 0x10, 0x20};
        auto ud = pack_gsm7_with_udh(udh, "Align4OK", udl);
        std::string hex = build_deliver_pdu(0x44, 0x00, 0x00, static_cast<uint8_t>(udl), ud);
        assert(pdu.decodePDUEx(hex.c_str(), &meta) == DECODE_OK);
        assert(std::string(pdu.getText()) == "Align4OK");
    }

    // 7. UCS-2 中文短信 + MWI UCS-2 (DCS=0xE0)
    {
        // "你好" = 0x4F60 0x597D
        std::vector<uint8_t> ud = {0x4F, 0x60, 0x59, 0x7D};
        std::string hex = build_deliver_pdu(0x04, 0x00, 0x08, 4, ud);
        assert(pdu.decodePDUEx(hex.c_str(), &meta) == DECODE_OK);
        assert(std::string(pdu.getText()) == "你好");

        std::string hex_mwi = build_deliver_pdu(0x04, 0x00, 0xE0, 4, ud);
        assert(pdu.decodePDUEx(hex_mwi.c_str(), &meta) == DECODE_OK);
        assert(std::string(pdu.getText()) == "你好");
    }

    // 8. Issue #42 核心：CMCC SIM OTA (DCS=0xF6, PID=0x7F, UDHL=0x02, 129B TPDU 等效结构) -> DECODE_NON_TEXT
    {
        std::vector<uint8_t> ud(114, 0x5A);
        ud[0] = 0x02; ud[1] = 0x70; ud[2] = 0x00;  // TS 23.048 Command Packet UDH
        std::string hex = build_deliver_pdu(0x44, 0x7F, 0xF6, static_cast<uint8_t>(ud.size()), ud);
        assert(pdu.decodePDUEx(hex.c_str(), &meta) == DECODE_NON_TEXT);
        assert(meta.mti == 0);
        assert(meta.pid == 0x7F);
        assert(meta.dcs == 0xF6);
        assert(meta.msgClass == 2);
        assert(meta.udhl == 2);
        assert(meta.skipReason != nullptr);
    }

    // 9. 普通 8-bit 二进制短信 (DCS=0x04, PID=0x00) -> DECODE_NON_TEXT
    {
        std::vector<uint8_t> ud = {0xDE, 0xAD, 0xBE, 0xEF};
        std::string hex = build_deliver_pdu(0x04, 0x00, 0x04, 4, ud);
        assert(pdu.decodePDUEx(hex.c_str(), &meta) == DECODE_NON_TEXT);
        assert(meta.dcs == 0x04);
    }

    // 10. 状态报告 SMS-STATUS-REPORT (TP-MTI=2) -> DECODE_NON_TEXT
    {
        std::string hex = "00060105810180F6627030214365236270302143652300";
        assert(pdu.decodePDUEx(hex.c_str(), &meta) == DECODE_NON_TEXT);
        assert(meta.mti == 2);
    }

    // 11. 截断的 8-bit 短信（即使 DCS=0xF6，但实际字节短于 UDL）-> 必须是 DECODE_MALFORMED（绝不可误确认/误删）
    {
        std::vector<uint8_t> ud(10, 0xAA);
        std::string hex = build_deliver_pdu(0x04, 0x7F, 0xF6, 50, ud);
        assert(pdu.decodePDUEx(hex.c_str(), &meta) == DECODE_MALFORMED);
    }

    // 12. 孤立高位代理对后紧跟正常 UCS-2 短信，确保 SPstart 正确复位不污染下一条
    {
        std::vector<uint8_t> bad_surrogate = {0xD8, 0x3D};
        std::string hex_bad = build_deliver_pdu(0x04, 0x00, 0x08, 2, bad_surrogate);
        assert(pdu.decodePDUEx(hex_bad.c_str(), &meta) == DECODE_OK);
        std::vector<uint8_t> ok_cn = {0x4F, 0x60, 0x59, 0x7D};
        std::string hex_ok = build_deliver_pdu(0x04, 0x00, 0x08, 4, ok_cn);
        assert(pdu.decodePDUEx(hex_ok.c_str(), &meta) == DECODE_OK);
        assert(std::string(pdu.getText()) == "你好");
    }

    // 13. 非十六进制 / 奇数长度 -> DECODE_MALFORMED
    assert(pdu.decodePDUEx("ZZZZ", &meta) == DECODE_MALFORMED);
    assert(pdu.decodePDUEx("004", &meta) == DECODE_MALFORMED);

    std::puts("PDU decode (Issue #42 / 3GPP TS 23.038/23.040) regressions passed");
    return 0;
}
'''

with tempfile.TemporaryDirectory(prefix='sms-pdu-test-') as temp:
    d = Path(temp)
    cpp = d / 'test.cpp'
    binary = d / 'test'
    cpp.write_text(TEST_CPP, encoding='utf-8')
    subprocess.run([
        os.environ.get('CXX', 'g++'), '-std=c++17', '-Wall', '-Wextra',
        '-I', str(ROOT / 'components/idf_pdu/include'),
        str(ROOT / 'components/idf_pdu/pdulib.cpp'),
        str(cpp), '-o', str(binary),
    ], check=True)
    subprocess.run([str(binary)], check=True)
