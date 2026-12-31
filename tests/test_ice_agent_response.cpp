/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

// IceAgent 收到不合格响应时的回归用例：只丢弃该响应，会话使用的 socket 必须保持可用
// Regression tests for unacceptable responses received by IceAgent: only the response is dropped,
// the socket used by the session must stay usable

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <functional>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>

#include <openssl/crypto.h>

#include "Network/Socket.h"
#include "Poller/EventPoller.h"
#include "../webrtc/IceTransport.hpp"

using namespace std;
using namespace toolkit;
using namespace RTC;

namespace {

const string kPeerUfrag = "peerUfrag";
const string kPeerPassword = "peerPassword1234567890";

void expect(bool cond, const string &message) {
    if (!cond) {
        throw runtime_error(message);
    }
}

bool waitUntil(const function<bool()> &cond) {
    for (int i = 0; i < 500; ++i) {
        if (cond()) {
            return true;
        }
        this_thread::sleep_for(chrono::milliseconds(10));
    }
    return cond();
}

class TestIceAgent : public IceAgent {
public:
    using Ptr = shared_ptr<TestIceAgent>;
    using IceAgent::IceAgent;
    using IceAgent::connectivityCheck;
    using IceAgent::createUdpSocket;
    using IceAgent::gatheringRelayCandidate;
    using IceAgent::gatheringSrflxCandidate;

    bool hasNominatedPair() const { return _nominated_pair != nullptr; }
};

// 除原子变量与 _checked 外，成员只在 poller 线程访问
// Except the atomics and _checked, members are only accessed on the poller thread
class TestSession : public IceTransport::Listener {
public:
    using ResponseMaker = function<StunPacket::Ptr(const StunPacket::Ptr &request)>;

    explicit TestSession(const EventPoller::Ptr &poller) : _poller(poller) {
        _peer = Socket::createSocket(_poller, false);
        _peer->setOnRead([this](const Buffer::Ptr &buf, struct sockaddr *addr, int addr_len) {
            auto request = StunPacket::parse((const uint8_t *)buf->data(), buf->size());
            if (!request || request->getClass() != StunPacket::Class::REQUEST) {
                return;
            }
            auto response = _make_response(request);
            response->serialize();
            _peer->send(response, addr, addr_len);
        });
        // 关闭端口重用，否则系统可能把同一个端口也分配给 agent
        // Port reuse is disabled, otherwise the system may assign the same port to the agent as well
        expect(_peer->bindUdpSock(0, "127.0.0.1", false), "peer socket should bind");

        _poller->sync([this]() {
            auto server = make_shared<IceServerInfo>();
            server->_ufrag = _remote._ufrag = kPeerUfrag;
            server->_pwd = _remote._pwd = kPeerPassword;
            _agent = make_shared<TestIceAgent>(this, IceAgent::Implementation::Full, IceAgent::Role::Controlling,
                                               "localUfrag", "localPassword1234567890", _poller);
            _agent->setIceServer(server);
            auto socket = _agent->createUdpSocket("127.0.0.1", _peer->get_local_port(), "127.0.0.1", 0);
            _pair = make_shared<IceTransport::Pair>(socket, "127.0.0.1", _peer->get_local_port());
        });
    }

    ~TestSession() override {
        _poller->sync([this]() {
            _pair = nullptr;
            _agent = nullptr;
            _peer = nullptr;
        });
        // Socket 的析构会投递到所属 poller，等待其执行完毕
        // Socket is destroyed asynchronously on its poller, wait until that is done
        _poller->sync([]() {});
    }

    // 发送一个请求并等待对端应答，没有收到应答时返回 false
    // Send one request and wait for the answer of the peer, false if there is none
    bool request(ResponseMaker maker, const function<void(TestIceAgent &, const IceTransport::Pair::Ptr &, CandidateTuple &)> &send) {
        _poller->sync([&]() {
            _make_response = std::move(maker);
            send(*_agent, _pair, _remote);
        });
        bool answered = waitUntil([this]() { return _agent_received.load() > _checked; });
        _checked = _agent_received;
        return answered;
    }

    bool hasNominatedPair() {
        bool ret = false;
        _poller->sync([&]() { ret = _agent->hasNominatedPair(); });
        return ret;
    }

    size_t candidates() const { return _candidates; }

