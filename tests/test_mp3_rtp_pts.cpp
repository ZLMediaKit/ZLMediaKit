/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in
 * the LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#include <iostream>
#include <vector>

#include "Rtsp/RtpCodec.h"
#include "ext-codec/MP3Rtp.h"

using namespace mediakit;

namespace {

bool check(bool ok, const char *msg) {
    if (!ok) {
        std::cerr << "[FAIL] " << msg << std::endl;
    }
    return ok;
}

bool testSinglePacket() {
    MP3RtpDecoder decoder;
    std::vector<Frame::Ptr> frames;
    decoder.addDelegate([&](const Frame::Ptr &frame) {
        frames.push_back(frame);
        return true;
    });

    unsigned char payload[4 + 32] = { 0 };
    RtpInfo info(1, 1500, 90000, 14, 0, 0);
    decoder.inputRtp(info.makeRtp(TrackAudio, payload, sizeof(payload), true, 100));

    if (!check(frames.size() == 1, "single packet should produce one frame") ||
        !check(frames[0]->dts() == 100, "single packet dts should be 100") ||
        !check(frames[0]->pts() == 100, "single packet pts should be 100") ||
        !check(frames[0]->size() == 32, "single packet frame size should be 32")) {
        return false;
    }
    return true;
}

bool testFragmentedPacket() {
    MP3RtpDecoder decoder;
    std::vector<Frame::Ptr> frames;
    decoder.addDelegate([&](const Frame::Ptr &frame) {
        frames.push_back(frame);
        return true;
    });

    unsigned char payload1[4 + 10] = { 0 };
    unsigned char payload2[4 + 22] = { 0 };
    payload2[2] = 0;
    payload2[3] = 10;

    RtpInfo info(1, 1500, 90000, 14, 0, 0);
    decoder.inputRtp(info.makeRtp(TrackAudio, payload1, sizeof(payload1), false, 100));
    decoder.inputRtp(info.makeRtp(TrackAudio, payload2, sizeof(payload2), true, 100));

    if (!check(frames.size() == 1, "fragmented packet should produce one frame") ||
        !check(frames[0]->dts() == 100, "fragmented packet dts should be 100") ||
        !check(frames[0]->pts() == 100, "fragmented packet pts should be 100") ||
        !check(frames[0]->size() == 32, "fragmented packet frame size should be 32")) {
        return false;
    }
    return true;
}

bool testFragmentLoss() {
    MP3RtpDecoder decoder;
    std::vector<Frame::Ptr> frames;
    decoder.addDelegate([&](const Frame::Ptr &frame) {
        frames.push_back(frame);
        return true;
    });

    unsigned char payload1[4 + 10] = { 0 };
    unsigned char payload2[4 + 22] = { 0 };
    payload2[2] = 0;
    payload2[3] = 10;

    RtpInfo info(1, 1500, 90000, 14, 0, 0);
    auto first = info.makeRtp(TrackAudio, payload1, sizeof(payload1), false, 100);
    auto dropped = info.makeRtp(TrackAudio, payload1, sizeof(payload1), false, 100);
    auto third = info.makeRtp(TrackAudio, payload2, sizeof(payload2), true, 100);
    (void)dropped;
    decoder.inputRtp(first);
    decoder.inputRtp(third);

    return check(frames.empty(), "fragment loss should not produce a frame");
}

bool testShortPayload() {
    MP3RtpDecoder decoder;
    std::vector<Frame::Ptr> frames;
    decoder.addDelegate([&](const Frame::Ptr &frame) {
        frames.push_back(frame);
        return true;
    });

    unsigned char payload[4] = { 0 };
    RtpInfo info(1, 1500, 90000, 14, 0, 0);
    decoder.inputRtp(info.makeRtp(TrackAudio, payload, sizeof(payload), true, 100));

    return check(frames.empty(), "short payload should not produce a frame");
}

bool testClockRate() {
    return check(RtpPayload::getClockRate(14) == 90000, "PT 14 clock rate should be 90000");
}

} // namespace

int main() {
    if (!testSinglePacket() || !testFragmentedPacket() || !testFragmentLoss() ||
        !testShortPayload() || !testClockRate()) {
        return 1;
    }
    std::cout << "[PASS] MP3 RTP timestamp and fragmentation" << std::endl;
    return 0;
}
