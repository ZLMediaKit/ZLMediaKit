/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

// RtpSession 上下文恢复搜索边界回归用例
// 覆盖: findSSRC / findPsHeaderFlag 曾被从 offset 2 开始扫描，而调用方减去固定偏移
// (kSSRCOffset=10 / kPSHeaderOffset=34) 回退读取 RTP 头，导致堆前置越界读 (CWE-125)。
// 现在搜索偏移内聚在 searchBySSRC / searchByPsHeaderFlag 内部，测试同时覆盖：
//   1) 底层 findSSRC / findPsHeaderFlag 的 min_offset 行为；
//   2) 上层 searchBy* 在伪匹配位于缓冲区前部时返回 nullptr（而非 data 之前的指针），
//      以及正常帧仍能成功恢复。前者可捕获“调用侧遗漏回退偏移”的回归；
//   3) 真实 RtpSession 状态机：搜索得到的丢弃段比分包偏移量(2/4/260)更短时，
//      长度不得下溢，且后续正常 rtp 必须能继续收到；恢复后再次错位也必须能恢复。
//      覆盖2字节、4字节('$')和ehome的包头，以及不同的tcp分段。
// Regression tests for RtpSession context-recovery searches. They cover both the scan
// helpers' min_offset behavior and the end-to-end searchBy* results: a bogus match near
// the buffer head must yield nullptr (never a pointer before data), while valid frames
// must still recover. The end-to-end cases catch a caller-side offset regression.
// The session cases feed a real RtpSession: a discarded segment shorter than the framing
// offset (2/4/260) must not underflow the length, later packets must still be received, and the
// session must recover again when the context is lost a second time. They cover the 2-byte, 4-byte ('$')
// and ehome headers and different tcp segments.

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

// 通过派生类暴露受保护的静态辅助函数，无需构造 RtpSession 实例
class TestAccess : public RtpSession {
public:
    using RtpSession::findSSRC;
    using RtpSession::findPsHeaderFlag;
    using RtpSession::searchBySSRC;
    using RtpSession::searchByPsHeaderFlag;
};

void writeU32BE(vector<char> &buf, size_t offset, uint32_t value) {
    buf[offset] = (char)((value >> 24) & 0xff);
    buf[offset + 1] = (char)((value >> 16) & 0xff);
    buf[offset + 2] = (char)((value >> 8) & 0xff);
    buf[offset + 3] = (char)(value & 0xff);
}

void writePSFlag(vector<char> &buf, size_t offset) {
    buf[offset] = 0;
    buf[offset + 1] = 0;
    buf[offset + 2] = 1;
    buf[offset + 3] = (char)0xbb;
}

// 前置可控区长度。把 data 指向大缓冲区中部，使旧实现回退读取落在可控内存中：
// 既不依赖 ASan，又能让旧实现稳定地返回 data 之前的非空指针，从而确定性暴露回归。
constexpr size_t kGuard = 64;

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

// ---------------- 底层扫描函数 ----------------

// 修复后第一个 SSRC 必须从 kSSRCOffset(10) 起搜索，跳过 offset 2..9 的伪匹配，
// 保证调用方减去 10 后指针仍落在缓冲区内。
void testFindSSRCRewindSafety() {
    constexpr uint32_t ssrc = 0x11223344;
    vector<char> buf(64, 0);
    writeU32BE(buf, 2, ssrc);  // 攻击者放在 offset 2 的伪匹配
    writeU32BE(buf, 12, ssrc); // 合法位置: 回退 10 字节后恰好是帧起始

    auto ptr = TestAccess::findSSRC(buf.data(), (ssize_t)buf.size(), ssrc, 10);
    expect(ptr == buf.data() + 12, "findSSRC(min_offset=10) should skip the early match");

    // 默认 min_offset=2 仍保留旧行为，供第二次 SSRC 搜索使用
    ptr = TestAccess::findSSRC(buf.data(), (ssize_t)buf.size(), ssrc, 2);
    expect(ptr == buf.data() + 2, "findSSRC(min_offset=2) should keep legacy behavior");

    // 全零缓冲区搜索 ssrc=0: 最小偏移必须被尊重
    vector<char> zeros(64, 0);
    ptr = TestAccess::findSSRC(zeros.data(), (ssize_t)zeros.size(), 0, 10);
    expect(ptr == zeros.data() + 10, "findSSRC should honor min_offset even for ssrc=0");

    // 缓冲区短于 min_offset 时不得返回任何匹配
    vector<char> tiny(12, 0);
    writeU32BE(tiny, 2, ssrc);
    ptr = TestAccess::findSSRC(tiny.data(), (ssize_t)tiny.size(), ssrc, 10);
    expect(ptr == nullptr, "findSSRC should return nullptr when buffer is too short");
}

