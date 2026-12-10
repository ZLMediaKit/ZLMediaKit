/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in
 * the LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

// STUN 属性长度边界回归用例
// 覆盖: 16 位长度对齐回绕导致的堆越界读(CWE-125 / CWE-190)
// STUN attribute length boundary regression tests, covering the heap
// out-of-bounds read caused by a 16-bit length alignment wraparound.

#include <cstdint>
#include <cstring>
#include <exception>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#include "Util/Byte.hpp"
#include "../webrtc/StunPacket.hpp"

using namespace std;
using namespace toolkit;
using namespace RTC;

namespace {

void expect(bool cond, const string &message) {
    if (!cond) {
        throw runtime_error(message);
    }
}

const uint8_t kMagicCookie[4] = { 0x21, 0x12, 0xA4, 0x42 };
const char kTransactionId[] = "123456789012";

// 构造 STUN Binding Request: 20 字节消息头 + 若干属性
// Build a STUN Binding Request: 20-byte header + attributes
vector<uint8_t> makePacket(const vector<vector<uint8_t>> &attrs) {
    size_t body_size = 0;
    for (auto &attr : attrs) {
        body_size += attr.size();
    }
    vector<uint8_t> pkt;
    pkt.reserve(20 + body_size);
    pkt.push_back(0x00);              // type: Binding Request
    pkt.push_back(0x01);
    pkt.push_back((uint8_t)(body_size >> 8));  // message length, 不含头
    pkt.push_back((uint8_t)(body_size & 0xFF));
    pkt.insert(pkt.end(), kMagicCookie, kMagicCookie + sizeof(kMagicCookie));
    pkt.insert(pkt.end(), kTransactionId, kTransactionId + 12);
    for (auto &attr : attrs) {
        pkt.insert(pkt.end(), attr.begin(), attr.end());
    }
    return pkt;
}

// 构造单个属性: 4 字节头 + body_bytes 字节(默认填 0)
// Build one attribute: 4-byte header + body_bytes zero bytes
vector<uint8_t> makeAttr(uint16_t type, uint16_t length, size_t body_bytes) {
    vector<uint8_t> attr;
    attr.push_back((uint8_t)(type >> 8));
    attr.push_back((uint8_t)(type & 0xFF));
    attr.push_back((uint8_t)(length >> 8));
    attr.push_back((uint8_t)(length & 0xFF));
    attr.resize(4 + body_bytes, 0);
    return attr;
}

void testPadTo4Bytes() {
    expect(Byte::PadTo4Bytes((uint16_t)0) == 0, "0 should not be padded");
    expect(Byte::PadTo4Bytes((uint16_t)4) == 4, "4 should not be padded");
    expect(Byte::PadTo4Bytes((uint16_t)5) == 8, "5 should be padded to 8");
    expect(Byte::PadTo4Bytes((uint16_t)65532) == 65532, "65532 should not be padded");
    // 修复前返回 uint16_t, 65536 回绕为 0
    // Before the fix the uint16_t return type wrapped 65536 into 0
    expect(Byte::PadTo4Bytes((uint16_t)65533) == 65536, "65533 should be padded to 65536");
    expect(Byte::PadTo4Bytes((uint16_t)65534) == 65536, "65534 should be padded to 65536");
    expect(Byte::PadTo4Bytes((uint16_t)65535) == 65536, "65535 should be padded to 65536");
}

// 报告中的原始 PoC: 24 字节报文, USERNAME 属性声明长度 0xFFFD
// The original PoC: a 24-byte packet whose USERNAME declares length 0xFFFD
void testReportedPoc() {
    auto pkt = makePacket({ makeAttr(0x0006, 0xFFFD, 0) });
    expect(pkt.size() == 24, "poc packet should be 24 bytes");
    expect(StunPacket::parse(pkt.data(), pkt.size()) == nullptr, "wraparound USERNAME attribute must be rejected");
}

// 同一回绕路径也能作用在其他变长属性上
// The same wraparound path also applies to other variable-length attributes
void testOtherVariableLengthAttrs() {
    const uint16_t types[] = {
        0x0008, // MESSAGE-INTEGRITY
        0x0013, // DATA
        0x0014, // REALM
        0x0015, // NONCE
    };
    for (auto type : types) {
        auto pkt = makePacket({ makeAttr(type, 0xFFFD, 0) });
        expect(StunPacket::parse(pkt.data(), pkt.size()) == nullptr,
               "wraparound attribute type " + to_string(type) + " must be rejected");
    }
}

// 属性声明长度与实际缓冲区不匹配时必须拒绝, 且不得读取越界
// Attributes whose declared length exceeds the buffer must be rejected without reading OOB
void testTruncatedAttributes() {
    {
        // 声明 16 字节, 但只剩 4 字节可用
        // declares 16 bytes but only 4 bytes are available
        uint8_t buf[8] = { 0x00, 0x06, 0x00, 0x10, 0x00, 0x00, 0x00, 0x00 };
        StunAttrUserName attr;
        expect(!attr.loadFromData(buf, sizeof(buf)), "truncated USERNAME must be rejected");
    }
    {
        // IPv6 的 XOR-PEER-ADDRESS 需要 20 字节, 这里只给 8 字节
        // an IPv6 XOR-PEER-ADDRESS needs 20 bytes, only 8 are given
        uint8_t buf[12] = { 0x00, 0x12, 0x00, 0x08, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 };
        StunAttrXorPeerAddress attr(kTransactionId);
        expect(!attr.loadFromData(buf, sizeof(buf)), "short IPv6 XOR-PEER-ADDRESS must be rejected");
    }
    {
        // ERROR-CODE 需要读取 4 字节, 这里只声明 2 字节
        // ERROR-CODE reads 4 bytes but only 2 are declared
        uint8_t buf[6] = { 0x00, 0x09, 0x00, 0x02, 0x00, 0x00 };
        StunAttrErrorCode attr;
        expect(!attr.loadFromData(buf, sizeof(buf)), "short ERROR-CODE must be rejected");
    }
    {
        // ICE-CONTROLLING 需要 8 字节, 这里只声明 4 字节
        // ICE-CONTROLLING reads 8 bytes but only 4 are declared
        uint8_t buf[8] = { 0x80, 0x2A, 0x00, 0x04, 0x00, 0x00, 0x00, 0x00 };
        StunAttrIceControlling attr;
        expect(!attr.loadFromData(buf, sizeof(buf)), "short ICE-CONTROLLING must be rejected");
    }
}

// 合法报文不得被误杀
// Valid packets must still be accepted
void testValidPackets() {
    {
        auto attr = makeAttr(0x0006, 4, 4);
        memcpy(attr.data() + 4, "1234", 4);
        auto pkt = makePacket({ attr });
        auto packet = StunPacket::parse(pkt.data(), pkt.size());
        expect(packet != nullptr, "valid BINDING request should be parsed");
        expect(packet->getUsername() == "1234", "username should be parsed correctly");
    }
    {
        // 长度 5 + 3 字节 padding
        // length 5 plus 3 bytes of padding
        auto attr = makeAttr(0x0006, 5, 8);
        memcpy(attr.data() + 4, "abcde", 5);
        auto pkt = makePacket({ attr });
        auto packet = StunPacket::parse(pkt.data(), pkt.size());
        expect(packet != nullptr, "padded attribute should be parsed");
        expect(packet->getUsername() == "abcde", "padded username should be parsed correctly");
    }
    {
        // 合法的 IPv4 XOR-MAPPED-ADDRESS
        // a valid IPv4 XOR-MAPPED-ADDRESS
        auto attr = makeAttr(0x0020, 8, 8);
        attr[4] = 0x00;
        attr[5] = 0x01;
        auto pkt = makePacket({ attr });
        auto packet = StunPacket::parse(pkt.data(), pkt.size());
        expect(packet != nullptr, "valid XOR-MAPPED-ADDRESS should be parsed");
        expect(packet->hasAttribute(StunAttribute::Type::XOR_MAPPED_ADDRESS),
               "XOR-MAPPED-ADDRESS should be present");
    }
    {
        // 多个属性串联
        // several attributes chained together
        auto user = makeAttr(0x0006, 3, 4);
        memcpy(user.data() + 4, "abc", 3);
        auto priority = makeAttr(0x0024, 4, 4);
        priority[4] = 0x7E;
        priority[5] = 0x00;
        priority[6] = 0x00;
        priority[7] = 0xFF;
        auto pkt = makePacket({ user, priority });
        auto packet = StunPacket::parse(pkt.data(), pkt.size());
        expect(packet != nullptr, "packet with several attributes should be parsed");
        expect(packet->getUsername() == "abc", "username should be parsed");
        expect(packet->getPriority() == 0x7E0000FF, "priority should be parsed");
    }
}

} // namespace

int main() {
    try {
        testPadTo4Bytes();
        testReportedPoc();
        testOtherVariableLengthAttrs();
        testTruncatedAttributes();
        testValidPackets();
        cout << "test_stun_attribute_bounds passed" << endl;
    } catch (const exception &ex) {
        cerr << "test_stun_attribute_bounds failed: " << ex.what() << endl;
        return -1;
    }
    return 0;
}
