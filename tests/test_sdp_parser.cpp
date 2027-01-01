/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

// SdpParser只应使用音频track获取音频的采样率
// SdpParser should only use an audio track to get the sample rate of an audio
#include <iostream>
#include <stdexcept>
#include <string>
#include "Rtsp/Rtsp.h"

using namespace std;
using namespace mediakit;

namespace {

void expect(bool ok, const string &msg) {
    if (!ok) {
        throw runtime_error(msg);
    }
}

SdpTrack::Ptr parseAudioTrack(const string &media) {
    auto track = SdpParser("v=0\r\no=- 0 0 IN IP4 127.0.0.1\r\ns=test\r\nt=0 0\r\n" + media).getTrack(TrackAudio);
    expect(track != nullptr, "track not found");
    return track;
}

void testSampleRate() {
    auto track = parseAudioTrack("m=audio 0 RTP/AVP 97\r\na=rtpmap:97 mpeg4-generic/0/2\r\na=fmtp:97 streamtype=5;config=1210\r\n");
    expect(track->_samplerate == 44100, "the sample rate should be got from the config of aac: " + to_string(track->_samplerate));

    track = parseAudioTrack("m=audio 0 RTP/AVP 96\r\na=rtpmap:96 H264/0\r\n"
                            "a=fmtp:96 packetization-mode=1;sprop-parameter-sets=Z0LAH9oBQBboQAAAAwBAAAAPI8YMqA==,aM48gA==\r\n");
    expect(track->_samplerate == 0, "the sample rate should be unknown if the codec is not an audio one: " + to_string(track->_samplerate));
}

} // namespace

int main() {
    toolkit::Logger::Instance().setWriter(std::make_shared<toolkit::AsyncLogWriter>());
    try {
        testSampleRate();
    } catch (const exception &ex) {
        cerr << "test_sdp_parser failed: " << ex.what() << endl;
        return 1;
    }
    cout << "test_sdp_parser passed" << endl;
    return 0;
}
