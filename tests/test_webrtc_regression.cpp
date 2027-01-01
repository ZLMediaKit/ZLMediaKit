/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#include "Common/Parser.h"
#include "Common/strCoding.h"
#include "Http/HttpClient.h"
#include "Network/Socket.h"
#include "Poller/EventPoller.h"
#include "../webrtc/IceTransport.hpp"
#include "../webrtc/Sdp.h"

using namespace std;
using namespace mediakit;

namespace {

void expect(bool cond, const string &msg) {
    if (!cond) {
        throw runtime_error(msg);
    }
}

string makeBundleOnlyDatachannelOffer() {
    return
        "v=0\r\n"
        "o=- 0 0 IN IP4 127.0.0.1\r\n"
        "s=-\r\n"
        "t=0 0\r\n"
        "a=group:BUNDLE 0\r\n"
        "a=msid-semantic: WMS\r\n"
        "m=application 0 UDP/DTLS/SCTP webrtc-datachannel\r\n"
        "c=IN IP4 0.0.0.0\r\n"
        "a=ice-ufrag:remoteUfrag\r\n"
        "a=ice-pwd:remotePassword1234567890\r\n"
        "a=fingerprint:sha-256 "
        "00:11:22:33:44:55:66:77:88:99:AA:BB:CC:DD:EE:FF:"
        "00:11:22:33:44:55:66:77:88:99:AA:BB:CC:DD:EE:FF\r\n"
        "a=setup:actpass\r\n"
        "a=mid:0\r\n"
        "a=bundle-only\r\n"
        "a=sctp-port:5000\r\n";
}

void testBundleOnlyDatachannelAnswer() {
    RtcSession offer;
    offer.loadFrom(makeBundleOnlyDatachannelOffer());
    offer.checkValid();

    expect(offer.media.size() == 1, "offer should contain a single application m-line");
    expect(offer.media[0].bundle_only, "offer application m-line should preserve a=bundle-only");

    SdpAttrFingerprint local_fingerprint;
    local_fingerprint.algorithm = "sha-256";
    local_fingerprint.hash =
        "FF:EE:DD:CC:BB:AA:99:88:77:66:55:44:33:22:11:00:"
        "FF:EE:DD:CC:BB:AA:99:88:77:66:55:44:33:22:11:00";

    RtcConfigure configure;
    configure.setDefaultSetting("localUfrag", "localPassword1234567890", RtpDirection::sendrecv, local_fingerprint);

    auto answer = configure.createAnswer(offer);
    expect(answer != nullptr, "createAnswer should return a session");
    expect(answer->media.size() == 1, "answer should contain a single application m-line");

#ifdef ENABLE_SCTP
    answer->checkValid();
    expect(answer->media[0].port == 9, "bundle-only application m-line should use port 9 in answer");
    expect(answer->group.mids.size() == 1 && answer->group.mids[0] == "0",
           "accepted bundle-only application m-line should remain in group:BUNDLE");
#else
    expect(answer->media[0].port == 0, "application m-line should stay rejected when SCTP is disabled");
#endif
}

void testDeleteWebrtcLocationQueryRoundTrip() {
    const string raw_id = "Ab+/9";
    const string raw_token = "token+/9";

    HttpArgs args;
    args["id"] = raw_id;
    args["token"] = raw_token;
    auto query = args.make();

    expect(query.find("id=Ab%2B%2F9") != string::npos, "id should be URL-encoded in delete_webrtc query");
    expect(query.find("token=token%2B%2F9") != string::npos,
           "token should be URL-encoded in delete_webrtc query");

    auto parsed = Parser::parseArgs(query);
    expect(strCoding::UrlDecodeComponent(parsed["id"]) == raw_id, "encoded id should round-trip through query parsing");
    expect(strCoding::UrlDecodeComponent(parsed["token"]) == raw_token,
           "encoded token should round-trip through query parsing");
}

// issue #4863 中真实摄像机的 DESCRIBE SDP：a=fmtp:96 只有 payload type、没有参数
// The real camera DESCRIBE SDP from issue #4863, whose a=fmtp:96 has no parameters at all
string makeCameraSdpWithoutFmtpParams() {
    return
        "v=0\r\n"
        "o=- 1109162014219182 1109162014219192 IN IP4 127.0.0.1\r\n"
        "s=Media Presentation\r\n"
        "c=IN IP4 0.0.0.0\r\n"
        "t=0 0\r\n"
        "a=range:npt=now-\r\n"
        "m=video 0 RTP/AVP 96\r\n"
        "a=rtpmap:96 H264/90000\r\n"
        "a=fmtp:96\r\n"
        "a=control:trackID=1\r\n";
}

// 源流 SDP 中 a=fmtp:<pt> 不带参数(部分摄像机/NVR 的 SDP 如此)时，应视为没有 fmtp 参数，而不是解析失败
// a=fmtp:<pt> without parameters (as some cameras/NVRs write it) means "no fmtp" rather than a parse error
void testFmtpWithoutParameters() {
    RtcSession session;
    session.loadFrom(makeCameraSdpWithoutFmtpParams());

    auto media = session.getMedia(TrackType::TrackVideo);
    expect(media != nullptr, "video m-line should be parsed");
    expect(media->plan.size() == 1, "video m-line should have one codec plan");
    expect(media->plan[0].pt == 96, "payload type should be 96");
    expect(media->plan[0].codec == "H264", "codec should be H264");
    expect(media->plan[0].fmtp.empty(), "a=fmtp without parameters should yield an empty fmtp map");

    // 带参数的 fmtp 行为必须保持不变
    // fmtp with parameters must keep working as before
    RtcSession with_params;
    with_params.loadFrom(
        "v=0\r\no=- 1 2 IN IP4 127.0.0.1\r\ns=-\r\nt=0 0\r\n"
        "m=video 0 RTP/AVP 96\r\na=rtpmap:96 H264/90000\r\n"
        "a=fmtp:96 packetization-mode=1;profile-level-id=420029\r\n");

    auto media2 = with_params.getMedia(TrackType::TrackVideo);
    expect(media2 != nullptr, "video m-line should be parsed");
    expect(media2->plan.size() == 1, "video m-line should have one codec plan");
    expect(media2->plan[0].fmtp.size() == 2, "two fmtp parameters should be kept");
    expect(media2->plan[0].getFmtp("packetization-mode") == "1", "packetization-mode should be kept");
    expect(media2->plan[0].getFmtp("profile-level-id") == "420029", "profile-level-id should be kept");
}

// 浏览器侧 offer(只保留 H264 视频)，用于校验摄像机流仍能协商出视频
// Browser side offer (H264 video only), to check the camera stream still negotiates a video track
string makeBrowserVideoOffer() {
    return
        "v=0\r\n"
        "o=- 0 0 IN IP4 127.0.0.1\r\n"
        "s=-\r\n"
        "t=0 0\r\n"
        "a=group:BUNDLE 0\r\n"
        "m=video 9 UDP/TLS/RTP/SAVPF 96\r\n"
        "c=IN IP4 0.0.0.0\r\n"
        "a=ice-ufrag:remoteUfrag\r\n"
        "a=ice-pwd:remotePassword1234567890\r\n"
        "a=fingerprint:sha-256 "
        "00:11:22:33:44:55:66:77:88:99:AA:BB:CC:DD:EE:FF:"
        "00:11:22:33:44:55:66:77:88:99:AA:BB:CC:DD:EE:FF\r\n"
        "a=setup:actpass\r\n"
        "a=mid:0\r\n"
        "a=recvonly\r\n"
        "a=rtcp-mux\r\n"
        "a=rtpmap:96 H264/90000\r\n"
        "a=fmtp:96 level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=42e01f\r\n";
}

// 摄像机流(fmtp 无参数)作为播放源时，仍应协商出 H264 视频，而不是直接失败
// A camera stream whose fmtp has no parameters should still negotiate H264 video instead of failing
void testPlayCameraStreamWithoutFmtpParams() {
    SdpAttrFingerprint local_fingerprint;
    local_fingerprint.algorithm = "sha-256";
    local_fingerprint.hash =
        "FF:EE:DD:CC:BB:AA:99:88:77:66:55:44:33:22:11:00:"
        "FF:EE:DD:CC:BB:AA:99:88:77:66:55:44:33:22:11:00";

    RtcConfigure configure;
    configure.setDefaultSetting("localUfrag", "localPassword1234567890", RtpDirection::sendrecv, local_fingerprint);
    configure.setPlayRtspInfo(makeCameraSdpWithoutFmtpParams());

    RtcSession offer;
    offer.loadFrom(makeBrowserVideoOffer());

    auto answer = configure.createAnswer(offer);
    expect(answer != nullptr, "answer should be created for a camera stream without fmtp parameters");

    auto video = answer->getMedia(TrackType::TrackVideo);
    expect(video != nullptr, "answer should keep the video m-line");
    expect(!video->plan.empty(), "answer should select one codec plan");
    expect(video->plan[0].codec == "H264", "answer should select H264");
}

class TestIceAgent : public RTC::IceAgent {
public:
    explicit TestIceAgent(const toolkit::EventPoller::Ptr &poller)
        : IceAgent(nullptr, Implementation::Full, Role::Controlling, "localUfrag", "localPassword1234567890", poller) {}

