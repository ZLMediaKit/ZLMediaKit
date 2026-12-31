/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

// RTCP XR 边界回归用例
// 覆盖: RTCP XR DLRR / TargetBitrate 解析时 block_length 未与实际包长交叉校验，
// 导致的堆越界写(CWE-787)与越界读(CWE-125)。
// RTCP XR DLRR / TargetBitrate boundary regression tests, covering heap OOB write
// and read caused by block_length not being validated against the actual packet size.

#include <cstdint>
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#include "Rtcp/Rtcp.h"

using namespace std;
using namespace mediakit;

namespace {

void expect(bool cond, const string &message) {
    if (!cond) {
        throw runtime_error(message);
    }
}

// 构造单个 RTCP XR 包
// declared_len_words: RTCP header 的 length 字段值，声明长度 = (1 + value) * 4
// physical_size: buffer 实际字节数
vector<char> makeXRPacket(uint8_t bt, uint16_t block_length, uint16_t declared_len_words,
                          size_t physical_size, uint32_t ssrc = 0x11223344) {
    vector<char> buf(physical_size, 0);
    buf[0] = (char)0x80; // v=2, p=0, rc=0
    buf[1] = (char)0xcf; // PT=207 (RTCP_XR)
    buf[2] = (char)(declared_len_words >> 8);
    buf[3] = (char)(declared_len_words & 0xff);
    // ssrc (网络字节序)
    buf[4] = (char)((ssrc >> 24) & 0xff);
    buf[5] = (char)((ssrc >> 16) & 0xff);
    buf[6] = (char)((ssrc >> 8) & 0xff);
    buf[7] = (char)(ssrc & 0xff);
    if (physical_size > 8) {
        buf[8] = (char)bt;
    }
    if (physical_size > 9) {
        buf[9] = 0; // reserved
    }
    if (physical_size > 11) {
        buf[10] = (char)(block_length >> 8);
        buf[11] = (char)(block_length & 0xff);
    }
    return buf;
}

RtcpHeader *firstXR(const vector<RtcpHeader *> &packets) {
    expect(packets.size() == 1, "expected exactly one parsed packet");
    expect((RtcpType)packets[0]->pt == RtcpType::RTCP_XR, "expected an RTCP XR packet");
    return packets[0];
}

void writeU32BE(vector<char> &buf, size_t offset, uint32_t value) {
    buf[offset] = (char)((value >> 24) & 0xff);
    buf[offset + 1] = (char)((value >> 16) & 0xff);
    buf[offset + 2] = (char)((value >> 8) & 0xff);
    buf[offset + 3] = (char)(value & 0xff);
}

// 短包: 声明长度不足 12 字节 XR 公共头，必须在读取 bt/block_length 之前被拒绝
void testShortXRRejected() {
    {
        // 反馈中的 PoC: 声明长度 8 字节, 物理 buffer 12 字节, bt=5 block_length=3
        auto buf = makeXRPacket(5, 3, 1, 12);
        auto packets = RtcpHeader::loadFromBytes(buf.data(), buf.size());
        expect(packets.empty(), "DLRR packet shorter than 12-byte XR header must be rejected");
    }
    {
        // 8 字节包，连 bt 都读不到
        auto buf = makeXRPacket(5, 0, 1, 8);
        auto packets = RtcpHeader::loadFromBytes(buf.data(), buf.size());
        expect(packets.empty(), "8-byte XR packet must be rejected");
    }
    {
        // TargetBitrate 走同一前置校验
        auto buf = makeXRPacket(42, 1, 1, 12);
        auto packets = RtcpHeader::loadFromBytes(buf.data(), buf.size());
        expect(packets.empty(), "short TargetBitrate packet must be rejected");
    }
}

// block_length 超过实际包内可用空间时必须拒绝，否则 dumpString() 会无界遍历
void testBlockLengthMismatchRejected() {
    {
        // 声明 12 字节(无 item 空间), 但 block_length=3 暗示 1 个 item
        auto buf = makeXRPacket(5, 3, 2, 12);
        auto packets = RtcpHeader::loadFromBytes(buf.data(), buf.size());
        expect(packets.empty(), "DLRR block_length exceeding packet size must be rejected");
    }
    {
        // 反馈中的读侧 PoC: block_length=0xffff
        auto buf = makeXRPacket(5, 0xffff, 2, 12);
        auto packets = RtcpHeader::loadFromBytes(buf.data(), buf.size());
        expect(packets.empty(), "DLRR block_length=0xffff must be rejected");
    }
    {
        // TargetBitrate 的 block_length 不受 size 约束问题
        auto buf = makeXRPacket(42, 0xffff, 2, 12);
        auto packets = RtcpHeader::loadFromBytes(buf.data(), buf.size());
        expect(packets.empty(), "TargetBitrate block_length=0xffff must be rejected");
    }
}

void testUnknownBTRejected() {
    auto buf = makeXRPacket(99, 0, 2, 12);
    auto packets = RtcpHeader::loadFromBytes(buf.data(), buf.size());
    expect(packets.empty(), "unknown XR block type must be rejected");
}

// 合法单 item DLRR 包必须正常解析，且字节序转换正确
void testValidDLRRParsed() {
    // 1 个 item: 12 字节头 + 12 字节 item = 24 字节, length 字段 = 5
    auto buf = makeXRPacket(5, 3, 5, 24);
    writeU32BE(buf, 12, 0x01020304); // ssrc
    writeU32BE(buf, 16, 0x05060708); // lrr
    writeU32BE(buf, 20, 0x090a0b0c); // dlrr

    auto packets = RtcpHeader::loadFromBytes(buf.data(), buf.size());
    auto *dlrr = (RtcpXRDLRR *)firstXR(packets);
    auto items = dlrr->getItemList();
    expect(items.size() == 1, "one DLRR item should be parsed");
    expect(items[0]->ssrc == 0x01020304, "DLRR item ssrc byte order should be converted");
    expect(items[0]->lrr == 0x05060708, "DLRR item lrr byte order should be converted");
    expect(items[0]->dlrr == 0x090a0b0c, "DLRR item dlrr byte order should be converted");
}

// 多 item 覆盖原 ptr 在循环内重置的 bug: 只有 items[0] 被转换且被转换两次
void testValidDLRRTwoItems() {
    // 2 个 item: 12 + 2*12 = 36 字节, length 字段 = 8
    auto buf = makeXRPacket(5, 6, 8, 36);
    const uint32_t values[6] = {
        0x01020304, 0x05060708, 0x090a0b0c, // item 0
        0x11121314, 0x15161718, 0x191a1b1c  // item 1
    };
    for (size_t i = 0; i < 6; ++i) {
        writeU32BE(buf, 12 + i * 4, values[i]);
    }

    auto packets = RtcpHeader::loadFromBytes(buf.data(), buf.size());
    auto *dlrr = (RtcpXRDLRR *)firstXR(packets);
    auto items = dlrr->getItemList();
    expect(items.size() == 2, "two DLRR items should be parsed");
    expect(items[0]->ssrc == 0x01020304 && items[0]->lrr == 0x05060708 && items[0]->dlrr == 0x090a0b0c,
           "DLRR item 0 fields should be converted exactly once");
    expect(items[1]->ssrc == 0x11121314 && items[1]->lrr == 0x15161718 && items[1]->dlrr == 0x191a1b1c,
           "DLRR item 1 fields should be converted");
}

// 合法 TargetBitrate 包必须正常解析
void testValidTargetBitrateParsed() {
    // 1 个 item: 12 + 4 = 16 字节, length 字段 = 3
    auto buf = makeXRPacket(42, 1, 3, 16);
    writeU32BE(buf, 12, 0x12345678);

    auto packets = RtcpHeader::loadFromBytes(buf.data(), buf.size());
    auto *tb = (RtcpXRTargetBitrate *)firstXR(packets);
    auto items = tb->getItemList();
    expect(items.size() == 1, "one TargetBitrate item should be parsed");
    // target_bitrate是24位位域：小端读入0x785634，ntohl后右移8得0x345678
    expect(items[0]->target_bitrate == 0x345678, "TargetBitrate byte order should be converted");
}

} // namespace

int main() {
    toolkit::Logger::Instance().setWriter(std::make_shared<toolkit::AsyncLogWriter>());
    try {
        testShortXRRejected();
        testBlockLengthMismatchRejected();
        testUnknownBTRejected();
        testValidDLRRParsed();
        testValidDLRRTwoItems();
        testValidTargetBitrateParsed();
        cout << "test_rtcp_xr_bounds passed" << endl;
    } catch (const exception &ex) {
        cerr << "test_rtcp_xr_bounds failed: " << ex.what() << endl;
        return -1;
    }
    return 0;
}
