/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

// 组播播放rtsp时，收到下一个rtp后应回复PLAY(仅使用本机网络)
// PLAY should be replied after the next rtp packet when playing rtsp by multicast (only the local network is used)
#include <atomic>
#include <chrono>
#include <functional>
#include <iostream>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>
#include "Common/config.h"
#include "Network/TcpClient.h"
#include "Network/TcpServer.h"
#include "Rtsp/RtpCodec.h"
#include "Rtsp/RtspMediaSource.h"
#include "Rtsp/RtspSession.h"

using namespace std;
using namespace toolkit;
using namespace mediakit;

namespace {

void expect(bool ok, const string &msg) {
    if (!ok) {
        throw runtime_error(msg);
    }
}

bool waitFor(const function<bool()> &cond) {
    for (int i = 0; i < 1000; ++i) {
        if (cond()) {
            return true;
        }
        this_thread::sleep_for(chrono::milliseconds(10));
    }
    return cond();
}

class Client : public TcpClient {
public:
    using TcpClient::TcpClient;

    int send(const string &method, const string &url, const string &header = "") {
        auto cseq = ++_cseq;
        getPoller()->sync([&]() { SockSender::send(method + " " + url + " RTSP/1.0\r\nCSeq: " + to_string(cseq) + "\r\n" + header + "\r\n"); });
        return cseq;
    }

    string wait(int cseq) {
        string ret;
        expect(waitFor([&]() { return !(ret = response(cseq)).empty(); }), "no response of CSeq " + to_string(cseq));
        return ret;
    }

    string request(const string &method, const string &url, const string &header = "") { return wait(send(method, url, header)); }

    string response(int cseq) {
        lock_guard<mutex> lck(_mtx);
        auto pos = _data.find("\r\nCSeq: " + to_string(cseq) + "\r\n");
        auto end = _data.find("\r\n\r\n", pos == string::npos ? _data.size() : pos);
        return end == string::npos ? "" : _data.substr(_data.rfind("RTSP/1.0 ", pos), string::npos);
    }

    bool connected() const { return _connected; }

protected:
    void onConnect(const SockException &err) override { _connected = !err; }
    void onError(const SockException &) override { _connected = false; }
    void onRecv(const Buffer::Ptr &buf) override {
        lock_guard<mutex> lck(_mtx);
        _data.append(buf->data(), buf->size());
    }

private:
    int _cseq = 0;
    atomic<bool> _connected { false };
    mutex _mtx;
    string _data;
};

// 可以控制时间戳的源，range为点播的时长，直播则为空
// A source whose timestamps are under control, range is the duration of a vod, or empty for a live stream
class Source : public MediaSourceEvent {
public:
    Source(const EventPoller::Ptr &poller, const string &stream, const string &range)
        : _poller(poller)
        , _video(1, 1400, 90000, 96, 0, 0)
        , _audio(2, 1400, 8000, 8, 2, 1) {
        _poller->sync([&]() {
            _src = make_shared<RtspMediaSource>(MediaTuple(DEFAULT_VHOST, "live", stream));
            setSdp(range, true);
        });
    }
    ~Source() override {
        _poller->sync([&]() { _src = nullptr; });
    }

    void setListener(const shared_ptr<MediaSourceEvent> &listener) { _src->setListener(listener); }

    void setSdp(const string &range, bool have_video) {
        _poller->sync([&]() {
            _src->setSdp("v=0\r\no=- 0 0 IN IP4 127.0.0.1\r\ns=test\r\nc=IN IP4 127.0.0.1\r\nt=0 0\r\n" + range
                         + (have_video ? "m=video 0 RTP/AVP 96\r\na=rtpmap:96 H264/90000\r\na=control:video\r\n" : "")
                         + "m=audio 0 RTP/AVP 8\r\na=rtpmap:8 PCMA/8000/1\r\na=control:audio\r\n");
        });
    }

    // 每个track写入一个rtp
    // Writes a rtp packet of each track
    void write(uint64_t stamp_ms, bool key) {
        _poller->sync([&]() {
            string data(100, '\x41');
            _src->onWrite(_video.makeRtp(TrackVideo, data.data(), data.size(), true, stamp_ms), key);
            _src->onWrite(_audio.makeRtp(TrackAudio, data.data(), data.size(), true, stamp_ms), false);
        });
    }

