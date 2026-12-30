/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <exception>
#include <iostream>
#include <memory>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "Common/config.h"
#include "Poller/EventPoller.h"
#include "Util/logger.h"
#include "../webrtc/logger.h"
#include "../webrtc/DtlsTransport.hpp"
#include "../webrtc/SrtpSession.hpp"
#include "../webrtc/SctpAssociation.hpp"
#include "../webrtc/WebRtcTransport.h"

using namespace std;
using namespace toolkit;
using namespace mediakit;

namespace {

const string kValidSha256FpA =
    "00:11:22:33:44:55:66:77:88:99:AA:BB:CC:DD:EE:FF:"
    "00:11:22:33:44:55:66:77:88:99:AA:BB:CC:DD:EE:FF";

const string kValidSha256FpALower =
    "00:11:22:33:44:55:66:77:88:99:aa:bb:cc:dd:ee:ff:"
    "00:11:22:33:44:55:66:77:88:99:aa:bb:cc:dd:ee:ff";

const string kValidSha256FpB =
    "FF:EE:DD:CC:BB:AA:99:88:77:66:55:44:33:22:11:00:"
    "FF:EE:DD:CC:BB:AA:99:88:77:66:55:44:33:22:11:00";

const string kValidSha1Fp =
    "00:11:22:33:44:55:66:77:88:99:AA:BB:CC:DD:EE:FF:00:11:22:33";

void expect(bool cond, const string &msg) {
    if (!cond) {
        throw runtime_error(msg);
    }
}

template <typename Fn>
void runOnPoller(const EventPoller::Ptr &poller, Fn fn) {
    std::exception_ptr eptr;
    poller->sync([&]() {
        try {
            fn();
        } catch (...) {
            eptr = std::current_exception();
        }
    });
    if (eptr) {
        std::rethrow_exception(eptr);
    }
}

template <typename Fn>
void expectThrows(Fn fn, const string &msg, const string &expected_substr = "") {
    bool threw = false;
    string actual;
    try {
        fn();
    } catch (const exception &ex) {
        threw = true;
        actual = ex.what();
    }
    expect(threw, msg + " (did not throw)");
    if (!expected_substr.empty()) {
        expect(actual.find(expected_substr) != string::npos,
               msg + " (unexpected exception message: " + actual + ")");
    }
}

class MemoryDtlsListener : public RTC::DtlsTransport::Listener {
public:
    struct QueuedPacket {
        bool to_server;
        vector<uint8_t> bytes;
    };

    MemoryDtlsListener(bool is_client_side, deque<QueuedPacket> &queue)
        : _is_client_side(is_client_side)
        , _queue(queue) {}

    void OnDtlsTransportConnecting(const RTC::DtlsTransport *) override {
        ++connecting_count;
    }

    void OnDtlsTransportConnected(
        const RTC::DtlsTransport *,
        RTC::SrtpSession::CryptoSuite suite,
        uint8_t *local_key,
        size_t local_key_len,
        uint8_t *remote_key,
        size_t remote_key_len,
        string &remote_cert) override {
        ++connected_count;
        if (throw_on_connected) {
            throw runtime_error("injected OnDtlsTransportConnected failure");
        }
        crypto_suite = suite;
        srtp_local_key.assign(local_key, local_key + local_key_len);
        srtp_remote_key.assign(remote_key, remote_key + remote_key_len);
        peer_cert = remote_cert;
    }

    void OnDtlsTransportFailed(const RTC::DtlsTransport *) override {
        ++failed_count;
    }

    void OnDtlsTransportClosed(const RTC::DtlsTransport *) override {
        ++closed_count;
    }

    void OnDtlsTransportSendData(const RTC::DtlsTransport *, const uint8_t *data, size_t len) override {
        QueuedPacket pkt;
        pkt.to_server = _is_client_side;
        pkt.bytes.assign(data, data + len);
        _queue.push_back(std::move(pkt));
    }

    void OnDtlsTransportApplicationDataReceived(const RTC::DtlsTransport *, const uint8_t *data, size_t len) override {
        ++app_data_count;
        received_app_data.emplace_back(reinterpret_cast<const char *>(data), len);
    }

    int connecting_count = 0;
    int connected_count = 0;
    int failed_count = 0;
    int closed_count = 0;
    int app_data_count = 0;
    bool throw_on_connected = false;
    RTC::SrtpSession::CryptoSuite crypto_suite = RTC::SrtpSession::CryptoSuite::NONE;
    vector<uint8_t> srtp_local_key;
    vector<uint8_t> srtp_remote_key;
    string peer_cert;
    vector<string> received_app_data;

private:
    bool _is_client_side;
    deque<QueuedPacket> &_queue;
};

void pumpDtlsQueue(
    deque<MemoryDtlsListener::QueuedPacket> &queue,
    const RTC::DtlsTransport::Ptr &client,
    const RTC::DtlsTransport::Ptr &server) {
    size_t steps = 0;
    while (!queue.empty()) {
        expect(++steps <= 256, "DTLS in-memory packet pump exceeded step bound");
        MemoryDtlsListener::QueuedPacket pkt = std::move(queue.front());
        queue.pop_front();
        if (pkt.to_server) {
            server->ProcessDtlsData(pkt.bytes.data(), pkt.bytes.size());
        } else {
            client->ProcessDtlsData(pkt.bytes.data(), pkt.bytes.size());
        }
    }
}

RTC::DtlsTransport::Fingerprint getLocalSha256Fingerprint(const RTC::DtlsTransport::Ptr &dtls) {
    const auto &fps = dtls->GetLocalFingerprints();
    for (size_t i = 0; i < fps.size(); ++i) {
        if (fps[i].algorithm == RTC::DtlsTransport::FingerprintAlgorithm::SHA256) {
            return fps[i];
        }
    }
    throw runtime_error("local SHA-256 DTLS fingerprint not found");
}

#ifdef ENABLE_SCTP
class DummySctpListener : public RTC::SctpAssociation::Listener {
public:
    void OnSctpAssociationConnecting(RTC::SctpAssociation *) override {}
    void OnSctpAssociationConnected(RTC::SctpAssociation *) override {}
    void OnSctpAssociationFailed(RTC::SctpAssociation *) override {}
    void OnSctpAssociationClosed(RTC::SctpAssociation *) override {}
    void OnSctpAssociationSendData(RTC::SctpAssociation *, const uint8_t *, size_t) override {}
    void OnSctpAssociationMessageReceived(
        RTC::SctpAssociation *, uint16_t, uint32_t, const uint8_t *, size_t) override {}
};
#endif

class TestWebRtcTransport : public WebRtcTransportImp {
public:
    using Ptr = shared_ptr<TestWebRtcTransport>;

    static Ptr create(const EventPoller::Ptr &poller, WebRtcTransport::Role role) {
        Ptr ret(new TestWebRtcTransport(poller), [](TestWebRtcTransport *ptr) {
            ptr->onDestory();
            delete ptr;
        });
        ret->setRole(role);
        ret->onCreate();
        return ret;
    }

    using WebRtcTransportImp::OnDtlsTransportConnected;
    using WebRtcTransportImp::OnDtlsTransportApplicationDataReceived;
    using WebRtcTransportImp::onIceTransportCompleted;
    using WebRtcTransportImp::onStartWebRTC;
    using WebRtcTransportImp::onShutdown;
    using WebRtcTransportImp::getDtlsState;
    using WebRtcTransportImp::getDtlsLocalRole;
    using WebRtcTransportImp::hasSctp;
    using WebRtcTransportImp::hasSrtpSend;
    using WebRtcTransportImp::hasSrtpRecv;
    using WebRtcTransportImp::isShutdown;
    using WebRtcTransportImp::getAliveElapsedTime;
    using WebRtcTransportImp::hasRecvTrackForMid;
    using WebRtcTransportImp::sendTrackCount;

    const RtcSession::Ptr &offerSdp() const { return _offer_sdp; }

    bool capture_outgoing = false;
    deque<vector<uint8_t>> outgoing_packets;

protected:
    explicit TestWebRtcTransport(const EventPoller::Ptr &poller)
        : WebRtcTransportImp(poller) {}

