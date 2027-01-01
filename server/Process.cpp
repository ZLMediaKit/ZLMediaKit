/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#include <limits.h>
#include <sys/stat.h>
#include "ShellParser.h"
#ifndef _WIN32
#include <sys/resource.h>
#include <sched.h>
#include <unistd.h>
#else
#include <io.h>
#include <windows.h>
#endif

#include <csignal>
#include <stdexcept>
#include "Process.h"
#include "Util/File.h"
#include "Util/util.h"
#include "Util/logger.h"
#include "Util/uv_errno.h"
#include "Poller/EventPoller.h"

using namespace std;
using namespace toolkit;

#ifndef _WIN32

// 从这里到runChildProcess的函数在子进程exec之前执行，只能调用异步信号安全的函数(见man 7 signal-safety)，不要分配内存、加锁或打印日志:
// linux(不包括Android)下此时与父进程共享内存，任何改动都会留在父进程；其他系统下fork时被其他线程持有的锁不会再释放
// The functions from here to runChildProcess are called in the child process before exec. Only call async-signal-safe functions
// (see man 7 signal-safety), do not allocate memory, lock or print logs: on linux (except Android) it shares the memory with the parent
// process, so every change is left there; on other systems, a lock held by another thread when fork is called is never released.
static void writeStderr(const char *str) {
    if (write(STDERR_FILENO, str, strlen(str)) < 0) {
        // 无法处理
        // Nothing can be done
    }
}

// snprintf不是异步信号安全函数
// snprintf is not async-signal-safe
static const char *toDecimal(unsigned int num, char (&buf)[16]) {
    auto str = buf + sizeof(buf) - 1;
    *str = '\0';
    do {
        *--str = '0' + num % 10;
        num /= 10;
    } while (num);
    return str;
}

static void writeError(const char *what, const char *file) {
    // write会修改errno，所以先转换
    // Convert errno first, because it may be changed by write
    char buf[16];
    auto err = toDecimal(errno, buf);
    writeStderr(what);
    writeStderr(file);
    writeStderr(" failed, errno:");
    writeStderr(err);
    writeStderr("\r\n");
}

static void exitBySignal(int sig) {
    _exit(128 + sig);
}

static void setupChildProcess(const sigset_t &sig_mask) {
    // 子进程关闭core文件生成  [AUTO-TRANSLATED:721d2925]
    // Disable core file generation for child processes.
    // setrlimit和prlimit不在异步信号安全函数名单中，但只能由子进程自己调用；它们只是系统调用的封装，不分配内存也不加锁
    // setrlimit and prlimit are not in the list of async-signal-safe functions, but only the child process can call them for itself.
    // They are wrappers of the system calls, which do not allocate memory or lock.
    struct rlimit rlim = { 0, 0 };
#if (defined(__linux) || defined(__linux__)) && !defined(ANDROID) && !defined(__GLIBC__)
    // 老版本musl(例如1.1.24)的setrlimit会给所有线程发信号，此时发给了父进程的线程，会使父进程被结束；老版本glibc没有prlimit
    // setrlimit of old musl (for example 1.1.24) sends a signal to all threads, which are the ones of the parent process here, and the
    // parent process is terminated by it. Old glibc does not have prlimit.
    prlimit(0, RLIMIT_CORE, &rlim, nullptr);
#else
    setrlimit(RLIMIT_CORE, &rlim);
#endif
    // 子进程恢复默认信号处理  [AUTO-TRANSLATED:1bc7387b]
    // Restore default signal handling for child processes.
    signal(SIGINT, SIG_DFL);
    signal(SIGTERM, SIG_DFL);
    signal(SIGSEGV, SIG_DFL);
    signal(SIGABRT, SIG_DFL);
    // 其他信号的处理函数也要恢复，否则解除屏蔽后、exec之前仍可能执行父进程的处理函数；被忽略的信号在exec后仍被忽略，保持不变
    // Reset the handlers of the other signals too, otherwise a handler of the parent process may be called after the signals are
    // unblocked and before exec. An ignored signal is still ignored after exec, so it is not changed.
    for (int sig = 1; sig < NSIG; ++sig) {
        struct sigaction action;
        if (sigaction(sig, nullptr, &action) == 0 && action.sa_handler != SIG_DFL && action.sa_handler != SIG_IGN) {
            signal(sig, SIG_DFL);
        }
    }
    // 以下信号默认会生成core，linux 5.16之前的内核此时会结束所有共享内存的进程，包括父进程，而且不受RLIMIT_CORE限制，
    // 所以在exec之前收到时改为直接退出；exec会把处理函数恢复为默认
    // The following signals dump core by default. Kernels before linux 5.16 terminate all processes that share the memory then,
    // including the parent process, regardless of RLIMIT_CORE. So exit directly if one is received before exec, which resets the
    // handlers to the default action.
    static const int core_signals[] = {
        SIGQUIT, SIGILL, SIGTRAP, SIGABRT, SIGBUS, SIGFPE, SIGSEGV, SIGXCPU, SIGXFSZ, SIGSYS,
#ifdef SIGEMT
        SIGEMT,
#endif
    };
    for (auto sig : core_signals) {
        struct sigaction action;
        if (sigaction(sig, nullptr, &action) == 0 && action.sa_handler != SIG_IGN) {
            signal(sig, exitBySignal);
        }
    }
    sigprocmask(SIG_SETMASK, &sig_mask, nullptr);
}

