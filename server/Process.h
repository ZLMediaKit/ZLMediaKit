/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#ifndef ZLMEDIAKIT_PROCESS_H
#define ZLMEDIAKIT_PROCESS_H

#if defined(_WIN32)
#if !defined(__MINGW32__)
typedef int pid_t;
#endif
#else
#include <sys/wait.h>
#endif // _WIN32

#include <fcntl.h>
#include <string>

class Process {
public:
    Process();
    ~Process();
    void run(const std::string &cmd, std::string log_file);
    // 通知进程退出，max_delay毫秒后仍未退出则强制关闭(windows下总是立即强制关闭)；force为true时等待进程退出后才返回
    // Ask the process to exit, and force close it if it is still running after max_delay milliseconds (it is always closed by force
    // at once on Windows). If force is true, return after the process exits
    void kill(int max_delay,bool force = false);
    bool wait(bool block = true);
    // 未能获取到退出代码时返回-1
    // Returns -1 if the exit code is not available
    int exit_code();
    // 最近一次run实际使用的日志文件，文件名带有后缀
    // The log file really used by the last run, its name has a suffix
    const std::string &log_file() const;
private:
    std::string _log_file;
    int _exit_code = -1;
    pid_t _pid = -1;
    void *_handle = nullptr;
#if (defined(__linux) || defined(__linux__))
    void *_process_stack = nullptr;
#endif
};


#endif //ZLMEDIAKIT_PROCESS_H
