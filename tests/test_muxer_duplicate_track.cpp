/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

// 重复添加track回归用例
// 覆盖: 在音频就绪前开始录制时，音频会被添加两次，封装的ts和fmp4中不应多出一个没有数据的音轨，dash的codecs属性也不应重复。
// Regression test for adding the same track repeatedly: the audio is added twice if the recording starts before it is ready, there should not be an
// extra audio track without data in the ts and fmp4, and the codecs attribute of dash should not be repeated.

#include <iostream>
#include <stdexcept>
#include <string>

#include "Common/Parser.h"
#include "Extension/Factory.h"
#include "Record/HlsRecorder.h"
#include "Record/MP4Muxer.h"
#include "Record/MPEG.h"
#include "Util/File.h"
#include "ext-codec/AAC.h"
#include "ext-codec/H264.h"

using namespace std;
using namespace toolkit;
using namespace mediakit;

namespace {

#if defined(ENABLE_HLS) || defined(ENABLE_RTPPROXY)
struct TSMuxer : public MpegMuxer {
    string data;

    void onWrite(std::shared_ptr<Buffer> buffer, uint64_t, bool) override {
        if (buffer) {
            data.append(buffer->data(), buffer->size());
        }
    }
};
#endif

#ifdef ENABLE_MP4
struct FMP4Muxer : public MP4MuxerMemory {
    string data;

    void onSegmentData(string segment, uint64_t, bool) override { data += segment; }
};

void start(FMP4Muxer &muxer) { muxer.data = muxer.getInitSegment(); }
#endif // ENABLE_MP4

void start(MediaSinkInterface &) {}

template <typename Muxer>
void input(Muxer &muxer, int add_audio_count) {
    static const string sps("\x67\x42\xC0\x1F\xDA\x01\x40\x16\xE8\x40\x00\x00\x03\x00\x40\x00\x00\x0F\x23\xC6\x0C\xA8", 22);
    static const string pps("\x68\xCE\x3C\x80", 4);
    // 44100Hz，双声道
    // 44100Hz, stereo
    static const string aac_config("\x12\x10", 2);

    auto video = std::make_shared<H264Track>(sps, pps, 0, 0);
    auto audio = std::make_shared<AACTrack>(aac_config);
    video->setIndex(0);
    audio->setIndex(1);

    muxer.addTrack(video);
    for (int i = 0; i < add_audio_count; ++i) {
        muxer.addTrack(audio);
    }
    muxer.addTrackCompleted();
    start(muxer);

    for (int64_t dts = 1000; dts < 4000; dts += 40) {
        auto video_frame = Factory::getFrameFromBuffer(CodecH264, std::make_shared<BufferString>(string("\x00\x00\x00\x01\x65\x88\x84", 7)), dts, dts);
        video_frame->setIndex(0);
        muxer.inputFrame(video_frame);
        // 带adts头的aac
        // The aac with an adts header
        auto audio_frame = Factory::getFrameFromBuffer(CodecAAC, std::make_shared<BufferString>(string("\xFF\xF1\x50\x80\x01\x7F\xFC\x21\x10\x04\x60", 11)), dts, dts);
        audio_frame->setIndex(1);
        muxer.inputFrame(audio_frame);
    }
    muxer.flush();
}

template <typename Muxer>
string mux(int add_audio_count) {
    Muxer muxer;
    input(muxer, add_audio_count);
    return muxer.data;
}

#if defined(ENABLE_HLS) && defined(ENABLE_MP4)
string getDashCodecs(const string &path, int add_audio_count) {
    auto recorder = std::make_shared<HlsFMP4Recorder>(path + "hls.fmp4.m3u8", "", ProtocolOption());
    recorder->setMediaSource(MediaTuple { DEFAULT_VHOST, "live", "test", "" });
    input(*recorder, add_audio_count);
    auto mpd = static_pointer_cast<HlsMediaSource>(recorder->getMediaSource())->getMpdFile();
    return findSubString(mpd.data(), "codecs=\"", "\"");
}
#endif

void expectSame(const string &name, const string &once, const string &twice, bool same) {
    if (once.empty() || !same) {
        throw runtime_error(name + ": size with the audio added once: " + to_string(once.size()) + ", twice: " + to_string(twice.size()));
    }
}

} // namespace

int main() {
    Logger::Instance().setWriter(std::make_shared<AsyncLogWriter>());
    auto path = exeDir() + "test_muxer_duplicate_track_files/";
    int ret = 0;
    try {
#if defined(ENABLE_HLS) || defined(ENABLE_RTPPROXY)
        {
            auto once = mux<TSMuxer>(1), twice = mux<TSMuxer>(2);
            expectSame("ts", once, twice, once == twice);
        }
#endif
#ifdef ENABLE_MP4
        {
            // fmp4中有创建时间，因此只比较大小
            // There is a creation time in fmp4, so only the size is compared
            auto once = mux<FMP4Muxer>(1), twice = mux<FMP4Muxer>(2);
            expectSame("fmp4", once, twice, once.size() == twice.size());
        }
#endif // ENABLE_MP4
#if defined(ENABLE_HLS) && defined(ENABLE_MP4)
        {
            auto once = getDashCodecs(path, 1), twice = getDashCodecs(path, 2);
            if (once.empty() || once != twice) {
                throw runtime_error("dash: codecs with the audio added once: " + once + ", twice: " + twice);
            }
        }
#endif
    } catch (const std::exception &ex) {
        cerr << "test_muxer_duplicate_track failed: " << ex.what() << endl;
        ret = 1;
    }
    File::delete_file(path, true);
    if (ret) {
        return ret;
    }
    cout << "test_muxer_duplicate_track passed" << endl;
    return 0;
}
