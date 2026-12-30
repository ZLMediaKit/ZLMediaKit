/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

// rtsp播放器只播放所选的track；上游没有所选的track时应回报播放失败(仅使用本机网络)
// The rtsp player only plays the selected track, and reports a failure if the upstream does not have it (only the local network is used)
#include <algorithm>
#include <chrono>
#include <functional>
#include <iostream>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>
#include "Common/Parser.h"
#include "Common/config.h"
#include "Network/Session.h"
#include "Network/TcpServer.h"
#include "Player/MediaPlayer.h"
#include "Player/PlayerProxy.h"

using namespace std;
using namespace toolkit;
using namespace mediakit;

namespace {

const string kTitle = "v=0\r\no=- 0 0 IN IP4 127.0.0.1\r\ns=test\r\nt=0 0\r\na=control:*\r\n";
const string kVideo = "m=video 0 RTP/AVP 96\r\na=rtpmap:96 H264/90000\r\n"
                      "a=fmtp:96 packetization-mode=1;sprop-parameter-sets=Z0LAH9oBQBboQAAAAwBAAAAPI8YMqA==,aM48gA==\r\na=control:video\r\n";
const string kAudio = "m=audio 0 RTP/AVP 8\r\na=rtpmap:8 PCMA/8000\r\na=control:audio\r\n";

// 上游每次连接依次返回的sdp，最后一个重复使用；以下变量都只在poller线程访问
// The SDP returned by the upstream for each connection in order, the last one is used repeatedly; these are only accessed in the poller thread
vector<string> s_sdps;
size_t s_connections;
// 不为空时以组播方式回复SETUP
// SETUP is answered with multicast if it is not empty
string s_multicast_transport;
// 收到SETUP的track
// The tracks for which SETUP is received
string s_setups;

class FakeRtspSession : public Session {
public:
    FakeRtspSession(const Socket::Ptr &sock) : Session(sock) {}
    void onError(const SockException &) override {}
    void onManager() override {}
    void onRecv(const Buffer::Ptr &buf) override {
        _data.append(buf->data(), buf->size());
        for (size_t pos; (pos = _data.find("\r\n\r\n")) != string::npos;) {
            Parser parser;
            parser.parse(_data.data(), pos + 4);
            _data.erase(0, pos + 4);
            onRequest(parser);
        }
    }

private:
    void onRequest(const Parser &parser) {
        auto &method = parser.method();
        string header, body;
        if (method == "DESCRIBE") {
            body = s_sdps[(min)(s_connections++, s_sdps.size() - 1)];
            header = "Content-Type: application/sdp\r\nContent-Length: " + to_string(body.size()) + "\r\n";
        } else if (method == "SETUP") {
            auto &url = parser.url();
            _setups.emplace_back(url.substr(url.rfind('/') + 1));
            s_setups += _setups.back() + " ";
            auto channel = (_setups.size() - 1) * 2;
            auto transport = "RTP/AVP/TCP;unicast;interleaved=" + to_string(channel) + "-" + to_string(channel + 1);
            header = "Session: 1\r\nTransport: " + (s_multicast_transport.empty() ? transport : s_multicast_transport) + "\r\n";
        }
        send("RTSP/1.0 200 OK\r\nCSeq: " + parser["CSeq"] + "\r\n" + header + "\r\n" + body);
        if (method == "PLAY" && s_multicast_transport.empty()) {
            for (size_t i = 0; i < 10; ++i) {
                for (size_t track = 0; track < _setups.size(); ++track) {
                    sendRtp(track, i);
                }
            }
        }
    }

    void sendRtp(size_t track, size_t seq) {
        bool video = _setups[track] == "video";
        string payload = video ? string("\x65\x88\x84\x00", 4) : string(320, '\x55');
        string rtp(4 + 12, '\0');
        rtp[0] = '$';
        rtp[1] = (char)(track * 2);
        rtp[2] = (char)((12 + payload.size()) >> 8);
        rtp[3] = (char)(12 + payload.size());
        rtp[4] = (char)0x80;
        rtp[5] = (char)(video ? 0x80 | 96 : 8);
        rtp[7] = (char)seq;
        auto stamp = seq * (video ? 3600 : 320);
        rtp[10] = (char)(stamp >> 8);
        rtp[11] = (char)stamp;
        rtp[15] = (char)(track + 1);
        send(rtp + payload);
    }

