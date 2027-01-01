/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "Common/config.h"
#include "Common/MediaSource.h"
#include "Poller/EventPoller.h"
#include "Rtsp/RtspMediaSourceImp.h"
#include "Util/NoticeCenter.h"
#include "Util/logger.h"
#include "../webrtc/RtpExt.h"
#include "../webrtc/Sdp.h"
#include "../webrtc/WebRtcPusher.h"
#include "../webrtc/WebRtcTransport.h"

using namespace std;
using namespace toolkit;
using namespace mediakit;

namespace {

const string kTestSha256Fp =
    "F1:30:4D:FE:6B:9A:BE:B4:31:65:30:C1:67:87:2F:74:"
    "23:7A:06:31:B0:49:DE:44:53:69:27:30:86:1F:E0:6C";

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
void expectThrows(Fn fn, const string &msg) {
    bool threw = false;
    try {
        fn();
    } catch (const exception &) {
        threw = true;
    }
    expect(threw, msg);
}

struct NoticeListenerGuard {
    explicit NoticeListenerGuard(void *t, const string &ev = Broadcast::kBroadcastMediaPublish)
        : tag(t)
        , event(ev) {}
    ~NoticeListenerGuard() {
        NoticeCenter::Instance().delListener(tag, event);
    }
    void *tag;
    string event;
};

ProtocolOption makeNoDiskOption() {
    ProtocolOption opt;
    opt.enable_hls = false;
    opt.enable_hls_fmp4 = false;
    opt.enable_mp4 = false;
    opt.enable_rtmp = false;
    opt.enable_ts = false;
    opt.enable_fmp4 = false;
    opt.enable_rtsp = true;
    opt.continue_push_ms = 0;
    return opt;
}

vector<uint8_t> buildRtpPacket(
    uint8_t pt,
    uint16_t seq,
    uint32_t stamp,
    uint32_t ssrc,
    const string &mid,
    const string &rid,
    bool is_repaired_rid,
    bool two_byte_ext,
    const vector<uint8_t> &payload) {
    const bool has_ext = (!mid.empty() || !rid.empty());
    string ext_bytes;
    if (has_ext) {
        RtpExtBuilder builder(two_byte_ext);
        if (!mid.empty()) {
            builder.appendExt(4, mid.data(), static_cast<uint8_t>(mid.size()));
        }
        if (!rid.empty()) {
            const uint8_t rid_ext_id = is_repaired_rid ? 6 : 5;
            builder.appendExt(rid_ext_id, rid.data(), static_cast<uint8_t>(rid.size()));
        }
        builder.build();
        ext_bytes = builder.buffer();
    }

    vector<uint8_t> pkt(12 + ext_bytes.size() + payload.size(), 0);
    pkt[0] = static_cast<uint8_t>(0x80 | (has_ext ? 0x10 : 0x00));
    pkt[1] = static_cast<uint8_t>(pt & 0x7F);
    const uint16_t net_seq = htons(seq);
    const uint32_t net_stamp = htonl(stamp);
    const uint32_t net_ssrc = htonl(ssrc);
    memcpy(pkt.data() + 2, &net_seq, 2);
    memcpy(pkt.data() + 4, &net_stamp, 4);
    memcpy(pkt.data() + 8, &net_ssrc, 4);
    if (!ext_bytes.empty()) {
        memcpy(pkt.data() + 12, ext_bytes.data(), ext_bytes.size());
    }
    if (!payload.empty()) {
        memcpy(pkt.data() + 12 + ext_bytes.size(), payload.data(), payload.size());
    }
    return pkt;
}

string makeOfferSdp(bool enable_simulcast, const string &extra_video_attrs = "") {
    string sdp =
        "v=0\r\n"
        "o=- 1520777 2 IN IP4 127.0.0.1\r\n"
        "s=-\r\n"
        "t=0 0\r\n"
        "a=group:BUNDLE 0 1\r\n"
        "a=extmap-allow-mixed\r\n"
        "a=msid-semantic: WMS\r\n"
        "m=audio 9 UDP/TLS/RTP/SAVPF 111 63\r\n"
        "c=IN IP4 0.0.0.0\r\n"
        "a=ice-ufrag:ufragA\r\n"
        "a=ice-pwd:passwordA123456789012345\r\n"
        "a=fingerprint:sha-256 " + kTestSha256Fp + "\r\n"
        "a=setup:actpass\r\n"
        "a=mid:0\r\n"
        "a=extmap:4 urn:ietf:params:rtp-hdrext:sdes:mid\r\n"
        "a=extmap:5 urn:ietf:params:rtp-hdrext:sdes:rtp-stream-id\r\n"
        "a=extmap:6 urn:ietf:params:rtp-hdrext:sdes:repaired-rtp-stream-id\r\n"
        "a=sendonly\r\n"
        "a=rtcp-mux\r\n"
        "a=rtpmap:111 opus/48000/2\r\n"
        "a=rtpmap:63 red/48000/2\r\n"
        "a=ssrc:10001 cname:audio-cname\r\n"
        "m=video 9 UDP/TLS/RTP/SAVPF 96 97\r\n"
        "c=IN IP4 0.0.0.0\r\n"
        "a=ice-ufrag:ufragA\r\n"
        "a=ice-pwd:passwordA123456789012345\r\n"
        "a=fingerprint:sha-256 " + kTestSha256Fp + "\r\n"
        "a=setup:actpass\r\n"
        "a=mid:1\r\n"
        "a=extmap:4 urn:ietf:params:rtp-hdrext:sdes:mid\r\n"
        "a=extmap:5 urn:ietf:params:rtp-hdrext:sdes:rtp-stream-id\r\n"
        "a=extmap:6 urn:ietf:params:rtp-hdrext:sdes:repaired-rtp-stream-id\r\n"
        "a=sendonly\r\n"
        "a=rtcp-mux\r\n"
        "a=rtpmap:96 H264/90000\r\n"
        "a=fmtp:96 level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=42e01f\r\n"
        "a=rtpmap:97 rtx/90000\r\n"
        "a=fmtp:97 apt=96\r\n";

    if (enable_simulcast) {
        sdp +=
            "a=rid:q send\r\n"
            "a=rid:h send\r\n"
            "a=rid:f send\r\n"
            "a=simulcast:send q;h;f\r\n";
    } else if (extra_video_attrs.empty()) {
        sdp += "a=ssrc:20001 cname:video-cname\r\n";
    }
    sdp += extra_video_attrs;
    return sdp;
}

class InspectableWebRtcTransport : public WebRtcTransportImp {
public:
    using Ptr = shared_ptr<InspectableWebRtcTransport>;

    static Ptr create(const EventPoller::Ptr &poller, RtpDirection video_dir = RtpDirection::recvonly) {
        Ptr ret(new InspectableWebRtcTransport(poller, video_dir), [](InspectableWebRtcTransport *ptr) {
            ptr->onDestory();
            delete ptr;
        });
        ret->setRole(WebRtcTransport::Role::PEER);
        ret->onCreate();
        return ret;
    }

    using WebRtcTransportImp::onStartWebRTC;
    using WebRtcTransportImp::onRtp;
    using WebRtcTransportImp::onShutdown;

    map<string, size_t> sorted_rtp_by_rid;
    map<pair<string, string>, size_t> sorted_rtp_by_mid_rid;
    map<string, MediaTrack *> observed_tracks_by_mid;

protected:
    InspectableWebRtcTransport(const EventPoller::Ptr &poller, RtpDirection video_dir)
        : WebRtcTransportImp(poller)
        , _video_dir(video_dir) {}

    void onRtcConfigure(RtcConfigure &configure) const override {
        WebRtcTransportImp::onRtcConfigure(configure);
        configure.audio.direction = RtpDirection::recvonly;
        configure.video.direction = _video_dir;
    }

    RtpDirection _video_dir;

    void onSendSockData(Buffer::Ptr, bool, const IceTransport::Pair::Ptr &) override {}

    void onRecvRtp(MediaTrack &track, const string &rid, RtpPacket::Ptr) override {
        ++sorted_rtp_by_rid[rid];
        if (track.media) {
            observed_tracks_by_mid[track.media->mid] = &track;
            ++sorted_rtp_by_mid_rid[make_pair(track.media->mid, rid)];
        }
    }
};

class TestableWebRtcPusher : public WebRtcPusher {
public:
    using Ptr = shared_ptr<TestableWebRtcPusher>;

    static Ptr createTestable(
        const EventPoller::Ptr &poller,
        const RtspMediaSource::Ptr &src,
        const shared_ptr<void> &ownership,
        const MediaInfo &info,
        const ProtocolOption &option) {
        Ptr ret(new TestableWebRtcPusher(poller, src, ownership, info, option), [](TestableWebRtcPusher *ptr) {
            ptr->onDestory();
            delete ptr;
        });
        ret->setRole(WebRtcTransport::Role::PEER);
        ret->setSignalingProtocols(WebRtcTransport::SignalingProtocols::WHEP_WHIP);
        ret->onCreate();
        return ret;
    }

    using WebRtcPusher::onStartWebRTC;
    using WebRtcTransportImp::onRtp;
    using WebRtcPusher::onShutdown;

protected:
    TestableWebRtcPusher(
        const EventPoller::Ptr &poller,
        const RtspMediaSource::Ptr &src,
        const shared_ptr<void> &ownership,
        const MediaInfo &info,
        const ProtocolOption &option)
        : WebRtcPusher(poller, src, ownership, info, option) {}

