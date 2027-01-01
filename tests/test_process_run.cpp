/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

// 验证Process::run启动的子进程: 不能执行父进程的信号处理函数，信号、cpu亲和性、标准输入、日志文件和退出代码要符合预期
// Test the child process started by Process::run: it must not call the signal handlers of the parent process, and its signals, cpu
// affinity, standard input, log file and exit code must be as expected
#include <iostream>
#ifndef _WIN32
#include <cerrno>
#include <climits>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <new>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include "Poller/EventPoller.h"
#include "Util/File.h"
#include "Util/logger.h"
#include "Util/util.h"
#include "Util/uv_errno.h"

using namespace std;
using namespace toolkit;

#if defined(__linux__) && !defined(ANDROID)
#define TEST_CPU_AFFINITY
#endif

// 与子进程共享的内存，子进程是fork出来的也能看到它的改动
// Memory shared with the child process, so its changes are visible even if it is created by fork
struct Shared {
    volatile sig_atomic_t signal_sent;
    volatile sig_atomic_t handler_called;
    volatile sig_atomic_t exit_called;
    // 子进程exec之前调用了不能调用的函数
    // The child process called a function before exec that it must not call
    volatile sig_atomic_t unsafe_call;
    // 子进程解除信号屏蔽时，会生成core的信号都不是默认处理
    // None of the signals that dump core has the default action when the child process unblocks the signals
    volatile sig_atomic_t core_handled;
};

static Shared *s_shared = nullptr;
static pid_t s_parent_pid = 0;
// 子进程恢复信号处理函数之前给自己发送的信号
// The signal that the child process sends to itself before it resets the signal handlers
static int s_child_signal = 0;
static bool s_stdin_is_tty = false;
static bool s_affinity_unavailable = false;

// 子进程exec之前不能分配内存，否则父进程的其他线程正持有malloc的锁时，fork出来的子进程会死锁
// The child process must not allocate memory before exec, otherwise, if it is created by fork while another thread of the parent process
// holds a lock of malloc, it deadlocks
// 开启ENABLE_MEM_DEBUG时config.cpp已重载了new和delete，不能重复定义，此时不检查
// It is not checked if ENABLE_MEM_DEBUG is on, because new and delete are replaced by config.cpp and can not be defined again
#ifndef ENABLE_MEM_DEBUG
void *operator new(size_t size) {
    if (s_shared && getpid() != s_parent_pid) {
        s_shared->unsafe_call = 1;
    }
    auto ret = malloc(size ? size : 1);
    if (!ret) {
        throw bad_alloc();
    }
    return ret;
}

void operator delete(void *ptr) noexcept {
    free(ptr);
}
#endif

// 子进程设置core文件大小时给自己发信号，此时信号仍被屏蔽，处理函数也还未恢复
// The child process sends the signal to itself when it sets the size of core files. The signals are still blocked, and the handlers are
// not reset yet
static void sendChildSignal() {
    auto pid = getpid();
    if (s_child_signal && pid > 1 && pid != s_parent_pid) {
        s_shared->signal_sent = ::kill(pid, s_child_signal) == 0;
    }
}

// musl
#if defined(__linux__) && !defined(ANDROID) && !defined(__GLIBC__)
#define TEST_PRLIMIT
static int hookPrlimit(pid_t pid, int resource, const struct rlimit *rlim, struct rlimit *old) {
    sendChildSignal();
    return prlimit(pid, resource, rlim, old);
}
#endif

static int hookSetrlimit(int resource, const struct rlimit *rlim) {
    sendChildSignal();
#if defined(TEST_PRLIMIT)
    // 老版本musl的setrlimit会给父进程的线程发信号，见Process.cpp
    // setrlimit of old musl sends a signal to the threads of the parent process, see Process.cpp
    s_shared->unsafe_call = 1;
#endif
    return setrlimit(resource, rlim);
}

// 默认会生成core的信号
// The signals that dump core by default
static const int kCoreSignals[] = {
    SIGQUIT, SIGILL, SIGTRAP, SIGABRT, SIGBUS, SIGFPE, SIGSEGV, SIGXCPU, SIGXFSZ, SIGSYS,
#ifdef SIGEMT
    SIGEMT,
#endif
};

