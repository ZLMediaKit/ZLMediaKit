/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

// srt主动连接使用的随机端口不能被其他socket共用
// The random port used by an active srt connection must not be shared by other sockets
#include <atomic>
#include <chrono>
#include <iostream>
#include <string>
#include <thread>
#include "Network/Socket.h"
#include "Player/MediaPlayer.h"

using namespace std;
using namespace toolkit;
using namespace mediakit;

int main() {
    Logger::Instance().setWriter(std::make_shared<AsyncLogWriter>());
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
    cout << "all srt caller port tests passed" << endl;
    return 0;
#endif
}