    void onSendSockData(Buffer::Ptr, bool, const IceTransport::Pair::Ptr &) override {}
};

template <typename TransportPtr>
void shutdownTransportOnPoller(const EventPoller::Ptr &poller, TransportPtr &transport) {
    weak_ptr<WebRtcTransportImp> weak_t = transport;
    runOnPoller(poller, [&]() {
        if (transport) {
            transport->onShutdown(SockException(Err_shutdown, "test done"));
            transport.reset();
        }
    });
    runOnPoller(poller, []() {});
    expect(weak_t.expired(), "WebRtcTransportImp instance must be released cleanly");
}

void testRidCharsetAndSdpBounds() {
    // 1. RFC 8851 syntax and length validation.
    expect(RtpExtContext::isValidRid("q"), "single alpha rid must be valid");
    expect(RtpExtContext::isValidRid("layer_0-high"), "alphanumeric + _/- rid must be valid");
    expect(RtpExtContext::isValidRid(string(RtpExtContext::kMaxRidSize, 'a')), "max-length rid must be valid");

    expect(!RtpExtContext::isValidRid(""), "empty rid must be invalid");
    expect(!RtpExtContext::isValidRid(string(RtpExtContext::kMaxRidSize + 1, 'a')), "oversized rid must be invalid");
    expect(!RtpExtContext::isValidRid("../evil"), "path traversal ../ rid must be invalid");
    expect(!RtpExtContext::isValidRid(".."), ".. rid must be invalid");
    expect(!RtpExtContext::isValidRid("a.b"), "dot in rid must be invalid");
    expect(!RtpExtContext::isValidRid("a/b"), "slash in rid must be invalid");
    expect(!RtpExtContext::isValidRid("a\\b"), "backslash in rid must be invalid");
    expect(!RtpExtContext::isValidRid("a b"), "space in rid must be invalid");
    expect(!RtpExtContext::isValidRid("a\tb"), "tab in rid must be invalid");
    expect(!RtpExtContext::isValidRid("a\nb"), "newline in rid must be invalid");
    expect(!RtpExtContext::isValidRid(string("a\0b", 3)), "null byte in rid must be invalid");
    expect(!RtpExtContext::isValidRid("~q"), "paused prefix ~ must not be accepted as raw rid-id");

    // 2. SDP parser must reject malformed/excessive a=rid:, a=simulcast:, and a=ssrc-group:SIM.
    expectThrows(
        []() {
            RtcSession s;
            s.loadFrom(makeOfferSdp(false, "a=rid:../pwn send\r\na=rid:h send\r\na=simulcast:send ../pwn;h\r\n"));
        },
        "SDP must reject path traversal in a=rid:/a=simulcast:");

    expectThrows(
        []() {
            RtcSession s;
            s.loadFrom(makeOfferSdp(false, "a=rid:a/b send\r\na=rid:h send\r\na=simulcast:send a/b;h\r\n"));
        },
        "SDP must reject slash in a=rid:/a=simulcast:");

    expectThrows(
        []() {
            RtcSession s;
            s.loadFrom(makeOfferSdp(false, "a=simulcast:send h;h\r\n"));
        },
        "SDP must reject duplicate rids in a=simulcast:");

    expectThrows(
        []() {
            string many_rids;
            string sim_list;
            for (size_t i = 0; i <= RtpExtContext::kMaxSimulcastRids; ++i) {
                string r = "r" + to_string(i);
                many_rids += "a=rid:" + r + " send\r\n";
                if (i > 0) {
                    sim_list += ";";
                }
                sim_list += r;
            }
            RtcSession s;
            s.loadFrom(makeOfferSdp(false, many_rids + "a=simulcast:send " + sim_list + "\r\n"));
        },
        "SDP must reject simulcast rid count exceeding kMaxSimulcastRids");

    expectThrows(
        []() {
            string ssrcs_lines;
            string sim_group = "a=ssrc-group:SIM";
            for (size_t i = 0; i <= RtpExtContext::kMaxSimulcastRids; ++i) {
                uint32_t id = static_cast<uint32_t>(5000 + i);
                ssrcs_lines += "a=ssrc:" + to_string(id) + " cname:c" + to_string(i) + "\r\n";
                sim_group += " " + to_string(id);
            }
            sim_group += "\r\n";
            RtcSession s;
            s.loadFrom(makeOfferSdp(false, ssrcs_lines + sim_group));
        },
        "SDP must reject a=ssrc-group:SIM exceeding kMaxSimulcastRids");

    // Valid simulcast SDP must still parse cleanly.
    {
        RtcSession valid;
        valid.loadFrom(makeOfferSdp(true));
        valid.checkValid();
        const auto *video = valid.getMedia(TrackVideo);
        expect(video != nullptr && video->rtp_rids.size() == 3, "valid 3-layer simulcast SDP should parse");
    }
}

void testRtpExtAndTrackChannelBounds() {
    auto poller = EventPollerPool::Instance().getPoller();
    const vector<uint8_t> h264_payload = { 0x41, 0x9A, 0x00, 0x01 };
    const vector<uint8_t> rtx_payload = { 0x00, 0x01, 0x41, 0x9A, 0x00, 0x01 };
    const vector<uint8_t> red_audio_payload = { 111, 0xF8, 0xFF, 0xFE }; // F=0 primary block PT=111

    // 1. Non-simulcast session: ANY non-empty rid (RTP, RTX, RED) must be rejected without allocating
    // _ssrc_to_rid or RtpChannel entries, and random SSRCs without rid must NOT bloat _ssrc_to_rid.
    {
        auto transport = InspectableWebRtcTransport::create(poller);
        runOnPoller(poller, [&]() {
            string answer = transport->getAnswerSdp(makeOfferSdp(false));
            expect(!answer.empty(), "non-simulcast answer SDP must succeed");
            transport->onStartWebRTC();

            // Attack A: 150 distinct unnegotiated RIDs on RTP + 150 on RTX.
            for (uint16_t i = 0; i < 150; ++i) {
                auto bad_rtp = buildRtpPacket(
                    96, static_cast<uint16_t>(100 + i), 90000, 20001 + i, "1",
                    "atk" + to_string(i), false, true, h264_payload);
                transport->onRtp(reinterpret_cast<char *>(bad_rtp.data()), bad_rtp.size(), 1000);

                auto bad_rtx = buildRtpPacket(
                    97, static_cast<uint16_t>(500 + i), 90000, 40001 + i, "1",
                    "rtx" + to_string(i), true, true, rtx_payload);
                transport->onRtp(reinterpret_cast<char *>(bad_rtx.data()), bad_rtx.size(), 1000);
            }
            expect(transport->getExtContext().getSsrcRidMapSize() == 0,
                   "non-simulcast _ssrc_to_rid must stay empty under unnegotiated rid flood");
            expect(transport->sorted_rtp_by_rid.empty(),
                   "non-simulcast must drop all packets carrying non-empty rid");

            // Attack B: 120 random SSRCs with empty rid -> _ssrc_to_rid must remain 0 (no operator[] default insert),
            // and only 1 RtpChannel (for "") may exist.
            for (uint16_t i = 0; i < 120; ++i) {
                auto ok_rtp = buildRtpPacket(
                    96, static_cast<uint16_t>(1000 + i), 90000 + i * 3000, 70000 + i, "1",
                    "", false, false, h264_payload);
                transport->onRtp(reinterpret_cast<char *>(ok_rtp.data()), ok_rtp.size(), 1000);
            }
            expect(transport->getExtContext().getSsrcRidMapSize() == 0,
                   "packets without rid extension must never insert empty entries into _ssrc_to_rid");
            expect(transport->sorted_rtp_by_rid.size() == 1 && transport->sorted_rtp_by_rid[""] > 0,
                   "legitimate non-simulcast packets with empty rid must be accepted");
            MediaTrack *vtrack = transport->observed_tracks_by_mid["1"];
            expect(vtrack != nullptr && vtrack->rtp_channel.size() == 1,
                   "non-simulcast video track must allocate exactly 1 RtpChannel");
        });
        shutdownTransportOnPoller(poller, transport);
    }

    // 2. Simulcast session (q;h;f):
    // - RTX before RTP must NOT default-insert nullptr into track->rtp_channel;
    // - Unnegotiated or malformed RIDs and empty RID on simulcast video must be dropped;
    // - Non-simulcast audio m-line (mid=0) must reject video's negotiated rid="q" on RTP and RED;
    // - Rotating 150 SSRCs on valid rid="q" must cap _ssrc_to_rid at kMaxSsrcRidMapSize.
    {
        auto transport = InspectableWebRtcTransport::create(poller);
        runOnPoller(poller, [&]() {
            string answer = transport->getAnswerSdp(makeOfferSdp(true));
            expect(!answer.empty(), "simulcast answer SDP must succeed");
            transport->onStartWebRTC();

            // Send RTX for negotiated "q" BEFORE any RTP for "q", plus unnegotiated RTX "z99".
            {
                auto early_rtx = buildRtpPacket(97, 1, 90000, 31001, "1", "q", true, false, rtx_payload);
                transport->onRtp(reinterpret_cast<char *>(early_rtx.data()), early_rtx.size(), 1000);
                auto unneg_rtx = buildRtpPacket(97, 2, 90000, 31002, "1", "z99", true, false, rtx_payload);
                transport->onRtp(reinterpret_cast<char *>(unneg_rtx.data()), unneg_rtx.size(), 1000);
            }

            // Zero-length two-byte sdes:rtp-stream-id extension (RFC 8852 id=5, len=0) must be dropped cleanly without throwing.
            {
                vector<uint8_t> zero_len_rid_pkt = {
                    0x90, 96, 0x00, 0x05,
                    0x00, 0x01, 0x5F, 0x90,
                    0x00, 0x00, 0x7D, 0x10,
                    0x10, 0x00, 0x00, 0x02,
                    4, 1, '1', 0,
                    5, 0, 0, 0,
                    0x41, 0x9A, 0x00, 0x01
                };
                transport->onRtp(reinterpret_cast<char *>(zero_len_rid_pkt.data()), zero_len_rid_pkt.size(), 1000);
                expect(transport->getExtContext().hasInvalidRid(),
                       "zero-length two-byte sdes:rtp-stream-id extension must be flagged invalid");
                expect(transport->sorted_rtp_by_rid.empty(),
                       "zero-length two-byte sdes:rtp-stream-id packet must be dropped");
            }

            // Send video RTP without rid ("") on simulcast video track -> must be dropped.
            {
                auto no_rid_video = buildRtpPacket(96, 1, 90000, 32000, "1", "", false, false, h264_payload);
                transport->onRtp(reinterpret_cast<char *>(no_rid_video.data()), no_rid_video.size(), 1000);
                expect(transport->sorted_rtp_by_rid.empty(),
                       "simulcast video track must reject packets with empty rid");
            }

            // Send audio RED packet on non-simulcast mid="0" carrying video's negotiated rid="q" -> must be dropped
            // AND must NOT add/poison ssrc=10001 in _ssrc_to_rid (which currently holds only early_rtx ssrc=31001);
            // spoofing audio's ssrc=10001 on video mid="1" must also be dropped without poisoning _ssrc_to_rid.
            {
                const size_t ssrc_rid_size_before = transport->getExtContext().getSsrcRidMapSize();
                expect(ssrc_rid_size_before == 1,
                       "only early_rtx ssrc=31001 should be present in _ssrc_to_rid before cross-track tests");

                auto bad_red = buildRtpPacket(63, 1, 48000, 10001, "0", "q", false, false, red_audio_payload);
                transport->onRtp(reinterpret_cast<char *>(bad_red.data()), bad_red.size(), 1000);
                expect(transport->observed_tracks_by_mid.find("0") == transport->observed_tracks_by_mid.end(),
                       "non-simulcast audio track must reject video's rid=q on RED packets");
                expect(transport->getExtContext().getSsrcRidMapSize() == ssrc_rid_size_before,
                       "rejected cross-track rid packet must not poison _ssrc_to_rid");

                auto spoofed_ssrc_video = buildRtpPacket(96, 1, 90000, 10001, "1", "q", false, false, h264_payload);
                transport->onRtp(reinterpret_cast<char *>(spoofed_ssrc_video.data()), spoofed_ssrc_video.size(), 1000);
                expect(transport->getExtContext().getSsrcRidMapSize() == ssrc_rid_size_before,
                       "spoofing audio ssrc on simulcast video mid must not poison _ssrc_to_rid");

                // Legitimate audio RED with empty rid must succeed and allocate only 1 audio RtpChannel.
                auto ok_red = buildRtpPacket(63, 2, 48960, 10001, "0", "", false, false, red_audio_payload);
                transport->onRtp(reinterpret_cast<char *>(ok_red.data()), ok_red.size(), 1000);
                MediaTrack *atrack = transport->observed_tracks_by_mid["0"];
                expect(atrack != nullptr && atrack->rtp_channel.size() == 1,
                       "legitimate RED packet with empty rid must allocate 1 audio RtpChannel");
            }

            // Rotate 150 distinct SSRCs with valid negotiated rid="q" + 100 unnegotiated/path-injection RIDs.
            for (uint16_t i = 0; i < 150; ++i) {
                auto valid_q = buildRtpPacket(
                    96, static_cast<uint16_t>(10 + i), 90000 + i * 3000, 80000 + i, "1",
                    "q", false, false, h264_payload);
                transport->onRtp(reinterpret_cast<char *>(valid_q.data()), valid_q.size(), 1000);

                string bad_rid = (i % 2 == 0) ? ("../pwn" + to_string(i)) : ("unneg_" + to_string(i));
                auto invalid_pkt = buildRtpPacket(
                    96, static_cast<uint16_t>(500 + i), 90000, 90000 + i, "1",
                    bad_rid, false, true, h264_payload);
                transport->onRtp(reinterpret_cast<char *>(invalid_pkt.data()), invalid_pkt.size(), 1000);
            }

            expect(transport->getExtContext().getSsrcRidMapSize() <= RtpExtContext::kMaxSsrcRidMapSize,
                   "_ssrc_to_rid must be capped at kMaxSsrcRidMapSize under SSRC rotation");
            MediaTrack *vtrack = transport->observed_tracks_by_mid["1"];
            expect(vtrack != nullptr && vtrack->rtp_channel.size() == 1,
                   "video track must only create RtpChannel for negotiated rid=q");
            expect(transport->sorted_rtp_by_rid.find("q") != transport->sorted_rtp_by_rid.end()
                       && transport->sorted_rtp_by_rid.size() == 2, // "" (audio) and "q" (video)
                   "only audio (empty rid) and video (rid=q) should reach onRecvRtp");
        });
        shutdownTransportOnPoller(poller, transport);
    }
}

void testRtspMediaSourceCloneBounds() {
    MediaTuple base_tuple;
    base_tuple.vhost = DEFAULT_VHOST;
    base_tuple.app = "live";
    base_tuple.stream = "clone_guard_base";

    auto base_src = make_shared<RtspMediaSourceImp>(base_tuple);
    base_src->setProtocolOption(makeNoDiskOption());
    base_src->setSdp(
        "v=0\r\no=- 0 0 IN IP4 127.0.0.1\r\ns=-\r\nc=IN IP4 0.0.0.0\r\nt=0 0\r\n"
        "m=video 0 RTP/AVP 96\r\na=rtpmap:96 H264/90000\r\na=control:trackID=0\r\n");

    expect(base_src->clone("") == nullptr, "clone must reject empty stream name");
    expect(base_src->clone("clone_guard_base") == nullptr, "clone must reject identical base stream name");
    expect(base_src->clone("clone_guard_base_") == nullptr, "clone must reject empty rid suffix");
    expect(base_src->clone("other_stream_q") == nullptr, "clone must reject non-prefixed stream name");
    expect(base_src->clone("clone_guard_base_../etc") == nullptr, "clone must reject ../ traversal");
    expect(base_src->clone("clone_guard_base_a/b") == nullptr, "clone must reject / path separator");
    expect(base_src->clone("clone_guard_base_a..b") == nullptr, "clone must reject dots");
    expect(base_src->clone("clone_guard_base_" + string(33, 'x')) == nullptr, "clone must reject >32 char rid");

    auto valid_clone = base_src->clone("clone_guard_base_q");
    expect(valid_clone != nullptr, "clone must accept valid <base>_<rid>");

    // Register valid_clone by writing one RTP packet, then verify a second clone onto the active stream is rejected.
    vector<uint8_t> raw = buildRtpPacket(96, 1, 90000, 11111, "", "", false, false, { 0x41, 0x9A, 0x00, 0x01 });
    auto rtp = RtpPacket::create();
    rtp->setCapacity(RtpPacket::kRtpTcpHeaderSize + raw.size());
    rtp->setSize(RtpPacket::kRtpTcpHeaderSize + raw.size());
    rtp->sample_rate = 90000;
    rtp->type = TrackVideo;
    rtp->ntp_stamp = 1000;
    rtp->track_index = 0;
    uint8_t *tcp_hdr = reinterpret_cast<uint8_t *>(rtp->data());
    tcp_hdr[0] = '$';
    tcp_hdr[1] = static_cast<uint8_t>(2 * TrackVideo);
    tcp_hdr[2] = static_cast<uint8_t>((raw.size() >> 8) & 0xFF);
    tcp_hdr[3] = static_cast<uint8_t>(raw.size() & 0xFF);
    memcpy(rtp->data() + RtpPacket::kRtpTcpHeaderSize, raw.data(), raw.size());
    valid_clone->onWrite(rtp, true);

    expect(MediaSource::find(RTSP_SCHEMA, DEFAULT_VHOST, "live", "clone_guard_base_q", false) != nullptr,
           "valid_clone should be registered after onWrite");
    expect(base_src->clone("clone_guard_base_q") == nullptr,
           "clone must reject overwriting an already-active MediaSource");
}

RtpPacket::Ptr makeRtpPacketPtr(const vector<uint8_t> &raw, TrackType type, uint32_t sample_rate) {
    auto rtp = RtpPacket::create();
    rtp->setCapacity(RtpPacket::kRtpTcpHeaderSize + raw.size());
    rtp->setSize(RtpPacket::kRtpTcpHeaderSize + raw.size());
    rtp->sample_rate = sample_rate;
    rtp->type = type;
    rtp->ntp_stamp = 1000;
    rtp->track_index = 0;
    uint8_t *tcp_hdr = reinterpret_cast<uint8_t *>(rtp->data());
    tcp_hdr[0] = '$';
    tcp_hdr[1] = static_cast<uint8_t>(2 * type);
    tcp_hdr[2] = static_cast<uint8_t>((raw.size() >> 8) & 0xFF);
    tcp_hdr[3] = static_cast<uint8_t>(raw.size() & 0xFF);
    memcpy(rtp->data() + RtpPacket::kRtpTcpHeaderSize, raw.data(), raw.size());
    return rtp;
}

void testWebRtcPusherSimulcastOnPublishAuth() {
    mINI::Instance()[Rtsp::kDirectProxy] = 1;
    NOTICE_EMIT(BroadcastReloadConfigArgs, Broadcast::kBroadcastReloadConfig);
    auto poller = EventPollerPool::Instance().getPoller();
    ProtocolOption opt = makeNoDiskOption();
    opt.enable_rtmp = false;
    opt.auto_close = false;
    opt.enable_audio = true;
    opt.continue_push_ms = 0;
    opt.mp4_save_path = "/base/mp4";

    ProtocolOption sim_q_opt = opt;
    sim_q_opt.enable_rtmp = true;
    sim_q_opt.auto_close = true;
    sim_q_opt.enable_audio = false;
    sim_q_opt.continue_push_ms = 1234;
    sim_q_opt.mp4_save_path = "/sim/q/mp4";
    sim_q_opt.stream_replace = "must_not_override_sim_stream";

    ProtocolOption sim_f_opt = opt;
    sim_f_opt.enable_rtmp = false;
    sim_f_opt.auto_close = false;
    sim_f_opt.rtmp_demand = true;
    sim_f_opt.continue_push_ms = 5678;
    sim_f_opt.mp4_save_path = "/sim/f/mp4";

    MediaInfo info;
    info.schema = RTSP_SCHEMA;
    info.vhost = DEFAULT_VHOST;
    info.app = "live";
    info.stream = "rtc_sim_push";
    info.full_url = "webrtc://127.0.0.1/live/rtc_sim_push";

    auto push_src = make_shared<RtspMediaSourceImp>(info);
    auto ownership = push_src->getOwnership();
    expect(ownership != nullptr, "base push_src ownership must succeed");
    push_src->setProtocolOption(opt);

    // Test:
    //   q -> synchronously authorized with distinct sim_q_opt, followed by duplicate sync/async deny calls
    //   h -> synchronously DENIED, followed by duplicate sync/async allow calls (must NOT overwrite kDenied)
    //   f -> asynchronously authorized with distinct sim_f_opt, followed by duplicate async deny call
    static int s_hook_tag = 0;
    NoticeListenerGuard hook_guard(&s_hook_tag);

    mutex hook_mtx;
    map<string, int> publish_attempts;
    vector<thread> async_hook_threads;

    NoticeCenter::Instance().addListener(
        &s_hook_tag,
        Broadcast::kBroadcastMediaPublish,
        [&](BroadcastMediaPublishArgs) {
            lock_guard<mutex> lck(hook_mtx);
            ++publish_attempts[args.stream];
            if (args.stream == "rtc_sim_push_q") {
                invoker("", sim_q_opt);
                // Duplicate sync & async callbacks after settlement must be ignored.
                invoker("duplicate sync deny must be ignored", ProtocolOption());
                auto invoker_copy = invoker;
                async_hook_threads.emplace_back([invoker_copy]() mutable {
                    invoker_copy("duplicate async deny must be ignored", ProtocolOption());
                });
                return;
            }
            if (args.stream == "rtc_sim_push_h") {
                invoker("simulcast layer h denied by policy", ProtocolOption());
                // Duplicate sync & async allow callbacks must NEVER overwrite kDenied.
                invoker("", sim_q_opt);
                auto invoker_copy = invoker;
                ProtocolOption allow_opt = sim_q_opt;
                async_hook_threads.emplace_back([invoker_copy, allow_opt]() mutable {
                    invoker_copy("", allow_opt);
                });
                return;
            }
            if (args.stream == "rtc_sim_push_f") {
                auto invoker_copy = invoker;
                ProtocolOption opt_copy = sim_f_opt;
                async_hook_threads.emplace_back([invoker_copy, opt_copy]() mutable {
                    invoker_copy("", opt_copy);
                    invoker_copy("late async deny must be ignored", ProtocolOption());
                });
                return;
            }
            invoker("unexpected stream name: " + args.stream, ProtocolOption());
        });

    auto pusher = TestableWebRtcPusher::createTestable(poller, push_src, ownership, info, opt);
    push_src->setListener(pusher);

    const vector<uint8_t> h264_payload = { 0x41, 0x9A, 0x00, 0x01 };

    runOnPoller(poller, [&]() {
        string answer = pusher->getAnswerSdp(makeOfferSdp(true));
        expect(!answer.empty(), "pusher simulcast getAnswerSdp must succeed");
        pusher->onStartWebRTC();

        // 1. Unnegotiated & traversal RIDs must never even reach on_publish or register streams.
        const char *bad_rids[] = { "evil", "../escape", "q/../../root", "h..2", "" };
        for (size_t i = 0; i < sizeof(bad_rids) / sizeof(bad_rids[0]); ++i) {
            auto pkt = buildRtpPacket(
                96, static_cast<uint16_t>(1 + i), 90000, 61000 + static_cast<uint32_t>(i),
                "1", bad_rids[i], false, true, h264_payload);
            pusher->onRtp(reinterpret_cast<char *>(pkt.data()), pkt.size(), 1000);
        }

        // 2. Negotiated "q" -> synchronously authorized by on_publish -> cloned and registered.
        auto pkt_q = buildRtpPacket(96, 10, 90000, 62001, "1", "q", false, false, h264_payload);
        pusher->onRtp(reinterpret_cast<char *>(pkt_q.data()), pkt_q.size(), 1000);

        // 3. Negotiated "h" -> denied by on_publish; send 5 packets to verify no repeated hook amplification.
        for (uint16_t seq = 20; seq < 25; ++seq) {
            auto pkt_h = buildRtpPacket(96, seq, 90000 + seq * 3000, 62002, "1", "h", false, false, h264_payload);
            pusher->onRtp(reinterpret_cast<char *>(pkt_h.data()), pkt_h.size(), 1000);
        }

        // 4. Negotiated "f" -> asynchronously authorized by background thread.
        auto pkt_f1 = buildRtpPacket(96, 30, 90000, 62003, "1", "f", false, false, h264_payload);
        auto pkt_f2 = buildRtpPacket(96, 31, 93000, 62003, "1", "f", false, false, h264_payload);
        pusher->onRtp(reinterpret_cast<char *>(pkt_f1.data()), pkt_f1.size(), 1000);
        pusher->onRtp(reinterpret_cast<char *>(pkt_f2.data()), pkt_f2.size(), 1000);
    });

    for (size_t i = 0; i < async_hook_threads.size(); ++i) {
        if (async_hook_threads[i].joinable()) {
            async_hook_threads[i].join();
        }
    }
    // Drain async poller tasks queued by the background hook thread.
    runOnPoller(poller, []() {});

    {
        lock_guard<mutex> lck(hook_mtx);
        expect(publish_attempts.size() == 3,
               "on_publish must only be invoked for the 3 SDP-negotiated rids (q, h, f)");
        expect(publish_attempts["rtc_sim_push_q"] == 1, "rtc_sim_push_q must trigger on_publish once");
        expect(publish_attempts["rtc_sim_push_h"] == 1,
               "denied rtc_sim_push_h must trigger on_publish only once (no amplification)");
        expect(publish_attempts["rtc_sim_push_f"] == 1, "rtc_sim_push_f must trigger on_publish once");
    }

    auto found_q = dynamic_pointer_cast<RtspMediaSourceImp>(
        MediaSource::find(RTSP_SCHEMA, DEFAULT_VHOST, "live", "rtc_sim_push_q", false));
    expect(found_q != nullptr, "authorized simulcast stream rtc_sim_push_q must be registered");
    expect(found_q->getMediaTuple().stream == "rtc_sim_push_q",
           "cloned simulcast stream must preserve tuple.stream == sim_stream");
    expect(found_q->getProtocolOption().enable_rtmp == true,
           "simulcast stream q must apply on_publish ProtocolOption enable_rtmp=true");
    expect(found_q->getProtocolOption().auto_close == true,
           "simulcast stream q must apply on_publish ProtocolOption auto_close=true");
    expect(found_q->getProtocolOption().enable_audio == false,
           "simulcast stream q must apply on_publish ProtocolOption enable_audio=false");
    expect(found_q->getProtocolOption().continue_push_ms == 1234,
           "simulcast stream q must apply on_publish ProtocolOption continue_push_ms");
    expect(found_q->getProtocolOption().mp4_save_path == "/sim/q/mp4",
           "simulcast stream q must apply on_publish ProtocolOption mp4_save_path");
    expect(found_q->getProtocolOption().stream_replace.empty(),
           "simulcast stream q must clear stream_replace to preserve sim_stream");
    expect(push_src->getProtocolOption().enable_rtmp == false,
           "base push_src ProtocolOption must remain unchanged");

    expect(MediaSource::find(RTSP_SCHEMA, DEFAULT_VHOST, "live", "rtc_sim_push_h", false) == nullptr,
           "denied simulcast stream rtc_sim_push_h must NOT be registered even after duplicate allow callbacks");

    auto found_f = dynamic_pointer_cast<RtspMediaSourceImp>(
        MediaSource::find(RTSP_SCHEMA, DEFAULT_VHOST, "live", "rtc_sim_push_f", false));
    expect(found_f != nullptr, "async-authorized simulcast stream rtc_sim_push_f must be registered");
    expect(found_f->getProtocolOption().enable_rtmp == false,
           "simulcast stream f must apply its own ProtocolOption enable_rtmp=false");
    expect(found_f->getProtocolOption().rtmp_demand == true,
           "simulcast stream f must apply its own ProtocolOption rtmp_demand=true");
    expect(found_f->getProtocolOption().continue_push_ms == 5678,
           "simulcast stream f must apply its own ProtocolOption continue_push_ms");
    expect(found_f->getProtocolOption().mp4_save_path == "/sim/f/mp4",
           "simulcast stream f must apply its own ProtocolOption mp4_save_path");

    expect(MediaSource::find(RTSP_SCHEMA, DEFAULT_VHOST, "live", "rtc_sim_push_evil", false) == nullptr,
           "unnegotiated simulcast stream must never be registered");

    found_q.reset();
    found_f.reset();
    shutdownTransportOnPoller(poller, pusher);
    ownership.reset();
    push_src.reset();
    runOnPoller(poller, []() {});

    expect(MediaSource::find(RTSP_SCHEMA, DEFAULT_VHOST, "live", "rtc_sim_push_q", false) == nullptr,
           "simulcast stream rtc_sim_push_q must unregister after pusher shutdown");
    expect(MediaSource::find(RTSP_SCHEMA, DEFAULT_VHOST, "live", "rtc_sim_push_f", false) == nullptr,
           "simulcast stream rtc_sim_push_f must unregister after pusher shutdown");
}

void testWebRtcPusherSimulcastNoListenerInheritsOption() {
    mINI::Instance()[Rtsp::kDirectProxy] = 1;
    NOTICE_EMIT(BroadcastReloadConfigArgs, Broadcast::kBroadcastReloadConfig);
    auto poller = EventPollerPool::Instance().getPoller();

    ProtocolOption inherited_opt = makeNoDiskOption();
    inherited_opt.enable_rtmp = true;
    inherited_opt.auto_close = true;
    inherited_opt.continue_push_ms = 2345;
    inherited_opt.mp4_save_path = "/inherited/mp4";

    MediaInfo info;
    info.schema = RTSP_SCHEMA;
    info.vhost = DEFAULT_VHOST;
    info.app = "live";
    info.stream = "rtc_sim_nohook";
    info.full_url = "webrtc://127.0.0.1/live/rtc_sim_nohook";

    auto push_src = make_shared<RtspMediaSourceImp>(info);
    auto ownership = push_src->getOwnership();
    expect(ownership != nullptr, "no-listener push_src ownership must succeed");
    push_src->setProtocolOption(inherited_opt);

    auto pusher = TestableWebRtcPusher::createTestable(poller, push_src, ownership, info, inherited_opt);
    push_src->setListener(pusher);

    const vector<uint8_t> h264_payload = { 0x41, 0x9A, 0x00, 0x01 };
    runOnPoller(poller, [&]() {
        string answer = pusher->getAnswerSdp(makeOfferSdp(true));
        expect(!answer.empty(), "no-listener getAnswerSdp must succeed");
        pusher->onStartWebRTC();
        auto pkt_q = buildRtpPacket(96, 1, 90000, 63001, "1", "q", false, false, h264_payload);
        pusher->onRtp(reinterpret_cast<char *>(pkt_q.data()), pkt_q.size(), 1000);
    });

    auto found_q = dynamic_pointer_cast<RtspMediaSourceImp>(
        MediaSource::find(RTSP_SCHEMA, DEFAULT_VHOST, "live", "rtc_sim_nohook_q", false));
    expect(found_q != nullptr, "no-listener simulcast clone must be registered");
    expect(found_q->getProtocolOption().enable_rtmp == true,
           "no-listener simulcast clone must inherit base enable_rtmp=true");
    expect(found_q->getProtocolOption().auto_close == true,
           "no-listener simulcast clone must inherit base auto_close=true");
    expect(found_q->getProtocolOption().continue_push_ms == 2345,
           "no-listener simulcast clone must inherit base continue_push_ms");
    expect(found_q->getProtocolOption().mp4_save_path == "/inherited/mp4",
           "no-listener simulcast clone must inherit base mp4_save_path");

    found_q.reset();
    shutdownTransportOnPoller(poller, pusher);
    ownership.reset();
    push_src.reset();
    runOnPoller(poller, []() {});
}

class CollisionSimRtspSource : public RtspMediaSource {
public:
    CollisionSimRtspSource(
        const MediaTuple &tuple,
        bool throw_on_write,
        const RtspMediaSourceImp::Ptr &delegate_base = nullptr)
        : RtspMediaSource(tuple)
        , _throw_on_write(throw_on_write)
        , _delegate_base(delegate_base) {}

