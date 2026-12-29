/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

// RtpSession tcp上下文恢复的回归用例
// 1) searchRtp：伪匹配位于缓冲区前部、数据不足时，返回值必须在缓冲区内，且不会读取缓冲区之外的数据(曾为堆前置越界读 CWE-125)；
//    只有相邻的两个rtp吻合时才能恢复，无用的数据必须丢弃。
// 2) 真实 RtpSession 状态机：搜索得到的丢弃段比分包偏移量(2/4/260)更短时，长度不得下溢，且后续正常 rtp 必须能继续收到；
//    恢复后再次错位也必须能恢复。覆盖2字节、4字节('$')和ehome的包头，以及不同的tcp分段。
// 3) 残留数据恰好像rtp、首包的包头也损坏、尚无ssrc或流对象、长时间无法恢复时，不得误判ssrc，也不得缓存过多数据。
// Regression tests for the recovery of the tcp context in RtpSession
// 1) searchRtp: if there is a bogus match near the head of the buffer or not enough data, the returned position must be inside the buffer, and no data outside of
//    it may be read (it used to be a heap out-of-bounds read, CWE-125). It only recovers if two adjacent rtp packets match, and useless data must be discarded.
// 2) A real RtpSession: a discarded segment shorter than the framing offset (2/4/260) must not underflow the length, later packets must still be received, and
//    the session must recover again when the context is lost a second time. They cover the 2-byte, 4-byte ('$') and ehome headers and different tcp segments.
// 3) If the residual data looks like rtp, the header of the first packet is damaged as well, there is no ssrc or process yet, or it can not be recovered for a
//    long time, the ssrc must not be misjudged, and not too much data may be cached.

#include <algorithm>
#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#include "Common/config.h"
#include "Rtp/RtpSession.h"
#include "Util/NoticeCenter.h"
#include "Util/logger.h"

using namespace std;
using namespace mediakit;

