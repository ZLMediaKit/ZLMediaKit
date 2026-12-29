/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

// IceAgent 收到不合格响应时的回归用例：只丢弃该响应，会话使用的 socket 必须保持可用，对应的请求仍能接受之后合格的响应
// Regression tests for unacceptable responses received by IceAgent: only the response is dropped, the socket used by the session
// must stay usable, and the corresponding request can still accept an acceptable response received later

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <functional>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "Network/Socket.h"
#include "Poller/EventPoller.h"
#include "../webrtc/IceTransport.hpp"

using namespace std;
using namespace toolkit;
using namespace RTC;

namespace {

const string kPeerUfrag = "peerUfrag";
const string kPeerPassword = "peerPassword1234567890";
constexpr uint16_t kMappedPort = 12345;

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
    using IceAgent::sendRequest;

    bool hasNominatedPair() const { return _nominated_pair != nullptr; }
};

// 除原子变量外，成员只在 poller 线程访问
// Except the atomics, members are only accessed on the poller thread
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
            for (auto &make_response : _make_responses) {
                auto response = make_response(request);
                response->serialize();
                _peer->send(response, addr, addr_len);
            }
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

    // 发送一个请求，对端依次回复多个应答；等待全部应答处理完毕，没有收齐时返回 false
    // Send one request which is answered several times by the peer, and wait until all the answers are handled, false if some are missing
    bool request(vector<ResponseMaker> makers, const function<void(TestIceAgent &, const IceTransport::Pair::Ptr &, CandidateTuple &)> &send) {
        auto expected = _agent_received + makers.size();
        _poller->sync([&]() {
            _make_responses = std::move(makers);
            send(*_agent, _pair, _remote);
        });
        bool answered = waitUntil([&]() { return _agent_received >= expected; });
        _poller->sync([]() {});
        return answered;
    }

    bool hasNominatedPair() {
        bool ret = false;
        _poller->sync([&]() { ret = _agent->hasNominatedPair(); });
        return ret;
    }

    size_t candidates() const { return _candidates; }
    uint16_t candidatePort() const { return _candidate_port; }

    void onIceTransportRecvData(const Buffer::Ptr &buffer, const IceTransport::Pair::Ptr &pair) override {
        ++_agent_received;
        _agent->processSocketData((const uint8_t *)buffer->data(), buffer->size(), pair);
    }
    void onIceTransportGatheringCandidate(const IceTransport::Pair::Ptr &, const CandidateInfo &candidate) override {
        _candidate_port = candidate._addr._port;
        ++_candidates;
    }
    void onIceTransportDisconnected() override {}
    void onIceTransportCompleted() override {}

private:
    EventPoller::Ptr _poller;
    Socket::Ptr _peer;
    TestIceAgent::Ptr _agent;
    IceTransport::Pair::Ptr _pair;
    CandidateTuple _remote;
    vector<ResponseMaker> _make_responses;
    atomic<size_t> _agent_received { 0 };
    atomic<size_t> _candidates { 0 };
    atomic<uint16_t> _candidate_port { 0 };
};

StunPacket::Ptr makeResponse(const StunPacket::Ptr &request, bool mapped, bool relayed, const string &password = kPeerPassword,
                             uint16_t port = kMappedPort) {
    auto addr = SockUtil::make_sockaddr("127.0.0.1", port);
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
    expect(session.request({ bad }, send), name + ": the agent should receive the response");
    expect(!session.hasNominatedPair(), name + ": the pair must not be nominated");
    expect(session.candidates() == 0, name + ": no candidate should be reported");

    auto good = [](const StunPacket::Ptr &request) { return makeResponse(request, true, true); };
    expect(session.request({ good }, gatherSrflx), name + ": the socket should stay usable");
    expect(waitUntil([&]() { return session.candidates() == 1; }), name + ": a candidate should be reported");
}

