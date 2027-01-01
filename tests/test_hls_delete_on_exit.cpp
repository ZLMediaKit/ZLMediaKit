/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

// hls直播切片延时删除回归用例
// 覆盖: 到期后自动删除；进程退出前调用deleteDelayedFiles立即删除未到期的，此时事件线程仍在运行。录制、保留以及同名新流的切片不能删除。
// Regression test for the delayed deletion of the hls live segments: they are deleted after the delay, and those still waiting are deleted
// immediately by deleteDelayedFiles before the process exits, while the event threads are still running. The segments of the records, the kept
// ones and those of a new stream with the same name must not be deleted.

#include <iostream>
#include <memory>
#include <string>

#include "Common/config.h"
#include "Record/HlsMakerImp.h"
#include "Util/File.h"
#include "Util/util.h"

using namespace std;
using namespace toolkit;
using namespace mediakit;

namespace {

size_t countFiles(const string &dir, const string &suffix = "") {
    size_t ret = 0;
    File::scanDir(dir, [&](const string &path, bool is_dir) {
        ret += !is_dir && end_with(path, suffix);
        return true;
    }, true);
    return ret;
}

shared_ptr<HlsMakerImp> makeHls(const string &dir, uint32_t seg_number, bool seg_keep) {
    auto hls = make_shared<HlsMakerImp>(false, dir + "/hls.m3u8", "", 64 * 1024, 1, seg_number, seg_keep);
    for (auto i = 0; i < 3; ++i) {
        hls->inputData("data", 4, 1000 + i * 1000, true);
    }
    return hls;
}

void setDeleteDelay(int sec) {
    mINI::Instance()[Hls::kDeleteDelaySec] = sec;
    NOTICE_EMIT(BroadcastReloadConfigArgs, Broadcast::kBroadcastReloadConfig);
}

bool check(bool ok, const string &msg) {
    if (!ok) {
        cerr << "test_hls_delete_on_exit failed: " << msg << endl;
    }
    return ok;
}

bool testExpired(const string &dir) {
    setDeleteDelay(1);
    Ticker ticker;
    makeHls(dir, 3, false);
    // 3个切片以及索引文件
    // 3 segments and the index file
    if (!check(countFiles(dir) >= 4 || ticker.elapsedTime() >= 1000, "files are deleted before the delay expires")) {
        return false;
    }
    while (countFiles(dir) && ticker.elapsedTime() < 30 * 1000) {
        usleep(10 * 1000);
    }
    return check(!countFiles(dir), "files are not deleted after the delay") && check(ticker.elapsedTime() >= 900, "files are deleted too early");
}

bool testBeforeExit(const string &dir) {
    setDeleteDelay(3600);
    makeHls(dir + "/live", 3, false);
    makeHls(dir + "/record", 0, false);
    makeHls(dir + "/keep", 3, true);
    makeHls(dir + "/restart", 3, false);
    // 切片文件名精确到秒，等待1秒以上以免与新流重名
    // The names of the segments contain the time in seconds, wait for more than 1 second so that the new stream has different ones
    usleep(1100 * 1000);
    auto old_segments = countFiles(dir + "/restart", ".ts");
    auto restart = makeHls(dir + "/restart", 3, false);
    auto new_segments = countFiles(dir + "/restart", ".ts") - old_segments;

    auto record = countFiles(dir + "/record");
    auto keep = countFiles(dir + "/keep");
    if (!check(countFiles(dir + "/live") >= 4 && record >= 4 && keep >= 4 && old_segments == 3 && new_segments == 3, "files are not written")) {
        return false;
    }

    HlsMakerImp::deleteDelayedFiles();
    return check(!countFiles(dir + "/live"), "files of the closed stream are left")
        && check(countFiles(dir + "/record") == record, "files of the record are deleted")
        && check(countFiles(dir + "/keep") == keep, "files to keep are deleted")
        && check(countFiles(dir + "/restart", ".ts") == new_segments, "segments of the closed stream are left, or those of the new one are deleted");
}

} // namespace

int main() {
    auto dir = exeDir() + "test_hls_delete_on_exit_files";
    File::delete_file(dir, true);
    if (auto fp = File::create_file(dir + "/writable", "wb")) {
        fclose(fp);
    } else {
        cout << "test_hls_delete_on_exit skipped, can not write to " << dir << endl;
        return 0;
    }
    auto passed = testExpired(dir + "/expired") && testBeforeExit(dir);
    File::delete_file(dir, true);
    if (passed) {
        cout << "test_hls_delete_on_exit passed" << endl;
    }
    return passed ? 0 : 1;
}