/* Start function for child process, it never returns */
static void runChildProcess(char *log_file, const char *log_head, char *const *argv, const sigset_t &sig_mask, bool ignore_stdin) {
    setupChildProcess(sig_mask);

    char buf[16];
    auto pid = toDecimal(getpid(), buf);
    if (log_file) {
        // 调用者已预留空间
        // The space is reserved by the caller
        strcat(log_file, pid);
    }

    if (ignore_stdin) {
        /* bb_error_msg("ignoring input"); */
        close(STDIN_FILENO);
        open("/dev/null", O_RDONLY, 0666); /* will be fd 0 (STDIN_FILENO) */
    }

    // 重定向shell日志至文件，未指定子进程日志文件时，重定向至/dev/null
    // Redirect shell logs to file, or to /dev/null if no log file is specified.
    auto log_fd = open(log_file ? log_file : "/dev/null", O_WRONLY | O_CREAT | O_APPEND, 0666);
    if (log_fd < 0) {
        writeError("open log file ", log_file ? log_file : "/dev/null");
    } else {
        // dup to stdout and stderr.
        dup2(log_fd, STDOUT_FILENO);
        dup2(log_fd, STDERR_FILENO);
        // 关闭日志文件  [AUTO-TRANSLATED:9fb6e256]
        // Close log file.
        if (log_fd > STDERR_FILENO) {
            close(log_fd);
        }
    }

    writeStderr("\r\n#### pid=");
    writeStderr(pid);
    writeStderr(log_head);
    if (argv) {
        execv(argv[0], argv);
        writeError("execv process", "");
    }
    // 不能用exit，它会执行父进程的全局析构
    // Do not use exit, which runs the global destructors of the parent process
    _exit(-1);
}