    void onSendSockData(Buffer::Ptr buf, bool, const IceTransport::Pair::Ptr &) override {
        if (capture_outgoing && buf && buf->size() > 0) {
            const uint8_t *raw = reinterpret_cast<const uint8_t *>(buf->data());
            outgoing_packets.emplace_back(raw, raw + buf->size());
        }
    }
};

RTC::DtlsTransport::Fingerprint extractFirstActiveFingerprintFromSdp(const string &sdp_str) {
    RtcSession session;
    session.loadFrom(sdp_str);
    for (size_t i = 0; i < session.media.size(); ++i) {
        if (session.media[i].isActive() && !session.media[i].fingerprint.empty()) {
            RTC::DtlsTransport::Fingerprint fp;
            fp.algorithm = RTC::DtlsTransport::GetFingerprintAlgorithm(session.media[i].fingerprint.algorithm);
            fp.value = session.media[i].fingerprint.hash;
            return fp;
        }
    }
    throw runtime_error("active DTLS fingerprint not found in SDP");
}

void pumpTransportAndPeerDtls(
    deque<MemoryDtlsListener::QueuedPacket> &peer_to_transport,
    const TestWebRtcTransport::Ptr &transport,
    const RTC::DtlsTransport::Ptr &peer_dtls) {
    size_t steps = 0;
    while (!peer_to_transport.empty() || !transport->outgoing_packets.empty()) {
        expect(++steps <= 256, "transport/peer DTLS packet pump exceeded step bound");
        while (!peer_to_transport.empty()) {
            MemoryDtlsListener::QueuedPacket pkt = std::move(peer_to_transport.front());
            peer_to_transport.pop_front();
            transport->inputSockData(
                reinterpret_cast<const char *>(pkt.bytes.data()),
                static_cast<int>(pkt.bytes.size()),
                IceTransport::Pair::Ptr());
        }
        while (!transport->outgoing_packets.empty()) {
            vector<uint8_t> pkt = std::move(transport->outgoing_packets.front());
            transport->outgoing_packets.pop_front();
            peer_dtls->ProcessDtlsData(pkt.data(), pkt.size());
        }
    }
}

#ifdef ENABLE_SCTP
struct ScopedTimeoutConfig {
    explicit ScopedTimeoutConfig(float new_timeout_sec)
        : _old_value(mINI::Instance()[Rtc::kTimeOutSec]) {
        mINI::Instance()[Rtc::kTimeOutSec] = new_timeout_sec;
        NoticeCenter::Instance().emitEvent(Broadcast::kBroadcastReloadConfig);
    }
    ~ScopedTimeoutConfig() {
        mINI::Instance()[Rtc::kTimeOutSec] = _old_value;
        NoticeCenter::Instance().emitEvent(Broadcast::kBroadcastReloadConfig);
    }
    string _old_value;
};
#endif

void destroyTransportOnPoller(const EventPoller::Ptr &poller, TestWebRtcTransport::Ptr &transport) {
    weak_ptr<TestWebRtcTransport> weak_transport = transport;
    runOnPoller(poller, [&]() {
        if (transport) {
            transport->onShutdown(SockException(Err_shutdown, "test cleanup"));
            transport.reset();
        }
    });
    runOnPoller(poller, []() {});
    expect(weak_transport.expired(), "TestWebRtcTransport must be fully released after shutdown");
}

string makeVideoSdp(const string &fingerprint_line, const string &setup_role) {
    string sdp =
        "v=0\r\n"
        "o=- 100 2 IN IP4 127.0.0.1\r\n"
        "s=-\r\n"
        "t=0 0\r\n"
        "a=group:BUNDLE 0\r\n"
        "a=msid-semantic: WMS\r\n"
        "m=video 9 UDP/TLS/RTP/SAVPF 96\r\n"
        "c=IN IP4 0.0.0.0\r\n"
        "a=ice-ufrag:remoteUfrag\r\n"
        "a=ice-pwd:remotePassword1234567890\r\n";
    if (!fingerprint_line.empty()) {
        sdp += fingerprint_line + "\r\n";
    }
    sdp +=
        "a=setup:" + setup_role + "\r\n"
        "a=mid:0\r\n"
        "a=sendrecv\r\n"
        "a=rtcp-mux\r\n"
        "a=rtpmap:96 H264/90000\r\n"
        "a=fmtp:96 level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=42e01f\r\n"
        "a=ssrc:12345678 cname:test-cname\r\n";
    return sdp;
}

void testMsAssertThrows() {
    auto poller = EventPollerPool::Instance().getPoller();

    // True condition must be a no-op.
    MS_ASSERT(true, "MS_ASSERT(true) must not throw");

    // False condition must throw std::runtime_error("MS_ASSERT").
    expectThrows(
        []() { MS_ASSERT(false, "expected MS_ASSERT failure %d", 1); },
        "MS_ASSERT(false) must throw",
        "MS_ASSERT");

    // DtlsTransport::Run with invalid role must trigger MS_ASSERT.
    runOnPoller(poller, [&]() {
        deque<MemoryDtlsListener::QueuedPacket> queue;
        MemoryDtlsListener listener(true, queue);
        auto dtls = make_shared<RTC::DtlsTransport>(poller, &listener);
        expectThrows(
            [&]() { dtls->Run(RTC::DtlsTransport::Role::NONE); },
            "DtlsTransport::Run(Role::NONE) must throw MS_ASSERT",
            "MS_ASSERT");
        expectThrows(
            [&]() { dtls->Run(RTC::DtlsTransport::Role::AUTO); },
            "DtlsTransport::Run(Role::AUTO) must throw MS_ASSERT",
            "MS_ASSERT");
    });

    // SrtpSession constructor with mismatched key length must trigger MS_ASSERT cleanly without leaks.
    uint8_t short_key[16];
    memset(short_key, 0xAB, sizeof(short_key));
    expectThrows(
        [&]() {
            RTC::SrtpSession bad_srtp(
                RTC::SrtpSession::Type::INBOUND,
                RTC::SrtpSession::CryptoSuite::AES_CM_128_HMAC_SHA1_80,
                short_key,
                sizeof(short_key));
        },
        "SrtpSession with mismatched keyLen must throw MS_ASSERT",
        "MS_ASSERT");

#ifdef ENABLE_SCTP
    DummySctpListener sctp_listener;
    RTC::SctpAssociation sctp(&sctp_listener, 16, 16, 1024, true);
    RTC::SctpStreamParameters params;
    params.streamId = 0;
    vector<uint8_t> oversized(1025, 0x41);
    expectThrows(
        [&]() { sctp.SendSctpMessage(params, 51, oversized.data(), oversized.size()); },
        "SctpAssociation::SendSctpMessage exceeding maxSctpMessageSize must throw MS_ASSERT",
        "MS_ASSERT");
#endif
}

void testFingerprintValidation() {
    auto poller = EventPollerPool::Instance().getPoller();

    expect(RTC::DtlsTransport::GetFingerprintAlgorithm("sha-256")
               == RTC::DtlsTransport::FingerprintAlgorithm::SHA256,
           "lowercase sha-256 should resolve");
    expect(RTC::DtlsTransport::GetFingerprintAlgorithm("SHA-256")
               == RTC::DtlsTransport::FingerprintAlgorithm::SHA256,
           "uppercase SHA-256 should resolve");
    expect(RTC::DtlsTransport::GetFingerprintAlgorithm("")
               == RTC::DtlsTransport::FingerprintAlgorithm::NONE,
           "empty algorithm must map to NONE");
    expect(RTC::DtlsTransport::GetFingerprintAlgorithm("none")
               == RTC::DtlsTransport::FingerprintAlgorithm::NONE,
           "none algorithm must map to NONE");
    expect(RTC::DtlsTransport::GetFingerprintAlgorithm("md5")
               == RTC::DtlsTransport::FingerprintAlgorithm::NONE,
           "unsupported md5 algorithm must map to NONE");

    runOnPoller(poller, [&]() {
        deque<MemoryDtlsListener::QueuedPacket> queue;
        MemoryDtlsListener listener(true, queue);
        auto dtls = make_shared<RTC::DtlsTransport>(poller, &listener);

        RTC::DtlsTransport::Fingerprint fp_none;
        fp_none.algorithm = RTC::DtlsTransport::FingerprintAlgorithm::NONE;
        fp_none.value = kValidSha256FpA;
        expect(!RTC::DtlsTransport::IsValidFingerprint(fp_none), "NONE algorithm must be invalid");
        expect(!dtls->SetRemoteFingerprint(fp_none), "SetRemoteFingerprint must reject NONE algorithm");

        RTC::DtlsTransport::Fingerprint fp_empty;
        fp_empty.algorithm = RTC::DtlsTransport::FingerprintAlgorithm::SHA256;
        fp_empty.value = "";
        expect(!dtls->SetRemoteFingerprint(fp_empty), "SetRemoteFingerprint must reject empty hash");

        RTC::DtlsTransport::Fingerprint fp_short;
        fp_short.algorithm = RTC::DtlsTransport::FingerprintAlgorithm::SHA256;
        fp_short.value = "00:11:22:33";
        expect(!dtls->SetRemoteFingerprint(fp_short), "SetRemoteFingerprint must reject truncated hash");

        RTC::DtlsTransport::Fingerprint fp_wrong_len;
        fp_wrong_len.algorithm = RTC::DtlsTransport::FingerprintAlgorithm::SHA256;
        fp_wrong_len.value = kValidSha1Fp;
        expect(!dtls->SetRemoteFingerprint(fp_wrong_len),
               "SetRemoteFingerprint must reject SHA-1 length under SHA-256");

        RTC::DtlsTransport::Fingerprint fp_non_hex;
        fp_non_hex.algorithm = RTC::DtlsTransport::FingerprintAlgorithm::SHA256;
        fp_non_hex.value = kValidSha256FpA;
        fp_non_hex.value[0] = 'G';
        expect(!dtls->SetRemoteFingerprint(fp_non_hex), "SetRemoteFingerprint must reject non-hex characters");

        RTC::DtlsTransport::Fingerprint fp_bad_sep;
        fp_bad_sep.algorithm = RTC::DtlsTransport::FingerprintAlgorithm::SHA256;
        fp_bad_sep.value = kValidSha256FpA;
        fp_bad_sep.value[2] = '-';
        expect(!dtls->SetRemoteFingerprint(fp_bad_sep), "SetRemoteFingerprint must reject wrong delimiter");

        RTC::DtlsTransport::Fingerprint fp_ok_lower;
        fp_ok_lower.algorithm = RTC::DtlsTransport::FingerprintAlgorithm::SHA256;
        fp_ok_lower.value = kValidSha256FpALower;
        expect(dtls->SetRemoteFingerprint(fp_ok_lower), "SetRemoteFingerprint should accept valid lowercase SHA-256");

        RTC::DtlsTransport::Fingerprint fp_sha1;
        fp_sha1.algorithm = RTC::DtlsTransport::FingerprintAlgorithm::SHA1;
        fp_sha1.value = kValidSha1Fp;
        expect(dtls->SetRemoteFingerprint(fp_sha1), "SetRemoteFingerprint should accept valid SHA-1");
    });
}

void testSdpFingerprintRejectionAndAcceptance() {
    auto poller = EventPollerPool::Instance().getPoller();

    // 1. Peer mode (getAnswerSdp) rejecting missing/invalid/conflicting fingerprints.
    {
        auto peer = TestWebRtcTransport::create(poller, WebRtcTransport::Role::PEER);
        expectThrows(
            [&]() { peer->getAnswerSdp(makeVideoSdp("", "actpass")); },
            "getAnswerSdp must reject offer omitting a=fingerprint:");
        expect(peer->offerSdp() == nullptr, "failed getAnswerSdp must not leave _offer_sdp populated");
        expect(peer->answerSdp() == nullptr, "failed getAnswerSdp must not leave _answer_sdp populated");
        runOnPoller(poller, [&]() { peer->onIceTransportCompleted(); });
        expect(peer->getDtlsState() == RTC::DtlsTransport::DtlsState::NEW,
               "onIceTransportCompleted after failed getAnswerSdp must not start DTLS");
        expect(peer->getDtlsLocalRole() == RTC::DtlsTransport::Role::NONE,
               "onIceTransportCompleted after failed getAnswerSdp must keep DTLS role NONE");
        destroyTransportOnPoller(poller, peer);
    }
    {
        auto peer = TestWebRtcTransport::create(poller, WebRtcTransport::Role::PEER);
        expectThrows(
            [&]() { peer->getAnswerSdp(makeVideoSdp("a=fingerprint:none " + kValidSha256FpA, "actpass")); },
            "getAnswerSdp must reject offer with fingerprint algorithm none");
        destroyTransportOnPoller(poller, peer);
    }
    {
        auto peer = TestWebRtcTransport::create(poller, WebRtcTransport::Role::PEER);
        expectThrows(
            [&]() { peer->getAnswerSdp(makeVideoSdp("a=fingerprint:sha-256 deadbeef", "actpass")); },
            "getAnswerSdp must reject offer with malformed sha-256 hash");
        destroyTransportOnPoller(poller, peer);
    }
    {
        // Conflicting fingerprints across two active bundled media sections must be rejected.
        string conflicting_offer =
            "v=0\r\n"
            "o=- 100 2 IN IP4 127.0.0.1\r\n"
            "s=-\r\n"
            "t=0 0\r\n"
            "a=group:BUNDLE 0 1\r\n"
            "a=msid-semantic: WMS\r\n"
            "m=video 9 UDP/TLS/RTP/SAVPF 96\r\n"
            "c=IN IP4 0.0.0.0\r\n"
            "a=ice-ufrag:remoteUfrag\r\n"
            "a=ice-pwd:remotePassword1234567890\r\n"
            "a=fingerprint:sha-256 " + kValidSha256FpA + "\r\n"
            "a=setup:actpass\r\n"
            "a=mid:0\r\n"
            "a=sendrecv\r\n"
            "a=rtcp-mux\r\n"
            "a=rtpmap:96 H264/90000\r\n"
            "a=ssrc:111111 cname:c1\r\n"
            "m=audio 9 UDP/TLS/RTP/SAVPF 111\r\n"
            "c=IN IP4 0.0.0.0\r\n"
            "a=ice-ufrag:remoteUfrag\r\n"
            "a=ice-pwd:remotePassword1234567890\r\n"
            "a=fingerprint:sha-256 " + kValidSha256FpB + "\r\n"
            "a=setup:actpass\r\n"
            "a=mid:1\r\n"
            "a=sendrecv\r\n"
            "a=rtcp-mux\r\n"
            "a=rtpmap:111 opus/48000/2\r\n"
            "a=ssrc:222222 cname:c2\r\n";
        auto peer = TestWebRtcTransport::create(poller, WebRtcTransport::Role::PEER);
        expectThrows(
            [&]() { peer->getAnswerSdp(conflicting_offer); },
            "getAnswerSdp must reject conflicting fingerprints across bundled m-lines");
        destroyTransportOnPoller(poller, peer);
    }
    {
        auto peer = TestWebRtcTransport::create(poller, WebRtcTransport::Role::PEER);
        string answer = peer->getAnswerSdp(makeVideoSdp("a=fingerprint:SHA-256 " + kValidSha256FpALower, "actpass"));
        expect(answer.find("a=fingerprint:") != string::npos, "valid offer must produce answer SDP");
        destroyTransportOnPoller(poller, peer);
    }
    {
        // Multi-m-line offer where m=0 is rejected (port 0, omitting a=fingerprint: and a=setup:)
        // and m=1 is active with a=setup:passive -> answer must succeed and PEER must run DTLS CLIENT.
        string rejected_first_offer =
            "v=0\r\n"
            "o=- 100 2 IN IP4 127.0.0.1\r\n"
            "s=-\r\n"
            "t=0 0\r\n"
            "a=group:BUNDLE 1\r\n"
            "a=msid-semantic: WMS\r\n"
            "m=video 0 UDP/TLS/RTP/SAVPF 96\r\n"
            "c=IN IP4 0.0.0.0\r\n"
            "a=ice-ufrag:remoteUfrag\r\n"
            "a=ice-pwd:remotePassword1234567890\r\n"
            "a=mid:0\r\n"
            "a=inactive\r\n"
            "a=rtcp-mux\r\n"
            "a=rtpmap:96 H264/90000\r\n"
            "m=audio 9 UDP/TLS/RTP/SAVPF 111\r\n"
            "c=IN IP4 0.0.0.0\r\n"
            "a=ice-ufrag:remoteUfrag\r\n"
            "a=ice-pwd:remotePassword1234567890\r\n"
            "a=fingerprint:sha-256 " + kValidSha256FpA + "\r\n"
            "a=setup:passive\r\n"
            "a=mid:1\r\n"
            "a=sendrecv\r\n"
            "a=rtcp-mux\r\n"
            "a=rtpmap:111 opus/48000/2\r\n"
            "a=ssrc:222222 cname:c2\r\n";
        auto peer = TestWebRtcTransport::create(poller, WebRtcTransport::Role::PEER);
        string answer = peer->getAnswerSdp(rejected_first_offer);
        expect(answer.find("a=fingerprint:sha-256 ") != string::npos,
               "getAnswerSdp with rejected m=0 omitting fingerprint/setup must use active m=1 algorithm");
        expect(peer->answerSdp() != nullptr && peer->answerSdp()->media.size() == 2,
               "answer SDP must preserve both media sections");
        expect(peer->answerSdp()->media[0].port == 0 && peer->answerSdp()->media[0].role == DtlsRole::passive,
               "rejected m=0 must keep port=0 and default DtlsRole::passive");
        expect(peer->answerSdp()->media[1].port != 0 && peer->answerSdp()->media[1].role == DtlsRole::active,
               "active m=1 matched from offer setup:passive must have DtlsRole::active");
        runOnPoller(poller, [&]() { peer->onIceTransportCompleted(); });
        expect(peer->getDtlsState() == RTC::DtlsTransport::DtlsState::CONNECTING,
               "PEER onIceTransportCompleted with active m=1 must start DTLS");
        expect(peer->getDtlsLocalRole() == RTC::DtlsTransport::Role::CLIENT,
               "PEER onIceTransportCompleted must derive DTLS role CLIENT from active m=1 (not rejected m=0)");
        destroyTransportOnPoller(poller, peer);

        // Also directly exercise matchMedia() when a rejected m=0 (port 0, !bundle_only) carries DtlsRole::invalid.
        RtcSession offer_session;
        offer_session.loadFrom(rejected_first_offer);
        offer_session.media[0].role = DtlsRole::invalid;
        RtcConfigure cfg;
        SdpAttrFingerprint local_fp;
        local_fp.algorithm = "sha-256";
        local_fp.hash = kValidSha256FpA;
        cfg.setDefaultSetting("ufrag", "pwd12345678901234567890", RtpDirection::sendrecv, local_fp);
        auto matched_answer = cfg.createAnswer(offer_session);
        expect(matched_answer != nullptr && matched_answer->media.size() == 2
                   && matched_answer->media[0].port == 0
                   && matched_answer->media[0].role == DtlsRole::passive
                   && matched_answer->media[1].role == DtlsRole::active,
               "createAnswer must default rejected m=0 with DtlsRole::invalid to DtlsRole::passive");
    }

    // 2. Client mode (setAnswerSdp) rejecting missing/unknown/malformed fingerprints and accepting valid answer.
    {
        auto client = TestWebRtcTransport::create(poller, WebRtcTransport::Role::CLIENT);
        string offer = client->createOfferSdp();
        expect(!offer.empty(), "createOfferSdp must succeed");
        expectThrows(
            [&]() { client->setAnswerSdp(makeVideoSdp("", "passive")); },
            "setAnswerSdp must reject answer omitting a=fingerprint:");
        expect(client->answerSdp() == nullptr,
               "rejected setAnswerSdp must not commit _answer_sdp");
        runOnPoller(poller, [&]() { client->onIceTransportCompleted(); });
        expect(client->getDtlsState() == RTC::DtlsTransport::DtlsState::NEW,
               "onIceTransportCompleted after rejected setAnswerSdp must not start DTLS");
        expect(client->getDtlsLocalRole() == RTC::DtlsTransport::Role::NONE,
               "onIceTransportCompleted after rejected setAnswerSdp must keep DTLS role NONE");
        destroyTransportOnPoller(poller, client);
    }
    {
        auto client = TestWebRtcTransport::create(poller, WebRtcTransport::Role::CLIENT);
        (void)client->createOfferSdp();
        expectThrows(
            [&]() { client->setAnswerSdp(makeVideoSdp("a=fingerprint:unknown " + kValidSha256FpA, "passive")); },
            "setAnswerSdp must reject answer with unknown fingerprint algorithm");
        destroyTransportOnPoller(poller, client);
    }
    {
        auto client = TestWebRtcTransport::create(poller, WebRtcTransport::Role::CLIENT);
        (void)client->createOfferSdp();
        expectThrows(
            [&]() { client->setAnswerSdp(makeVideoSdp("a=fingerprint:sha-256 12:34", "passive")); },
            "setAnswerSdp must reject answer with truncated fingerprint");
        destroyTransportOnPoller(poller, client);
    }
    {
        // Multi-m-line answer where m=0 is rejected (port 0, omitting a=fingerprint: and a=setup:)
        // and m=1 is active with a=setup:active -> CLIENT must run DTLS SERVER.
        string partial_accept_answer =
            "v=0\r\n"
            "o=- 100 2 IN IP4 127.0.0.1\r\n"
            "s=-\r\n"
            "t=0 0\r\n"
            "a=group:BUNDLE 1\r\n"
            "a=msid-semantic: WMS\r\n"
            "m=video 0 UDP/TLS/RTP/SAVPF 96\r\n"
            "c=IN IP4 0.0.0.0\r\n"
            "a=ice-ufrag:remoteUfrag\r\n"
            "a=ice-pwd:remotePassword1234567890\r\n"
            "a=mid:0\r\n"
            "a=inactive\r\n"
            "a=rtcp-mux\r\n"
            "a=rtpmap:96 H264/90000\r\n"
            "m=audio 9 UDP/TLS/RTP/SAVPF 111\r\n"
            "c=IN IP4 0.0.0.0\r\n"
            "a=ice-ufrag:remoteUfrag\r\n"
            "a=ice-pwd:remotePassword1234567890\r\n"
            "a=fingerprint:sha-256 " + kValidSha256FpA + "\r\n"
            "a=setup:active\r\n"
            "a=mid:1\r\n"
            "a=sendrecv\r\n"
            "a=rtcp-mux\r\n"
            "a=rtpmap:111 opus/48000/2\r\n"
            "a=ssrc:333333 cname:c3\r\n";
        auto client = TestWebRtcTransport::create(poller, WebRtcTransport::Role::CLIENT);
        (void)client->createOfferSdp();
        client->setAnswerSdp(partial_accept_answer);
        expect(client->answerSdp() != nullptr, "answer SDP with rejected m=0 and valid active m=1 should be accepted");
        expect(client->answerSdp()->media[0].port == 0 && client->answerSdp()->media[0].role != DtlsRole::active,
               "rejected m=0 omitting a=setup: must stay inactive and not carry active role");
        expect(client->answerSdp()->media[1].port != 0 && client->answerSdp()->media[1].role == DtlsRole::active,
               "active m=1 must parse with DtlsRole::active");
        runOnPoller(poller, [&]() { client->onIceTransportCompleted(); });
        expect(client->getDtlsState() == RTC::DtlsTransport::DtlsState::CONNECTING,
               "CLIENT onIceTransportCompleted with active m=1 must start DTLS");
        expect(client->getDtlsLocalRole() == RTC::DtlsTransport::Role::SERVER,
               "CLIENT onIceTransportCompleted must derive DTLS role SERVER from active m=1 setup:active");
        destroyTransportOnPoller(poller, client);
    }
    {
        // Even with a valid answer SDP, once onShutdown has set _ex, onIceTransportCompleted must not start DTLS.
        auto client = TestWebRtcTransport::create(poller, WebRtcTransport::Role::CLIENT);
        (void)client->createOfferSdp();
        client->setAnswerSdp(makeVideoSdp("a=fingerprint:sha-256 " + kValidSha256FpA, "passive"));
        expect(client->answerSdp() != nullptr, "valid answer SDP should be committed");
        runOnPoller(poller, [&]() {
            client->onShutdown(SockException(Err_shutdown, "closed before ice complete"));
            client->onIceTransportCompleted();
        });
        expect(client->getDtlsState() == RTC::DtlsTransport::DtlsState::NEW,
               "onIceTransportCompleted must not start DTLS after onShutdown sets _ex");
        expect(client->getDtlsLocalRole() == RTC::DtlsTransport::Role::NONE,
               "DTLS local role must remain NONE after shutdown");
        destroyTransportOnPoller(poller, client);
    }
}

void testNullSctpAndUnconnectedDtlsAppDataDrop() {
    auto poller = EventPollerPool::Instance().getPoller();
    auto transport = TestWebRtcTransport::create(poller, WebRtcTransport::Role::CLIENT);

    const uint8_t payload[] = { 'S', 'C', 'T', 'P', 0x00, 0x01 };

    runOnPoller(poller, [&]() {
        // 1. Null dtlsTransport pointer and unconnected DtlsTransport must be safely ignored.
        transport->OnDtlsTransportApplicationDataReceived(nullptr, payload, sizeof(payload));

        deque<MemoryDtlsListener::QueuedPacket> queue;
        MemoryDtlsListener unconnected_listener(true, queue);
        auto unconnected_dtls = make_shared<RTC::DtlsTransport>(poller, &unconnected_listener);
        expect(unconnected_dtls->GetState() == RTC::DtlsTransport::DtlsState::NEW, "initial state must be NEW");
        transport->OnDtlsTransportApplicationDataReceived(unconnected_dtls.get(), payload, sizeof(payload));

        // 2. Even if a CONNECTED DtlsTransport pointer is passed while transport's own _sctp == nullptr
        // (and _answer_sdp == nullptr), OnDtlsTransportApplicationDataReceived must NOT dereference null!
        MemoryDtlsListener client_listener(true, queue);
        MemoryDtlsListener server_listener(false, queue);
        auto dtls_client = make_shared<RTC::DtlsTransport>(poller, &client_listener);
        auto dtls_server = make_shared<RTC::DtlsTransport>(poller, &server_listener);
        expect(dtls_client->SetRemoteFingerprint(getLocalSha256Fingerprint(dtls_server)), "client set fp");
        expect(dtls_server->SetRemoteFingerprint(getLocalSha256Fingerprint(dtls_client)), "server set fp");
        dtls_server->Run(RTC::DtlsTransport::Role::SERVER);
        dtls_client->Run(RTC::DtlsTransport::Role::CLIENT);
        pumpDtlsQueue(queue, dtls_client, dtls_server);
        expect(dtls_server->GetState() == RTC::DtlsTransport::DtlsState::CONNECTED, "dtls_server must be CONNECTED");

        // _sctp is still nullptr on `transport`, and _answer_sdp is nullptr: must safely return without SIGSEGV.
        transport->OnDtlsTransportApplicationDataReceived(dtls_server.get(), payload, sizeof(payload));

        // 3. sendDatachannel before DTLS/SCTP connection and with oversized length must safely no-op.
        transport->sendDatachannel(0, 51, "hello", 5);
        vector<char> huge_msg(300000, 'x');
        transport->sendDatachannel(0, 51, huge_msg.data(), huge_msg.size());

        // 4. Zero-length and truncated DTLS packets fed to inputSockData must not read out-of-bounds.
        transport->inputSockData(nullptr, 0, IceTransport::Pair::Ptr());
        const char short_dtls[] = "\x17\xfe\xfd";
        transport->inputSockData(short_dtls, sizeof(short_dtls) - 1, IceTransport::Pair::Ptr());
    });

    destroyTransportOnPoller(poller, transport);
}

void testInMemoryDtlsHandshakeBoundsAndLegitFlow() {
    auto poller = EventPollerPool::Instance().getPoller();

    // Case 1: Handshake completes on OpenSSL layer, but server never set remote fingerprint -> CheckStatus MUST fail.
    runOnPoller(poller, [&]() {
        deque<MemoryDtlsListener::QueuedPacket> queue;
        MemoryDtlsListener client_listener(true, queue);
        MemoryDtlsListener server_listener(false, queue);
        auto client = make_shared<RTC::DtlsTransport>(poller, &client_listener);
        auto server = make_shared<RTC::DtlsTransport>(poller, &server_listener);

        expect(client->SetRemoteFingerprint(getLocalSha256Fingerprint(server)), "client set server fp");
        // Server deliberately leaves remoteFingerprint unset (NONE).
        server->Run(RTC::DtlsTransport::Role::SERVER);
        client->Run(RTC::DtlsTransport::Role::CLIENT);
        pumpDtlsQueue(queue, client, server);

        expect(server->GetState() == RTC::DtlsTransport::DtlsState::FAILED,
               "server without remote fingerprint must transition to FAILED");
        expect(server_listener.failed_count == 1, "server must emit OnDtlsTransportFailed");
        expect(server_listener.connected_count == 0, "server must never emit OnDtlsTransportConnected without fp");

        const uint8_t app_msg[] = "unauthenticated-data";
        client->SendApplicationData(app_msg, sizeof(app_msg) - 1);
        pumpDtlsQueue(queue, client, server);
        expect(server_listener.app_data_count == 0,
               "unverified peer must never deliver DTLS application data");
    });

    // Case 2: Server sets syntactically valid SHA-256 fingerprint that does NOT match client's certificate.
    runOnPoller(poller, [&]() {
        deque<MemoryDtlsListener::QueuedPacket> queue;
        MemoryDtlsListener client_listener(true, queue);
        MemoryDtlsListener server_listener(false, queue);
        auto client = make_shared<RTC::DtlsTransport>(poller, &client_listener);
        auto server = make_shared<RTC::DtlsTransport>(poller, &server_listener);

        expect(client->SetRemoteFingerprint(getLocalSha256Fingerprint(server)), "client set server fp");

        RTC::DtlsTransport::Fingerprint mismatched_fp = getLocalSha256Fingerprint(client);
        mismatched_fp.value[0] = (mismatched_fp.value[0] == 'A') ? 'B' : 'A';
        expect(server->SetRemoteFingerprint(mismatched_fp), "syntactically valid fp accepted pre-handshake");

        server->Run(RTC::DtlsTransport::Role::SERVER);
        client->Run(RTC::DtlsTransport::Role::CLIENT);
        pumpDtlsQueue(queue, client, server);

        expect(server->GetState() == RTC::DtlsTransport::DtlsState::FAILED,
               "server with mismatched remote fingerprint must transition to FAILED");
        expect(server_listener.failed_count == 1, "server must fail on certificate fingerprint mismatch");
        expect(server_listener.connected_count == 0, "server must not connect on fingerprint mismatch");
        expect(server_listener.app_data_count == 0, "no app data on fingerprint mismatch");
    });

    // Case 3: Legitimate handshake with lowercase hex fingerprint succeeds, exports matching SRTP keys, and delivers app data.
    runOnPoller(poller, [&]() {
        deque<MemoryDtlsListener::QueuedPacket> queue;
        MemoryDtlsListener client_listener(true, queue);
        MemoryDtlsListener server_listener(false, queue);
        auto client = make_shared<RTC::DtlsTransport>(poller, &client_listener);
        auto server = make_shared<RTC::DtlsTransport>(poller, &server_listener);

        RTC::DtlsTransport::Fingerprint server_fp_lower = getLocalSha256Fingerprint(server);
        for (size_t i = 0; i < server_fp_lower.value.size(); ++i) {
            server_fp_lower.value[i] =
                static_cast<char>(std::tolower(static_cast<unsigned char>(server_fp_lower.value[i])));
        }

        expect(client->SetRemoteFingerprint(server_fp_lower), "client set lowercase server fp");
        expect(server->SetRemoteFingerprint(getLocalSha256Fingerprint(client)), "server set client fp");

        server->Run(RTC::DtlsTransport::Role::SERVER);
        client->Run(RTC::DtlsTransport::Role::CLIENT);
        pumpDtlsQueue(queue, client, server);

        expect(client->GetState() == RTC::DtlsTransport::DtlsState::CONNECTED, "client must reach CONNECTED");
        expect(server->GetState() == RTC::DtlsTransport::DtlsState::CONNECTED, "server must reach CONNECTED");
        expect(client_listener.connected_count == 1 && server_listener.connected_count == 1,
               "both peers must emit OnDtlsTransportConnected once");
        expect(client_listener.srtp_local_key == server_listener.srtp_remote_key,
               "client local SRTP key must match server remote SRTP key");
        expect(client_listener.srtp_remote_key == server_listener.srtp_local_key,
               "client remote SRTP key must match server local SRTP key");

        // Verify exported SRTP keys actually encrypt and decrypt an RTP packet via SrtpSession.
        RTC::SrtpSession srtp_send(
            RTC::SrtpSession::Type::OUTBOUND,
            client_listener.crypto_suite,
            client_listener.srtp_local_key.data(),
            client_listener.srtp_local_key.size());
        RTC::SrtpSession srtp_recv(
            RTC::SrtpSession::Type::INBOUND,
            server_listener.crypto_suite,
            server_listener.srtp_remote_key.data(),
            server_listener.srtp_remote_key.size());

        vector<uint8_t> rtp_buf(12 + 4 + 64, 0);
        rtp_buf[0] = 0x80; // V=2
        rtp_buf[1] = 96;   // PT=96
        rtp_buf[2] = 0x00;
        rtp_buf[3] = 0x01; // seq=1
        rtp_buf[8] = 0x12;
        rtp_buf[9] = 0x34;
        rtp_buf[10] = 0x56;
        rtp_buf[11] = 0x78; // ssrc
        memcpy(rtp_buf.data() + 12, "PING", 4);
        int rtp_len = 16;
        expect(srtp_send.EncryptRtp(rtp_buf.data(), &rtp_len), "EncryptRtp must succeed");
        expect(rtp_len > 16, "SRTP packet must include authentication tag");
        expect(srtp_recv.DecryptSrtp(rtp_buf.data(), &rtp_len), "DecryptSrtp must succeed");
        expect(rtp_len == 16 && memcmp(rtp_buf.data() + 12, "PING", 4) == 0,
               "SRTP decrypted payload must match original");

        // Verify DTLS application data delivery works once CONNECTED.
        const string msg = "hello-authenticated-dtls";
        client->SendApplicationData(reinterpret_cast<const uint8_t *>(msg.data()), msg.size());
        pumpDtlsQueue(queue, client, server);
        expect(server_listener.app_data_count == 1 && server_listener.received_app_data[0] == msg,
               "authenticated DTLS application data must arrive intact");
    });
}

void testOnDtlsTransportConnectedFailureTransitionsToFailed() {
    auto poller = EventPollerPool::Instance().getPoller();

    // Case 1: DtlsTransport listener throws from OnDtlsTransportConnected -> must roll back to FAILED
    // without letting an uncaught exception escape ProcessDtlsData, and must block subsequent app data.
    runOnPoller(poller, [&]() {
        deque<MemoryDtlsListener::QueuedPacket> queue;
        MemoryDtlsListener client_listener(true, queue);
        MemoryDtlsListener server_listener(false, queue);
        server_listener.throw_on_connected = true;
        auto client = make_shared<RTC::DtlsTransport>(poller, &client_listener);
        auto server = make_shared<RTC::DtlsTransport>(poller, &server_listener);

        expect(client->SetRemoteFingerprint(getLocalSha256Fingerprint(server)), "client set server fp");
        expect(server->SetRemoteFingerprint(getLocalSha256Fingerprint(client)), "server set client fp");

        server->Run(RTC::DtlsTransport::Role::SERVER);
        client->Run(RTC::DtlsTransport::Role::CLIENT);
        pumpDtlsQueue(queue, client, server);

        expect(server_listener.connected_count == 1,
               "server listener OnDtlsTransportConnected must have been invoked once");
        expect(server->GetState() == RTC::DtlsTransport::DtlsState::FAILED,
               "throwing OnDtlsTransportConnected must transition DTLS state to FAILED");
        expect(server_listener.failed_count == 1,
               "throwing OnDtlsTransportConnected must emit OnDtlsTransportFailed");

        const uint8_t app_msg[] = "post-failure-app-data";
        if (client->GetState() == RTC::DtlsTransport::DtlsState::CONNECTED) {
            client->SendApplicationData(app_msg, sizeof(app_msg) - 1);
            pumpDtlsQueue(queue, client, server);
        }
        expect(server_listener.app_data_count == 0,
               "FAILED DTLS transport must reject subsequent application data");

        queue.clear();
        server->SendApplicationData(app_msg, sizeof(app_msg) - 1);
        expect(queue.empty(), "FAILED DTLS transport must not send application data");
    });

    // Case 2: WebRtcTransport::OnDtlsTransportConnected strong exception safety when outbound SRTP
    // succeeds but inbound SRTP construction throws (mismatched keyLen) -> no half-initialized SRTP/SCTP.
    {
        auto peer = TestWebRtcTransport::create(poller, WebRtcTransport::Role::PEER);
        (void)peer->getAnswerSdp(makeVideoSdp("a=fingerprint:sha-256 " + kValidSha256FpA, "actpass"));

        uint8_t valid_key[30];
        uint8_t bad_key[16];
        memset(valid_key, 0x11, sizeof(valid_key));
        memset(bad_key, 0x22, sizeof(bad_key));
        string remote_cert;

        runOnPoller(poller, [&]() {
            expectThrows(
                [&]() {
                    peer->OnDtlsTransportConnected(
                        nullptr,
                        RTC::SrtpSession::CryptoSuite::AES_CM_128_HMAC_SHA1_80,
                        valid_key,
                        sizeof(valid_key),
                        bad_key,
                        sizeof(bad_key),
                        remote_cert);
                },
                "OnDtlsTransportConnected with invalid inbound SRTP key length must throw");
        });
        expect(!peer->hasSrtpSend() && !peer->hasSrtpRecv() && !peer->hasSctp(),
               "failed OnDtlsTransportConnected must not leave half-initialized SRTP or SCTP state");
        destroyTransportOnPoller(poller, peer);
    }

    // Case 3: End-to-end WebRtcTransport handshake where OnDtlsTransportConnected throws during startup ->
    // ProcessDtlsData does not throw, DTLS transitions to FAILED, SRTP/SCTP are cleared, and subsequent
    // app data / SRTP packets cannot pass CONNECTED/SRTP guards.
    {
        auto peer = TestWebRtcTransport::create(poller, WebRtcTransport::Role::PEER);
        peer->capture_outgoing = true;

        int shutdown_count = 0;
        peer->setOnShutdown([&](const SockException &) { ++shutdown_count; });
        peer->setOnStartWebRTC([]() { throw runtime_error("injected startup failure"); });

        runOnPoller(poller, [&]() {
            deque<MemoryDtlsListener::QueuedPacket> peer_to_transport;
            MemoryDtlsListener client_listener(true, peer_to_transport);
            auto client_dtls = make_shared<RTC::DtlsTransport>(poller, &client_listener);
            auto client_fp = getLocalSha256Fingerprint(client_dtls);

            string answer = peer->getAnswerSdp(
                makeVideoSdp("a=fingerprint:sha-256 " + client_fp.value, "actpass"));
            expect(client_dtls->SetRemoteFingerprint(extractFirstActiveFingerprintFromSdp(answer)),
                   "client DTLS must accept answer fingerprint");

            peer->onIceTransportCompleted();
            client_dtls->Run(RTC::DtlsTransport::Role::CLIENT);
            pumpTransportAndPeerDtls(peer_to_transport, peer, client_dtls);

            expect(peer->getDtlsState() == RTC::DtlsTransport::DtlsState::FAILED,
                   "WebRtcTransport DTLS must transition to FAILED when OnDtlsTransportConnected throws");
            expect(shutdown_count >= 1 && peer->isShutdown(),
                   "DTLS failure after OnDtlsTransportConnected throw must shut down WebRtcTransport");
            expect(!peer->hasSrtpSend() && !peer->hasSrtpRecv() && !peer->hasSctp(),
                   "SRTP and SCTP must be fully cleaned up after OnDtlsTransportConnected exception");

            const uint8_t app_msg[] = "blocked-after-failure";
            if (client_dtls->GetState() == RTC::DtlsTransport::DtlsState::CONNECTED) {
                client_dtls->SendApplicationData(app_msg, sizeof(app_msg) - 1);
                pumpTransportAndPeerDtls(peer_to_transport, peer, client_dtls);
            }
            expect(peer->getDtlsState() == RTC::DtlsTransport::DtlsState::FAILED,
                   "subsequent DTLS packets must not revive FAILED DTLS transport");

            // Fake RTP packet must also be ignored safely without SRTP recv session.
            char fake_rtp[16];
            memset(fake_rtp, 0, sizeof(fake_rtp));
            fake_rtp[0] = static_cast<char>(0x80);
            fake_rtp[1] = 96;
            peer->inputSockData(fake_rtp, sizeof(fake_rtp), IceTransport::Pair::Ptr());
        });

        destroyTransportOnPoller(poller, peer);
    }
}

void testSessionFingerprintInheritedByRejectedMedia() {
    auto poller = EventPollerPool::Instance().getPoller();

    // Session-level fingerprint is inherited by rejected m=0, while active m=1 overrides it with a
    // different fingerprint. Both PEER (getAnswerSdp) and CLIENT (setAnswerSdp) must ignore rejected
    // m=0 and negotiate using active m=1's fingerprint without reporting a BUNDLE conflict.
    {
        auto peer = TestWebRtcTransport::create(poller, WebRtcTransport::Role::PEER);
        peer->capture_outgoing = true;

        runOnPoller(poller, [&]() {
            deque<MemoryDtlsListener::QueuedPacket> peer_to_transport;
            MemoryDtlsListener client_listener(true, peer_to_transport);
            auto client_dtls = make_shared<RTC::DtlsTransport>(poller, &client_listener);
            auto client_fp = getLocalSha256Fingerprint(client_dtls);

            string session_fp = (client_fp.value == kValidSha256FpA) ? kValidSha256FpB : kValidSha256FpA;
            string offer =
                "v=0\r\n"
                "o=- 100 2 IN IP4 127.0.0.1\r\n"
                "s=-\r\n"
                "t=0 0\r\n"
                "a=group:BUNDLE 1\r\n"
                "a=msid-semantic: WMS\r\n"
                "a=fingerprint:sha-256 " + session_fp + "\r\n"
                "m=video 0 UDP/TLS/RTP/SAVPF 96\r\n"
                "c=IN IP4 0.0.0.0\r\n"
                "a=mid:0\r\n"
                "a=inactive\r\n"
                "a=rtcp-mux\r\n"
                "a=rtpmap:96 H264/90000\r\n"
                "m=audio 9 UDP/TLS/RTP/SAVPF 111\r\n"
                "c=IN IP4 0.0.0.0\r\n"
                "a=ice-ufrag:remoteUfrag\r\n"
                "a=ice-pwd:remotePassword1234567890\r\n"
                "a=fingerprint:sha-256 " + client_fp.value + "\r\n"
                "a=setup:actpass\r\n"
                "a=mid:1\r\n"
                "a=sendrecv\r\n"
                "a=rtcp-mux\r\n"
                "a=rtpmap:111 opus/48000/2\r\n"
                "a=ssrc:222222 cname:c2\r\n";

            string answer = peer->getAnswerSdp(offer);
            expect(!answer.empty() && peer->answerSdp() != nullptr,
                   "PEER getAnswerSdp must accept active m=1 fingerprint override over session-level default");

            // Prove DTLS validates against active m=1's overridden fingerprint (client_fp), not session_fp.
            expect(client_dtls->SetRemoteFingerprint(extractFirstActiveFingerprintFromSdp(answer)),
                   "client DTLS must accept answer fingerprint");
            peer->onIceTransportCompleted();
            client_dtls->Run(RTC::DtlsTransport::Role::CLIENT);
            pumpTransportAndPeerDtls(peer_to_transport, peer, client_dtls);
            expect(peer->getDtlsState() == RTC::DtlsTransport::DtlsState::CONNECTED,
                   "PEER DTLS handshake must succeed using active m=1 overridden fingerprint");
        });

        destroyTransportOnPoller(poller, peer);
    }

    {
        auto client = TestWebRtcTransport::create(poller, WebRtcTransport::Role::CLIENT);
        (void)client->createOfferSdp();

        string answer =
            "v=0\r\n"
            "o=- 100 2 IN IP4 127.0.0.1\r\n"
            "s=-\r\n"
            "t=0 0\r\n"
            "a=group:BUNDLE 1\r\n"
            "a=msid-semantic: WMS\r\n"
            "a=fingerprint:sha-256 " + kValidSha256FpA + "\r\n"
            "m=video 0 UDP/TLS/RTP/SAVPF 96\r\n"
            "c=IN IP4 0.0.0.0\r\n"
            "a=mid:0\r\n"
            "a=inactive\r\n"
            "a=rtcp-mux\r\n"
            "a=rtpmap:96 H264/90000\r\n"
            "m=audio 9 UDP/TLS/RTP/SAVPF 111\r\n"
            "c=IN IP4 0.0.0.0\r\n"
            "a=ice-ufrag:remoteUfrag\r\n"
            "a=ice-pwd:remotePassword1234567890\r\n"
            "a=fingerprint:sha-256 " + kValidSha256FpB + "\r\n"
            "a=setup:active\r\n"
            "a=mid:1\r\n"
            "a=sendrecv\r\n"
            "a=rtcp-mux\r\n"
            "a=rtpmap:111 opus/48000/2\r\n"
            "a=ssrc:333333 cname:c3\r\n";

        client->setAnswerSdp(answer);
        expect(client->answerSdp() != nullptr,
               "CLIENT setAnswerSdp must accept active m=1 fingerprint override over session-level default");
        runOnPoller(poller, [&]() { client->onIceTransportCompleted(); });
        expect(client->getDtlsState() == RTC::DtlsTransport::DtlsState::CONNECTING,
               "CLIENT must start DTLS after accepting overridden active m=1 fingerprint");
        expect(client->getDtlsLocalRole() == RTC::DtlsTransport::Role::SERVER,
               "CLIENT must derive SERVER role from active m=1 setup:active");
        destroyTransportOnPoller(poller, client);
    }

    // All-rejected SDP must be rejected even if a session-level fingerprint is present.
    {
        string all_rejected =
            "v=0\r\n"
            "o=- 100 2 IN IP4 127.0.0.1\r\n"
            "s=-\r\n"
            "t=0 0\r\n"
            "a=group:BUNDLE 0\r\n"
            "a=msid-semantic: WMS\r\n"
            "a=fingerprint:sha-256 " + kValidSha256FpA + "\r\n"
            "m=video 0 UDP/TLS/RTP/SAVPF 96\r\n"
            "a=mid:0\r\n";
        auto peer = TestWebRtcTransport::create(poller, WebRtcTransport::Role::PEER);
        expectThrows([&]() { (void)peer->getAnswerSdp(all_rejected); },
                     "getAnswerSdp must reject SDP with no active media sections");
        destroyTransportOnPoller(poller, peer);

        auto client = TestWebRtcTransport::create(poller, WebRtcTransport::Role::CLIENT);
        (void)client->createOfferSdp();
        expectThrows([&]() { client->setAnswerSdp(all_rejected); },
                     "setAnswerSdp must reject SDP with no active media sections");
        destroyTransportOnPoller(poller, client);
    }
}

void testMinimalRejectedRtpMediaSection() {
    auto poller = EventPollerPool::Instance().getPoller();

    // 1. PEER public entry (getAnswerSdp): minimal RFC 3264 rejected RTP m=audio 0 (omitting direction,
    // rtcp-mux, rtpmap, SSRC, setup, fingerprint) + active m=video 9 must negotiate cleanly, preserve
    // original m-line order, and never build a runtime track for the rejected m-line.
    {
        string minimal_rejected_offer =
            "v=0\r\n"
            "o=- 100 2 IN IP4 127.0.0.1\r\n"
            "s=-\r\n"
            "t=0 0\r\n"
            "a=group:BUNDLE 1\r\n"
            "a=msid-semantic: WMS\r\n"
            "m=audio 0 UDP/TLS/RTP/SAVPF 111\r\n"
            "a=mid:0\r\n"
            "m=video 9 UDP/TLS/RTP/SAVPF 96\r\n"
            "c=IN IP4 0.0.0.0\r\n"
            "a=ice-ufrag:remoteUfrag\r\n"
            "a=ice-pwd:remotePassword1234567890\r\n"
            "a=fingerprint:sha-256 " + kValidSha256FpA + "\r\n"
            "a=setup:actpass\r\n"
            "a=mid:1\r\n"
            "a=sendrecv\r\n"
            "a=rtcp-mux\r\n"
            "a=rtpmap:96 H264/90000\r\n"
            "a=fmtp:96 level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=42e01f\r\n"
            "a=ssrc:12345678 cname:test-cname\r\n";

        auto peer = TestWebRtcTransport::create(poller, WebRtcTransport::Role::PEER);
        string answer = peer->getAnswerSdp(minimal_rejected_offer);
        expect(peer->answerSdp() != nullptr && peer->answerSdp()->media.size() == 2,
               "PEER getAnswerSdp must preserve both rejected and active m-lines in order");
        expect(peer->answerSdp()->media[0].mid == "0"
                   && peer->answerSdp()->media[0].port == 0
                   && !peer->answerSdp()->media[0].isActive()
                   && peer->answerSdp()->media[0].rtp_rtx_ssrc.empty(),
               "rejected m=0 must keep port=0, mid=0, inactive state, and no fabricated SSRC");
        expect(peer->answerSdp()->media[1].mid == "1" && peer->answerSdp()->media[1].isActive(),
               "active m=1 must remain second in order and active");
        expect(peer->answerSdp()->group.mids.size() == 1 && peer->answerSdp()->group.mids[0] == "1",
               "BUNDLE group in answer must include only active mid:1");
        expect(answer.find("a=rtpmap:111 /0") == string::npos,
               "minimal rejected m-line without rtpmap must not serialize malformed rtpmap");
        expect(!peer->canSendRtp(peer->answerSdp()->media[0]) && !peer->canRecvRtp(peer->answerSdp()->media[0]),
               "rejected m=0 must not be eligible to send or receive RTP");

        // Serialized answer must cleanly round-trip through loadFrom + checkValid.
        RtcSession reparsed;
        reparsed.loadFrom(answer);
        reparsed.checkValid();

        // Runtime track creation must skip rejected m=0 and only build active m=1.
        runOnPoller(poller, [&]() { peer->onStartWebRTC(); });
        expect(!peer->hasRecvTrackForMid("0"), "onStartWebRTC must not create recv track for rejected mid:0");
        expect(peer->hasRecvTrackForMid("1"), "onStartWebRTC must create recv track for active mid:1");
        expect(peer->sendTrackCount() >= 1, "onStartWebRTC must register active send track");
        destroyTransportOnPoller(poller, peer);
    }

    // 2. CLIENT public entry (setAnswerSdp): minimal RFC 3264 rejected RTP m=video 0 + active m=audio 9.
    {
        auto client = TestWebRtcTransport::create(poller, WebRtcTransport::Role::CLIENT);
        (void)client->createOfferSdp();

        string minimal_rejected_answer =
            "v=0\r\n"
            "o=- 100 2 IN IP4 127.0.0.1\r\n"
            "s=-\r\n"
            "t=0 0\r\n"
            "a=group:BUNDLE 1\r\n"
            "a=msid-semantic: WMS\r\n"
            "m=video 0 UDP/TLS/RTP/SAVPF 96\r\n"
            "a=mid:0\r\n"
            "m=audio 9 UDP/TLS/RTP/SAVPF 111\r\n"
            "c=IN IP4 0.0.0.0\r\n"
            "a=ice-ufrag:remoteUfrag\r\n"
            "a=ice-pwd:remotePassword1234567890\r\n"
            "a=fingerprint:sha-256 " + kValidSha256FpA + "\r\n"
            "a=setup:passive\r\n"
            "a=mid:1\r\n"
            "a=sendrecv\r\n"
            "a=rtcp-mux\r\n"
            "a=rtpmap:111 opus/48000/2\r\n"
            "a=ssrc:222222 cname:c2\r\n";

        client->setAnswerSdp(minimal_rejected_answer);
        expect(client->answerSdp() != nullptr && client->answerSdp()->media.size() == 2,
               "CLIENT setAnswerSdp must accept minimal rejected RTP m-line");
        expect(client->answerSdp()->media[0].mid == "0"
                   && !client->answerSdp()->media[0].isActive()
                   && client->answerSdp()->media[0].rtp_rtx_ssrc.empty(),
               "CLIENT rejected m=0 must remain inactive with no fabricated SSRC");
        expect(!client->canSendRtp(client->answerSdp()->media[0])
                   && !client->canRecvRtp(client->answerSdp()->media[0]),
               "CLIENT rejected m=0 must not be eligible to send or receive RTP");

        runOnPoller(poller, [&]() { client->onStartWebRTC(); });
        expect(!client->hasRecvTrackForMid("0"), "CLIENT onStartWebRTC must not build track for rejected mid:0");
        expect(client->hasRecvTrackForMid("1"), "CLIENT onStartWebRTC must build track for active mid:1");
        destroyTransportOnPoller(poller, client);
    }

    // 3. Active RTP m-line omitting rtcp-mux or direction must still be rejected by checkValid().
    {
        string invalid_active_offer =
            "v=0\r\n"
            "o=- 100 2 IN IP4 127.0.0.1\r\n"
            "s=-\r\n"
            "t=0 0\r\n"
            "a=group:BUNDLE 0\r\n"
            "a=msid-semantic: WMS\r\n"
            "m=audio 9 UDP/TLS/RTP/SAVPF 111\r\n"
            "a=mid:0\r\n"
            "a=fingerprint:sha-256 " + kValidSha256FpA + "\r\n";
        auto peer = TestWebRtcTransport::create(poller, WebRtcTransport::Role::PEER);
        expectThrows([&]() { (void)peer->getAnswerSdp(invalid_active_offer); },
                     "active RTP m-line omitting direction/rtcp-mux must still be rejected");
        destroyTransportOnPoller(poller, peer);
    }
}

void testOnlyDatachannelWithRejectedRtpMedia() {
    auto poller = EventPollerPool::Instance().getPoller();

    // 1. RtcSession::isOnlyDatachannel() must evaluate strictly over active sections (port != 0 || bundle_only).
    {
        string rejected_rtp_plus_dc =
            "v=0\r\n"
            "o=- 100 2 IN IP4 127.0.0.1\r\n"
            "s=-\r\n"
            "t=0 0\r\n"
            "a=group:BUNDLE 1\r\n"
            "a=msid-semantic: WMS\r\n"
            "m=audio 0 UDP/TLS/RTP/SAVPF 111\r\n"
            "a=mid:0\r\n"
            "m=application 9 UDP/DTLS/SCTP webrtc-datachannel\r\n"
            "c=IN IP4 0.0.0.0\r\n"
            "a=ice-ufrag:remoteUfrag\r\n"
            "a=ice-pwd:remotePassword1234567890\r\n"
            "a=fingerprint:sha-256 " + kValidSha256FpA + "\r\n"
            "a=setup:actpass\r\n"
            "a=mid:1\r\n"
            "a=sctp-port:5000\r\n";
        RtcSession s1;
        s1.loadFrom(rejected_rtp_plus_dc);
        s1.checkValid();
        expect(s1.isOnlyDatachannel(),
               "1 rejected RTP + 1 active application must be recognized as isOnlyDatachannel()");

        string rejected_rtp_plus_bundle_only_dc =
            "v=0\r\n"
            "o=- 100 2 IN IP4 127.0.0.1\r\n"
            "s=-\r\n"
            "t=0 0\r\n"
            "a=group:BUNDLE 1\r\n"
            "a=msid-semantic: WMS\r\n"
            "m=audio 0 UDP/TLS/RTP/SAVPF 111\r\n"
            "a=mid:0\r\n"
            "m=application 0 UDP/DTLS/SCTP webrtc-datachannel\r\n"
            "c=IN IP4 0.0.0.0\r\n"
            "a=ice-ufrag:remoteUfrag\r\n"
            "a=ice-pwd:remotePassword1234567890\r\n"
            "a=fingerprint:sha-256 " + kValidSha256FpA + "\r\n"
            "a=setup:actpass\r\n"
            "a=mid:1\r\n"
            "a=bundle-only\r\n"
            "a=sctp-port:5000\r\n";
        RtcSession s2;
        s2.loadFrom(rejected_rtp_plus_bundle_only_dc);
        s2.checkValid();
        expect(s2.isOnlyDatachannel(),
               "1 rejected RTP + 1 bundle-only application must be recognized as isOnlyDatachannel()");

        string active_rtp_plus_dc =
            "v=0\r\n"
            "o=- 100 2 IN IP4 127.0.0.1\r\n"
            "s=-\r\n"
            "t=0 0\r\n"
            "a=group:BUNDLE 0 1\r\n"
            "a=msid-semantic: WMS\r\n"
            "m=audio 9 UDP/TLS/RTP/SAVPF 111\r\n"
            "c=IN IP4 0.0.0.0\r\n"
            "a=ice-ufrag:remoteUfrag\r\n"
            "a=ice-pwd:remotePassword1234567890\r\n"
            "a=fingerprint:sha-256 " + kValidSha256FpA + "\r\n"
            "a=setup:actpass\r\n"
            "a=mid:0\r\n"
            "a=sendrecv\r\n"
            "a=rtcp-mux\r\n"
            "a=rtpmap:111 opus/48000/2\r\n"
            "a=ssrc:222222 cname:c2\r\n"
            "m=application 9 UDP/DTLS/SCTP webrtc-datachannel\r\n"
            "c=IN IP4 0.0.0.0\r\n"
            "a=ice-ufrag:remoteUfrag\r\n"
            "a=ice-pwd:remotePassword1234567890\r\n"
            "a=fingerprint:sha-256 " + kValidSha256FpA + "\r\n"
            "a=setup:actpass\r\n"
            "a=mid:1\r\n"
            "a=sctp-port:5000\r\n";
        RtcSession s3;
        s3.loadFrom(active_rtp_plus_dc);
        s3.checkValid();
        expect(!s3.isOnlyDatachannel(),
               "active RTP + active application must NOT be isOnlyDatachannel()");

        string all_rejected_dc =
            "v=0\r\n"
            "o=- 100 2 IN IP4 127.0.0.1\r\n"
            "s=-\r\n"
            "t=0 0\r\n"
            "a=group:BUNDLE 1\r\n"
            "a=msid-semantic: WMS\r\n"
            "m=audio 0 UDP/TLS/RTP/SAVPF 111\r\n"
            "a=mid:0\r\n"
            "m=application 0 UDP/DTLS/SCTP webrtc-datachannel\r\n"
            "a=mid:1\r\n"
            "a=sctp-port:5000\r\n";
        RtcSession s4;
        s4.loadFrom(all_rejected_dc);
        expect(!s4.isOnlyDatachannel(),
               "rejected application must NOT be isOnlyDatachannel()");
    }

    // 2. Live DataChannel with rejected RTP m-line receiving SCTP application data must refresh
    // _alive_ticker and avoid idle timeout (compatible with both ENABLE_SCTP on and off).
#ifdef ENABLE_SCTP
    {
        ScopedTimeoutConfig timeout_guard(0.4f);
        auto peer = TestWebRtcTransport::create(poller, WebRtcTransport::Role::PEER);
        peer->capture_outgoing = true;

        bool timed_out = false;
        peer->setOnShutdown([&](const SockException &ex) {
            if (ex.getErrCode() == Err_timeout) {
                timed_out = true;
            }
        });

        deque<MemoryDtlsListener::QueuedPacket> peer_to_transport;
        MemoryDtlsListener client_listener(true, peer_to_transport);
        RTC::DtlsTransport::Ptr client_dtls;

        runOnPoller(poller, [&]() {
            client_dtls = make_shared<RTC::DtlsTransport>(poller, &client_listener);
            auto client_fp = getLocalSha256Fingerprint(client_dtls);

            string dc_offer =
                "v=0\r\n"
                "o=- 100 2 IN IP4 127.0.0.1\r\n"
                "s=-\r\n"
                "t=0 0\r\n"
                "a=group:BUNDLE 1\r\n"
                "a=msid-semantic: WMS\r\n"
                "m=audio 0 UDP/TLS/RTP/SAVPF 111\r\n"
                "a=mid:0\r\n"
                "m=application 9 UDP/DTLS/SCTP webrtc-datachannel\r\n"
                "c=IN IP4 0.0.0.0\r\n"
                "a=ice-ufrag:remoteUfrag\r\n"
                "a=ice-pwd:remotePassword1234567890\r\n"
                "a=fingerprint:sha-256 " + client_fp.value + "\r\n"
                "a=setup:actpass\r\n"
                "a=mid:1\r\n"
                "a=sctp-port:5000\r\n";

            string answer = peer->getAnswerSdp(dc_offer);
            expect(peer->answerSdp() != nullptr && peer->answerSdp()->isOnlyDatachannel(),
                   "negotiated answer with rejected RTP + active application must be isOnlyDatachannel()");
            expect(client_dtls->SetRemoteFingerprint(extractFirstActiveFingerprintFromSdp(answer)),
                   "client DTLS must accept DataChannel answer fingerprint");

            peer->onIceTransportCompleted();
            client_dtls->Run(RTC::DtlsTransport::Role::CLIENT);
            pumpTransportAndPeerDtls(peer_to_transport, peer, client_dtls);

            expect(peer->getDtlsState() == RTC::DtlsTransport::DtlsState::CONNECTED,
                   "DataChannel peer DTLS must reach CONNECTED");
            expect(peer->hasSctp(), "DataChannel peer must initialize SCTP");
        });

        // Repeatedly feed DTLS application data across > timeoutSec (600ms > 400ms) and verify
        // _alive_ticker refreshes on each arrival and idle timeout does not disconnect the session.
        const uint8_t sctp_keepalive[] = {
            0x13, 0x88, 0x13, 0x88, 0x00, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x00, 0x04, 0x00, 0x00, 0x04
        };
        for (int i = 0; i < 10; ++i) {
            this_thread::sleep_for(chrono::milliseconds(60));
            runOnPoller(poller, [&]() {
                uint64_t before = peer->getAliveElapsedTime();
                expect(before >= 40, "alive ticker should advance between packets");
                client_dtls->SendApplicationData(sctp_keepalive, sizeof(sctp_keepalive));
                pumpTransportAndPeerDtls(peer_to_transport, peer, client_dtls);
                uint64_t after = peer->getAliveElapsedTime();
                expect(after < before,
                       "SCTP application data with rejected RTP m-line must refresh _alive_ticker");
            });
        }

        expect(!timed_out && !peer->isShutdown(),
               "active DataChannel with rejected RTP m-line must not time out while receiving SCTP data");

        runOnPoller(poller, [&]() { client_dtls.reset(); });
        destroyTransportOnPoller(poller, peer);
    }
#else
    {
        string dc_offer =
            "v=0\r\n"
            "o=- 100 2 IN IP4 127.0.0.1\r\n"
            "s=-\r\n"
            "t=0 0\r\n"
            "a=group:BUNDLE 1\r\n"
            "a=msid-semantic: WMS\r\n"
            "m=audio 0 UDP/TLS/RTP/SAVPF 111\r\n"
            "a=mid:0\r\n"
            "m=application 0 UDP/DTLS/SCTP webrtc-datachannel\r\n"
            "c=IN IP4 0.0.0.0\r\n"
            "a=ice-ufrag:remoteUfrag\r\n"
            "a=ice-pwd:remotePassword1234567890\r\n"
            "a=fingerprint:sha-256 " + kValidSha256FpA + "\r\n"
            "a=setup:actpass\r\n"
            "a=mid:1\r\n"
            "a=bundle-only\r\n"
            "a=sctp-port:5000\r\n";

        RtcSession offer;
        offer.loadFrom(dc_offer);
        RtcConfigure cfg;
        SdpAttrFingerprint local_fp;
        local_fp.algorithm = "sha-256";
        local_fp.hash = kValidSha256FpB;
        cfg.setDefaultSetting("ufrag", "pwd12345678901234567890", RtpDirection::sendrecv, local_fp);
        auto answer = cfg.createAnswer(offer);
        expect(answer != nullptr && answer->media.size() == 2
                   && answer->media[1].port == 0
                   && !answer->media[1].bundle_only
                   && !answer->isOnlyDatachannel(),
               "when ENABLE_SCTP is disabled, rejected application answer must not be active or isOnlyDatachannel()");

        auto peer = TestWebRtcTransport::create(poller, WebRtcTransport::Role::PEER);
        expectThrows([&]() { (void)peer->getAnswerSdp(dc_offer); },
                     "when ENABLE_SCTP is disabled, rejected RTP + application offer must fail with no active media");
        destroyTransportOnPoller(poller, peer);
    }
#endif
}

#ifdef ENABLE_SCTP
struct SctpCtorFaultTracker {
    enum class FailStage {
        NONE,
        SOCKET,
        SETSOCKOPT_INITMSG,
        BIND
    };