// 同一个请求先后收到不合格与合格的响应，不合格的当作没有收到，合格的仍需处理
// One request gets an unacceptable response and then an acceptable one. The former is treated as if it was never received, and the
// latter must still be handled
void testDiscardResponse(const EventPoller::Ptr &poller, const string &name, const TestSession::ResponseMaker &bad) {
    auto good = [](const StunPacket::Ptr &request) { return makeResponse(request, true, true); };
    TestSession session(poller);
    expect(session.request({ bad, good }, checkPair), name + ": the agent should receive the responses");
    expect(session.candidates() == 1, name + ": only one response should be handled");
    expect(session.candidatePort() == kMappedPort, name + ": the acceptable response should be handled");
}

// 请求没有携带FINGERPRINT和MESSAGE-INTEGRITY，响应也可以不携带
// If the request has neither FINGERPRINT nor MESSAGE-INTEGRITY, the response may not have them either
void testPlainResponse(const EventPoller::Ptr &poller) {
    auto plain = [](const StunPacket::Ptr &request) {
        auto response = makeResponse(request, true, false);
        response->setNeedFingerprint(false);
        response->setNeedMessageIntegrity(false);
        return response;
    };
    TestSession session(poller);
    expect(session.request({ plain }, gatherSrflx), "plain response: the agent should receive the response");
    expect(session.candidates() == 1, "plain response: a candidate should be reported");
}

// 合格的错误响应使请求失败，之后的响应不再处理
// An acceptable error response fails the request, and the responses received later are not handled
void testErrorResponse(const EventPoller::Ptr &poller) {
    auto error = [](const StunPacket::Ptr &request) { return request->createErrorResponse(StunAttrErrorCode::Code::BadRequest); };
    auto good = [](const StunPacket::Ptr &request) { return makeResponse(request, true, true); };
    auto handled = make_shared<atomic<size_t>>(0);
    auto send = [handled](TestIceAgent &agent, const IceTransport::Pair::Ptr &pair, CandidateTuple &) {
        auto request = make_shared<BindingPacket>();
        request->setNeedFingerprint(false);
        request->setNeedMessageIntegrity(false);
        request->setPeerUfrag(kPeerUfrag);
        request->setPeerPassword(kPeerPassword);
        agent.sendRequest(request, pair, [handled](const StunPacket::Ptr &, const IceTransport::Pair::Ptr &) { ++*handled; });
    };
    TestSession session(poller);
    expect(session.request({ error, good }, send), "error response: the agent should receive the responses");
    expect(*handled == 0, "error response: the request should have failed");
    expect(session.request({ good }, send), "error response: the agent should receive the response");
    expect(*handled == 1, "error response: an acceptable response should be handled");
}

StunPacket::Ptr makeError(const StunPacket::Ptr &request, StunAttrErrorCode::Code code, bool has_nonce, bool has_realm) {
    auto response = request->createErrorResponse(code);
    if (has_nonce) {
        auto nonce = make_shared<StunAttrNonce>();
        nonce->setNonce("nonce");
        response->addAttribute(std::move(nonce));
    }
    if (has_realm) {
        auto realm = make_shared<StunAttrRealm>();
        realm->setRealm("realm");
        response->addAttribute(std::move(realm));
    }
    return response;
}

// 服务器回复401要求认证时，应携带长期凭证重新请求
// If the server asks for the credential with a 401 response, the request should be sent again with the long-term credential
void testCredential(const EventPoller::Ptr &poller) {
    auto server = [](const StunPacket::Ptr &request) -> StunPacket::Ptr {
        if (request->checkAuthentication(kPeerUfrag, kPeerPassword) == StunPacket::Authentication::OK) {
            return makeResponse(request, true, true);
        }
        return makeError(request, StunAttrErrorCode::Code::Unauthorized, true, true);
    };
    TestSession session(poller);
    expect(session.request({ server }, gatherRelay), "credential: the agent should receive the response");
    expect(waitUntil([&]() { return session.candidates() == 1; }), "credential: a candidate should be reported");
}

