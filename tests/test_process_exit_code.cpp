/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

// 子进程被杀死或者无法获取其退出状态时，不能当作正常退出；子进程被回收后，不能再使用其pid
// A child process that is killed, or whose exit status is not available, must not be regarded as a normal exit. The pid of a child
// process must not be used any more after it is reaped
#include <cerrno>
#include <csignal>
#include <cstdlib>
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

static pid_t s_term_pid = 0;
static int s_term_count = 0;
static int s_stale_count = 0;
static int s_block_count = 0;
static bool s_interrupt_wait = false;

// 只允许给还未回收的子进程发信号，否则可能误杀其他进程
// Only send signals to a child process that is not reaped yet, otherwise another process may be killed
static int hookKill(pid_t pid, int sig) {
    siginfo_t info;
    if (pid <= 1 || waitid(P_PID, pid, &info, WEXITED | WNOHANG | WNOWAIT) != 0) {
        ++s_stale_count;
        errno = ESRCH;
        return -1;
    }
    if (sig == SIGTERM) {
        s_term_pid = pid;
        ++s_term_count;
    }
    return ::kill(pid, sig);
}

// 模拟等待时被信号打断
// Simulate that it is interrupted by a signal
static pid_t hookWaitpid(pid_t pid, int *status, int options) {
    if (s_interrupt_wait) {
        s_interrupt_wait = false;
        errno = EINTR;
        return -1;
    }
    return waitpid(pid, status, options);
}

// 检查子进程的栈是否释放
// Check that the stack of the child process is released
static void *hookMalloc(size_t size) {
    ++s_block_count;
    return malloc(size);
}

static void hookFree(void *ptr) {
    --s_block_count;
    free(ptr);
}

#define kill hookKill
#define waitpid hookWaitpid
#define malloc hookMalloc
#define free hookFree
#include "../server/Process.cpp"
#undef waitpid
#undef malloc
#undef free

static int s_failed = 0;

static void check(const string &name, int exit_code, int expected) {
    if (exit_code != expected) {
        cerr << name << ": exit code is " << exit_code << ", expected " << expected << endl;
        ++s_failed;
    }
}

static void expect(bool cond, const string &message) {
    if (!cond) {
        cerr << message << endl;
        ++s_failed;
    }
}

static int runShell(Process &process, const string &script) {
    process.run("/bin/sh -c '" + script + "'", "");
    process.wait(true);
    return process.exit_code();
}

int main() {
    // 启动者可能屏蔽了SIGTERM等信号，子进程会继承该设置，导致不能正常退出
    // SIGTERM or other signals may be blocked by the launcher. The child processes inherit this, so they would not exit normally
    sigset_t none;
    sigemptyset(&none);
    sigprocmask(SIG_SETMASK, &none, nullptr);
    // 启动者可能忽略了该信号
    // It may be ignored by the launcher
    signal(SIGCHLD, SIG_DFL);

    {
        Process process;
        check("run and destroy", runShell(process, "exit 3"), 3);
        expect(!process.wait(false), "it is not running after it is reaped");
        process.kill(0, true);
        check("kill after it is reaped", process.exit_code(), 3);
        check("run again", runShell(process, "exit 4"), 4);
    }
    expect(s_stale_count == 0, "no signal is sent after the child process is reaped");
    expect(s_block_count == 0, "the stack is released after the child process is reaped");

    // 后面的用例复用同一个对象
    // The same object is reused by all the cases below
    Process process;
    check("not started", process.exit_code(), -1);
    check("normal exit", runShell(process, "exit 0"), 0);
    check("exit with error", runShell(process, "exit 3"), 3);
    process.wait(true);
    check("wait again", process.exit_code(), 3);
    {
        // 子进程已被回收时不能再等待，否则会回收其他对象的子进程
        // It must not wait any more after its child process is reaped, otherwise it reaps the ones of other objects
        Process other;
        other.run("/bin/sh -c 'exit 6'", "");
        process.wait(true);
        other.wait(true);
        check("child process of another object", other.exit_code(), 6);
    }
    check("killed by SIGTERM", runShell(process, "kill -TERM $$"), 128 + SIGTERM);
    check("killed by SIGKILL", runShell(process, "kill -KILL $$"), 128 + SIGKILL);

    check("normal exit before kill", runShell(process, "exit 0"), 0);
    process.run("/bin/sh -c 'exec sleep 60'", "");
    expect(process.wait(false), "it is running");
    s_interrupt_wait = true;
    expect(process.wait(false), "it is still running if waitpid is interrupted");
    process.kill(0, true);
    // 重复调用时没有作用
    // It does nothing if it is called again
    process.kill(0, true);
    expect(s_term_count == 0, "it is killed at once");
    expect(!process.wait(false), "it is not running after it is killed");
    process.wait(true);
    check("wait after kill", process.exit_code(), -1);
    check("run after kill", runShell(process, "exit 5"), 5);

    // 非强制关闭时不能等待子进程退出，否则会卡住调用线程；子进程继承了对SIGTERM的屏蔽，所以不会退出
    // It must not wait for the child process to exit if it is not closed by force, otherwise the calling thread is blocked. The child
    // process inherits the signal mask that blocks SIGTERM, so it does not exit
    sigset_t term, old;
    sigemptyset(&term);
    sigaddset(&term, SIGTERM);
    pthread_sigmask(SIG_BLOCK, &term, &old);
    process.run("/bin/sh -c 'exec sleep 60'", "");
    pthread_sigmask(SIG_SETMASK, &old, nullptr);
    // 从这里开始才有其他线程写日志；不提前设置，以免在此之前启动子进程时已有多个线程
    // Other threads write logs only from here on. It is not set earlier, so that there is a single thread when the child processes above are
    // started
    Logger::Instance().setWriter(std::make_shared<AsyncLogWriter>());
    Ticker ticker;
    process.kill(10 * 1000);
    expect(ticker.elapsedTime() < 5000, "it returns at once if the process is not killed by force");
    expect(s_term_count == 1, "it is asked to exit if it is not killed by force");
    // 不等待上面的延时任务，直接关闭子进程
    // Close the child process directly instead of waiting for the delayed task of the call above
    if (hookKill(s_term_pid, SIGKILL) == 0) {
        waitpid(s_term_pid, nullptr, 0);
    }

    // 忽略SIGCHLD后子进程由系统自动回收，无法获取退出状态
    // The child process is reaped by the system if SIGCHLD is ignored, so its exit status is not available
    signal(SIGCHLD, SIG_IGN);
    check("exit status not available", runShell(process, "exit 0"), -1);

    expect(s_stale_count == 0, "no signal is sent to a process that is already reaped");
    if (s_failed) {
        return 1;
    }
    cout << "test_process_exit_code passed" << endl;
    return 0;
}
