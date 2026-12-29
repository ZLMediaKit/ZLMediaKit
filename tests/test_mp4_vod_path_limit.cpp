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
//       非法 vhost/app/stream（含 ..、.、\、NUL）必须在打开任何文件前被 MediaTuple::check() 拒绝；
//       符号链接逃逸、反斜杠路径穿越、越界目录与只读文件点播均按预期处理；
//       目录内的多文件点播、目录点播，以及明确指定文件路径(api加载)的行为保持不变。
// Regression tests for MP4 VOD path restriction: when a stream name joins several files with
// semicolons, every one of them must stay inside the VOD directory of the app; invalid tuples
// (.., ., \, NUL) must be rejected by MediaTuple::check() before opening any file; symlink escapes,
// backslash traversal, outside directories, and read-only MP4 playback are handled safely while
// valid multi-file/directory VOD and explicit file paths keep working as before.

#include <iostream>
#include <stdexcept>
#include <string>

#if !defined(_WIN32)
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "Common/config.h"
#include "Extension/Factory.h"
#include "Record/MP4Muxer.h"
#include "Record/MP4Reader.h"
#include "Util/File.h"
#include "Util/onceToken.h"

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
uint64_t openDuration(const string &stream, const string &file_path = "", const string &vhost = DEFAULT_VHOST) {
    try {
        auto reader = std::make_shared<MP4Reader>(MediaTuple { vhost, "record", stream, "" }, file_path);
        return reader->getDemuxer()->getDurationMS();
    } catch (const exception &) {
        return 0;
    }
}

// 断言在打开文件前就因 MediaTuple::check() 抛出 invalid_argument，而非进入 openMP4 抛打开失败
void expectRejectedByTupleCheck(
    const string &vhost, const string &app, const string &stream, const string &expected_substr,
    const string &file_path = "") {
    try {
        auto reader = std::make_shared<MP4Reader>(MediaTuple { vhost, app, stream, "" }, file_path);
        (void)reader;
        throw runtime_error("expected tuple check failure for stream: " + stream);
    } catch (const invalid_argument &ex) {
        expect(
            string(ex.what()).find(expected_substr) != string::npos,
            string("unexpected invalid_argument message: ") + ex.what());
    }
}

