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
//    只有连续的三个包以相同格式的包头相接时才能恢复，无用的数据必须丢弃。
// 2) 真实 RtpSession 状态机：搜索得到的丢弃段比分包偏移量(2/4/260)更短时，长度不得下溢，且后续正常 rtp 必须能继续收到；
//    恢复后再次错位也必须能恢复。覆盖2字节、4字节('$')和ehome的包头，以及不同的tcp分段。
// 3) 残留数据恰好像rtp、首包被截断或包头也损坏、夹杂rtcp或其他ssrc、尚无ssrc或流对象、长时间无法恢复时，不得误判包头格式与ssrc，也不得缓存过多数据。
// Regression tests for the recovery of the tcp context in RtpSession
// 1) searchRtp: if there is a bogus match near the head of the buffer or not enough data, the returned position must be inside the buffer, and no data outside of
//    it may be read (it used to be a heap out-of-bounds read, CWE-125). It only recovers if three packets follow each other with the same header format, and useless data must
//    be discarded.
// 2) A real RtpSession: a discarded segment shorter than the framing offset (2/4/260) must not underflow the length, later packets must still be received, and
//    the session must recover again when the context is lost a second time. They cover the 2-byte, 4-byte ('$') and ehome headers and different tcp segments.
// 3) If the residual data looks like rtp, the first packet is cut off or its header is damaged as well, there are rtcp packets or another ssrc, there is no ssrc or
//    process yet, or it can not be recovered for a long time, the header format and the ssrc must not be misjudged, and not too much data may be cached.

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

    // 帧长 2 + 30 = 32
    // The size of a frame is 2 + 30 = 32
    for (uint32_t ssrc : { kSSRC, 0u }) {
        vector<char> buf(5 + 32 * 3, 0);
        for (int i = 0; i < 3; ++i) {
            writeFramedRtp(buf, 5 + 32 * i, kSSRC);
        }
        auto ret = search(buf, 0, SIZE_MAX, ssrc);
        expect(ret.found && !ret.interleaved && ret.offset == 5, "it should recover from the first packet");
        // 第三个包的rtp头到达后就可以恢复，在此之前等待更多数据，且必须保留第一个包
        // It can recover as soon as the rtp header of the third packet has arrived, before that it waits for more data and has to keep the first packet
        ret = search(buf, 5, 5 + 64 + 14, ssrc);
        expect(ret.found && ret.offset == 0, "it should recover at the beginning of the buffer");
        for (size_t end = 5 + 14; end < 5 + 64 + 14; ++end) {
            ret = search(buf, 0, end, ssrc);
            expect(!ret.found && ret.offset <= 5 && ret.offset >= 3, "it should wait for the third packet and keep the first one");
        }
    }

    // 首包的负载恰好像另一个rtp，两者都需等待更多数据时，必须保留首包
    // If the payload of the first packet looks like another rtp, and both of them need more data, the first packet must be kept
    vector<char> nested(3 * (2 + 300), 0);
    for (int i = 0; i < 3; ++i) {
        writeFramedRtp(nested, 302 * i, kSSRC, 300);
    }
    writeFramedRtp(nested, 100, kSSRC, 100);
    auto waiting = search(nested, 0, 150);
    expect(!waiting.found && waiting.offset == 0, "it should keep the first position which can not be judged yet");
    expect(search(nested).found && search(nested).offset == 0, "it should recover from the first packet");

    // 三个包中须有两个是相同ssrc的rtp，另一个可以是其他ssrc的rtp或rtcp
    // Two of the three packets must be rtp packets with the same ssrc, the other one may be an rtp packet with another ssrc or an rtcp packet
    vector<char> buf(32 * 3, 0);
    auto reset = [&](uint32_t ssrc0, uint32_t ssrc1, uint32_t ssrc2) {
        fill(buf.begin(), buf.end(), 0);
        writeFramedRtp(buf, 0, ssrc0);
        writeFramedRtp(buf, 32, ssrc1);
        writeFramedRtp(buf, 64, ssrc2);
    };
    for (size_t other : { 32, 64 }) {
        for (int payload_type : { 97, 200 }) {
            reset(kSSRC, kSSRC, kSSRC);
            writeU32BE(buf, other + 10, kSSRC + 1);
            buf[other + 3] = (char)payload_type;
            for (uint32_t ssrc : { kSSRC, 0u }) {
                auto ret = search(buf, 0, SIZE_MAX, ssrc);
                expect(ret.found && ret.offset == 0, "one of the following packets may be rtcp or have another ssrc");
            }
        }
    }
    reset(kSSRC, kSSRC + 1, kSSRC + 1);
    expect(!search(buf).found && !search(buf, 0, SIZE_MAX, 0).found, "three packets without another one of the same ssrc must be rejected");
    reset(kSSRC, kSSRC, kSSRC);
    expect(!search(buf, 0, SIZE_MAX, kSSRC + 2).found, "packets with another ssrc must be rejected");

    // rtp头无效、长度不吻合、长度小于rtp头、长度超过 rtpMaxSize 时不是恢复点
    // It is not a recovery point if an rtp header is invalid, or a length does not match, is less than the rtp header or greater than rtpMaxSize
    for (size_t damaged : { 0, 32, 64 }) {
        reset(kSSRC, kSSRC, kSSRC);
        buf[damaged + 2] = 0;
        expect(!search(buf).found, "all packets must have a valid rtp header");
    }
    for (size_t damaged : { 0, 32 }) {
        reset(kSSRC, kSSRC, kSSRC);
        buf[damaged + 1] = 29;
        expect(!search(buf).found, "a wrong length must be rejected");
    }
    // 首包的长度小于rtp头，其ssrc的后两个字节同时是下一个包的长度字段
    // The length of the first packet is less than the rtp header, the last two bytes of its ssrc are the length field of the next packet as well
    constexpr uint32_t kOverlapped = 0x1122001e;
    reset(0, 0, 0);
    writeFramedRtp(buf, 0, kOverlapped, 10);
    writeFramedRtp(buf, 12, kOverlapped);
    writeFramedRtp(buf, 44, kOverlapped);
    expect(!search(buf, 0, 44 + 14, kOverlapped).found, "a length less than the rtp header must be rejected");
    // 第二个包的长度小于最短的rtcp，其ssrc的第二个字节同时是下一个包的rtp头
    // The length of the second packet is less than the shortest rtcp packet, the second byte of its ssrc is the rtp header of the next packet as well
    constexpr uint32_t kOverlappedHeader = 0x11803344;
    reset(kOverlappedHeader, kOverlappedHeader, 0);
    buf[32 + 1] = 7;
    expect(!search(buf, 0, SIZE_MAX, kOverlappedHeader).found, "a length less than the shortest rtcp packet must be rejected");
    vector<char> large(3 * (2 + 11 * 1024), 0);
    for (int i = 0; i < 3; ++i) {
        writeFramedRtp(large, i * (2 + 11 * 1024), kSSRC, 11 * 1024);
    }
    auto ret = search(large, 0, 1000);
    expect(!ret.found && ret.offset == 1000 - 15, "it must not wait for a packet greater than rtpMaxSize");
    expect(!search(large).found, "a packet greater than rtpMaxSize must be rejected");
    // 首包正常而第二个包超长时，已知的ssrc也相同才能恢复；第二个包是其他ssrc或ssrc未知时，不足以确认
    // If the first packet is normal and the second one is too large, it can only recover if both have the known ssrc; it is not enough to confirm it if the second
    // one has another ssrc or the ssrc is unknown
    reset(kSSRC, kSSRC, 0);
    writeFramedRtp(buf, 32, kSSRC, 11 * 1024);
    ret = search(buf);
    expect(ret.found && ret.offset == 0, "it should recover from a normal packet followed by one greater than rtpMaxSize");
    expect(!search(buf, 0, SIZE_MAX, 0).found, "it must not recover from a packet greater than rtpMaxSize if the ssrc is unknown");
    writeFramedRtp(buf, 32, kSSRC + 1, 11 * 1024);
    expect(!search(buf).found, "it must not recover from a packet greater than rtpMaxSize with another ssrc");
}