// 只有子进程调用，用于解除信号屏蔽
// Only called in the child process to unblock the signals
static int hookSigprocmask(int how, const sigset_t *set, sigset_t *old) {
    bool handled = true;
    for (auto sig : kCoreSignals) {
        struct sigaction action;
        handled = handled && sigaction(sig, nullptr, &action) == 0 && action.sa_handler != SIG_DFL;
    }
    s_shared->core_handled = handled;
    return sigprocmask(how, set, old);
}

static int hookIsatty(int) {
    return s_stdin_is_tty;
}

#if defined(TEST_CPU_AFFINITY)
static int hookGetaffinity(pid_t pid, size_t size, cpu_set_t *cpus) {
    auto ret = sched_getaffinity(pid, size, cpus);
    return s_affinity_unavailable ? -1 : ret;
}
#endif

// 只允许给还未回收的子进程发信号，否则可能误杀其他进程
// Only send signals to a child process that is not reaped yet, otherwise another process may be killed
static int hookKill(pid_t pid, int sig) {
    siginfo_t info;
    if (pid <= 1 || waitid(P_PID, pid, &info, WEXITED | WNOHANG | WNOWAIT) != 0) {
        errno = ESRCH;
        return -1;
    }
    return ::kill(pid, sig);
}

#define kill hookKill
#define prlimit hookPrlimit
#define setrlimit hookSetrlimit
#define sigprocmask hookSigprocmask
#define isatty hookIsatty
#define sched_getaffinity hookGetaffinity
#include "../server/Process.cpp"
#undef kill
#undef prlimit
#undef setrlimit
#undef sigprocmask
#undef isatty
#undef sched_getaffinity

static const char kChildEnv[] = "TEST_PROCESS_RUN_CHILD";
static const int kChildExitCode = 7;
// 即使被父进程忽略，子进程也要恢复默认处理的信号
// The signals that must be reset to the default action in the child process even if they are ignored by the parent process
static const int kResetSignals[] = { SIGINT, SIGTERM, SIGSEGV, SIGABRT };

