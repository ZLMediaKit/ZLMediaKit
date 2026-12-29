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

using namespace std;
using namespace toolkit;
using namespace mediakit;

#if !defined(_WIN32)
// 文件描述符耗尽，打开socket失败
// The file descriptors are used up, so the socket can not be opened
static bool testOpenSocketFailed(const EventPoller::Ptr &poller) {
    MediaPlayer::Ptr player;
    string error;
    poller->sync([&]() {
        player = make_shared<MediaPlayer>(poller);
        player->setOnPlayResult([&](const SockException &ex) { error = ex.what(); });
        // 将上限设为最小的可用文件描述符，已打开的不受影响
        // Set the limit to the lowest available file descriptor, those already open are not affected
        int fd = ::open("/dev/null", O_RDONLY);
        ::close(fd);
        struct rlimit limit;
        getrlimit(RLIMIT_NOFILE, &limit);
        auto old_limit = limit;
        limit.rlim_cur = fd;
        setrlimit(RLIMIT_NOFILE, &limit);
        // 在poller线程调用，返回时已经尝试打开socket
        // It is called in the poller thread, so opening the socket has been tried when it returns
        player->play("srt://127.0.0.1:9000?streamid=#!::r=live/test,m=request");
        setrlimit(RLIMIT_NOFILE, &old_limit);
    });
    string result;
    poller->sync([&]() {
        result = error;
        player = nullptr;
    });
    if (result.find("open udp socket failed") == string::npos) {
        cerr << "the failure to open the socket is not reported at once: " << result << endl;
        return false;
    }
    return true;
}
#endif

int main() {
#if defined(_WIN32)
    // windows下其他socket设置SO_REUSEADDR后总是可以绑定，无法用该方法检查
    // Another socket with SO_REUSEADDR can always be bound on windows, so it can not be checked in this way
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

    MediaPlayer::Ptr player;
    poller->sync([&]() {
        player = make_shared<MediaPlayer>(poller);
        player->play("srt://127.0.0.1:" + to_string(server->get_local_port()) + "?streamid=#!::r=live/test,m=request");
    });
    for (int i = 0; i < 1000 && !port; ++i) {
        this_thread::sleep_for(chrono::milliseconds(10));
    }

    bool shared = false;
    if (port) {
        shared = Socket::createSocket(poller, false)->bindUdpSock(port, "0.0.0.0", true);
    }
    poller->sync([&]() {
        player = nullptr;
        server = nullptr;
    });
    if (!port) {
        cerr << "no srt handshake received" << endl;
        return 1;
    }
    if (shared) {
        cerr << "the port of srt caller can be shared by another socket" << endl;
        return 1;
    }
    if (!testOpenSocketFailed(poller)) {
        return 1;
    }
    cout << "all srt caller port tests passed" << endl;
    return 0;
#endif
}
