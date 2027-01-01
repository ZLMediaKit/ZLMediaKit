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
#include <functional>
#include <iostream>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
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
#include "Util/MD5.h"
#include "Util/NoticeCenter.h"
#include "Util/base64.h"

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

// 记录收到的事件，由用例决定何时返回结果，参数为错误信息(密码事件则为密码)
// Records the events, and the test cases decide when to return the results; the argument is the error (or the password)
class PendingEvents {
public:
    PendingEvents(bool password = false) {
        NoticeCenter::Instance().addListener(this, Broadcast::kBroadcastMediaPlayed, [this](BroadcastMediaPlayedArgs) {
            add(args.stream, args, [invoker](const string &err) { invoker(err); });
        });
        NoticeCenter::Instance().addListener(this, Broadcast::kBroadcastMediaPublish, [this](BroadcastMediaPublishArgs) {
            add(args.stream, args, [invoker](const string &err) { invoker(err, ProtocolOption()); });
        });
        NoticeCenter::Instance().addListener(this, Broadcast::kBroadcastNotFoundStream, [this](BroadcastNotFoundStreamArgs) {
            add("not found:" + args.stream, args, [closePlayer](const string &) { closePlayer(); });
        });
        if (!password) {
            return;
        }
        NoticeCenter::Instance().addListener(this, Broadcast::kBroadcastOnGetRtspRealm, [this](BroadcastOnGetRtspRealmArgs) {
            add("realm:" + args.stream, args, [invoker](const string &realm) { invoker(realm); });
        });
        NoticeCenter::Instance().addListener(this, Broadcast::kBroadcastOnRtspAuth, [this](BroadcastOnRtspAuthArgs) {
            add("password:" + args.stream, args, [invoker](const string &pwd) { invoker(false, pwd); });
        });
    }

    ~PendingEvents() { NoticeCenter::Instance().delListener(this); }

    // 等待第count个还没有返回结果的事件
    // Waits for the number count event whose result is not returned
    MediaInfo wait(const string &name, size_t count = 1) {
        expect(waitFor([&]() {
            lock_guard<mutex> lck(_mtx);
            return _pending[name].size() >= count;
        }), "event not received: " + name);
        lock_guard<mutex> lck(_mtx);
        return _pending[name][count - 1].first;
    }

    // 所有的事件都已返回结果，用于确认某个请求没有触发事件
    // The results of all the events are returned, used to make sure that a request does not emit an event
    void checkNone() {
        lock_guard<mutex> lck(_mtx);
        for (auto &pr : _pending) {
            expect(pr.second.empty(), "unexpected event: " + pr.first);
        }
    }

    void finish(const string &name, const string &result = "", size_t index = 0) {
        function<void(const string &)> cb;
        {
            lock_guard<mutex> lck(_mtx);
            auto &events = _pending[name];
            cb = events[index].second;
            events.erase(events.begin() + index);
        }
        cb(result);
    }

    // 与WebHook一致，在会话所属线程返回成功，如果抛出异常则再返回一次失败
    // The same as WebHook, returns success in the thread of the session, and returns again with an error if an exception is thrown
    void finishAsWebHook(const EventPoller::Ptr &poller, const string &name) {
        poller->sync([&]() {
            auto cb = _pending[name][0].second;
            try {
                finish(name);
            } catch (exception &ex) {
                cb(ex.what());
            }
        });
    }

private:
    void add(const string &name, const MediaInfo &info, function<void(const string &)> cb) {
        lock_guard<mutex> lck(_mtx);
        _pending[name].emplace_back(info, std::move(cb));
    }

private:
    mutex _mtx;
    map<string, vector<pair<MediaInfo, function<void(const string &)>>>> _pending;
};

// 记录会话断开时上报的流量统计
// Records the traffic statistics reported when a session is disconnected
class FlowReports {
public:
    FlowReports() {
        NoticeCenter::Instance().addListener(this, Broadcast::kBroadcastFlowReport, [this](BroadcastFlowReportArgs) {
            lock_guard<mutex> lck(_mtx);
            _reports.emplace_back((isPlayer ? "play " : "publish ") + args.app + "/" + args.stream);
        });
    }

    ~FlowReports() { NoticeCenter::Instance().delListener(this); }

    void check(const string &expected) {
        expect(waitFor([&]() {
            lock_guard<mutex> lck(_mtx);
            return !_reports.empty();
        }), "no traffic is reported");
        lock_guard<mutex> lck(_mtx);
        expect(_reports.size() == 1 && _reports[0] == expected, "traffic of \"" + expected + "\" expected, but got \"" + _reports[0] + "\"");
        _reports.clear();
    }

private:
    mutex _mtx;
    vector<string> _reports;
};

class RawClient : public TcpClient {
public:
    using TcpClient::TcpClient;
    void onRecv(const Buffer::Ptr &buf) override {
        lock_guard<mutex> lck(_mtx);
        _data.append(buf->data(), buf->size());
    }
    void onConnect(const SockException &err) override { _connected = !err; }
    void onError(const SockException &) override { _connected = false; }
    bool connected() const { return _connected; }
    bool received(const string &str) {
        lock_guard<mutex> lck(_mtx);
        return _data.find(str) != string::npos;
    }

    // CSeq对应的rtsp回复
    // The rtsp response of the CSeq
    string rtspResponse(int cseq) {
        static const string kBegin = "RTSP/1.0 ";
        lock_guard<mutex> lck(_mtx);
        for (size_t pos = _data.find(kBegin); pos != string::npos;) {
            auto next = _data.find(kBegin, pos + kBegin.size());
            auto response = _data.substr(pos, next == string::npos ? next : next - pos);
            auto header_end = response.find("\r\n\r\n");
            if (header_end != string::npos && response.find("\r\nCSeq: " + to_string(cseq) + "\r\n") < header_end) {
                return response;
            }
            pos = next;
        }
        return "";
    }

    void checkRtspResponse(int cseq, const string &expected) {
        expect(waitFor([&]() { return !rtspResponse(cseq).empty(); }, 3000), "no response of CSeq " + to_string(cseq));
        expect(rtspResponse(cseq).find(expected) != string::npos, "unexpected response of CSeq " + to_string(cseq));
    }

    // 该请求只能回复一次
    // The request must be replied only once
    void checkRepliedOnce(int cseq) {
        lock_guard<mutex> lck(_mtx);
        auto str = "\r\nCSeq: " + to_string(cseq) + "\r\n";
        expect(_data.find(str) != string::npos && _data.find(str) == _data.rfind(str), "not replied exactly once, CSeq " + to_string(cseq));
    }

private:
    mutex _mtx;
    atomic<bool> _connected { false };
    string _data;
};

// 可以发送任意rtmp命令，并记录收到的onStatus
// Sends any rtmp commands and records the received onStatus
class RawRtmpClient : public TcpClient, public RtmpProtocol {
public:
    using Ptr = std::shared_ptr<RawRtmpClient>;
    using TcpClient::TcpClient;

