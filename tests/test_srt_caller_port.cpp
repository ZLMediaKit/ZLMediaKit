/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

// srt主动连接使用的随机端口不能被其他socket共用；打开socket失败时应立即回调
// The random port used by an active srt connection must not be shared by other sockets, and a failure to open the socket must be
// reported at once
#include <atomic>
#include <chrono>
#include <functional>
#include <future>
#include <iostream>
#include <string>
#include <thread>
#if !defined(_WIN32)
#include <fcntl.h>
#include <sys/resource.h>
#include <unistd.h>
#endif
#include "Network/Socket.h"
#include "Player/MediaPlayer.h"
#include "Pusher/MediaPusher.h"
#include "TS/TSMediaSource.h"
#include "../srt/SrtPlayer.h"

using namespace std;
using namespace toolkit;
using namespace mediakit;

#if !defined(_WIN32)
class TestPlayer : public PlayerImp<SrtPlayer, PlayerBase> {
public:
    TestPlayer(const EventPoller::Ptr &poller) : PlayerImp<SrtPlayer, PlayerBase>(poller) {}

    int result_count = 0;

protected:
    void onPlayResult(const SockException &) override { ++result_count; }
};

// 在文件描述符耗尽时执行func，此时打开socket会失败
// Execute func with the file descriptors used up, so opening a socket fails
static void runWithoutFreeFd(const function<void()> &func) {
    // 将上限设为最小的可用文件描述符，已打开的不受影响
    // Set the limit to the lowest available file descriptor, those already open are not affected
    int fd = ::open("/dev/null", O_RDONLY);
    ::close(fd);
    struct rlimit limit;
    getrlimit(RLIMIT_NOFILE, &limit);
    auto old_limit = limit;
    limit.rlim_cur = fd;
    setrlimit(RLIMIT_NOFILE, &limit);
    func();
    setrlimit(RLIMIT_NOFILE, &old_limit);
}

// 应立即回调失败，但是要在publish返回之后，回调中可以释放推流器(释放后访问需要用ASan或valgrind检查)
// The failure must be reported at once but after publish returns, and the pusher can be released in the callback (ASan or valgrind is
// required to detect a use after free)
static bool testOpenSocketFailed(const EventPoller::Ptr &poller) {
    auto src = make_shared<TSMediaSource>(MediaTuple { DEFAULT_VHOST, "live", "test", "" });
    MediaPusher::Ptr pusher;
    promise<string> result;
    bool called = false;
    bool called_in_publish = true;
    poller->sync([&]() {
        pusher = make_shared<MediaPusher>(src, poller);
        pusher->setOnPublished([&](const SockException &ex) {
            called = true;
            pusher = nullptr;
            result.set_value(ex.what());
        });
        // 在poller线程调用，返回时已经尝试打开socket
        // It is called in the poller thread, so opening the socket has been tried when it returns
        runWithoutFreeFd([&]() { pusher->publish("srt://127.0.0.1:9000?streamid=#!::r=live/test,m=publish"); });
        called_in_publish = called;
    });
    auto future = result.get_future();
    // 握手超时为10秒
    // The handshake timeout is 10 seconds
    if (future.wait_for(chrono::seconds(5)) != future_status::ready) {
        cerr << "the failure to open the socket is not reported at once" << endl;
        poller->sync([&]() { pusher = nullptr; });
        return false;
    }
    auto error = future.get();
    // 等待回调执行完毕
    // Wait for the callback to finish
    poller->sync([]() {});
    if (error.find("open udp socket failed") == string::npos) {
        cerr << "unexpected error: " << error << endl;
        return false;
    }
    if (called_in_publish) {
        cerr << "the failure is reported before publish returns" << endl;
        return false;
    }
    return true;
}

// 失败尚未回调时执行action，返回之后总的回调次数
// Execute action before the failure is reported, and return the total number of callbacks
static int countResult(const EventPoller::Ptr &poller, const string &url, const function<void(TestPlayer &)> &action) {
    shared_ptr<TestPlayer> player;
    promise<int> count;
    poller->sync([&]() {
        player = make_shared<TestPlayer>(poller);
        runWithoutFreeFd([&]() { player->play(url); });
        action(*player);
        // 延时任务按时间顺序执行，此时失败的回调如果没有取消，则一定已经执行
        // The delayed tasks are executed in order of time, so the failure must have been reported by then unless it is cancelled
        poller->doDelayTask(50, [&]() {
            auto result_count = player->result_count;
            player = nullptr;
            count.set_value(result_count);
            return 0;
        });
    });
    auto ret = count.get_future().get();
    poller->sync([]() {});
    return ret;
}

static bool testCancelResult(const EventPoller::Ptr &poller, const string &url) {
    if (countResult(poller, url, [](TestPlayer &) {}) != 1) {
        cerr << "the failure should be reported once" << endl;
        return false;
    }
    if (countResult(poller, url, [](TestPlayer &player) { player.teardown(); }) != 0) {
        cerr << "the failure should not be reported after teardown" << endl;
        return false;
    }
    if (countResult(poller, url, [&](TestPlayer &player) { player.play(url); }) != 0) {
        cerr << "the failure should not be reported after playing again" << endl;
        return false;
    }
    if (countResult(poller, url, [&](TestPlayer &player) { runWithoutFreeFd([&]() { player.play(url); }); }) != 1) {
        cerr << "only the failure of the last play should be reported" << endl;
        return false;
    }
    return true;
}
#endif

int main() {
#if defined(_WIN32)
    // windows下其他socket设置SO_REUSEADDR后仍可能绑定成功，无法用该方法检查
    // Another socket with SO_REUSEADDR may still be bound on windows, so it can not be checked in this way
    return 0;
#else
    auto poller = EventPollerPool::Instance().getPoller();
    // 只接收握手包，用于获取对方端口
    // Only receives the handshake packet to get the peer port
    auto server = Socket::createSocket(poller, false);
    if (!server->bindUdpSock(0, "127.0.0.1", false)) {
        cerr << "bind udp server failed" << endl;
        return 1;
    }
    atomic<int> port { 0 };
    server->setOnRead([&](const Buffer::Ptr &, struct sockaddr *addr, int) { port = SockUtil::inet_port(addr); });

    auto url = "srt://127.0.0.1:" + to_string(server->get_local_port()) + "?streamid=#!::r=live/test,m=request";
    MediaPlayer::Ptr player;
    poller->sync([&]() {
        player = make_shared<MediaPlayer>(poller);
        player->play(url);
    });
    for (int i = 0; i < 1000 && !port; ++i) {
        this_thread::sleep_for(chrono::milliseconds(10));
    }

    bool shared = false;
    if (port) {
        shared = Socket::createSocket(poller, false)->bindUdpSock(port, "0.0.0.0", true);
    }
    poller->sync([&]() { player = nullptr; });
    if (!port) {
        cerr << "no srt handshake received" << endl;
    }
    if (shared) {
        cerr << "the port of srt caller can be shared by another socket" << endl;
    }
    bool passed = port && !shared && testOpenSocketFailed(poller) && testCancelResult(poller, url);
    poller->sync([&]() { server = nullptr; });
    if (!passed) {
        return 1;
    }
    cout << "all srt caller port tests passed" << endl;
    return 0;
#endif
}
