/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

// 用shell脚本代替ffmpeg，验证截图的结果，以及超时后子进程被结束并回收
// Use shell scripts instead of ffmpeg to test the result of a snapshot, and that the child process is closed and reaped after a timeout
// windows下没有shell脚本，只验证子进程的日志
// There are no shell scripts on Windows, so only the log of the child process is tested there
#include <iostream>
#include <stdexcept>
#include <string>

#define EXPECT(exp) \
    do { \
        if (!(exp)) { \
            throw runtime_error(string("line ") + to_string(__LINE__) + ": " #exp); \
        } \
    } while (0)

#ifndef _WIN32
#include <cerrno>
#include <csignal>
#include <future>
#include <memory>
#include <mutex>
#include <set>
#include <thread>
#include <fcntl.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>
#include "Codec/Transcode.h"
#include "Common/MediaSource.h"
#include "Common/MultiMediaSourceMuxer.h"
#include "Common/config.h"
#include "Network/sockutil.h"
#include "Player/MediaPlayer.h"
#include "Poller/EventPoller.h"
#include "Thread/WorkThreadPool.h"
#include "Util/File.h"
#include "Util/TimeTicker.h"
#include "Util/logger.h"
#include "Util/util.h"
#include "Util/uv_errno.h"

using namespace std;
using namespace toolkit;

// 操作过子进程的线程
// The threads that used the child process
static mutex s_mtx;
static set<thread::id> s_threads;
// 给已被回收的子进程发信号的次数
// The number of signals sent to a child process that is already reaped
static int s_stale_count = 0;
// 大于0时，第一次等待直到子进程退出，且从开始截图起经过了该时间(毫秒)
// If it is greater than 0, the first sleep lasts until the child process exits, and this time (ms) has passed since the snapshot is started
static uint64_t s_sleep_until = 0;
// 创建Ticker时会用到Logger，所以不能是全局变量，否则Logger先于它使用的全局字符串创建，退出时会访问已释放的字符串
// Creating a Ticker uses the Logger, so it must not be a global variable. Otherwise the Logger is created before a global string it uses, and
// accesses that string after it is freed at exit
static Ticker &getTicker() {
    static Ticker ticker;
    return ticker;
}
// 模拟启动子进程失败
// Simulate that a child process can not be started
static bool s_fork_fail = false;

static void recordThread() {
    lock_guard<mutex> lock(s_mtx);
    s_threads.emplace(this_thread::get_id());
}

// 只允许给还未回收的子进程发信号，否则可能误杀其他进程
// Only send signals to a child process that is not reaped yet, otherwise another process may be killed
static int hookKill(pid_t pid, int sig) {
    recordThread();
    siginfo_t info;
    if (pid <= 1 || waitid(P_PID, pid, &info, WEXITED | WNOHANG | WNOWAIT) != 0) {
        lock_guard<mutex> lock(s_mtx);
        ++s_stale_count;
        errno = ESRCH;
        return -1;
    }
    return ::kill(pid, sig);
}

static pid_t hookWaitpid(pid_t pid, int *status, int options) {
    recordThread();
    return waitpid(pid, status, options);
}

static void hookUsleep(int us) {
    if (s_sleep_until) {
        siginfo_t info;
        waitid(P_ALL, 0, &info, WEXITED | WNOWAIT);
        while (getTicker().elapsedTime() <= s_sleep_until) {
            usleep(1000);
        }
        s_sleep_until = 0;
    }
    usleep(us);
}

static bool forkFail() {
    errno = EAGAIN;
    return s_fork_fail;
}

// 各系统启动子进程的函数不同；vfork不能在其他函数中调用，所以直接用宏替换
// The function that starts a child process depends on the system. vfork must not be called in another function, so use macros directly
#define fork() (forkFail() ? -1 : fork())
#define vfork() (forkFail() ? -1 : vfork())
#define clone(...) (forkFail() ? -1 : clone(__VA_ARGS__))
#define kill hookKill
#define waitpid hookWaitpid
#define usleep hookUsleep
#include "../server/Process.cpp"
#include "../server/FFmpegSource.cpp"
#undef fork
#undef vfork
#undef clone
#undef kill
#undef waitpid
#undef usleep

// 代替System.cpp
// Instead of System.cpp
string System::execute(const string &) {
    return "";
}

struct Result {
    int called = 0;
    bool success = false;
    string message;
    // 执行回调时，子进程是否都已被回收
    // Whether all child processes are reaped when the callback is called
    bool reaped = false;
    uint64_t elapsed_ms = 0;
};

// 脚本中的$1为截图文件路径
// $1 in the script is the path of the picture
static Result makeSnap(const string &script, const string &path, float timeout_sec) {
    {
        lock_guard<mutex> lock(s_mtx);
        s_threads.clear();
    }
    File::delete_file(path);
    // 回调被释放后才得到结果，所以未执行或重复执行都能发现
    // The result is available after the callback is released, so it is found out if the callback is not called or called again
    auto promise = make_shared<std::promise<Result>>();
    auto future = promise->get_future();
    getTicker().resetTime();
    {
        shared_ptr<Result> result(new Result, [promise](Result *ptr) {
            promise->set_value(*ptr);
            delete ptr;
        });
        FFmpegSnap::makeSnap(false, script, path, timeout_sec, [result](bool success, const string &message) {
            ++result->called;
            result->success = success;
            result->message = message;
            result->reaped = waitpid(-1, nullptr, WNOHANG) == -1 && errno == ECHILD;
            result->elapsed_ms = getTicker().elapsedTime();
        });
    }
    auto ret = future.get();
    EXPECT(ret.called == 1);
    EXPECT(ret.reaped);
    lock_guard<mutex> lock(s_mtx);
    EXPECT(s_threads.size() == (s_fork_fail ? 0u : 1u));
    EXPECT(s_stale_count == 0);
    return ret;
}

static void runTests() {
    // 启动者可能忽略了SIGCHLD，此时无法获取退出代码
    // SIGCHLD may be ignored by the launcher, then the exit code is not available
    signal(SIGCHLD, SIG_DFL);
    // 只用一个后台线程，以便测试排队的时间
    // Only use one work thread, to test the time waiting for it
    WorkThreadPool::setPoolSize(1);
    mINI::Instance()[FFmpeg::kBin] = "/bin/sh";
    mINI::Instance()[FFmpeg::kSnap] = "%s -c '%s' sh %s";
    mINI::Instance()[FFmpeg::kLog] = "";

    const string dir = exeDir() + "test_snap_timeout_tmp/";
    const string path = dir + "snap.jpeg";
    EXPECT(File::create_path(path, 0777));

    auto result = makeSnap("echo picture > $1", path, 60);
    EXPECT(result.success && result.message.empty());
    EXPECT(!makeSnap("echo half > $1; exit 1", path, 60).success);
    EXPECT(!makeSnap("exit 0", path, 60).success);

    // 在时限内完成，但超过时限后才发现，仍是成功
    // It is finished in time, but this is found out after the time is up, it is still a success
    s_sleep_until = 500;
    result = makeSnap("sleep 0.05; echo picture > $1", path, 0.5);
    EXPECT(result.success && result.elapsed_ms > 500);

    // 超时后先通知子进程正常退出，即使退出代码为0也是失败
    // The child process is asked to exit normally after the timeout. It is a failure even if the exit code is 0
    result = makeSnap("trap \"echo 1 > $1.term; exit 0\" TERM; echo half > $1; while :; do sleep 0.01; done", path, 1);
    EXPECT(!result.success && result.elapsed_ms >= 1000 && result.elapsed_ms < 3000);
    EXPECT(File::fileExist(path + ".term"));

    // 子进程忽略该通知时，2秒后强制结束
    // If the child process ignores it, it is closed by force after 2 seconds
    result = makeSnap("trap \"\" TERM; echo half > $1; exec sleep 60", path, 1);
    EXPECT(!result.success && result.elapsed_ms >= 3000 && result.elapsed_ms < 10000);
    EXPECT(result.message == "make snap timeout\r\n");

    // 等待后台线程的时间也计入超时
    // The time waiting for the work thread is included in the timeout
    WorkThreadPool::Instance().getPoller()->async([]() { usleep(900 * 1000); }, false);
    result = makeSnap("exec sleep 60", path, 1);
    EXPECT(!result.success && result.elapsed_ms < 1800);

    // 启动子进程失败时也要执行回调
    // The callback is also called if the child process can not be started
    s_fork_fail = true;
    result = makeSnap("exit 0", path, 60);
    s_fork_fail = false;
    EXPECT(!result.success && !result.message.empty() && result.elapsed_ms < 5000);

    // 没有日志文件时，没有失败的原因
    // The reason of the failure is not available without a log file
    EXPECT(makeSnap("echo reason; exit 1", path, 60).message.empty());

    // 失败时得到本次的日志，即使超时；不包括文件中以前其他进程的日志
    // The log of this process is available if it fails, even after a timeout, but not the ones of other processes before in the same file
    mINI::Instance()[FFmpeg::kLog] = dir + "ffmpeg.log";
    NOTICE_EMIT(BroadcastReloadConfigArgs, Broadcast::kBroadcastReloadConfig);
    result = makeSnap("echo reason >&2; exit 1", path, 60);
    EXPECT(!result.success && start_with(result.message, "\r\n#### pid=") && end_with(result.message, "\nreason\n"));
    result = makeSnap("echo reason; exec sleep 60", path, 1);
    EXPECT(!result.success && start_with(result.message, "make snap timeout\r\n\r\n#### pid=") && end_with(result.message, "\nreason\n"));
    result = makeSnap("printf \"old\\r\\n#### pid=1,cmd=new\"; exit 1", path, 60);
    EXPECT(result.message == "\r\n#### pid=1,cmd=new");
    EXPECT(makeSnap("echo picture > $1; echo log", path, 60).message.empty());

    // 日志很大时只得到末尾部分
    // Only the end of a large log is available
    result = makeSnap("head -c 1000000 /dev/zero | tr \"\\0\" a; echo reason; exit 1", path, 60);
    EXPECT(result.message.size() == 64 * 1024 && end_with(result.message, "areason\n"));

    // 日志文件无法打开，因为其目录是一个文件
    // The log file can not be opened, because its directory is a file
    mINI::Instance()[FFmpeg::kLog] = path + ".term/ffmpeg.log";
    NOTICE_EMIT(BroadcastReloadConfigArgs, Broadcast::kBroadcastReloadConfig);
    result = makeSnap("exit 1", path, 60);
    EXPECT(!result.success && result.message.empty());

    File::delete_file(dir);
}
#else
// 头文件的顺序与Process.cpp一致
// The headers are in the same order as in Process.cpp
#include "../server/ShellParser.h"
#include <io.h>
#include <cerrno>
#include <cstring>
#include <vector>
#include <windows.h>
#include "Util/File.h"
#include "Util/util.h"
#include "Util/TimeTicker.h"

using namespace std;
using namespace toolkit;

static bool s_resume_fail = false;

// 恢复运行后等子进程退出；如果此时日志开头还未写入文件，就会在它的输出之后
// Wait until the child process exits after it is resumed. If the header of the log is not written to the file yet, it is after the output
static DWORD hookResumeThread(HANDLE thread, HANDLE process) {
    if (s_resume_fail) {
        return (DWORD)-1;
    }
    auto ret = ResumeThread(thread);
    WaitForSingleObject(process, 10 * 1000);
    return ret;
}

// 创建子进程后也等它退出，最多1秒；如果它没有挂起，它的输出就会在日志开头之前
// Also wait until it exits after it is created, at most 1 second. If it is not suspended, its output is before the header of the log
#undef CreateProcess
#define CreateProcess(...) (CreateProcessA(__VA_ARGS__) && WaitForSingleObject(pi.hProcess, 1000) != WAIT_FAILED)
#define ResumeThread(thread) hookResumeThread(thread, pi.hProcess)
// 所有子进程都在同一毫秒启动
// All child processes are started in the same millisecond
#define getCurrentMillisecond() 1
#include "../server/Process.cpp"
#undef CreateProcess
#undef ResumeThread
#undef getCurrentMillisecond

static void runTests() {
    const string dir = exeDir() + "test_snap_timeout_tmp/";
    const string cmd = "cmd /c \"echo reason& exit 3\"";
    // 日志文件名每次运行都相同，所以先删除上次可能残留的文件
    // The names of the log files are the same in each run, so delete the ones that may be left by the last run
    File::delete_file(dir);

    // 日志开头在子进程的输出之前，否则截图失败的原因会被丢弃
    // The header of the log is before the output of the child process, otherwise the reason of a failed snapshot is dropped
    Process process;
    process.run(cmd, dir + "ffmpeg.log");
    process.wait(true);
    const string log_file = process.log_file();
    const auto log = File::loadFile(log_file);
    EXPECT(process.exit_code() == 3);
    EXPECT(start_with(log, "\r\n\r\n#### pid=") && end_with(log, "reason\r\n"));

    // 不同的子进程不能共用日志文件
    // Different child processes must not share a log file
    process.run(cmd, dir + "ffmpeg.log");
    process.wait(true);
    EXPECT(process.log_file() != log_file);
    EXPECT(File::loadFile(log_file) == log);

    // 日志文件无法打开，因为其目录是一个文件
    // The log file can not be opened, because its directory is a file
    process.run(cmd, log_file + "/ffmpeg.log");
    process.wait(true);
    EXPECT(process.exit_code() == 3);

    // 启动失败时抛出异常
    // An exception is thrown if the child process can not be started
    string err;
    try {
        process.run(dir + "none.exe", dir + "ffmpeg.log");
    } catch (std::exception &ex) {
        err = ex.what();
    }
    EXPECT(err.find("none.exe") != string::npos);
    EXPECT(!process.wait(true) && process.exit_code() == -1);

    // 启动失败时也要关闭日志文件，否则超过512个(默认上限)后无法再打开文件
    // The log file must also be closed in this case, otherwise no more files can be opened after 512 ones (the default limit)
    for (int i = 0; i < 600; ++i) {
        try {
            process.run(dir + "none.exe", "");
        } catch (std::exception &ex) {
            err = ex.what();
        }
    }
    EXPECT(start_with(err, "start child process failed"));

    // 无法再打开任何文件时也抛出异常，而不是使用空的文件指针
    // An exception is also thrown if no more files can be opened, instead of using a null file pointer
    // 其中的原因是打开文件的错误，不是windows接口之前残留的错误
    // Its reason is the error of opening the file, not an older error of the Windows API
    vector<FILE *> files;
    while (files.size() < 10000) {
        auto fp = File::create_file("NUL", "rb");
        if (!fp) {
            break;
        }
        files.emplace_back(fp);
    }
    err.clear();
    errno = 0;
    SetLastError(ERROR_ALREADY_EXISTS);
    try {
        process.run(cmd, dir + "ffmpeg.log");
    } catch (std::exception &ex) {
        err = ex.what();
    }
    for (auto fp : files) {
        fclose(fp);
    }
    EXPECT(files.size() < 10000);
    EXPECT(start_with(err, "open log file failed") && end_with(err, strerror(EMFILE)));

    // 子进程无法恢复运行时不能一直挂起
    // The child process must not stay suspended if it can not be resumed
    s_resume_fail = true;
    process.run(cmd, "");
    process.wait(true);
    EXPECT(process.exit_code() == 1);

    File::delete_file(dir);
}
#endif // _WIN32

int main() {
#ifndef _WIN32
    // 启动者可能屏蔽了SIGTERM等信号，子进程会继承该设置，导致不能正常退出
    // SIGTERM or other signals may be blocked by the launcher. The child processes inherit this, so they would not exit normally
    sigset_t none;
    sigemptyset(&none);
    sigprocmask(SIG_SETMASK, &none, nullptr);
#endif
    Logger::Instance().setWriter(std::make_shared<AsyncLogWriter>());
    try {
        runTests();
    } catch (std::exception &ex) {
        cerr << "test_snap_timeout failed, " << ex.what() << endl;
        return 1;
    }
    cout << "test_snap_timeout passed" << endl;
    return 0;
}
