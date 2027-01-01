/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

// 点播rtsp时只播放部分track，PLAY回复的起始位置应为所播放track的(仅使用本机网络)
// If only some of the tracks of a rtsp vod are played, the start position replied to PLAY should be the one of these tracks (only the
// local network is used)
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

class RtspClient : public TcpClient {
public:
    using TcpClient::TcpClient;

    int send(const string &method, const string &url, const string &header) {
        auto cseq = ++_cseq;
        getPoller()->sync([&]() { SockSender::send(method + " " + url + " RTSP/1.0\r\nCSeq: " + to_string(cseq) + "\r\n" + header + "\r\n"); });
        return cseq;
    }

    string wait(int cseq) {
        string ret;
        expect(waitFor([&]() { return !(ret = response(cseq)).empty(); }), "no response of CSeq " + to_string(cseq));
        expect(start_with(ret, "RTSP/1.0 200"), "request failed: " + ret);
        return ret;
    }

    bool connected() const { return _connected; }

    // 收到的回复个数
    // The number of received responses
    int responses() {
        lock_guard<mutex> lck(_mtx);
        int ret = 0;
        for (auto pos = _data.find("RTSP/1.0 "); pos != string::npos; pos = _data.find("RTSP/1.0 ", pos + 1)) {
            ++ret;
        }
        return ret;
    }

protected:
    void onConnect(const SockException &err) override { _connected = !err; }
    void onError(const SockException &) override { _connected = false; }
    void onRecv(const Buffer::Ptr &buf) override {
        lock_guard<mutex> lck(_mtx);
        _data.append(buf->data(), buf->size());
    }

private:
    string response(int cseq) {
        lock_guard<mutex> lck(_mtx);
        auto pos = _data.find("\r\nCSeq: " + to_string(cseq) + "\r\n");
        auto end = _data.find("\r\n\r\n", pos == string::npos ? _data.size() : pos);
        return end == string::npos ? "" : _data.substr(_data.rfind("RTSP/1.0 ", pos), end + 4 - _data.rfind("RTSP/1.0 ", pos));
    }

private:
    int _cseq = 0;
    atomic<bool> _connected { false };
    mutex _mtx;
    string _data;
};

// 可以控制时间戳的源，range为点播的时长，直播则为空；seekable为false时，相当于从其他服务器拉来的点播
// A source whose timestamps are under control, range is the duration of a vod, or empty for a live stream; it is like a vod pulled from
// another server if seekable is false
class Source : public MediaSourceEvent {
public:
    Source(const EventPoller::Ptr &poller, const string &stream, const string &range, bool seekable)
        : _seekable(seekable)
        , _poller(poller)
        , _video(1, 1400, 90000, 96, 0, 0)
        , _audio(2, 1400, 8000, 8, 2, 1) {
        _poller->sync([&]() { _src = make_shared<RtspMediaSource>(MediaTuple(DEFAULT_VHOST, "live", stream)); });
        setSdp(range, true);
    }
    ~Source() override { end(); }

    void setSdp(const string &range, bool audio) {
        _poller->sync([&]() {
            _src->setSdp("v=0\r\no=- 0 0 IN IP4 127.0.0.1\r\ns=test\r\nc=IN IP4 127.0.0.1\r\nt=0 0\r\n" + range
                         + "m=video 0 RTP/AVP 96\r\na=rtpmap:96 H264/90000\r\na=control:video\r\n"
                         + (audio ? "m=audio 0 RTP/AVP 8\r\na=rtpmap:8 PCMA/8000/1\r\na=control:audio\r\n" : ""));
        });
    }

    void end() {
        _poller->sync([&]() { _src = nullptr; });
    }

    void setListener(const shared_ptr<MediaSourceEvent> &listener) { _src->setListener(listener); }

    void writeVideo(uint64_t stamp_ms, bool key = false, int count = 1) { write(_video, TrackVideo, stamp_ms, key, count); }
    void writeAudio(uint64_t stamp_ms) { write(_audio, TrackAudio, stamp_ms, false, 1); }
    void clearCache() {
        _poller->sync([&]() { _src->clearCache(); });
    }

    // 服务器处理PLAY时会恢复播放
    // The source is resumed by the server when handling PLAY
    void waitPlay() {
        expect(waitFor([&]() {
            bool ret;
            _poller->sync([&]() { ret = _resumed; _resumed = false; });
            return ret;
        }), "PLAY is not received");
    }