    static Ptr create(const EventPoller::Ptr &poller, uint16_t port, const string &app = "live") {
        auto ret = make_shared<RawRtmpClient>(poller);
        ret->startConnect("127.0.0.1", port);
        expect(waitFor([&]() { return ret->_handshaked.load(); }), "rtmp handshake failed");
        ret->sendConnect(app);
        return ret;
    }

    void sendConnect(const string &app, const string &schema = "rtmp") {
        AMFValue obj(AMF_OBJECT);
        obj.set("app", app);
        obj.set("tcUrl", schema + "://127.0.0.1/" + app);
        AMFEncoder enc;
        enc << "connect" << 1.0 << obj;
        sendCommand(enc, 0);
    }

    // stream_index与id一致，用于区分是哪个请求的回复
    // stream_index is the same as id, used to tell which request is replied
    void sendStream(const string &cmd, int id, const string &stream) {
        AMFEncoder enc;
        enc << cmd << (double)id << nullptr << stream << "live";
        sendCommand(enc, id);
    }

    // 发送count个G711A音频包
    // Sends count audio packets of G711A
    void sendAudio(int stamp, int count) {
        getPoller()->sync([&]() {
            for (int i = 0; i < count; ++i) {
                sendRtmp(MSG_AUDIO, 1, string(1, '\x72') + string(160, '\0'), stamp + i * 20, CHUNK_AUDIO);
            }
        });
    }

    void checkConnected() {
        expect(waitFor([&]() { return _connected.load(); }), "no response of the connect command");
    }

    // 连接被服务器断开后，检查收到的所有onStatus
    // Checks all the received onStatus after being disconnected by the server
    void checkAllStatus(const string &expected) {
        expect(waitFor([&]() { return _closed.load(); }), "not disconnected by the server");
        expect(allStatus() == expected, "\"" + expected + "\" expected, but got " + allStatus());
    }

    // 检查某个请求收到的onStatus
    // Checks the onStatus received by a request
    void checkStatus(int id, const string &code, const string &details = "") {
        auto str = to_string(id) + " " + to_string(id) + " " + code + " " + details;
        auto ok = waitFor([&]() { return allStatus().find("[" + str + "]") != string::npos; }, 3000);
        expect(ok, "\"" + str + "\" expected, but got " + allStatus());
    }

protected:
    void onConnect(const SockException &err) override {
        if (!err) {
            startClientSession([this]() { _handshaked = true; });
        }
    }
    void onError(const SockException &) override { _closed = true; }
    void onRecv(const Buffer::Ptr &buf) override { onParseRtmp(buf->data(), buf->size()); }
    void onSendRawData(Buffer::Ptr buffer) override { TcpClient::send(std::move(buffer)); }
    void onRtmpChunk(RtmpPacket::Ptr packet) override {
        if (packet->type_id != MSG_CMD) {
            return;
        }
        AMFDecoder dec(packet->buffer, 0);
        auto cmd = dec.load<string>();
        if (cmd == "_result") {
            _connected = true;
        }
        if (cmd != "onStatus") {
            return;
        }
        auto id = dec.load<AMFValue>().as_integer();
        dec.load<AMFValue>();
        auto status = dec.load<AMFValue>();
        auto details = status["details"];
        lock_guard<mutex> lck(_mtx);
        _status.emplace_back(to_string(packet->stream_index) + " " + to_string(id) + " " + status["code"].as_string() + " "
                             + (details.type() == AMF_STRING ? details.as_string() : ""));
    }

private:
    string allStatus() {
        lock_guard<mutex> lck(_mtx);
        string ret;
        for (auto &status : _status) {
            ret += "[" + status + "]";
        }
        return ret;
    }