    using IceAgent::createSocket;
    using IceAgent::processResponse;
    using IceAgent::sendRequest;

    void sendSocketData(const toolkit::Buffer::Ptr &, const Pair::Ptr &, bool) override {}
};

// 打开udp socket失败时应抛出异常，不能返回端口为0的socket
// An exception should be thrown if the udp socket can not be opened, instead of returning a socket with port 0
void testIceOpenSocketFailed() {
    auto poller = toolkit::EventPollerPool::Instance().getPoller();
    bool opened = false;
    bool failed = false;
    poller->sync([&]() {
        auto agent = make_shared<TestIceAgent>(poller);
        auto udp = RTC::CandidateTuple::TransportType::UDP;
        opened = agent->createSocket(udp, "127.0.0.1", 9000, "127.0.0.1")->get_local_port() != 0;
        try {
            // 本机没有该地址，绑定失败
            // The host does not have this address, so binding fails
            agent->createSocket(udp, "127.0.0.1", 9000, "192.0.2.1");
        } catch (const exception &) {
            failed = true;
        }
    });
    expect(opened, "the udp socket should be opened");
    expect(failed, "a socket that can not be opened should not be returned");
}

// transaction id 是可能含有 0 的随机字节，每个请求都必须收到自己的响应
// A transaction id is random bytes that may contain zeros, every request must get its own response
void testIceTransactionIdWithZeroByte() {
    using RTC::StunPacket;
    const string password = "peerPassword1234567890";
    auto agent = make_shared<TestIceAgent>(toolkit::EventPollerPool::Instance().getPoller());
    string answered;
    vector<StunPacket::Ptr> responses;
    for (const char *id : { "\0aaaaaaaaaaa", "\0bbbbbbbbbbb" }) {
        auto request = make_shared<StunPacket>(StunPacket::Class::REQUEST, StunPacket::Method::BINDING, id);
        request->setPeerPassword(password);
        agent->sendRequest(request, nullptr, [&answered, id](const StunPacket::Ptr &, const RTC::IceTransport::Pair::Ptr &) { answered += id[1]; });

        auto response = request->createSuccessResponse();
        response->setPassword(password);
        response->serialize();
        responses.emplace_back(StunPacket::parse((const uint8_t *)response->data(), response->size()));
    }
    // 响应的到达顺序与请求相反
    // The responses arrive in the reverse order of the requests
    agent->processResponse(responses[1], nullptr);
    agent->processResponse(responses[0], nullptr);
    expect(answered == "ba", "every STUN request should get its own response");
}

} // namespace

int main() {
    toolkit::Logger::Instance().setWriter(std::make_shared<toolkit::AsyncLogWriter>());
    try {
        testBundleOnlyDatachannelAnswer();
        testDeleteWebrtcLocationQueryRoundTrip();
        testFmtpWithoutParameters();
        testPlayCameraStreamWithoutFmtpParams();
        testIceOpenSocketFailed();
        testIceTransactionIdWithZeroByte();
        cout << "test_webrtc_regression passed" << endl;
        return 0;
    } catch (const exception &ex) {
        cerr << "test_webrtc_regression failed: " << ex.what() << endl;
        return EXIT_FAILURE;
    }
}