    bool seekTo(MediaSource &, uint32_t) override { return _seekable; }
    bool speed(MediaSource &, float) override { return true; }
    bool pause(MediaSource &, bool pause) override {
        _resumed = !pause;
        return true;
    }

private:
    void write(RtpInfo &info, TrackType type, uint64_t stamp_ms, bool key, int count) {
        _poller->sync([&]() {
            string data(100, '\x41');
            for (int i = 0; i < count; ++i) {
                _src->onWrite(info.makeRtp(type, data.data(), data.size(), i + 1 == count, stamp_ms), key && !i);
            }
        });
    }

private:
    bool _seekable;
    bool _resumed = false;
    EventPoller::Ptr _poller;
    RtpInfo _video;
    RtpInfo _audio;
    RtspMediaSource::Ptr _src;
};

} // namespace

int main() {
    // 每个rtp立即写入gop缓存
    // Each rtp packet is written to the gop cache at once
    mINI::Instance()[Rtsp::kLowLatency] = 1;
    // 多个线程写日志，需要异步写入
    // Several threads write logs, so they should be written asynchronously
    Logger::Instance().setWriter(make_shared<AsyncLogWriter>());
    EventPollerPool::setPoolSize(1);
    auto poller = EventPollerPool::Instance().getPoller();
    auto server = make_shared<TcpServer>(poller);
    server->start<RtspSession>(0, "127.0.0.1");
    int count = 0, failed = 0;

    struct Vod {
        // sdp中的时长，直播则为空
        // The duration in sdp, or empty for a live stream
        string duration;
        bool seekable;
        // DESCRIBE时gop缓存中各track的rtp的时间戳，-1为没有
        // The timestamps of the rtp packets of each track in the gop cache at DESCRIBE, -1 if there is none
        int64_t video;
        int64_t audio;
    };
    // 各次PLAY的头、之后写入的rtp、预期的Range(为空则没有回复就断开，为DESCRIBE则重新请求)和RTP-Info(为空则不检查)
    // The headers of each PLAY, the rtp packets written after it, and the expected Range (disconnected without a response if it is empty, or
    // describe again if it is DESCRIBE) and RTP-Info (not checked if it is empty)
    struct Play {
        string header;
        function<void(Source &)> write;
        string range;
        vector<string> rtp_info;
    };
    auto run = [&](const string &name, const Vod &vod, const vector<string> &tracks, const vector<Play> &plays) {
        try {
            auto stream = "range" + to_string(++count);
            auto url = "rtsp://127.0.0.1/live/" + stream;
            auto src = make_shared<Source>(poller, stream, vod.duration, vod.seekable);
            poller->sync([&]() { src->setListener(src); });
            if (vod.video >= 0) {
                src->writeVideo(vod.video, true);
            }
            if (vod.audio >= 0) {
                src->writeAudio(vod.audio);
            }
            if (vod.video < 0) {
                // 没有rtp时源不会注册
                // The source is not registered without any rtp packet
                src->writeVideo(0, true);
                src->clearCache();
            }
            auto client = make_shared<RtspClient>(poller);
            client->startConnect("127.0.0.1", server->getPort());
            expect(waitFor([&]() { return client->connected(); }), "connect to the server failed");
            string session, response;
            auto setup = [&](const vector<string> &tracks) {
                response = client->wait(client->send("DESCRIBE", url, ""));
                session = "Session: " + findSubString(response.data(), "\r\nSession: ", "\r\n") + "\r\n";
                for (size_t i = 0; i < tracks.size(); ++i) {
                    auto transport = "Transport: RTP/AVP/TCP;unicast;interleaved=" + to_string(2 * i) + "-" + to_string(2 * i + 1) + "\r\n";
                    client->wait(client->send("SETUP", url + "/" + tracks[i], session + transport));
                }
            };
            setup(tracks);
            // 之后只有用例写入的rtp
            // Only the rtp packets written by the test cases are left after this
            src->clearCache();
            for (auto &play : plays) {
                auto count = client->responses();
                auto cseq = client->send("PLAY", url, session + play.header);
                src->waitPlay();
                play.write(*src);
                if (play.range.empty()) {
                    // 没有回复就断开
                    // Disconnected without a response
                    expect(waitFor([&]() { return !client->connected(); }), "not disconnected by the server");
                    expect(client->responses() == count, "PLAY is replied");
                    continue;
                }
                if (play.range == "DESCRIBE") {
                    setup({ "video" });
                    count = client->responses();
                    for (int i = 0; i < 600; ++i) {
                        src->writeVideo(5000 + i);
                    }
                    client->wait(client->send("OPTIONS", url, ""));
                    expect(client->responses() == count + 1, "PLAY is replied");
                    continue;
                }
                response = client->wait(cseq);
                auto range = findSubString(response.data(), "\r\nRange: ", "\r\n");
                expect(range == play.range, "unexpected Range of PLAY " + play.header + ": " + range);
                string expected;
                for (size_t i = 0; i < play.rtp_info.size(); ++i) {
                    expected += (i ? ",url=" : "url=") + url + "/" + tracks[i] + ";" + play.rtp_info[i];
                }
                auto rtp_info = findSubString(response.data(), "\r\nRTP-Info: ", "\r\n");
                expect(expected.empty() || rtp_info == expected, "unexpected RTP-Info of PLAY " + play.header + ": " + rtp_info);
            }
        } catch (exception &ex) {
            cerr << "test failed: " << name << ": " << ex.what() << endl;
            ++failed;
        }
    };
    const vector<string> both { "video", "audio" };
    const string ten = "a=range:npt=0-10\r\n", seek = "Range: npt=5.00-\r\n";
    const Vod file { ten, true, 1000, 1000 };

    // 依次seek、恢复播放、改变播放速度
    // Seek, resume and change the speed in order
    auto plays = [&](const string &first, const string &second, const string &third) {
        return vector<Play> {
            { seek, [](Source &src) { src.writeVideo(5000, true); src.writeAudio(4980); }, first },
            { "", [](Source &src) { src.writeVideo(6000); src.writeAudio(6020); }, second },
            { "Scale: 2.0\r\n", [](Source &src) { src.writeVideo(7000); src.writeAudio(6980); }, third },
        };
    };
    run("audio", file, { "audio" }, plays("npt=4.98-10.00", "npt=6.02-10.00", "npt=6.98-10.00"));
    run("video", file, { "video" }, plays("npt=5.00-10.00", "npt=6.00-10.00", "npt=7.00-10.00"));
    auto all = plays("npt=4.98-10.00", "npt=6.00-10.00", "npt=6.98-10.00");
    all[0].rtp_info = { "seq=1;rtptime=450000", "seq=1;rtptime=39840" };
    run("both", file, both, all);

    // 一直没有音频时，也会回复PLAY，音频的信息为起始位置
    // PLAY is also replied if there is still no audio, the info of the audio is the start position
    auto only_video = [](int64_t stamp) {
        return [stamp](Source &src) {
            for (int i = 0; i < 600; ++i) {
                src.writeVideo(stamp + i, i == 0);
            }
        };
    };
    run("both, seek, no audio", file, both, { { seek, only_video(5000), "npt=5.00-10.00", { "seq=1;rtptime=450000", "seq=0;rtptime=40000" } } });
    run("audio, seek, no audio", file, { "audio" }, { { seek, only_video(5000), "npt=5.00-10.00", { "seq=0;rtptime=40000" } } });
    // 关键帧早于seek的位置
    // The key frame is earlier than the seek position
    run("both, seek, key frame at 4 s, no audio", file, both, { { seek, only_video(4000), "npt=4.00-10.00", { "seq=1;rtptime=360000", "seq=0;rtptime=32000" } } });
    // rtp很少时，不用等到512个；但是mp4文件中的音频可能晚1秒才读到
    // It does not wait for 512 rtp packets if there are few of them, but the audio of a mp4 file may be read 1 second later
    auto low_bitrate = [](int64_t stamp, int64_t duration, int64_t audio) {
        return [=](Source &src) {
            for (int64_t i = 0; i <= duration; i += 40) {
                src.writeVideo(stamp + i, i == 0);
            }
            if (audio >= 0) {
                src.writeAudio(audio);
            }
        };
    };
    run("low bitrate, seek, no audio", file, both, { { seek, low_bitrate(5000, 2000, -1), "npt=5.00-10.00", { "seq=1;rtptime=450000", "seq=0;rtptime=40000" } } });
    run("low bitrate, seek, late audio", file, both, { { seek, low_bitrate(5000, 1960, 4990), "npt=4.99-10.00", { "seq=1;rtptime=450000", "seq=1;rtptime=39920" } } });
    // 不能seek的源、直播，仍然等到512个
    // It still waits for 512 rtp packets if the source can not be seeked, or if it is a live stream
    run("pulled vod, late audio", { ten, false, 1000, -1 }, both, { { "", low_bitrate(5000, 3000, 8000), "npt=5.00-10.00", { "seq=1;rtptime=450000", "seq=0;rtptime=64000" } } });
    run("live, late audio", { "", true, 1000, -1 }, both, { { seek, low_bitrate(5000, 3000, 8000), "npt=0.00-", { "seq=1;rtptime=450000", "seq=0;rtptime=64000" } } });
    // 视频第一帧的显示时间晚于音频
    // The first video frame is displayed later than the audio
    run("audio, seek to the start, no audio", { ten, true, 1080, 980 }, { "audio" },
        { { "Range: npt=0-\r\n", only_video(80), "npt=0.08-10.00", { "seq=0;rtptime=640" } } });
    // 不能seek的源，各track的起点可能不同，没有rtp的track的信息不变
    // The tracks of a source which can not be seeked may have different starts, so the info of a track without rtp packets is not changed
    run("pulled vod, no audio", { ten, false, 20000000, 5000 }, { "audio" },
        { { seek, only_video(20004000), "npt=5.00-10.00", { "seq=0;rtptime=40000" } } });
    run("long vod, seek, no audio", { "a=range:npt=0-43200\r\n", true, 1000, 1000 }, { "audio" },
        { { "Range: npt=36000-\r\n", only_video(36000000), "npt=36000.00-43200.00", { "seq=0;rtptime=288000000" } } });

    run("audio, play three times", file, { "audio" }, {
        { seek, [](Source &src) { src.writeVideo(5000, true); src.writeAudio(5000); }, "npt=5.00-10.00", { "seq=1;rtptime=40000" } },
        { "", [](Source &src) { src.writeAudio(6000); }, "npt=6.00-10.00", { "seq=2;rtptime=48000" } },
        { "Range: npt=8.00-\r\n", only_video(8000), "npt=8.00-10.00", { "seq=2;rtptime=64000" } },
    });

    // 音频从未有过rtp时，只有能seek的源才知道其位置
    // If the audio never had a rtp packet, its position is only known for a source which can be seeked
    run("audio appears later, the video does not start from 0", { ten, true, 1000, -1 }, both,
        { { seek, only_video(5000), "npt=5.00-10.00", { "seq=1;rtptime=450000", "seq=0;rtptime=40000" } } });
    run("audio appears later", { ten, true, 80, -1 }, both, {
        { "Range: npt=0-\r\n", only_video(80), "npt=0.08-10.00", { "seq=1;rtptime=7200", "seq=0;rtptime=640" } },
        { "", only_video(3080), "npt=3.08-10.00", { "seq=601;rtptime=277200", "seq=0;rtptime=24640" } },
        { seek, only_video(6000), "npt=6.00-10.00", { "seq=1201;rtptime=540000", "seq=0;rtptime=48000" } },
    });
    run("pulled vod, audio appears later", { ten, false, 80, -1 }, both, {
        { "", only_video(80), "npt=0.08-10.00", { "seq=1;rtptime=7200", "seq=0;rtptime=0" } },
        { "", only_video(3080), "npt=3.08-10.00", { "seq=601;rtptime=277200", "seq=0;rtptime=0" } },
    });
    run("pulled vod, only the audio is played and it appears later", { ten, false, 80, -1 }, { "audio" },
        { { "", only_video(3080), "npt=0.00-10.00", { "seq=0;rtptime=0" } } });

    // 单个关键帧就超过512个rtp，之后才是时间戳更早的音频；关闭低延时模式后，一帧的rtp一起写入gop缓存
    // A single key frame has more than 512 rtp packets, and the audio with an earlier timestamp is after it; all rtp packets of a frame are
    // written to the gop cache together if the low latency mode is disabled
    for (int low_latency : { 1, 0 }) {
        mINI::Instance()[Rtsp::kLowLatency] = low_latency;
        NOTICE_EMIT(BroadcastReloadConfigArgs, Broadcast::kBroadcastReloadConfig);
        auto big_frame = [](int64_t stamp) {
            return [stamp](Source &src) {
                src.writeVideo(stamp + 80, true, 600);
                // 关键帧之后的B帧可能先显示
                // B frames after the key frame may be displayed before it
                src.writeVideo(stamp + 40);
                src.writeVideo(stamp + 200);
                src.writeVideo(stamp + 160);
                src.writeAudio(stamp + 10);
                src.writeVideo(stamp + 120);
                src.writeAudio(stamp + 30);
            };
        };
        auto mode = "big key frame, low latency " + to_string(low_latency);
        run(mode, { ten, true, -1, -1 }, both, { { "", big_frame(0), "npt=0.01-10.00", { "seq=1;rtptime=7200", "seq=0;rtptime=80" } } });
        run(mode + ", seek", file, both, { { seek, big_frame(5000), "npt=5.01-10.00", { "seq=1;rtptime=457200", "seq=1;rtptime=40080" } } });
    }
    mINI::Instance()[Rtsp::kLowLatency] = 1;
    NOTICE_EMIT(BroadcastReloadConfigArgs, Broadcast::kBroadcastReloadConfig);
    // 关键帧超过512个rtp时，等待500毫秒的媒体
    // It waits for 500 ms of media if the key frame has more than 512 rtp packets
    auto big_frames = [](int64_t duration, int64_t audio) {
        return [=](Source &src) {
            src.writeVideo(5000, true, 600);
            for (int64_t i = 20; i <= duration; i += 20) {
                src.writeVideo(5000 + i);
            }
            if (audio >= 0) {
                src.writeAudio(audio);
            }
        };
    };
    for (bool seekable : { true, false }) {
        Vod vod { ten, seekable, 5000, 5000 };
        auto mode = string("big key frame, ") + (seekable ? "file" : "pulled vod");
        run(mode + ", late audio", vod, both, { { seek, big_frames(480, 4990), "npt=4.99-10.00", { "seq=1;rtptime=450000", "seq=1;rtptime=39920" } } });
        run(mode + ", no audio", vod, both, { { seek, big_frames(500, -1), "npt=5.00-10.00", { "seq=1;rtptime=450000", "seq=0;rtptime=40000" } } });
    }
    // 时间戳不变时，缓存的rtp个数也有上限
    // The number of cached rtp packets is also limited if the timestamp does not change
    run("the timestamp does not change", file, both,
        { { seek, [](Source &src) { src.writeVideo(5000, true, 9000); }, "npt=5.00-10.00", { "seq=1;rtptime=450000", "seq=0;rtptime=40000" } } });

    // 直播不变：不等待更多的帧，没有rtp的track的信息也不移动
    // Live streams are not changed: more frames are not waited for, and the info of a track without rtp packets is not moved
    run("live", { "", false, 1000, 1000 }, both, {
        { "", [](Source &src) { src.writeVideo(2000, true, 600); }, "npt=0.00-", { "seq=1;rtptime=180000", "seq=0;rtptime=8000" } },
        { "", [](Source &src) { src.writeVideo(9000, true); src.writeAudio(9000); }, "npt=0.00-", { "seq=601;rtptime=810000", "seq=1;rtptime=72000" } },
    });

    // 源结束时还没有回复，那么使用已有的数据回复；直播仍然直接断开
    // If the source ends before the reply, reply with the data so far; the connection of a live stream is still closed directly
    for (int packets : { 1, 600 }) {
        run("the source ends after " + to_string(packets) + " packets", file, both, { { seek, [packets](Source &src) {
            src.writeVideo(5000, true, packets);
            src.end();
        }, "npt=5.00-10.00", { "seq=1;rtptime=450000", "seq=0;rtptime=40000" } } });
    }
    // 一个rtp都没有，信息不变
    // The info is not changed because there are no rtp packets at all
    run("the source ends after 0 packets", file, both, { { seek, [](Source &src) { src.end(); }, "npt=1.00-10.00", { "seq=0;rtptime=90000", "seq=0;rtptime=8000" } } });
    run("the source ends after resuming", file, both, {
        { seek, [](Source &src) { src.writeVideo(5000, true); src.writeAudio(4980); }, "npt=4.98-10.00", { "seq=1;rtptime=450000", "seq=1;rtptime=39840" } },
        { "", [](Source &src) { src.end(); }, "npt=4.98-10.00", { "seq=1;rtptime=450000", "seq=1;rtptime=39840" } },
    });
    run("live, the source ends", { "", false, 1000, 1000 }, both, { { "", [](Source &src) { src.writeVideo(2000, true); src.end(); }, "", {} } });

    // PLAY还没有回复时重新DESCRIBE，track已经改变，不再回复PLAY
    // DESCRIBE is sent again before PLAY is replied and the tracks are changed, PLAY is not replied any more
    run("DESCRIBE again", file, both, { { seek, [&](Source &src) { src.writeVideo(5000, true); src.setSdp(ten, false); }, "DESCRIBE", {} } });

    poller->sync([&]() { server = nullptr; });
    if (!failed) {
        cout << "all rtsp play range tests passed" << endl;
    }
    return failed;
}