    void onIceTransportRecvData(const Buffer::Ptr &buffer, const IceTransport::Pair::Ptr &pair) override {
        ++_agent_received;
        _agent->processSocketData((const uint8_t *)buffer->data(), buffer->size(), pair);
    }
    void onIceTransportGatheringCandidate(const IceTransport::Pair::Ptr &, const CandidateInfo &) override { ++_candidates; }
    void onIceTransportDisconnected() override {}
    void onIceTransportCompleted() override {}

private:
    EventPoller::Ptr _poller;
    Socket::Ptr _peer;
    TestIceAgent::Ptr _agent;
    IceTransport::Pair::Ptr _pair;
    CandidateTuple _remote;
    ResponseMaker _make_response;
    size_t _checked = 0;
    atomic<size_t> _agent_received { 0 };
    atomic<size_t> _candidates { 0 };
};

StunPacket::Ptr makeResponse(const StunPacket::Ptr &request, bool mapped, bool relayed, const string &password = kPeerPassword) {
    auto addr = SockUtil::make_sockaddr("127.0.0.1", 12345);
    auto response = request->createSuccessResponse();
    response->setUfrag(kPeerUfrag);
    response->setPassword(password);
    if (mapped) {
        auto attr = make_shared<StunAttrXorMappedAddress>(response->getTransactionId());
        attr->setAddr(addr);
        response->addAttribute(std::move(attr));
    }
    if (relayed) {
        auto attr = make_shared<StunAttrXorRelayedAddress>(response->getTransactionId());
        attr->setAddr(addr);
        response->addAttribute(std::move(attr));
    }
    return response;
}

void gatherSrflx(TestIceAgent &agent, const IceTransport::Pair::Ptr &pair, CandidateTuple &) { agent.gatheringSrflxCandidate(pair); }
void gatherRelay(TestIceAgent &agent, const IceTransport::Pair::Ptr &pair, CandidateTuple &) { agent.gatheringRelayCandidate(pair); }
void checkPair(TestIceAgent &agent, const IceTransport::Pair::Ptr &pair, CandidateTuple &remote) { agent.connectivityCheck(pair, remote); }
void nominatePair(TestIceAgent &agent, const IceTransport::Pair::Ptr &pair, CandidateTuple &remote) { agent.nominated(pair, remote); }

// 先收到不合格的响应，再在同一个 socket 上用合格的响应完成一次收集
// An unacceptable response first, then one gathering with an acceptable response on the same socket
void testBadResponse(const EventPoller::Ptr &poller, const string &name, const TestSession::ResponseMaker &bad,
                     const function<void(TestIceAgent &, const IceTransport::Pair::Ptr &, CandidateTuple &)> &send) {
    TestSession session(poller);
    expect(session.request(bad, send), name + ": the agent should receive the response");
    expect(!session.hasNominatedPair(), name + ": the pair must not be nominated");
    expect(session.candidates() == 0, name + ": no candidate should be reported");

    auto good = [](const StunPacket::Ptr &request) { return makeResponse(request, true, true); };
    expect(session.request(good, gatherSrflx), name + ": the socket should stay usable");
    expect(waitUntil([&]() { return session.candidates() == 1; }), name + ": a candidate should be reported");
}

// 合格的响应仍需正常处理
// Acceptable responses must still be handled
void testGoodResponse(const EventPoller::Ptr &poller) {
    auto good = [](const StunPacket::Ptr &request) { return makeResponse(request, true, true); };
    for (auto &send : { gatherSrflx, gatherRelay, checkPair }) {
        TestSession session(poller);
        expect(session.request(good, send), "the agent should receive the response");
        expect(waitUntil([&]() { return session.candidates() == 1; }), "a candidate should be reported");
    }
    TestSession session(poller);
    expect(session.request(good, nominatePair), "the agent should receive the response");
    expect(waitUntil([&]() { return session.hasNominatedPair(); }), "the pair should be nominated");
}

} // namespace

int main() {
#if OPENSSL_VERSION_NUMBER >= 0x10100000L && !defined(LIBRESSL_VERSION_NUMBER)
    // Initialize OpenSSL before the poller pool so its threads exit before OpenSSL cleanup.
    if (!OPENSSL_init_crypto(OPENSSL_INIT_LOAD_CONFIG, nullptr)) {
        cerr << "OpenSSL initialization failed" << endl;
        return EXIT_FAILURE;
    }
#endif
    int failed = 0;
    auto run = [&](const function<void()> &test) {
        try {
            test();
        } catch (const exception &ex) {
            cerr << "test_ice_agent_response failed: " << ex.what() << endl;
            ++failed;
        }
    };

    auto poller = EventPollerPool::Instance().getPoller();
    auto no_address = [](const StunPacket::Ptr &request) { return makeResponse(request, false, false); };
    auto no_mapped = [](const StunPacket::Ptr &request) { return makeResponse(request, false, true); };
    auto no_relayed = [](const StunPacket::Ptr &request) { return makeResponse(request, true, false); };
    auto wrong_password = [](const StunPacket::Ptr &request) { return makeResponse(request, true, true, "wrong"); };
    auto no_fingerprint = [](const StunPacket::Ptr &request) {
        auto response = makeResponse(request, true, true);
        response->setNeedFingerprint(false);
        return response;
    };

    run([&]() { testGoodResponse(poller); });
    run([&]() { testBadResponse(poller, "gathering without mapped address", no_address, gatherSrflx); });
    run([&]() { testBadResponse(poller, "check without mapped address", no_address, checkPair); });
    run([&]() { testBadResponse(poller, "nomination without mapped address", no_address, nominatePair); });
    run([&]() { testBadResponse(poller, "allocate without mapped address", no_mapped, gatherRelay); });
    run([&]() { testBadResponse(poller, "allocate without relayed address", no_relayed, gatherRelay); });
    run([&]() { testBadResponse(poller, "wrong message integrity", wrong_password, checkPair); });
    run([&]() { testBadResponse(poller, "missing fingerprint", no_fingerprint, checkPair); });

    if (failed) {
        return EXIT_FAILURE;
    }
    cout << "test_ice_agent_response passed" << endl;
    return 0;
}