// 修复后 PS system header flag 必须从 kPSHeaderOffset(34) 起搜索，
// 保证调用方减去 34 后 rtp_ptr 落在缓冲区内。
void testFindPsHeaderFlagRewindSafety() {
    vector<char> buf(80, 0);
    writePSFlag(buf, 2);  // 伪匹配，回退 34 字节会越界
    writePSFlag(buf, 40); // 合法位置: 回退 34 字节后 rtp_ptr = data+6

    auto ptr = TestAccess::findPsHeaderFlag(buf.data(), (ssize_t)buf.size(), 34);
    expect(ptr == buf.data() + 40, "findPsHeaderFlag(min_offset=34) should skip the early match");

    ptr = TestAccess::findPsHeaderFlag(buf.data(), (ssize_t)buf.size(), 2);
    expect(ptr == buf.data() + 2, "findPsHeaderFlag(min_offset=2) should keep legacy behavior");

    // 只有 offset 2 处的伪匹配时，新搜索必须失败而非返回越界指针
    vector<char> only_early(64, 0);
    writePSFlag(only_early, 2);
    ptr = TestAccess::findPsHeaderFlag(only_early.data(), (ssize_t)only_early.size(), 34);
    expect(ptr == nullptr, "findPsHeaderFlag should reject buffers whose only match is before min_offset");
}

// ---------------- 上层搜索（端到端） ----------------

// 变体 (a): 缓冲区前部（offset 2）出现 SSRC 伪匹配时，searchBySSRC 必须返回 nullptr，
// 而不能回退到 data - 8 去读取长度字段。
void testSearchBySSRCRejectsHeadMatch() {
    constexpr uint32_t ssrc = 0x11223344;
    vector<char> storage(kGuard + 64, 0);
    char *data = storage.data() + kGuard;
    // data-8/data-7 为 0，旧实现读到的 rtp_len=0，随后会在 data+6 找到第二个 ssrc，
    // 于是返回 data-8（非空且越界）；修复后从 kSSRCOffset(10) 起搜，找不到任何匹配。
    writeU32BE(storage, kGuard + 2, ssrc); // 伪匹配位于 offset 2
    writeU32BE(storage, kGuard + 6, ssrc); // 供旧实现凑出 ssrc_offset == rtp_len + 4

    bool finished = false, searching = true, interleaved = false;
    auto ptr = TestAccess::searchBySSRC(data, 64, ssrc, finished, searching, interleaved);
    expect(ptr == nullptr, "searchBySSRC must reject matches before kSSRCOffset");
    expect(!finished && searching, "searchBySSRC must not mutate search state on failure");
}

// 正常帧仍可恢复: 两个完整的带长度前缀的 RTP 帧，返回帧起始 data。
void testSearchBySSRCLegitRecovery() {
    constexpr uint32_t ssrc = 0x11223344;
    vector<char> buf(64, 0);
    writeFramedRtp(buf, 0, ssrc);
    writeFramedRtp(buf, 32, ssrc); // 帧长 2 + 30 = 32

    bool finished = false, searching = true, interleaved = false;
    auto ptr = TestAccess::searchBySSRC(buf.data(), buf.size(), ssrc, finished, searching, interleaved);
    expect(ptr == buf.data(), "searchBySSRC should recover the first frame start");
    expect(finished && !searching, "searchBySSRC should finish searching at the frame start");
}