    string _data;
    vector<string> _setups;
};

void expect(bool ok, const string &msg) {
    if (!ok) {
        throw runtime_error(msg);
    }
}

// 在poller线程中检查条件
// Checks the condition in the poller thread
bool waitFor(const EventPoller::Ptr &poller, const function<bool()> &cond) {
    for (int i = 0; i < 3000; ++i) {
        bool ok = false;
        poller->sync([&]() { ok = cond(); });
        if (ok) {
            return true;
        }
        this_thread::sleep_for(chrono::milliseconds(10));
    }
    return false;
}

// tracks为空表示应播放失败
// Playing should fail if tracks is empty
void testPlay(const EventPoller::Ptr &poller, const string &url, const string &sdp, int play_track, const string &tracks) {
    auto name = "play_track=" + to_string(play_track) + ", sdp tracks:" + (sdp.find(kVideo) != string::npos ? " video" : "")
        + (sdp.find(kAudio) != string::npos ? " audio" : "") + ": ";
    MediaPlayer::Ptr player;
    vector<SockException> results;
    string played;
    set<TrackType> received;
    poller->sync([&]() {
        s_sdps = { sdp };
        s_connections = 0;
        s_setups.clear();
        player = make_shared<MediaPlayer>(poller);
        (*player)[Client::kPlayTrack] = play_track;
        // 必须立即失败，而不是等到超时
        // It must fail immediately, instead of waiting for the timeout
        (*player)[Client::kTimeoutMS] = 20000;
        // 不等待数据，否则没有音频时会自动添加静音音频
        // Do not wait for the data, otherwise a mute audio is added if there is no audio
        (*player)[Client::kWaitTrackReady] = false;
        player->setOnPlayResult([&](const SockException &ex) {
            results.emplace_back(ex);
            for (auto &track : player->getTracks(false)) {
                auto type = track->getTrackType();
                played += string(getTrackString(type)) + " ";
                track->addDelegate([&received, type](const Frame::Ptr &) {
                    received.emplace(type);
                    return true;
                });
            }
        });
        player->play(url);
    });
    bool finished = waitFor(poller, [&]() { return !results.empty(); });
    size_t track_count = count(tracks.begin(), tracks.end(), ' ');
    bool playing = waitFor(poller, [&]() { return received.size() == track_count; });
    poller->sync([&]() { player = nullptr; });
    expect(finished, name + "no play result");
    expect(results.size() == 1, name + "the play result is reported repeatedly");
    if (tracks.empty()) {
        expect((bool)results[0], name + "playing should fail");
        expect(results[0].getErrCode() != Err_timeout, name + "the failure is not reported until the timeout");
    } else {
        expect(!results[0], name + "playing failed: " + results[0].what());
    }
    expect(played == tracks, name + "unexpected tracks: " + played);
    expect(s_setups == tracks, name + "unexpected SETUP: " + s_setups);
    expect(playing, name + "not all the tracks have data");
}

// 组播播放时，发送rtcp使用随机端口，该端口不能开启复用，否则linux可能分配其他socket正在使用的端口；上游发来的rtcp也不能被其他socket收走
// The rtcp of multicast playing is sent from a random port. Port reuse must be disabled for it, otherwise linux may allocate a port
// used by another socket. And the rtcp from the upstream must not be received by another socket
void testMulticastRtcpPort(const EventPoller::Ptr &poller, const string &url) {
    // 上游的组播端口，允许播放器复用
    // The multicast port of the upstream, which can be reused by the player
    auto upstream = Socket::createSocket(poller, false);
    expect(upstream->bindUdpSock(0, "0.0.0.0", true), "multicast: bind upstream port failed");
    auto rtp_port = upstream->get_local_port();
    auto upstream_rtcp = Socket::createSocket(poller, false);
    expect(upstream_rtcp->bindUdpSock(0, "127.0.0.1", false), "multicast: bind upstream rtcp port failed");

    MediaPlayer::Ptr player;
    vector<Socket::Ptr> sockets;
    vector<SockException> results;
    poller->sync([&]() {
        s_sdps = { kTitle + kVideo };
        s_connections = 0;
        s_multicast_transport = "RTP/AVP;multicast;destination=239.255.0.1;port=" + to_string(rtp_port) + "-" + to_string(upstream_rtcp->get_local_port());
        player = make_shared<MediaPlayer>(poller);
        (*player)[Client::kRtpType] = Rtsp::RTP_MULTICAST;
        (*player)[Client::kWaitTrackReady] = false;
        player->setOnCreateSocket([&](const EventPoller::Ptr &) {
            sockets.emplace_back(Socket::createSocket(poller, true));
            return sockets.back();
        });
        player->setOnPlayResult([&](const SockException &ex) { results.emplace_back(ex); });
        player->play(url);
    });
    bool finished = waitFor(poller, [&]() { return !results.empty(); });
    size_t count = 0;
    int reuse = 1;
    bool received = false;
    bool stolen = false;
    auto other = Socket::createSocket(poller, false);
    poller->sync([&]() {
        other->setOnRead([&](const Buffer::Ptr &, struct sockaddr *, int) { stolen = true; });
        for (auto &sock : sockets) {
            if (sock->sockType() == SockNum::Sock_UDP && sock->get_local_port() != rtp_port) {
                ++count;
                socklen_t len = sizeof(reuse);
                getsockopt(sock->rawFD(), SOL_SOCKET, SO_REUSEADDR, (char *)&reuse, &len);
                sock->setOnRead([&](const Buffer::Ptr &, struct sockaddr *, int) { received = true; });
#if !defined(_WIN32)
                // rtcp的socket已连接上游，macos和freebsd仍允许其他socket指定该端口绑定，linux不允许，所以不检查绑定的结果。
                // windows的文档说明强行共用端口后由谁收到数据是不确定的，所以不测试
                // The rtcp socket is connected to the upstream. Another socket can still be bound to the port explicitly on macos
                // and freebsd but not on linux, so the result is not checked. It is not tested on windows, because it is documented
                // that which socket receives the data is indeterminate once the port is shared forcibly
                other->bindUdpSock(sock->get_local_port(), "0.0.0.0", true);
#endif
                auto addr = SockUtil::make_sockaddr("127.0.0.1", sock->get_local_port());
                upstream_rtcp->send("rtcp", 4, (struct sockaddr *)&addr);
            }
        }
    });
    bool arrived = waitFor(poller, [&]() { return received || stolen || count != 1; });
    poller->sync([&]() {
        player = nullptr;
        sockets.clear();
        other = nullptr;
        upstream_rtcp = nullptr;
        upstream = nullptr;
        s_multicast_transport.clear();
    });
    expect(finished, "multicast: no play result");
    expect(!results[0], string("multicast: playing failed: ") + results[0].what());
    expect(count == 1, "multicast: unexpected number of rtcp sockets: " + to_string(count));
    expect(!reuse, "multicast: port reuse is enabled for the random rtcp port");
    expect(arrived, "multicast: the rtcp from the upstream is lost");
    expect(!stolen, "multicast: the rtcp from the upstream is received by another socket");
}

// 上游暂时没有所选的track时由重试恢复
// If the selected track is temporarily missing in the upstream, playing is recovered by retrying
void testRetry(const EventPoller::Ptr &poller, const string &url) {
    ProtocolOption option;
    option.enable_mp4 = option.enable_hls = option.enable_hls_fmp4 = option.enable_ts = option.enable_fmp4 = option.enable_rtmp = false;
    PlayerProxy::Ptr proxy;
    int failed = 0;
    bool connected = false;
    poller->sync([&]() {
        s_sdps = { kTitle + kAudio, kTitle + kVideo + kAudio };
        s_connections = 0;
        s_setups.clear();
        proxy = make_shared<PlayerProxy>(MediaTuple { DEFAULT_VHOST, "live", "retry", "" }, option, -1, poller, 1, 1, 1);
        (*proxy)[Client::kPlayTrack] = TrackVideo + 1;
        proxy->setOnDisconnect([&]() { ++failed; });
        proxy->setOnConnect([&](const TranslationInfo &) { connected = true; });
        proxy->play(url);
    });
    bool ok = waitFor(poller, [&]() { return connected; });
    poller->sync([&]() { proxy = nullptr; });
    expect(ok, "retry: playing is not recovered");
    expect(failed == 1, "retry: unexpected number of failures: " + to_string(failed));
    expect(s_setups == "video ", "retry: unexpected SETUP: " + s_setups);
}

} // namespace

