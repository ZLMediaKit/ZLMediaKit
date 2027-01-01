/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

// rtmp、http-flv播放器应恰好回报一次播放成功，且回报时track齐全，与上游发送metadata的次数、顺序无关(仅使用本机网络)
// The rtmp and http-flv players should report the play success exactly once with all the tracks, no matter how many times and in which
// order the upstream sends the metadata (only the local network is used)
#include <chrono>
#include <iostream>
#include <string>
#include <thread>
#include "Common/config.h"
#include "Network/Session.h"
#include "Network/TcpServer.h"
#include "Player/MediaPlayer.h"
#include "Rtmp/RtmpProtocol.h"
#include "Rtmp/utils.h"
#include "Util/SSLBox.h"
#include "Util/base64.h"

using namespace std;
using namespace toolkit;
using namespace mediakit;

namespace {

// 上游依次发送的内容，发送完毕后断开；只在poller线程访问
// '0'/'v'/'b': 不含track、含视频、含音视频的metadata；'C': H264配置帧；'V': H264关键帧；'A': G711A音频帧
// What the upstream sends in order, it disconnects after that; only accessed in the poller thread
// '0'/'v'/'b': metadata without track, with video, with audio and video; 'C': H264 config frame; 'V': H264 key frame; 'A': G711A audio frame
string s_script;

class Upstream : public Session {
public:
    Upstream(const Socket::Ptr &sock) : Session(sock) {}
    void onError(const SockException &) override {}
    void onManager() override {}

protected:
    virtual void sendTag(uint8_t type, const string &data, uint32_t stamp) = 0;

    void sendScript() {
        uint32_t stamp = 0;
        for (char c : s_script) {
            stamp += 20;
            switch (c) {
                case 'C': sendTag(MSG_VIDEO, decodeBase64("FwAAAAABQsAf/+EAFmdCwB/aAUAW6EAAAAMAQAAADyPGDKgBAARozjyA"), stamp); break;
                case 'V': sendTag(MSG_VIDEO, string("\x17\x01\x00\x00\x00\x00\x00\x00\x04\x65\x88\x84\x00", 13), stamp); break;
                case 'A': sendTag(MSG_AUDIO, string(1, '\x72') + string(160, '\x55'), stamp); break;
                default: {
                    AMFValue metadata(AMF_OBJECT);
                    metadata.set("title", "test");
                    if (c != '0') {
                        metadata.set("videocodecid", (int)RtmpVideoCodec::h264);
                    }
                    if (c == 'b') {
                        metadata.set("audiocodecid", (int)RtmpAudioCodec::g711a);
                        metadata.set("audiosamplerate", 8000);
                    }
                    AMFEncoder enc;
                    enc << "onMetaData" << metadata;
                    sendTag(MSG_DATA, enc.data(), stamp);
                    break;
                }
            }
        }
        shutdown(SockException(Err_shutdown, "script finished"));
    }
};

class FlvUpstream : public Upstream {
public:
    using Upstream::Upstream;
    void onRecv(const Buffer::Ptr &buf) override {
        _request.append(buf->data(), buf->size());
        if (_request.find("\r\n\r\n") == string::npos) {
            return;
        }
        _request.clear();
        send(string("HTTP/1.1 200 OK\r\nContent-Type: video/x-flv\r\nConnection: close\r\n\r\n"));
        send(string("FLV\x01\x05\x00\x00\x00\x09\x00\x00\x00\x00", 13));
        sendScript();
    }

private:
    void sendTag(uint8_t type, const string &data, uint32_t stamp) override {
        RtmpTagHeader header;
        header.type = type;
        set_be24(header.data_size, (uint32_t)data.size());
        set_be24(header.timestamp, stamp);
        char tag_size[4];
        set_be32(tag_size, (uint32_t)(sizeof(header) + data.size()));
        send(string((char *)&header, sizeof(header)) + data + string(tag_size, sizeof(tag_size)));
    }

    string _request;
};

class RtmpUpstream : public Upstream, public RtmpProtocol {
public:
    using Upstream::Upstream;
    void onRecv(const Buffer::Ptr &buf) override { onParseRtmp(buf->data(), buf->size()); }

private:
    void onSendRawData(Buffer::Ptr buffer) override { send(std::move(buffer)); }

    void onRtmpChunk(RtmpPacket::Ptr packet) override {
        if (packet->type_id != MSG_CMD) {
            return;
        }
        AMFDecoder dec(packet->buffer, 0);
        auto cmd = dec.load<string>();
        auto req_id = dec.load<double>();
        AMFValue status(AMF_OBJECT);
        status.set("level", "status");
        status.set("code", "success");
        AMFEncoder enc;
        if (cmd == "connect") {
            enc << "_result" << req_id << nullptr << status;
        } else if (cmd == "createStream") {
            enc << "_result" << req_id << nullptr << (double)STREAM_MEDIA;
        } else if (cmd == "play") {
            enc << "onStatus" << 0.0 << nullptr << status;
        } else {
            return;
        }
        sendResponse(MSG_CMD, enc.data());
        if (cmd == "play") {
            sendScript();
        }
    }