// 4字节的rtp头('$' + 通道号 + 2字节长度)：恢复点必须包含'$'和通道号
// The 4-byte rtp header ('$' + channel + 2 bytes of length): the recovery point must include '$' and the channel
void testSearchInterleaved() {
    for (size_t private_header : { 0, 256 }) {
        const size_t kFrame = private_header + 4 + 30;
        vector<char> buf(5 + kFrame * 4, 0);
        // 各包的'$'的位置
        // The position of '$' of each packet
        vector<size_t> begins;
        for (int i = 0; i < 4; ++i) {
            begins.emplace_back(5 + kFrame * i + private_header);
            buf[begins[i]] = '$';
            writeFramedRtp(buf, begins[i] + 2, kSSRC);
            if (private_header) {
                buf[begins[i] - private_header] = 1;
                buf[begins[i] - private_header + 2] = 1;
            }
        }
        const size_t first = begins[0], second = begins[1], third_header_end = begins[2] + 4 + 12;
        auto ret = search(buf);
        expect(ret.found && ret.interleaved && ret.offset == (ssize_t)first, "it should recover from '$'");
        ret = search(buf, first, third_header_end);
        expect(ret.found && ret.interleaved && ret.offset == 0, "it should recover at '$' at the beginning of the buffer");
        // 数据不够时，保留'$'和通道号
        // Keep '$' and the channel if there is not enough data
        for (size_t end : { first + 4 + 12, second + 4 + 12, third_header_end - 1 }) {
            ret = search(buf, 0, end);
            expect(!ret.found && ret.offset == (ssize_t)first, "it should keep '$' of the first packet");
        }
        // 首包的'$'和通道号已不在缓冲区内，从第二个包恢复
        // '$' and the channel of the first packet are no longer in the buffer, recover from the second one
        for (size_t begin : { first + 1, first + 2 }) {
            ret = search(buf, begin);
            expect(ret.found && ret.interleaved && ret.offset == (ssize_t)(second - begin), "it should recover from the next '$'");
        }
        // 首包的'$'损坏，从第二个包恢复；其他包的'$'损坏时，没有连续的三个包
        // '$' of the first packet is damaged, recover from the second one. If '$' of another packet is damaged, there are no three packets in a row
        for (int i = 0; i < 3; ++i) {
            buf[begins[i]] = 0;
            ret = search(buf);
            expect(i ? !ret.found : (ret.found && ret.interleaved && ret.offset == (ssize_t)second), "'$' of each packet should be checked");
            buf[begins[i]] = '$';
        }
        // 间隔与ehome私有头相同，但分包时不会将其识别为私有头
        // The distance is the same as with the ehome private header, but the splitter would not recognize it
        for (int i = 1; private_header && i < 3; ++i) {
            buf[begins[i] - private_header] = 0;
            expect(!search(buf, 0, third_header_end).found, "the ehome private header should be checked");
            buf[begins[i] - private_header] = 1;
        }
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
    // 短于rtp头的是rtcp
    // A packet shorter than the rtp header is rtcp
    if ((framing == kEhomeFirst || framing == kEhomeEach) && rtp.size() >= 12) {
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

// 2字节的长度字段以'$'(0x24)开头，或负载全是'$'时，恢复后不得误判为4字节头
// If the 2-byte length field begins with '$' (0x24), or the payload consists of '$', it must not be misjudged as the 4-byte header after the recovery
void testRecoverLikeInterleaved(size_t rtp_size, char payload) {
    auto session = make_shared<RecoverySession>();
    uint16_t seq = 0;
    session->feed(makeFrame(kTwoBytes, makeRtp(seq++, false), false));
    session->feed(makeBadFrame(seq++));
    session->received.clear();
    vector<string> expected;
    for (int i = 0; i < 3; ++i) {
        auto rtp = makeRtp(seq++, false).substr(0, 12);
        rtp.resize(rtp_size, payload);
        session->feed(makeFrame(kTwoBytes, rtp, false));
        expected.emplace_back(rtp);
    }
    expect(session->received == expected, "packets with the 2-byte header should be received after recovery, size=" + to_string(rtp_size));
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

// 首包的包头完好但末尾被截断：其长度之后可能恰好落在后面某个包上，不得因此误判包头格式。之后的包必须全部收到
// The header of the first packet is intact, but its end is cut off: its length may happen to end before one of the later packets, and the header format must not be
// misjudged from this. All packets after it must be received
void testRecoverTruncated(Framing framing) {
    for (size_t cut = 1;; ++cut) {
        auto session = make_shared<RecoverySession>();
        session->feed(makeDamagedFrame(framing, 0, true));
        auto frame = makeFrame(framing, makeRtp(1, false), false);
        if (cut >= frame.size()) {
            return;
        }
        session->feed(frame.substr(0, frame.size() - cut));
        vector<string> expected;
        for (uint16_t seq = 2; seq < 12; ++seq) {
            expected.emplace_back(makeRtp(seq, false));
            session->feed(makeFrame(framing, expected.back(), false));
        }
        expect(session->received == expected, "framing=" + to_string(framing) + " cut=" + to_string(cut)
                   + ": all packets after the one cut off should be received, received: " + to_string(session->received.size()));
    }
}

// 各rtp之间都夹杂rtcp或其他ssrc的rtp，rtcp最短为8字节(没有报告块的rr)
// There is an rtcp packet or an rtp packet with another ssrc between all rtp packets, the shortest rtcp packet has 8 bytes (an rr without any report block)
void testRecoverMixed(Framing framing, int payload_type, size_t size, int rtp_count) {
    auto name = "framing=" + to_string(framing) + " payload_type=" + to_string(payload_type) + " size=" + to_string(size) + " rtp_count=" + to_string(rtp_count);
    auto session = make_shared<RecoverySession>();
    vector<string> expected;
    for (uint16_t seq = 0; seq < 20; ++seq) {
        expected.emplace_back(makeRtp(seq, false));
        session->feed(makeFrame(framing, expected.back(), seq == 0));
        if (seq % rtp_count == 0) {
            auto other = makeRtp(seq, false).substr(0, 28);
            other[1] = (char)payload_type;
            other[11] = 0;
            other.resize(size);
            session->feed(makeFrame(framing, other, false));
        }
        if (seq == 5) {
            session->feed(makeBadFrame(seq));
            session->feed("residual data");
        }
    }
    // 损坏的包也计入收到的包，它的包头是完好的
    // The damaged packet counts as received as well, its header is intact
    expected.insert(expected.begin() + 6, makeBadFrame(5).substr(2));
    expect(session->received == expected, name + ": all packets should be received, received: " + to_string(session->received.size()));
}

// 每隔一个或两个正常包就有一个超过rtpMaxSize的包时，正常包必须全部收到
// If there is a packet greater than rtpMaxSize after each normal packet or after every two of them, all normal packets must be received
void testRecoverTooLarge(Framing framing, int normal_count) {
    auto name = "framing=" + to_string(framing) + " normal_count=" + to_string(normal_count);
    auto session = make_shared<RecoverySession>();
    vector<string> expected;
    for (uint16_t seq = 0; seq < 20; ++seq) {
        expected.emplace_back(makeRtp(seq, false));
        session->feed(makeFrame(framing, expected.back(), seq == 0));
        if (seq % normal_count == 0) {
            session->feed(makeDamagedFrame(framing, 100 + seq, true));
        }
    }
    // 最后需要后续的包才能确认恢复点
    // The packets after the last one are needed to confirm the recovery point
    session->feed(makeFrame(framing, makeRtp(20, false), false) + makeFrame(framing, makeRtp(21, false), false));
    session->received.resize((std::min)(session->received.size(), expected.size()));
    expect(session->received == expected, name + ": all normal packets should be received, received: " + to_string(session->received.size()));
}

// 第三个包的rtp头一到达，前两个包就必须交付，不能等到之后再收到数据
// The first two packets must be delivered as soon as the rtp header of the third one has arrived, without waiting for any further data
void testRecoverDelivery(Framing framing, size_t residual) {
    auto name = "framing=" + to_string(framing) + " residual=" + to_string(residual);
    auto session = make_shared<RecoverySession>();
    session->feed(makeDamagedFrame(framing, 0, true));
    session->feed(string(residual, '\0'));
    vector<string> expected { makeRtp(1, false), makeRtp(2, false) };
    auto third = makeFrame(framing, makeRtp(3, false), false);
    third.resize(third.size() - makeRtp(3, false).size() - (framing == kEhomeFirst || framing == kEhomeEach) + 12);
    session->feed(makeFrame(framing, expected[0], false) + makeFrame(framing, expected[1], false) + third.substr(0, third.size() - 1));
    expect(session->received.empty(), name + ": it should wait for the rtp header of the third packet");
    session->feed(third.substr(third.size() - 1));
    expect(session->received == expected, name + ": the packets should be delivered at once, received: " + to_string(session->received.size()));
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
    // 最多保留两个最大的rtp与第三个的包头，包头可能带ehome私有头
    // At most two of the largest rtp packets and the header of the third one are kept, the headers may include the ehome private header
    expect(max_cached <= 2 * (10 * 1024 + 260) + 16, name + ": too much data is cached: " + to_string(max_cached));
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
            testRecoverTruncated(framing);
            for (size_t residual : { 0, 5 }) {
                testRecoverDelivery(framing, residual);
            }
            for (int rtp_count : { 1, 2 }) {
                testRecoverMixed(framing, 97, 28, rtp_count);
                testRecoverMixed(framing, 200, 28, rtp_count);
                testRecoverMixed(framing, 201, 8, rtp_count);
                testRecoverTooLarge(framing, rtp_count);
            }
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
        for (size_t rtp_size : { 300, ('$' << 8) + 100 }) {
            for (char payload : { 'A', '$' }) {
                testRecoverLikeInterleaved(rtp_size, payload);
            }
        }
        testLengthLikeEhome();
        cout << "RtpSession bounds regression tests passed" << endl;
        return 0;
    } catch (const exception &ex) {
        cerr << "FAILED: " << ex.what() << endl;
        return 1;
    }
}