namespace {

void expect(bool cond, const string &message) {
    if (!cond) {
        throw runtime_error(message);
    }
}

// 通过派生类暴露受保护的静态函数，无需构造 RtpSession 实例
class TestAccess : public RtpSession {
public:
    using RtpSession::searchRtp;
};

void writeU32BE(vector<char> &buf, size_t offset, uint32_t value) {
    buf[offset] = (char)((value >> 24) & 0xff);
    buf[offset + 1] = (char)((value >> 16) & 0xff);
    buf[offset + 2] = (char)((value >> 8) & 0xff);
    buf[offset + 3] = (char)(value & 0xff);
}

// 在 buf 的 frame_offset 处写一帧 [2字节长度][12字节RTP头][payload]，SSRC 位于
// frame_offset + 10。rtp_len 为长度字段值，等于 RTP 头 + payload 的总长。
void writeFramedRtp(vector<char> &buf, size_t frame_offset, uint32_t ssrc, uint16_t rtp_len = 30) {
    buf[frame_offset] = (char)(rtp_len >> 8);
    buf[frame_offset + 1] = (char)(rtp_len & 0xff);
    buf[frame_offset + 2] = (char)0x80; // V=2
    buf[frame_offset + 3] = (char)96;   // PT=96
    buf[frame_offset + 4] = 0;          // seq hi
    buf[frame_offset + 5] = 1;          // seq lo
    // timestamp 全 0
    writeU32BE(buf, frame_offset + 10, ssrc); // SSRC
}

// ---------------- searchRtp ----------------

constexpr uint32_t kSSRC = 0x11223344;

struct SearchResult {
    ssize_t offset;
    bool found;
    bool interleaved;
};

// 搜索 buf 中 [begin, end) 的数据。分别在原缓冲区与刚好等长的内存中搜索，结果必须相同，即不得用到范围之外的数据；后者的越界读写可被ASan发现
// Search the data [begin, end) of buf, both in the original buffer and in a memory of exactly the same size. The results must be the same, that is, no data outside
// of the range may be used; ASan finds any access outside of the latter
SearchResult search(const vector<char> &buf, size_t begin = 0, size_t end = SIZE_MAX, uint32_t ssrc = kSSRC) {
    end = (std::min)(end, buf.size());
    vector<char> copy(buf.begin() + begin, buf.begin() + end);
    SearchResult ret[2];
    for (int i = 0; i < 2; ++i) {
        auto data = i ? copy.data() : buf.data() + begin;
        ret[i].offset = TestAccess::searchRtp(data, end - begin, ssrc, ret[i].found, ret[i].interleaved) - data;
        expect(ret[i].offset >= 0 && ret[i].offset <= (ssize_t)(end - begin), "the result must be inside the buffer");
    }
    expect(ret[0].found == ret[1].found && ret[0].offset == ret[1].offset, "data outside of the range must not be used");
    return ret[1];
}

void testSearchTwoBytes() {
    // 前部的伪匹配: 其长度字段不在缓冲区内
    // Bogus matches near the head: their length fields are not in the buffer
    vector<char> head(64, 0);
    for (size_t offset = 0; offset < 10; ++offset) {
        writeU32BE(head, offset, kSSRC);
    }
    expect(!search(head).found, "matches whose length field is before the buffer must be rejected");

    for (uint32_t ssrc : { kSSRC, 0u }) {
        vector<char> buf(5 + 32 * 2, 0);
        writeFramedRtp(buf, 5, kSSRC);
        writeFramedRtp(buf, 5 + 32, kSSRC); // 帧长 2 + 30 = 32
        auto ret = search(buf, 0, SIZE_MAX, ssrc);
        expect(ret.found && !ret.interleaved && ret.offset == 5, "it should recover from the first packet");
        ret = search(buf, 5, SIZE_MAX, ssrc);
        expect(ret.found && ret.offset == 0, "it should recover at the beginning of the buffer");
        // 第二个rtp头不完整时，等待更多数据，且必须保留第一个
        // If the second rtp header is not complete, wait for more data and keep the first one
        for (size_t end = 5 + 14; end < 5 + 32 + 14; ++end) {
            ret = search(buf, 0, end, ssrc);
            expect(!ret.found && ret.offset <= 5 && ret.offset >= 3, "it should wait for the second packet and keep the first one");
        }
    }

    // 首包的负载恰好像另一个rtp，两者都需等待更多数据时，必须保留首包
    // If the payload of the first packet looks like another rtp, and both of them need more data, the first packet must be kept
    vector<char> nested(2 * (2 + 300), 0);
    writeFramedRtp(nested, 0, kSSRC, 300);
    writeFramedRtp(nested, 100, kSSRC, 100);
    writeFramedRtp(nested, 302, kSSRC, 300);
    auto waiting = search(nested, 0, 150);
    expect(!waiting.found && waiting.offset == 0, "it should keep the first position which can not be judged yet");
    expect(search(nested).found && search(nested).offset == 0, "it should recover from the first packet");

    // ssrc不同、长度不吻合、长度超过 rtpMaxSize 时不是恢复点
    // It is not a recovery point if the ssrc is different, the length does not match, or the length is greater than rtpMaxSize
    vector<char> buf(32 * 2, 0);
    writeFramedRtp(buf, 0, kSSRC);
    writeFramedRtp(buf, 32, kSSRC + 1);
    expect(!search(buf).found && !search(buf, 0, SIZE_MAX, 0).found, "two packets with different ssrcs must be rejected");
    expect(!search(buf, 0, SIZE_MAX, kSSRC + 2).found, "packets with another ssrc must be rejected");
    writeFramedRtp(buf, 32, kSSRC);
    writeFramedRtp(buf, 0, kSSRC, 29);
    expect(!search(buf).found, "a wrong length must be rejected");
    // 首包的长度字段小于rtp头，其后恰好是另一个rtp头
    // The length of the first packet is less than the rtp header, and another rtp header happens to follow it
    writeFramedRtp(buf, 0, kSSRC, 10);
    writeFramedRtp(buf, 12, kSSRC);
    writeU32BE(buf, 10, kSSRC);
    expect(!search(buf, 0, 12 + 14).found, "a length less than the rtp header must be rejected");
    for (size_t damaged : { 0, 32 }) {
        buf.assign(32 * 2, 0);
        writeFramedRtp(buf, 0, kSSRC);
        writeFramedRtp(buf, 32, kSSRC);
        expect(search(buf).found, "two adjacent packets should be found");
        buf[damaged + 2] = 0;
        expect(!search(buf).found, "both packets must have a valid rtp header");
    }
    vector<char> large(2 * (2 + 11 * 1024), 0);
    writeFramedRtp(large, 0, kSSRC, 11 * 1024);
    writeFramedRtp(large, 2 + 11 * 1024, kSSRC, 11 * 1024);
    auto ret = search(large, 0, 1000);
    expect(!ret.found && ret.offset == 1000 - 15, "it must not wait for a packet greater than rtpMaxSize");
    expect(!search(large).found, "a packet greater than rtpMaxSize must be rejected");
}

// 4字节的rtp头('$' + 通道号 + 2字节长度)：恢复点必须包含'$'和通道号
// The 4-byte rtp header ('$' + channel + 2 bytes of length): the recovery point must include '$' and the channel
void testSearchInterleaved() {
    for (size_t private_header : { 0, 256 }) {
        const size_t kFrame = private_header + 4 + 30;
        vector<char> buf(5 + kFrame * 2, 0);
        for (size_t offset : { 5 + private_header, 5 + kFrame + private_header }) {
            buf[offset] = '$';
            writeFramedRtp(buf, offset + 2, kSSRC);
        }
        const ssize_t first = 5 + private_header, second = first + kFrame;
        auto ret = search(buf);
        expect(ret.found && ret.interleaved && ret.offset == first, "it should recover from '$'");
        ret = search(buf, first);
        expect(ret.found && ret.interleaved && ret.offset == 0, "it should recover at '$' at the beginning of the buffer");
        // 首包的'$'和通道号已不在缓冲区内，从第二个包恢复
        // '$' and the channel of the first packet are no longer in the buffer, recover from the second one
        for (size_t begin : { first + 1, first + 2 }) {
            ret = search(buf, begin);
            expect(ret.found && ret.interleaved && ret.offset == second - (ssize_t)begin, "it should recover from the next '$'");
        }
        // 数据不够时，保留'$'和通道号
        // Keep '$' and the channel if there is not enough data
        ret = search(buf, 0, first + 4 + 12);
        expect(!ret.found && ret.offset == first, "it should keep '$' of the first packet");
        // 首包的'$'损坏，从第二个包恢复
        // '$' of the first packet is damaged, recover from the second one
        buf[first] = 0;
        ret = search(buf);
        expect(ret.found && ret.interleaved && ret.offset == second, "it should recover from the second packet if '$' of the first one is damaged");
        // 间隔恰好相等但不是'$'，不是rtp
        // The interval happens to be equal, but it is not '$', so it is not rtp
        buf[first] = '$';
        buf[second] = 0;
        expect(!search(buf).found, "'$' of the second packet should be checked");
    }
}

// ---------------- 上下文恢复（真实 RtpSession 状态机） ----------------

constexpr uint32_t kRecoverySSRC = 0x5A6B7C3E;

enum Framing {
    kTwoBytes,   // [2字节长度][rtp]
    kFourBytes,  // ['$'][通道][2字节长度][rtp]
    kEhomeFirst, // 仅首包带256字节私有头，其余同 kFourBytes；rtp头后多一个'\r'
    kEhomeEach,  // 每包都带256字节私有头，其余同 kEhomeFirst
};

// ps_flag: 是否带ps头与system header，填充6字节，system header位于rtp头之后20字节
// ps_flag: whether there are the ps header and the system header, with 6 bytes of stuffing, the system header is 20 bytes after the rtp header
string makeRtp(uint16_t seq, bool ps_flag) {
    // 负载取300字节以上，保证丢弃段之后总有足够数据
    string rtp(320 + seq % 40, 'A');
    fill(rtp.begin(), rtp.begin() + 12, 0);
    rtp[0] = (char)0x80;
    rtp[1] = 96;
    rtp[2] = (char)(seq >> 8);
    rtp[3] = (char)(seq & 0xff);
    for (int i = 0; i < 4; ++i) {
        rtp[8 + i] = (char)(kRecoverySSRC >> (24 - 8 * i));
    }
    if (ps_flag) {
        rtp.replace(32, 4, string("\x00\x00\x01\xbb", 4));
    }
    return rtp;
}

string makeFrame(Framing framing, string rtp, bool first) {
    if (framing == kEhomeFirst || framing == kEhomeEach) {
        rtp.insert(12, "\r");
    }
    string frame;
    if (framing == kEhomeEach || (framing == kEhomeFirst && first)) {
        frame.assign(256, '\0');
        frame[0] = 1;
        frame[2] = 1;
    }
    if (framing != kTwoBytes) {
        frame += string("$\0", 2);
    }
    frame += (char)(rtp.size() >> 8);
    frame += (char)(rtp.size() & 0xff);
    return frame + rtp;
}

class RecoverySession : public RtpSession {
public:
    // has_process: 是否已指定流对象，否则收到首个rtp时才创建；ssrc: 已指定的ssrc，0则未知
    // has_process: whether the process of the stream is specified, otherwise it is created when the first rtp is received; ssrc: the specified ssrc, it is
    // unknown if it is 0
    RecoverySession(bool has_process = true, uint32_t ssrc = 0) : RtpSession(toolkit::Socket::createSocket()) {
        MediaTuple tuple;
        tuple.app = "rtp";
        tuple.stream = "recovery";
        toolkit::mINI ini;
        ini[kVhost] = DEFAULT_VHOST;
        ini[kApp] = tuple.app;
        ini[kStreamID] = tuple.stream;
        ini[kSSRC] = ssrc;
        setParams(ini);
        if (has_process) {
            _rtp_process = RtpProcess::createProcess(tuple);
            setRtpProcess(_rtp_process);
        }
    }