    int readerCount() {
        int ret;
        _poller->sync([&]() { ret = _src->readerCount(); });
        return ret;
    }

    bool seekTo(MediaSource &, uint32_t stamp) override {
        seek_stamp = stamp;
        return true;
    }

public:
    uint32_t seek_stamp = 0;

private:
    EventPoller::Ptr _poller;
    RtpInfo _video;
    RtpInfo _audio;
    RtspMediaSource::Ptr _src;
};

// 记录会话关闭的次数
// Counts how many times the sessions are closed
atomic<int> s_closed { 0 };

class TestSession : public RtspSession {
public:
    using RtspSession::RtspSession;
    void onError(const SockException &err) override {
        ++s_closed;
        RtspSession::onError(err);
    }
};

string field(const string &response, const string &name) {
    return findSubString(response.data(), ("\r\n" + name + ": ").data(), "\r\n");
}

// 连接服务器并SETUP各个track，返回客户端以及Session头
// Connects to the server and sets up the tracks, returns the client and the Session header
shared_ptr<Client> setup(const EventPoller::Ptr &poller, uint16_t port, const string &url, const vector<string> &tracks, string &session,
                         const string &transport = "RTP/AVP;multicast") {
    // 组播的rtcp端口是rtp端口加1，可能已被其他程序占用
    // The rtcp port of multicast is the rtp port plus 1, which may be used by other programs
    for (int i = 0; i < 10; ++i) {
        auto client = make_shared<Client>(poller);
        client->startConnect("127.0.0.1", port);
        expect(waitFor([&]() { return client->connected(); }), "connect to the server failed");
        auto response = client->request("DESCRIBE", url);
        expect(start_with(response, "RTSP/1.0 200"), "DESCRIBE failed");
        session = "Session: " + field(response, "Session") + "\r\n";
        bool ok = true;
        for (auto &track : tracks) {
            response = client->request("SETUP", url + "/" + track, session + "Transport: " + transport + "\r\n");
            if (!start_with(response, "RTSP/1.0 200")) {
                // SETUP失败后，服务器会断开连接
                // The server closes the connection after a failed SETUP
                ok = false;
                break;
            }
        }
        if (ok) {
            return client;
        }
    }
    throw runtime_error("SETUP failed");
}

// 发送PLAY并等待服务器处理完毕，写入下一个rtp之前不应回复；readers为此时读取器的个数
// Sends PLAY and waits until it is handled by the server, it should not be replied before the next rtp packet is written; readers is
// the number of the readers at this time
int play(Client &client, const string &url, const string &header, Source &src, int readers = 2) {
    auto cseq = client.send("PLAY", url, header);
    expect(waitFor([&]() { return src.readerCount() == readers; }), "not waiting for the next rtp packet");
    expect(client.response(cseq).empty(), "replied before the next rtp packet");
    return cseq;
}

} // namespace

