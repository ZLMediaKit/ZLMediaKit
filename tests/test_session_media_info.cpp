/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

// 异步事件返回时，必须继续处理发起该事件时的流，而不是会话最新的流
// When an asynchronous event returns, the stream which emitted the event must be handled, instead of the latest one of the session
#include <atomic>
#include <chrono>
#include <iostream>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include "Common/Device.h"
#include "Common/config.h"
#include "Extension/Factory.h"
#include "Http/HttpSession.h"
#include "Network/TcpClient.h"
#include "Network/TcpServer.h"
#include "Rtmp/RtmpPlayerImp.h"
#include "Rtmp/RtmpPusher.h"
#include "Rtmp/RtmpSession.h"
#include "Rtsp/RtspSession.h"
#include "Util/NoticeCenter.h"

using namespace std;
using namespace toolkit;
using namespace mediakit;

namespace {

void expect(bool ok, const string &msg) {
    if (!ok) {
        throw runtime_error(msg);
    }
}

bool waitFor(const function<bool()> &cond, int timeout_ms = 10000) {
    for (int i = 0; i < timeout_ms / 10; ++i) {
        if (cond()) {
            return true;
        }
        this_thread::sleep_for(chrono::milliseconds(10));
    }
    return cond();
}

// 记录收到的播放、推流事件，由用例决定何时返回结果
// Records the play and publish events, and the test cases decide when to return the results
class PendingEvents {
public:
    PendingEvents() {
        NoticeCenter::Instance().addListener(this, Broadcast::kBroadcastMediaPlayed, [this](BroadcastMediaPlayedArgs) {
            lock_guard<mutex> lck(_mtx);
            _pending[args.stream] = [invoker]() { invoker(""); };
        });
        NoticeCenter::Instance().addListener(this, Broadcast::kBroadcastMediaPublish, [this](BroadcastMediaPublishArgs) {
            lock_guard<mutex> lck(_mtx);
            _pending[args.stream] = [invoker]() { invoker("", ProtocolOption()); };
        });
    }

    ~PendingEvents() { NoticeCenter::Instance().delListener(this); }

    void wait(const string &stream) {
        expect(waitFor([&]() {
            lock_guard<mutex> lck(_mtx);
            return _pending.count(stream) != 0;
        }), "event not received: " + stream);
    }