uint64_t openDemuxerDuration(const string &files_string, const string &root_dir) {
    try {
        MultiMP4Demuxer demuxer;
        demuxer.openMP4(files_string, root_dir);
        return demuxer.getDurationMS();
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
    const string vhost_a_file = root + "vhost_a/record/live/a.mp4";
    const string vhost_b_file = root + "vhost_b/record/live/c.mp4";
    makeMP4(file_a, 50);
    makeMP4(file_b, 100);
    makeMP4(outside, 200);
    makeMP4(other_app, 200);
    makeMP4(sibling, 200);
    makeMP4(vhost_a_file, 50);
    makeMP4(vhost_b_file, 200);
    makeMP4(root + "record/semi;colon/a.mp4", 50);

    mINI::Instance()[Protocol::kMP4SavePath] = work_dir + "root";
    mINI::Instance()[General::kEnableVhost] = false;
    onceToken restore_config(nullptr, []() { mINI::Instance()[General::kEnableVhost] = false; });

    // 明确指定文件路径: 不限制目录，单文件、多文件与仅解复用(stream为空)都可用
    const auto len_a = openDuration("api", file_a);
    const auto len_b = openDuration("api", file_b);
    const auto len_outside = openDuration("api", outside);
    expect(len_a && len_b > len_a && len_outside > len_b, "explicit file path should be opened");
    expect(openDuration("api", file_a + ";" + outside) == len_a + len_outside, "explicit multi files should be opened");
    expect(openDuration("", file_a) == len_a, "demux-only mode with empty stream should still work");
    // 明确指定文件路径但需要注册 MediaSource 时，非法流名同样应在打开文件前被拒绝
    expectRejectedByTupleCheck(DEFAULT_VHOST, "record", "../bad", "invalid media stream", work_dir + "nonexistent.mp4");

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
    expect(!openDuration("live/a.mp4;" + root + "record/../other/c.mp4"), "root prefix plus parent dir must be rejected");

    // 空段、首尾分号与单分号不得绕过限制
    expect(!openDuration(";" + outside), "leading semicolon outside must be rejected");
    expect(!openDuration("live/a.mp4;;" + outside), "empty middle segment outside must be rejected");
    expect(!openDuration(";"), "standalone semicolon must be rejected");
    expect(openDuration("live/a.mp4;") == len_a, "trailing semicolon on valid in-root file should stay inside root");

    // 非法 MediaTuple（..、.、反斜杠、NUL）必须在打开文件之前被拒绝，而不是先打开/扫描文件再拒绝
    // 使用不存在的文件名作为后缀，可确保若先进入 openMP4 会抛 runtime_error 而非 invalid_argument
    expectRejectedByTupleCheck(DEFAULT_VHOST, "record", "../nonexistent.mp4", "invalid media stream");
    expectRejectedByTupleCheck(DEFAULT_VHOST, "record", "../../outside/c.mp4", "invalid media stream");
    expectRejectedByTupleCheck(DEFAULT_VHOST, "record", ".", "invalid media stream");
    expectRejectedByTupleCheck(DEFAULT_VHOST, "record", "..", "invalid media stream");
    expectRejectedByTupleCheck(DEFAULT_VHOST, "record", "live/../../nonexistent.mp4", "invalid media stream");
    expectRejectedByTupleCheck(DEFAULT_VHOST, "record", "..\\..\\nonexistent.mp4", "invalid media stream");
    expectRejectedByTupleCheck(DEFAULT_VHOST, "record", "live/a.mp4;..\\..\\nonexistent.mp4", "invalid media stream");
    expectRejectedByTupleCheck(DEFAULT_VHOST, "record", string("live/a.mp4\0extra", 16), "invalid media stream");

    // 开启 enableVhost 时，vhost 同样受目录隔离且非法 vhost 在打开文件前被拒绝
    mINI::Instance()[General::kEnableVhost] = true;
    expect(openDuration("live/a.mp4", "", "vhost_a") == len_a, "vhost vod should work");
    expect(!openDuration("live/a.mp4;" + vhost_b_file, "", "vhost_a"), "cross-vhost semicolon read must be rejected");
    expectRejectedByTupleCheck("..", "record", "other/c.mp4", "invalid media vhost");
    expectRejectedByTupleCheck("..", "record", "nonexistent.mp4", "invalid media vhost");
    mINI::Instance()[General::kEnableVhost] = false;

    // 直接调用 MultiMP4Demuxer::openMP4(..., root_dir) 的纵深校验：反斜杠穿越、越界目录与越界前缀
    const string record_root = root + "record";
    expect(openDemuxerDuration(file_a + ";" + file_b, record_root) == len_a + len_b, "direct demuxer in-root files should work");
    expect(!openDemuxerDuration(work_dir + "outside", record_root), "direct demuxer outside directory must be rejected");
    expect(!openDemuxerDuration("../outside", record_root), "direct demuxer parent directory must not clamp to root");
    expect(!openDemuxerDuration(".", record_root), "direct demuxer dot directory must not scan entire root");
    expect(!openDemuxerDuration("live/a.mp4;sub/../live", record_root), "direct demuxer parent segment collapsing semicolon must be rejected");
    expect(!openDemuxerDuration(file_a + ";..\\..\\outside\\c.mp4", record_root), "direct demuxer backslash traversal must be rejected");
    expect(!openDemuxerDuration(file_a + ";" + record_root + "/../other/c.mp4", record_root), "direct demuxer normalized escape must be rejected");

#if !defined(_WIN32)
    // 符号链接逃逸校验与只读 MP4 文件可读性
    const string symlink_outside_file = root + "record/live/escape_file.mp4";
    const string symlink_outside_dir = root + "record/escape_dir";
    const string symlink_inner_file = root + "record/inner_link.mp4";
    const string dir_with_escape_file = root + "record/dir_with_escape";
    const string nested_escape_file = dir_with_escape_file + "/link.mp4";
    const string dir_with_escape_subdir = root + "record/dir_with_subdir_escape";
    const string nested_escape_subdir = dir_with_escape_subdir + "/sub";
    const string symlink_root = work_dir + "root_link";
    const string readonly_file = root + "record/readonly.mp4";

    makeMP4(dir_with_escape_file + "/ok.mp4", 50);
    makeMP4(dir_with_escape_subdir + "/ok.mp4", 50);
    makeMP4(readonly_file, 50);

    expect(symlink(outside.c_str(), symlink_outside_file.c_str()) == 0, "create file symlink failed");
    expect(symlink((work_dir + "outside").c_str(), symlink_outside_dir.c_str()) == 0, "create dir symlink failed");
    expect(symlink(file_a.c_str(), symlink_inner_file.c_str()) == 0, "create inner symlink failed");
    expect(symlink(outside.c_str(), nested_escape_file.c_str()) == 0, "create nested file symlink failed");
    expect(symlink((work_dir + "outside").c_str(), nested_escape_subdir.c_str()) == 0, "create nested dir symlink failed");
    expect(symlink((work_dir + "root").c_str(), symlink_root.c_str()) == 0, "create root symlink failed");
    expect(chmod(readonly_file.c_str(), 0444) == 0, "chmod readonly mp4 failed");

    onceToken cleanup_posix(nullptr, [&]() {
        unlink(symlink_outside_file.c_str());
        unlink(symlink_outside_dir.c_str());
        unlink(symlink_inner_file.c_str());
        unlink(nested_escape_file.c_str());
        unlink(nested_escape_subdir.c_str());
        unlink(symlink_root.c_str());
        chmod(readonly_file.c_str(), 0644);
        mINI::Instance()[Protocol::kMP4SavePath] = work_dir + "root";
    });

    // 只读权限的 MP4 文件应可正常以只读模式打开点播
    expect(openDuration("readonly.mp4") == len_a, "read-only mp4 file should be playable");

    // 指向目录外的符号链接（单文件、多文件、目录、目录内嵌套）一律拒绝
    expect(!openDuration("live/escape_file.mp4"), "file symlink escaping root must be rejected");
    expect(!openDuration("live/a.mp4;live/escape_file.mp4"), "semicolon file symlink escaping root must be rejected");
    expect(!openDuration("escape_dir"), "dir symlink escaping root must be rejected");
    expect(!openDuration("escape_dir/c.mp4"), "file under escaping dir symlink must be rejected");
    expect(!openDuration("dir_with_escape"), "directory containing escaping file symlink must be rejected");
    expect(!openDuration("dir_with_subdir_escape"), "directory containing escaping subdir symlink must be rejected");

    // 目录内部的符号链接与 mp4_save_path 自身位于符号链接目录下时仍正常工作
    expect(openDuration("inner_link.mp4") == len_a, "in-root symlink should remain playable");
    mINI::Instance()[Protocol::kMP4SavePath] = symlink_root;
    expect(openDuration("live/a.mp4") == len_a, "symlinked mp4_save_path root should remain playable");
    expect(!openDuration("live/escape_file.mp4"), "escaping symlink under symlinked root must still be rejected");
#endif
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