// 合格的响应仍需正常处理
// Acceptable responses must still be handled
void testGoodResponse(const EventPoller::Ptr &poller) {
    auto good = [](const StunPacket::Ptr &request) { return makeResponse(request, true, true); };
    for (auto &send : { gatherSrflx, gatherRelay, checkPair }) {
        TestSession session(poller);
        expect(session.request({ good }, send), "the agent should receive the response");
        expect(waitUntil([&]() { return session.candidates() == 1; }), "a candidate should be reported");
    }
    TestSession session(poller);
    expect(session.request({ good }, nominatePair), "the agent should receive the response");
    expect(waitUntil([&]() { return session.hasNominatedPair(); }), "the pair should be nominated");
}

} // namespace

int main() {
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
    // 与合格的响应使用不同的地址，以便区分是哪个响应被处理
    // The address is different from that of an acceptable response, to tell which one is handled
    auto wrong_password = [](const StunPacket::Ptr &request) { return makeResponse(request, true, true, "wrong", kMappedPort + 1); };
    auto no_integrity = [](const StunPacket::Ptr &request) {
        auto response = makeResponse(request, true, true, kPeerPassword, kMappedPort + 1);
        response->setNeedMessageIntegrity(false);
        return response;
    };
    auto no_fingerprint = [](const StunPacket::Ptr &request) {
        auto response = makeResponse(request, true, true, kPeerPassword, kMappedPort + 1);
        response->setNeedFingerprint(false);
        return response;
    };
    // 错误响应不携带MESSAGE-INTEGRITY和FINGERPRINT
    // An error response carries neither MESSAGE-INTEGRITY nor FINGERPRINT
    auto unauthorized = [](const StunPacket::Ptr &request) { return makeError(request, StunAttrErrorCode::Code::Unauthorized, false, false); };
    auto only_nonce = [](const StunPacket::Ptr &request) { return makeError(request, StunAttrErrorCode::Code::Unauthorized, true, false); };
    auto only_realm = [](const StunPacket::Ptr &request) { return makeError(request, StunAttrErrorCode::Code::Unauthorized, false, true); };
    auto stale_nonce = [](const StunPacket::Ptr &request) { return makeError(request, StunAttrErrorCode::Code::StaleNonce, true, true); };
    auto role_conflict = [](const StunPacket::Ptr &request) { return request->createErrorResponse(StunAttrErrorCode::Code::RoleConflict); };

    run([&]() { testGoodResponse(poller); });
    run([&]() { testBadResponse(poller, "gathering without mapped address", no_address, gatherSrflx); });
    run([&]() { testBadResponse(poller, "check without mapped address", no_address, checkPair); });
    run([&]() { testBadResponse(poller, "nomination without mapped address", no_address, nominatePair); });
    run([&]() { testBadResponse(poller, "allocate without mapped address", no_mapped, gatherRelay); });
    run([&]() { testBadResponse(poller, "allocate without relayed address", no_relayed, gatherRelay); });
    run([&]() { testBadResponse(poller, "wrong message integrity", wrong_password, checkPair); });
    run([&]() { testBadResponse(poller, "missing message integrity", no_integrity, checkPair); });
    run([&]() { testBadResponse(poller, "missing fingerprint", no_fingerprint, checkPair); });
    run([&]() { testDiscardResponse(poller, "discard wrong message integrity", wrong_password); });
    run([&]() { testDiscardResponse(poller, "discard missing message integrity", no_integrity); });
    run([&]() { testDiscardResponse(poller, "discard missing fingerprint", no_fingerprint); });
    run([&]() { testDiscardResponse(poller, "discard unauthorized error", unauthorized); });
    run([&]() { testDiscardResponse(poller, "discard unauthorized error without realm", only_nonce); });
    run([&]() { testDiscardResponse(poller, "discard unauthorized error without nonce", only_realm); });
    run([&]() { testDiscardResponse(poller, "discard stale nonce error", stale_nonce); });
    run([&]() { testDiscardResponse(poller, "discard role conflict error", role_conflict); });
    run([&]() { testPlainResponse(poller); });
    run([&]() { testErrorResponse(poller); });
    run([&]() { testCredential(poller); });

    if (failed) {
        return EXIT_FAILURE;
    }
    cout << "test_ice_agent_response passed" << endl;
    return 0;
}
