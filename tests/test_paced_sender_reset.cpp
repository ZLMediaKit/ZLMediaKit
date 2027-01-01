/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

// 开启平滑发送时重连的回归用例
// 覆盖: 重连时应先输出平滑发送缓存的帧，不能丢失，也不能在重连后才输出；录制的文件应包含各次连接的所有帧；
//       输出帧时再次输入或输出，每帧也只应输出一次。
// Regression test for the reconnection when the paced sending is enabled: the frames cached for paced sending should be output when reconnecting,
// they must not be lost or output after the reconnection; the recorded files should contain all the frames of each connection; every frame should be
// output only once if it is input or output again when outputting a frame.

#include <algorithm>
#include <functional>
#include <iostream>
#include <string>
#include <vector>

#include "Common/MultiMediaSourceMuxer.h"
#include "Common/config.h"
#include "Extension/Factory.h"
#include "Record/MP4Demuxer.h"
#include "Thread/semaphore.h"
#include "Util/File.h"
#include "Util/NoticeCenter.h"

using namespace std;
using namespace toolkit;
using namespace mediakit;

#ifdef ENABLE_MP4
namespace {

// 每次连接输入的帧数，不超过平滑发送的最大缓存
// The frames input for each connection, which do not exceed the maximum cache of the paced sending
static constexpr int kFrameCount = 100;
static constexpr int kFrameMS = 20;

void expect(bool ok, const string &msg) {
    if (!ok) {
        throw runtime_error(msg);
    }
}

// 统计已输出的帧数
// Counts the frames output
struct Counter : public MediaSinkInterface {
    int frames = 0;
    // 输出下一帧时执行一次
    // Executed once when the next frame is output
    function<void()> on_frame;

