/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

// 根据pts生成dts的回归用例
// 覆盖: B帧个数中途变化、从任意一帧开始、时间戳回退后，dts应在几组画面内恢复正常，否则dts来回跳变，时间戳会一直快进；没有B帧的流不受偶尔跳变的影响。
// Regression test for generating dts from pts: the dts should recover in a few groups of pictures if the number of B-frames changes, if the stream starts at
// any frame, or after the timestamp goes back, otherwise the dts jumps back and forth and the timestamps run too fast forever; streams without B-frames are
// not affected by occasional jumps of the timestamp.

#include <algorithm>
#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#include "Common/Stamp.h"

using namespace std;
using namespace mediakit;

namespace {

const int kInterval = 40;

void check(bool ok, const string &err) {
    if (!ok) {
        throw runtime_error(err);
    }
}

// 追加一组画面的pts(解码顺序)，P帧在最前面，最后才显示；pyramid时中间的B帧先解码
// Append the pts of a group of pictures in decoding order. The P-frame is the first one but displayed last, and the middle B-frame is decoded first if pyramid
void addGroup(vector<uint64_t> &pts, uint64_t &start, int b_frames, bool pyramid = false) {
    vector<int> order;
    order.emplace_back(b_frames + 1);
    auto middle = pyramid ? (b_frames + 1) / 2 : 0;
    if (middle) {
        order.emplace_back(middle);
    }
    for (int i = 1; i <= b_frames; ++i) {
        if (i != middle) {
            order.emplace_back(i);
        }
    }
    for (auto i : order) {
        pts.emplace_back(start + i * kInterval);
    }
    start += (b_frames + 1) * kInterval;
}

// 同一画面有多个slice时，pts相同，dts也应相同
// If a picture has multiple slices, they have the same pts and should have the same dts
uint64_t getDts(DtsGenerator &generator, uint64_t pts, const string &pos) {
    uint64_t dts, slice_dts;
    generator.getDts(pts, dts);
    generator.getDts(pts, slice_dts);
    check(dts <= pts, pos + ", the dts is greater than the pts");
    check(slice_dts == dts && generator.peekDts(pts) == dts, pos + ", the dts of the slices are different");
    return dts;
}

// 从第begin帧开始输入，第settled帧之后dts应递增、不大于pts，且不会落后太多
// Input from the frame begin. After the frame settled, the dts should increase, not be greater than the pts, and not lag too much
void checkDts(const string &title, const vector<uint64_t> &pts, int max_b_frames, size_t begin, size_t settled) {
    // P帧比显示顺序提前max_b_frames帧，排序最多再落后max_b_frames + 2帧
    // P-frames are max_b_frames ahead of the display order, and the sorting lags max_b_frames + 2 frames at most
    uint64_t max_lag = (2 * max_b_frames + 2) * kInterval;
    DtsGenerator generator;
    uint64_t last_dts = 0;
    for (auto i = begin; i < pts.size(); ++i) {
        auto pos = title + " from " + to_string(begin) + ": frame " + to_string(i);
        auto peek_dts = generator.peekDts(pts[i]);
        auto dts = getDts(generator, pts[i], pos);
        if (i > settled) {
            check(peek_dts == dts, pos + ", peekDts is different from getDts");
            check(dts > last_dts, pos + ", the dts goes back");
            check(dts + max_lag >= pts[i], pos + ", the dts lags too much");
        }
        last_dts = dts;
    }
}

void testChange() {
    // 开始没有B帧，之后才有
    // There are no B-frames at the beginning
    for (auto b_frames : { 1, 2, 3, 4, 5, 7, 16 }) {
        for (auto pyramid : { false, true }) {
            vector<uint64_t> pts;
            uint64_t start = 100000;
            for (int i = 0; i < 10; ++i) {
                addGroup(pts, start, 0);
            }
            auto settled = pts.size() + 3 * (b_frames + 1);
            for (int i = 0; i < 100; ++i) {
                addGroup(pts, start, b_frames, pyramid);
            }
            checkDts("no B-frames to " + to_string(b_frames) + (pyramid ? " with pyramid" : ""), pts, b_frames, 0, settled);
        }
    }

    // B帧个数一直变化，从任意一帧开始
    // The number of B-frames keeps changing, and the stream starts at any frame
    static const int kBFrames[] = { 0, 0, 1, 3, 0, 2, 5, 3, 1, 0, 3, 7, 0, 0, 0, 4 };
    for (auto pyramid : { false, true }) {
        vector<uint64_t> pts;
        uint64_t start = 100000;
        for (int i = 0; i < 20; ++i) {
            for (auto b_frames : kBFrames) {
                addGroup(pts, start, b_frames, pyramid);
            }
        }
        for (size_t begin = 0; begin < 100; ++begin) {
            checkDts(string("changing B-frames") + (pyramid ? " with pyramid" : ""), pts, 7, begin, begin + 200);
        }
    }
}

void testGlitch() {
    // 个别帧的时间戳异常地大，之后才有B帧
    // The timestamp of a single frame is abnormally large, and there are B-frames later
    vector<uint64_t> pts;
    uint64_t start = 100000;
    for (int i = 0; i < 100; ++i) {
        addGroup(pts, start, 0);
    }
    pts[50] += 3600 * 1000;
    auto settled = pts.size() + 20;
    for (int i = 0; i < 100; ++i) {
        addGroup(pts, start, 3);
    }
    checkDts("glitch", pts, 3, 0, settled);
}

void testRollback() {
    // 时间戳回退: 小幅回退、重新开始
    // The timestamp goes back: a bit, or starts again
    for (int b_frames = 0; b_frames <= 5; ++b_frames) {
        for (auto rollback : { 300, 1000, 10000, 90000 }) {
            vector<uint64_t> pts;
            uint64_t start = 100000;
            for (int i = 0; i < 50; ++i) {
                addGroup(pts, start, b_frames);
            }
            auto settled = pts.size() + 40;
            start -= rollback;
            for (int i = 0; i < 200; ++i) {
                addGroup(pts, start, b_frames);
            }
            checkDts(to_string(b_frames) + " B-frames, rollback " + to_string(rollback) + "ms", pts, b_frames, 0, settled);
        }
    }
}

void testNoBFrame() {
    // 没有B帧时，时间戳偶尔跳变后，dts仍等于pts；隔一帧就跳变时，与B帧无法区分，不在此列
    // Without B-frames, the dts is still equal to the pts after the timestamp jumps occasionally. Jumps every other frame are not covered, because they
    // cannot be distinguished from B-frames
    static const int kJumps[] = { -60, 5000, -20, -5000, -100, 3600000, -3600000, -1, -300 };
    for (int interval = 3; interval <= 50; ++interval) {
        DtsGenerator generator;
        uint64_t pts = 100000000;
        for (int i = 0; i < 1000; ++i) {
            pts += kInterval;
            if (i % interval == 0) {
                pts += kJumps[i / interval % (sizeof(kJumps) / sizeof(kJumps[0]))];
            }
            auto pos = "no B-frames, jump every " + to_string(interval) + " frames: frame " + to_string(i);
            check(getDts(generator, pts, pos) == pts, pos + ", the dts is different from the pts");
        }
    }
}

} // namespace

int main() {
    toolkit::Logger::Instance().setWriter(std::make_shared<toolkit::AsyncLogWriter>());
    try {
        testChange();
        testGlitch();
        testRollback();
        testNoBFrame();
    } catch (const exception &ex) {
        cerr << "test_dts_generator failed: " << ex.what() << endl;
        return 1;
    }
    cout << "test_dts_generator passed" << endl;
    return 0;
}
