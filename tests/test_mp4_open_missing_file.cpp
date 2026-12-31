/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

// MP4文件打开方式回归用例
// 覆盖: 以读模式打开不存在的文件时只能失败，不得在磁盘上留下目录；写模式仍需自动创建目录。
// Regression tests for opening MP4 files: opening a missing file for reading must simply fail
// without leaving directories on disk, while write modes still create the directories.

#include <iostream>
#include <stdexcept>
#include <string>

#include "Record/MP4.h"
#include "Record/MP4Demuxer.h"
#include "Util/File.h"

using namespace std;
using namespace toolkit;

#ifdef ENABLE_MP4

using namespace mediakit;

namespace {

void expect(bool cond, const string &message) {
    if (!cond) {
        throw runtime_error(message);
    }
}

bool openFile(const string &path, const char *mode) {
    try {
        std::make_shared<MP4FileDisk>()->openFile(path.data(), mode);
        return true;
    } catch (const exception &) {
        return false;
    }
}

bool demuxFile(const string &path) {
    try {
        MultiMP4Demuxer().openMP4(path);
        return true;
    } catch (const exception &) {
        return false;
    }
}

void test(const string &work_dir) {
    // 读模式: 文件不存在时失败且不创建目录
    const string missing = work_dir + "missing/dir/a.mp4";
    expect(!openFile(missing, "rb"), "opening missing file should fail");
    expect(!demuxFile(missing), "demuxing missing file should fail");
    expect(!File::is_dir(work_dir), "reading must not create directories");

    // 写模式: 自动创建目录和文件，之后可以用读模式打开
    const string written = work_dir + "written/dir/a.mp4";
    expect(openFile(written, "wb+"), "writing should create the file and its directories");
    expect(File::is_dir(work_dir), "directories should be detectable");
    expect(openFile(written, "rb+"), "existing file should be opened for update");
}

} // namespace

int main() {
    Logger::Instance().setWriter(std::make_shared<AsyncLogWriter>());
    const string work_dir = exeDir() + "test_mp4_open_missing_file_tmp/";
    int ret = 0;
    File::delete_file(work_dir);
    try {
        test(work_dir);
        cout << "test_mp4_open_missing_file passed" << endl;
    } catch (const exception &ex) {
        cerr << "test_mp4_open_missing_file failed: " << ex.what() << endl;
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