int main() {
    Logger::Instance().setWriter(std::make_shared<AsyncLogWriter>());
    // 每个rtp立即写入gop缓存
    // Each rtp packet is written to the gop cache at once
    mINI::Instance()[Rtsp::kLowLatency] = 1;
    EventPollerPool::setPoolSize(1);
    auto poller = EventPollerPool::Instance().getPoller();
    auto server = make_shared<TcpServer>(poller);
    server->start<TestSession>(0, "127.0.0.1");
    const string base = "rtsp://127.0.0.1/live/";
    int failed = 0;
    auto run = [&](const string &name, const function<void(const string &url)> &func) {
        try {
            func(base + name);
        } catch (exception &ex) {
            cerr << "test failed: " << name << ": " << ex.what() << endl;
            ++failed;
        }
    };
    auto check = [](const string &response, const string &rtp_info, const string &range) {
        expect(start_with(response, "RTSP/1.0 200"), "PLAY failed");
        expect(field(response, "RTP-Info") == rtp_info, "unexpected RTP-Info: " + field(response, "RTP-Info"));
        expect(field(response, "Range") == range, "unexpected Range: " + field(response, "Range"));
    };

    run("live", [&](const string &url) {
        Source src(poller, "live", "");
        src.write(1000, true);
        src.write(1040, false);
        string session;
        auto client = setup(poller, server->getPort(), url, { "video", "audio" }, session);
        // 播放器收不到gop缓存中的rtp，RTP-Info应为下一个rtp的信息
        // The player does not receive the rtp packets in the gop cache, RTP-Info should be about the next one
        auto cseq = play(*client, url, session, src);
        src.write(1080, false);
        check(client->wait(cseq), "url=" + url + "/video;seq=2;rtptime=97200,url=" + url + "/audio;seq=2;rtptime=8640", "npt=0.00-");
        // 回复后只剩下RtpMultiCaster的读取器
        // Only the reader of RtpMultiCaster is left after the reply
        expect(src.readerCount() == 1, "the reader is not released");

        // 再次播放，以及第二个客户端
        // Play again, and by another client
        cseq = play(*client, url, session, src);
        auto client2 = setup(poller, server->getPort(), url, { "audio" }, session);
        auto cseq2 = play(*client2, url, session, src, 3);
        src.write(1120, false);
        check(client->wait(cseq), "url=" + url + "/video;seq=3;rtptime=100800,url=" + url + "/audio;seq=3;rtptime=8960", "npt=0.00-");
        check(client2->wait(cseq2), "url=" + url + "/audio;seq=3;rtptime=8960", "npt=0.00-");
        expect(src.readerCount() == 1, "the reader is not released");
    });

    // 等待下一个rtp期间收到其他请求，两者的回复都应使用各自的CSeq
    // Another request is received while waiting for the next rtp packet, each response should have the CSeq of its own request
    run("cseq", [&](const string &url) {
        Source src(poller, "cseq", "");
        src.write(1000, true);
        string session;
        auto client = setup(poller, server->getPort(), url, { "video", "audio" }, session);
        auto cseq = play(*client, url, session, src);
        expect(!field(client->request("OPTIONS", url), "Public").empty(), "unexpected response of OPTIONS");
        expect(client->response(cseq).empty(), "replied before the next rtp packet");
        src.write(1040, false);
        check(client->wait(cseq), "url=" + url + "/video;seq=1;rtptime=93600,url=" + url + "/audio;seq=1;rtptime=8320", "npt=0.00-");
    });

    // 等待下一个rtp期间收到的请求也在异步等待，回复PLAY不能影响其CSeq
    // The request received while waiting for the next rtp packet is also waiting asynchronously, and its CSeq should not be affected by the
    // reply to PLAY
    run("cseq_async", [&](const string &url) {
        Source src(poller, "cseq_async", "");
        src.write(1000, true);
        string session;
        auto client = setup(poller, server->getPort(), url, { "video", "audio" }, session);
        auto cseq = play(*client, url, session, src);
        atomic<bool> waiting { false };
        function<void(const string &)> on_realm;
        NoticeCenter::Instance().addListener(&src, Broadcast::kBroadcastOnGetRtspRealm, [&](BroadcastOnGetRtspRealmArgs) {
            on_realm = invoker;
            waiting = true;
        });
        onceToken token(nullptr, [&]() { NoticeCenter::Instance().delListener(&src); });
        auto cseq2 = client->send("DESCRIBE", url);
        expect(waitFor([&]() { return waiting.load(); }), "no realm event");
        src.write(1040, false);
        check(client->wait(cseq), "url=" + url + "/video;seq=1;rtptime=93600,url=" + url + "/audio;seq=1;rtptime=8320", "npt=0.00-");
        on_realm("");
        expect(field(client->wait(cseq2), "Content-Type") == "application/sdp", "unexpected response of DESCRIBE");
    });

    run("vod", [&](const string &url) {
        auto src = make_shared<Source>(poller, "vod", "a=range:npt=0-10\r\n");
        poller->sync([&]() { src->setListener(src); });
        src->write(1000, true);
        string session;
        auto client = setup(poller, server->getPort(), url, { "video", "audio" }, session);
        auto cseq = play(*client, url, session + "Range: npt=5.00-\r\n", *src);
        expect(src->seek_stamp == 5000, "not seeked");
        src->write(5000, true);
        check(client->wait(cseq), "url=" + url + "/video;seq=1;rtptime=450000,url=" + url + "/audio;seq=1;rtptime=40000", "npt=5.00-10.00");

        // 暂停后恢复，应返回当前位置
        // The current position should be returned when resuming after a pause
        client->request("PAUSE", url, session);
        cseq = play(*client, url, session, *src);
        src->write(5040, false);
        check(client->wait(cseq), "url=" + url + "/video;seq=2;rtptime=453600,url=" + url + "/audio;seq=2;rtptime=40320", "npt=5.04-10.00");
    });

    // 等待下一个rtp期间收到DESCRIBE，PLAY的回复仍是该请求的track和时长，即使源的sdp已改变
    // DESCRIBE is received while waiting for the next rtp packet, PLAY is still replied with the tracks and the duration of its own request,
    // even if the sdp of the source is changed
    for (bool changed : { false, true }) {
        run(changed ? "describe_changed" : "describe", [&](const string &url) {
            auto src = make_shared<Source>(poller, url.substr(base.size()), "a=range:npt=0-10\r\n");
            poller->sync([&]() { src->setListener(src); });
            src->write(1000, true);
            string session;
            auto client = setup(poller, server->getPort(), url, { "video", "audio" }, session);
            auto cseq = play(*client, url, session + "Range: npt=5.00-\r\n", *src);
            if (changed) {
                src->setSdp("", false);
            }
            expect(field(client->request("DESCRIBE", url), "Content-Type") == "application/sdp", "unexpected response of DESCRIBE");
            expect(client->response(cseq).empty(), "replied before the next rtp packet");
            src->write(5000, true);
            check(client->wait(cseq), "url=" + url + "/video;seq=1;rtptime=450000,url=" + url + "/audio;seq=1;rtptime=40000", "npt=5.00-10.00");
        });
    }

    // 等待跳转后的关键帧期间SETUP其他track，PLAY的回复不包含该track
    // Another track is set up while waiting for the key frame after seeking, it is not in the response of PLAY
    run("setup", [&](const string &url) {
        auto src = make_shared<Source>(poller, "setup", "a=range:npt=0-10\r\n");
        poller->sync([&]() { src->setListener(src); });
        src->write(1000, true);
        const string transport = "RTP/AVP/TCP;unicast;interleaved=0-1";
        string session;
        auto client = setup(poller, server->getPort(), url, { "video" }, session, transport);
        auto cseq = play(*client, url, session + "Range: npt=5.00-\r\n", *src, 1);
        auto response = client->request("SETUP", url + "/audio", session + "Transport: " + transport + "\r\n");
        expect(start_with(response, "RTSP/1.0 200"), "SETUP failed");
        src->write(5000, true);
        auto rtp_info = field(client->wait(cseq), "RTP-Info");
        expect(rtp_info == "url=" + url + "/video;seq=1;rtptime=450000", "unexpected RTP-Info: " + rtp_info);
    });

    // 流注销时，会话只关闭一次，不管是否已经回复PLAY
    // The session is closed only once when the stream is unregistered, no matter whether PLAY has been replied
    for (bool replied : { true, false }) {
        run(replied ? "detach_replied" : "detach_waiting", [&](const string &url) {
            auto src = make_shared<Source>(poller, url.substr(base.size()), "");
            src->write(1000, true);
            string session;
            auto client = setup(poller, server->getPort(), url, { "video", "audio" }, session);
            auto cseq = play(*client, url, session, *src);
            if (replied) {
                src->write(1040, false);
                client->wait(cseq);
            }
            s_closed = 0;
            src = nullptr;
            expect(waitFor([&]() { return !client->connected(); }), "not disconnected");
            // 等待已提交的任务全部执行完毕
            // Wait until all the submitted tasks are done
            for (int i = 0; i < 3; ++i) {
                poller->sync([]() {});
            }
            expect(s_closed == 1, "closed " + to_string(s_closed) + " times");
        });
    }

    // 其他传输方式立即发送gop缓存，并保留读取器
    // Other transports send the gop cache at once, and keep the reader
    run("tcp", [&](const string &url) {
        Source src(poller, "tcp", "");
        src.write(1000, true);
        src.write(1040, false);
        string session;
        auto client = setup(poller, server->getPort(), url, { "video" }, session, "RTP/AVP/TCP;unicast;interleaved=0-1");
        check(client->request("PLAY", url, session), "url=" + url + "/video;seq=0;rtptime=90000", "npt=0.00-");
        expect(src.readerCount() == 1, "the reader should be kept");
    });

    poller->sync([&]() { server = nullptr; });
    if (!failed) {
        cout << "all rtsp multicast tests passed" << endl;
    }
    return failed;
}
