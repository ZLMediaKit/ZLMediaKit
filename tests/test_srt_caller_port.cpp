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
#include "Common/config.h"
#include "Network/Socket.h"
#include "Player/MediaPlayer.h"
#include "Pusher/MediaPusher.h"
#include "TS/TSMediaSource.h"
#include "Util/SSLBox.h"
#include "../srt/SrtPlayer.h"

using namespace std;
using namespace toolkit;
using namespace mediakit;

#if !defined(_WIN32)
// 生存期内只剩free_count(0或1)个文件描述符，为0时打开文件或socket会失败
// Only free_count (0 or 1) file descriptors are left during its lifetime. Opening a file or a socket fails if it is 0
class FdLimit {
public:
    FdLimit(int free_count) {
        // 根据最小的可用文件描述符设置上限，已打开的不受影响
        // The limit is set according to the lowest available file descriptor, those already open are not affected
        int fd = ::open("/dev/null", O_RDONLY);
        ::close(fd);
        getrlimit(RLIMIT_NOFILE, &_old_limit);
        auto limit = _old_limit;
        limit.rlim_cur = fd + free_count;
        setrlimit(RLIMIT_NOFILE, &limit);
    }
    ~FdLimit() { setrlimit(RLIMIT_NOFILE, &_old_limit); }

private:
    struct rlimit _old_limit;
};

class TestPlayer : public PlayerImp<SrtPlayer, PlayerBase> {
public:
    TestPlayer(const EventPoller::Ptr &poller) : PlayerImp<SrtPlayer, PlayerBase>(poller) {}

    int result_count = 0;
    string error;
    string passphrase;
    // 在生成socket id之后，生成密钥和打开socket之前执行
    // Executed after the socket id is generated, and before the keys are generated and the socket is opened
    function<void()> on_get_passphrase;

protected:
    void onPlayResult(const SockException &ex) override {
        ++result_count;
        error = ex.what();
    }
    string getPassphrase() override {
        if (on_get_passphrase) {
            on_get_passphrase();
        }
        return passphrase;
    }
};

