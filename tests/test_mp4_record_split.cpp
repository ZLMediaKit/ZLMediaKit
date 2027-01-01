/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

// mp4录制切片回归用例
// 覆盖: 视频有B帧(包括rtsp且每帧都带SEI)时，pts来回变化，以及时间戳循环、多个音轨的时间戳交错时，录制的文件仍应按设定的时长切片。
// Regression test for splitting the recorded mp4 files: the files should still be split by the configured duration if the pts goes back and forth because
// of B-frames (including rtsp with SEI in each frame), if the timestamps are looped, or if the timestamps of multiple audio tracks are interleaved.

#include <iostream>
#include <mutex>
#include <stdexcept>
#include <string>
#include <vector>

#include "Common/config.h"
#include "Extension/Factory.h"
#include "Record/MP4Recorder.h"
#include "Thread/semaphore.h"
#include "Util/File.h"
#include "Util/NoticeCenter.h"
#include "ext-codec/H264.h"
#include "ext-codec/H264Rtp.h"

using namespace std;
using namespace toolkit;
using namespace mediakit;

#ifdef ENABLE_MP4
namespace {

enum Source {
    kNoBFrame,
    kBFrame,
    kRtspBFrame, // rtsp，每帧都带SEI  rtsp with SEI in each frame
    kLoop, // 时间戳每2秒循环一次  The timestamps are looped every 2 seconds
    kTwoAudios // 没有视频，有两个音轨，其中一个晚70毫秒  No video, two audio tracks, one of them is 70ms later
};

// 录制60秒的两个g711音轨，每帧20毫秒
// Records two g711 audio tracks for 60 seconds, each frame is 20ms long
void inputTwoAudios(MP4Recorder &recorder) {
    static const int indexes[] = { TrackAudio, TrackAudio + TrackMax };
    for (auto index : indexes) {
        auto track = Factory::getTrackByCodecId(CodecG711A, 8000, 1, 16);
        track->setIndex(index);
        recorder.addTrack(track);
    }
    for (int64_t dts = 10000; dts < 70000; dts += 20) {
        for (auto index : indexes) {
            auto stamp = index == TrackAudio ? dts : dts - 70;
            auto frame = Factory::getFrameFromBuffer(CodecG711A, std::make_shared<BufferString>(string(160, 'a')), stamp, stamp);
            frame->setIndex(index);
            recorder.inputFrame(frame);
        }
    }
}

// 录制60秒的20帧每秒视频，每2秒一个关键帧，或两个音轨，返回所有文件的时长
// Records a 20fps video with a keyframe every 2 seconds or two audio tracks for 60 seconds, and returns the duration of all the files
vector<float> record(const string &path, size_t max_second, Source source) {
    static const string sps("\x67\x42\xC0\x1F\xDA\x01\x40\x16\xE8\x40\x00\x00\x03\x00\x40\x00\x00\x0F\x23\xC6\x0C\xA8", 22);
    static const string pps("\x68\xCE\x3C\x80", 4);
    static int tag;
    mutex mtx;
    semaphore sem;
    vector<float> ret;
    NoticeCenter::Instance().addListener(&tag, Broadcast::kBroadcastRecordMP4, [&](BroadcastRecordMP4Args) {
        lock_guard<mutex> lck(mtx);
        ret.emplace_back(info.time_len);
        sem.post();
    });

    {
        MP4Recorder recorder(MediaTuple { DEFAULT_VHOST, "live", "test", "" }, path, max_second);
        if (source == kTwoAudios) {
            inputTwoAudios(recorder);
        } else {
            recorder.addTrack(std::make_shared<H264Track>(sps, pps, 0, 0));
            recorder.addTrackCompleted();
        }

        H264RtpDecoder decoder;
        decoder.addDelegate([&](const Frame::Ptr &frame) { return recorder.inputFrame(frame); });
        RtpInfo rtp_info(0x12345678, 1400, 90000, 96, 0, 0);
        auto input_rtp = [&](const string &nalu, uint64_t pts, bool mark) {
            decoder.inputRtp(rtp_info.makeRtp(TrackVideo, nalu.data(), nalu.size(), mark, pts), false);
        };

        for (int64_t i = 0; source != kTwoAudios && i < 60 * 20; ++i) {
            string nalu = string(i % 40 ? "\x41\x9A\x02" : "\x65\x88\x84") + string(100, '\xFF');
            // 每4帧中，第1帧为P帧，最后才显示
            // The first one of every 4 frames is a P-frame, which is displayed last
            auto cts = (source == kBFrame || source == kRtspBFrame) && i % 4 == 0 ? 200 : 0;
            auto dts = 10000 + (source == kLoop ? i % 40 : i) * 50;
            if (source == kRtspBFrame) {
                input_rtp(string("\x06\x05\x01\x00\x80", 5), dts + cts, false);
                input_rtp(nalu, dts + cts, true);
                continue;
            }
            auto data = std::make_shared<BufferString>(string("\x00\x00\x00\x01", 4) + nalu);
            recorder.inputFrame(Factory::getFrameFromBuffer(CodecH264, std::move(data), dts, dts + cts));
        }
    }

    // 文件在后台线程关闭，等待所有文件完成
    // The files are closed in the background threads, wait for all of them
    float total = 0;
    for (auto i = 0; i < 100 && total < 59; ++i) {
        sem.wait(100);
        lock_guard<mutex> lck(mtx);
        total = 0;
        for (auto &len : ret) {
            total += len;
        }
    }
    NoticeCenter::Instance().delListener(&tag, Broadcast::kBroadcastRecordMP4);
    return ret;
}

void testSplit(const string &path, Source source, const string &name) {
    // 超过9秒后，在下一个关键帧切片，所以每个文件10秒，共6个；没有视频时在下一帧切片，因此设为10秒
    // It is split at the next keyframe after exceeding 9 seconds, so each file is 10 seconds long and there are 6 files; without video it is split at
    // the next frame, so set it to 10 seconds
    auto files = record(path, source == kTwoAudios ? 10 : 9, source);
    string str;
    bool ok = files.size() == 6;
    for (auto &len : files) {
        str += " " + to_string(len);
        ok = ok && len > 9.5 && len < 10.5;
    }
    if (!ok) {
        throw runtime_error(name + ", unexpected duration of files:" + str);
    }
}

} // namespace
#endif // ENABLE_MP4

int main() {
    Logger::Instance().setWriter(std::make_shared<AsyncLogWriter>());
#ifdef ENABLE_MP4
    auto path = exeDir() + "test_mp4_record_split_files/";
    int ret = 0;
    try {
        testSplit(path, kNoBFrame, "without B-frames");
        testSplit(path, kBFrame, "with B-frames");
        testSplit(path, kRtspBFrame, "rtsp with B-frames and SEI");
        testSplit(path, kLoop, "looped timestamps");
        testSplit(path, kTwoAudios, "two audios");
    } catch (const std::exception &ex) {
        cerr << "test_mp4_record_split failed: " << ex.what() << endl;
        ret = 1;
    }
    File::delete_file(path, true);
    if (ret) {
        return ret;
    }
#endif // ENABLE_MP4
    cout << "test_mp4_record_split passed" << endl;
    return 0;
}
