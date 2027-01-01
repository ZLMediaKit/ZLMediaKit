/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

// mp4录制最后一帧回归用例
// 覆盖: 无论因切片、重置track还是停止而关闭文件，都不应缺少最后一个视频帧，也不应多出只有sps、pps的帧。
// Regression test for the last frame of the recorded mp4 files: the last video frame should not be lost and there should be no extra frame with only the
// sps and pps, no matter whether the file is closed because of splitting, resetting the tracks or stopping.

#include <iostream>
#include <mutex>
#include <stdexcept>
#include <string>
#include <vector>

#include "Common/MultiMediaSourceMuxer.h"
#include "Common/config.h"
#include "Extension/Factory.h"
#include "Record/MP4Demuxer.h"
#include "Record/MP4Recorder.h"
#include "Thread/semaphore.h"
#include "Util/File.h"
#include "Util/NoticeCenter.h"
#include "Util/util.h"
#include "ext-codec/H264.h"

using namespace std;
using namespace toolkit;
using namespace mediakit;

#ifdef ENABLE_MP4
namespace {

const string kSps("\x67\x42\xC0\x1F\xDA\x01\x40\x16\xE8\x40\x00\x00\x03\x00\x40\x00\x00\x0F\x23\xC6\x0C\xA8", 22);
const string kPps("\x68\xCE\x3C\x80", 4);

uint64_t getStamp(int index) { return 1000 + index * 100; }

// 每帧间隔100毫秒，每10帧一个关键帧，帧的内容为其序号
// The interval of the frames is 100ms, every tenth frame is a keyframe, and the content of each frame is its index
Frame::Ptr makeFrame(int index) {
    auto data = std::make_shared<BufferString>(string("\x00\x00\x00\x01", 4) + (index % 10 ? "\x41\x9A" : "\x65\x88") + string(200, index + 1));
    return Factory::getFrameFromBuffer(CodecH264, std::move(data), getStamp(index), getStamp(index));
}

// 返回文件中所有帧的序号
// Returns the indexes of all the frames in the file
string readFile(const string &path) {
    string ret;
    MP4Demuxer demuxer;
    demuxer.openMP4(path);
    bool key = false, eof = false;
    while (!eof) {
        if (auto frame = demuxer.readFrame(key, eof)) {
            ret += " " + to_string(frame->data()[frame->size() - 1] - 1);
        }
    }
    return ret;
}

string makeRange(int first, int last) {
    string ret;
    for (; first <= last; ++first) {
        ret += " " + to_string(first);
    }
    return ret;
}

void expect(const string &frames, const string &expected, const string &name) {
    if (frames != expected) {
        throw runtime_error(name + ", expected frames:" + expected + ", got:" + frames);
    }
}

enum Stop {
    kReset, // 重置track  Reset the tracks
    kDestroy, // 停止录制  Stop recording
    kDestroyAfterConfig // 在关键帧的sps、pps之后停止录制  Stop recording after the sps and pps of a keyframe
};

// 录制35帧，在第20帧切片
// Records 35 frames, and it is split at the frame 20
void testRecorder(const string &path, Stop stop, const string &name) {
    static int tag;
    mutex mtx;
    semaphore sem;
    // 每个文件所有帧的序号及录制时长
    // The indexes of all the frames and the recorded duration of each file
    vector<pair<string, float>> files;
    NoticeCenter::Instance().addListener(&tag, Broadcast::kBroadcastRecordMP4, [&](BroadcastRecordMP4Args) {
        auto frames = readFile(info.file_path);
        lock_guard<mutex> lck(mtx);
        files.emplace_back(std::move(frames), info.time_len);
        sem.post();
    });
    {
        auto recorder = std::make_shared<MP4Recorder>(MediaTuple { DEFAULT_VHOST, "live", "test", "" }, path, 1);
        // 关键帧前的sps、pps由track插入
        // The sps and pps before the keyframes are inserted by the track
        auto track = std::make_shared<H264Track>(kSps, kPps, 0, 0);
        recorder->addTrack(track);
        recorder->addTrackCompleted();
        track->addDelegate([&](const Frame::Ptr &frame) { return recorder->inputFrame(frame); });
        for (int i = 0; i < 35; ++i) {
            track->inputFrame(makeFrame(i));
        }
        if (stop == kReset) {
            recorder->resetTracks();
        } else if (stop == kDestroyAfterConfig) {
            for (auto &config : { kSps, kPps }) {
                track->inputFrame(Factory::getFrameFromBuffer(CodecH264, std::make_shared<BufferString>(string("\x00\x00\x00\x01", 4) + config), getStamp(35), getStamp(35)));
            }
        }
    }
    // 文件在后台线程关闭，等待所有文件完成
    // The files are closed in the background threads, wait for all of them
    for (auto i = 0; i < 2; ++i) {
        sem.wait(10 * 1000);
    }
    NoticeCenter::Instance().delListener(&tag, Broadcast::kBroadcastRecordMP4);

    lock_guard<mutex> lck(mtx);
    if (files.size() != 2) {
        throw runtime_error(name + ", unexpected number of files: " + to_string(files.size()));
    }
    // 两个文件可能同时完成
    // The two files may be finished at the same time
    auto second = files[0].first.compare(0, 3, " 20") == 0 ? 0 : 1;
    expect(files[1 - second].first, makeRange(0, 19), name + ", first file");
    expect(files[second].first, makeRange(20, 34), name + ", second file");
    if (files[1 - second].second < 1.89 || files[second].second < 1.39) {
        throw runtime_error(name + ", the last frame is not included in the duration: " + to_string(files[1 - second].second) + ", " + to_string(files[second].second));
    }
}

// 事件录制，之前已输入10帧
// Event recording, 10 frames are input before it
void testEvent(const string &save_path, int back_ms, int forward_ms, int last) {
    struct Listener : public MediaSourceEvent {
        EventPoller::Ptr getOwnerPoller(MediaSource &) override { return poller; }
        EventPoller::Ptr poller = EventPollerPool::Instance().getPoller();
    };
    auto listener = std::make_shared<Listener>();
    MultiMediaSourceMuxer::Ptr muxer;
    string path;
    listener->poller->sync([&]() {
        ProtocolOption option;
        option.mp4_save_path = save_path;
        option.enable_rtsp = option.enable_rtmp = option.enable_ts = option.enable_fmp4 = false;
        option.enable_hls = option.enable_hls_fmp4 = option.enable_mp4 = false;
        option.add_mute_audio = false;
        option.modify_stamp = ProtocolOption::kModifyStampOff;
        muxer = std::make_shared<MultiMediaSourceMuxer>(MediaTuple { DEFAULT_VHOST, "live", "test_mp4_record_last_frame", "" }, 0, option);
        muxer->setMediaListener(listener);
        muxer->addTrack(std::make_shared<H264Track>(kSps, kPps, 0, 0));
        muxer->addTrackCompleted();
        for (int i = 0; i < 10; ++i) {
            muxer->inputFrame(makeFrame(i));
        }
        path = muxer->startRecord("test.mp4", back_ms, forward_ms);
    });
    listener->poller->sync([&]() {
        for (int i = 10; i < 20; ++i) {
            muxer->inputFrame(makeFrame(i));
        }
    });
    // 文件可能在后台线程关闭，等待其完成
    // The file may be closed in a background thread, wait for it
    auto expected = makeRange(0, last);
    string frames;
    for (auto i = 0; i < 500 && frames != expected; ++i) {
        usleep(10 * 1000);
        try {
            frames = readFile(path);
        } catch (const std::exception &) {
            // 文件还未写完
            // The file is not finished yet
        }
    }
    listener->poller->sync([&]() { muxer = nullptr; });
    expect(frames, expected, "event recording, back " + to_string(back_ms) + "ms, forward " + to_string(forward_ms) + "ms");
}

void testAll(const string &path, bool fmp4) {
    mINI::Instance()[Record::kEnableFmp4] = fmp4;
    NOTICE_EMIT(BroadcastReloadConfigArgs, Broadcast::kBroadcastReloadConfig);
    string type = fmp4 ? "fmp4 " : "mp4 ";
    testRecorder(path, kReset, type + "reset tracks");
    testRecorder(path, kDestroy, type + "stop");
    testRecorder(path, kDestroyAfterConfig, type + "stop after sps and pps");
    testEvent(path + "event_1", 10 * 1000, 0, 9);
    testEvent(path + "event_2", 0, 1500, 15);
    // 只录制早于第6帧的画面
    // Only the pictures before the frame 6 are recorded
    testEvent(path + "event_3", 10 * 1000, -300, 5);
}

} // namespace
#endif // ENABLE_MP4

int main() {
#ifdef ENABLE_MP4
    // 多个线程写日志，需要异步写入
    // Several threads write logs, so they should be written asynchronously
    Logger::Instance().setWriter(make_shared<AsyncLogWriter>());
    auto path = exeDir() + "test_mp4_record_last_frame_files/";
    int ret = 0;
    try {
        testAll(path, false);
        testAll(path, true);
    } catch (const std::exception &ex) {
        cerr << "test_mp4_record_last_frame failed: " << ex.what() << endl;
        ret = 1;
    }
    File::delete_file(path, true);
    if (ret) {
        return ret;
    }
#endif // ENABLE_MP4
    cout << "test_mp4_record_last_frame passed" << endl;
    return 0;
}