#define CHECK(exp) \
    do { \
        if (!(exp)) { \
            throw runtime_error(string("line ") + to_string(__LINE__) + ": " #exp); \
        } \
    } while (0)

// 当前线程可用的cpu
// The cpus available for the current thread
static string cpuList() {
    string ret;
#if defined(TEST_CPU_AFFINITY)
    cpu_set_t cpus;
    if (sched_getaffinity(0, sizeof(cpus), &cpus) != 0) {
        // cpu数超过cpu_set_t
        // There are more cpus than cpu_set_t can hold
        return "unknown";
    }
    for (int i = 0; i < CPU_SETSIZE; ++i) {
        if (CPU_ISSET(i, &cpus)) {
            ret += to_string(i) + ",";
        }
    }
#endif
    return ret;
}

static bool isIgnored(int sig) {
    struct sigaction action;
    CHECK(sigaction(sig, nullptr, &action) == 0);
    return action.sa_handler == SIG_IGN;
}

static bool isDevNull(int fd) {
    struct stat opened, null;
    return fstat(fd, &opened) == 0 && stat("/dev/null", &null) == 0 && S_ISCHR(opened.st_mode) && opened.st_rdev == null.st_rdev;
}

// 作为子进程运行，参数为期望的标准输入
// Run as the child process, the argument is the expected standard input
static int childMain(int argc, char *argv[]) {
    CHECK(argc == 3 && string(argv[2]) == "a b");
    CHECK(isDevNull(STDIN_FILENO) == (string(argv[1]) == "null"));

    // 父进程屏蔽了SIGUSR2，忽略了SIGUSR1和kResetSignals
    // SIGUSR2 is blocked in the parent process, SIGUSR1 and kResetSignals are ignored
    sigset_t mask;
    CHECK(pthread_sigmask(SIG_SETMASK, nullptr, &mask) == 0);
    CHECK(sigismember(&mask, SIGUSR2) == 1 && sigismember(&mask, SIGTERM) == 0);
    CHECK(isIgnored(SIGUSR1));
    for (auto sig : kResetSignals) {
        CHECK(!isIgnored(sig));
    }

    struct rlimit core;
    CHECK(getrlimit(RLIMIT_CORE, &core) == 0 && core.rlim_cur == 0 && core.rlim_max == 0);

    // 日志以追加方式写入，且没有残留它的其他描述符；没有日志文件时是/dev/null，启动者也可能打开了它，所以不检查
    // The log is written in append mode, and no other descriptor of it is left. Without a log file it is /dev/null, which may be opened
    // by the launcher too, so it is not checked then
    struct stat log, other;
    CHECK(fstat(STDOUT_FILENO, &log) == 0 && (fcntl(STDOUT_FILENO, F_GETFL) & O_APPEND));
    for (int fd = STDERR_FILENO + 1; S_ISREG(log.st_mode) && fd < 1024; ++fd) {
        CHECK(fstat(fd, &other) != 0 || other.st_dev != log.st_dev || other.st_ino != log.st_ino);
    }

    printf("pid=%d,cpus=%s,quit_ignored=%d\n", (int)getpid(), cpuList().data(), (int)isIgnored(SIGQUIT));
    fflush(stdout);
    fprintf(stderr, "stderr\n");
    return kChildExitCode;
}

static string quoted(const string &str) {
    return "\"" + str + "\"";
}

struct Result {
    int exit_code;
    // 日志文件名中的pid
    // The pid in the name of the log file
    string pid;
    string log;
};

static Result runAndWait(const string &cmd, const string &dir) {
    File::delete_file(dir);
    Process process;
    process.run(cmd, dir + "test.log");
    process.wait(true);

    vector<string> files;
    File::scanDir(dir, [&](const string &path, bool) {
        files.emplace_back(path);
        return true;
    });
    const string prefix = dir + "test.log.";
    CHECK(files.size() == 1 && files[0].compare(0, prefix.size(), prefix) == 0);
    return Result { process.exit_code(), files[0].substr(prefix.size()), File::loadFile(files[0]) };
}

static string logHead(const Result &result, const string &cmd) {
    return "\r\n#### pid=" + result.pid + ",cmd=" + cmd + " #####\r\n";
}

static void testDecimal() {
    char buf[16];
    CHECK(string(toDecimal(0, buf)) == "0");
    CHECK(string(toDecimal(10, buf)) == "10");
    CHECK(string(toDecimal(4194304, buf)) == "4194304");
    CHECK(string(toDecimal(UINT_MAX, buf)) == to_string(UINT_MAX));
}

// 正常启动，子进程的状态由childMain检查
// Start normally, the state of the child process is checked by childMain
static void testNormal(const string &dir, bool stdin_is_tty, const string &cpus) {
    s_stdin_is_tty = stdin_is_tty;
    s_shared->core_handled = 0;
    const string arg = stdin_is_tty ? "null" : "keep";
    const string cmd = quoted(exePath()) + " " + arg + " 'a b'";
    auto result = runAndWait(cmd, dir);
    s_stdin_is_tty = false;

    const string expected = logHead(result, cmd) + "\r\n#### args #####\r\narg[0]: " + exePath() + "\r\narg[1]: " + arg
        + "\r\narg[2]: a b\r\narg[3]: null\r\n\r\n#### process log #####\r\npid=" + result.pid + ",cpus=" + cpus
        + ",quit_ignored=" + to_string(isIgnored(SIGQUIT)) + "\nstderr\n";
    if (result.log != expected || result.exit_code != kChildExitCode) {
        cerr << "exit code: " << result.exit_code << ", log: " << result.log << endl;
    }
    CHECK(result.log == expected);
    CHECK(result.exit_code == kChildExitCode);
    CHECK(!s_shared->unsafe_call);
    CHECK(s_shared->core_handled);

    // 不能改变调用线程的信号屏蔽
    // The signal mask of the calling thread must not be changed
    sigset_t mask;
    CHECK(pthread_sigmask(SIG_SETMASK, nullptr, &mask) == 0);
    CHECK(sigismember(&mask, SIGUSR2) == 1 && sigismember(&mask, SIGTERM) == 0);
}

// 父进程关闭了标准输出时，子进程打开的日志文件就是标准输出，不能关闭它
// If the standard output is closed in the parent process, the log file opened by the child process is the standard output, which must
// not be closed
static void testStdoutClosed(const string &dir) {
    auto old_stdout = dup(STDOUT_FILENO);
    CHECK(old_stdout > STDERR_FILENO);
    close(STDOUT_FILENO);
    testNormal(dir, false, cpuList());
    dup2(old_stdout, STDOUT_FILENO);
    close(old_stdout);
}

static void testNoLog() {
    Process process;
    process.run(quoted(exePath()) + " keep 'a b'", "");
    process.wait(true);
    CHECK(process.exit_code() == kChildExitCode);
}

// 命令行解析失败时不能执行
// Nothing is executed if the command line can not be parsed
static void testParseFailure(const string &dir) {
    const string cmd = quoted(exePath()) + " keep 'a b";
    auto parsed = parse_shell_like(cmd);
    CHECK(!parsed.ok);
    auto result = runAndWait(cmd, dir);
    CHECK(result.log == logHead(result, cmd) + "parse cmd line failed: " + parsed.error_msg + ", pos: " + to_string(parsed.error_pos));
    CHECK(result.exit_code == 255);
}

// 执行失败时记录errno，且不能执行父进程的退出处理
// If exec fails, errno is logged, and the exit handlers of the parent process must not be called
static void testExecFailure(const string &dir) {
    const string cmd = quoted(dir + "not_exist");
    auto result = runAndWait(cmd, dir);
    const string tail = "\r\n#### process log #####\r\nexecv process failed, errno:" + to_string(ENOENT) + "\r\n";
    CHECK(result.log.size() > tail.size() && result.log.substr(result.log.size() - tail.size()) == tail);
    CHECK(result.exit_code == 255);
    CHECK(!s_shared->exit_called);
}

// 无法打开日志文件时，在父进程的标准错误输出中记录
// If the log file can not be opened, it is logged to the standard error of the parent process
static void testLogFailure(const string &dir) {
    const string file = dir + "stderr.txt";
    File::delete_file(dir);
    auto fp = File::create_file(file, "ab");
    auto old_stderr = dup(STDERR_FILENO);
    CHECK(fp && old_stderr >= 0);
    dup2(fileno(fp), STDERR_FILENO);
    {
        Process process;
        process.run(quoted(dir + "not_exist"), file + "/test.log");
        process.wait(true);
    }
    dup2(old_stderr, STDERR_FILENO);
    close(old_stderr);
    fclose(fp);

    auto log = File::loadFile(file);
    const string prefix = "open log file " + file + "/test.log.";
    auto pos = log.find(prefix);
    CHECK(pos != string::npos);
    auto digits = log.find_first_not_of("0123456789", pos + prefix.size());
    CHECK(digits != pos + prefix.size() && digits != string::npos);
    const string reason = " failed, errno:" + to_string(ENOTDIR) + "\r\n";
    CHECK(log.compare(digits, reason.size(), reason) == 0);
}

// 子进程在恢复信号处理函数之前收到信号时，不能执行父进程的处理函数
// If the child process receives a signal before it resets the signal handlers, it must not call the handler of the parent process
static void testSignal(int sig) {
    s_shared->signal_sent = 0;
    s_shared->handler_called = 0;
    auto old = signal(sig, [](int) { s_shared->handler_called = 1; });
    CHECK(old != SIG_ERR);
    s_child_signal = sig;
    {
        Process process;
        process.run(quoted(exePath()) + " keep 'a b'", "");
        process.wait(true);
    }
    s_child_signal = 0;
    signal(sig, old);
    CHECK(s_shared->signal_sent);
    CHECK(!s_shared->handler_called);
}

// 子进程收到默认会生成core的信号时直接退出，否则部分内核会把共享内存的父进程一起结束
// If the child process receives a signal that dumps core by default, it exits directly, otherwise some kernels terminate the parent process
// too, which shares the memory with it
static void testCoreSignal(int sig) {
    s_shared->signal_sent = 0;
    s_child_signal = sig;
    Process process;
    process.run(quoted(exePath()) + " keep 'a b'", "");
    process.wait(true);
    s_child_signal = 0;
    CHECK(s_shared->signal_sent);
    CHECK(process.exit_code() == 128 + sig);
}

// 在绑定了cpu的线程启动子进程时，不能改变该线程的绑定，子进程使用主线程的设置；获取不到主线程的设置时，子进程与该线程相同
// When a child process is started by a thread bound to a cpu, the thread must stay bound and the child process uses the setting of
// the main thread. If the setting of the main thread is not available, the child process has the one of the calling thread.
static void testAffinity(const string &dir) {
#if defined(TEST_CPU_AFFINITY)
    cpu_set_t cpus, bound;
    if (sched_getaffinity(0, sizeof(cpus), &cpus) != 0 || CPU_COUNT(&cpus) < 2) {
        cout << "the test of cpu affinity is skipped, it requires at least 2 cpus and no more than " << CPU_SETSIZE << endl;
        return;
    }
    // 主线程不使用第一个cpu(模拟taskset)，而调用线程只使用它
    // The main thread does not use the first cpu (as if it is set by taskset), and the calling thread only uses this one
    int cpu = 0;
    while (!CPU_ISSET(cpu, &cpus)) {
        ++cpu;
    }
    CPU_ZERO(&bound);
    CPU_SET(cpu, &bound);
    CPU_CLR(cpu, &cpus);
    CHECK(sched_setaffinity(0, sizeof(cpus), &cpus) == 0);
    const auto main_cpus = cpuList();

    exception_ptr error;
    thread([&]() {
        try {
            CHECK(sched_setaffinity(0, sizeof(bound), &bound) == 0);
            const auto thread_cpus = cpuList();
            testNormal(dir, false, main_cpus);
            CHECK(cpuList() == thread_cpus);
            s_affinity_unavailable = true;
            testNormal(dir, false, thread_cpus);
            s_affinity_unavailable = false;
        } catch (...) {
            error = current_exception();
        }
    }).join();
    if (error) {
        rethrow_exception(error);
    }
#endif
}

static void runTests() {
    s_parent_pid = getpid();
    auto shared = mmap(nullptr, sizeof(Shared), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON, -1, 0);
    CHECK(shared != MAP_FAILED);
    s_shared = new (shared) Shared();
    atexit([]() {
        if (getpid() != s_parent_pid) {
            s_shared->exit_called = 1;
        }
    });
    CHECK(setenv(kChildEnv, "1", 1) == 0);

    // 启动者可能忽略了SIGCHLD，此时无法获取退出代码
    // SIGCHLD may be ignored by the launcher, then the exit code is not available
    signal(SIGCHLD, SIG_DFL);
    signal(SIGUSR1, SIG_IGN);
    signal(SIGQUIT, SIG_DFL);
    signal(SIGXCPU, SIG_DFL);
    for (auto sig : kResetSignals) {
        signal(sig, SIG_IGN);
    }
    sigset_t blocked;
    sigemptyset(&blocked);
    sigaddset(&blocked, SIGUSR2);
    CHECK(pthread_sigmask(SIG_SETMASK, &blocked, nullptr) == 0);
    // 标准输入设为管道，与/dev/null区分
    // Use a pipe as the standard input to tell it from /dev/null
    int fds[2];
    CHECK(pipe(fds) == 0 && dup2(fds[0], STDIN_FILENO) == STDIN_FILENO);

    const string dir = exeDir() + "test_process_run_tmp/";
    testDecimal();
    testNormal(dir, false, cpuList());
    // 被父进程忽略的信号，即使默认会生成core，在子进程中也仍被忽略
    // A signal ignored by the parent process is still ignored in the child process, even if it dumps core by default
    signal(SIGQUIT, SIG_IGN);
    testNormal(dir, true, cpuList());
    testStdoutClosed(dir);
    testNoLog();
    testParseFailure(dir);
    testExecFailure(dir);
    testLogFailure(dir);
    testSignal(SIGHUP);
    testSignal(SIGTERM);
    testSignal(SIGUSR1);
#ifdef SIGRTMAX
    testSignal(SIGRTMAX);
#endif
    testCoreSignal(SIGXCPU);
    testAffinity(dir);
    File::delete_file(dir);
}
#endif // _WIN32

int main(int argc, char *argv[]) {
#ifndef _WIN32
    try {
        if (getenv(kChildEnv)) {
            return childMain(argc, argv);
        }
        Logger::Instance().setWriter(std::make_shared<AsyncLogWriter>());
        runTests();
    } catch (std::exception &ex) {
        cerr << "test_process_run failed, " << ex.what() << endl;
        return 1;
    }
    cout << "test_process_run passed" << endl;
#endif
    return 0;
}