// vfork的子进程与父线程共用栈，所以该函数不能内联
// The child process of vfork shares the stack with the parent thread, so this function must not be inlined
__attribute__((noinline)) static pid_t startChildProcess(char *log_file, const char *log_head, char *const *argv) {
    // 以下函数不是异步信号安全的，所以在父进程调用
    // The following functions are not async-signal-safe, so call them in the parent process
    const bool ignore_stdin = isatty(STDIN_FILENO);
#if (defined(__linux) || defined(__linux__)) && !defined(ANDROID)
    // 取消cpu亲和性设置，防止FFmpeg进程cpu占用率不能超过100%的问题  [AUTO-TRANSLATED:d168129d]
    // Cancel CPU affinity settings to prevent FFmpeg process from exceeding 100% CPU usage.
    // 主线程不会绑定cpu，所以改用它的设置，这样不会超出taskset等限定的范围；获取失败(例如cpu数超过cpu_set_t)时保持不变
    // The main thread is never bound to a cpu, so use its setting, which does not exceed the limit set by taskset for example.
    // It is not changed if the setting is not available (for example, there are more cpus than cpu_set_t can hold).
    cpu_set_t cpus;
    const bool has_cpus = sched_getaffinity(getpid(), sizeof(cpus), &cpus) == 0;
#endif
    // 屏蔽所有信号，防止子进程执行父进程的信号处理函数
    // Block all signals, so that the child process does not call the signal handlers of the parent process
    sigset_t all, old;
    sigfillset(&all);
    pthread_sigmask(SIG_SETMASK, &all, &old);
#if (defined(__linux) || defined(__linux__)) && !defined(ANDROID)
    // vfork只阻塞当前线程至exec，不复制页表，所以不会像fork那样让其他线程停顿
    // 不能直接用clone：复制内存时，如果其他线程正持有malloc的锁，子进程会死锁；共享内存时，老版本glibc会改坏父线程的tid
    // vfork only blocks the current thread until exec. It does not copy the page tables, which makes other threads pause as fork does.
    // Do not call clone directly: if the memory is copied, the child process deadlocks when another thread holds a lock of malloc;
    // if it is shared, old glibc breaks the tid of the parent thread.
    // 不能用于Android：其运行时会拦截signal，把SIGSEGV等信号的处理函数记录在内存中，共享内存时会改掉父进程的崩溃处理
    // Do not use it on Android: the runtime intercepts signal and keeps the handlers of some signals (such as SIGSEGV) in memory, so
    // the crash handling of the parent process would be changed if the memory is shared.
    auto pid = vfork();
#else
    auto pid = fork();
#endif
    if (pid == 0) {
#if (defined(__linux) || defined(__linux__)) && !defined(ANDROID)
        // 与setrlimit一样只是系统调用的封装。不能用setThreadAffinity，pthread_self此时还是父进程的线程
        // It is a wrapper of the system call as setrlimit. Do not use setThreadAffinity, pthread_self is still the thread of the
        // parent process.
        if (has_cpus) {
            sched_setaffinity(0, sizeof(cpus), &cpus);
        }
#endif
        runChildProcess(log_file, log_head, argv, old, ignore_stdin);
    }
    pthread_sigmask(SIG_SETMASK, &old, nullptr);
    return pid;
}

#endif

void Process::run(const string &cmd, string log_file) {
    kill(2000);
    _exit_code = -1;
#ifdef _WIN32
    STARTUPINFO si = { 0 };
    PROCESS_INFORMATION pi = { 0 };
    if (log_file.empty()) {
        // 未指定子进程日志文件时，重定向至/dev/null  [AUTO-TRANSLATED:dd0c9853]
        // Redirect child process logs to /dev/null if no log file is specified.
        log_file = "NUL";
    } else {
        log_file = StrPrinter << log_file << "." << getCurrentMillisecond();
    }

    // 重定向shell日志至文件  [AUTO-TRANSLATED:3480502b]
    // Redirect shell logs to file.
    auto fp = File::create_file(log_file, "ab");
    if (!fp) {
        fprintf(stderr, "open log file %s failed:%d(%s)\r\n", log_file.data(), get_uv_error(), get_uv_errmsg());
    } else {
        auto log_fd = (HANDLE)(_get_osfhandle(_fileno(fp)));
        // dup to stdout and stderr.
        si.wShowWindow = SW_HIDE;
        // STARTF_USESHOWWINDOW:The wShowWindow member contains additional information.
        // STARTF_USESTDHANDLES:The hStdInput, hStdOutput, and hStdError members contain additional information.
        si.dwFlags = STARTF_USESHOWWINDOW | STARTF_USESTDHANDLES;
        si.hStdError = log_fd;
        si.hStdOutput = log_fd;
    }

    LPTSTR lpDir = const_cast<char *>(cmd.data());
    if (CreateProcess(NULL, lpDir, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi)) {
        // 下面两行关闭句柄，解除本进程和新进程的关系，不然有可能 不小心调用TerminateProcess函数关掉子进程  [AUTO-TRANSLATED:d50fada2]
        // The following two lines close the handle and break the relationship between the current process and the new process. Otherwise, the TerminateProcess function may accidentally close the child process.
        CloseHandle(pi.hThread);
        _pid = pi.dwProcessId;
        _handle = pi.hProcess;
        if (fp) {
            fprintf(fp, "\r\n\r\n#### pid=%d,cmd=%s #####\r\n\r\n", _pid, cmd.data());
        }
        InfoL << "start child process " << _pid << ", log file:" << log_file;
    } else {
        WarnL << "start child process fail: " << get_uv_errmsg();
    }
    if (fp) {
        fclose(fp);
    }
#else

    // 子进程不能分配内存，所以先准备好参数、日志目录和日志开头(pid之后的内容)
    // The child process can not allocate memory, so prepare the arguments, the log directory and the beginning of the log (after the pid)
    auto result = parse_shell_like(cmd);
    auto argv = make_argv(result.args);
    _StrPrinter log_head;
    log_head << ",cmd=" << cmd << " #####\r\n";
    if (result.ok) {
        auto argc = 0u;
        log_head << "\r\n#### args #####\r\n";
        for (auto &arg : argv) {
            log_head << "arg[" << argc++ << "]: " << (arg ? arg : "null") << "\r\n";
        }
        log_head << "\r\n#### process log #####\r\n";
    } else {
        log_head << "parse cmd line failed: " << result.error_msg << ", pos: " << result.error_pos;
    }
    string child_log;
    if (!log_file.empty()) {
        File::create_path(log_file, 0777);
        child_log = log_file + ".";
        // 为子进程pid预留空间
        // Reserve space for the pid of the child process
        child_log.append(16, '\0');
    }
    _pid = startChildProcess(child_log.empty() ? nullptr : &child_log[0], log_head.data(), result.ok ? (char *const *)argv.data() : nullptr);
    if (_pid == -1) {
        throw std::runtime_error(StrPrinter << "fork child process failed, cmd: " << cmd << ",err:" << get_uv_errmsg());
    }
    if (log_file.empty()) {
        // 未指定子进程日志文件时，重定向至/dev/null  [AUTO-TRANSLATED:dd0c9853]
        // Redirect child process logs to /dev/null if no log file is specified.
        log_file = "/dev/null";
    } else {
        log_file = StrPrinter << log_file << "." << _pid;
    }
    InfoL << "start child process " << _pid << ", log file:" << log_file;
#endif // _WIN32
}