    void setSdp(const string &sdp) override {
        RtspMediaSource::setSdp(sdp);
        if (_delegate_base) {
            _delegate_base->setSdp(sdp);
        }
    }

    void onWrite(RtpPacket::Ptr rtp, bool keyPos) override {
        if (_throw_on_write) {
            throw invalid_argument("media source already existed:" + getUrl());
        }
        RtspMediaSource::onWrite(std::move(rtp), keyPos);
    }

    RtspMediaSource::Ptr clone(const string &stream) override {
        if (stream == getMediaTuple().stream + "_q") {
            MediaTuple tuple = getMediaTuple();
            tuple.stream = stream;
            auto ret = make_shared<CollisionSimRtspSource>(tuple, true);
            ret->setSdp(getSdp());
            return ret;
        }
        return _delegate_base ? _delegate_base->clone(stream) : nullptr;
    }

private:
    bool _throw_on_write = false;
    RtspMediaSourceImp::Ptr _delegate_base;
};

void testWebRtcPusherSimulcastCollisionIsolation() {
    auto poller = EventPollerPool::Instance().getPoller();
    const ProtocolOption opt = makeNoDiskOption();
    const vector<uint8_t> h264_payload = { 0x41, 0x9A, 0x00, 0x01 };
    const vector<uint8_t> opus_payload = { 0xF8, 0xFF, 0xFE };

    // Part A: Real TOCTOU collision between clone() and lazy MediaSource::regist() in onRecvRtp (video & audio paths).
    {
        mINI::Instance()[Rtsp::kDirectProxy] = 0;
        NOTICE_EMIT(BroadcastReloadConfigArgs, Broadcast::kBroadcastReloadConfig);

        MediaInfo info;
        info.schema = RTSP_SCHEMA;
        info.vhost = DEFAULT_VHOST;
        info.app = "live";
        info.stream = "rtc_col_push";
        info.full_url = "webrtc://127.0.0.1/live/rtc_col_push";

        auto push_src = make_shared<RtspMediaSourceImp>(info);
        auto ownership = push_src->getOwnership();
        expect(ownership != nullptr, "collision test base ownership must succeed");
        push_src->setProtocolOption(opt);

        static int s_col_tag = 0;
        NoticeListenerGuard hook_guard(&s_col_tag);
        map<string, int> publish_attempts;
        NoticeCenter::Instance().addListener(
            &s_col_tag,
            Broadcast::kBroadcastMediaPublish,
            [&](BroadcastMediaPublishArgs) {
                ++publish_attempts[args.stream];
                invoker("", opt);
            });

        auto pusher = TestableWebRtcPusher::createTestable(poller, push_src, ownership, info, opt);
        push_src->setListener(pusher);

        runOnPoller(poller, [&]() {
            string answer = pusher->getAnswerSdp(makeOfferSdp(true));
            expect(!answer.empty(), "collision test getAnswerSdp must succeed");
            pusher->onStartWebRTC();

            // Under rtsp.directProxy=0, initial non-IDR packets clone q, h, f without triggering RtspMediaSource::regist() yet.
            auto pkt_q1 = buildRtpPacket(96, 1, 90000, 71001, "1", "q", false, false, h264_payload);
            auto pkt_h1 = buildRtpPacket(96, 1, 90000, 71002, "1", "h", false, false, h264_payload);
            auto pkt_f1 = buildRtpPacket(96, 1, 90000, 71003, "1", "f", false, false, h264_payload);
            pusher->onRtp(reinterpret_cast<char *>(pkt_q1.data()), pkt_q1.size(), 1000);
            pusher->onRtp(reinterpret_cast<char *>(pkt_h1.data()), pkt_h1.size(), 1000);
            pusher->onRtp(reinterpret_cast<char *>(pkt_f1.data()), pkt_f1.size(), 1000);
        });

        expect(MediaSource::find(RTSP_SCHEMA, DEFAULT_VHOST, "live", "rtc_col_push_q", false) == nullptr,
               "q must not be lazily registered yet under directProxy=0");
        expect(MediaSource::find(RTSP_SCHEMA, DEFAULT_VHOST, "live", "rtc_col_push_h", false) == nullptr,
               "h must not be lazily registered yet under directProxy=0");
        expect(MediaSource::find(RTSP_SCHEMA, DEFAULT_VHOST, "live", "rtc_col_push_f", false) == nullptr,
               "f must not be lazily registered yet under directProxy=0");

        // Switch directProxy=1 and have third-party publishers seize rtc_col_push_q and rtc_col_push_h first.
        mINI::Instance()[Rtsp::kDirectProxy] = 1;
        NOTICE_EMIT(BroadcastReloadConfigArgs, Broadcast::kBroadcastReloadConfig);

        const string dummy_sdp =
            "v=0\r\no=- 0 0 IN IP4 127.0.0.1\r\ns=-\r\nc=IN IP4 0.0.0.0\r\nt=0 0\r\n"
            "m=video 0 RTP/AVP 96\r\na=rtpmap:96 H264/90000\r\na=control:trackID=0\r\n";
        MediaTuple tuple_q = info;
        tuple_q.stream = "rtc_col_push_q";
        auto collider_q = make_shared<RtspMediaSourceImp>(tuple_q);
        collider_q->setProtocolOption(opt);
        collider_q->setSdp(dummy_sdp);
        collider_q->onWrite(
            makeRtpPacketPtr(buildRtpPacket(96, 1, 90000, 81001, "", "", false, false, h264_payload), TrackVideo, 90000),
            true);

        MediaTuple tuple_h = info;
        tuple_h.stream = "rtc_col_push_h";
        auto collider_h = make_shared<RtspMediaSourceImp>(tuple_h);
        collider_h->setProtocolOption(opt);
        collider_h->setSdp(dummy_sdp);
        collider_h->onWrite(
            makeRtpPacketPtr(buildRtpPacket(96, 1, 90000, 81002, "", "", false, false, h264_payload), TrackVideo, 90000),
            true);

        runOnPoller(poller, [&]() {
            // 1. Video packet on q triggers lazy regist() collision -> must be caught & isolated without throwing.
            auto pkt_q2 = buildRtpPacket(96, 2, 93000, 71001, "1", "q", false, false, h264_payload);
            pusher->onRtp(reinterpret_cast<char *>(pkt_q2.data()), pkt_q2.size(), 1033);

            // 2. Audio packet triggers lazy regist() collision on h while still delivering to healthy f.
            auto pkt_audio = buildRtpPacket(111, 1, 48000, 10001, "0", "", false, false, opus_payload);
            pusher->onRtp(reinterpret_cast<char *>(pkt_audio.data()), pkt_audio.size(), 1050);

            // 3. Subsequent video packets on healthy f succeed, while collided q/h remain denied without re-auth.
            auto pkt_f2 = buildRtpPacket(96, 2, 93000, 71003, "1", "f", false, false, h264_payload);
            auto pkt_q3 = buildRtpPacket(96, 3, 96000, 71001, "1", "q", false, false, h264_payload);
            auto pkt_h2 = buildRtpPacket(96, 2, 93000, 71002, "1", "h", false, false, h264_payload);
            pusher->onRtp(reinterpret_cast<char *>(pkt_f2.data()), pkt_f2.size(), 1066);
            pusher->onRtp(reinterpret_cast<char *>(pkt_q3.data()), pkt_q3.size(), 1066);
            pusher->onRtp(reinterpret_cast<char *>(pkt_h2.data()), pkt_h2.size(), 1066);

            // 4. Base push_src remains healthy and writable.
            push_src->onWrite(
                makeRtpPacketPtr(buildRtpPacket(96, 1, 90000, 70001, "", "", false, false, h264_payload), TrackVideo, 90000),
                true);
        });

        expect(MediaSource::find(RTSP_SCHEMA, DEFAULT_VHOST, "live", "rtc_col_push_q", false).get() == collider_q.get(),
               "external colliding publisher for q must remain intact");
        expect(MediaSource::find(RTSP_SCHEMA, DEFAULT_VHOST, "live", "rtc_col_push_h", false).get() == collider_h.get(),
               "external colliding publisher for h must remain intact");
        expect(MediaSource::find(RTSP_SCHEMA, DEFAULT_VHOST, "live", "rtc_col_push_f", false) != nullptr,
               "healthy simulcast layer f must continue operating after sibling collision");
        expect(MediaSource::find(RTSP_SCHEMA, DEFAULT_VHOST, "live", "rtc_col_push", false).get() == push_src.get(),
               "base push stream must remain intact after simulcast clone collision");
        expect(publish_attempts["rtc_col_push_q"] == 1 && publish_attempts["rtc_col_push_h"] == 1
                   && publish_attempts["rtc_col_push_f"] == 1,
               "collided simulcast rids must stay denied without re-invoking on_publish");

        shutdownTransportOnPoller(poller, pusher);
        collider_q.reset();
        collider_h.reset();
        ownership.reset();
        push_src.reset();
        runOnPoller(poller, []() {});
    }

    // Part B: Collision exception thrown during finalizeSimulcastPublish() pending-packet drain must be isolated.
    {
        mINI::Instance()[Rtsp::kDirectProxy] = 1;
        NOTICE_EMIT(BroadcastReloadConfigArgs, Broadcast::kBroadcastReloadConfig);

        MediaInfo info;
        info.schema = RTSP_SCHEMA;
        info.vhost = DEFAULT_VHOST;
        info.app = "live";
        info.stream = "rtc_drain_col";
        info.full_url = "webrtc://127.0.0.1/live/rtc_drain_col";

        auto delegate_base = make_shared<RtspMediaSourceImp>(info);
        delegate_base->setProtocolOption(opt);
        auto push_src = make_shared<CollisionSimRtspSource>(info, false, delegate_base);
        auto ownership = push_src->getOwnership();
        expect(ownership != nullptr, "drain collision test base ownership must succeed");

        static int s_drain_tag = 0;
        NoticeListenerGuard hook_guard(&s_drain_tag);
        map<string, int> publish_attempts;
        NoticeCenter::Instance().addListener(
            &s_drain_tag,
            Broadcast::kBroadcastMediaPublish,
            [&](BroadcastMediaPublishArgs) {
                ++publish_attempts[args.stream];
                invoker("", opt);
            });

        auto pusher = TestableWebRtcPusher::createTestable(poller, push_src, ownership, info, opt);
        push_src->setListener(pusher);

        runOnPoller(poller, [&]() {
            string answer = pusher->getAnswerSdp(makeOfferSdp(true));
            expect(!answer.empty(), "drain collision getAnswerSdp must succeed");
            pusher->onStartWebRTC();

            // q throws inside finalizeSimulcastPublish() pending drain -> must be caught & marked kDenied.
            auto pkt_q1 = buildRtpPacket(96, 1, 90000, 72001, "1", "q", false, false, h264_payload);
            auto pkt_q2 = buildRtpPacket(96, 2, 93000, 72001, "1", "q", false, false, h264_payload);
            pusher->onRtp(reinterpret_cast<char *>(pkt_q1.data()), pkt_q1.size(), 1000);
            pusher->onRtp(reinterpret_cast<char *>(pkt_q2.data()), pkt_q2.size(), 1033);

            // Healthy sibling layer f must still clone and register cleanly.
            auto pkt_f1 = buildRtpPacket(96, 1, 90000, 72002, "1", "f", false, false, h264_payload);
            pusher->onRtp(reinterpret_cast<char *>(pkt_f1.data()), pkt_f1.size(), 1000);
        });

        expect(MediaSource::find(RTSP_SCHEMA, DEFAULT_VHOST, "live", "rtc_drain_col_q", false) == nullptr,
               "collided layer q must not be registered after pending-drain exception");
        expect(MediaSource::find(RTSP_SCHEMA, DEFAULT_VHOST, "live", "rtc_drain_col_f", false) != nullptr,
               "healthy sibling layer f must register after q fails pending drain");
        expect(publish_attempts["rtc_drain_col_q"] == 1 && publish_attempts["rtc_drain_col_f"] == 1,
               "layer q failing pending drain must remain kDenied without re-invoking on_publish");

        shutdownTransportOnPoller(poller, pusher);
        ownership.reset();
        push_src.reset();
        delegate_base.reset();
        runOnPoller(poller, []() {});
    }
}

string makeDualVideoSimulcastOfferSdp(bool duplicate_secondary_rtx_ssrc) {
    const string mid2_rtx_q = duplicate_secondary_rtx_ssrc ? "20004" : "30002";
    return string(
               "v=0\r\n"
               "o=- 1520778 2 IN IP4 127.0.0.1\r\n"
               "s=-\r\n"
               "t=0 0\r\n"
               "a=group:BUNDLE 0 1 2\r\n"
               "a=extmap-allow-mixed\r\n"
               "a=msid-semantic: WMS\r\n"
               "m=audio 9 UDP/TLS/RTP/SAVPF 111\r\n"
               "c=IN IP4 0.0.0.0\r\n"
               "a=ice-ufrag:ufragD\r\n"
               "a=ice-pwd:passwordD123456789012345\r\n"
               "a=fingerprint:sha-256 ")
        + kTestSha256Fp
        + "\r\n"
          "a=setup:actpass\r\n"
          "a=mid:0\r\n"
          "a=extmap:4 urn:ietf:params:rtp-hdrext:sdes:mid\r\n"
          "a=extmap:5 urn:ietf:params:rtp-hdrext:sdes:rtp-stream-id\r\n"
          "a=extmap:6 urn:ietf:params:rtp-hdrext:sdes:repaired-rtp-stream-id\r\n"
          "a=sendonly\r\n"
          "a=rtcp-mux\r\n"
          "a=rtpmap:111 opus/48000/2\r\n"
          "a=ssrc:10001 cname:audio-cname\r\n"
          "m=video 9 UDP/TLS/RTP/SAVPF 96 97\r\n"
          "c=IN IP4 0.0.0.0\r\n"
          "a=ice-ufrag:ufragD\r\n"
          "a=ice-pwd:passwordD123456789012345\r\n"
          "a=fingerprint:sha-256 "
        + kTestSha256Fp
        + "\r\n"
          "a=setup:actpass\r\n"
          "a=mid:1\r\n"
          "a=extmap:4 urn:ietf:params:rtp-hdrext:sdes:mid\r\n"
          "a=extmap:5 urn:ietf:params:rtp-hdrext:sdes:rtp-stream-id\r\n"
          "a=extmap:6 urn:ietf:params:rtp-hdrext:sdes:repaired-rtp-stream-id\r\n"
          "a=sendonly\r\n"
          "a=rtcp-mux\r\n"
          "a=rtpmap:96 H264/90000\r\n"
          "a=fmtp:96 level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=42e01f\r\n"
          "a=rtpmap:97 rtx/90000\r\n"
          "a=fmtp:97 apt=96\r\n"
          "a=rid:q send\r\n"
          "a=rid:h send\r\n"
          "a=simulcast:send q;h\r\n"
          "a=ssrc:20001 cname:v1\r\n"
          "a=ssrc:20002 cname:v1\r\n"
          "a=ssrc-group:FID 20001 20002\r\n"
          "a=ssrc:20003 cname:v1\r\n"
          "a=ssrc:20004 cname:v1\r\n"
          "a=ssrc-group:FID 20003 20004\r\n"
          "m=video 9 UDP/TLS/RTP/SAVPF 96 97\r\n"
          "c=IN IP4 0.0.0.0\r\n"
          "a=ice-ufrag:ufragD\r\n"
          "a=ice-pwd:passwordD123456789012345\r\n"
          "a=fingerprint:sha-256 "
        + kTestSha256Fp
        + "\r\n"
          "a=setup:actpass\r\n"
          "a=mid:2\r\n"
          "a=extmap:4 urn:ietf:params:rtp-hdrext:sdes:mid\r\n"
          "a=extmap:5 urn:ietf:params:rtp-hdrext:sdes:rtp-stream-id\r\n"
          "a=extmap:6 urn:ietf:params:rtp-hdrext:sdes:repaired-rtp-stream-id\r\n"
          "a=sendonly\r\n"
          "a=rtcp-mux\r\n"
          "a=rtpmap:96 H264/90000\r\n"
          "a=fmtp:96 level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=42e01f\r\n"
          "a=rtpmap:97 rtx/90000\r\n"
          "a=fmtp:97 apt=96\r\n"
          "a=rid:q send\r\n"
          "a=rid:h send\r\n"
          "a=simulcast:send q;h\r\n"
          "a=ssrc:30001 cname:v2\r\n"
          "a=ssrc:"
        + mid2_rtx_q
        + " cname:v2\r\n"
          "a=ssrc-group:FID 30001 "
        + mid2_rtx_q
        + "\r\n"
          "a=ssrc:30003 cname:v2\r\n"
          "a=ssrc:30004 cname:v2\r\n"
          "a=ssrc-group:FID 30003 30004\r\n";
}

void testWebRtcPusherReentrantCloseOnMediaChanged() {
    auto poller = EventPollerPool::Instance().getPoller();
    const ProtocolOption opt = makeNoDiskOption();
    const vector<uint8_t> h264_payload = { 0x41, 0x9A, 0x00, 0x01 };
    const vector<uint8_t> opus_payload = { 0xF8, 0xFF, 0xFE };

    // Part A: Audio fan-out triggers lazy regist() -> synchronous kBroadcastMediaChanged -> sender.close(true)
    // -> WebRtcPusher::onShutdown() clearing _push_src_sim while audio fan-out is iterating.
    {
        mINI::Instance()[Rtsp::kDirectProxy] = 0;
        NOTICE_EMIT(BroadcastReloadConfigArgs, Broadcast::kBroadcastReloadConfig);

        MediaInfo info;
        info.schema = RTSP_SCHEMA;
        info.vhost = DEFAULT_VHOST;
        info.app = "live";
        info.stream = "rtc_reent_audio";
        info.full_url = "webrtc://127.0.0.1/live/rtc_reent_audio";

        auto push_src = make_shared<RtspMediaSourceImp>(info);
        auto ownership = push_src->getOwnership();
        expect(ownership != nullptr, "reentrant audio test base ownership must succeed");
        push_src->setProtocolOption(opt);

        static int s_pub_tag = 0;
        NoticeListenerGuard pub_guard(&s_pub_tag, Broadcast::kBroadcastMediaPublish);
        NoticeCenter::Instance().addListener(
            &s_pub_tag,
            Broadcast::kBroadcastMediaPublish,
            [&](BroadcastMediaPublishArgs) { invoker("", opt); });

        auto pusher = TestableWebRtcPusher::createTestable(poller, push_src, ownership, info, opt);
        push_src->setListener(pusher);

        runOnPoller(poller, [&]() {
            string answer = pusher->getAnswerSdp(makeOfferSdp(true));
            expect(!answer.empty(), "reentrant audio test getAnswerSdp must succeed");
            pusher->onStartWebRTC();

            // Create two simulcast clones (q and h) without triggering lazy regist() yet.
            auto pkt_q = buildRtpPacket(96, 1, 90000, 73001, "1", "q", false, false, h264_payload);
            auto pkt_h = buildRtpPacket(96, 1, 90000, 73002, "1", "h", false, false, h264_payload);
            pusher->onRtp(reinterpret_cast<char *>(pkt_q.data()), pkt_q.size(), 1000);
            pusher->onRtp(reinterpret_cast<char *>(pkt_h.data()), pkt_h.size(), 1000);
        });

        expect(MediaSource::find(RTSP_SCHEMA, DEFAULT_VHOST, "live", "rtc_reent_audio_q", false) == nullptr,
               "rtc_reent_audio_q must not be registered before directProxy=1");
        expect(MediaSource::find(RTSP_SCHEMA, DEFAULT_VHOST, "live", "rtc_reent_audio_h", false) == nullptr,
               "rtc_reent_audio_h must not be registered before directProxy=1");

        mINI::Instance()[Rtsp::kDirectProxy] = 1;
        NOTICE_EMIT(BroadcastReloadConfigArgs, Broadcast::kBroadcastReloadConfig);

        static int s_mc_tag = 0;
        NoticeListenerGuard mc_guard(&s_mc_tag, Broadcast::kBroadcastMediaChanged);
        int media_changed_hits = 0;
        NoticeCenter::Instance().addListener(
            &s_mc_tag,
            Broadcast::kBroadcastMediaChanged,
            [&](BroadcastMediaChangedArgs) {
                const string &stream = sender.getMediaTuple().stream;
                if (bRegist && (stream == "rtc_reent_audio_q" || stream == "rtc_reent_audio_h")) {
                    ++media_changed_hits;
                    sender.close(true);
                }
            });

        runOnPoller(poller, [&]() {
            auto pkt_audio = buildRtpPacket(111, 1, 48000, 10001, "0", "", false, false, opus_payload);
            pusher->onRtp(reinterpret_cast<char *>(pkt_audio.data()), pkt_audio.size(), 1030);
        });

        expect(media_changed_hits == 1,
               "synchronous close inside kBroadcastMediaChanged must stop audio fan-out cleanly after first clone");
        expect(MediaSource::find(RTSP_SCHEMA, DEFAULT_VHOST, "live", "rtc_reent_audio_q", false) == nullptr,
               "rtc_reent_audio_q must be released after reentrant onShutdown");
        expect(MediaSource::find(RTSP_SCHEMA, DEFAULT_VHOST, "live", "rtc_reent_audio_h", false) == nullptr,
               "rtc_reent_audio_h must not remain registered after reentrant onShutdown");

        shutdownTransportOnPoller(poller, pusher);
        ownership.reset();
        push_src.reset();
        runOnPoller(poller, []() {});
    }

    // Part B: finalizeSimulcastPublish() pending-packet drain triggers synchronous kBroadcastMediaChanged
    // -> sender.close(true) -> onShutdown() on first drained packet; second queued packet must not UAF or re-write.
    {
        mINI::Instance()[Rtsp::kDirectProxy] = 1;
        NOTICE_EMIT(BroadcastReloadConfigArgs, Broadcast::kBroadcastReloadConfig);

        MediaInfo info;
        info.schema = RTSP_SCHEMA;
        info.vhost = DEFAULT_VHOST;
        info.app = "live";
        info.stream = "rtc_reent_drain";
        info.full_url = "webrtc://127.0.0.1/live/rtc_reent_drain";

        auto push_src = make_shared<RtspMediaSourceImp>(info);
        auto ownership = push_src->getOwnership();
        expect(ownership != nullptr, "reentrant drain test base ownership must succeed");
        push_src->setProtocolOption(opt);

        Broadcast::PublishAuthInvoker deferred_invoker;
        static int s_pub_tag = 0;
        NoticeListenerGuard pub_guard(&s_pub_tag, Broadcast::kBroadcastMediaPublish);
        NoticeCenter::Instance().addListener(
            &s_pub_tag,
            Broadcast::kBroadcastMediaPublish,
            [&](BroadcastMediaPublishArgs) {
                if (args.stream == "rtc_reent_drain_q") {
                    deferred_invoker = invoker;
                } else {
                    invoker("unexpected stream", opt);
                }
            });

        static int s_mc_tag = 0;
        NoticeListenerGuard mc_guard(&s_mc_tag, Broadcast::kBroadcastMediaChanged);
        int drain_mc_hits = 0;
        NoticeCenter::Instance().addListener(
            &s_mc_tag,
            Broadcast::kBroadcastMediaChanged,
            [&](BroadcastMediaChangedArgs) {
                if (bRegist && sender.getMediaTuple().stream == "rtc_reent_drain_q") {
                    ++drain_mc_hits;
                    sender.close(true);
                }
            });

        auto pusher = TestableWebRtcPusher::createTestable(poller, push_src, ownership, info, opt);
        push_src->setListener(pusher);

        runOnPoller(poller, [&]() {
            string answer = pusher->getAnswerSdp(makeOfferSdp(true));
            expect(!answer.empty(), "reentrant drain test getAnswerSdp must succeed");
            pusher->onStartWebRTC();

            auto pkt_q1 = buildRtpPacket(96, 1, 90000, 74001, "1", "q", false, false, h264_payload);
            auto pkt_q2 = buildRtpPacket(96, 2, 93000, 74001, "1", "q", false, false, h264_payload);
            pusher->onRtp(reinterpret_cast<char *>(pkt_q1.data()), pkt_q1.size(), 1000);
            pusher->onRtp(reinterpret_cast<char *>(pkt_q2.data()), pkt_q2.size(), 1033);
        });

        expect(static_cast<bool>(deferred_invoker), "deferred on_publish invoker for rtc_reent_drain_q must be captured");
        deferred_invoker("", opt);
        runOnPoller(poller, []() {});

        expect(drain_mc_hits == 1,
               "pending-drain reentrant close must trigger kBroadcastMediaChanged once and halt drain cleanly");
        expect(MediaSource::find(RTSP_SCHEMA, DEFAULT_VHOST, "live", "rtc_reent_drain_q", false) == nullptr,
               "rtc_reent_drain_q must be released after reentrant pending-drain close");

        shutdownTransportOnPoller(poller, pusher);
        ownership.reset();
        push_src.reset();
        runOnPoller(poller, []() {});
    }
}

void testDualMediaSecondaryRtxSsrcOwnership() {
    auto poller = EventPollerPool::Instance().getPoller();
    const vector<uint8_t> h264_payload = { 0x41, 0x9A, 0x00, 0x01 };
    const vector<uint8_t> rtx_osn2_payload = { 0x00, 0x02, 0x41, 0x9A, 0x00, 0x01 };
    const vector<uint8_t> rtx_osn11_payload = { 0x00, 0x0B, 0x41, 0x9A, 0x00, 0x01 };

    // Part A: Dual video m-lines (mid=1 and mid=2) reuse the same simulcast RIDs (q;h) per RFC 8851 §6.
    // Secondary RTX SSRC 20004 (mid=1, rid=h) must be owned by mid=1 at startup so mid=2 cannot hijack it.
    {
        auto transport = InspectableWebRtcTransport::create(poller);
        runOnPoller(poller, [&]() {
            string answer = transport->getAnswerSdp(makeDualVideoSimulcastOfferSdp(false));
            expect(!answer.empty(), "dual-video simulcast answer SDP must succeed");
            transport->onStartWebRTC();

            // Establish RtpChannel for rid="h" on mid="1" (seq 10, 12 -> missing 11) and mid="2" (seq 1, 3 -> missing 2).
            auto m1_s10 = buildRtpPacket(96, 10, 90000, 20003, "1", "h", false, false, h264_payload);
            auto m1_s12 = buildRtpPacket(96, 12, 96000, 20003, "1", "h", false, false, h264_payload);
            auto m2_s1 = buildRtpPacket(96, 1, 90000, 30003, "2", "h", false, false, h264_payload);
            auto m2_s3 = buildRtpPacket(96, 3, 96000, 30003, "2", "h", false, false, h264_payload);
            transport->onRtp(reinterpret_cast<char *>(m1_s10.data()), m1_s10.size(), 1000);
            transport->onRtp(reinterpret_cast<char *>(m1_s12.data()), m1_s12.size(), 1066);
            transport->onRtp(reinterpret_cast<char *>(m2_s1.data()), m2_s1.size(), 1000);
            transport->onRtp(reinterpret_cast<char *>(m2_s3.data()), m2_s3.size(), 1066);

            expect(transport->sorted_rtp_by_mid_rid[make_pair(string("1"), string("h"))] == 1,
                   "mid=1 rid=h must have 1 sorted packet before RTX recovery");
            expect(transport->sorted_rtp_by_mid_rid[make_pair(string("2"), string("h"))] == 1,
                   "mid=2 rid=h must have 1 sorted packet before RTX recovery");

            // Cross-MID hijack attempts: send mid=1's secondary RTX SSRC 20004 tagged with mid="2" (both without and with rid).
            auto hijack_no_rid = buildRtpPacket(97, 500, 93000, 20004, "2", "", false, false, rtx_osn2_payload);
            auto hijack_with_rid = buildRtpPacket(97, 501, 93000, 20004, "2", "h", true, false, rtx_osn2_payload);
            transport->onRtp(reinterpret_cast<char *>(hijack_no_rid.data()), hijack_no_rid.size(), 1070);
            transport->onRtp(reinterpret_cast<char *>(hijack_with_rid.data()), hijack_with_rid.size(), 1075);

            expect(transport->sorted_rtp_by_mid_rid[make_pair(string("2"), string("h"))] == 1,
                   "mid=2 must not hijack mid=1's secondary RTX SSRC 20004");

            // Legitimate RTX packet using secondary RTX SSRC 20004 without mid/rid extensions must resolve to mid=1 rid=h.
            auto legit_rtx = buildRtpPacket(97, 600, 93000, 20004, "", "", false, false, rtx_osn11_payload);
            transport->onRtp(reinterpret_cast<char *>(legit_rtx.data()), legit_rtx.size(), 1080);

            expect(transport->sorted_rtp_by_mid_rid[make_pair(string("1"), string("h"))] == 3,
                   "mid=1 secondary RTX SSRC 20004 must still recover seq 11 & release seq 12 on mid=1");
            expect(transport->sorted_rtp_by_mid_rid[make_pair(string("2"), string("h"))] == 1,
                   "mid=2 must remain unaffected by mid=1 RTX recovery");
        });
        shutdownTransportOnPoller(poller, transport);
    }

    // Part B: Conflicting SDP ownership where mid=2 redeclares mid=1's secondary RTX SSRC 20004 must be rejected
    // so mid=1 retains exclusive ownership.
    {
        auto transport = InspectableWebRtcTransport::create(poller);
        runOnPoller(poller, [&]() {
            string answer = transport->getAnswerSdp(makeDualVideoSimulcastOfferSdp(true));
            expect(!answer.empty(), "conflicting-rtx-ssrc answer SDP must succeed");
            transport->onStartWebRTC();

            auto m1_s10 = buildRtpPacket(96, 10, 90000, 20003, "1", "h", false, false, h264_payload);
            auto m1_s12 = buildRtpPacket(96, 12, 96000, 20003, "1", "h", false, false, h264_payload);
            auto m2_s1 = buildRtpPacket(96, 1, 90000, 30001, "2", "q", false, false, h264_payload);
            auto m2_s3 = buildRtpPacket(96, 3, 96000, 30001, "2", "q", false, false, h264_payload);
            transport->onRtp(reinterpret_cast<char *>(m1_s10.data()), m1_s10.size(), 1000);
            transport->onRtp(reinterpret_cast<char *>(m1_s12.data()), m1_s12.size(), 1066);
            transport->onRtp(reinterpret_cast<char *>(m2_s1.data()), m2_s1.size(), 1000);
            transport->onRtp(reinterpret_cast<char *>(m2_s3.data()), m2_s3.size(), 1066);

            auto spoof_mid2 = buildRtpPacket(97, 500, 93000, 20004, "2", "q", true, false, rtx_osn2_payload);
            transport->onRtp(reinterpret_cast<char *>(spoof_mid2.data()), spoof_mid2.size(), 1070);
            expect(transport->sorted_rtp_by_mid_rid[make_pair(string("2"), string("q"))] == 1,
                   "conflicting SDP ownership on mid=2 must not steal secondary RTX SSRC 20004 from mid=1");

            auto legit_mid1 = buildRtpPacket(97, 600, 93000, 20004, "", "", false, false, rtx_osn11_payload);
            transport->onRtp(reinterpret_cast<char *>(legit_mid1.data()), legit_mid1.size(), 1080);
            expect(transport->sorted_rtp_by_mid_rid[make_pair(string("1"), string("h"))] == 3,
                   "mid=1 must retain exclusive ownership and rid=h binding of secondary RTX SSRC 20004");
        });
        shutdownTransportOnPoller(poller, transport);
    }
}

void testSimulcastUndeclaredRidFiltered() {
    auto poller = EventPollerPool::Instance().getPoller();
    const ProtocolOption opt = makeNoDiskOption();
    const vector<uint8_t> h264_payload = { 0x41, 0x9A, 0x00, 0x01 };

    // 1. Offer with 1 declared a=rid:q send + 1 undeclared simulcast rid "ghost" -> only "q" enters rtp_rids.
    const string offer_partial = makeOfferSdp(false, "a=rid:q send\r\na=simulcast:send q;ghost\r\n");
    {
        RtcSession s;
        s.loadFrom(offer_partial);
        s.checkValid();
        const auto *video = s.getMedia(TrackVideo);
        expect(video != nullptr, "video mline must exist");
        expect(video->rtp_rids.size() == 1 && video->rtp_rids[0] == "q",
               "only declared a=rid entry q may enter simulcast rtp_rids whitelist");
        expect(video->standalone_rids_send.empty() && video->standalone_rids_recv.empty(),
               "simulcast mline must not populate standalone_rids");
    }

    // 2. Offer with 1 direction-matched a=rid:q send + 1 direction-mismatched a=rid:m recv -> only "q" enters rtp_rids.
    {
        RtcSession s;
        s.loadFrom(makeOfferSdp(false, "a=rid:q send\r\na=rid:m recv\r\na=simulcast:send q;m\r\n"));
        s.checkValid();
        const auto *video = s.getMedia(TrackVideo);
        expect(video != nullptr && video->rtp_rids.size() == 1 && video->rtp_rids[0] == "q",
               "direction-mismatched a=rid must be excluded from simulcast rtp_rids whitelist");
    }

    // 3. Offer with ONLY undeclared simulcast rids -> rtp_rids must stay empty.
    {
        RtcSession s;
        s.loadFrom(makeOfferSdp(false, "a=ssrc:20001 cname:video-cname\r\na=simulcast:send ghost1;ghost2\r\n"));
        s.checkValid();
        const auto *video = s.getMedia(TrackVideo);
        expect(video != nullptr && video->rtp_rids.empty() && !video->supportSimulcast(),
               "all-undeclared simulcast rids must be filtered out completely");
    }

    // 4. End-to-end WebRtcPusher check on offer_partial: "ghost" must be absent from Answer and rejected at runtime,
    // while declared "q" enters whitelist and publishes rtc_undec_push_q.
    {
        mINI::Instance()[Rtsp::kDirectProxy] = 1;
        NOTICE_EMIT(BroadcastReloadConfigArgs, Broadcast::kBroadcastReloadConfig);

        MediaInfo info;
        info.schema = RTSP_SCHEMA;
        info.vhost = DEFAULT_VHOST;
        info.app = "live";
        info.stream = "rtc_undec_push";
        info.full_url = "webrtc://127.0.0.1/live/rtc_undec_push";

        auto push_src = make_shared<RtspMediaSourceImp>(info);
        auto ownership = push_src->getOwnership();
        expect(ownership != nullptr, "undeclared-rid test base ownership must succeed");
        push_src->setProtocolOption(opt);

        static int s_pub_tag = 0;
        NoticeListenerGuard pub_guard(&s_pub_tag, Broadcast::kBroadcastMediaPublish);
        map<string, int> publish_attempts;
        NoticeCenter::Instance().addListener(
            &s_pub_tag,
            Broadcast::kBroadcastMediaPublish,
            [&](BroadcastMediaPublishArgs) {
                ++publish_attempts[args.stream];
                invoker("", opt);
            });

        auto pusher = TestableWebRtcPusher::createTestable(poller, push_src, ownership, info, opt);
        push_src->setListener(pusher);

        runOnPoller(poller, [&]() {
            string answer = pusher->getAnswerSdp(offer_partial);
            expect(answer.find("a=rid:q recv") != string::npos, "Answer SDP must include declared rid q");
            expect(answer.find("ghost") == string::npos, "Answer SDP must exclude undeclared simulcast rid ghost");
            RtcSession parsed_answer;
            parsed_answer.loadFrom(answer);
            const auto *ans_video = parsed_answer.getMedia(TrackVideo);
            expect(ans_video != nullptr && ans_video->rtp_rids.size() == 1 && ans_video->rtp_rids[0] == "q",
                   "parsed Answer SDP must preserve only declared rid q");

            pusher->onStartWebRTC();
            const auto &allowed = pusher->getExtContext().getAllowedRids();
            expect(allowed.count("q") == 1 && allowed.count("ghost") == 0,
                   "RtpExtContext allowed rids must contain only declared rid q");

            auto pkt_ghost = buildRtpPacket(96, 1, 90000, 75001, "1", "ghost", false, false, h264_payload);
            pusher->onRtp(reinterpret_cast<char *>(pkt_ghost.data()), pkt_ghost.size(), 1000);
            expect(pusher->getExtContext().hasInvalidRid(),
                   "RTP carrying undeclared simulcast rid ghost must be rejected");

            auto pkt_q = buildRtpPacket(96, 2, 93000, 75002, "1", "q", false, false, h264_payload);
            pusher->onRtp(reinterpret_cast<char *>(pkt_q.data()), pkt_q.size(), 1033);
        });

        expect(publish_attempts.count("rtc_undec_push_ghost") == 0,
               "undeclared rid ghost must never trigger on_publish");
        expect(publish_attempts["rtc_undec_push_q"] == 1,
               "declared rid q must trigger on_publish once");
        expect(MediaSource::find(RTSP_SCHEMA, DEFAULT_VHOST, "live", "rtc_undec_push_ghost", false) == nullptr,
               "undeclared rid ghost must never register a simulcast stream");
        expect(MediaSource::find(RTSP_SCHEMA, DEFAULT_VHOST, "live", "rtc_undec_push_q", false) != nullptr,
               "declared rid q must register rtc_undec_push_q");

        shutdownTransportOnPoller(poller, pusher);
        ownership.reset();
        push_src.reset();
        runOnPoller(poller, []() {});
    }
}

void testStandaloneRidSingleStreamRouting() {
    auto poller = EventPollerPool::Instance().getPoller();
    const ProtocolOption opt = makeNoDiskOption();
    const vector<uint8_t> h264_payload = { 0x41, 0x9A, 0x00, 0x01 };
    const vector<uint8_t> rtx_osn2_payload = { 0x00, 0x02, 0x41, 0x9A, 0x00, 0x01 };
    const vector<uint8_t> opus_payload = { 0xF8, 0xFF, 0xFE };

    const string offer_standalone_no_ssrc = makeOfferSdp(false, "a=rid:main send\r\n");
    const string offer_standalone_with_ssrc = makeOfferSdp(false, "a=ssrc:20001 cname:video-cname\r\na=rid:main send\r\n");

    // 1. SDP parsing & validation: standalone a=rid without a=simulcast must populate directional standalone_rids (not rtp_rids).
    {
        RtcSession s1;
        s1.loadFrom(offer_standalone_no_ssrc);
        s1.checkValid();
        const auto *v1 = s1.getMedia(TrackVideo);
        expect(v1 != nullptr && v1->rtp_rids.empty() && !v1->supportSimulcast(),
               "standalone a=rid without a=simulcast must not enable simulcast");
        expect(v1->standalone_rids_send.size() == 1 && v1->standalone_rids_send[0] == "main"
                   && v1->standalone_rids_recv.empty(),
               "standalone send a=rid must be recorded in standalone_rids_send");

        RtcSession s2;
        s2.loadFrom(offer_standalone_with_ssrc);
        s2.checkValid();
        const auto *v2 = s2.getMedia(TrackVideo);
        expect(v2 != nullptr && v2->rtp_rids.empty()
                   && v2->standalone_rids_send.size() == 1 && v2->standalone_rids_send[0] == "main"
                   && v2->standalone_rids_recv.empty(),
               "standalone send a=rid with a=ssrc must also be recorded in standalone_rids_send");

        // Direction-mismatched standalone a=rid (a=sendonly + a=rid:bad recv) must be ignored.
        RtcSession s3;
        s3.loadFrom(makeOfferSdp(false, "a=ssrc:20001 cname:video-cname\r\na=rid:bad recv\r\n"));
        s3.checkValid();
        const auto *v3 = s3.getMedia(TrackVideo);
        expect(v3 != nullptr && v3->standalone_rids_send.empty() && v3->standalone_rids_recv.empty(),
               "direction-mismatched standalone a=rid must be ignored");
    }

    // 2. End-to-end WebRtcPusher: Offer (a=rid:main send, no a=simulcast) -> Answer -> RTP carrying rid="main"
    // must route directly into base _push_src with zero simulcast clones and zero simulcast on_publish hooks.
    {
        mINI::Instance()[Rtsp::kDirectProxy] = 1;
        NOTICE_EMIT(BroadcastReloadConfigArgs, Broadcast::kBroadcastReloadConfig);

        MediaInfo info;
        info.schema = RTSP_SCHEMA;
        info.vhost = DEFAULT_VHOST;
        info.app = "live";
        info.stream = "rtc_standalone_rid";
        info.full_url = "webrtc://127.0.0.1/live/rtc_standalone_rid";

        auto push_src = make_shared<RtspMediaSourceImp>(info);
        auto ownership = push_src->getOwnership();
        expect(ownership != nullptr, "standalone rid test base ownership must succeed");
        push_src->setProtocolOption(opt);

        static int s_pub_tag = 0;
        NoticeListenerGuard pub_guard(&s_pub_tag, Broadcast::kBroadcastMediaPublish);
        int simulcast_publish_calls = 0;
        NoticeCenter::Instance().addListener(
            &s_pub_tag,
            Broadcast::kBroadcastMediaPublish,
            [&](BroadcastMediaPublishArgs) {
                ++simulcast_publish_calls;
                invoker("standalone rid must never trigger simulcast on_publish", opt);
            });

        auto pusher = TestableWebRtcPusher::createTestable(poller, push_src, ownership, info, opt);
        push_src->setListener(pusher);

        runOnPoller(poller, [&]() {
            string answer = pusher->getAnswerSdp(offer_standalone_no_ssrc);
            expect(answer.find("a=rid:main recv") != string::npos,
                   "Answer SDP for standalone a=rid must negotiate a=rid:main recv");
            expect(answer.find("a=simulcast:") == string::npos,
                   "Answer SDP for standalone a=rid must not emit a=simulcast");
            RtcSession parsed_answer;
            parsed_answer.loadFrom(answer);
            const auto *ans_video = parsed_answer.getMedia(TrackVideo);
            expect(ans_video != nullptr && !ans_video->supportSimulcast()
                       && ans_video->standalone_rids_recv.size() == 1 && ans_video->standalone_rids_recv[0] == "main"
                       && ans_video->standalone_rids_send.empty(),
                   "parsed Answer SDP must preserve standalone recv rid main without simulcast");

            pusher->onStartWebRTC();

            // Send RTP carrying negotiated standalone rid="main" -> must route to primary _push_src.
            auto pkt_main = buildRtpPacket(96, 1, 90000, 76001, "1", "main", false, false, h264_payload);
            pusher->onRtp(reinterpret_cast<char *>(pkt_main.data()), pkt_main.size(), 1000);

            // Unnegotiated rid on the same media section must still be rejected.
            auto pkt_other = buildRtpPacket(96, 2, 93000, 76001, "1", "other", false, false, h264_payload);
            pusher->onRtp(reinterpret_cast<char *>(pkt_other.data()), pkt_other.size(), 1033);
            expect(pusher->getExtContext().hasInvalidRid(),
                   "unnegotiated rid must still be rejected on standalone-rid stream");
        });

        expect(simulcast_publish_calls == 0,
               "standalone a=rid single-stream must never invoke simulcast on_publish");
        expect(MediaSource::find(RTSP_SCHEMA, DEFAULT_VHOST, "live", "rtc_standalone_rid", false).get() == push_src.get(),
               "standalone a=rid RTP must route directly into primary _push_src and register it");
        expect(MediaSource::find(RTSP_SCHEMA, DEFAULT_VHOST, "live", "rtc_standalone_rid_main", false) == nullptr,
               "standalone a=rid single-stream must never create a simulcast clone stream");

        shutdownTransportOnPoller(poller, pusher);
        ownership.reset();
        push_src.reset();
        runOnPoller(poller, []() {});
    }

    // 3. Transport-level check: standalone rid must NOT allocate an extra RtpChannel and must stay scoped to its mid.
    {
        auto transport = InspectableWebRtcTransport::create(poller);
        runOnPoller(poller, [&]() {
            string answer = transport->getAnswerSdp(offer_standalone_no_ssrc);
            expect(!answer.empty(), "standalone transport getAnswerSdp must succeed");
            transport->onStartWebRTC();

            // Video RTP with rid="main" (seq 1), empty rid (seq 3), and RTX with repaired_rid="main" (OSN 2)
            // must all share the single primary RtpChannel (key "").
            auto v_s1 = buildRtpPacket(96, 1, 90000, 77001, "1", "main", false, false, h264_payload);
            auto v_s3 = buildRtpPacket(96, 3, 96000, 77001, "1", "", false, false, h264_payload);
            auto v_rtx2 = buildRtpPacket(97, 100, 93000, 77002, "1", "main", true, false, rtx_osn2_payload);
            transport->onRtp(reinterpret_cast<char *>(v_s1.data()), v_s1.size(), 1000);
            transport->onRtp(reinterpret_cast<char *>(v_s3.data()), v_s3.size(), 1066);
            transport->onRtp(reinterpret_cast<char *>(v_rtx2.data()), v_rtx2.size(), 1070);

            MediaTrack *vtrack = transport->observed_tracks_by_mid["1"];
            expect(vtrack != nullptr && vtrack->rtp_channel.size() == 1,
                   "standalone a=rid must reuse the single primary RtpChannel without extra allocations");
            expect(transport->sorted_rtp_by_mid_rid[make_pair(string("1"), string(""))] == 3,
                   "standalone a=rid RTP and RTX packets must all sort through the single primary channel");

            // Audio m-line (mid="0") did NOT declare a=rid:main -> must reject video's standalone rid="main".
            auto bad_audio = buildRtpPacket(111, 1, 48000, 10001, "0", "main", false, false, opus_payload);
            transport->onRtp(reinterpret_cast<char *>(bad_audio.data()), bad_audio.size(), 1080);
            expect(transport->observed_tracks_by_mid.find("0") == transport->observed_tracks_by_mid.end(),
                   "non-rid audio mline must reject video's standalone rid main");
        });
        shutdownTransportOnPoller(poller, transport);
    }
}

void testWebRtcPusherReentrantShutdownOnCloneUnregist() {
    auto poller = EventPollerPool::Instance().getPoller();
    const ProtocolOption opt = makeNoDiskOption();
    const vector<uint8_t> h264_payload = { 0x41, 0x9A, 0x00, 0x01 };

    mINI::Instance()[Rtsp::kDirectProxy] = 1;
    NOTICE_EMIT(BroadcastReloadConfigArgs, Broadcast::kBroadcastReloadConfig);

    MediaInfo info;
    info.schema = RTSP_SCHEMA;
    info.vhost = DEFAULT_VHOST;
    info.app = "live";
    info.stream = "rtc_reent_unreg";
    info.full_url = "webrtc://127.0.0.1/live/rtc_reent_unreg";

    auto push_src = make_shared<RtspMediaSourceImp>(info);
    auto ownership = push_src->getOwnership();
    expect(ownership != nullptr, "reentrant unregist test base ownership must succeed");
    push_src->setProtocolOption(opt);

    static int s_pub_tag = 0;
    NoticeListenerGuard pub_guard(&s_pub_tag, Broadcast::kBroadcastMediaPublish);
    NoticeCenter::Instance().addListener(
        &s_pub_tag,
        Broadcast::kBroadcastMediaPublish,
        [&](BroadcastMediaPublishArgs) { invoker("", opt); });

    auto pusher = TestableWebRtcPusher::createTestable(poller, push_src, ownership, info, opt);
    push_src->setListener(pusher);

    int transport_shutdown_count = 0;
    pusher->setOnShutdown([&](const SockException &) { ++transport_shutdown_count; });

    runOnPoller(poller, [&]() {
        string answer = pusher->getAnswerSdp(makeOfferSdp(true));
        expect(!answer.empty(), "reentrant unregist test getAnswerSdp must succeed");
        pusher->onStartWebRTC();

        // Register all 3 simulcast clones so _push_src_sim holds the sole strong references to them.
        auto pkt_q = buildRtpPacket(96, 1, 90000, 78001, "1", "q", false, false, h264_payload);
        auto pkt_h = buildRtpPacket(96, 1, 90000, 78002, "1", "h", false, false, h264_payload);
        auto pkt_f = buildRtpPacket(96, 1, 90000, 78003, "1", "f", false, false, h264_payload);
        pusher->onRtp(reinterpret_cast<char *>(pkt_q.data()), pkt_q.size(), 1000);
        pusher->onRtp(reinterpret_cast<char *>(pkt_h.data()), pkt_h.size(), 1000);
        pusher->onRtp(reinterpret_cast<char *>(pkt_f.data()), pkt_f.size(), 1000);
    });

    expect(MediaSource::find(RTSP_SCHEMA, DEFAULT_VHOST, "live", "rtc_reent_unreg_q", false) != nullptr,
           "rtc_reent_unreg_q must be registered before shutdown");
    expect(MediaSource::find(RTSP_SCHEMA, DEFAULT_VHOST, "live", "rtc_reent_unreg_h", false) != nullptr,
           "rtc_reent_unreg_h must be registered before shutdown");
    expect(MediaSource::find(RTSP_SCHEMA, DEFAULT_VHOST, "live", "rtc_reent_unreg_f", false) != nullptr,
           "rtc_reent_unreg_f must be registered before shutdown");

    static int s_mc_tag = 0;
    NoticeListenerGuard mc_guard(&s_mc_tag, Broadcast::kBroadcastMediaChanged);
    int unreg_hits = 0;
    NoticeCenter::Instance().addListener(
        &s_mc_tag,
        Broadcast::kBroadcastMediaChanged,
        [&](BroadcastMediaChangedArgs) {
            if (!bRegist) {
                const string &stream = sender.getMediaTuple().stream;
                if (stream == "rtc_reent_unreg_q" || stream == "rtc_reent_unreg_h" || stream == "rtc_reent_unreg_f") {
                    ++unreg_hits;
                    // Re-enter WebRtcPusher::close() -> onShutdown() and direct onShutdown()
                    // synchronously while clone destructors are running.
                    sender.close(true);
                    if (pusher) {
                        pusher->onShutdown(SockException(Err_shutdown, "reentrant unregist shutdown"));
                    }
                }
            }
        });

    runOnPoller(poller, [&]() {
        pusher->onShutdown(SockException(Err_shutdown, "outer shutdown"));
        // Repeated shutdown must remain completely idempotent.
        pusher->onShutdown(SockException(Err_shutdown, "repeat shutdown"));
    });

    expect(unreg_hits == 3,
           "all 3 simulcast clones must unregister cleanly despite reentrant onShutdown during clone destruction");
    expect(transport_shutdown_count == 1,
           "reentrant and repeated onShutdown calls must notify WebRtcTransport::onShutdown exactly once");
    expect(MediaSource::find(RTSP_SCHEMA, DEFAULT_VHOST, "live", "rtc_reent_unreg_q", false) == nullptr,
           "rtc_reent_unreg_q must be unregistered after shutdown");
    expect(MediaSource::find(RTSP_SCHEMA, DEFAULT_VHOST, "live", "rtc_reent_unreg_h", false) == nullptr,
           "rtc_reent_unreg_h must be unregistered after shutdown");
    expect(MediaSource::find(RTSP_SCHEMA, DEFAULT_VHOST, "live", "rtc_reent_unreg_f", false) == nullptr,
           "rtc_reent_unreg_f must be unregistered after shutdown");

    shutdownTransportOnPoller(poller, pusher);
    ownership.reset();
    push_src.reset();
    runOnPoller(poller, []() {});
}

void testFilteredSimulcastSlotPreservesSecondaryRtxBinding() {
    auto poller = EventPollerPool::Instance().getPoller();
    const vector<uint8_t> h264_payload = { 0x41, 0x9A, 0x00, 0x01 };
    const vector<uint8_t> rtx_osn11_payload = { 0x00, 0x0B, 0x41, 0x9A, 0x00, 0x01 };
    const vector<uint8_t> rtx_osn21_payload = { 0x00, 0x15, 0x41, 0x9A, 0x00, 0x01 };

    // Offer with 2 video mlines:
    // - mid=1 has slot 0 ("ghost", undeclared -> filtered out) with SSRC 21001/21002,
    //   slot 1 ("h", declared -> survives) with SSRC 21003/21004,
    //   slot 2 ("f", declared -> survives) with SSRC 21005/21006.
    // - mid=2 has a valid simulcast stream ("h" with 31001/31002) used to verify mid=1 still owns
    //   filtered slot 0's SSRC 21001/21002 in _ssrc_to_track_recv independently of RID filtering.
    const string offer =
        "v=0\r\n"
        "o=- 1520799 2 IN IP4 127.0.0.1\r\n"
        "s=-\r\n"
        "t=0 0\r\n"
        "a=group:BUNDLE 1 2\r\n"
        "a=extmap-allow-mixed\r\n"
        "a=msid-semantic: WMS\r\n"
        "m=video 9 UDP/TLS/RTP/SAVPF 96 97\r\n"
        "c=IN IP4 0.0.0.0\r\n"
        "a=ice-ufrag:ufragS\r\n"
        "a=ice-pwd:passwordS123456789012345\r\n"
        "a=fingerprint:sha-256 "
        + kTestSha256Fp
        + "\r\n"
          "a=setup:actpass\r\n"
          "a=mid:1\r\n"
          "a=extmap:4 urn:ietf:params:rtp-hdrext:sdes:mid\r\n"
          "a=extmap:5 urn:ietf:params:rtp-hdrext:sdes:rtp-stream-id\r\n"
          "a=extmap:6 urn:ietf:params:rtp-hdrext:sdes:repaired-rtp-stream-id\r\n"
          "a=sendonly\r\n"
          "a=rtcp-mux\r\n"
          "a=rtpmap:96 H264/90000\r\n"
          "a=fmtp:96 level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=42e01f\r\n"
          "a=rtpmap:97 rtx/90000\r\n"
          "a=fmtp:97 apt=96\r\n"
          "a=rid:h send\r\n"
          "a=rid:f send\r\n"
          "a=simulcast:send ghost;h;f\r\n"
          "a=ssrc:21001 cname:v1\r\n"
          "a=ssrc:21002 cname:v1\r\n"
          "a=ssrc-group:FID 21001 21002\r\n"
          "a=ssrc:21003 cname:v1\r\n"
          "a=ssrc:21004 cname:v1\r\n"
          "a=ssrc-group:FID 21003 21004\r\n"
          "a=ssrc:21005 cname:v1\r\n"
          "a=ssrc:21006 cname:v1\r\n"
          "a=ssrc-group:FID 21005 21006\r\n"
          "m=video 9 UDP/TLS/RTP/SAVPF 96 97\r\n"
          "c=IN IP4 0.0.0.0\r\n"
          "a=ice-ufrag:ufragS\r\n"
          "a=ice-pwd:passwordS123456789012345\r\n"
          "a=fingerprint:sha-256 "
        + kTestSha256Fp
        + "\r\n"
          "a=setup:actpass\r\n"
          "a=mid:2\r\n"
          "a=extmap:4 urn:ietf:params:rtp-hdrext:sdes:mid\r\n"
          "a=extmap:5 urn:ietf:params:rtp-hdrext:sdes:rtp-stream-id\r\n"
          "a=extmap:6 urn:ietf:params:rtp-hdrext:sdes:repaired-rtp-stream-id\r\n"
          "a=sendonly\r\n"
          "a=rtcp-mux\r\n"
          "a=rtpmap:96 H264/90000\r\n"
          "a=fmtp:96 level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=42e01f\r\n"
          "a=rtpmap:97 rtx/90000\r\n"
          "a=fmtp:97 apt=96\r\n"
          "a=rid:h send\r\n"
          "a=simulcast:send h\r\n"
          "a=ssrc:31001 cname:v2\r\n"
          "a=ssrc:31002 cname:v2\r\n"
          "a=ssrc-group:FID 31001 31002\r\n";

    // 1. Verify SDP parser keeps original encoding slot indices [1, 2] for surviving rids ["h", "f"].
    {
        RtcSession parsed_offer;
        parsed_offer.loadFrom(offer);
        parsed_offer.checkValid();
        const auto *m1 = parsed_offer.getMediaByMid("1");
        expect(m1 != nullptr, "mid=1 must exist in parsed offer");
        expect(m1->rtp_rids.size() == 2 && m1->rtp_rids[0] == "h" && m1->rtp_rids[1] == "f",
               "only declared rids h and f may survive filtering");
        expect(m1->rtp_rid_slots.size() == 2 && m1->rtp_rid_slots[0] == 1 && m1->rtp_rid_slots[1] == 2,
               "surviving rids must retain original encoding slots 1 and 2");
        expect(m1->rtp_ssrc_sim.size() == 3, "rtp_ssrc_sim must preserve all 3 original encoding SSRC entries");
    }

    // 2. End-to-end transport test: extensionless RTX packets on slot 1 (21004) and slot 2 (21006)
    // must hit mid=1 rid="h" and mid=1 rid="f" respectively without misalignment or drop.
    {
        auto transport = InspectableWebRtcTransport::create(poller);
        runOnPoller(poller, [&]() {
            string answer = transport->getAnswerSdp(offer);
            expect(!answer.empty(), "filtered-slot simulcast answer SDP must succeed");
            expect(answer.find("ghost") == string::npos, "Answer SDP must exclude filtered rid ghost");
            expect(answer.find("a=simulcast:recv h;f") != string::npos, "Answer SDP must keep surviving rids h;f");
            transport->onStartWebRTC();

            // Establish RtpChannel on mid=1 rid="h" (SSRC 21003, seq 10 & 12 -> missing 11)
            // and mid=1 rid="f" (SSRC 21005, seq 20 & 22 -> missing 21), plus mid=2 rid="h" (SSRC 31001, seq 10 & 12).
            auto h_s10 = buildRtpPacket(96, 10, 90000, 21003, "1", "h", false, false, h264_payload);
            auto h_s12 = buildRtpPacket(96, 12, 96000, 21003, "1", "h", false, false, h264_payload);
            auto f_s20 = buildRtpPacket(96, 20, 90000, 21005, "1", "f", false, false, h264_payload);
            auto f_s22 = buildRtpPacket(96, 22, 96000, 21005, "1", "f", false, false, h264_payload);
            auto m2_s10 = buildRtpPacket(96, 10, 90000, 31001, "2", "h", false, false, h264_payload);
            auto m2_s12 = buildRtpPacket(96, 12, 96000, 31001, "2", "h", false, false, h264_payload);
            transport->onRtp(reinterpret_cast<char *>(h_s10.data()), h_s10.size(), 1000);
            transport->onRtp(reinterpret_cast<char *>(h_s12.data()), h_s12.size(), 1066);
            transport->onRtp(reinterpret_cast<char *>(f_s20.data()), f_s20.size(), 1000);
            transport->onRtp(reinterpret_cast<char *>(f_s22.data()), f_s22.size(), 1066);
            transport->onRtp(reinterpret_cast<char *>(m2_s10.data()), m2_s10.size(), 1000);
            transport->onRtp(reinterpret_cast<char *>(m2_s12.data()), m2_s12.size(), 1066);

            expect(transport->sorted_rtp_by_mid_rid[make_pair(string("1"), string("h"))] == 1,
                   "mid=1 rid=h must have 1 sorted packet before RTX recovery");
            expect(transport->sorted_rtp_by_mid_rid[make_pair(string("1"), string("f"))] == 1,
                   "mid=1 rid=f must have 1 sorted packet before RTX recovery");
            expect(transport->sorted_rtp_by_mid_rid[make_pair(string("2"), string("h"))] == 1,
                   "mid=2 rid=h must have 1 sorted packet before RTX recovery");

            // Extensionless RTX on filtered slot 0 SSRC 21002 must NOT misroute to rid="h" or rid="f".
            auto slot0_rtx = buildRtpPacket(97, 400, 93000, 21002, "", "", false, false, rtx_osn11_payload);
            transport->onRtp(reinterpret_cast<char *>(slot0_rtx.data()), slot0_rtx.size(), 1070);
            expect(transport->sorted_rtp_by_mid_rid[make_pair(string("1"), string("h"))] == 1
                       && transport->sorted_rtp_by_mid_rid[make_pair(string("1"), string("f"))] == 1,
                   "filtered slot 0 RTX SSRC 21002 must not be misaligned onto surviving layers h or f");

            // Cross-track hijack attempt using filtered slot 0 RTX SSRC 21002 tagged with mid="2" must be rejected
            // because mid=1 still owns SSRC 21002 in _ssrc_to_track_recv independently of RID filtering.
            auto hijack_slot0 = buildRtpPacket(97, 401, 93000, 21002, "2", "h", true, false, rtx_osn11_payload);
            transport->onRtp(reinterpret_cast<char *>(hijack_slot0.data()), hijack_slot0.size(), 1072);
            expect(transport->sorted_rtp_by_mid_rid[make_pair(string("2"), string("h"))] == 1,
                   "mid=2 must not hijack filtered slot 0 RTX SSRC 21002 owned by mid=1");

            // Extensionless RTX on surviving slot 1 SSRC 21004 must hit mid=1 rid="h" (recover seq 11 & release seq 12).
            auto slot1_rtx = buildRtpPacket(97, 500, 93000, 21004, "", "", false, false, rtx_osn11_payload);
            transport->onRtp(reinterpret_cast<char *>(slot1_rtx.data()), slot1_rtx.size(), 1075);
            expect(transport->sorted_rtp_by_mid_rid[make_pair(string("1"), string("h"))] == 3,
                   "slot 1 extensionless RTX SSRC 21004 must recover mid=1 rid=h without misalignment");
            expect(transport->sorted_rtp_by_mid_rid[make_pair(string("1"), string("f"))] == 1,
                   "slot 1 RTX recovery must not affect mid=1 rid=f");

            // Extensionless RTX on surviving slot 2 SSRC 21006 must hit mid=1 rid="f" (recover seq 21 & release seq 22).
            auto slot2_rtx = buildRtpPacket(97, 600, 93000, 21006, "", "", false, false, rtx_osn21_payload);
            transport->onRtp(reinterpret_cast<char *>(slot2_rtx.data()), slot2_rtx.size(), 1080);
            expect(transport->sorted_rtp_by_mid_rid[make_pair(string("1"), string("f"))] == 3,
                   "slot 2 extensionless RTX SSRC 21006 must recover mid=1 rid=f without being dropped");
            expect(transport->sorted_rtp_by_mid_rid[make_pair(string("1"), string("h"))] == 3,
                   "slot 2 RTX recovery must not affect mid=1 rid=h");
        });
        shutdownTransportOnPoller(poller, transport);
    }
}

void testStandaloneRidSendrecvDirection() {
    auto poller = EventPollerPool::Instance().getPoller();
    const ProtocolOption opt = makeNoDiskOption();
    const vector<uint8_t> h264_payload = { 0x41, 0x9A, 0x00, 0x01 };

    const string offer_sendrecv =
        "v=0\r\n"
        "o=- 1520805 2 IN IP4 127.0.0.1\r\n"
        "s=-\r\n"
        "t=0 0\r\n"
        "a=group:BUNDLE 0 1\r\n"
        "a=extmap-allow-mixed\r\n"
        "a=msid-semantic: WMS\r\n"
        "m=audio 9 UDP/TLS/RTP/SAVPF 111\r\n"
        "c=IN IP4 0.0.0.0\r\n"
        "a=ice-ufrag:ufragR\r\n"
        "a=ice-pwd:passwordR123456789012345\r\n"
        "a=fingerprint:sha-256 "
        + kTestSha256Fp
        + "\r\n"
          "a=setup:actpass\r\n"
          "a=mid:0\r\n"
          "a=extmap:4 urn:ietf:params:rtp-hdrext:sdes:mid\r\n"
          "a=extmap:5 urn:ietf:params:rtp-hdrext:sdes:rtp-stream-id\r\n"
          "a=sendrecv\r\n"
          "a=rtcp-mux\r\n"
          "a=rtpmap:111 opus/48000/2\r\n"
          "a=ssrc:10001 cname:audio-cname\r\n"
          "m=video 9 UDP/TLS/RTP/SAVPF 96 97\r\n"
          "c=IN IP4 0.0.0.0\r\n"
          "a=ice-ufrag:ufragR\r\n"
          "a=ice-pwd:passwordR123456789012345\r\n"
          "a=fingerprint:sha-256 "
        + kTestSha256Fp
        + "\r\n"
          "a=setup:actpass\r\n"
          "a=mid:1\r\n"
          "a=extmap:4 urn:ietf:params:rtp-hdrext:sdes:mid\r\n"
          "a=extmap:5 urn:ietf:params:rtp-hdrext:sdes:rtp-stream-id\r\n"
          "a=extmap:6 urn:ietf:params:rtp-hdrext:sdes:repaired-rtp-stream-id\r\n"
          "a=sendrecv\r\n"
          "a=rtcp-mux\r\n"
          "a=rtpmap:96 H264/90000\r\n"
          "a=fmtp:96 level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=42e01f\r\n"
          "a=rtpmap:97 rtx/90000\r\n"
          "a=fmtp:97 apt=96\r\n"
          "a=rid:in_ok send\r\n"
          "a=rid:out_only recv\r\n";

    // 1. Parser must retain direction separately for send vs recv standalone a=rid attributes.
    {
        RtcSession parsed_offer;
        parsed_offer.loadFrom(offer_sendrecv);
        parsed_offer.checkValid();
        const auto *video = parsed_offer.getMedia(TrackVideo);
        expect(video != nullptr && !video->supportSimulcast(),
               "sendrecv standalone a=rid offer must not enable simulcast");
        expect(video->standalone_rids_send.size() == 1 && video->standalone_rids_send[0] == "in_ok",
               "offer standalone send rid must be preserved in standalone_rids_send");
        expect(video->standalone_rids_recv.size() == 1 && video->standalone_rids_recv[0] == "out_only",
               "offer standalone recv rid must be preserved in standalone_rids_recv");
    }

    // 2. WebRtcPusher (recvonly Answer) negotiating sendrecv Offer:
    // Answer must serialize ONLY a=rid:in_ok recv (omitting out_only),
    // and inbound RTP must accept in_ok while rejecting out_only.
    {
        mINI::Instance()[Rtsp::kDirectProxy] = 1;
        NOTICE_EMIT(BroadcastReloadConfigArgs, Broadcast::kBroadcastReloadConfig);

        MediaInfo info;
        info.schema = RTSP_SCHEMA;
        info.vhost = DEFAULT_VHOST;
        info.app = "live";
        info.stream = "rtc_sendrecv_rid";
        info.full_url = "webrtc://127.0.0.1/live/rtc_sendrecv_rid";

        auto push_src = make_shared<RtspMediaSourceImp>(info);
        auto ownership = push_src->getOwnership();
        expect(ownership != nullptr, "sendrecv rid test base ownership must succeed");
        push_src->setProtocolOption(opt);

        static int s_pub_tag = 0;
        NoticeListenerGuard pub_guard(&s_pub_tag, Broadcast::kBroadcastMediaPublish);
        int simulcast_publish_calls = 0;
        NoticeCenter::Instance().addListener(
            &s_pub_tag,
            Broadcast::kBroadcastMediaPublish,
            [&](BroadcastMediaPublishArgs) {
                ++simulcast_publish_calls;
                invoker("standalone rid must never trigger simulcast on_publish", opt);
            });

        auto pusher = TestableWebRtcPusher::createTestable(poller, push_src, ownership, info, opt);
        push_src->setListener(pusher);

        runOnPoller(poller, [&]() {
            string answer = pusher->getAnswerSdp(offer_sendrecv);
            expect(answer.find("a=rid:in_ok recv") != string::npos,
                   "pusher recvonly Answer must serialize a=rid:in_ok recv");
            expect(answer.find("out_only") == string::npos,
                   "pusher recvonly Answer must omit peer recv-only rid out_only");
            expect(answer.find("a=simulcast:") == string::npos,
                   "standalone a=rid Answer must not emit a=simulcast");

            RtcSession parsed_answer;
            parsed_answer.loadFrom(answer);
            const auto *ans_video = parsed_answer.getMedia(TrackVideo);
            expect(ans_video != nullptr && ans_video->direction == RtpDirection::recvonly
                       && !ans_video->supportSimulcast()
                       && ans_video->standalone_rids_recv.size() == 1 && ans_video->standalone_rids_recv[0] == "in_ok"
                       && ans_video->standalone_rids_send.empty(),
                   "parsed pusher Answer must contain only recv standalone rid in_ok");

            pusher->onStartWebRTC();
            const auto &allowed = pusher->getExtContext().getAllowedRids();
            expect(allowed.count("in_ok") == 1 && allowed.count("out_only") == 0,
                   "inbound RTP rid whitelist must authorize only peer send rid in_ok");

            // Inbound RTP carrying peer recv-only rid="out_only" must be rejected before reaching _push_src.
            auto pkt_out_only = buildRtpPacket(96, 1, 90000, 79001, "1", "out_only", false, false, h264_payload);
            pusher->onRtp(reinterpret_cast<char *>(pkt_out_only.data()), pkt_out_only.size(), 1000);
            expect(pusher->getExtContext().hasInvalidRid(),
                   "inbound RTP carrying peer recv-only rid out_only must be rejected");
            expect(MediaSource::find(RTSP_SCHEMA, DEFAULT_VHOST, "live", "rtc_sendrecv_rid", false) == nullptr,
                   "rejected out_only RTP must not register base stream");

            // Inbound RTP carrying peer send rid="in_ok" must be accepted into base _push_src without simulcast clones.
            auto pkt_in_ok = buildRtpPacket(96, 2, 93000, 79001, "1", "in_ok", false, false, h264_payload);
            pusher->onRtp(reinterpret_cast<char *>(pkt_in_ok.data()), pkt_in_ok.size(), 1033);
            expect(!pusher->getExtContext().hasInvalidRid(),
                   "inbound RTP carrying peer send rid in_ok must be accepted");
        });

        expect(simulcast_publish_calls == 0,
               "standalone rid in_ok must never trigger simulcast on_publish");
        expect(MediaSource::find(RTSP_SCHEMA, DEFAULT_VHOST, "live", "rtc_sendrecv_rid", false).get() == push_src.get(),
               "accepted in_ok RTP must route directly into base _push_src");
        expect(MediaSource::find(RTSP_SCHEMA, DEFAULT_VHOST, "live", "rtc_sendrecv_rid_in_ok", false) == nullptr
                   && MediaSource::find(RTSP_SCHEMA, DEFAULT_VHOST, "live", "rtc_sendrecv_rid_out_only", false) == nullptr,
               "standalone rid traffic must never create simulcast clones");

        shutdownTransportOnPoller(poller, pusher);
        ownership.reset();
        push_src.reset();
        runOnPoller(poller, []() {});
    }

    // 3. Even when the local peer negotiates sendrecv (so Answer serializes both a=rid:in_ok recv and
    // a=rid:out_only send), inbound RTP must still authorize ONLY in_ok and reject out_only.
    {
        auto transport = InspectableWebRtcTransport::create(poller, RtpDirection::sendrecv);
        runOnPoller(poller, [&]() {
            string answer = transport->getAnswerSdp(offer_sendrecv);
            expect(answer.find("a=rid:in_ok recv") != string::npos,
                   "sendrecv Answer must serialize a=rid:in_ok recv");
            expect(answer.find("a=rid:out_only send") != string::npos,
                   "sendrecv Answer must serialize a=rid:out_only send");
            transport->onStartWebRTC();

            auto pkt_out_only = buildRtpPacket(96, 1, 90000, 79501, "1", "out_only", false, false, h264_payload);
            transport->onRtp(reinterpret_cast<char *>(pkt_out_only.data()), pkt_out_only.size(), 1000);
            expect(transport->getExtContext().hasInvalidRid(),
                   "sendrecv transport must reject inbound RTP carrying local-send rid out_only");
            expect(transport->sorted_rtp_by_mid_rid[make_pair(string("1"), string(""))] == 0,
                   "rejected out_only RTP must not enter primary channel on sendrecv transport");

            auto pkt_in_ok = buildRtpPacket(96, 2, 93000, 79501, "1", "in_ok", false, false, h264_payload);
            transport->onRtp(reinterpret_cast<char *>(pkt_in_ok.data()), pkt_in_ok.size(), 1033);
            expect(!transport->getExtContext().hasInvalidRid(),
                   "sendrecv transport must accept inbound RTP carrying peer-send rid in_ok");
            expect(transport->sorted_rtp_by_mid_rid[make_pair(string("1"), string(""))] == 1,
                   "accepted in_ok RTP must route through primary channel on sendrecv transport");
        });
        shutdownTransportOnPoller(poller, transport);
    }
}

void testMixedUnpairedPrimaryAndFidWithoutSimGroup() {
    auto poller = EventPollerPool::Instance().getPoller();
    const vector<uint8_t> h264_payload = { 0x41, 0x9A, 0x00, 0x01 };
    const vector<uint8_t> rtx_osn11_payload = { 0x00, 0x0B, 0x41, 0x9A, 0x00, 0x01 };

    auto makeMixedOffer = [&](const string &mid1_rid_block) -> string {
        return "v=0\r\n"
               "o=- 1520811 2 IN IP4 127.0.0.1\r\n"
               "s=-\r\n"
               "t=0 0\r\n"
               "a=group:BUNDLE 1 2\r\n"
               "a=extmap-allow-mixed\r\n"
               "a=msid-semantic: WMS\r\n"
               "m=video 9 UDP/TLS/RTP/SAVPF 96 97\r\n"
               "c=IN IP4 0.0.0.0\r\n"
               "a=ice-ufrag:ufragM\r\n"
               "a=ice-pwd:passwordM123456789012345\r\n"
               "a=fingerprint:sha-256 "
               + kTestSha256Fp
               + "\r\n"
                 "a=setup:actpass\r\n"
                 "a=mid:1\r\n"
                 "a=extmap:4 urn:ietf:params:rtp-hdrext:sdes:mid\r\n"
                 "a=extmap:5 urn:ietf:params:rtp-hdrext:sdes:rtp-stream-id\r\n"
                 "a=extmap:6 urn:ietf:params:rtp-hdrext:sdes:repaired-rtp-stream-id\r\n"
                 "a=sendonly\r\n"
                 "a=rtcp-mux\r\n"
                 "a=rtpmap:96 H264/90000\r\n"
                 "a=fmtp:96 level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=42e01f\r\n"
                 "a=rtpmap:97 rtx/90000\r\n"
                 "a=fmtp:97 apt=96\r\n"
               + mid1_rid_block
               + "a=ssrc:22001 cname:v1\r\n"
                 "a=ssrc:22003 cname:v1\r\n"
                 "a=ssrc:22004 cname:v1\r\n"
                 "a=ssrc-group:FID 22003 22004\r\n"
                 "m=video 9 UDP/TLS/RTP/SAVPF 96 97\r\n"
                 "c=IN IP4 0.0.0.0\r\n"
                 "a=ice-ufrag:ufragM\r\n"
                 "a=ice-pwd:passwordM123456789012345\r\n"
                 "a=fingerprint:sha-256 "
               + kTestSha256Fp
               + "\r\n"
                 "a=setup:actpass\r\n"
                 "a=mid:2\r\n"
                 "a=extmap:4 urn:ietf:params:rtp-hdrext:sdes:mid\r\n"
                 "a=extmap:5 urn:ietf:params:rtp-hdrext:sdes:rtp-stream-id\r\n"
                 "a=extmap:6 urn:ietf:params:rtp-hdrext:sdes:repaired-rtp-stream-id\r\n"
                 "a=sendonly\r\n"
                 "a=rtcp-mux\r\n"
                 "a=rtpmap:96 H264/90000\r\n"
                 "a=fmtp:96 level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=42e01f\r\n"
                 "a=rtpmap:97 rtx/90000\r\n"
                 "a=fmtp:97 apt=96\r\n"
                 "a=rid:h send\r\n"
                 "a=simulcast:send h\r\n"
                 "a=ssrc:32001 cname:v2\r\n"
                 "a=ssrc:32002 cname:v2\r\n"
                 "a=ssrc-group:FID 32001 32002\r\n";
    };

    // 1. Both encodings declared (slot 0 unpaired primary 22001 -> "q", slot 1 FID 22003/22004 -> "h"), no SIM group.
    {
        const string offer = makeMixedOffer(
            "a=rid:q send\r\n"
            "a=rid:h send\r\n"
            "a=simulcast:send q;h\r\n");

        RtcSession parsed_offer;
        parsed_offer.loadFrom(offer);
        parsed_offer.checkValid();
        const auto *m1 = parsed_offer.getMediaByMid("1");
        expect(m1 != nullptr, "mid=1 must exist in mixed unpaired+FID offer");
        expect(m1->rtp_rtx_ssrc.size() == 2
                   && m1->rtp_rtx_ssrc[0].ssrc == 22001 && m1->rtp_rtx_ssrc[0].rtx_ssrc == 0
                   && m1->rtp_rtx_ssrc[1].ssrc == 22003 && m1->rtp_rtx_ssrc[1].rtx_ssrc == 22004,
               "rtp_rtx_ssrc must preserve unpaired primary 22001 before FID pair 22003/22004 without duplicating RTX 22004");
        expect(m1->rtp_ssrc_sim.size() == 2
                   && m1->rtp_ssrc_sim[0].ssrc == 22001 && m1->rtp_ssrc_sim[0].rtx_ssrc == 0
                   && m1->rtp_ssrc_sim[1].ssrc == 22003 && m1->rtp_ssrc_sim[1].rtx_ssrc == 22004,
               "rtp_ssrc_sim fallback without SIM group must preserve original declaration order");

        auto transport = InspectableWebRtcTransport::create(poller);
        runOnPoller(poller, [&]() {
            string answer = transport->getAnswerSdp(offer);
            expect(!answer.empty(), "mixed unpaired+FID answer SDP must succeed");
            transport->onStartWebRTC();

            // Extensionless primary RTP on unpaired slot 0 SSRC 22001 must hit mid=1 rid="q" directly via SDP binding.
            auto q_s1 = buildRtpPacket(96, 1, 90000, 22001, "", "", false, false, h264_payload);
            transport->onRtp(reinterpret_cast<char *>(q_s1.data()), q_s1.size(), 1000);
            expect(transport->sorted_rtp_by_mid_rid[make_pair(string("1"), string("q"))] == 1,
                   "unpaired slot 0 SSRC 22001 must bind to mid=1 rid=q");

            // Cross-track hijack attempt on unpaired primary SSRC 22001 tagged with mid="2" must be rejected.
            auto hijack_22001 = buildRtpPacket(96, 2, 93000, 22001, "2", "h", false, false, h264_payload);
            transport->onRtp(reinterpret_cast<char *>(hijack_22001.data()), hijack_22001.size(), 1010);
            expect(transport->sorted_rtp_by_mid_rid[make_pair(string("2"), string("h"))] == 0,
                   "mid=2 must not hijack mid=1 unpaired primary SSRC 22001");

            // Establish slot 1 rid="h" on FID primary 22003 (seq 10 & 12 -> missing 11) and mid=2 rid="h" on 32001.
            auto h_s10 = buildRtpPacket(96, 10, 90000, 22003, "1", "h", false, false, h264_payload);
            auto h_s12 = buildRtpPacket(96, 12, 96000, 22003, "1", "h", false, false, h264_payload);
            auto m2_s10 = buildRtpPacket(96, 10, 90000, 32001, "2", "h", false, false, h264_payload);
            auto m2_s12 = buildRtpPacket(96, 12, 96000, 32001, "2", "h", false, false, h264_payload);
            transport->onRtp(reinterpret_cast<char *>(h_s10.data()), h_s10.size(), 1020);
            transport->onRtp(reinterpret_cast<char *>(h_s12.data()), h_s12.size(), 1040);
            transport->onRtp(reinterpret_cast<char *>(m2_s10.data()), m2_s10.size(), 1020);
            transport->onRtp(reinterpret_cast<char *>(m2_s12.data()), m2_s12.size(), 1040);
            expect(transport->sorted_rtp_by_mid_rid[make_pair(string("1"), string("h"))] == 1,
                   "mid=1 rid=h must have 1 sorted packet before RTX recovery");

            // Extensionless RTX on slot 1 FID RTX SSRC 22004 must hit mid=1 rid="h" (not slot 0 "q").
            auto h_rtx = buildRtpPacket(97, 500, 93000, 22004, "", "", false, false, rtx_osn11_payload);
            transport->onRtp(reinterpret_cast<char *>(h_rtx.data()), h_rtx.size(), 1050);
            expect(transport->sorted_rtp_by_mid_rid[make_pair(string("1"), string("h"))] == 3,
                   "extensionless RTX SSRC 22004 must recover mid=1 rid=h at slot 1");
            expect(transport->sorted_rtp_by_mid_rid[make_pair(string("1"), string("q"))] == 1,
                   "slot 1 RTX recovery must not misroute into slot 0 rid=q");
            expect(transport->sorted_rtp_by_mid_rid[make_pair(string("2"), string("h"))] == 1,
                   "slot 1 RTX recovery must not affect mid=2 rid=h");
        });
        shutdownTransportOnPoller(poller, transport);
    }

    // 2. Slot 0 unpaired primary SSRC 22001 belongs to undeclared rid "ghost" (filtered out),
    // while slot 1 FID 22003/22004 belongs to surviving rid "h".
    {
        const string offer_filtered = makeMixedOffer(
            "a=rid:h send\r\n"
            "a=simulcast:send ghost;h\r\n");

        auto transport = InspectableWebRtcTransport::create(poller);
        runOnPoller(poller, [&]() {
            string answer = transport->getAnswerSdp(offer_filtered);
            expect(!answer.empty() && answer.find("ghost") == string::npos,
                   "filtered mixed unpaired+FID answer SDP must succeed without ghost");
            transport->onStartWebRTC();

            // mid=1 must still own filtered unpaired slot 0 SSRC 22001 in _ssrc_to_track_recv (blocks mid=2 hijack).
            auto hijack_22001 = buildRtpPacket(96, 1, 90000, 22001, "2", "h", false, false, h264_payload);
            transport->onRtp(reinterpret_cast<char *>(hijack_22001.data()), hijack_22001.size(), 1000);
            expect(transport->sorted_rtp_by_mid_rid[make_pair(string("2"), string("h"))] == 0,
                   "mid=2 must not hijack filtered unpaired slot 0 SSRC 22001 owned by mid=1");

            // Extensionless packet on filtered slot 0 SSRC 22001 must NOT be misaligned onto surviving slot 1 rid="h".
            auto slot0_extless = buildRtpPacket(96, 2, 93000, 22001, "", "", false, false, h264_payload);
            transport->onRtp(reinterpret_cast<char *>(slot0_extless.data()), slot0_extless.size(), 1010);
            expect(transport->sorted_rtp_by_mid_rid[make_pair(string("1"), string("h"))] == 0,
                   "filtered unpaired slot 0 SSRC 22001 must not misroute onto surviving rid=h");

            // Establish slot 1 rid="h" on 22003 (seq 10 & 12) and recover seq 11 via extensionless RTX 22004.
            auto h_s10 = buildRtpPacket(96, 10, 90000, 22003, "1", "h", false, false, h264_payload);
            auto h_s12 = buildRtpPacket(96, 12, 96000, 22003, "1", "h", false, false, h264_payload);
            transport->onRtp(reinterpret_cast<char *>(h_s10.data()), h_s10.size(), 1020);
            transport->onRtp(reinterpret_cast<char *>(h_s12.data()), h_s12.size(), 1040);
            expect(transport->sorted_rtp_by_mid_rid[make_pair(string("1"), string("h"))] == 1,
                   "mid=1 rid=h must have 1 sorted packet before filtered-slot RTX recovery");

            auto h_rtx = buildRtpPacket(97, 501, 93000, 22004, "", "", false, false, rtx_osn11_payload);
            transport->onRtp(reinterpret_cast<char *>(h_rtx.data()), h_rtx.size(), 1050);
            expect(transport->sorted_rtp_by_mid_rid[make_pair(string("1"), string("h"))] == 3,
                   "surviving slot 1 extensionless RTX SSRC 22004 must still recover mid=1 rid=h");
        });
        shutdownTransportOnPoller(poller, transport);
    }
}

void testStandaloneRecvOnlyRidWithoutSsrc() {
    auto poller = EventPollerPool::Instance().getPoller();
    const ProtocolOption opt = makeNoDiskOption();
    const vector<uint8_t> h264_payload = { 0x41, 0x9A, 0x00, 0x01 };

    const string offer_recv_only_rid =
        "v=0\r\n"
        "o=- 1520815 2 IN IP4 127.0.0.1\r\n"
        "s=-\r\n"
        "t=0 0\r\n"
        "a=group:BUNDLE 0 1\r\n"
        "a=extmap-allow-mixed\r\n"
        "a=msid-semantic: WMS\r\n"
        "m=audio 9 UDP/TLS/RTP/SAVPF 111\r\n"
        "c=IN IP4 0.0.0.0\r\n"
        "a=ice-ufrag:ufragQ\r\n"
        "a=ice-pwd:passwordQ123456789012345\r\n"
        "a=fingerprint:sha-256 "
        + kTestSha256Fp
        + "\r\n"
          "a=setup:actpass\r\n"
          "a=mid:0\r\n"
          "a=extmap:4 urn:ietf:params:rtp-hdrext:sdes:mid\r\n"
          "a=extmap:5 urn:ietf:params:rtp-hdrext:sdes:rtp-stream-id\r\n"
          "a=sendrecv\r\n"
          "a=rtcp-mux\r\n"
          "a=rtpmap:111 opus/48000/2\r\n"
          "a=ssrc:10001 cname:audio-cname\r\n"
          "m=video 9 UDP/TLS/RTP/SAVPF 96 97\r\n"
          "c=IN IP4 0.0.0.0\r\n"
          "a=ice-ufrag:ufragQ\r\n"
          "a=ice-pwd:passwordQ123456789012345\r\n"
          "a=fingerprint:sha-256 "
        + kTestSha256Fp
        + "\r\n"
          "a=setup:actpass\r\n"
          "a=mid:1\r\n"
          "a=extmap:4 urn:ietf:params:rtp-hdrext:sdes:mid\r\n"
          "a=extmap:5 urn:ietf:params:rtp-hdrext:sdes:rtp-stream-id\r\n"
          "a=extmap:6 urn:ietf:params:rtp-hdrext:sdes:repaired-rtp-stream-id\r\n"
          "a=sendrecv\r\n"
          "a=rtcp-mux\r\n"
          "a=rtpmap:96 H264/90000\r\n"
          "a=fmtp:96 level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=42e01f\r\n"
          "a=rtpmap:97 rtx/90000\r\n"
          "a=fmtp:97 apt=96\r\n"
          "a=rid:out_only recv\r\n";

    // 1. Parser & checkValid() must accept sendrecv media with only standalone recv a=rid and no a=ssrc.
    {
        RtcSession parsed_offer;
        parsed_offer.loadFrom(offer_recv_only_rid);
        parsed_offer.checkValid();
        const auto *video = parsed_offer.getMedia(TrackVideo);
        expect(video != nullptr && video->direction == RtpDirection::sendrecv && !video->supportSimulcast()
                   && video->rtp_rtx_ssrc.empty() && video->standalone_rids_send.empty()
                   && video->standalone_rids_recv.size() == 1 && video->standalone_rids_recv[0] == "out_only",
               "sendrecv offer with only standalone recv a=rid and no a=ssrc must parse and validate");
    }

    // 2. WebRtcPusher (recvonly Answer): negotiation succeeds, inbound RTP with rid="out_only" is rejected,
    // and normal RTP without RID is accepted and learns primary SSRC into base _push_src.
    {
        mINI::Instance()[Rtsp::kDirectProxy] = 1;
        NOTICE_EMIT(BroadcastReloadConfigArgs, Broadcast::kBroadcastReloadConfig);

        MediaInfo info;
        info.schema = RTSP_SCHEMA;
        info.vhost = DEFAULT_VHOST;
        info.app = "live";
        info.stream = "rtc_recvonly_rid_no_ssrc";
        info.full_url = "webrtc://127.0.0.1/live/rtc_recvonly_rid_no_ssrc";

        auto push_src = make_shared<RtspMediaSourceImp>(info);
        auto ownership = push_src->getOwnership();
        expect(ownership != nullptr, "recv-only standalone rid test base ownership must succeed");
        push_src->setProtocolOption(opt);

        static int s_pub_tag = 0;
        NoticeListenerGuard pub_guard(&s_pub_tag, Broadcast::kBroadcastMediaPublish);
        int simulcast_publish_calls = 0;
        NoticeCenter::Instance().addListener(
            &s_pub_tag,
            Broadcast::kBroadcastMediaPublish,
            [&](BroadcastMediaPublishArgs) {
                ++simulcast_publish_calls;
                invoker("recv-only standalone rid must never trigger simulcast on_publish", opt);
            });

        auto pusher = TestableWebRtcPusher::createTestable(poller, push_src, ownership, info, opt);
        push_src->setListener(pusher);

        runOnPoller(poller, [&]() {
            string answer = pusher->getAnswerSdp(offer_recv_only_rid);
            expect(!answer.empty(), "pusher negotiation must succeed for sendrecv offer with recv-only standalone rid");
            expect(answer.find("out_only") == string::npos && answer.find("a=simulcast:") == string::npos,
                   "pusher recvonly Answer must omit peer recv-only rid out_only and a=simulcast");
            pusher->onStartWebRTC();
            expect(pusher->getExtContext().getAllowedRids().empty(),
                   "inbound RTP rid whitelist must stay empty when peer declared no send rid");

            // Reject inbound RTP carrying rid="out_only".
            auto pkt_out_only = buildRtpPacket(96, 1, 90000, 79601, "1", "out_only", false, false, h264_payload);
            pusher->onRtp(reinterpret_cast<char *>(pkt_out_only.data()), pkt_out_only.size(), 1000);
            expect(pusher->getExtContext().hasInvalidRid(),
                   "pusher must reject inbound RTP carrying peer recv-only rid out_only");
            expect(MediaSource::find(RTSP_SCHEMA, DEFAULT_VHOST, "live", "rtc_recvonly_rid_no_ssrc", false) == nullptr,
                   "rejected out_only RTP must not register base stream");

            // Accept normal inbound RTP without RID extension (learns primary SSRC into base _push_src).
            auto pkt_plain = buildRtpPacket(96, 2, 93000, 79601, "1", "", false, false, h264_payload);
            pusher->onRtp(reinterpret_cast<char *>(pkt_plain.data()), pkt_plain.size(), 1033);
            expect(!pusher->getExtContext().hasInvalidRid(),
                   "pusher must accept normal inbound RTP without rid extension");
        });

        expect(simulcast_publish_calls == 0,
               "normal RTP without rid must never trigger simulcast on_publish");
        expect(MediaSource::find(RTSP_SCHEMA, DEFAULT_VHOST, "live", "rtc_recvonly_rid_no_ssrc", false).get()
                   == push_src.get(),
               "normal RTP without rid must route directly into base _push_src");
        expect(MediaSource::find(RTSP_SCHEMA, DEFAULT_VHOST, "live", "rtc_recvonly_rid_no_ssrc_out_only", false)
                   == nullptr,
               "peer recv-only rid must never create a simulcast clone");

        shutdownTransportOnPoller(poller, pusher);
        ownership.reset();
        push_src.reset();
        runOnPoller(poller, []() {});
    }

    // 3. sendrecv Answer transport: serializes a=rid:out_only send, rejects inbound rid="out_only",
    // and accepts normal RTP without RID while learning its primary SSRC.
    {
        auto transport = InspectableWebRtcTransport::create(poller, RtpDirection::sendrecv);
        runOnPoller(poller, [&]() {
            string answer = transport->getAnswerSdp(offer_recv_only_rid);
            expect(answer.find("a=rid:out_only send") != string::npos
                       && answer.find("a=rid:out_only recv") == string::npos,
                   "sendrecv Answer must serialize only a=rid:out_only send");
            transport->onStartWebRTC();
            expect(transport->getExtContext().getAllowedRids().empty(),
                   "sendrecv transport inbound rid whitelist must remain empty without peer send rid");

            auto pkt_out_only = buildRtpPacket(96, 1, 90000, 79701, "1", "out_only", false, false, h264_payload);
            transport->onRtp(reinterpret_cast<char *>(pkt_out_only.data()), pkt_out_only.size(), 1000);
            expect(transport->getExtContext().hasInvalidRid(),
                   "sendrecv transport must reject inbound RTP carrying rid=out_only");
            expect(transport->sorted_rtp_by_mid_rid[make_pair(string("1"), string(""))] == 0,
                   "rejected out_only RTP must not enter primary channel");

            auto pkt_plain1 = buildRtpPacket(96, 2, 93000, 79701, "1", "", false, false, h264_payload);
            transport->onRtp(reinterpret_cast<char *>(pkt_plain1.data()), pkt_plain1.size(), 1033);
            expect(!transport->getExtContext().hasInvalidRid(),
                   "sendrecv transport must accept normal inbound RTP without rid");
            expect(transport->sorted_rtp_by_mid_rid[make_pair(string("1"), string(""))] == 1,
                   "normal RTP without rid must route into primary channel");

            // Subsequent extensionless RTP on learned SSRC 79701 must continue routing cleanly.
            auto pkt_plain2 = buildRtpPacket(96, 3, 96000, 79701, "", "", false, false, h264_payload);
            transport->onRtp(reinterpret_cast<char *>(pkt_plain2.data()), pkt_plain2.size(), 1066);
            expect(transport->sorted_rtp_by_mid_rid[make_pair(string("1"), string(""))] == 2,
                   "learned primary SSRC 79701 must route subsequent extensionless RTP into primary channel");
        });
        shutdownTransportOnPoller(poller, transport);
    }
}

void testDualFidPairsReverseSsrcOrderWithoutSimGroup() {
    auto poller = EventPollerPool::Instance().getPoller();
    const vector<uint8_t> h264_payload = { 0x41, 0x9A, 0x00, 0x01 };
    const vector<uint8_t> rtx_osn11_payload = { 0x00, 0x0B, 0x41, 0x9A, 0x00, 0x01 };
    const vector<uint8_t> rtx_osn21_payload = { 0x00, 0x15, 0x41, 0x9A, 0x00, 0x01 };

    // No a=ssrc-group:SIM; a=ssrc: lines list 1001/1002 before 2001/2002,
    // while a=ssrc-group:FID lists 2001/2002 before 1001/1002.
    // Because all primary SSRCs belong to FID groups (no unpaired primary SSRC),
    // rtp_rtx_ssrc and rtp_ssrc_sim must preserve FID group order: 2001/2002 -> q, 1001/1002 -> h.
    const string offer =
        "v=0\r\n"
        "o=- 1520816 2 IN IP4 127.0.0.1\r\n"
        "s=-\r\n"
        "t=0 0\r\n"
        "a=group:BUNDLE 1\r\n"
        "a=extmap-allow-mixed\r\n"
        "a=msid-semantic: WMS\r\n"
        "m=video 9 UDP/TLS/RTP/SAVPF 96 97\r\n"
        "c=IN IP4 0.0.0.0\r\n"
        "a=ice-ufrag:ufragR\r\n"
        "a=ice-pwd:passwordR123456789012345\r\n"
        "a=fingerprint:sha-256 "
        + kTestSha256Fp
        + "\r\n"
          "a=setup:actpass\r\n"
          "a=mid:1\r\n"
          "a=extmap:4 urn:ietf:params:rtp-hdrext:sdes:mid\r\n"
          "a=extmap:5 urn:ietf:params:rtp-hdrext:sdes:rtp-stream-id\r\n"
          "a=extmap:6 urn:ietf:params:rtp-hdrext:sdes:repaired-rtp-stream-id\r\n"
          "a=sendonly\r\n"
          "a=rtcp-mux\r\n"
          "a=rtpmap:96 H264/90000\r\n"
          "a=fmtp:96 level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=42e01f\r\n"
          "a=rtpmap:97 rtx/90000\r\n"
          "a=fmtp:97 apt=96\r\n"
          "a=rid:q send\r\n"
          "a=rid:h send\r\n"
          "a=simulcast:send q;h\r\n"
          "a=ssrc:1001 cname:v1\r\n"
          "a=ssrc:1002 cname:v1\r\n"
          "a=ssrc:2001 cname:v1\r\n"
          "a=ssrc:2002 cname:v1\r\n"
          "a=ssrc-group:FID 2001 2002\r\n"
          "a=ssrc-group:FID 1001 1002\r\n";

    RtcSession parsed_offer;
    parsed_offer.loadFrom(offer);
    parsed_offer.checkValid();
    const auto *m1 = parsed_offer.getMediaByMid("1");
    expect(m1 != nullptr, "mid=1 must exist in dual FID reverse a=ssrc offer");
    expect(m1->rtp_rtx_ssrc.size() == 2
               && m1->rtp_rtx_ssrc[0].ssrc == 2001 && m1->rtp_rtx_ssrc[0].rtx_ssrc == 2002
               && m1->rtp_rtx_ssrc[1].ssrc == 1001 && m1->rtp_rtx_ssrc[1].rtx_ssrc == 1002,
           "rtp_rtx_ssrc must follow a=ssrc-group:FID order when all primary SSRCs are in FID groups");
    expect(m1->rtp_ssrc_sim.size() == 2
               && m1->rtp_ssrc_sim[0].ssrc == 2001 && m1->rtp_ssrc_sim[0].rtx_ssrc == 2002
               && m1->rtp_ssrc_sim[1].ssrc == 1001 && m1->rtp_ssrc_sim[1].rtx_ssrc == 1002,
           "rtp_ssrc_sim fallback without SIM group must map 2001/2002 -> q and 1001/1002 -> h");

    auto transport = InspectableWebRtcTransport::create(poller);
    runOnPoller(poller, [&]() {
        string answer = transport->getAnswerSdp(offer);
        expect(!answer.empty(), "dual FID reverse a=ssrc answer SDP must succeed");
        transport->onStartWebRTC();

        // Extensionless primary RTP on 2001 (seq 10 & 12, missing 11) must route to rid="q".
        auto q_s10 = buildRtpPacket(96, 10, 90000, 2001, "", "", false, false, h264_payload);
        auto q_s12 = buildRtpPacket(96, 12, 96000, 2001, "", "", false, false, h264_payload);
        transport->onRtp(reinterpret_cast<char *>(q_s10.data()), q_s10.size(), 1000);
        transport->onRtp(reinterpret_cast<char *>(q_s12.data()), q_s12.size(), 1020);
        expect(transport->sorted_rtp_by_mid_rid[make_pair(string("1"), string("q"))] == 1,
               "extensionless primary RTP SSRC 2001 must route to rid=q");
        expect(transport->sorted_rtp_by_mid_rid[make_pair(string("1"), string("h"))] == 0,
               "extensionless primary RTP SSRC 2001 must not route to rid=h");

        // Extensionless primary RTP on 1001 (seq 20 & 22, missing 21) must route to rid="h".
        auto h_s20 = buildRtpPacket(96, 20, 90000, 1001, "", "", false, false, h264_payload);
        auto h_s22 = buildRtpPacket(96, 22, 96000, 1001, "", "", false, false, h264_payload);
        transport->onRtp(reinterpret_cast<char *>(h_s20.data()), h_s20.size(), 1030);
        transport->onRtp(reinterpret_cast<char *>(h_s22.data()), h_s22.size(), 1050);
        expect(transport->sorted_rtp_by_mid_rid[make_pair(string("1"), string("h"))] == 1,
               "extensionless primary RTP SSRC 1001 must route to rid=h");
        expect(transport->sorted_rtp_by_mid_rid[make_pair(string("1"), string("q"))] == 1,
               "extensionless primary RTP SSRC 1001 must not affect rid=q");

        // Extensionless RTX on 2002 (OSN 11) must recover seq 11 & 12 on rid="q" channel.
        auto q_rtx11 = buildRtpPacket(97, 500, 93000, 2002, "", "", false, false, rtx_osn11_payload);
        transport->onRtp(reinterpret_cast<char *>(q_rtx11.data()), q_rtx11.size(), 1060);
        expect(transport->sorted_rtp_by_mid_rid[make_pair(string("1"), string("q"))] == 3,
               "extensionless RTX SSRC 2002 must recover rid=q channel");
        expect(transport->sorted_rtp_by_mid_rid[make_pair(string("1"), string("h"))] == 1,
               "extensionless RTX SSRC 2002 must not affect rid=h channel");

        // Extensionless RTX on 1002 (OSN 21) must recover seq 21 & 22 on rid="h" channel.
        auto h_rtx21 = buildRtpPacket(97, 600, 93000, 1002, "", "", false, false, rtx_osn21_payload);
        transport->onRtp(reinterpret_cast<char *>(h_rtx21.data()), h_rtx21.size(), 1070);
        expect(transport->sorted_rtp_by_mid_rid[make_pair(string("1"), string("h"))] == 3,
               "extensionless RTX SSRC 1002 must recover rid=h channel");
        expect(transport->sorted_rtp_by_mid_rid[make_pair(string("1"), string("q"))] == 3,
               "extensionless RTX SSRC 1002 must not affect rid=q channel");

        MediaTrack *vtrack = transport->observed_tracks_by_mid["1"];
        expect(vtrack != nullptr && vtrack->rtp_channel.size() == 2,
               "dual FID simulcast must allocate exactly 2 RtpChannels (q and h)");
        expect(vtrack->rtp_channel.count("q") == 1 && vtrack->rtp_channel.count("h") == 1
                   && vtrack->rtp_channel["q"] != vtrack->rtp_channel["h"],
               "q and h must use distinct RtpChannels");
        expect(vtrack->getRtpChannel(2001) == vtrack->rtp_channel["q"]
                   && vtrack->getRtpChannel(1001) == vtrack->rtp_channel["h"],
               "primary SSRCs 2001 and 1001 must map to RtpChannels q and h respectively");
    });
    shutdownTransportOnPoller(poller, transport);
}

} // namespace

