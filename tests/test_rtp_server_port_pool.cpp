/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

// RtpServer多路复用时的随机端口回归用例
// 覆盖: 使用期间该端口不能被再次分配，关闭后应能再次分配；所有来源的流都应能收到，不能被多余的socket分走。
// Regression test for the random port of a multiplexed RtpServer: the port must not be allocated again while it is in use, and should be available again
// after the server is closed. The streams of all the sources should be received, none of them is delivered to a redundant socket.

#include <atomic>
#include <chrono>
#include <iostream>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "Common/config.h"
#include "Network/Socket.h"
#include "Rtp/RtpServer.h"
#include "Rtsp/Rtsp.h"
#include "Util/logger.h"

using namespace std;
using namespace toolkit;
using namespace mediakit;

#if defined(ENABLE_RTPPROXY)
namespace {

static constexpr auto kLocalIP = "127.0.0.1";
// 端口池允许的最小范围
// The smallest range allowed by the port pool
static constexpr auto kPortRange = "26000-26036";
static constexpr size_t kPairCount = 18;

using SockPair = pair<Socket::Ptr, Socket::Ptr>;

void expect(bool cond, const string &message) {
    if (!cond) {
        throw runtime_error(message);
    }
}

// socket在所属的事件线程销毁，等待其完成，端口此时才归还端口池
// Sockets are destroyed in their event threads, wait for it, the ports are returned to the pool only then
void waitSocketsDestroyed() {
    EventPollerPool::Instance().for_each([](const TaskExecutor::Ptr &executor) { executor->sync([]() {}); });
}

RtpServer::Ptr createServer(RtpServer::TcpMode tcp_mode) {
    waitSocketsDestroyed();
    auto server = std::make_shared<RtpServer>();
    server->start(0, kLocalIP, MediaTuple { DEFAULT_VHOST, kRtpAppName, "test", "" }, tcp_mode, true, 0, 0, true);
    waitSocketsDestroyed();
    return server;
}

// 从端口池分配一对端口，失败时返回空
// Allocate a pair of ports from the pool, null if it fails
SockPair allocate(bool re_use_port) {
    auto ret = make_pair(Socket::createSocket(), Socket::createSocket());
    try {
        makeSockPair(ret, kLocalIP, re_use_port);
    } catch (const exception &) {
        return SockPair();
    }
    return ret;
}

void testPortPool() {
    auto server = createServer(RtpServer::NONE);
    auto port = server->getPort();
    // 取完端口池；允许复用端口，因此使用中的端口如果还在池中也能分配成功
    // Exhaust the pool. The ports can be reused, so a port in use can be allocated if it is still in the pool
    vector<SockPair> pairs;
    for (size_t i = 0; i < 2 * kPairCount; ++i) {
        auto pr = allocate(true);
        if (pr.first) {
            expect(pr.first->get_local_port() != port, "the port in use is allocated again");
            pairs.emplace_back(std::move(pr));
        }
    }
    expect(!pairs.empty(), "no port is allocated");

    server = nullptr;
    for (int i = 0; i < 1000; ++i) {
        auto pr = allocate(false);
        if (pr.first && pr.first->get_local_port() == port) {
            return;
        }
        if (pr.first) {
            pairs.emplace_back(std::move(pr));
        }
        this_thread::sleep_for(chrono::milliseconds(10));
    }
    throw runtime_error("the port is not available after the server is closed");
}

void testReceive() {
    static int s_tag;
    static mutex s_mtx;
    static set<string> s_streams;
    NoticeCenter::Instance().addListener(&s_tag, Broadcast::kBroadcastMediaPublish, [](BroadcastMediaPublishArgs) {
        // 收到首个rtp包时触发
        // Triggered when the first rtp packet is received
        lock_guard<mutex> lck(s_mtx);
        s_streams.emplace(args.stream);
    });

    auto server = createServer(RtpServer::NONE);
    auto addr = SockUtil::make_sockaddr(kLocalIP, server->getPort());
    // 系统按来源地址把udp包分给复用同一端口的socket，来源足够多时每个socket都会分到
    // The system delivers udp packets to the sockets reusing the port by the source address, with enough sources each socket gets some
    vector<Socket::Ptr> clients;
    for (int i = 0; i < 64; ++i) {
        clients.emplace_back(Socket::createSocket());
        expect(clients.back()->bindUdpSock(0, kLocalIP, false), "create the udp client failed");
    }
    size_t count = 0;
    for (int i = 0; i < 1000 && count < clients.size(); ++i) {
        for (size_t j = 0; j < clients.size(); ++j) {
            string rtp("\x80\x08\x00\x01\x00\x00\x00\x01\x00\x00\x00", 11);
            clients[j]->send(rtp + (char)(j + 1), (struct sockaddr *)&addr, SockUtil::get_sock_len((struct sockaddr *)&addr));
        }
        this_thread::sleep_for(chrono::milliseconds(10));
        lock_guard<mutex> lck(s_mtx);
        count = s_streams.size();
    }
    NoticeCenter::Instance().delListener(&s_tag);
    expect(count == clients.size(), "only " + to_string(count) + " of " + to_string(clients.size()) + " sources are received");
}

void testConnect() {
    // 多路复用时没有与端口绑定的单个流，不支持主动连接
    // There is no single stream bound to the port, so connecting to a server is not supported
    static atomic<bool> s_failed { false };
    auto server = createServer(RtpServer::ACTIVE);
    server->connectToServer(kLocalIP, server->getPort(), [](const SockException &ex) { s_failed = (bool)ex; });
    expect(s_failed, "connecting to a server should be rejected");
}

} // namespace
#endif // defined(ENABLE_RTPPROXY)

int main() {
    // 多个线程会同时写日志，默认的同步写入不是线程安全的
    // Logs are written by several threads at the same time, which is not thread safe with the default synchronous writing
    Logger::Instance().setWriter(make_shared<AsyncLogWriter>());
#if defined(ENABLE_RTPPROXY)
    try {
        mINI::Instance()[RtpProxy::kPortRange] = kPortRange;
        EventPollerPool::setPoolSize(2);
        testPortPool();
        testReceive();
        testConnect();
        // 退出前等待socket销毁；任务在同一批全部执行后才释放，因此等待两次，确保事件线程不再持有它们
        // Wait for the sockets to be destroyed before exiting. The tasks are only released after all of the same batch are executed, so wait
        // twice to make sure that the event threads do not hold them any more
        waitSocketsDestroyed();
        waitSocketsDestroyed();
    } catch (const std::exception &ex) {
        cerr << "test_rtp_server_port_pool failed: " << ex.what() << endl;
        return 1;
    }
#endif // defined(ENABLE_RTPPROXY)
    cout << "test_rtp_server_port_pool passed" << endl;
    return 0;
}