// 变体 (b): 缓冲区前部（offset 2）出现 PS system header flag 时，searchByPsHeaderFlag
// 必须返回 nullptr，且不得用越界读到的值覆盖 ssrc。
void testSearchByPsHeaderFlagRejectsHeadMatch() {
    vector<char> storage(kGuard + 64, 0);
    char *data = storage.data() + kGuard;
    // 旧实现会把 data-32 当帧起始并返回（非空且越界），同时读取 data-30..data-27；
    // 这些地址都落在前置可控区内，不会崩溃，因此本断言可在普通构建下确定性捕获回归。
    writePSFlag(storage, kGuard + 2); // 伪匹配位于 offset 2

    uint32_t ssrc = 0xDEADBEEF;
    bool finished = false, searching = true, interleaved = false;
    auto ptr = TestAccess::searchByPsHeaderFlag(data, 64, ssrc, finished, searching, interleaved);
    expect(ptr == nullptr, "searchByPsHeaderFlag must reject matches before kPSHeaderOffset");
    expect(ssrc == 0xDEADBEEF, "searchByPsHeaderFlag must not overwrite ssrc on failure");
    expect(!finished && searching, "searchByPsHeaderFlag must not mutate search state on failure");
}

// 正常帧仍可恢复: PS system header flag 位于 offset 34，回退后是帧起始，
// 且应正确提取 SSRC 并停止搜索。
void testSearchByPsHeaderFlagLegitRecovery() {
    constexpr uint32_t expected_ssrc = 0x11223344;
    vector<char> buf(64, 0);
    // 帧起始 data: [0..1]长度字段, [2..13]RTP头, SSRC 在 data+10
    writeFramedRtp(buf, 0, expected_ssrc);
    writePSFlag(buf, 34); // PS system header 恰好位于 kPSHeaderOffset

    uint32_t ssrc = 0;
    bool finished = false, searching = true, interleaved = false;
    auto ptr = TestAccess::searchByPsHeaderFlag(buf.data(), buf.size(), ssrc, finished, searching, interleaved);
    expect(ptr == buf.data(), "searchByPsHeaderFlag should recover the frame start");
    expect(finished && !searching, "searchByPsHeaderFlag should finish searching at the frame start");
    expect(ssrc == expected_ssrc, "searchByPsHeaderFlag should extract ssrc from the RTP header");
}