    void feed(const string &data) { onRecv(make_shared<toolkit::BufferString>(data)); }
    size_t cachedSize() { return remainDataSize(); }

    size_t max_len = 0;
    size_t not_rtp = 0;
    vector<string> received;

protected:
    void onRtpPacket(const char *data, size_t len) override {
        max_len = (std::max)(max_len, len);
        not_rtp += !isRtp(data, len);
        auto packets = _rtp_process ? _rtp_process->getPackets() : 0;
        RtpSession::onRtpPacket(data, len);
        if (_rtp_process ? _rtp_process->getPackets() != packets : isRtp(data, len) && len <= 10 * 1024) {
            received.emplace_back(data, len);
        }
    }

private:
    RtpProcess::Ptr _rtp_process;
};

// 先收 5 个正常包，再收一个负载长度非法的 rtp 触发搜索，随后是 residual 字节残留和 20 个正常包，恢复后应全部按序、完整地收到。
// ps_flag: 残留之后的首包是否带 ps system header；segment: tcp 分段大小，0 则每包单独到达
void testRecover(Framing framing, size_t residual, bool ps_flag, size_t segment) {
    auto name = "framing=" + to_string(framing) + " residual=" + to_string(residual) + " ps_flag=" + to_string(ps_flag) + " segment=" + to_string(segment);
    auto session = make_shared<RecoverySession>();
    size_t max_frame = 0;
    vector<string> frames;
    auto add = [&](const string &rtp, bool first) {
        frames.emplace_back(makeFrame(framing, rtp, first));
        max_frame = (std::max)(max_frame, frames.back().size());
    };
    vector<string> expected;
    uint16_t seq = 0;
    for (; seq < 5; ++seq) {
        expected.emplace_back(makeRtp(seq, false));
        add(expected.back(), seq == 0);
    }
    // csrc 个数声明为15但包长不足，RtpTrack 会抛 BadRtpException
    auto bad = makeRtp(seq++, false).substr(0, 40);
    bad[0] = (char)0x8f;
    expected.emplace_back(bad);
    add(bad, false);
    if (residual) {
        frames.emplace_back(residual, '\0');
    }
    for (int i = 0; i < 20; ++i, ++seq) {
        expected.emplace_back(makeRtp(seq, ps_flag && i == 0));
        add(expected.back(), false);
    }

    if (segment) {
        string all;
        for (auto &frame : frames) {
            all += frame;
        }
        for (size_t pos = 0; pos < all.size(); pos += segment) {
            session->feed(all.substr(pos, segment));
        }
    } else {
        for (auto &frame : frames) {
            session->feed(frame);
        }
    }
    expect(session->max_len <= max_frame, name + ": rtp length must not underflow");
    expect(session->received == expected, name + ": all packets should be received after recovery, received: " + to_string(session->received.size()));
}

void testRecoverAfterShortDiscard() {
    for (auto framing : { kTwoBytes, kFourBytes, kEhomeFirst, kEhomeEach }) {
        // 丢弃段 = 残留数据 + 私有头(ehome为256字节)，分别覆盖短于、等于、长于分包偏移量
        for (size_t residual : { 0, 1, 2, 300 }) {
            for (auto ps_flag : { false, true }) {
                for (size_t segment : { 0, 37, 500, 1400, 4096 }) {
                    testRecover(framing, residual, ps_flag, segment);
                }
            }
        }
    }
}

// 负载长度非法，RtpTrack 会抛 BadRtpException 并触发搜索；包头总是2字节，因此4字节头的流此时会被误判为2字节头
// The payload length is invalid, so RtpTrack throws BadRtpException and the search starts. The packet header always has 2 bytes, so a stream with the
// 4-byte header is misjudged as one with the 2-byte header
string makeBadFrame(uint16_t seq) {
    auto rtp = makeRtp(seq, false).substr(0, 40);
    rtp[0] = (char)0x8f;
    return makeFrame(kTwoBytes, rtp, false);
}

// 恢复后再次错位，且残留的是多个被截断的包：搜索途中的位置不得被当成恢复点
void testRecoverAgain(Framing framing) {
    auto session = make_shared<RecoverySession>();
    uint16_t seq = 0;
    // 每次恢复后都要重新识别包头，因此多次重复
    // The packet header has to be recognized again after each recovery, so repeat it several times
    for (int round = 0; round < 5; ++round) {
        session->feed(makeFrame(framing, makeRtp(seq++, false), false));
        session->feed(makeBadFrame(seq++));
        for (int i = 0; round && i < 8; ++i) {
            auto frame = makeFrame(framing, makeRtp(seq++, false), false);
            session->feed(frame.substr(0, frame.size() - 280)); // 长度字段完好但数据被截断
        }
        session->received.clear();
        for (int i = 0; i < 20; ++i) {
            if (i == 5) {
                session->not_rtp = 0;
            }
            session->feed(makeFrame(framing, makeRtp(seq++, false), false));
        }
        expect(session->received.size() >= 15,
               "packets should be received after recovery " + to_string(round) + ", framing=" + to_string(framing));
        expect(session->not_rtp == 0, "the ehome private header should still be recognized after recovery " + to_string(round));
    }
}

// 2字节的长度字段以'$'(0x24)开头时，恢复后不得误判为4字节头
// If the 2-byte length field begins with '$' (0x24), it must not be misjudged as the 4-byte header after the recovery
void testRecoverLengthLikeInterleaved() {
    auto session = make_shared<RecoverySession>();
    uint16_t seq = 0;
    session->feed(makeFrame(kTwoBytes, makeRtp(seq++, false), false));
    session->feed(makeBadFrame(seq++));
    session->received.clear();
    vector<string> expected;
    for (int i = 0; i < 3; ++i) {
        auto rtp = makeRtp(seq++, false);
        rtp.resize(('$' << 8) + 100, 'A');
        session->feed(makeFrame(kTwoBytes, rtp, false));
        expected.emplace_back(rtp);
    }
    expect(session->received == expected, "large packets with the 2-byte header should be received after recovery");
}

// 损坏的原因: 负载长度非法，或包长超过 rtpMaxSize(此时ssrc可能尚未知)
// The reason of the damage: the payload length is invalid, or the packet is greater than rtpMaxSize (the ssrc may be still unknown in this case)
string makeDamagedFrame(Framing framing, uint16_t seq, bool too_large) {
    if (!too_large) {
        return makeBadFrame(seq);
    }
    auto rtp = makeRtp(seq, false);
    rtp.resize(11 * 1024, 'A');
    return makeFrame(framing, rtp, seq == 0);
}

// 残留数据恰好像rtp，且之后的首包是ps关键帧时，不得误判ssrc；system header与rtp头的间隔随填充长度变化
// If the residual data looks like rtp, and the first packet after it is a ps key frame, the ssrc must not be misjudged. The distance between the system header and
// the rtp header depends on the length of the stuffing
void testRecoverFromPs(Framing framing, bool known_ssrc, size_t stuffing) {
    auto name = "framing=" + to_string(framing) + " known_ssrc=" + to_string(known_ssrc) + " stuffing=" + to_string(stuffing);
    auto session = make_shared<RecoverySession>(true, known_ssrc ? kRecoverySSRC : 0);
    session->feed(makeDamagedFrame(framing, 0, true));
    string residual(100, '\0');
    for (size_t i = 0; i < residual.size(); i += 2) {
        residual[i] = (char)0x80;
        residual[i + 1] = 0x60;
    }
    vector<string> expected;
    for (uint16_t seq = 1; seq < 20; ++seq) {
        auto rtp = makeRtp(seq, false);
        if (seq == 1) {
            string ps("\x00\x00\x01\xba\x44\x00\x04\x00\x04\x01\x00\x00\x03", 13);
            ps += (char)(0xf8 | stuffing);
            ps.append(stuffing, (char)0xff);
            ps.append("\x00\x00\x01\xbb", 4);
            rtp.replace(12, ps.size(), ps);
        }
        auto frame = makeFrame(framing, rtp, false);
        session->feed(seq == 1 ? residual + frame : frame);
        expected.emplace_back(rtp);
    }
    expect(session->received == expected, name + ": the ssrc must not be misjudged, received: " + to_string(session->received.size()));
}

// 损坏恰好到首包的包头为止，或首包的包头完好；流对象或ssrc可能尚未确定
// The damage ends exactly in the header of the first packet, or its header is intact; the process or the ssrc may not be known yet
void testRecoverFirstPacket(Framing framing, bool has_process, bool known_ssrc, bool header_damaged) {
    auto name = "framing=" + to_string(framing) + " has_process=" + to_string(has_process) + " known_ssrc=" + to_string(known_ssrc) + " header_damaged=" + to_string(header_damaged);
    auto session = make_shared<RecoverySession>(has_process, known_ssrc ? kRecoverySSRC : 0);
    session->feed(makeDamagedFrame(framing, 0, true));
    vector<string> expected;
    for (uint16_t seq = 1; seq < 20; ++seq) {
        auto rtp = makeRtp(seq, false);
        auto frame = makeFrame(framing, rtp, false);
        if (seq == 1 && header_damaged) {
            // 仅'$'损坏，其他数据完好
            // Only '$' is damaged, the other data is intact
            frame[frame.size() - rtp.size() - (framing == kTwoBytes ? 2 : (framing == kFourBytes ? 4 : 5))] = 0;
        } else {
            expected.emplace_back(rtp);
        }
        session->feed(frame);
    }
    expect(session->received == expected, name + ": all packets with an intact header should be received, received: " + to_string(session->received.size()));
}

// 长时间无法恢复时，缓存必须有上限；之后仍能恢复，即使包头被拆分到多次接收
// If it can not be recovered for a long time, the cached data must be limited; it can still be recovered later, even if the headers are split
void testRecoverAfterGarbage(Framing framing, bool known_ssrc) {
    auto name = "framing=" + to_string(framing) + " known_ssrc=" + to_string(known_ssrc);
    auto session = make_shared<RecoverySession>(true, known_ssrc ? kRecoverySSRC : 0);
    session->feed(makeDamagedFrame(framing, 0, true));
    uint32_t random = 1;
    size_t max_cached = 0;
    for (int i = 0; i < 1000; ++i) {
        string garbage(1000, '\0');
        for (auto &ch : garbage) {
            random = random * 1103515245 + 12345;
            ch = (char)(random >> 16);
        }
        session->feed(garbage);
        max_cached = (std::max)(max_cached, session->cachedSize());
    }
    // 最多保留一个最大的rtp与下一个rtp的包头
    // At most the largest rtp and the header of the next one are kept
    expect(max_cached <= 10 * 1024 + 300, name + ": too much data is cached: " + to_string(max_cached));
    if (known_ssrc) {
        expect(max_cached <= 15, name + ": data without the ssrc should not be kept: " + to_string(max_cached));
    }
    vector<string> expected;
    for (uint16_t seq = 1; seq < 10; ++seq) {
        expected.emplace_back(makeRtp(seq, false));
        for (auto ch : makeFrame(framing, expected.back(), false)) {
            session->feed(string(1, ch));
        }
    }
    expect(session->received == expected, name + ": all packets after the garbage should be received, received: " + to_string(session->received.size()));
}

// 2字节包头的流，开始与恢复后的包长恰为256字节时，不得误判为ehome。char有符号的平台上旧代码也能通过，需加-funsigned-char编译才能重现
// If the packets of a stream with the 2-byte header have exactly 256 bytes at the beginning and after the recovery, it must not be misjudged as ehome.
// The old code also passes if char is signed, it only fails if it is compiled with -funsigned-char
void testLengthLikeEhome() {
    auto session = make_shared<RecoverySession>();
    vector<string> expected;
    for (uint16_t seq = 0; seq < 400; ++seq) {
        if (seq == 200) {
            session->feed(makeBadFrame(seq));
            session->received.clear();
            expected.clear();
            continue;
        }
        auto rtp = makeRtp(seq, false);
        rtp.resize(256);
        rtp[12] = seq % 2 ? '\r' : 'A';
        session->feed(makeFrame(kTwoBytes, rtp, false));
        expected.emplace_back(rtp);
        if (seq == 199 || seq == 399) {
            expect(session->received == expected, "packets of 256 bytes should not be misjudged as ehome");
        }
    }
}

} // namespace