int main() {
    Logger::Instance().setWriter(make_shared<AsyncLogWriter>());
    EventPollerPool::setPoolSize(1);
    auto poller = EventPollerPool::Instance().getPoller();
    auto server = make_shared<TcpServer>(poller);
    server->start<FakeRtspSession>(0, "127.0.0.1");
    auto url = "rtsp://127.0.0.1:" + to_string(server->getPort()) + "/live/test";
    int failed = 0;
    auto run = [&](const function<void()> &test) {
        try {
            test();
        } catch (const exception &ex) {
            cerr << "test_rtsp_play_track failed: " << ex.what() << endl;
            ++failed;
        }
    };

    const auto both = kTitle + kVideo + kAudio;
    run([&]() { testPlay(poller, url, both, 0, "video audio "); });
    run([&]() { testPlay(poller, url, both, 1, "video "); });
    run([&]() { testPlay(poller, url, both, 2, "audio "); });
    run([&]() { testPlay(poller, url, kTitle + kVideo, 1, "video "); });
    run([&]() { testPlay(poller, url, kTitle + kAudio, 2, "audio "); });
    // 所选的不是音视频
    // Neither audio nor video is selected
    run([&]() { testPlay(poller, url, both, TrackTitle + 1, ""); });
    run([&]() { testPlay(poller, url, kTitle + kAudio, 1, ""); });
    run([&]() { testPlay(poller, url, kTitle + kVideo, 2, ""); });
    run([&]() { testMulticastRtcpPort(poller, url); });
    run([&]() { testRetry(poller, url); });

    poller->sync([&]() { server = nullptr; });
    if (!failed) {
        cout << "test_rtsp_play_track passed" << endl;
    }
    return failed;
}