// 应立即回调失败，但是要在publish返回之后，回调中可以释放推流器(释放后访问需要用valgrind检查)
// The failure must be reported at once but after publish returns, and the pusher can be released in the callback (valgrind is
// required to detect a use after free)
static bool testOpenSocketFailed(const EventPoller::Ptr &poller) {
    auto src = make_shared<TSMediaSource>(MediaTuple { DEFAULT_VHOST, "live", "test", "" });
    MediaPusher::Ptr pusher;
    promise<SockException> result;
    bool called = false;
    bool called_in_publish = true;
    poller->sync([&]() {
        pusher = make_shared<MediaPusher>(src, poller);
        pusher->setOnPublished([&](const SockException &ex) {
            called = true;
            pusher = nullptr;
            result.set_value(ex);
        });
        // 在poller线程调用，返回时已经尝试打开socket
        // It is called in the poller thread, so opening the socket has been tried when it returns
        FdLimit limit(0);
        pusher->publish("srt://127.0.0.1:9000?streamid=#!::r=live/test,m=publish");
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
    if (error.getErrCode() != Err_other) {
        cerr << "unexpected error: " << error << endl;
        return false;
    }
    if (called_in_publish) {
        cerr << "the failure is reported before publish returns" << endl;
        return false;
    }
    return true;
}

// 在文件描述符耗尽时播放
// Play with the file descriptors used up
static void playWithoutFreeFd(TestPlayer &player, const string &url) {
    FdLimit limit(0);
    player.play(url);
}

// 失败尚未回调时执行action，返回之后总的回调次数
// Execute action before the failure is reported, and return the total number of callbacks
static int countResult(const EventPoller::Ptr &poller, const string &url, const function<void(TestPlayer &)> &action) {
    shared_ptr<TestPlayer> player;
    promise<int> count;
    poller->sync([&]() {
        player = make_shared<TestPlayer>(poller);
        playWithoutFreeFd(*player, url);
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
    if (countResult(poller, url, [&](TestPlayer &player) { playWithoutFreeFd(player, url); }) != 1) {
        cerr << "only the failure of the last play should be reported" << endl;
        return false;
    }
    return true;
}

// 生成socket id之后文件描述符才耗尽，此时生成密钥(仅linux，且设置了密码)或打开socket失败，应同样立即回调一次
// The file descriptors are used up after the socket id is generated, then generating the keys (only on linux, if there is a passphrase) or
// opening the socket fails. It must be reported at once and only once as well
static bool testFailedAfterSocketId(const EventPoller::Ptr &poller, const string &url, const string &passphrase) {
    shared_ptr<TestPlayer> player;
    promise<void> finished;
    int result_count = 0;
    string error;
    poller->sync([&]() {
        unique_ptr<FdLimit> limit;
        player = make_shared<TestPlayer>(poller);
        player->passphrase = passphrase;
        player->on_get_passphrase = [&]() {
            if (!limit) {
                limit.reset(new FdLimit(0));
            }
        };
        player->play(url);
        player->on_get_passphrase = nullptr;
        poller->doDelayTask(50, [&]() {
            result_count = player->result_count;
            error = player->error;
            player = nullptr;
            finished.set_value();
            return 0;
        });
    });
    // play抛异常时不会执行延时任务
    // The delayed task is not executed if play throws
    finished.get_future().wait_for(chrono::seconds(5));
    poller->sync([&]() { player = nullptr; });
    if (result_count != 1) {
        cerr << "the failure after generating the socket id should be reported once, passphrase: " << passphrase << endl;
        return false;
    }
    if (passphrase.empty() && error.find("open udp socket failed") == string::npos) {
        cerr << "unexpected error: " << error << endl;
        return false;
    }
    return true;
}

#if defined(ENABLE_OPENSSL)
// 只剩一个文件描述符时，应先取随机数再打开socket，这样仍可以发起连接
// With a single file descriptor left, the random numbers must be generated before opening the socket, so that a connection can still be started
static bool testLastFd(const EventPoller::Ptr &poller) {
    auto server = Socket::createSocket(poller, false);
    if (!server->bindUdpSock(0, "127.0.0.1", false)) {
        cerr << "bind udp server failed" << endl;
        return false;
    }
    atomic<bool> received { false };
    server->setOnRead([&](const Buffer::Ptr &, struct sockaddr *, int) { received = true; });
    shared_ptr<TestPlayer> player;
    poller->sync([&]() {
        player = make_shared<TestPlayer>(poller);
        player->passphrase = "0123456789";
        FdLimit limit(1);
        player->play("srt://127.0.0.1:" + to_string(server->get_local_port()) + "?streamid=#!::r=live/test,m=request");
    });
    for (int i = 0; i < 1000 && !received; ++i) {
        this_thread::sleep_for(chrono::milliseconds(10));
    }
    poller->sync([&]() {
        player = nullptr;
        server = nullptr;
    });
    if (!received) {
        cerr << "no srt handshake received with a single file descriptor left" << endl;
    }
    return received;
}
#endif
#endif

int main() {
    Logger::Instance().setWriter(std::make_shared<AsyncLogWriter>());
    // 先在主线程初始化 OpenSSL，否则退出时它会先于使用它的线程清理，被误报为内存泄漏
    // Initialize OpenSSL in the main thread first. Otherwise it is cleaned up before the thread that uses it ends,
    // and this is reported as a memory leak
    SSL_Initor::Instance();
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

    // 双方绑定的地址相同，且srt的socket没有连接对端，所以各系统都不允许共用；windows的依据是微软文档中同一用户的绑定结果表
    // Both are bound to the same address, and the srt socket is not connected, so sharing is not allowed on any system. For windows, it
    // is specified by the table of the bind calls made under the same user account in
    // https://learn.microsoft.com/en-us/windows/win32/winsock/using-so-reuseaddr-and-so-exclusiveaddruse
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
    bool passed = port && !shared;
#if !defined(_WIN32)
    // windows没有限制文件描述符数量的接口，无法模拟打开socket失败
    // The number of file descriptors can not be limited on windows, so the failure to open a socket can not be simulated
    passed = passed && testOpenSocketFailed(poller) && testCancelResult(poller, url);
    passed = passed && testFailedAfterSocketId(poller, url, "") && testFailedAfterSocketId(poller, url, "0123456789");
#if defined(ENABLE_OPENSSL)
    passed = passed && testLastFd(poller);
#endif
#endif
    poller->sync([&]() { server = nullptr; });
    if (!passed) {
        return 1;
    }
    cout << "all srt caller port tests passed" << endl;
    return 0;
}