/**
 * 获取进程是否存活状态
 * @param pid 进程号
 * @param exit_code_ptr 进程返回代码
 * @param block 是否阻塞等待
 * @return 进程是否还在运行
 * Get the process's alive status.
 * @param pid Process ID
 * @param exit_code_ptr Process return code
 * @param block Whether to block and wait
 * @return Whether the process is still running
 
 * [AUTO-TRANSLATED:ef80ff17]
 */
static bool s_wait(pid_t pid, void *handle, int *exit_code_ptr, bool block) {
    if (pid <= 0) {
        return false;
    }
#ifdef _WIN32
    DWORD code = 0;
    if (block) {
        // 一直等待  [AUTO-TRANSLATED:ca8a5e14]
        // Wait indefinitely.
        code = WaitForSingleObject(handle, INFINITE);
    } else {
        code = WaitForSingleObject(handle, 0);
    }

    if (code == WAIT_FAILED || code == WAIT_OBJECT_0) {
        // 子进程已经退出了,获取子进程退出代码  [AUTO-TRANSLATED:c39663b2]
        // The child process has exited, get the child process exit code.
        DWORD exitCode = 0;
        if (exit_code_ptr && GetExitCodeProcess(handle, &exitCode)) {
            *exit_code_ptr = exitCode;
        }
        return false;
    }

    if (code == WAIT_TIMEOUT) {
        // 子进程还在线  [AUTO-TRANSLATED:3d32ef56]
        // The child process is still online.
        return true;
    }
    // 不太可能运行到此处  [AUTO-TRANSLATED:b1fde65d]
    // It is unlikely to run to this point.
    WarnL << "WaitForSingleObject ret:" << code;
    return false;
#else
    int status = 0;
    pid_t p = waitpid(pid, &status, block ? 0 : WNOHANG);
    // 被信号杀死时不能当作正常退出，与shell一致返回128+信号值
    // It is not a normal exit if the process is killed by a signal, return 128 + signal number as shell does
    int exit_code = WIFSIGNALED(status) ? 128 + WTERMSIG(status) : WEXITSTATUS(status);
    if (exit_code_ptr && p > 0) {
        *exit_code_ptr = exit_code;
    }
    if (p < 0) {
        WarnL << "waitpid failed, pid=" << pid << ", err=" << get_uv_errmsg();
        return false;
    }
    if (p > 0) {
        InfoL << "process terminated, pid=" << pid << ", exit code=" << exit_code;
        return false;
    }
    return true;
#endif // _WIN32
}