int main() {
    // 搜索过程会打印 Info 日志，状态机用例会打印 Warn 日志，这里只保留错误级别，保持用例输出干净
    toolkit::Logger::Instance().add(std::make_shared<toolkit::ConsoleChannel>("stdout", toolkit::LError));
    // 用例会启动 poller 线程，日志统一由写线程输出，避免多线程同步写日志
    toolkit::Logger::Instance().setWriter(std::make_shared<toolkit::AsyncLogWriter>());
    // 接管推流鉴权且不应答，避免异步创建 muxer
    static int s_tag;
    toolkit::NoticeCenter::Instance().addListener(&s_tag, Broadcast::kBroadcastMediaPublish, [](BroadcastMediaPublishArgs) {});
    try {
        testSearchTwoBytes();
        testSearchInterleaved();
        testRecoverAfterShortDiscard();
        for (auto framing : { kTwoBytes, kFourBytes, kEhomeFirst, kEhomeEach }) {
            testRecoverAgain(framing);
            for (bool known_ssrc : { false, true }) {
                for (size_t stuffing = 0; stuffing < 8; ++stuffing) {
                    testRecoverFromPs(framing, known_ssrc, stuffing);
                }
                for (bool has_process : { false, true }) {
                    testRecoverFirstPacket(framing, has_process, known_ssrc, false);
                    if (framing != kTwoBytes) {
                        testRecoverFirstPacket(framing, has_process, known_ssrc, true);
                    }
                }
                testRecoverAfterGarbage(framing, known_ssrc);
            }
        }
        testRecoverLengthLikeInterleaved();
        testLengthLikeEhome();
        cout << "RtpSession bounds regression tests passed" << endl;
        return 0;
    } catch (const exception &ex) {
        cerr << "FAILED: " << ex.what() << endl;
        return 1;
    }
}
