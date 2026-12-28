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
// 覆盖: 视频有B帧时，pts来回变化，录制的文件仍应按设定的时长切片。
// Regression test for splitting the recorded mp4 files: the pts goes back and forth if the video has B-frames, the files should still be split by the
// configured duration.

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

using namespace std;
using namespace toolkit;
using namespace mediakit;

#ifdef ENABLE_MP4
namespace {

// 录制60秒的25帧每秒视频，每2秒一个关键帧，返回所有文件的时长
// Records a 25fps video for 60 seconds with a keyframe every 2 seconds, and returns the duration of all the files
vector<float> record(const string &path, size_t max_second, bool have_b_frame, bool have_sei) {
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
        recorder.addTrack(std::make_shared<H264Track>(sps, pps, 0, 0));
        recorder.addTrackCompleted();
        for (int64_t i = 0; i < 60 * 25; ++i) {
            bool key = i % 50 == 0;
            string data(key ? "\x00\x00\x00\x01\x65\x88\x84" : "\x00\x00\x00\x01\x41\x9A\x02", 7);
            // 每4帧中，第1帧为P帧，最后才显示
            // The first one of every 4 frames is a P-frame, which is displayed last
            auto cts = have_b_frame && i % 4 == 0 ? 160 : 0;
            auto dts = 10000 + i * 40;
            if (have_sei) {
                // rtsp的SEI帧的dts等于pts
                // The dts of SEI is its pts for rtsp
                string sei("\x00\x00\x00\x01\x06\x05\x01\x00\x80", 9);
                recorder.inputFrame(Factory::getFrameFromBuffer(CodecH264, std::make_shared<BufferString>(sei), dts + cts, dts + cts));
            }
            recorder.inputFrame(Factory::getFrameFromBuffer(CodecH264, std::make_shared<BufferString>(data + string(100, '\xFF')), dts, dts + cts));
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

void testSplit(const string &path, bool have_b_frame, bool have_sei) {
    // 超过9秒后，在下一个关键帧切片，所以每个文件10秒，共6个
    // It is split at the next keyframe after exceeding 9 seconds, so each file is 10 seconds long and there are 6 files
    auto files = record(path, 9, have_b_frame, have_sei);
    string str;
    bool ok = files.size() == 6;
    for (auto &len : files) {
        str += " " + to_string(len);
        ok = ok && len > 9.5 && len < 10.5;
    }
    if (!ok) {
        throw runtime_error(string(have_b_frame ? "with" : "without") + " B-frames, " + (have_sei ? "with" : "without") + " SEI, unexpected duration of files:" + str);
    }
}

} // namespace
#endif // ENABLE_MP4

int main() {
#ifdef ENABLE_MP4
    auto path = exeDir() + "test_mp4_record_split_files/";
    int ret = 0;
    try {
        testSplit(path, false, false);
        testSplit(path, true, false);
        testSplit(path, true, true);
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
