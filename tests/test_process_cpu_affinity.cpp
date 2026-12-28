/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

// 在绑定了cpu的线程启动子进程时，不能改变该线程的绑定，子进程也不能跟着被绑定
// When a child process is started by a thread bound to a cpu, the thread must stay bound and the child process must not be bound
#include <iostream>
#if defined(__linux__) && !defined(ANDROID)
#include <csignal>
#include <pthread.h>
#include <sched.h>
#include <thread>
#include <unistd.h>
#include "../server/Process.h"
#endif

using namespace std;

int main(int argc, char *argv[]) {
#if !defined(__linux__) || defined(ANDROID)
    // 其他系统不绑定cpu
    // Threads are not bound to cpus on other systems
    return 0;
#else
    // 启动者可能忽略了该信号，此时无法获取退出代码
    // It may be ignored by the launcher, then the exit code is not available
    signal(SIGCHLD, SIG_DFL);

    cpu_set_t main_cpus, bound, current;
    if (sched_getaffinity(argc > 1 ? getppid() : 0, sizeof(main_cpus), &main_cpus) != 0) {
        cout << "test_process_cpu_affinity skipped, can not get the cpu affinity" << endl;
        return 0;
    }
    if (argc > 1) {
        // 作为子进程运行，与父进程的主线程比较
        // Run as the child process, compare with the main thread of the parent process
        return sched_getaffinity(0, sizeof(current), &current) == 0 && CPU_EQUAL(&current, &main_cpus) ? 0 : 1;
    }

    // 主线程不使用第一个cpu(模拟taskset)，而调用线程只使用它
    // The main thread does not use the first cpu (as if it is set by taskset), and the calling thread only uses this one
    int cpu = 0;
    while (!CPU_ISSET(cpu, &main_cpus)) {
        ++cpu;
    }
    CPU_ZERO(&bound);
    CPU_SET(cpu, &bound);
    CPU_CLR(cpu, &main_cpus);
    if (CPU_COUNT(&main_cpus) == 0 || sched_setaffinity(0, sizeof(main_cpus), &main_cpus) != 0) {
        cout << "test_process_cpu_affinity skipped, at least 2 cpus are required" << endl;
        return 0;
    }

    int ret = 1;
    thread([&]() {
        if (pthread_setaffinity_np(pthread_self(), sizeof(bound), &bound) != 0) {
            cout << "test_process_cpu_affinity skipped, can not bind the thread to a cpu" << endl;
            ret = 0;
            return;
        }

        Process process;
        process.run("/proc/self/exe child", "");
        process.wait(true);
        bool child_ok = process.exit_code() == 0;
        if (!child_ok) {
            cerr << "the cpu affinity of the child process is different from the one of the main thread" << endl;
        }
        bool thread_ok = sched_getaffinity(0, sizeof(current), &current) == 0 && CPU_EQUAL(&bound, &current);
        if (!thread_ok) {
            cerr << "the cpu affinity of the calling thread is changed" << endl;
        }
        if (child_ok && thread_ok) {
            cout << "test_process_cpu_affinity passed" << endl;
            ret = 0;
        }
    }).join();
    return ret;
#endif
}