int main() {
    Logger::Instance().add(std::make_shared<ConsoleChannel>("stdout", LError));
    mINI::Instance()[Rtsp::kDirectProxy] = 1;
    mINI::Instance()[General::kEnableVhost] = 0;
    NOTICE_EMIT(BroadcastReloadConfigArgs, Broadcast::kBroadcastReloadConfig);
    try {
        testRidCharsetAndSdpBounds();
        testRtpExtAndTrackChannelBounds();
        testRtspMediaSourceCloneBounds();
        testWebRtcPusherSimulcastOnPublishAuth();
        testWebRtcPusherSimulcastNoListenerInheritsOption();
        testWebRtcPusherSimulcastCollisionIsolation();
        testWebRtcPusherReentrantCloseOnMediaChanged();
        testDualMediaSecondaryRtxSsrcOwnership();
        testSimulcastUndeclaredRidFiltered();
        testStandaloneRidSingleStreamRouting();
        testWebRtcPusherReentrantShutdownOnCloneUnregist();
        testFilteredSimulcastSlotPreservesSecondaryRtxBinding();
        testStandaloneRidSendrecvDirection();
        testMixedUnpairedPrimaryAndFidWithoutSimGroup();
        testStandaloneRecvOnlyRidWithoutSsrc();
        testDualFidPairsReverseSsrcOrderWithoutSimGroup();
        cout << "test_webrtc_rid_bounds passed" << endl;
        return 0;
    } catch (const exception &ex) {
        cerr << "test_webrtc_rid_bounds failed: " << ex.what() << endl;
        return EXIT_FAILURE;
    }
}
