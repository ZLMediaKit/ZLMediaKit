/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

// MP4点播文件路径限制回归用例
// 覆盖: 流名用分号串接多个文件时，每个文件都必须限制在该应用的点播目录内；
//       目录内的多文件点播、目录点播，以及明确指定文件路径(api加载)的行为保持不变。
// Regression tests for MP4 VOD path restriction: when a stream name joins several files with
// semicolons, every one of them must stay inside the VOD directory of the app. Multi-file and directory
// VOD inside it, and explicitly specified file paths (loading by api), keep working as before.

#include <iostream>
#include <stdexcept>
#include <string>

#include "Common/config.h"
#include "Extension/Factory.h"
#include "Record/MP4Muxer.h"
#include "Record/MP4Reader.h"
#include "Util/File.h"

using namespace std;
using namespace toolkit;
using namespace mediakit;

#ifdef ENABLE_MP4

namespace {

void expect(bool cond, const string &message) {
    if (!cond) {
        throw runtime_error(message);
    }
}

// 生成指定帧数的G711 mp4文件，每帧20毫秒
void makeMP4(const string &path, int frames) {
    auto track = Factory::getTrackByCodecId(CodecG711A, 8000, 1, 16);
    MP4Muxer muxer;
    muxer.openMP4(path);
    expect(muxer.addTrack(track), "add track failed: " + path);
    string payload(160, '\x55');
    for (int i = 0; i < frames; ++i) {
        auto frame = std::make_shared<FrameFromPtr>(CodecG711A, (char *)payload.data(), payload.size(), i * 20);
        frame->setIndex(track->getIndex());
        muxer.inputFrame(frame);
    }
    muxer.closeMP4();
}

// 返回打开的所有文件的总时长；打开失败返回0
uint64_t openDuration(const string &stream, const string &file_path = "") {
    try {
        auto reader = std::make_shared<MP4Reader>(MediaTuple { DEFAULT_VHOST, "record", stream, "" }, file_path);
        return reader->getDemuxer()->getDurationMS();
    } catch (const exception &) {
        return 0;
    }
}

void test(const string &work_dir) {
    const string root = work_dir + "root/";
    const string file_a = root + "record/live/a.mp4";
    const string file_b = root + "record/live/b.mp4";
    const string outside = work_dir + "outside/c.mp4";
    // 同一录像根目录下的其他应用，以及与点播目录同前缀的兄弟目录
    const string other_app = root + "other/c.mp4";
    const string sibling = root + "record_other/c.mp4";
    makeMP4(file_a, 50);
    makeMP4(file_b, 100);
    makeMP4(outside, 200);
    makeMP4(other_app, 200);
    makeMP4(sibling, 200);
    makeMP4(root + "record/semi;colon/a.mp4", 50);

    mINI::Instance()[Protocol::kMP4SavePath] = work_dir + "root";

    // 明确指定文件路径: 不限制目录，单文件、多文件都可用
    const auto len_a = openDuration("api", file_a);
    const auto len_b = openDuration("api", file_b);
    const auto len_outside = openDuration("api", outside);
    expect(len_a && len_b > len_a && len_outside > len_b, "explicit file path should be opened");
    expect(openDuration("api", file_a + ";" + outside) == len_a + len_outside, "explicit multi files should be opened");

    // 点播目录内的点播
    expect(openDuration("live/a.mp4") == len_a, "single file vod should work");
    expect(openDuration("live") == len_a + len_b, "directory vod should work");
    expect(openDuration("semi;colon") == len_a, "directory vod with semicolon in its name should work");
    expect(openDuration("live/a.mp4;" + file_b) == len_a + len_b, "multi files should work with full path");
    expect(openDuration("live/a.mp4;live/b.mp4") == len_a + len_b, "multi files should work with relative path");

    // 点播目录之外的文件，无论位于第几个都不能打开
    expect(!openDuration("live/a.mp4;" + outside), "second file outside must be rejected");
    expect(!openDuration("live/a.mp4;" + file_b + ";" + outside), "third file outside must be rejected");
    expect(!openDuration("live/a.mp4;" + other_app), "file of another app must be rejected");
    expect(!openDuration("live/a.mp4;../other/c.mp4"), "parent directory must be rejected");
    expect(!openDuration("live/a.mp4;" + sibling), "sibling directory with same prefix must be rejected");
    // 单文件的上级目录由 MediaTuple::check() 拒绝
    expect(!openDuration("../../outside/c.mp4"), "single file outside must be rejected");
}

} // namespace

int main() {
    const string work_dir = exeDir() + "test_mp4_vod_path_limit_tmp/";
    int ret = 0;
    File::delete_file(work_dir);
    try {
        test(work_dir);
        cout << "test_mp4_vod_path_limit passed" << endl;
    } catch (const exception &ex) {
        cerr << "test_mp4_vod_path_limit failed: " << ex.what() << endl;
        ret = -1;
    }
    File::delete_file(work_dir);
    return ret;
}

#else

int main() {
    cout << "ENABLE_MP4 is off, skipped" << endl;
    return 0;
}

#endif // ENABLE_MP4
