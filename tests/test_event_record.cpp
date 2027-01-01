/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

// 事件录制(startRecord)回归用例
// 覆盖: 同时回溯和后向录制时，无论环形缓存中是否有未派发的帧，交界处都不应重复或缺少帧。
// Regression test for the event recording (startRecord): no frame should be duplicated or lost between the history and the frames recorded afterwards,
// whether there are frames in the ring buffer that are not dispatched yet or not.

#include <functional>
#include <iostream>
#include <stdexcept>
#include <string>

#include "Common/MultiMediaSourceMuxer.h"
#include "Common/config.h"
#include "Extension/Factory.h"
#include "Record/MP4Demuxer.h"
#include "Util/File.h"
#include "ext-codec/H264.h"

using namespace std;
using namespace toolkit;
using namespace mediakit;

#ifdef ENABLE_MP4
namespace {

// 只在其归属线程使用
// Only used in its owner thread
class Stream : public MediaSourceEvent, public std::enable_shared_from_this<Stream> {
public:
    using Ptr = std::shared_ptr<Stream>;

    void create(const string &save_path) {
        ProtocolOption option;
        option.mp4_save_path = save_path;
        option.enable_rtsp = option.enable_rtmp = option.enable_ts = option.enable_fmp4 = false;
        option.enable_hls = option.enable_hls_fmp4 = option.enable_mp4 = false;
        option.add_mute_audio = false;
        option.modify_stamp = ProtocolOption::kModifyStampOff;
        muxer = std::make_shared<MultiMediaSourceMuxer>(MediaTuple { DEFAULT_VHOST, "live", "test_event_record", "" }, 0, option);
        muxer->setMediaListener(shared_from_this());
        muxer->addTrack(std::make_shared<H264Track>(
            string("\x67\x42\xC0\x1F\xDA\x01\x40\x16\xE8\x40\x00\x00\x03\x00\x40\x00\x00\x0F\x23\xC6\x0C\xA8", 22), string("\x68\xCE\x3C\x80", 4), 0, 0));
        muxer->addTrackCompleted();
    }

    // 输入若干帧，每帧间隔40毫秒，帧的内容为其序号，第0和第7帧为关键帧
    // Inputs some frames with an interval of 40ms, the content of each frame is its index, and the frames 0 and 7 are keyframes
    void input(int count) {
        for (; count > 0; --count) {
            auto index = _index++;
            auto data = std::make_shared<BufferString>(string("\x00\x00\x00\x01", 4) + (index % 7 == 0 && index < 14 ? "\x65\x88" : "\x41\x9A") + string(16, index + 1));
            muxer->inputFrame(Factory::getFrameFromBuffer(CodecH264, std::move(data), index * 40, index * 40));
        }
    }

    EventPoller::Ptr getOwnerPoller(MediaSource &) override { return poller; }

    void onReaderChanged(MediaSource &, int) override {
        if (on_reader_changed) {
            on_reader_changed();
        }
    }

    EventPoller::Ptr poller = EventPollerPool::Instance().getPoller();
    MultiMediaSourceMuxer::Ptr muxer;
    function<void()> on_reader_changed;

private:
    int _index = 0;
};

// 返回文件中所有帧的序号
// Returns the indexes of all the frames in the file
string readFile(const string &path) {
    string ret;
    MP4Demuxer demuxer;
    try {
        demuxer.openMP4(path);
    } catch (const std::exception &) {
        // 文件还未写完
        // The file is not finished yet
        return ret;
    }
    bool key = false, eof = false;
    while (!eof) {
        if (auto frame = demuxer.readFrame(key, eof)) {
            ret += to_string(frame->data()[frame->size() - 1] - 1) + " ";
        }
    }
    return ret;
}

// 有其他读取者时，环形缓存中的帧可能还未派发；否则开始录制时才创建派发器
// If there is another reader, the frames in the ring buffer may not be dispatched yet, otherwise the dispatcher is created when starting to record
void testRecord(const string &save_path, bool have_reader, int forward_ms, int first, int last) {
    string path;
    auto stream = std::make_shared<Stream>();
    MultiMediaSourceMuxer::RingType::RingReader::Ptr reader;
    stream->poller->sync([&]() {
        stream->create(save_path);
        if (have_reader) {
            reader = stream->muxer->getFrameReader();
        }
        stream->input(5);
    });
    stream->poller->sync([&]() {
        stream->input(5);
        // 观看人数变化时也输入一帧
        // Also input a frame when the number of readers is changed
        stream->on_reader_changed = [&]() { stream->input(1); };
        path = stream->muxer->startRecord("test.mp4", 10 * 1000, forward_ms);
        stream->on_reader_changed = nullptr;
        stream->input(5);
    });
    stream->poller->sync([&]() { stream->input(60); });

    string expected;
    for (; first <= last; ++first) {
        expected += to_string(first) + " ";
    }
    // 文件在后台线程关闭，等待其完成；最后一帧由MP4Muxer缓存，不检查
    // The file is closed in a background thread, wait for it; the last frame is cached by MP4Muxer and not checked
    string frames;
    for (auto i = 0; i < 500 && (frames = readFile(path)).compare(0, expected.size(), expected); ++i) {
        usleep(10 * 1000);
    }
    stream->poller->sync([&]() {
        reader = nullptr;
        stream->muxer = nullptr;
    });
    if (frames.compare(0, expected.size(), expected)) {
        throw runtime_error(string(have_reader ? "with" : "without") + " another reader, forward " + to_string(forward_ms) + "ms, unexpected frames: " + frames);
    }
}

} // namespace
#endif // ENABLE_MP4

int main() {
    Logger::Instance().setWriter(std::make_shared<AsyncLogWriter>());
#ifdef ENABLE_MP4
    auto path = exeDir() + "test_event_record_files/";
    int ret = 0;
    try {
        // 缓存中有未派发的帧，包括一个关键帧
        // There are frames in the cache that are not dispatched yet, including a keyframe
        testRecord(path + "1", true, 1000, 0, 29);
        testRecord(path + "2", false, 1000, 7, 34);
        // 只回溯时，应包含未派发的帧
        // The frames that are not dispatched yet should be included if there is only the history
        testRecord(path + "3", true, 0, 7, 8);
    } catch (const std::exception &ex) {
        cerr << "test_event_record failed: " << ex.what() << endl;
        ret = 1;
    }
    File::delete_file(path, true);
    if (ret) {
        return ret;
    }
#endif // ENABLE_MP4
    cout << "test_event_record passed" << endl;
    return 0;
}