// 4字节的rtp头('$' + 通道号 + 2字节长度)：恢复点必须包含'$'和通道号
// The 4-byte rtp header ('$' + channel + 2 bytes of length): the recovery point must include '$' and the channel
void testSearchInterleaved() {
    constexpr uint32_t ssrc = 0x11223344;
    constexpr size_t kFrame = 4 + 30;
    auto write = [](vector<char> &buf, size_t offset) {
        buf[offset] = '$';
        writeFramedRtp(buf, offset + 2, ssrc);
    };
    auto search = [](const vector<char> &buf, size_t begin, bool &finished, bool &searching, bool &interleaved) {
        finished = interleaved = false;
        searching = true;
        return TestAccess::searchBySSRC(buf.data() + begin, buf.size() - begin, ssrc, finished, searching, interleaved);
    };
    bool finished, searching, interleaved;

    vector<char> buf(5 + kFrame * 2, 0);
    write(buf, 5);
    write(buf, 5 + kFrame);
    auto ptr = search(buf, 0, finished, searching, interleaved);
    expect(ptr == buf.data() + 5 && finished && searching && interleaved, "searchBySSRC should recover from '$'");
    ptr = search(buf, 5, finished, searching, interleaved);
    expect(ptr == buf.data() + 5 && finished && !searching && interleaved, "searchBySSRC should finish searching at '$'");
    // 首包的'$'和通道号已不在缓冲区内，从第二个包恢复
    // '$' and the channel of the first packet are no longer in the buffer, recover from the second one
    for (size_t begin : { 6, 7 }) {
        ptr = search(buf, begin, finished, searching, interleaved);
        expect(ptr == buf.data() + 5 + kFrame && finished && searching && interleaved, "searchBySSRC should recover from the next '$'");
    }
    // 间隔恰好相等但不是'$'，不是rtp
    // The interval happens to be equal, but it is not '$', so it is not rtp
    buf[5 + kFrame] = 0;
    ptr = search(buf, 0, finished, searching, interleaved);
    expect(ptr && !finished && searching && !interleaved, "searchBySSRC should check '$'");

    // 第一个ssrc不是rtp，继续搜索时要保留第二个包的'$'
    // The first ssrc is not rtp; '$' of the second packet must be kept when the search goes on
    vector<char> residual(20 + kFrame, 0);
    writeU32BE(residual, 10, ssrc);
    write(residual, 20);
    ptr = search(residual, 0, finished, searching, interleaved);
    expect(ptr == residual.data() + 20 && !finished && searching, "searchBySSRC should keep '$' of the next packet");
    // 两个ssrc相邻时也必须向前推进，否则会进入死循环
    // It must advance even if the two ssrcs are adjacent, otherwise it will enter an infinite loop
    vector<char> adjacent(32, 0);
    writeU32BE(adjacent, 10, ssrc);
    writeU32BE(adjacent, 14, ssrc);
    ptr = search(adjacent, 0, finished, searching, interleaved);
    expect(ptr > adjacent.data() && !finished && searching, "searchBySSRC must advance");

    // 通过ps头恢复；第一个flag推算出的位置不是rtp，应跳过
    // Recover by the ps header; the position deduced from the first flag is not rtp, so it should be skipped
    vector<char> ps(80 + kFrame + 10, 0);
    writePSFlag(ps, 40);
    write(ps, 80);
    writePSFlag(ps, 80 + 2 + 34);
    auto search_ps = [&](size_t begin, uint32_t &found_ssrc) {
        finished = interleaved = false;
        searching = true;
        return TestAccess::searchByPsHeaderFlag(ps.data() + begin, ps.size() - begin, found_ssrc, finished, searching, interleaved);
    };
    uint32_t found_ssrc = 0;
    ptr = search_ps(0, found_ssrc);
    expect(ptr == ps.data() + 80 && finished && searching && interleaved, "searchByPsHeaderFlag should recover from '$'");
    expect(found_ssrc == ssrc, "searchByPsHeaderFlag should get the ssrc after '$'");
    // '$'和通道号不在缓冲区内时，不得读取缓冲区之前的数据；已知ssrc时等待下一个rtp
    // If '$' and the channel are not in the buffer, the data before the buffer must not be read; if the ssrc is known, wait for the next rtp
    for (size_t begin : { 81, 82 }) {
        found_ssrc = 0;
        ptr = search_ps(begin, found_ssrc);
        expect(ptr == ps.data() + 82 && finished && !interleaved, "searchByPsHeaderFlag must not read before the buffer");
        ptr = search_ps(begin, found_ssrc);
        expect(!ptr && !finished && searching, "searchByPsHeaderFlag should wait if the header is unknown");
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
    RecoverySession() : RtpSession(toolkit::Socket::createSocket()) {
        MediaTuple tuple;
        tuple.app = "rtp";
        tuple.stream = "recovery";
        _rtp_process = RtpProcess::createProcess(tuple);
        setRtpProcess(_rtp_process);
    }

    void feed(const string &data) { onRecv(make_shared<toolkit::BufferString>(data)); }

    size_t max_len = 0;
    size_t not_rtp = 0;
    vector<string> received;

protected:
    void onRtpPacket(const char *data, size_t len) override {
        max_len = (std::max)(max_len, len);
        not_rtp += !isRtp(data, len);
        auto packets = _rtp_process->getPackets();
        RtpSession::onRtpPacket(data, len);
        if (_rtp_process->getPackets() != packets) {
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
        testFindSSRCRewindSafety();
        testFindPsHeaderFlagRewindSafety();
        testSearchBySSRCRejectsHeadMatch();
        testSearchBySSRCLegitRecovery();
        testSearchByPsHeaderFlagRejectsHeadMatch();
        testSearchByPsHeaderFlagLegitRecovery();
        testSearchInterleaved();
        testRecoverAfterShortDiscard();
        for (auto framing : { kTwoBytes, kFourBytes, kEhomeFirst, kEhomeEach }) {
            testRecoverAgain(framing);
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