#ifdef _WIN32
// Inspired from http://stackoverflow.com/a/15281070/1529139
// and http://stackoverflow.com/q/40059902/1529139
bool signalCtrl(DWORD dwProcessId, DWORD dwCtrlEvent) {
    bool success = false;
    DWORD thisConsoleId = GetCurrentProcessId();
    // Leave current console if it exists
    // (otherwise AttachConsole will return ERROR_ACCESS_DENIED)
    bool consoleDetached = (FreeConsole() != FALSE);

    if (AttachConsole(dwProcessId) != FALSE) {
        // Add a fake Ctrl-C handler for avoid instant kill is this console
        // WARNING: do not revert it or current program will be also killed
        SetConsoleCtrlHandler(nullptr, true);
        success = (GenerateConsoleCtrlEvent(dwCtrlEvent, 0) != FALSE);
        FreeConsole();
    }

    if (consoleDetached) {
        // Create a new console if previous was deleted by OS
        if (AttachConsole(thisConsoleId) == FALSE) {
            int errorCode = GetLastError();
            if (errorCode == 31) {
                // 31=ERROR_GEN_FAILURE
                AllocConsole();
            }
        }
    }
    return success;
}
#endif // _WIN32

static void s_kill(pid_t pid, void *handle, int max_delay, bool force) {
    if (pid <= 0) {
        // pid无效  [AUTO-TRANSLATED:6665d7a0]
        // Invalid pid.
        return;
    }
#ifdef _WIN32
    // windows下目前没有比较好的手段往子进程发送SIGTERM或信号  [AUTO-TRANSLATED:cd32ad25]
    // Currently, there is no good way to send SIGTERM or signals to child processes under Windows.
    // 所以杀死子进程的方式全部强制为立即关闭  [AUTO-TRANSLATED:2fc31f2b]
    // Therefore, all methods of killing child processes are forced to be immediate closure.
    force = true;
    if (force) {
        // 强制关闭子进程  [AUTO-TRANSLATED:f3c712f6]
        // Force close the child process.
        // 退出代码不能为0，否则会被当作正常退出
        // The exit code must not be 0, otherwise it is regarded as a normal exit
        TerminateProcess(handle, 1);
    } else {
        // 非强制关闭，发送Ctr+C信号  [AUTO-TRANSLATED:fe9bf53f]
        // Non-forced closure, send Ctrl+C signal.
        signalCtrl(pid, CTRL_C_EVENT);
    }
#else
    if (::kill(pid, force ? SIGKILL : SIGTERM) == -1) {
        // 进程可能已经退出了  [AUTO-TRANSLATED:682a8b61]
        // The process may have already exited.
        WarnL << "kill process " << pid << " failed:" << get_uv_errmsg();
        return;
    }
#endif // _WIN32

    if (force) {
        // 发送SIGKILL信号后，阻塞等待退出  [AUTO-TRANSLATED:4fc03dae]
        // After sending the SIGKILL signal, block and wait for exit.
        s_wait(pid, handle, nullptr, true);
        DebugL << "force kill " << pid << " success!";
        return;
    }

    // 发送SIGTERM信号后，2秒后检查子进程是否已经退出  [AUTO-TRANSLATED:b9878b28]
    // After sending the SIGTERM signal, check if the child process has exited after 2 seconds.
    EventPollerPool::Instance().getPoller()->doDelayTask(max_delay, [pid, handle]() {
        if (!s_wait(pid, handle, nullptr, false)) {
            // 进程已经退出了  [AUTO-TRANSLATED:ad02bb63]
            // The process has exited.
            return 0;
        }
        // 进程还在运行  [AUTO-TRANSLATED:b1aa9ba4]
        // The process is still running.
        WarnL << "process still working,force kill it:" << pid;
        s_kill(pid, handle, 0, true);
        return 0;
    });
}

void Process::kill(int max_delay, bool force) {
    if (_pid <= 0) {
        return;
    }
    s_kill(_pid, _handle, max_delay, force);
    _pid = -1;
#ifdef _WIN32
    if (_handle) {
        CloseHandle(_handle);
        _handle = nullptr;
    }
#endif
}

Process::~Process() {
    kill(2000);
}

Process::Process() {}

bool Process::wait(bool block) {
    return s_wait(_pid, _handle, &_exit_code, block);
}

int Process::exit_code() {
    return _exit_code;
}
