/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in
 * the LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

// WebRtcSession 解析 STUN USERNAME 的边界回归用例
// Boundary regression tests for the STUN USERNAME handling in WebRtcSession

#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>

#include "Network/Buffer.h"
#include "Network/Socket.h"
#include "Poller/EventPoller.h"
#include "Util/util.h"
#include "../webrtc/StunPacket.hpp"
#include "../webrtc/WebRtcEchoTest.h"
#include "../webrtc/WebRtcSession.h"

using namespace std;
using namespace toolkit;
using namespace mediakit;

namespace {

void expect(bool cond, const string &message) {
    if (!cond) {
        throw runtime_error(message);
    }
}

// 构造携带指定 USERNAME 的 Binding Request，并确认它能被正常解析，
// 避免报文本身非法而提前返回，使用例失去意义
// Build a Binding Request carrying the given USERNAME and make sure it is parsable, otherwise
// the code under test would return early and the case would prove nothing
Buffer::Ptr makeBindingRequest(const string &username) {
    RTC::BindingPacket packet;
    packet.setNeedMessageIntegrity(false);
    packet.setNeedFingerprint(false);
    auto attr = make_shared<RTC::StunAttrUserName>();
    attr->setUsername(username);
    packet.addAttribute(std::move(attr));
    packet.serialize();

    auto parsed = RTC::StunPacket::parse((const uint8_t *)packet.data(), packet.size());
    expect(parsed != nullptr, "binding request should be parsable");
    expect(parsed->getUsername() == username, "username should survive the round trip");
    return make_shared<BufferString>(string(packet.data(), packet.size()));
}

// 拆分结果为空时应视为未知用户
// An empty split result must be treated as an unknown user
void testQueryPollerDelimiterOnly() {
    for (size_t count = 1; count <= 4; ++count) {
        expect(WebRtcSession::queryPoller(makeBindingRequest(string(count, ':'))) == nullptr,
               "delimiter-only username must not match any transport");
    }
}

void testQueryPollerUnknownUser() {
    expect(WebRtcSession::queryPoller(makeBindingRequest("")) == nullptr, "empty username must not match any transport");
    expect(WebRtcSession::queryPoller(makeBindingRequest("a:b")) == nullptr, "unknown username must not match any transport");
}

// 首包查不到 transport 时必须抛出异常，由 TcpServer/UdpServer 捕获后断开该会话
// The first packet must throw when no transport is found; TcpServer/UdpServer catch it and
// close that session only
void testSessionRejectsUnknownUser() {
    auto poller = EventPollerPool::Instance().getPoller();
    for (auto &username : { string(":"), string(""), string("a:b") }) {
        auto session = make_shared<WebRtcSession>(Socket::createSocket(poller, false));
        bool rejected = false;
        try {
            session->onRecv(makeBindingRequest(username));
        } catch (const AssertFailedException &) {
            rejected = true;
        }
        expect(rejected, "session must reject username \"" + username + "\"");
    }
    // Socket 的析构会投递到所属 poller，等待其执行完毕
    // Socket is destroyed asynchronously on its poller, wait until that is done
    poller->sync([]() {});
}

// 合法的 local-ufrag:remote-ufrag 仍需定位到 transport 所在线程
// A valid local-ufrag:remote-ufrag must still resolve to the poller of the transport
void testQueryPollerRegisteredUser() {
    auto poller = EventPollerPool::Instance().getPoller();
    auto transport = WebRtcEchoTest::create(poller);
    auto request = makeBindingRequest(transport->getIdentifier() + ":remote");
    auto result = WebRtcSession::queryPoller(request);
    // transport 注册后持有自身引用，需主动关闭；在其所在线程同步释放，避免与进程退出时的静态对象析构竞争
    // A registered transport holds a reference to itself, so it must be shut down explicitly. Release
    // it synchronously on its own poller to avoid racing with static destruction at process exit
    weak_ptr<WebRtcEchoTest> weak_transport = transport;
    poller->sync([&]() {
        transport->safeShutdown(SockException(Err_shutdown, "test finished"));
        transport = nullptr;
    });
    expect(weak_transport.expired(), "transport should be released after shutdown");
    expect(result == poller, "registered username should resolve to its poller");
}

} // namespace

int main() {
    Logger::Instance().setWriter(std::make_shared<AsyncLogWriter>());
    try {
        testQueryPollerDelimiterOnly();
        testQueryPollerUnknownUser();
        testSessionRejectsUnknownUser();
        testQueryPollerRegisteredUser();
        cout << "test_webrtc_username_bounds passed" << endl;
    } catch (const exception &ex) {
        cerr << "test_webrtc_username_bounds failed: " << ex.what() << endl;
        return -1;
    }
    return 0;
}
