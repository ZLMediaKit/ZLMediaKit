/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

// 子进程被杀死或者无法获取其退出状态时，不能当作正常退出
// A child process that is killed, or whose exit status is not available, must not be regarded as a normal exit
#include <cerrno>
#include <csignal>
#include <iostream>
#include <string>
#include <fcntl.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>
#include "Poller/EventPoller.h"
#include "Util/File.h"
#include "Util/TimeTicker.h"
#include "Util/logger.h"
#include "Util/util.h"
#include "Util/uv_errno.h"

static int s_term_count = 0;

// 只允许给还未回收的子进程发信号，否则可能误杀其他进程
// Only send signals to a child process that is not reaped yet, otherwise another process may be killed
static int hookKill(pid_t pid, int sig) {
    siginfo_t info;
    if (pid <= 1 || waitid(P_PID, pid, &info, WEXITED | WNOHANG | WNOWAIT) != 0) {
        errno = ESRCH;
        return -1;
    }
    s_term_count += sig == SIGTERM;
    return ::kill(pid, sig);
}

#define kill hookKill
#include "../server/Process.cpp"

static int s_failed = 0;

static void check(const string &name, int exit_code, int expected) {
    if (exit_code != expected) {
        cerr << name << ": exit code is " << exit_code << ", expected " << expected << endl;
        ++s_failed;
    }
}

static int runShell(Process &process, const string &script) {
    process.run("/bin/sh -c '" + script + "'", "");
    process.wait(true);
    return process.exit_code();
}

int main() {
    // 启动者可能忽略了该信号
    // It may be ignored by the launcher
    signal(SIGCHLD, SIG_DFL);

    // 后面的用例复用同一个对象
    // The same object is reused by all the cases below
    Process process;
    check("not started", process.exit_code(), -1);
    check("normal exit", runShell(process, "exit 0"), 0);
    check("exit with error", runShell(process, "exit 3"), 3);
    process.wait(true);
    check("wait again", process.exit_code(), 3);
    check("killed by SIGTERM", runShell(process, "kill -TERM $$"), 128 + SIGTERM);
    check("killed by SIGKILL", runShell(process, "kill -KILL $$"), 128 + SIGKILL);

    check("normal exit before kill", runShell(process, "exit 0"), 0);
    process.run("/bin/sh -c 'exec sleep 60'", "");
    if (!process.wait(false)) {
        cerr << "the process is expected to be running" << endl;
        ++s_failed;
    }
    process.kill(0, true);
    if (s_term_count) {
        cerr << "the process is expected to be killed at once" << endl;
        ++s_failed;
    }
    process.wait(true);
    check("wait after kill", process.exit_code(), -1);
    check("run after kill", runShell(process, "exit 5"), 5);

    // 忽略SIGCHLD后子进程由系统自动回收，无法获取退出状态
    // The child process is reaped by the system if SIGCHLD is ignored, so its exit status is not available
    signal(SIGCHLD, SIG_IGN);
    check("exit status not available", runShell(process, "exit 0"), -1);

    if (s_failed) {
        return 1;
    }
    cout << "test_process_exit_code passed" << endl;
    return 0;
}