    void sendCommand(const AMFEncoder &enc, int stream_index) {
        getPoller()->sync([&]() { sendRtmp(MSG_CMD, stream_index, enc.data(), 0, CHUNK_CLIENT_REQUEST_BEFORE); });
    }

private:
    mutex _mtx;
    atomic<bool> _handshaked { false };
    atomic<bool> _connected { false };
    atomic<bool> _closed { false };
    vector<string> _status;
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

// 正在推的流没有被其他请求影响：来源网址不变，并且在send之后收到数据
// The stream being published is not affected by another request: its origin url is not changed, and it receives data after send is called
void checkPublishing(const EventPoller::Ptr &poller, const string &schema, const string &stream, const string &url, const function<void()> &send) {
    auto src = findSource(schema, stream);
    expect(src != nullptr, "the stream is not published any more");
    auto bytes = [&]() {
        size_t ret;
        poller->sync([&]() { ret = src->getTotalBytes(TrackAudio); });
        return ret;
    };
    auto last = bytes();
    send();
    expect(waitFor([&]() { return bytes() > last; }), "the published stream does not receive data");
    string origin;
    poller->sync([&]() { origin = src->getOriginUrl(); });
    expect(origin == url, "unexpected origin url: " + origin);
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
    FlowReports reports;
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
    poller->sync([&]() { client = nullptr; });
    reports.check("play live/play_a");
    poller->sync([&]() { server = nullptr; });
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

string makeAnnounce(const string &stream, int cseq, bool have_video = false, const string &suffix = ".sdp", const string &schema = "rtsp") {
    string sdp = "v=0\r\no=- 0 0 IN IP4 127.0.0.1\r\ns=test\r\nc=IN IP4 127.0.0.1\r\nt=0 0\r\n"
                 "m=audio 0 RTP/AVP 8\r\na=rtpmap:8 PCMA/8000/1\r\na=control:streamid=0\r\n";
    if (have_video) {
        sdp += "m=video 0 RTP/AVP 96\r\na=rtpmap:96 H264/90000\r\na=control:streamid=1\r\n";
    }
    return "ANNOUNCE " + schema + "://127.0.0.1/live/" + stream + suffix + " RTSP/1.0\r\nCSeq: " + to_string(cseq)
        + "\r\nContent-Type: application/sdp\r\nContent-Length: " + to_string(sdp.size()) + "\r\n\r\n" + sdp;
}

string makeRequest(const string &method, const string &stream, int cseq, const string &header = "") {
    return method + " rtsp://127.0.0.1/live/" + stream + " RTSP/1.0\r\nCSeq: " + to_string(cseq) + "\r\n" + header + "\r\n";
}

// 通过tcp传输makeAnnounce中的两个track
// Sets up the two tracks in makeAnnounce over tcp
void setupTracks(const EventPoller::Ptr &poller, const shared_ptr<RawClient> &client, const string &stream, int cseq) {
    for (int i = 0; i < 2; ++i) {
        auto transport = "Transport: RTP/AVP/TCP;unicast;interleaved=" + to_string(2 * i) + "-" + to_string(2 * i + 1) + "\r\n";
        sendData(poller, client, makeRequest("SETUP", stream + "/streamid=" + to_string(i), cseq + i, transport));
        client->checkRtspResponse(cseq + i, "200 OK");
    }
}

// 发送count个rtp包，每个包的时间戳不同
// Sends count rtp packets, the timestamp of each packet is different
void sendRtp(const EventPoller::Ptr &poller, const shared_ptr<RawClient> &client, int interleaved, int pt, int seq, int count) {
    for (int i = seq; i < seq + count; ++i) {
        string rtp(4 + 12 + 160, '\0');
        rtp[0] = '$';
        rtp[1] = (char)interleaved;
        rtp[3] = (char)(12 + 160);
        rtp[4] = (char)0x80;
        rtp[5] = (char)pt;
        rtp[7] = (char)i;
        auto stamp = i * 160;
        rtp[10] = (char)(stamp >> 8);
        rtp[11] = (char)stamp;
        rtp[15] = (char)(1 + interleaved);
        rtp[16] = 0x61;
        sendData(poller, client, rtp);
    }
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
    sendRtp(poller, client, 0, 8, 0, 10);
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
    sendData(poller, client, makeAnnounce("play_b", 2));
    events.wait("play_b");
    events.finish("rtsp_push_d");
    expect(waitFor([&]() { return client->received("200 OK"); }), "rtsp multicast: no response received");
    sendData(poller, client, "SETUP rtsp://127.0.0.1/live/play_b.sdp/streamid=0 RTSP/1.0\r\nCSeq: 3\r\n"
                             "Transport: RTP/AVP;multicast\r\n\r\n");
    expect(waitFor([&]() { return client->received("CSeq: 3"); }), "rtsp multicast: no response received");
    expect(client->received("RTSP/1.0 461"), "rtsp multicast: publishing by multicast should be refused");
    poller->sync([&]() {
        client = nullptr;
        server = nullptr;
    });
}

// 用于调用受保护的regist
// Used to call the protected regist
class SourceRegister : public MediaSource {
public:
    static void call(MediaSource &src) { (src.*(&SourceRegister::regist))(); }
};

// 推流者已断开，可以被其他推流者接管的流
// A stream whose publisher is disconnected, and which can be taken over by another publisher
template <typename SourceType>
shared_ptr<SourceType> makeIdleSource(const string &stream) {
    auto ret = make_shared<SourceType>(MediaTuple(DEFAULT_VHOST, "live", stream));
    SourceRegister::call(*ret);
    return ret;
}

// 每个用例使用新的服务器，某个用例失败不影响其他用例
// Each case uses a new server, and the other cases are not affected if one fails
int s_failed = 0;

void runCase(const string &name, const function<void()> &func) {
    try {
        func();
        // 等待播放者断开
        // Wait for the players to be disconnected
        expect(waitFor([]() { return readerCount("play_a") == 0 && readerCount("play_b") == 0; }), "player is not released");
    } catch (exception &ex) {
        cerr << "test failed: " << name << ": " << ex.what() << endl;
        ++s_failed;
    }
}

template <typename SessionType>
class TestServer {
public:
    TestServer(const EventPoller::Ptr &poller, bool password = false)
        : events(password)
        , _poller(poller)
        , _server(make_shared<TcpServer>(poller)) {
        _server->start<SessionType>(0, "127.0.0.1");
    }
    ~TestServer() {
        _poller->sync([&]() { _server = nullptr; });
    }
    uint16_t port() const { return _server->getPort(); }

public:
    FlowReports reports;
    PendingEvents events;

private:
    EventPoller::Ptr _poller;
    TcpServer::Ptr _server;
};

// 流量统计应属于正在播放的流，rtmp回复应与请求对应
// The traffic should belong to the stream being played, and the rtmp reply should match the request
void testRtmpPlayOthers(const EventPoller::Ptr &poller) {
    using Server = TestServer<RtmpSession>;
    auto play = [](Server &server, const RawRtmpClient::Ptr &client, int id, const string &stream) {
        client->sendStream("play", id, stream);
        server.events.wait(stream);
    };

    runCase("rtmp play, another stream is not found", [&]() {
        Server server(poller);
        auto client = RawRtmpClient::create(poller, server.port());
        play(server, client, 10, "absent");
        server.events.finish("absent");
        server.events.wait("not found:absent");
        play(server, client, 11, "play_a");
        server.events.finish("play_a");
        client->checkStatus(11, "NetStream.Play.Start", "play_a");
        server.events.finish("not found:absent");
        server.reports.check("play live/play_a");
    });

    runCase("rtmp play, reply when the stream is not found", [&]() {
        Server server(poller);
        auto client = RawRtmpClient::create(poller, server.port());
        play(server, client, 10, "absent");
        server.events.finish("absent");
        server.events.wait("not found:absent");
        play(server, client, 11, "play_a");
        server.events.finish("not found:absent");
        client->checkStatus(10, "NetStream.Play.StreamNotFound", "absent");
        server.reports.check("play live/absent");
    });

    runCase("rtmp play, reply after the authentication", [&]() {
        Server server(poller);
        auto client = RawRtmpClient::create(poller, server.port());
        play(server, client, 10, "play_a");
        play(server, client, 11, "play_b");
        server.events.finish("play_a");
        client->checkStatus(10, "NetStream.Play.Start", "play_a");
    });

    runCase("rtmp play, another stream is waiting for the authentication", [&]() {
        Server server(poller);
        auto client = RawRtmpClient::create(poller, server.port());
        play(server, client, 10, "play_a");
        server.events.finish("play_a");
        client->checkStatus(10, "NetStream.Play.Start", "play_a");
        play(server, client, 11, "play_b");
        client = nullptr;
        server.reports.check("play live/play_a");
    });

    // 连接命令也不能改变正在播放的流
    // The stream being played can not be changed by the connect command either
    runCase("rtmp play, connect again", [&]() {
        Server server(poller);
        auto client = RawRtmpClient::create(poller, server.port());
        play(server, client, 10, "play_a");
        server.events.finish("play_a");
        client->checkStatus(10, "NetStream.Play.Start", "play_a");
        client->sendConnect("other");
        // 收到该流的鉴权事件时，连接命令已经处理完毕
        // The connect command has been handled when the authentication event of this stream is received
        play(server, client, 11, "play_c");
        client = nullptr;
        server.reports.check("play live/play_a");
    });

    // 还没有开始播放时，使用最近请求的流
    // The latest requested stream is used before anything is played
    for (string cmd : { "connect", "play", "publish" }) {
        runCase("rtmp " + cmd + ", disconnected when nothing is started", [&]() {
            Server server(poller);
            auto client = RawRtmpClient::create(poller, server.port());
            client->checkConnected();
            if (cmd != "connect") {
                client->sendStream(cmd, 10, "play_a");
                server.events.wait("play_a");
            }
            client = nullptr;
            server.reports.check(cmd == "connect" ? "play live/" : "play live/play_a");
        });
    }

    runCase("rtmp play, authentication failed", [&]() {
        Server server(poller);
        auto client = RawRtmpClient::create(poller, server.port());
        play(server, client, 10, "play_a");
        play(server, client, 11, "play_b");
        server.events.finish("play_a", "refused");
        client->checkStatus(10, "NetStream.Play.BadAuth", "play_a");
        server.reports.check("play live/play_a");
    });

    // play2重新播放正在播放的流，包括其参数
    // play2 plays the stream being played again, including its params
    runCase("rtmp play2", [&]() {
        Server server(poller);
        auto client = RawRtmpClient::create(poller, server.port());
        client->sendStream("play", 10, "play_a?token=1");
        for (int id = 10; id <= 11; ++id) {
            expect(server.events.wait("play_a").params == "token=1", "no params");
            server.events.finish("play_a");
            client->checkStatus(id, "NetStream.Play.Start", "play_a");
            if (id == 10) {
                client->sendStream("play2", 11, "");
            }
        }
        client = nullptr;
        server.reports.check("play live/play_a");
    });

    runCase("rtmp play2, another stream is not found", [&]() {
        Server server(poller);
        auto client = RawRtmpClient::create(poller, server.port());
        play(server, client, 10, "play_a");
        server.events.finish("play_a");
        client->checkStatus(10, "NetStream.Play.Start", "play_a");
        play(server, client, 11, "absent");
        server.events.finish("absent");
        server.events.wait("not found:absent");
        client->sendStream("play2", 12, "");
        server.events.wait("absent");
        client = nullptr;
        server.reports.check("play live/play_a");
    });

    // 正在播放的流可能不是最近请求的，因为先请求的可能后开始播放
    // The stream being played may not be the latest requested one, because an earlier request may start playing later
    runCase("rtmp play2, the stream is registered later", [&]() {
        Server server(poller);
        auto client = RawRtmpClient::create(poller, server.port());
        play(server, client, 10, "play2_later");
        server.events.finish("play2_later");
        server.events.wait("not found:play2_later");
        play(server, client, 11, "play_a");
        server.events.finish("play_a");
        client->checkStatus(11, "NetStream.Play.Start", "play_a");
        DevChannel::Ptr dev;
        poller->sync([&]() { dev = makeDevice("play2_later", CodecG711A); });
        onceToken token(nullptr, [&]() { poller->sync([&]() { dev = nullptr; }); });
        client->checkStatus(10, "NetStream.Play.Start", "play2_later");
        client->sendStream("play2", 12, "");
        server.events.wait("play2_later");
        client = nullptr;
        server.reports.check("play live/play2_later");
    });

    runCase("rtmp play2, the authentication returns later", [&]() {
        Server server(poller);
        auto client = RawRtmpClient::create(poller, server.port());
        play(server, client, 10, "play_a");
        play(server, client, 11, "play_b");
        server.events.finish("play_b");
        client->checkStatus(11, "NetStream.Play.Start", "play_b");
        server.events.finish("play_a");
        client->checkStatus(10, "NetStream.Play.Start", "play_a");
        client->sendStream("play2", 12, "");
        server.events.wait("play_a");
        client = nullptr;
        server.reports.check("play live/play_a");
    });

    // app、参数不能沿用上一个请求的
    // The app and params of the previous request can not be used
    runCase("rtmp play, app and params of the previous request", [&]() {
        Server server(poller);
        auto client = RawRtmpClient::create(poller, server.port(), "live/sub");
        client->sendStream("play", 10, "x?token=1");
        expect(server.events.wait("sub/x").params == "token=1", "no params");
        client->sendStream("play", 11, "y");
        expect(server.events.wait("sub/y").params.empty(), "the params are used by another stream");
        client = nullptr;
        server.reports.check("play live/sub/y");
    });
}

void testRtmpPublishOthers(const EventPoller::Ptr &poller) {
    using Server = TestServer<RtmpSession>;
    auto publish = [](Server &server, const RawRtmpClient::Ptr &client, int id, const string &stream) {
        client->sendStream("publish", id, stream);
        server.events.wait(stream);
    };

    runCase("rtmp publish, reply after the authentication", [&]() {
        Server server(poller);
        auto client = RawRtmpClient::create(poller, server.port());
        publish(server, client, 10, "push_a");
        publish(server, client, 11, "push_b");
        server.events.finish("push_a");
        client->checkStatus(10, "NetStream.Publish.Start");
        server.events.finish("push_b");
        client->checkStatus(11, "NetStream.Publish.BadName");
    });

    runCase("rtmp publish, another stream is waiting for the authentication", [&]() {
        Server server(poller);
        auto client = RawRtmpClient::create(poller, server.port());
        publish(server, client, 10, "push_a");
        publish(server, client, 11, "push_b");
        server.events.finish("push_a");
        client->checkStatus(10, "NetStream.Publish.Start");
        client = nullptr;
        server.reports.check("publish live/push_a");
    });

    // 同一个rtmp连接可以同时播放和推流，流量统计为推流
    // A rtmp connection can play and publish at the same time, and the traffic is reported as publishing
    for (string first : { "play", "publish" }) {
        runCase("rtmp publish, playing at the same time, start with " + first, [&]() {
            Server server(poller);
            auto client = RawRtmpClient::create(poller, server.port());
            for (int id = 10; id <= 11; ++id) {
                if ((first == "play") == (id == 10)) {
                    client->sendStream("play", id, "play_a");
                    server.events.wait("play_a");
                    server.events.finish("play_a");
                    client->checkStatus(id, "NetStream.Play.Start", "play_a");
                } else {
                    publish(server, client, id, "push_a");
                    server.events.finish("push_a");
                    client->checkStatus(id, "NetStream.Publish.Start");
                }
            }
            client = nullptr;
            server.reports.check("publish live/push_a");
        });
    }

    // 同时在推流时，play2也是重新播放正在播放的流，而不是推流的流
    // play2 also plays the stream being played again if it is also publishing, instead of the published stream
    for (string first : { "play", "publish" }) {
        for (string error : { "", "refused" }) {
            runCase("rtmp play2, publishing at the same time, start with " + first + ", " + error, [&]() {
                Server server(poller);
                auto client = RawRtmpClient::create(poller, server.port());
                for (int id = 10; id <= 11; ++id) {
                    if ((first == "play") == (id == 10)) {
                        client->sendStream("play", id, "play_b?token=1");
                        server.events.wait("play_b");
                        server.events.finish("play_b");
                        client->checkStatus(id, "NetStream.Play.Start", "play_b");
                    } else {
                        publish(server, client, id, "push_a");
                        server.events.finish("push_a");
                        client->checkStatus(id, "NetStream.Publish.Start");
                    }
                }
                client->sendStream("play2", 12, "");
                expect(server.events.wait("play_b").params == "token=1", "no params");
                server.events.finish("play_b", error);
                client->checkStatus(12, error.empty() ? "NetStream.Play.Start" : "NetStream.Play.BadAuth", "play_b");
                client = nullptr;
                server.reports.check("publish live/push_a");
            });
        }
    }

    runCase("rtmp play2, publishing at the same time, nothing is played yet", [&]() {
        Server server(poller);
        auto client = RawRtmpClient::create(poller, server.port());
        publish(server, client, 10, "push_a");
        server.events.finish("push_a");
        client->checkStatus(10, "NetStream.Publish.Start");
        client->sendStream("play", 11, "play_a?token=1");
        server.events.wait("play_a");
        client->sendStream("play2", 12, "");
        expect(server.events.wait("play_a", 2).params == "token=1", "no params");
        client = nullptr;
        server.reports.check("publish live/push_a");
    });

    // 推流的同时，先请求的流后开始播放
    // A stream requested earlier starts playing later when publishing at the same time
    runCase("rtmp play2, publishing at the same time, the stream is registered later", [&]() {
        Server server(poller);
        auto client = RawRtmpClient::create(poller, server.port());
        client->sendStream("play", 10, "play2_push?token=1");
        server.events.wait("play2_push");
        server.events.finish("play2_push");
        server.events.wait("not found:play2_push");
        publish(server, client, 11, "push_a");
        server.events.finish("push_a");
        client->checkStatus(11, "NetStream.Publish.Start");
        client->sendStream("play", 12, "play_a");
        server.events.wait("play_a");
        server.events.finish("play_a");
        client->checkStatus(12, "NetStream.Play.Start", "play_a");
        DevChannel::Ptr dev;
        poller->sync([&]() { dev = makeDevice("play2_push", CodecG711A); });
        onceToken token(nullptr, [&]() { poller->sync([&]() { dev = nullptr; }); });
        client->checkStatus(10, "NetStream.Play.Start", "play2_push");
        client->sendStream("play2", 13, "");
        expect(server.events.wait("play2_push").params == "token=1", "no params");
        client = nullptr;
        server.reports.check("publish live/push_a");
    });

    // 没有请求过播放时，play2使用最近请求的流
    // play2 uses the latest requested stream if no stream was requested to be played
    for (string stream : { "", "push_a" }) {
        runCase("rtmp play2, nothing was played, publish " + stream, [&]() {
            Server server(poller);
            auto client = RawRtmpClient::create(poller, server.port());
            if (!stream.empty()) {
                publish(server, client, 10, stream);
                server.events.finish(stream);
                client->checkStatus(10, "NetStream.Publish.Start");
            }
            client->sendStream("play2", 11, "");
            expect(server.events.wait(stream).app == "live", "unexpected app");
            client = nullptr;
            server.reports.check((stream.empty() ? "play live/" : "publish live/") + stream);
        });
    }

    // 播放中改为播放另一个流时，流量统计属于后者
    // The traffic belongs to the latter if another stream is played instead when playing
    runCase("rtmp play, switch to another stream", [&]() {
        Server server(poller);
        auto client = RawRtmpClient::create(poller, server.port());
        for (int id = 10; id <= 11; ++id) {
            string stream = id == 10 ? "play_a" : "play_b";
            client->sendStream("play", id, stream);
            server.events.wait(stream);
            server.events.finish(stream);
            client->checkStatus(id, "NetStream.Play.Start", stream);
        }
        client = nullptr;
        server.reports.check("play live/play_b");
    });

    // 一个rtmp连接只能推一个流，不管另一个流是否存在、是否有人在推、鉴权结果如何，都只拒绝该请求，正在推的流不受影响；
    // 正在推流时收到的请求不触发鉴权，开始推流前收到的请求在鉴权返回时才拒绝
    // Only one stream can be published by a rtmp connection, only the request of another one is refused no matter whether it exists, is being
    // published or is authenticated, and the stream being published is not affected; the request received when publishing does not emit the
    // event of the authentication, and the one received before publishing is refused when the authentication returns
    int index = 0;
    for (string other : { "same", "push_b", "push_idle" }) {
        for (string result : { "publishing", "hook", "thread", "refused" }) {
            for (bool disconnect : { false, true }) {
                auto keep = "rtmp_keep" + to_string(++index);
                runCase("rtmp publish, already publishing, publish " + other + ", " + result + (disconnect ? ", disconnect" : ", delete"), [&]() {
                    Server server(poller);
                    auto idle = makeIdleSource<RtmpMediaSourceImp>("push_idle");
                    auto client = RawRtmpClient::create(poller, server.port());
                    auto stream = other == "same" ? keep : other;
                    publish(server, client, 10, keep);
                    if (result != "publishing") {
                        client->sendStream("publish", 11, stream);
                        server.events.wait(stream, other == "same" ? 2 : 1);
                    }
                    server.events.finish(keep);
                    client->checkStatus(10, "NetStream.Publish.Start");
                    client->sendAudio(0, 10);
                    expect(waitFor([&]() { return findSource(RTMP_SCHEMA, keep) != nullptr; }), "no stream is published");

                    if (result == "publishing") {
                        client->sendStream("publish", 11, stream);
                    } else if (result == "hook") {
                        server.events.finishAsWebHook(poller, stream);
                    } else {
                        server.events.finish(stream, result == "refused" ? result : "");
                    }
                    client->checkStatus(11, "NetStream.Publish.BadName");
                    server.events.checkNone();
                    checkPublishing(poller, RTMP_SCHEMA, keep, "rtmp://" DEFAULT_VHOST "/live/" + keep, [&]() { client->sendAudio(1000, 10); });
                    expect(idle->getOwnership() != nullptr, "the idle stream is taken over");

                    if (disconnect) {
                        // 断开后可以续推
                        // The stream can be taken over after the publisher is disconnected
                        client = nullptr;
                        server.reports.check("publish live/" + keep);
                        // 先上报流量，再释放所有权
                        // The traffic is reported before the ownership is released
                        expect(waitFor([&]() {
                            auto src = findSource(RTMP_SCHEMA, keep);
                            return src && src->getOwnership();
                        }), "the stream can not be taken over");
                    } else {
                        client->sendStream("deleteStream", 12, "");
                        client->checkAllStatus("[10 10 NetStream.Publish.Start ][11 11 NetStream.Publish.BadName ][12 12 NetStream.Unpublish.Success ]");
                        server.reports.check("publish live/" + keep);
                        expect(waitFor([&]() { return !findSource(RTMP_SCHEMA, keep); }), "the stream is still published");
                    }
                });
            }
        }
    }

    // 与tcUrl的协议名无关，schema总是rtmp，protocol取决于连接是否加密
    // Regardless of the scheme of tcUrl, schema is always rtmp, and protocol depends on whether the connection is encrypted
    runCase("rtmp publish, rtmps url", [&]() {
        Server server(poller);
        auto client = RawRtmpClient::create(poller, server.port());
        client->sendConnect("live", "rtmps");
        client->sendStream("publish", 10, "push_a");
        auto info = server.events.wait("push_a");
        expect(info.schema == "rtmp" && info.protocol == "rtmp", "unexpected schema or protocol");
    });

    runCase("rtmp publish, take over an idle stream", [&]() {
        Server server(poller);
        auto idle = makeIdleSource<RtmpMediaSourceImp>("push_taken");
        auto client = RawRtmpClient::create(poller, server.port());
        publish(server, client, 10, "push_taken");
        server.events.finish("push_taken");
        client->checkStatus(10, "NetStream.Publish.Start");
        expect(!idle->getOwnership(), "not taken over");
        client = nullptr;
        server.reports.check("publish live/push_taken");
    });

    runCase("rtmp publish, published by others", [&]() {
        Server server(poller);
        auto src = makeIdleSource<RtmpMediaSourceImp>("push_busy");
        auto ownership = src->getOwnership();
        auto client = RawRtmpClient::create(poller, server.port());
        publish(server, client, 10, "push_busy");
        server.events.finishAsWebHook(poller, "push_busy");
        client->checkAllStatus("[10 10 NetStream.Publish.BadName ]");
    });

    // 还没有开始推流时，使用最近请求的流
    // The latest requested stream is used before anything is published
    runCase("rtmp publish, authentication failed", [&]() {
        Server server(poller);
        auto client = RawRtmpClient::create(poller, server.port());
        publish(server, client, 10, "push_a");
        publish(server, client, 11, "push_b");
        server.events.finish("push_a", "refused");
        client->checkStatus(10, "NetStream.Publish.BadAuth");
        server.reports.check("play live/push_a");
    });
}

void testRtspPublishOthers(const EventPoller::Ptr &poller) {
    using Server = TestServer<RtspSession>;
    auto announce = [&](Server &server, const shared_ptr<RawClient> &client, int cseq, const string &stream) {
        sendData(poller, client, makeAnnounce(stream, cseq, true));
        server.events.wait(stream);
    };

    runCase("rtsp publish, reply after the authentication", [&]() {
        Server server(poller);
        auto client = connectTo(poller, server.port());
        announce(server, client, 1, "push_a");
        announce(server, client, 2, "push_b");
        server.events.finish("push_a");
        client->checkRtspResponse(1, "200 OK");
        server.events.finish("push_b");
        client->checkRtspResponse(2, "406 Not Acceptable");
    });

    // SETUP的url应与推流的url匹配，而不是其他请求的
    // The url of SETUP should match the url being published, not the url of other requests
    runCase("rtsp publish, setup when another stream is waiting for the authentication", [&]() {
        Server server(poller);
        auto client = connectTo(poller, server.port());
        sendData(poller, client, makeRequest("OPTIONS", "other", 1));
        announce(server, client, 2, "push_a");
        announce(server, client, 3, "push_b");
        server.events.finish("push_a");
        client->checkRtspResponse(2, "200 OK");
        // 正在推流时被拒绝的请求也不能改变
        // The request refused when publishing can not change it either
        sendData(poller, client, makeAnnounce("push_b", 4, true));
        client->checkRtspResponse(4, "406 Not Acceptable");
        setupTracks(poller, client, "push_a.sdp", 5);
    });

    // 推流的流名、参数取自ANNOUNCE，不能沿用之前请求的
    // The name and params of the published stream are those of ANNOUNCE, the ones of the previous requests can not be used
    for (string suffix : { "", ".sdp" }) {
        runCase("rtsp publish, the url of the previous request, suffix:" + suffix, [&]() {
            Server server(poller);
            auto client = connectTo(poller, server.port());
            sendData(poller, client, makeRequest("OPTIONS", "first?token=1", 1));
            sendData(poller, client, makeAnnounce("second", 2, true, suffix));
            auto info = server.events.wait("second");
            expect(info.params.empty(), "the params are used by another stream");
            expect(info.full_url == "rtsp://127.0.0.1/live/second", "unexpected url");
            server.events.finish("second");
            client->checkRtspResponse(2, "200 OK");
            setupTracks(poller, client, "second" + suffix, 3);
            poller->sync([&]() { client = nullptr; });
            server.reports.check("publish live/second");
        });
    }

    runCase("rtsp publish, the params of ANNOUNCE", [&]() {
        Server server(poller);
        auto client = connectTo(poller, server.port());
        sendData(poller, client, makeRequest("OPTIONS", "first?token=1", 1));
        sendData(poller, client, makeAnnounce("second", 2, true, "?token=2"));
        expect(server.events.wait("second").params == "token=2", "unexpected params");
        server.events.finish("second");
        client->checkRtspResponse(2, "200 OK");
        setupTracks(poller, client, "second?token=2", 3);
    });

    // 与url的协议名无关，schema总是rtsp，protocol取决于连接是否加密
    // Regardless of the scheme of the url, schema is always rtsp, and protocol depends on whether the connection is encrypted
    runCase("rtsp publish, rtsps url", [&]() {
        Server server(poller);
        auto client = connectTo(poller, server.port());
        sendData(poller, client, makeAnnounce("second", 1, true, ".sdp", "rtsps"));
        auto info = server.events.wait("second");
        expect(info.schema == "rtsp" && info.protocol == "rtsp", "unexpected schema or protocol");
    });

    // 与rtmp一致；url非法的请求不触发鉴权，所以只测试正在推流时收到的
    // The same as rtmp; the request with an invalid url does not emit the event of the authentication, so only the one received when publishing
    // is tested
    int index = 0;
    for (string other : { "", "same", "push_b", "push_idle" }) {
        for (string result : { "publishing", "hook", "thread", "refused" }) {
            if (other.empty() && result != "publishing") {
                continue;
            }
            for (bool disconnect : { false, true }) {
                auto keep = "rtsp_keep" + to_string(++index);
                runCase("rtsp publish, already publishing, publish " + other + ", " + result + (disconnect ? ", disconnect" : ", teardown"), [&]() {
                    Server server(poller);
                    auto idle = makeIdleSource<RtspMediaSourceImp>("push_idle");
                    auto client = connectTo(poller, server.port());
                    auto stream = other == "same" ? keep : other;
                    auto request = makeAnnounce(stream, 4, true, stream.empty() ? "" : ".sdp");
                    announce(server, client, 1, keep);
                    if (result != "publishing") {
                        sendData(poller, client, request);
                        server.events.wait(stream, other == "same" ? 2 : 1);
                    }
                    server.events.finish(keep);
                    client->checkRtspResponse(1, "200 OK");
                    setupTracks(poller, client, keep + ".sdp", 2);
                    sendRtp(poller, client, 0, 8, 0, 10);
                    expect(waitFor([&]() { return findSource(RTSP_SCHEMA, keep) != nullptr; }), "no stream is published");

                    if (result == "publishing") {
                        sendData(poller, client, request);
                    } else if (result == "hook") {
                        server.events.finishAsWebHook(poller, stream);
                    } else {
                        server.events.finish(stream, result == "refused" ? result : "");
                    }
                    client->checkRtspResponse(4, stream.empty() ? "403 Forbidden" : "406 Not Acceptable");
                    server.events.checkNone();
                    checkPublishing(poller, RTSP_SCHEMA, keep, "rtsp://127.0.0.1/live/" + keep, [&]() { sendRtp(poller, client, 0, 8, 10, 10); });
                    expect(idle->getOwnership() != nullptr, "the idle stream is taken over");
                    sendData(poller, client, makeRequest("OPTIONS", keep, 5));
                    client->checkRtspResponse(5, "Public: ");
                    client->checkRepliedOnce(4);

                    if (disconnect) {
                        // 断开后可以续推
                        // The stream can be taken over after the publisher is disconnected
                        poller->sync([&]() { client = nullptr; });
                        server.reports.check("publish live/" + keep);
                        // 先上报流量，再释放所有权
                        // The traffic is reported before the ownership is released
                        expect(waitFor([&]() {
                            auto src = findSource(RTSP_SCHEMA, keep);
                            return src && src->getOwnership();
                        }), "the stream can not be taken over");
                    } else {
                        sendData(poller, client, makeRequest("TEARDOWN", keep, 6));
                        client->checkRtspResponse(6, "200 OK");
                        server.reports.check("publish live/" + keep);
                        expect(waitFor([&]() { return !findSource(RTSP_SCHEMA, keep); }), "the stream is still published");
                    }
                });
            }
        }
    }

    runCase("rtsp publish, take over an idle stream", [&]() {
        Server server(poller);
        auto idle = makeIdleSource<RtspMediaSourceImp>("push_taken");
        auto client = connectTo(poller, server.port());
        announce(server, client, 1, "push_taken");
        server.events.finish("push_taken");
        client->checkRtspResponse(1, "200 OK");
        expect(!idle->getOwnership(), "not taken over");
        poller->sync([&]() { client = nullptr; });
        server.reports.check("publish live/push_taken");
    });

    // 只能回复一次，不能再回复鉴权失败
    // Only one response is allowed, it can not be followed by an authentication failure
    runCase("rtsp publish, published by others", [&]() {
        Server server(poller);
        auto src = makeIdleSource<RtspMediaSourceImp>("push_busy");
        auto ownership = src->getOwnership();
        auto client = connectTo(poller, server.port());
        announce(server, client, 1, "push_busy");
        server.events.finishAsWebHook(poller, "push_busy");
        client->checkRtspResponse(1, "406 Not Acceptable");
        expect(waitFor([&]() { return !client->connected(); }), "not disconnected by the server");
        client->checkRepliedOnce(1);
    });

    runCase("rtsp publish, disconnected when nothing is started", [&]() {
        Server server(poller);
        auto client = connectTo(poller, server.port());
        announce(server, client, 1, "push_a");
        poller->sync([&]() { client = nullptr; });
        server.reports.check("play live/push_a");
    });

    runCase("rtsp publish, another stream is waiting for the authentication", [&]() {
        Server server(poller);
        auto client = connectTo(poller, server.port());
        announce(server, client, 1, "push_a");
        announce(server, client, 2, "push_b");
        server.events.finish("push_a");
        client->checkRtspResponse(1, "200 OK");
        poller->sync([&]() { client = nullptr; });
        server.reports.check("publish live/push_a");
    });

    runCase("rtsp publish, authentication failed", [&]() {
        Server server(poller);
        auto client = connectTo(poller, server.port());
        announce(server, client, 1, "push_a");
        announce(server, client, 2, "push_b");
        server.events.finish("push_a", "refused");
        client->checkRtspResponse(1, "401 Unauthorized");
        server.reports.check("play live/push_a");
    });
}

// 等待异步事件期间收到其他请求时，回复的CSeq应与请求对应
// The CSeq of the response should match the request, if other requests are received while waiting for the asynchronous event
void testRtspCSeq(const EventPoller::Ptr &poller) {
    using Server = TestServer<RtspSession>;
    auto describe = [&](const shared_ptr<RawClient> &client, const string &stream, int cseq, const string &authorization = "") {
        sendData(poller, client, makeRequest("DESCRIBE", stream, cseq, authorization.empty() ? "" : "Authorization: " + authorization + "\r\n"));
    };
    auto options = [&](const shared_ptr<RawClient> &client, const string &stream, int cseq) {
        sendData(poller, client, makeRequest("OPTIONS", stream, cseq));
        client->checkRtspResponse(cseq, "Public: ");
    };

    runCase("rtsp cseq, realm", [&]() {
        Server server(poller, true);
        auto client = connectTo(poller, server.port());
        describe(client, "play_a", 1);
        server.events.wait("realm:play_a");
        options(client, "play_a", 2);
        server.events.finish("realm:play_a");
        server.events.wait("play_a");
        server.events.finish("play_a");
        client->checkRtspResponse(1, "RTP/AVP 8");
    });

    runCase("rtsp cseq, on_play", [&]() {
        Server server(poller);
        auto client = connectTo(poller, server.port());
        describe(client, "play_a", 1);
        server.events.wait("play_a");
        options(client, "play_a", 2);
        server.events.finish("play_a");
        client->checkRtspResponse(1, "RTP/AVP 8");
    });

    // 等待on_play鉴权期间重发DESCRIBE时，只鉴权一次，结果回复给最后一个请求；realm事件返回的顺序可能与请求不同
    // If DESCRIBE is sent again while waiting for the on_play authentication, it is only authenticated once and the result is replied to the
    // latest request; the realm events may return in a different order
    for (string realm : { "", "in order", "reversed" }) {
        for (string result : { "play_a", "refused", "play_again" }) {
            runCase("rtsp cseq, DESCRIBE again, realm " + realm + ", " + result, [&]() {
                Server server(poller, !realm.empty());
                auto client = connectTo(poller, server.port());
                auto stream = result == "refused" ? "play_a" : result;
                for (int cseq = 1; cseq <= 3; cseq += 2) {
                    describe(client, stream, cseq);
                    server.events.wait(realm.empty() ? stream : "realm:" + stream, realm.empty() ? 1 : (cseq + 1) / 2);
                    options(client, stream, cseq + 1);
                }
                for (int i = 0; i < 2 && !realm.empty(); ++i) {
                    server.events.finish("realm:" + stream, "", realm == "reversed" ? 1 - i : 0);
                }
                server.events.wait(stream);
                options(client, stream, 5);
                server.events.finish(stream, result == "refused" ? result : "");
                DevChannel::Ptr dev;
                onceToken token(nullptr, [&]() { poller->sync([&]() { dev = nullptr; }); });
                if (result == "play_again") {
                    server.events.wait("not found:play_again");
                    options(client, stream, 6);
                    poller->sync([&]() { dev = makeDevice("play_again", CodecG711A); });
                }
                client->checkRtspResponse(3, result == "refused" ? "401 Unauthorized" : "RTP/AVP 8");
                client->checkRepliedOnce(3);
            });
        }
    }

    // 最后一个请求的CSeq可能更小
    // The CSeq of the latest request may be smaller
    for (string result : { "", "refused" }) {
        runCase("rtsp cseq, DESCRIBE again with a smaller CSeq, " + result, [&]() {
            Server server(poller);
            auto client = connectTo(poller, server.port());
            describe(client, "play_a", 5);
            server.events.wait("play_a");
            describe(client, "play_a", 1);
            options(client, "play_a", 2);
            server.events.finish("play_a", result);
            client->checkRtspResponse(1, result.empty() ? "RTP/AVP 8" : "401 Unauthorized");
            client->checkRepliedOnce(1);
        });
    }

    runCase("rtsp cseq, stream registered later", [&]() {
        Server server(poller);
        auto client = connectTo(poller, server.port());
        describe(client, "play_later", 1);
        server.events.wait("play_later");
        server.events.finish("play_later");
        server.events.wait("not found:play_later");
        options(client, "play_later", 2);
        DevChannel::Ptr dev;
        poller->sync([&]() { dev = makeDevice("play_later", CodecG711A); });
        onceToken token(nullptr, [&]() { poller->sync([&]() { dev = nullptr; }); });
        client->checkRtspResponse(1, "RTP/AVP 8");
    });

    runCase("rtsp cseq, basic authentication", [&]() {
        Server server(poller, true);
        auto client = connectTo(poller, server.port());
        describe(client, "play_a", 1, "Basic " + encodeBase64("user:pwd"));
        server.events.wait("realm:play_a");
        server.events.finish("realm:play_a", "test");
        server.events.wait("password:play_a");
        options(client, "play_a", 2);
        server.events.finish("password:play_a", "pwd");
        client->checkRtspResponse(1, "RTP/AVP 8");
    });

    runCase("rtsp cseq, digest authentication", [&]() {
        Server server(poller, true);
        auto client = connectTo(poller, server.port());
        describe(client, "play_a", 1);
        server.events.wait("realm:play_a");
        options(client, "play_a", 2);
        server.events.finish("realm:play_a", "test");
        client->checkRtspResponse(1, "nonce=\"");
        auto nonce = findSubString(client->rtspResponse(1).data(), "nonce=\"", "\"");
        auto response = MD5(MD5("user:test:pwd").hexdigest() + ":" + nonce + ":" + MD5("DESCRIBE:uri").hexdigest()).hexdigest();
        describe(client, "play_a", 3, "Digest username=\"user\", realm=\"test\", nonce=\"" + nonce + "\", uri=\"uri\", response=\"" + response + "\"");
        server.events.wait("password:play_a");
        options(client, "play_a", 4);
        server.events.finish("password:play_a", "pwd");
        client->checkRtspResponse(3, "RTP/AVP 8");
    });

    // 收到各track的rtp后才回复PLAY，期间可能收到其他请求；PLAY的回复仍是该请求的track和时长，即使源的sdp已改变
    // PLAY is not replied until the rtp packets of each track are received, and other requests may be received during this time; PLAY is still
    // replied with the tracks and the duration of its own request, even if the sdp of the source is changed
    for (string other : { "describe", "sdp_changed", "setup" }) {
        runCase("rtsp cseq, PLAY, " + other, [&]() {
            auto stream = "push_cseq_" + other;
            Server server(poller);
            auto pusher = connectTo(poller, server.port());
            sendData(poller, pusher, makeAnnounce(stream, 1, true));
            server.events.wait(stream);
            server.events.finish(stream);
            pusher->checkRtspResponse(1, "200 OK");
            setupTracks(poller, pusher, stream + ".sdp", 2);
            sendRtp(poller, pusher, 2, 96, 0, 10);
            expect(waitFor([&]() { return findSource(RTSP_SCHEMA, stream) != nullptr; }), "no stream is published");
            auto set_sdp = [&](const string &sdp) {
                auto src = dynamic_pointer_cast<RtspMediaSource>(findSource(RTSP_SCHEMA, stream));
                // RtspMediaSourceImp只能设置一次sdp，所以调用基类的
                // The sdp of RtspMediaSourceImp can only be set once, so call the one of the base class
                poller->sync([&]() { src->RtspMediaSource::setSdp("v=0\r\nt=0 0\r\n" + sdp + "m=audio 0 RTP/AVP 8\r\na=control:streamid=0\r\n"); });
            };
            if (other == "sdp_changed") {
                set_sdp("a=range:npt=0-10\r\nm=video 0 RTP/AVP 96\r\na=rtpmap:96 H264/90000\r\na=control:streamid=1\r\n");
            }

            auto player = connectTo(poller, server.port());
            describe(player, stream, 1);
            server.events.wait(stream);
            server.events.finish(stream);
            player->checkRtspResponse(1, "H264");
            auto session = "Session: " + findSubString(player->rtspResponse(1).data(), "Session: ", "\r\n") + "\r\n";
            auto setup = [&](int track, int cseq) {
                sendData(poller, player, makeRequest("SETUP", stream + "/streamid=" + to_string(track), cseq, "Transport: RTP/AVP/TCP;unicast\r\n"));
                player->checkRtspResponse(cseq, "200 OK");
            };
            setup(0, 2);
            if (other != "setup") {
                setup(1, 3);
            }
            sendData(poller, player, makeRequest("PLAY", stream, 4, session));
            sendData(poller, player, makeRequest("GET_PARAMETER", stream, 5, session));
            player->checkRtspResponse(5, "200 OK");
            if (other == "setup") {
                setup(1, 6);
            } else {
                if (other == "sdp_changed") {
                    set_sdp("");
                }
                describe(player, stream, 6);
                player->checkRtspResponse(6, "RTP/AVP 8");
            }
            expect(player->rtspResponse(4).empty(), "replied before receiving the rtp packets");
            sendRtp(poller, pusher, 2, 96, 10, 10);
            sendRtp(poller, pusher, 0, 8, 20, 10);
            const string url = "url=rtsp://127.0.0.1/live/" + stream + "/streamid=";
            player->checkRtspResponse(4, "RTP-Info: " + (other == "setup" ? "" : url + "1;seq=0;rtptime=0,") + url + "0;seq=20;rtptime=3200\r\n");
            player->checkRtspResponse(4, other == "sdp_changed" ? "Range: npt=0.00-10.00\r\n" : "Range: npt=0.00-\r\n");
        });
    }
}

} // namespace

int main() {
    Logger::Instance().setWriter(std::make_shared<AsyncLogWriter>());
    // 不限流量大小，都上报流量统计
    // The traffic is always reported regardless of its size
    mINI::Instance()[General::kFlowThreshold] = 0;
    EventPollerPool::setPoolSize(1);
    auto poller = EventPollerPool::Instance().getPoller();
    DevChannel::Ptr dev_a, dev_b;
    poller->sync([&]() {
        dev_a = makeDevice("play_a", CodecG711A);
        dev_b = makeDevice("play_b", CodecG711U);
    });
    for (auto &test : { testHttpPlay, testRtmpPlay, testRtmpPublish, testRtspPlayAndPublish, testRtspDescribeTwice, testRtspPublish,
                        testRtspPublishMulticast }) {
        runCase("play or publish another stream", [&]() { test(poller); });
    }
    testRtmpPlayOthers(poller);
    testRtmpPublishOthers(poller);
    testRtspPublishOthers(poller);
    testRtspCSeq(poller);
    poller->sync([&]() {
        dev_a = nullptr;
        dev_b = nullptr;
    });
    if (!s_failed) {
        cout << "all session media info tests passed" << endl;
    }
    return s_failed;
}