    bool addTrack(const Track::Ptr &) override { return true; }
    bool inputFrame(const Frame::Ptr &) override {
        ++frames;
        auto cb = std::move(on_frame);
        on_frame = nullptr;
        if (cb) {
            cb();
        }
        return true;
    }
};

MultiMediaSourceMuxer::Ptr createMuxer(uint32_t paced_sender_ms, const std::shared_ptr<Counter> &counter) {
    NoticeCenter::Instance().addListener(counter.get(), Broadcast::kBroadcastCreateMuxer, [&](BroadcastCreateMuxerArgs) { delegate = counter; });
    ProtocolOption option;
    option.enable_rtsp = option.enable_rtmp = option.enable_ts = option.enable_fmp4 = option.enable_hls = option.enable_hls_fmp4 = option.enable_mp4 = false;
    option.modify_stamp = ProtocolOption::kModifyStampOff;
    option.paced_sender_ms = paced_sender_ms;
    auto ret = std::make_shared<MultiMediaSourceMuxer>(MediaTuple { DEFAULT_VHOST, "live", "test_paced_sender_reset", "" }, 0, option);
    NoticeCenter::Instance().delListener(counter.get());
    return ret;
}

void addTrack(const MultiMediaSourceMuxer::Ptr &muxer) {
    muxer->addTrack(Factory::getTrackByCodecId(CodecG711A, 8000, 1, 16));
    muxer->addTrackCompleted();
}

// 输入count帧，返回下一帧的时间戳
// Inputs count frames and returns the timestamp of the next one
uint64_t inputFrames(const MultiMediaSourceMuxer::Ptr &muxer, uint64_t dts, int count) {
    for (int i = 0; i < count; ++i, dts += kFrameMS) {
        auto frame = Factory::getFrameFromBuffer(CodecG711A, std::make_shared<BufferString>(string(160, (char)i)), dts, dts);
        frame->setIndex(TrackAudio);
        muxer->inputFrame(frame);
    }
    return dts;
}

string countFrames(const string &path) {
    MP4Demuxer demuxer;
    demuxer.openMP4(path);
    bool key, eof = false;
    int ret = 0;
    while (!eof) {
        ret += demuxer.readFrame(key, eof) ? 1 : 0;
    }
    return to_string(ret);
}

// 重连一次，返回录制的各个文件的帧数
// Reconnects once, returns the number of frames of every file recorded
string reconnect(const string &dir, uint32_t paced_sender_ms) {
    static int tag;
    vector<string> files;
    semaphore sem;
    auto counter = std::make_shared<Counter>();
    NoticeCenter::Instance().addListener(&tag, Broadcast::kBroadcastRecordMP4, [&](BroadcastRecordMP4Args) {
        files.emplace_back(info.file_path);
        sem.post();
    });

    auto poller = EventPollerPool::Instance().getPoller();
    MultiMediaSourceMuxer::Ptr muxer;
    uint64_t dts = 1000;
    auto connect = [&]() {
        addTrack(muxer);
        dts = inputFrames(muxer, dts, kFrameCount);
    };

    int frames = 0;
    auto update = [&]() { frames = counter->frames; };
    poller->sync([&]() {
        muxer = createMuxer(paced_sender_ms, counter);
        muxer->setupRecord(MediaSource::NullMediaSource(), Recorder::type_mp4, true, dir, 0);
        connect();
        muxer->flushPacedSender();
        muxer->resetTracks();
        update();
    });
    expect(frames == kFrameCount, "frames lost when reconnecting, got: " + to_string(frames));
    // 等待平滑发送的定时器触发，此时不应再输出重连前的帧
    // Wait for the timer of the paced sending, the frames before the reconnection should not be output any more
    usleep((paced_sender_ms + 10) * 5 * 1000);
    poller->sync(update);
    expect(frames == kFrameCount, "frames output after reconnecting: " + to_string(frames - kFrameCount));
    poller->sync(connect);
    for (Ticker ticker; frames < 2 * kFrameCount && ticker.elapsedTime() < 10 * 1000;) {
        usleep(10 * 1000);
        poller->sync(update);
    }
    expect(frames == 2 * kFrameCount, "frames lost after reconnecting, got: " + to_string(frames));
    poller->sync([&]() { muxer = nullptr; });

    // 文件在后台线程关闭
    // The files are closed in a background thread
    for (int i = 0; i < 2; ++i) {
        expect(sem.wait(10 * 1000), "the file is not recorded");
    }
    NoticeCenter::Instance().delListener(&tag);
    std::sort(files.begin(), files.end());
    string ret;
    for (auto &file : files) {
        ret += countFrames(file) + " ";
    }
    File::delete_file(dir);
    return ret;
}

// 输出帧时再次输出，或输入更早的帧(往回拖动进度)，每帧只应输出一次，之后仍应平滑发送
// If it is output again, or an earlier frame is input (seeking back), when outputting a frame, every frame should be output only once, and the paced
// sending should still work after that
void testReenter(bool seek) {
    auto poller = EventPollerPool::Instance().getPoller();
    auto counter = std::make_shared<Counter>();
    MultiMediaSourceMuxer::Ptr muxer;
    int frames = 0;
    Ticker ticker;
    poller->sync([&]() {
        muxer = createMuxer(20, counter);
        addTrack(muxer);
        inputFrames(muxer, 100 * 1000, kFrameCount);
        counter->on_frame = [&]() {
            if (seek) {
                inputFrames(muxer, 0, 1);
            } else {
                muxer->flushPacedSender();
            }
        };
        ticker.resetTime();
        muxer->flushPacedSender();
        frames = counter->frames;
        if (seek) {
            inputFrames(muxer, kFrameMS, 40);
        }
    });
    auto expected = kFrameCount + seek;
    expect(frames == expected, "unexpected frames output: " + to_string(frames) + ", expected: " + to_string(expected));
    // 平滑发送的速度最快为1.5倍
    // The maximum speed of the paced sending is 1.5
    for (int paced = 0; seek && paced < 40;) {
        usleep(5 * 1000);
        poller->sync([&]() { paced = counter->frames - expected; });
        auto max = ticker.elapsedTime() * 3 / 2 + kFrameMS;
        expect(paced * kFrameMS <= (int)max, to_string(paced) + " frames are output too fast in " + to_string(ticker.elapsedTime()) + "ms");
    }
    poller->sync([&]() { muxer = nullptr; });
}

// 输出缓存后，后续的帧应从最后输出的时间戳继续平滑发送，缓存为空时再次输出也一样
// After the cache is output, the next frames should be paced from the last timestamp output, also if it is output again when the cache is empty
void testFlushTwice() {
    auto poller = EventPollerPool::Instance().getPoller();
    auto counter = std::make_shared<Counter>();
    MultiMediaSourceMuxer::Ptr muxer;
    poller->sync([&]() {
        muxer = createMuxer(20, counter);
        addTrack(muxer);
        auto dts = inputFrames(muxer, 100 * 1000, kFrameCount);
        muxer->flushPacedSender();
        muxer->flushPacedSender();
        inputFrames(muxer, dts, 2);
    });
    int frames = 0;
    for (Ticker ticker; frames < kFrameCount + 2 && ticker.elapsedTime() < 1500;) {
        usleep(10 * 1000);
        poller->sync([&]() { frames = counter->frames; });
    }
    expect(frames == kFrameCount + 2, "frames are held back after the cache is output, got: " + to_string(frames));
    poller->sync([&]() { muxer = nullptr; });
}

} // namespace

int main() {
    // 多个线程写日志，需要异步写入
    // Several threads write logs, so they should be written asynchronously
    Logger::Instance().setWriter(make_shared<AsyncLogWriter>());
    auto dir = exeDir() + "test_paced_sender_reset_files/";
    try {
        for (auto paced_sender_ms : { 0, 20 }) {
            auto got = reconnect(dir, paced_sender_ms);
            expect(got == "100 100 ", "unexpected frames in the files: " + got);
        }
        testReenter(false);
        testReenter(true);
        testFlushTwice();
    } catch (const std::exception &ex) {
        cerr << "test_paced_sender_reset failed: " << ex.what() << endl;
        File::delete_file(dir);
        return 1;
    }
    cout << "test_paced_sender_reset passed" << endl;
    return 0;
}
#else
int main() {
    cout << "test_paced_sender_reset skipped" << endl;
    return 0;
}
#endif // ENABLE_MP4