    void sendTag(uint8_t type, const string &data, uint32_t stamp) override {
        sendRtmp(type, STREAM_MEDIA, data, stamp, type == MSG_VIDEO ? CHUNK_VIDEO : CHUNK_AUDIO);
    }
};

// 返回播放器依次触发的事件，直到上游断开
// Returns the events of the player in order until the upstream disconnects
string play(const EventPoller::Ptr &poller, const string &url, const string &script, bool wait_track_ready) {
    MediaPlayer::Ptr player;
    string events;
    bool finished = false;
    poller->sync([&]() {
        s_script = script;
        player = make_shared<MediaPlayer>(poller);
        (*player)[Client::kWaitTrackReady] = wait_track_ready;
        player->setOnPlayResult([&](const SockException &ex) {
            events += ex ? string("failed(") + ex.what() : string("success(");
            for (auto &track : player->getTracks(false)) {
                events += string(track->getCodecName()) + ",";
                track->addDelegate([&](const Frame::Ptr &frame) {
                    if (!frame->configFrame()) {
                        events += string(frame->getCodecName()) + " ";
                    }
                    return true;
                });
            }
            events += ") ";
            finished = (bool)ex;
        });
        player->setOnShutdown([&](const SockException &) {
            events += "shutdown";
            finished = true;
        });
        player->play(url);
    });
    for (int i = 0; i < 3000; ++i) {
        bool done = false;
        poller->sync([&]() { done = finished; });
        if (done) {
            break;
        }
        this_thread::sleep_for(chrono::milliseconds(10));
    }
    poller->sync([&]() { player = nullptr; });
    return events;
}

} // namespace

int main() {
    Logger::Instance().setWriter(make_shared<AsyncLogWriter>());
    // 必须先于事件线程初始化，这样程序结束时OpenSSL在事件线程退出后才清理，否则这些线程的OpenSSL数据不会释放
    // It must be initialized before the event threads, so that OpenSSL is cleaned up after they exit when the program ends, otherwise the OpenSSL data
    // of these threads is not released
    SSL_Initor::Instance();
    // 避免机器卡顿时，音频track因迟迟没有数据而被移除
    // Do not let the audio track be removed for having no data when the machine is stalled
    mINI::Instance()[General::kWaitAudioTrackDataMS] = 10000;
    EventPollerPool::setPoolSize(1);
    auto poller = EventPollerPool::Instance().getPoller();
    auto rtmp = make_shared<TcpServer>(poller);
    rtmp->start<RtmpUpstream>(0, "127.0.0.1");
    auto flv = make_shared<TcpServer>(poller);
    flv->start<FlvUpstream>(0, "127.0.0.1");
    const string urls[] = { "rtmp://127.0.0.1:" + to_string(rtmp->getPort()) + "/live/test",
                            "http://127.0.0.1:" + to_string(flv->getPort()) + "/live/test.live.flv" };

    int failed = 0;
    auto test = [&](const string &script, bool wait_track_ready, const string &expected) {
        for (auto &url : urls) {
            auto events = play(poller, url, script, wait_track_ready);
            if (events != expected) {
                cerr << "test_rtmp_player_wait_track failed: " << url << ", script " << script << ", wait_track_ready " << wait_track_ready
                     << ", expected: " << expected << ", but got: " << events << endl;
                ++failed;
            }
        }
    };

    // metadata已有track信息，默认不等待，收到首帧即成功
    // The metadata has the track information, success is reported at the first frame without waiting
    test("vCV", false, "success(H264,) H264 shutdown");
    const string both = "success(H264,PCMA,) H264 PCMA shutdown";
    for (bool wait_track_ready : { false, true }) {
        test("bCVA", wait_track_ready, both);
        // 没有metadata，或metadata没有track信息，从数据包中获取track
        // Get the tracks from the packets if there is no metadata, or it has no track information
        test("CVA", wait_track_ready, both);
        test("0CVA", wait_track_ready, both);
        // 之后的metadata才有track信息：首帧之前、等待期间
        // Only the later metadata has the track information: before the first frame, while waiting
        test("0bCVA", wait_track_ready, both);
        test("CbVA", wait_track_ready, both);
        test("0CVbA", wait_track_ready, both);
        test("CVbA", wait_track_ready, both);
        // 之后的metadata没有track信息
        // The later metadata has no track information
        test("b0CVA", wait_track_ready, both);
        test("bC0VA", wait_track_ready, both);
        test("bCV0A", wait_track_ready, both);
    }
    test("vC0V", false, "success(H264,) H264 shutdown");

    poller->sync([&]() {
        rtmp = nullptr;
        flv = nullptr;
    });
    if (!failed) {
        cout << "test_rtmp_player_wait_track passed" << endl;
    }
    return failed;
}