    void finish(const string &stream) {
        function<void()> cb;
        {
            lock_guard<mutex> lck(_mtx);
            cb = _pending[stream];
        }
        cb();
    }

private:
    mutex _mtx;
    map<string, function<void()>> _pending;
};

class RawClient : public TcpClient {
public:
    using TcpClient::TcpClient;
    void onRecv(const Buffer::Ptr &buf) override {
        lock_guard<mutex> lck(_mtx);
        _data.append(buf->data(), buf->size());
    }
    void onConnect(const SockException &err) override { _connected = !err; }
    void onError(const SockException &) override {}
    bool connected() const { return _connected; }
    bool received(const string &str) {
        lock_guard<mutex> lck(_mtx);
        return _data.find(str) != string::npos;
    }

private:
    mutex _mtx;
    atomic<bool> _connected { false };
    string _data;
};

class TestRtmpPlayer : public RtmpPlayerImp {
public:
    using RtmpPlayerImp::RtmpPlayerImp;
    void playOther(const string &stream) {
        AMFEncoder enc;
        enc << "play" << 100.0 << nullptr << stream;
        sendRequest(MSG_CMD, enc.data());
    }
};

class TestRtmpPusher : public RtmpPusherImp {
public:
    using RtmpPusherImp::RtmpPusherImp;
    void publishOther(const string &stream) {
        AMFEncoder enc;
        enc << "publish" << 100.0 << nullptr << stream << "live";
        sendRequest(MSG_CMD, enc.data());
    }
};

DevChannel::Ptr makeDevice(const string &stream, CodecId codec) {
    ProtocolOption option;
    option.enable_hls = option.enable_hls_fmp4 = option.enable_mp4 = false;
    auto dev = make_shared<DevChannel>(MediaTuple(DEFAULT_VHOST, "live", stream), 0.0f, option);
    AudioInfo info;
    info.codecId = codec;
    info.iSampleRate = 8000;
    info.iChannel = 1;
    info.iSampleBit = 16;
    dev->initAudio(info);
    dev->addTrackCompleted();
    string data(320, '\0');
    for (int i = 0; i < 10; ++i) {
        dev->inputFrame(Factory::getFrameFromPtr(codec, data.data(), data.size(), i * 40, i * 40));
    }
    return dev;
}

MediaSource::Ptr findSource(const string &schema, const string &stream) {
    return MediaSource::find(schema, DEFAULT_VHOST, "live", stream);
}

int readerCount(const string &stream) {
    auto src = findSource(RTMP_SCHEMA, stream);
    return src ? src->readerCount() : -1;
}

shared_ptr<RawClient> connectTo(const EventPoller::Ptr &poller, uint16_t port) {
    auto client = make_shared<RawClient>(poller);
    client->startConnect("127.0.0.1", port);
    // 连接成功后才能发送数据，alive()在连接过程中也返回true
    // Data can only be sent after being connected, alive() also returns true while connecting
    expect(waitFor([&]() { return client->connected(); }), "connect to the server failed");
    return client;
}

template <typename Client>
void sendData(const EventPoller::Ptr &poller, const Client &client, const string &data) {
    poller->sync([&]() { client->SockSender::send(data); });
}

void checkReaders(const string &name) {
    expect(waitFor([]() { return readerCount("play_a") > 0 || readerCount("play_b") > 0; }), name + ": no stream is played");
    expect(readerCount("play_a") == 1 && readerCount("play_b") == 0, name + ": another stream is played");
}

void testHttpPlay(const EventPoller::Ptr &poller) {
    PendingEvents events;
    auto server = make_shared<TcpServer>(poller);
    server->start<HttpSession>(0, "127.0.0.1");
    auto client = connectTo(poller, server->getPort());
    sendData(poller, client, "GET /live/play_a.live.flv HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n");
    events.wait("play_a");
    sendData(poller, client, "GET /live/play_b.live.flv HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n");
    events.wait("play_b");
    events.finish("play_a");
    checkReaders("http play");
    poller->sync([&]() {
        client = nullptr;
        server = nullptr;
    });
}

void testRtmpPlay(const EventPoller::Ptr &poller) {
    PendingEvents events;
    auto server = make_shared<TcpServer>(poller);
    server->start<RtmpSession>(0, "127.0.0.1");
    shared_ptr<TestRtmpPlayer> player;
    poller->sync([&]() {
        player = make_shared<TestRtmpPlayer>(poller);
        player->play("rtmp://127.0.0.1:" + to_string(server->getPort()) + "/live/play_a");
    });
    events.wait("play_a");
    poller->sync([&]() { player->playOther("play_b"); });
    events.wait("play_b");
    events.finish("play_a");
    checkReaders("rtmp play");
    poller->sync([&]() {
        player = nullptr;
        server = nullptr;
    });
}

void testRtmpPublish(const EventPoller::Ptr &poller) {
    PendingEvents events;
    auto server = make_shared<TcpServer>(poller);
    server->start<RtmpSession>(0, "127.0.0.1");
    auto src = dynamic_pointer_cast<RtmpMediaSource>(findSource(RTMP_SCHEMA, "play_a"));
    expect(src != nullptr, "rtmp source should be registered");
    shared_ptr<TestRtmpPusher> pusher;
    poller->sync([&]() {
        pusher = make_shared<TestRtmpPusher>(poller, src);
        pusher->publish("rtmp://127.0.0.1:" + to_string(server->getPort()) + "/live/rtmp_push_a");
    });
    events.wait("rtmp_push_a");
    poller->sync([&]() { pusher->publishOther("rtmp_push_b"); });
    events.wait("rtmp_push_b");
    events.finish("rtmp_push_a");
    expect(waitFor([]() { return findSource(RTMP_SCHEMA, "rtmp_push_a") || findSource(RTMP_SCHEMA, "rtmp_push_b"); }), "rtmp publish: no stream is published");
    expect(!findSource(RTMP_SCHEMA, "rtmp_push_b"), "rtmp publish: another stream is published");
    poller->sync([&]() {
        pusher = nullptr;
        server = nullptr;
    });
}

string makeAnnounce(const string &stream, int cseq) {
    string sdp = "v=0\r\no=- 0 0 IN IP4 127.0.0.1\r\ns=test\r\nc=IN IP4 127.0.0.1\r\nt=0 0\r\n"
                 "m=audio 0 RTP/AVP 8\r\na=rtpmap:8 PCMA/8000/1\r\na=control:streamid=0\r\n";
    return "ANNOUNCE rtsp://127.0.0.1/live/" + stream + ".sdp RTSP/1.0\r\nCSeq: " + to_string(cseq)
        + "\r\nContent-Type: application/sdp\r\nContent-Length: " + to_string(sdp.size()) + "\r\n\r\n" + sdp;
}

// 同一个rtsp连接不能既播放又推流
// A rtsp connection can not be used to play and publish at the same time
void testRtspPlayAndPublish(const EventPoller::Ptr &poller) {
    auto describe = [](const string &stream) {
        return "DESCRIBE rtsp://127.0.0.1/live/" + stream + " RTSP/1.0\r\nCSeq: 1\r\nAccept: application/sdp\r\n\r\n";
    };
    PendingEvents events;
    auto server = make_shared<TcpServer>(poller);
    server->start<RtspSession>(0, "127.0.0.1");
    auto player = connectTo(poller, server->getPort());
    sendData(poller, player, describe("play_a"));
    events.wait("play_a");
    sendData(poller, player, makeAnnounce("play_b", 2));
    expect(waitFor([&]() { return player->received("RTSP/1.0 455"); }), "rtsp play: publishing should be refused");

    auto pusher = connectTo(poller, server->getPort());
    sendData(poller, pusher, makeAnnounce("rtsp_push_c", 1));
    events.wait("rtsp_push_c");
    sendData(poller, pusher, describe("play_b"));
    expect(waitFor([&]() { return pusher->received("RTSP/1.0 455"); }), "rtsp publish: playing should be refused");
    poller->sync([&]() {
        player = nullptr;
        pusher = nullptr;
        server = nullptr;
    });
}

// 播放前可以重复DESCRIBE(例如密码认证)
// DESCRIBE can be sent repeatedly before playing (e.g. for the password authentication)
void testRtspDescribeTwice(const EventPoller::Ptr &poller) {
    PendingEvents events;
    auto server = make_shared<TcpServer>(poller);
    server->start<RtspSession>(0, "127.0.0.1");
    auto client = connectTo(poller, server->getPort());
    for (int i = 1; i <= 2; ++i) {
        sendData(poller, client, "DESCRIBE rtsp://127.0.0.1/live/play_a RTSP/1.0\r\nCSeq: " + to_string(i) + "\r\nAccept: application/sdp\r\n\r\n");
        if (i == 1) {
            events.wait("play_a");
            events.finish("play_a");
        }
        expect(waitFor([&]() { return client->received("CSeq: " + to_string(i)); }), "rtsp play: no response received");
    }
    expect(client->received("RTP/AVP 8") && !client->received("RTSP/1.0 4"), "rtsp play: unexpected response");
    poller->sync([&]() {
        client = nullptr;
        server = nullptr;
    });
}

void testRtspPublish(const EventPoller::Ptr &poller) {
    PendingEvents events;
    auto server = make_shared<TcpServer>(poller);
    server->start<RtspSession>(0, "127.0.0.1");
    auto client = connectTo(poller, server->getPort());
    sendData(poller, client, makeAnnounce("rtsp_push_a", 1));
    events.wait("rtsp_push_a");
    sendData(poller, client, makeAnnounce("rtsp_push_b", 2));
    events.wait("rtsp_push_b");
    events.finish("rtsp_push_a");
    expect(waitFor([&]() { return client->received("200 OK"); }), "rtsp publish: no response received");
    sendData(poller, client, "SETUP rtsp://127.0.0.1/live/rtsp_push_a.sdp/streamid=0 RTSP/1.0\r\nCSeq: 3\r\n"
                             "Transport: RTP/AVP/TCP;unicast;interleaved=0-1\r\n\r\n");
    expect(waitFor([&]() { return client->received("interleaved=0-1"); }), "rtsp publish: setup failed");
    // 收到rtp后流才会注册
    // The stream is registered after receiving rtp packets
    for (int i = 0; i < 10; ++i) {
        string rtp(4 + 12 + 160, '\0');
        rtp[0] = '$';
        rtp[3] = (char)(12 + 160);
        rtp[4] = (char)0x80;
        rtp[5] = 8;
        rtp[7] = (char)i;
        auto stamp = i * 160;
        rtp[10] = (char)(stamp >> 8);
        rtp[11] = (char)stamp;
        rtp[15] = 1;
        sendData(poller, client, rtp);
    }
    expect(waitFor([]() { return findSource(RTSP_SCHEMA, "rtsp_push_a") || findSource(RTSP_SCHEMA, "rtsp_push_b"); }), "rtsp publish: no stream is published");
    expect(!findSource(RTSP_SCHEMA, "rtsp_push_b"), "rtsp publish: another stream is published");
    poller->sync([&]() {
        client = nullptr;
        server = nullptr;
    });
}

// 组播只能用于播放
// Multicast can only be used to play
void testRtspPublishMulticast(const EventPoller::Ptr &poller) {
    PendingEvents events;
    auto server = make_shared<TcpServer>(poller);
    server->start<RtspSession>(0, "127.0.0.1");
    auto client = connectTo(poller, server->getPort());
    sendData(poller, client, makeAnnounce("rtsp_push_d", 1));
    events.wait("rtsp_push_d");
    events.finish("rtsp_push_d");
    expect(waitFor([&]() { return client->received("200 OK"); }), "rtsp multicast: no response received");
    sendData(poller, client, makeAnnounce("play_b", 2));
    events.wait("play_b");
    sendData(poller, client, "SETUP rtsp://127.0.0.1/live/play_b.sdp/streamid=0 RTSP/1.0\r\nCSeq: 3\r\n"
                             "Transport: RTP/AVP;multicast\r\n\r\n");
    expect(waitFor([&]() { return client->received("CSeq: 3"); }), "rtsp multicast: no response received");
    expect(client->received("RTSP/1.0 461"), "rtsp multicast: publishing by multicast should be refused");
    poller->sync([&]() {
        client = nullptr;
        server = nullptr;
    });
}

} // namespace

int main() {
    Logger::Instance().setWriter(std::make_shared<AsyncLogWriter>());
    EventPollerPool::setPoolSize(1);
    auto poller = EventPollerPool::Instance().getPoller();
    DevChannel::Ptr dev_a, dev_b;
    poller->sync([&]() {
        dev_a = makeDevice("play_a", CodecG711A);
        dev_b = makeDevice("play_b", CodecG711U);
    });
    int failed = 0;
    for (auto &test : { testHttpPlay, testRtmpPlay, testRtmpPublish, testRtspPlayAndPublish, testRtspDescribeTwice, testRtspPublish,
                        testRtspPublishMulticast }) {
        try {
            test(poller);
            // 等待上一个用例的播放者断开
            // Wait for the player of the last case to be disconnected
            expect(waitFor([]() { return readerCount("play_a") == 0 && readerCount("play_b") == 0; }), "player is not released");
        } catch (exception &ex) {
            cerr << "test failed: " << ex.what() << endl;
            ++failed;
        }
    }
    poller->sync([&]() {
        dev_a = nullptr;
        dev_b = nullptr;
    });
    if (!failed) {
        cout << "all session media info tests passed" << endl;
    }
    return failed;
}
