/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

// H264/H265 短帧边界回归用例：帧类型判断只能依赖帧自身的数据
// Regression tests for short H264/H265 frames: frame type checks must only depend on the frame's own data

#include <cstring>
#include <iostream>
#include <string>
#include <vector>

#include "Extension/Factory.h"
#include "Extension/Track.h"
#include "ext-codec/H264.h"
#include "ext-codec/H265.h"

using namespace std;
using namespace mediakit;

namespace {

int failures = 0;

void require(bool condition, const string &message) {
    if (!condition) {
        ++failures;
        cerr << "FAIL: " << message << endl;
    }
}

// 帧数据之后紧跟 tail，帧长度不包含 tail
// The frame data is followed by tail, which is not counted in the frame size
Frame::Ptr makeFrame(CodecId codec, string &buffer, const string &data, const string &tail) {
    buffer = data + tail;
    return Factory::getFrameFromPtr(codec, buffer.data(), data.size(), 0, 0);
}

int getFlags(const Frame::Ptr &frame) {
    return frame->keyFrame() | frame->configFrame() << 1 | frame->dropAble() << 2 | frame->decodeAble() << 3;
}

// 只改变帧数据之后的内容，判断结果必须不变
// The result must not change when only the bytes after the frame data change
void testFlagsIgnoreTail(CodecId codec) {
    static const char kTails[] = { '\x01', '\x06', '\x09', '\x26', '\x42', '\x46', '\x65', '\x67', '\x80', '\xff' };
    size_t mismatch = 0;
    for (auto &prefix : { string(), string("\x00\x00\x01", 3), string("\x00\x00\x00\x01", 4) }) {
        for (size_t len = 0; len <= 4; ++len) {
            for (int header = 0; header < 256; ++header) {
                auto data = prefix + string(len, '\x01');
                if (len) {
                    data[prefix.size()] = (char)header;
                }
                string buffer;
                auto expected = getFlags(makeFrame(codec, buffer, data, string(8, '\x00')));
                for (auto tail : kTails) {
                    mismatch += expected != getFlags(makeFrame(codec, buffer, data, string(8, tail)));
                }
            }
        }
    }
    require(mismatch == 0, string(getCodecName(codec)) + " flags depend on data after the frame, count: " + to_string(mismatch));
}

void testValidFlags() {
    enum { kKey = 1, kConfig = 2, kDrop = 4, kDecode = 8 };
    struct {
        CodecId codec;
        string nalu;
        int flags;
    } cases[] = {
        { CodecH264, string("\x65\x80", 2), kKey | kDecode },
        { CodecH264, string("\x41\x80", 2), kDecode },
        { CodecH264, string("\x41\x40", 2), 0 },
        { CodecH264, string("\x67", 1), kConfig },
        { CodecH264, string("\x68", 1), kConfig },
        { CodecH264, string("\x09", 1), kDrop },
        { CodecH265, string("\x26\x01\x80", 3), kKey | kDecode },
        { CodecH265, string("\x02\x01\x80", 3), kDecode },
        { CodecH265, string("\x02\x01\x40", 3), 0 },
        { CodecH265, string("\x40\x01", 2), kConfig },
        { CodecH265, string("\x42\x01", 2), kConfig },
        { CodecH265, string("\x44\x01", 2), kConfig },
        { CodecH265, string("\x46\x01", 2), kDrop },
    };
    for (auto &item : cases) {
        string buffer;
        auto flags = getFlags(makeFrame(item.codec, buffer, string("\x00\x00\x00\x01", 4) + item.nalu, ""));
        require(flags == item.flags, string(getCodecName(item.codec)) + " nalu type " + to_string((uint8_t)item.nalu[0]) + " got flags " + to_string(flags));
    }
}

// sps 为该编码的 sps nalu 头，slice 为只有 nalu 头的关键帧
// sps is the sps nalu header of the codec, slice is a key frame with only its nalu header
void testTrack(CodecId codec, const string &sps, const string &slice) {
    const string start_code("\x00\x00\x00\x01", 4);
    auto name = string(getCodecName(codec));
    auto track = Factory::getTrackByCodecId(codec);
    vector<int> flags;
    size_t size = 0;
    track->addDelegate([&](const Frame::Ptr &frame) {
        flags.emplace_back(getFlags(frame));
        size += frame->size();
        return true;
    });

    string buffer;
    require(!track->inputFrame(makeFrame(codec, buffer, start_code, sps)) && flags.empty(), name + " empty frame must be ignored");

    // sps 与不完整的 slice 粘在一起，拆分后的 slice 不能识别为关键帧
    // The sps is followed by an incomplete slice, which must not be recognized as a key frame after splitting
    require(track->inputFrame(makeFrame(codec, buffer, start_code + sps + "sps" + start_code + slice, string(8, '\x80'))), name + " sps must be accepted");
    require(flags == vector<int>({ 2, 0 }), name + " unexpected frames after splitting");

    // 连续起始码之间没有nalu数据，不产生帧
    // There is no nalu data between consecutive start codes, so no frame is produced
    flags.clear();
    track->inputFrame(makeFrame(codec, buffer, start_code + sps + "sps" + start_code + start_code + sps + "sps", ""));
    require(flags == vector<int>({ 2, 2 }), name + " empty nalu must be ignored when splitting");

    // 末尾只有起始码时，既不产生帧，也不计入前一个nalu
    // The start codes at the end neither produce a frame nor belong to the previous nalu
    for (auto &tail : { start_code, start_code + start_code, start_code + string("\x00\x00\x01", 3) }) {
        flags.clear();
        size = 0;
        track->inputFrame(makeFrame(codec, buffer, start_code + sps + "sps" + tail, ""));
        require(flags == vector<int>({ 2 }) && size == start_code.size() + sps.size() + 3, name + " start codes at the end must be ignored");
    }
}

// 配置帧齐全后，只有起始码的帧也必须忽略，不能把帧数据之后的内容当作nalu类型
// After the config frames are complete, a frame with only a start code must also be ignored, the bytes after it must not be taken as the nalu type
void testEmptyFrameWhenReady(CodecId codec, const vector<string> &configs, const string &slice) {
    auto name = string(getCodecName(codec));
    auto track = Factory::getTrackByCodecId(codec);
    size_t count = 0;
    track->addDelegate([&](const Frame::Ptr &) {
        ++count;
        return true;
    });
    const string start_code("\x00\x00\x00\x01", 4);
    string buffer;
    for (auto &config : configs) {
        track->inputFrame(makeFrame(codec, buffer, start_code + config, ""));
    }
    require(track->ready(), name + " should be ready");
    count = 0;
    require(!track->inputFrame(makeFrame(codec, buffer, start_code, slice)) && !count, name + " empty frame must be ignored when the track is ready");
    require(track->inputFrame(makeFrame(codec, buffer, start_code + slice, "")) && count, name + " slice must be accepted when the track is ready");
}

// 只有起始码、没有前缀长度的数据，不能读取数据之前的内容
// Data with only a start code and no prefix length, the bytes before it must not be read
void testSplitStartCode() {
    vector<char> data = { 0x00, 0x00, 0x01 };
    size_t count = 0;
    splitH264(data.data(), data.size(), 0, [&](const char *, size_t, size_t) { ++count; });
    require(count == 0, "a start code without data must not produce a nalu");
}

} // namespace

int main() {
    toolkit::Logger::Instance().setWriter(std::make_shared<toolkit::AsyncLogWriter>());
    testFlagsIgnoreTail(CodecH264);
    testFlagsIgnoreTail(CodecH265);
    testValidFlags();
    testSplitStartCode();
    testTrack(CodecH264, "\x67", "\x65");
    testTrack(CodecH265, "\x42\x01", "\x26\x01");
    testEmptyFrameWhenReady(CodecH264, { "\x67sps", "\x68pps" }, "\x41\x80");
    testEmptyFrameWhenReady(CodecH265, { "\x40\x01vps", "\x42\x01sps", "\x44\x01pps" }, "\x02\x01\x80");
    if (failures) {
        cerr << failures << " check(s) failed" << endl;
        return 1;
    }
    cout << "H264/H265 short frame regression tests passed" << endl;
    return 0;
}
