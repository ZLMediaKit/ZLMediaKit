/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

// RTCP SDES 边界回归用例
// 覆盖: SdesChunk::txt_len 未与实际包长交叉校验，导致解析通过后在
// dumpString()/getChunkList() 读取 text 时发生堆越界读 (CWE-125)。
// RTCP SDES boundary regression tests, covering heap OOB reads caused by
// SdesChunk::txt_len not being validated against the actual packet size.

#include <cstdint>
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

// 构造 RTCP SDES 包头, declared_len_words 为 RTCP 头中的 length 字段
vector<char> makeSDESPacket(uint8_t report_count, uint16_t declared_len_words, size_t physical_size) {
    vector<char> buf(physical_size, 0);
    buf[0] = (char)(0x80 | (report_count & 0x1f)); // v=2, p=0, rc=report_count
    buf[1] = (char)RtcpType::RTCP_SDES;            // PT=202
    buf[2] = (char)(declared_len_words >> 8);
    buf[3] = (char)(declared_len_words & 0xff);
    return buf;
}

void writeU32BE(vector<char> &buf, size_t offset, uint32_t value) {
    buf[offset] = (char)((value >> 24) & 0xff);
    buf[offset + 1] = (char)((value >> 16) & 0xff);
    buf[offset + 2] = (char)((value >> 8) & 0xff);
    buf[offset + 3] = (char)(value & 0xff);
}

RtcpSdes *firstSDES(const vector<RtcpHeader *> &packets) {
    expect(packets.size() == 1, "expected exactly one parsed packet");
    expect((RtcpType)packets[0]->pt == RtcpType::RTCP_SDES, "expected an RTCP SDES packet");
    return (RtcpSdes *)packets[0];
}

// 反馈中的 PoC: 12字节包, RC=1, txt_len=255, 必须在解析阶段被拒绝
void testOversizedTxtLenRejected() {
    auto buf = makeSDESPacket(1, 2, 12);
    writeU32BE(buf, 4, 0x11223344);
    buf[8] = (char)1;       // RTCP_SDES_CNAME
    buf[9] = (char)0xff;    // txt_len = 255
    auto packets = RtcpHeader::loadFromBytes(buf.data(), buf.size());
    expect(packets.empty(), "SDES chunk with txt_len=255 in a 12-byte packet must be rejected");
}

// 第二个 chunk 的 txt_len 越界时也必须拒绝,不能只校验第一个 chunk
void testSecondChunkOversizedRejected() {
    auto buf = makeSDESPacket(2, 4, 20);
    writeU32BE(buf, 4, 0x11223344);
    buf[8] = (char)1;
    buf[9] = (char)0;       // 第一个 chunk 完整占用 8 字节
    writeU32BE(buf, 12, 0x55667788);
    buf[16] = (char)1;
    buf[17] = (char)0xff;   // 第二个 chunk 声明 255 字节 text
    auto packets = RtcpHeader::loadFromBytes(buf.data(), buf.size());
    expect(packets.empty(), "second SDES chunk exceeding packet size must be rejected");
}

// 连固定头部都放不下时,按现有风格修正 report_count,不可留下越界 chunk
void testTruncatedChunkHeaderCorrected() {
    auto buf = makeSDESPacket(1, 1, 8);
    writeU32BE(buf, 4, 0x11223344);
    auto packets = RtcpHeader::loadFromBytes(buf.data(), buf.size());
    auto *sdes = firstSDES(packets);
    expect(sdes->report_count == 0, "report_count should be corrected when no chunk fits");
    expect(sdes->getChunkList().empty(), "no chunk should be returned for a truncated header");
}

// 合法 chunk: text 恰好填满到包尾,dumpString()/getChunkList() 应正常读取
void testValidChunkParsed() {
    auto buf = makeSDESPacket(1, 2, 12);
    writeU32BE(buf, 4, 0x11223344);
    buf[8] = (char)1;
    buf[9] = (char)1;
    buf[10] = 'a';
    buf[11] = 0; // RTCP_SDES_END

    auto packets = RtcpHeader::loadFromBytes(buf.data(), buf.size());
    auto *sdes = firstSDES(packets);
    auto chunks = sdes->getChunkList();
    expect(chunks.size() == 1, "one SDES chunk should be parsed");
    expect(chunks[0]->ssrc == 0x11223344, "SDES ssrc byte order should be converted");
    expect(chunks[0]->txt_len == 1, "SDES txt_len should be preserved");
    expect(string(chunks[0]->text, chunks[0]->txt_len) == "a", "SDES text should be readable");
    expect(packets[0]->dumpString().find("text:a") != string::npos, "dumpString should include the chunk text");
}

// 多个合法 chunk 均应被解析,且每个 chunk 的字节序只转换一次
void testValidMultipleChunksParsed() {
    auto buf = makeSDESPacket(2, 4, 20);
    writeU32BE(buf, 4, 0x11223344);
    buf[8] = (char)1;
    buf[9] = (char)0;
    writeU32BE(buf, 12, 0x55667788);
    buf[16] = (char)1;
    buf[17] = (char)1;
    buf[18] = 'b';
    buf[19] = 0;

    auto packets = RtcpHeader::loadFromBytes(buf.data(), buf.size());
    auto *sdes = firstSDES(packets);
    auto chunks = sdes->getChunkList();
    expect(chunks.size() == 2, "two SDES chunks should be parsed");
    expect(chunks[0]->ssrc == 0x11223344 && chunks[0]->txt_len == 0, "first SDES chunk should be parsed");
    expect(chunks[1]->ssrc == 0x55667788 && chunks[1]->txt_len == 1, "second SDES chunk should be parsed");
    expect(string(chunks[1]->text, chunks[1]->txt_len) == "b", "second SDES text should be readable");
    expect(packets[0]->dumpString().find("text:b") != string::npos, "dumpString should include both chunks");
}

} // namespace

int main() {
    toolkit::Logger::Instance().setWriter(std::make_shared<toolkit::AsyncLogWriter>());
    try {
        testOversizedTxtLenRejected();
        testSecondChunkOversizedRejected();
        testTruncatedChunkHeaderCorrected();
        testValidChunkParsed();
        testValidMultipleChunksParsed();
        cout << "test_rtcp_sdes_bounds passed" << endl;
    } catch (const exception &ex) {
        cerr << "test_rtcp_sdes_bounds failed: " << ex.what() << endl;
        return -1;
    }
    return 0;
}
