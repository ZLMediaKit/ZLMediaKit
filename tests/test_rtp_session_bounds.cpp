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
//      以及正常帧仍能成功恢复。前者可捕获“调用侧遗漏回退偏移”的回归。
// Regression tests for RtpSession context-recovery searches. They cover both the scan
// helpers' min_offset behavior and the end-to-end searchBy* results: a bogus match near
// the buffer head must yield nullptr (never a pointer before data), while valid frames
// must still recover. The end-to-end cases catch a caller-side offset regression.

#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#include "Rtp/RtpSession.h"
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

    bool finished = false, searching = true;
    auto ptr = TestAccess::searchBySSRC(data, 64, ssrc, finished, searching);
    expect(ptr == nullptr, "searchBySSRC must reject matches before kSSRCOffset");
    expect(!finished && searching, "searchBySSRC must not mutate search state on failure");
}

// 正常帧仍可恢复: 两个完整的带长度前缀的 RTP 帧，返回帧起始 data。
void testSearchBySSRCLegitRecovery() {
    constexpr uint32_t ssrc = 0x11223344;
    vector<char> buf(64, 0);
    writeFramedRtp(buf, 0, ssrc);
    writeFramedRtp(buf, 32, ssrc); // 帧长 2 + 30 = 32

    bool finished = false, searching = true;
    auto ptr = TestAccess::searchBySSRC(buf.data(), buf.size(), ssrc, finished, searching);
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
    bool finished = false, searching = true;
    auto ptr = TestAccess::searchByPsHeaderFlag(data, 64, ssrc, finished, searching);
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
    bool finished = false, searching = true;
    auto ptr = TestAccess::searchByPsHeaderFlag(buf.data(), buf.size(), ssrc, finished, searching);
    expect(ptr == buf.data(), "searchByPsHeaderFlag should recover the frame start");
    expect(finished && !searching, "searchByPsHeaderFlag should finish searching at the frame start");
    expect(ssrc == expected_ssrc, "searchByPsHeaderFlag should extract ssrc from the RTP header");
}

} // namespace

int main() {
    // 搜索过程会打印 Info 日志，这里只保留警告级别，保持用例输出干净
    toolkit::Logger::Instance().add(std::make_shared<toolkit::ConsoleChannel>("stdout", toolkit::LWarn));
    try {
        testFindSSRCRewindSafety();
        testFindPsHeaderFlagRewindSafety();
        testSearchBySSRCRejectsHeadMatch();
        testSearchBySSRCLegitRecovery();
        testSearchByPsHeaderFlagRejectsHeadMatch();
        testSearchByPsHeaderFlagLegitRecovery();
        cout << "RtpSession bounds regression tests passed" << endl;
        return 0;
    } catch (const exception &ex) {
        cerr << "FAILED: " << ex.what() << endl;
        return 1;
    }
}