    mutex mtx;
    FailStage fail_stage = FailStage::NONE;
    RTC::SctpAssociation::UsrSctpOps real_ops = RTC::SctpAssociation::GetDefaultUsrSctpOps();
    set<void *> active_addrs;
    set<struct socket *> active_sockets;
    vector<string> events;
    int register_calls = 0;
    int deregister_calls = 0;
    int socket_calls = 0;
    int clear_ulpinfo_calls = 0;
    int close_calls = 0;

    void reset(FailStage stage) {
        lock_guard<mutex> lock(mtx);
        fail_stage = stage;
        real_ops = RTC::SctpAssociation::GetDefaultUsrSctpOps();
        active_addrs.clear();
        active_sockets.clear();
        events.clear();
        register_calls = 0;
        deregister_calls = 0;
        socket_calls = 0;
        clear_ulpinfo_calls = 0;
        close_calls = 0;
    }
};

SctpCtorFaultTracker &sctpFaultTracker() {
    static SctpCtorFaultTracker tracker;
    return tracker;
}

void trackedRegisterAddress(void *addr) {
    auto &t = sctpFaultTracker();
    {
        lock_guard<mutex> lock(t.mtx);
        ++t.register_calls;
        t.active_addrs.insert(addr);
        t.events.push_back("register");
    }
    t.real_ops.register_address(addr);
}

void trackedDeregisterAddress(void *addr) {
    auto &t = sctpFaultTracker();
    t.real_ops.deregister_address(addr);
    lock_guard<mutex> lock(t.mtx);
    ++t.deregister_calls;
    t.active_addrs.erase(addr);
    t.events.push_back("deregister");
}

struct socket *trackedSocket(
    int domain,
    int type,
    int protocol,
    RTC::SctpAssociation::UsrSctpOps::ReceiveCb receive_cb,
    RTC::SctpAssociation::UsrSctpOps::SendCb send_cb,
    uint32_t sb_threshold,
    void *ulp_info) {
    auto &t = sctpFaultTracker();
    SctpCtorFaultTracker::FailStage stage;
    {
        lock_guard<mutex> lock(t.mtx);
        ++t.socket_calls;
        stage = t.fail_stage;
        t.events.push_back("socket");
    }
    if (stage == SctpCtorFaultTracker::FailStage::SOCKET) {
        errno = ENOMEM;
        return nullptr;
    }
    struct socket *sock = t.real_ops.socket(domain, type, protocol, receive_cb, send_cb, sb_threshold, ulp_info);
    if (sock != nullptr) {
        lock_guard<mutex> lock(t.mtx);
        t.active_sockets.insert(sock);
    }
    return sock;
}

int trackedSetUlpInfo(struct socket *sock, void *ulp_info) {
    auto &t = sctpFaultTracker();
    int ret = t.real_ops.set_ulpinfo(sock, ulp_info);
    if (ulp_info == nullptr) {
        lock_guard<mutex> lock(t.mtx);
        ++t.clear_ulpinfo_calls;
        t.events.push_back("clear_ulpinfo");
    }
    return ret;
}

int trackedSetsockopt(
    struct socket *sock, int level, int option_name, const void *option_value, socklen_t option_len) {
    auto &t = sctpFaultTracker();
    SctpCtorFaultTracker::FailStage stage;
    {
        lock_guard<mutex> lock(t.mtx);
        stage = t.fail_stage;
    }
    if (stage == SctpCtorFaultTracker::FailStage::SETSOCKOPT_INITMSG
        && level == IPPROTO_SCTP && option_name == SCTP_INITMSG) {
        errno = EINVAL;
        return -1;
    }
    return t.real_ops.setsockopt(sock, level, option_name, option_value, option_len);
}

int trackedBind(struct socket *sock, struct sockaddr *name, socklen_t namelen) {
    auto &t = sctpFaultTracker();
    SctpCtorFaultTracker::FailStage stage;
    {
        lock_guard<mutex> lock(t.mtx);
        stage = t.fail_stage;
    }
    if (stage == SctpCtorFaultTracker::FailStage::BIND) {
        errno = EADDRINUSE;
        return -1;
    }
    return t.real_ops.bind(sock, name, namelen);
}

void trackedClose(struct socket *sock) {
    auto &t = sctpFaultTracker();
    t.real_ops.close(sock);
    lock_guard<mutex> lock(t.mtx);
    ++t.close_calls;
    t.active_sockets.erase(sock);
    t.events.push_back("close");
}

struct ScopedUsrSctpFaultGuard {
    explicit ScopedUsrSctpFaultGuard(SctpCtorFaultTracker::FailStage stage) {
        auto &t = sctpFaultTracker();
        t.reset(stage);
        RTC::SctpAssociation::UsrSctpOps ops = RTC::SctpAssociation::GetDefaultUsrSctpOps();
        ops.register_address = trackedRegisterAddress;
        ops.deregister_address = trackedDeregisterAddress;
        ops.socket = trackedSocket;
        ops.set_ulpinfo = trackedSetUlpInfo;
        ops.setsockopt = trackedSetsockopt;
        ops.bind = trackedBind;
        ops.close = trackedClose;
        RTC::SctpAssociation::SetUsrSctpOpsForTest(&ops);
    }
    ~ScopedUsrSctpFaultGuard() {
        RTC::SctpAssociation::SetUsrSctpOpsForTest(nullptr);
    }
};
#endif

void testSctpConstructorFailureCleanupAndDtlsFailed() {
#ifdef ENABLE_SCTP
    auto poller = EventPollerPool::Instance().getPoller();

    // Case 1: usrsctp_socket() fails right after usrsctp_register_address() ->
    // address must be deregistered and no close/set_ulpinfo attempted on null socket.
    {
        ScopedUsrSctpFaultGuard fault_guard(SctpCtorFaultTracker::FailStage::SOCKET);
        DummySctpListener sctp_listener;
        expectThrows(
            [&]() { RTC::SctpAssociation sctp(&sctp_listener, 16, 16, 1024, true); },
            "SctpAssociation ctor must throw when usrsctp_socket() returns nullptr",
            "MS_THROW_ERROR");
        auto &t = sctpFaultTracker();
        lock_guard<mutex> lock(t.mtx);
        expect(t.register_calls == 1 && t.deregister_calls == 1 && t.active_addrs.empty(),
               "usrsctp_socket() failure must deregister the registered address without leak");
        expect(t.socket_calls == 1 && t.clear_ulpinfo_calls == 0 && t.close_calls == 0 && t.active_sockets.empty(),
               "usrsctp_socket() failure must not close a null socket or leak any socket");
        expect(t.events == vector<string>({ "register", "socket", "deregister" }),
               "usrsctp_socket() failure cleanup event order mismatch");
    }

    // Case 2: Configuration fails AFTER real usrsctp_socket() creation (SCTP_INITMSG setsockopt) ->
    // socket must have ulpinfo cleared and be closed BEFORE deregistering the address.
    {
        ScopedUsrSctpFaultGuard fault_guard(SctpCtorFaultTracker::FailStage::SETSOCKOPT_INITMSG);
        DummySctpListener sctp_listener;
        expectThrows(
            [&]() { RTC::SctpAssociation sctp(&sctp_listener, 16, 16, 1024, true); },
            "SctpAssociation ctor must throw when usrsctp_setsockopt(SCTP_INITMSG) fails",
            "MS_THROW_ERROR");
        auto &t = sctpFaultTracker();
        lock_guard<mutex> lock(t.mtx);
        expect(t.register_calls == 1 && t.deregister_calls == 1 && t.active_addrs.empty(),
               "mid-ctor setsockopt failure must deregister the registered address");
        expect(t.socket_calls == 1 && t.clear_ulpinfo_calls == 1 && t.close_calls == 1 && t.active_sockets.empty(),
               "mid-ctor setsockopt failure must clear ulpinfo and close the created usrsctp socket");
        expect(t.events == vector<string>({ "register", "socket", "clear_ulpinfo", "close", "deregister" }),
               "mid-ctor setsockopt failure must clean up in destructor order: clear_ulpinfo -> close -> deregister");
    }

    // Case 3: End-to-end DTLS handshake where SctpAssociationImp ctor fails at usrsctp_bind() ->
    // neither usrsctp address nor socket is leaked, SRTP/SCTP are rolled back, and DTLS transitions to FAILED.
    {
        ScopedUsrSctpFaultGuard fault_guard(SctpCtorFaultTracker::FailStage::BIND);
        auto peer = TestWebRtcTransport::create(poller, WebRtcTransport::Role::PEER);
        peer->capture_outgoing = true;

        int shutdown_count = 0;
        peer->setOnShutdown([&](const SockException &) { ++shutdown_count; });

        runOnPoller(poller, [&]() {
            deque<MemoryDtlsListener::QueuedPacket> peer_to_transport;
            MemoryDtlsListener client_listener(true, peer_to_transport);
            auto client_dtls = make_shared<RTC::DtlsTransport>(poller, &client_listener);
            auto client_fp = getLocalSha256Fingerprint(client_dtls);

            string answer = peer->getAnswerSdp(
                makeVideoSdp("a=fingerprint:sha-256 " + client_fp.value, "actpass"));
            expect(client_dtls->SetRemoteFingerprint(extractFirstActiveFingerprintFromSdp(answer)),
                   "client DTLS must accept answer fingerprint");

            peer->onIceTransportCompleted();
            client_dtls->Run(RTC::DtlsTransport::Role::CLIENT);
            pumpTransportAndPeerDtls(peer_to_transport, peer, client_dtls);

            expect(peer->getDtlsState() == RTC::DtlsTransport::DtlsState::FAILED,
                   "SctpAssociation ctor failure during OnDtlsTransportConnected must transition DTLS to FAILED");
            expect(shutdown_count >= 1 && peer->isShutdown(),
                   "SctpAssociation ctor failure must shut down WebRtcTransport");
            expect(!peer->hasSrtpSend() && !peer->hasSrtpRecv() && !peer->hasSctp(),
                   "SctpAssociation ctor failure must roll back SRTP and leave _sctp null");

            const uint8_t app_msg[] = "blocked-after-sctp-ctor-failure";
            if (client_dtls->GetState() == RTC::DtlsTransport::DtlsState::CONNECTED) {
                client_dtls->SendApplicationData(app_msg, sizeof(app_msg) - 1);
                pumpTransportAndPeerDtls(peer_to_transport, peer, client_dtls);
            }
            expect(peer->getDtlsState() == RTC::DtlsTransport::DtlsState::FAILED,
                   "FAILED DTLS transport must remain FAILED after subsequent packets");
        });

        destroyTransportOnPoller(poller, peer);

        auto &t = sctpFaultTracker();
        lock_guard<mutex> lock(t.mtx);
        expect(t.register_calls == 1 && t.deregister_calls == 1 && t.active_addrs.empty(),
               "end-to-end SctpAssociation bind failure must not leak registered usrsctp address");
        expect(t.socket_calls == 1 && t.clear_ulpinfo_calls == 1 && t.close_calls == 1 && t.active_sockets.empty(),
               "end-to-end SctpAssociation bind failure must not leak usrsctp socket");
        expect(t.events == vector<string>({ "register", "socket", "clear_ulpinfo", "close", "deregister" }),
               "end-to-end SctpAssociation bind failure must clean up in exact destructor order");
    }
#endif
}

void testSetOriginRtpSdpPreservesPortZeroRtspExtmap() {
    auto poller = EventPollerPool::Instance().getPoller();
    auto peer = TestWebRtcTransport::create(poller, WebRtcTransport::Role::PEER);
    peer->capture_outgoing = true;

    runOnPoller(poller, [&]() {
        deque<MemoryDtlsListener::QueuedPacket> peer_to_transport;
        MemoryDtlsListener client_listener(true, peer_to_transport);
        auto client_dtls = make_shared<RTC::DtlsTransport>(poller, &client_listener);
        auto client_fp = getLocalSha256Fingerprint(client_dtls);

        // Browser offer:
        // - Rejected WebRTC m=audio 0 (with extmap:1) must still be skipped during WebRTC negotiation.
        // - Active WebRTC m=video 9 negotiates abs-send-time=7 and toffset=9.
        string browser_offer =
            "v=0\r\n"
            "o=- 100 2 IN IP4 127.0.0.1\r\n"
            "s=-\r\n"
            "t=0 0\r\n"
            "a=group:BUNDLE 1\r\n"
            "a=msid-semantic: WMS\r\n"
            "m=audio 0 UDP/TLS/RTP/SAVPF 111\r\n"
            "a=mid:0\r\n"
            "a=extmap:1 urn:ietf:params:rtp-hdrext:ssrc-audio-level\r\n"
            "m=video 9 UDP/TLS/RTP/SAVPF 96\r\n"
            "c=IN IP4 0.0.0.0\r\n"
            "a=ice-ufrag:remoteUfrag\r\n"
            "a=ice-pwd:remotePassword1234567890\r\n"
            "a=fingerprint:sha-256 " + client_fp.value + "\r\n"
            "a=setup:actpass\r\n"
            "a=mid:1\r\n"
            "a=sendrecv\r\n"
            "a=rtcp-mux\r\n"
            "a=extmap:7 http://www.webrtc.org/experiments/rtp-hdrext/abs-send-time\r\n"
            "a=extmap:9 urn:ietf:params:rtp-hdrext:toffset\r\n"
            "a=rtpmap:96 H264/90000\r\n"
            "a=fmtp:96 level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=42e01f\r\n"
            "a=ssrc:12345678 cname:test-cname\r\n";

        string answer = peer->getAnswerSdp(browser_offer);
        expect(client_dtls->SetRemoteFingerprint(extractFirstActiveFingerprintFromSdp(answer)),
               "client DTLS must accept answer fingerprint");

        peer->onIceTransportCompleted();
        client_dtls->Run(RTC::DtlsTransport::Role::CLIENT);
        pumpTransportAndPeerDtls(peer_to_transport, peer, client_dtls);

        expect(peer->getDtlsState() == RTC::DtlsTransport::DtlsState::CONNECTED,
               "peer DTLS must reach CONNECTED for setOriginRtpSdp extmap remapping test");
        expect(peer->getExtContext().getExtId(RtpExtType::ssrc_audio_level) == -1,
               "rejected WebRTC m=audio 0 extmap must remain excluded from negotiated _rtp_ext_ctx");
        expect(peer->getExtContext().getExtId(RtpExtType::abs_send_time) == 7,
               "negotiated browser abs-send-time extmap ID must be 7");
        expect(peer->getExtContext().getExtId(RtpExtType::toffset) == 9,
               "negotiated browser toffset extmap ID must be 9");

        // RTSP source SDP (DefaultSdp style) carries port=0 placeholder with different extmap IDs (2 and 4).
        string rtsp_origin_sdp =
            "v=0\r\n"
            "o=- 0 0 IN IP4 0.0.0.0\r\n"
            "s=Streamed by ZLMediaKit\r\n"
            "c=IN IP4 0.0.0.0\r\n"
            "t=0 0\r\n"
            "a=range:npt=now-\r\n"
            "a=control:*\r\n"
            "m=video 0 RTP/AVP 96\r\n"
            "a=rtpmap:96 H264/90000\r\n"
            "a=extmap:2 http://www.webrtc.org/experiments/rtp-hdrext/abs-send-time\r\n"
            "a=extmap:4 urn:ietf:params:rtp-hdrext:toffset\r\n"
            "a=control:trackID=0\r\n";

        peer->setOriginRtpSdp(rtsp_origin_sdp);

        // Build an RTP packet carrying RTSP source extension IDs 2 and 4.
        RtpExtBuilder ext_builder(false);
        const uint8_t abs_send_time_bytes[3] = { 0x12, 0x34, 0x56 };
        const uint8_t toffset_bytes[3] = { 0xAB, 0xCD, 0xEF };
        ext_builder.appendExt(
            2, reinterpret_cast<const char *>(abs_send_time_bytes), static_cast<uint8_t>(sizeof(abs_send_time_bytes)));
        ext_builder.appendExt(
            4, reinterpret_cast<const char *>(toffset_bytes), static_cast<uint8_t>(sizeof(toffset_bytes)));
        ext_builder.build();
        const string &ext_wire = ext_builder.buffer();

        const uint8_t payload[4] = { 0x65, 0x88, 0x84, 0x00 };
        const size_t rtp_len = RtpPacket::kRtpHeaderSize + ext_wire.size() + sizeof(payload);
        auto pkt = RtpPacket::create();
        pkt->setCapacity(RtpPacket::kRtpTcpHeaderSize + rtp_len);
        pkt->setSize(RtpPacket::kRtpTcpHeaderSize + rtp_len);
        memset(pkt->data(), 0, pkt->size());

        uint8_t *rtp_bytes = reinterpret_cast<uint8_t *>(pkt->data()) + RtpPacket::kRtpTcpHeaderSize;
        rtp_bytes[0] = 0x90; // V=2, P=0, X=1, CC=0
        rtp_bytes[1] = 96;   // M=0, PT=96
        rtp_bytes[2] = 0x00;
        rtp_bytes[3] = 0x01; // seq=1
        rtp_bytes[4] = 0x00;
        rtp_bytes[5] = 0x01;
        rtp_bytes[6] = 0x5F;
        rtp_bytes[7] = 0x90; // timestamp=90000
        rtp_bytes[8] = 0x11;
        rtp_bytes[9] = 0x22;
        rtp_bytes[10] = 0x33;
        rtp_bytes[11] = 0x44; // ssrc
        memcpy(rtp_bytes + RtpPacket::kRtpHeaderSize, ext_wire.data(), ext_wire.size());
        memcpy(rtp_bytes + RtpPacket::kRtpHeaderSize + ext_wire.size(), payload, sizeof(payload));

        pkt->type = TrackVideo;
        pkt->sample_rate = 90000;
        pkt->ntp_stamp = 0;

        peer->outgoing_packets.clear();
        peer->onSendRtp(pkt, true);
        expect(peer->outgoing_packets.size() == 1,
               "onSendRtp must emit one encrypted SRTP packet");

        vector<uint8_t> srtp_pkt = peer->outgoing_packets.front();
        RTC::SrtpSession client_srtp_recv(
            RTC::SrtpSession::Type::INBOUND,
            client_listener.crypto_suite,
            client_listener.srtp_remote_key.data(),
            client_listener.srtp_remote_key.size());
        int decrypted_len = static_cast<int>(srtp_pkt.size());
        expect(client_srtp_recv.DecryptSrtp(srtp_pkt.data(), &decrypted_len),
               "client SRTP session must decrypt outgoing RTP packet");

        const auto *decrypted_hdr = reinterpret_cast<const RtpHeader *>(srtp_pkt.data());
        auto remapped_exts = RtpExt::getExtValue(decrypted_hdr, static_cast<size_t>(decrypted_len));
        expect(remapped_exts.find(2) == remapped_exts.end() && remapped_exts.find(4) == remapped_exts.end(),
               "source RTSP extmap IDs 2 and 4 must be remapped away");

        auto it_abs = remapped_exts.find(7);
        expect(it_abs != remapped_exts.end()
                   && it_abs->second.size() == sizeof(abs_send_time_bytes)
                   && memcmp(it_abs->second.data(), abs_send_time_bytes, sizeof(abs_send_time_bytes)) == 0,
               "abs-send-time from port=0 RTSP source SDP must remap from ID 2 to browser-negotiated ID 7");

        auto it_toff = remapped_exts.find(9);
        expect(it_toff != remapped_exts.end()
                   && it_toff->second.size() == sizeof(toffset_bytes)
                   && memcmp(it_toff->second.data(), toffset_bytes, sizeof(toffset_bytes)) == 0,
               "toffset from port=0 RTSP source SDP must remap from ID 4 to browser-negotiated ID 9");
    });

    destroyTransportOnPoller(poller, peer);
}

} // namespace

int main() {
    Logger::Instance().add(std::make_shared<ConsoleChannel>("stdout", LError));
    try {
        testMsAssertThrows();
        testFingerprintValidation();
        testSdpFingerprintRejectionAndAcceptance();
        testNullSctpAndUnconnectedDtlsAppDataDrop();
        testInMemoryDtlsHandshakeBoundsAndLegitFlow();
        testOnDtlsTransportConnectedFailureTransitionsToFailed();
        testSessionFingerprintInheritedByRejectedMedia();
        testMinimalRejectedRtpMediaSection();
        testOnlyDatachannelWithRejectedRtpMedia();
        testSctpConstructorFailureCleanupAndDtlsFailed();
        testSetOriginRtpSdpPreservesPortZeroRtspExtmap();
        cout << "test_webrtc_dtls_sctp_bounds passed" << endl;
        return 0;
    } catch (const exception &ex) {
        cerr << "test_webrtc_dtls_sctp_bounds failed: " << ex.what() << endl;
        return EXIT_FAILURE;
    }
}
