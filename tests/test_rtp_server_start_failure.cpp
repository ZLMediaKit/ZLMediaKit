/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

// RtpServer启动失败回归用例
// 覆盖: tcp端口被占用导致启动失败后，应立即释放udp端口，且不再触发收流超时事件；正常启动的服务器仍应能收流、触发超时事件，关闭后释放端口。
// Regression test for the failed start of RtpServer: if it fails because the tcp port is in use, the udp port should be released immediately and the
// timeout event must not be triggered any more. A server started normally should still receive rtp, trigger the timeout event, and release the port when
// it is closed.

#include <atomic>
#include <chrono>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>

#include "Common/config.h"
#include "Network/Socket.h"
#include "Rtp/RtpServer.h"
#include "Rtsp/Rtsp.h"

using namespace std;
using namespace toolkit;
using namespace mediakit;

// windows下设置了SO_REUSEADDR的tcp端口可以重复监听，无法用占用端口的方式让启动失败
// On windows a tcp port with SO_REUSEADDR can be listened on more than once, so the start can not be made to fail by occupying the port
#if defined(ENABLE_RTPPROXY) && !defined(_WIN32)
namespace {

static constexpr auto kLocalIP = "127.0.0.1";

template <typename Func>
void waitFor(const Func &func, const string &message) {
    for (int i = 0; i < 1000; ++i) {
        if (func()) {
            return;
        }
        this_thread::sleep_for(chrono::milliseconds(10));
    }
    throw runtime_error("timeout: " + message);
}

// 不复用端口，因此只要还有别的socket绑定该端口就会失败
// The port is not reused, so it fails as long as another socket is still bound to it
bool canBindUdp(uint16_t port) {
    auto fd = SockUtil::bindUdpSock(port, kLocalIP, false);
    if (fd == -1) {
        return false;
    }
    close(fd);
    return true;
}

MediaTuple makeTuple(const string &stream) {
    return MediaTuple { DEFAULT_VHOST, kRtpAppName, stream, "" };
}

void startOnBusyPort(const RtpServer::Ptr &server, uint16_t port, bool re_use_port, bool multiplex) {
    try {
        server->start(port, kLocalIP, makeTuple("failed"), RtpServer::PASSIVE, re_use_port, 0, 0, multiplex);
    } catch (const exception &) {
        return;
    }
    throw runtime_error("the start should fail when the tcp port is in use");
}

void test() {
    // 避开系统为对外连接分配的随机端口
    // Avoid the random ports that the system allocates for outgoing connections
    mINI::Instance()[RtpProxy::kPortRange] = "20000-30000";
    mINI::Instance()[RtpProxy::kTimeoutSec] = 1;

    static int s_tag;
    static atomic<int> failed_timeout { 0 }, normal_timeout { 0 };
    NoticeCenter::Instance().addListener(&s_tag, Broadcast::kBroadcastRtpServerTimeout, [&](BroadcastRtpServerTimeoutArgs) {
        ++(tuple.stream == "failed" ? failed_timeout : normal_timeout);
    });
    static atomic<bool> normal_received { false };
    NoticeCenter::Instance().addListener(&s_tag, Broadcast::kBroadcastMediaPublish, [&](BroadcastMediaPublishArgs) {
        // 收到首个rtp包时触发
        // Triggered when the first rtp packet is received
        normal_received = args.stream == "normal";
    });

    // 占用tcp端口，对应的udp端口空闲
    // Occupy the tcp ports, the udp ports with the same number are free
    auto busy = make_pair(Socket::createSocket(), Socket::createSocket());
    makeSockPair(busy, kLocalIP, false, false);
    auto port = busy.first->get_local_port();

    // 启动失败后对象仍被持有，也不能占用端口
    // The port must not be occupied after the failure even if the object is still held
    auto failed = std::make_shared<RtpServer>();
    auto wait_released = [&]() {
        waitFor([&]() { return canBindUdp(port) && canBindUdp(port + 1); }, "the udp port is not released after the start failed");
    };
    wait_released();
    startOnBusyPort(failed, port, false, false);
    wait_released();
    startOnBusyPort(failed, port, true, false);
    wait_released();
    // 单端口多流必须复用端口
    // The port must be reused when a single port receives multiple streams
    startOnBusyPort(failed, port, true, true);
    wait_released();

    // 对照: 正常启动的服务器应触发超时事件，此时失败的服务器早该触发(如果没有释放)
    // Control: a server started normally should trigger the timeout event; by then the failed one would have triggered it, if it were not released
    this_thread::sleep_for(chrono::milliseconds(500));
    auto normal = std::make_shared<RtpServer>();
    normal->start(0, kLocalIP, makeTuple("normal"), RtpServer::NONE, false);
    auto normal_port = normal->getPort();
    auto client = Socket::createSocket();
    auto addr = SockUtil::make_sockaddr(kLocalIP, normal_port);
    if (!client->bindUdpSock(0, kLocalIP) || !client->bindPeerAddr((struct sockaddr *)&addr)) {
        throw runtime_error("create the rtp client failed");
    }
    // G711A，160字节
    // G711A, 160 bytes
    string rtp("\x80\x08\x00\x01\x00\x00\x00\x01\x00\x00\x00\x01", 12);
    client->send(rtp + string(160, '\x55'));
    waitFor([&]() { return normal_received.load(); }, "the server started normally does not receive rtp");
    waitFor([&]() { return normal_timeout > 0; }, "no timeout event of the server started normally");
    if (failed_timeout) {
        throw runtime_error("the timeout event is triggered after the start failed");
    }
    normal = nullptr;
    waitFor([&]() { return canBindUdp(normal_port) && canBindUdp(normal_port + 1); }, "the udp port is not released after the server is closed");

    NoticeCenter::Instance().delListener(&s_tag);
}

} // namespace
#endif // defined(ENABLE_RTPPROXY) && !defined(_WIN32)

int main() {
    Logger::Instance().setWriter(std::make_shared<AsyncLogWriter>());
#if defined(ENABLE_RTPPROXY) && !defined(_WIN32)
    try {
        test();
    } catch (const std::exception &ex) {
        cerr << "test_rtp_server_start_failure failed: " << ex.what() << endl;
        return 1;
    }
#endif // defined(ENABLE_RTPPROXY) && !defined(_WIN32)
    cout << "test_rtp_server_start_failure passed" << endl;
    return 0;
}
