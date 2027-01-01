/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

// 随机端口回归用例
// 覆盖: 在非事件线程使用随机端口时，返回后该端口应立即可用于另一种协议(例如RtpServer的tcp被动模式)，不能依赖事件线程稍后关闭试探用的fd；
// 另一种协议的端口被占用时，不能分配该端口。
// Regression test for the random ports: when they are used in a thread other than the event threads, the port should be available for the other protocol
// right after the return (for example, the tcp passive mode of RtpServer), no matter when the event threads run. A port must not be allocated if it is in
// use by the other protocol.

#include <iostream>
#include <mutex>
#include <stdexcept>
#include <string>
#include <vector>

#include "Common/config.h"
#include "Network/Socket.h"
#include "Rtp/RtpServer.h"
#include "Rtsp/Rtsp.h"

using namespace std;
using namespace toolkit;
using namespace mediakit;

// windows下设置了SO_REUSEADDR的tcp端口可以重复监听，没有该问题，也无法占用端口
// On windows a tcp port with SO_REUSEADDR can be listened on more than once, so there is no such problem and the port can not be occupied
#if !defined(_WIN32)
namespace {

static constexpr auto kLocalIP = "127.0.0.1";
// 端口池允许的最小范围，共18对端口
// The smallest range allowed by the port pool, 18 pairs of ports
static constexpr uint16_t kMinPort = 20300;
static constexpr uint16_t kMaxPort = 20336;

void expect(bool cond, const string &message) {
    if (!cond) {
        throw runtime_error(message);
    }
}

pair<Socket::Ptr, Socket::Ptr> makePair(bool is_udp) {
    auto ret = make_pair(Socket::createSocket(), Socket::createSocket());
    makeSockPair(ret, kLocalIP, false, is_udp);
    return ret;
}

// Socket在其事件线程中才关闭fd，等待它们都已关闭，否则会影响之后的用例
// A Socket closes its fd later in its event thread. Wait until all of them are closed, otherwise the following cases are affected
void waitSocketsClosed() {
    EventPollerPool::Instance().for_each([](const TaskExecutor::Ptr &executor) {
        // 一起取出的任务全部执行完才会销毁，而关闭fd的任务可能在销毁时才释放fd(例如libc++)，所以再等待一次
        // The tasks taken out together are destroyed after all of them are executed, and the task that closes the fd may only release it
        // when it is destroyed (with libc++ for example), so wait once more
        executor->sync([]() {});
        executor->sync([]() {});
    });
}

void testAvailableAtOnce() {
    // 占住所有事件线程，此期间它们不能关闭任何fd
    // Occupy all the event threads, so that they can not close any fd
    static mutex s_mtx;
    unique_lock<mutex> lck(s_mtx);
    EventPollerPool::Instance().for_each([](const TaskExecutor::Ptr &executor) {
        executor->async([]() { lock_guard<mutex> lck(s_mtx); });
    });

    auto udp = makePair(true);
    expect(Socket::createSocket()->listen(udp.first->get_local_port(), kLocalIP), "the tcp port is not available after makeSockPair(udp)");
    auto tcp = makePair(false);
    expect(Socket::createSocket()->bindUdpSock(tcp.first->get_local_port(), kLocalIP, false), "the udp port is not available after makeSockPair(tcp)");
#if defined(ENABLE_RTPPROXY)
    auto server = std::make_shared<RtpServer>();
    server->start(0, kLocalIP, MediaTuple { DEFAULT_VHOST, kRtpAppName, "test", "" }, RtpServer::PASSIVE, false);
#endif // defined(ENABLE_RTPPROXY)
}

void testBusyPort(bool is_udp, int offset) {
    // 每对端口都有一个被另一种协议占用
    // One port of each pair is occupied by the other protocol
    vector<SockNum::Ptr> busy;
    for (int port = kMinPort + offset; port < kMaxPort; port += 2) {
        auto fd = is_udp ? SockUtil::listen(port, kLocalIP) : SockUtil::bindUdpSock(port, kLocalIP, false);
        if (fd != -1) {
            busy.emplace_back(std::make_shared<SockNum>(fd, is_udp ? SockNum::Sock_TCP_Server : SockNum::Sock_UDP));
        }
    }
    bool failed = false;
    try {
        makePair(is_udp);
    } catch (const exception &) {
        failed = true;
    }
    waitSocketsClosed();
    expect(failed, string("a port should not be allocated if its ") + (is_udp ? "tcp" : "udp") + " port is in use");
}

} // namespace
#endif // !defined(_WIN32)

int main() {
#if !defined(_WIN32)
    // 多个线程写日志，需要异步写入
    // Several threads write logs, so they should be written asynchronously
    Logger::Instance().setWriter(make_shared<AsyncLogWriter>());
    try {
        mINI::Instance()[RtpProxy::kPortRange] = to_string(kMinPort) + "-" + to_string(kMaxPort);
        for (auto is_udp : { true, false }) {
            testBusyPort(is_udp, 0);
            testBusyPort(is_udp, 1);
        }
        testAvailableAtOnce();
        // 退出前等待事件线程执行完剩余的任务，否则它们可能访问已销毁的全局对象
        // Wait for the event threads to finish the remaining tasks before the exit, otherwise they may access global objects that are destroyed
        waitSocketsClosed();
    } catch (const std::exception &ex) {
        cerr << "test_rtp_server_random_port failed: " << ex.what() << endl;
        return 1;
    }
#endif // !defined(_WIN32)
    cout << "test_rtp_server_random_port passed" << endl;
    return 0;
}
