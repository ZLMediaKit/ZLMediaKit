/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

// track未全部就绪时开始录制或发送rtp的回归用例
// 覆盖: rtsp/rtmp流注册时track可能还未全部就绪，此时开始录制或发送rtp，输出中的track应与就绪后再开始时相同，不能缺少后就绪的track，
//       不能多出一直没有数据的track，也不能使用sdp中过时的sps；重连后也一样。
// Regression test for starting to record or send rtp before all the tracks are ready: an rtsp or rtmp stream may be registered before all of its
// tracks are ready, the tracks in the output should be the same as those when starting after they are ready, without missing the tracks that are
// ready later, without an extra track that never has data, and without using the outdated sps in the sdp; the same applies after a reconnection.

#include <algorithm>
#include <functional>
#include <iostream>
#include <mutex>
#include <string>
#include <vector>

#include "Common/MultiMediaSourceMuxer.h"
#include "Common/Parser.h"
#include "Common/config.h"
#include "Extension/Factory.h"
#include "Network/Socket.h"
#include "Thread/semaphore.h"
#include "Util/File.h"
#include "Util/NoticeCenter.h"
#include "ext-codec/AAC.h"
#include "ext-codec/H264.h"

using namespace std;
using namespace toolkit;
using namespace mediakit;

namespace {

// 开始录制或发送rtp的时机
// When to start recording or sending rtp
enum Moment {
    kBeforeTracks, // 添加track前，例如metadata中没有编码信息的rtmp流  Before the tracks are added, e.g. rtmp without the codecs in its metadata
    kBeforeData, // 添加track后，收到数据前  After the tracks are added and before any data
    kReconnected, // 重连后，收到数据前  After a reconnection and before any data
    kInTrackReady, // 视频就绪的回调中，此时音频未就绪  In the callback of the video being ready, the audio is not ready yet
    kInMediaChanged, // fmp4注册的回调中  In the callback of the fmp4 being registered
    kInAllTrackReady, // 所有track就绪的回调中  In the callback of all the tracks being ready
    kAfterReady, // 所有track就绪后  After all the tracks are ready
};

const vector<pair<Moment, string>> s_moments = {
    { kBeforeTracks, "before tracks" },
    { kBeforeData, "before data" },
    { kReconnected, "reconnected" },
    { kInTrackReady, "in track ready" },
#ifdef ENABLE_MP4
    { kInMediaChanged, "in media changed" },
#endif
    { kInAllTrackReady, "in all track ready" },
    { kAfterReady, "after ready" },
};

const MediaTuple s_tuple { DEFAULT_VHOST, "live", "test_record_late_tracks", "" };
const string s_start_code("\x00\x00\x00\x01", 4);
const string s_sps("\x67\x42\xC0\x1F\xDA\x01\x40\x16\xE8\x40\x00\x00\x03\x00\x40\x00\x00\x0F\x23\xC6\x0C\xA8", 22);
const string s_pps("\x68\xCE\x3C\x80", 4);
// 与实际的sps仅level不同
// Only the level is different from the actual sps
const string s_sps_in_sdp("\x67\x42\xC0\x28\xDA\x01\x40\x16\xE8\x40\x00\x00\x03\x00\x40\x00\x00\x0F\x23\xC6\x0C\xA8", 22);

int s_failed = 0;

// 收到track时执行回调的自定义复用器
// A customized muxer that runs a callback when a track is received
struct Delegate : public MediaSinkInterface {
    function<void()> on_track;

    bool addTrack(const Track::Ptr &) override {
        on_track();
        return true;
    }
    bool inputFrame(const Frame::Ptr &) override { return true; }
};

// 模拟rtsp/rtmp流，只在其归属线程使用
// Simulates an rtsp or rtmp stream, only used in its owner thread
class Stream : public MultiMediaSourceMuxer::Listener, public std::enable_shared_from_this<Stream> {
public:
    // start用于开始录制或发送rtp；audio_data为true时，音频比视频晚就绪；否则sdp中的g711音频一直没有数据，会添加静音aac音频
    // start is used to start recording or sending rtp; if audio_data is true, the audio is ready later than the video, otherwise the g711 audio in the
    // sdp never has data and a mute aac audio is added
    Stream(Moment moment, bool audio_data, function<void(MultiMediaSourceMuxer &)> start)
        : _moment(moment)
        , _audio_data(audio_data)
        , _start(std::move(start)) {}

    ~Stream() override { NoticeCenter::Instance().delListener(this); }

    // 创建流，直到需要新的数据为止
    // Creates the stream until new data is needed
    void create() {
        auto delegate_in = std::make_shared<Delegate>();
        delegate_in->on_track = [this]() { startAt(kInTrackReady); };
        NoticeCenter::Instance().addListener(this, Broadcast::kBroadcastCreateMuxer, [&](BroadcastCreateMuxerArgs) { delegate = delegate_in; });
        NoticeCenter::Instance().addListener(this, Broadcast::kBroadcastMediaChanged, [this](BroadcastMediaChangedArgs) {
            if (bRegist && sender.getSchema() == FMP4_SCHEMA) {
                startAt(kInMediaChanged);
            }
        });

        ProtocolOption option;
        option.enable_rtsp = option.enable_rtmp = option.enable_ts = option.enable_hls = option.enable_hls_fmp4 = option.enable_mp4 = false;
        option.enable_fmp4 = _moment == kInMediaChanged;
        option.add_mute_audio = true;
        _muxer = std::make_shared<MultiMediaSourceMuxer>(s_tuple, 0, option);
        _muxer->setTrackListener(shared_from_this());

        startAt(kBeforeTracks);
        if (_moment == kBeforeTracks) {
            return;
        }
        addTracks();
        startAt(kBeforeData);
        if (_moment == kReconnected) {
            // 重连前已有其他读取者，其所在线程的gop缓存在重连后不会清空
            // There is another reader before the reconnection, the gop cache of its thread is not cleared after the reconnection
            _reader = _muxer->getFrameReader();
            inputFrames();
            _muxer->resetTracks();
            addTracks();
            startAt(kReconnected);
        } else if (_moment == kAfterReady) {
            inputFrames();
            startAt(kAfterReady);
        }
    }

    void play() {
        if (_moment == kBeforeTracks) {
            addTracks();
        }
        inputFrames();
    }

private:
    void onAllTrackReady() override { startAt(kInAllTrackReady); }

    void startAt(Moment moment) {
        if (_moment == moment && _start) {
            // 只开始一次
            // Only start once
            auto start = std::move(_start);
            _start = nullptr;
            start(*_muxer);
        }
    }

    void addTracks() {
        // 音频有数据时，sdp中没有sps，否则sdp中的sps与实际的不同
        // There is no sps in the sdp if the audio has data, otherwise the sps in the sdp is different from the actual one
        Track::Ptr video = _audio_data ? std::make_shared<H264Track>() : std::make_shared<H264Track>(s_sps_in_sdp, s_pps, 0, 0);
        // aac为44100Hz，双声道
        // The aac is 44100Hz stereo
        Track::Ptr audio = _audio_data ? std::make_shared<AACTrack>(string("\x12\x10", 2)) : Factory::getTrackByCodecId(CodecG711A, 8000, 1, 16);
        video->setIndex(TrackVideo);
        audio->setIndex(TrackAudio);
        _muxer->addTrack(video);
        _muxer->addTrack(audio);
        _muxer->addTrackCompleted();
    }

    // 输入3秒数据，每秒一个关键帧
    // Inputs data for 3 seconds with a keyframe every second
    void inputFrames() {
        if (!_audio_data) {
            // 等待音频超时，见setAudioTimeout；该时间由后台线程更新，机器繁忙时会延后
            // Wait for the timeout of the audio, see setAudioTimeout; the time is updated by a background thread, which is delayed on a busy machine
            for (auto start = getCurrentMillisecond(); getCurrentMillisecond() < start + 10;) {
                usleep(1000);
            }
        }
        for (int i = 0; i < 75; ++i, _dts += 40) {
            auto nalu = i % 25 ? s_start_code + "\x41\x9A\x02" : s_start_code + s_sps + s_start_code + s_pps + s_start_code + "\x65\x88\x84";
            // 过小的mp4文件会被删除，因此填充数据
            // A too small mp4 file is deleted, so pad the data
            inputFrame(CodecH264, TrackVideo, nalu + string(100, '\xFF'));
            if (_audio_data) {
                inputFrame(CodecAAC, TrackAudio, string("\xFF\xF1\x50\x80\x01\x7F\xFC\x21\x10\x04\x60", 11));
            }
        }
    }

    void inputFrame(CodecId codec, int index, string data) {
        auto frame = Factory::getFrameFromBuffer(codec, std::make_shared<BufferString>(std::move(data)), _dts, _dts);
        frame->setIndex(index);
        _muxer->inputFrame(frame);
    }

private:
    Moment _moment;
    bool _audio_data;
    uint64_t _dts = 1000;
    function<void(MultiMediaSourceMuxer &)> _start;
    MultiMediaSourceMuxer::Ptr _muxer;
    MultiMediaSourceMuxer::RingType::RingReader::Ptr _reader;
};

// 音频没有数据时，1毫秒后即忽略，否则一直等待
// An audio without data is ignored after 1ms, otherwise keep waiting for it
void setAudioTimeout(bool audio_data) {
    mINI::Instance()[General::kWaitAudioTrackDataMS] = audio_data ? 60 * 1000 : 1;
    NOTICE_EMIT(BroadcastReloadConfigArgs, Broadcast::kBroadcastReloadConfig);
}

void check(const string &name, const pair<Moment, string> &moment, bool audio_data, const string &got, const string &expected) {
    if (got != expected) {
        cerr << name << " started " << moment.second << (audio_data ? "" : ", no audio data") << ", expected: " << expected << ", got: " << got << endl;
        ++s_failed;
    }
}

#if defined(ENABLE_HLS) || defined(ENABLE_RTPPROXY)
// 从ts的首个pmt中获取所有track，h264为v，aac为a，其他为?
// Gets all the tracks from the first pmt of the ts, h264 is v, aac is a, the others are ?
string getTSTracks(const string &ts) {
    for (size_t pos = 0; pos + 188 <= ts.size(); pos += 188) {
        auto packet = (const uint8_t *)ts.data() + pos;
        // pmt位于包的开头且没有adaptation field，table id为2
        // The pmt is at the beginning of a packet without the adaptation field, its table id is 2
        if (packet[0] != 0x47 || (packet[1] & 0x40) == 0 || (packet[3] & 0x30) != 0x10 || packet[4] != 0 || packet[5] != 0x02) {
            continue;
        }
        auto section = packet + 5;
        auto end = 3 + ((section[1] & 0x0F) << 8 | section[2]) - 4 /*crc*/;
        string ret;
        for (int i = 12 + ((section[10] & 0x0F) << 8 | section[11]); i + 5 <= end && i + 5 <= 183; i += 5 + ((section[i + 3] & 0x0F) << 8 | section[i + 4])) {
            ret += section[i] == 0x1B ? 'v' : (section[i] == 0x0F ? 'a' : '?');
        }
        return ret;
    }
    return "";
}
#endif

#ifdef ENABLE_MP4
// 获取mp4中的所有track，h264为v(sps与实际不同时为x)，aac为a，g711为?
// Gets all the tracks in the mp4, h264 is v (x if the sps is different from the actual one), aac is a, g711 is ?
string getMP4Tracks(const string &mp4) {
    string ret;
    for (size_t pos = 0; pos + 4 < mp4.size(); ++pos) {
        if (mp4.compare(pos, 4, "avcC") == 0) {
            // sps之前有8个字节
            // There are 8 bytes before the sps
            ret += mp4.compare(pos + 12, s_sps.size(), s_sps) == 0 ? 'v' : 'x';
        } else if (mp4.compare(pos, 4, "esds") == 0) {
            ret += 'a';
        } else if (mp4.compare(pos, 4, "alaw") == 0) {
            ret += '?';
        }
    }
    return ret;
}
#endif

// 在指定的时机开始录制，返回录制结果中的所有track
// Starts recording at the specified moment and returns all the tracks in the result
string record(const string &dir, Recorder::type type, Moment moment, bool audio_data) {
    static int tag;
    semaphore sem;
    string ret, mp4_path;
    NoticeCenter::Instance().addListener(&tag, Broadcast::kBroadcastRecordMP4, [&](BroadcastRecordMP4Args) {
        mp4_path = info.file_path;
        sem.post();
    });

    auto poller = EventPollerPool::Instance().getPoller();
    poller->sync([&]() {
        auto stream = std::make_shared<Stream>(moment, audio_data, [&](MultiMediaSourceMuxer &muxer) {
            muxer.setupRecord(MediaSource::NullMediaSource(), type, true, dir, 0);
        });
        stream->create();
        stream->play();
#if defined(ENABLE_HLS) || defined(ENABLE_RTPPROXY)
        if (type == Recorder::type_ts) {
            auto src = dynamic_pointer_cast<TSMediaSource>(MediaSource::find(TS_SCHEMA, s_tuple.vhost, s_tuple.app, s_tuple.stream));
            if (src) {
                string ts;
                src->getRing()->attach(poller)->setReadCB([&](const TSMediaSource::RingDataType &list) {
                    list->for_each([&](const TSPacket::Ptr &packet) { ts.append(packet->data(), packet->size()); });
                });
                ret = getTSTracks(ts);
            }
        }
#endif
#ifdef ENABLE_MP4
        if (type == Recorder::type_fmp4) {
            auto src = dynamic_pointer_cast<FMP4MediaSource>(MediaSource::find(FMP4_SCHEMA, s_tuple.vhost, s_tuple.app, s_tuple.stream));
            ret = src ? getMP4Tracks(src->getInitSegment()) : "";
        }
#endif
    });

#ifdef ENABLE_MP4
    if (type == Recorder::type_mp4) {
        // 文件在后台线程关闭
        // The file is closed in a background thread
        ret = sem.wait(10 * 1000) ? getMP4Tracks(File::loadFile(mp4_path)) : "";
    }
    if (type == Recorder::type_hls_fmp4) {
        auto path = File::parentDir(Recorder::getRecordPath(type, s_tuple, dir));
        ret = getMP4Tracks(File::loadFile(path + "init.mp4")) + " " + findSubString(File::loadFile(path + "dash.mpd").data(), "codecs=\"", "\"");
    }
#endif
#ifdef ENABLE_HLS
    if (type == Recorder::type_hls) {
        vector<string> files;
        File::scanDir(dir, [&](const string &path, bool is_dir) {
            if (!is_dir && end_with(path, ".ts")) {
                files.emplace_back(path);
            }
            return true;
        }, true);
        std::sort(files.begin(), files.end());
        ret = files.empty() ? "" : getTSTracks(File::loadFile(files[0]));
    }
#endif
    NoticeCenter::Instance().delListener(&tag, Broadcast::kBroadcastRecordMP4);
    File::delete_file(dir);
    return ret;
}

void testRecord(const string &dir) {
    struct Type {
        Recorder::type type;
        string name;
        string expected;
    };
    const vector<Type> types = {
#ifdef ENABLE_HLS
        { Recorder::type_hls, "hls", "va" },
#endif
#if defined(ENABLE_HLS) || defined(ENABLE_RTPPROXY)
        { Recorder::type_ts, "ts", "va" },
#endif
#ifdef ENABLE_MP4
        { Recorder::type_mp4, "mp4", "va" },
        { Recorder::type_fmp4, "fmp4", "va" },
        // 包括dash的codecs属性
        // Including the codecs attribute of dash
        { Recorder::type_hls_fmp4, "hls.fmp4", "va avc1.42c01f,mp4a.40.2" },
#endif
    };
    for (auto audio_data : { true, false }) {
        setAudioTimeout(audio_data);
        for (auto &moment : s_moments) {
            for (auto &type : types) {
                if (type.type == Recorder::type_fmp4 && moment.first == kInMediaChanged) {
                    // 此时已开启fmp4
                    // The fmp4 is already enabled in this case
                    continue;
                }
                check(type.name, moment, audio_data, record(dir, type.type, moment.first, audio_data), type.expected);
            }
        }
    }
}

// 事件录制需要立即返回文件路径，因此track未全部就绪时应返回失败且不生成文件；就绪后录制的文件应包含所有track
// The event recording returns the path of the file immediately, so it should fail without creating a file if the tracks are not all ready; the file
// recorded after they are ready should contain all of them
void testEventRecord(const string &dir) {
#ifdef ENABLE_MP4
    mINI::Instance()[Protocol::kMP4SavePath] = dir;
    for (auto audio_data : { true, false }) {
        setAudioTimeout(audio_data);
        for (auto &moment : s_moments) {
            string ret;
            EventPollerPool::Instance().getPoller()->sync([&]() {
                string path;
                auto stream = std::make_shared<Stream>(moment.first, audio_data, [&](MultiMediaSourceMuxer &muxer) {
                    // 与startSendRtp一样，会提前创建gop缓存
                    // It creates the gop cache in advance, the same as startSendRtp
                    muxer.getFrameReader();
                    try {
                        path = muxer.startRecord("event.mp4", 1000, 1000);
                    } catch (const std::exception &) {
                        ret = "failed";
                    }
                });
                stream->create();
                stream->play();
                ret += path;
            });
            if (start_with(ret, "failed")) {
                File::scanDir(dir, [&](const string &path, bool) {
                    ret += " " + path;
                    return true;
                }, true);
            } else {
                // 文件在后台线程关闭，此时可能还未写完
                // The file is closed in a background thread, so it may not be completely written yet
                auto path = ret;
                Ticker ticker;
                while ((ret = getMP4Tracks(File::loadFile(path))) != "va" && ticker.elapsedTime() < 10 * 1000) {
                    usleep(10 * 1000);
                }
            }
            check("event", moment, audio_data, ret, moment.first == kInAllTrackReady || moment.first == kAfterReady ? "va" : "failed");
            File::delete_file(dir);
        }
    }
#endif
}

// 不能写入init.mp4的track应返回失败，且不出现在dash的codecs属性中
// Adding a track that cannot be written to the init.mp4 should fail, and it should not be in the codecs attribute of dash
void testUnreadyTrack() {
#if defined(ENABLE_HLS) && defined(ENABLE_MP4)
    auto recorder = Recorder::createRecorder(Recorder::type_hls_fmp4, s_tuple, ProtocolOption());
    if (recorder->addTrack(std::make_shared<H264Track>()) || !recorder->addTrack(std::make_shared<H264Track>(s_sps, s_pps, 0, 0))) {
        cerr << "only the ready track should be added to hls.fmp4" << endl;
        ++s_failed;
    }
#endif
}

#ifdef ENABLE_RTPPROXY
// 在指定的时机开始发送rtp(ts格式)，返回收到的所有track
// Starts sending rtp in ts format at the specified moment and returns all the tracks received
string sendRtp(Moment moment, bool audio_data) {
    mutex mtx;
    string ts;
    semaphore started, received;
    auto receiver = Socket::createSocket();
    if (!receiver->bindUdpSock(0, "127.0.0.1")) {
        return "bind udp port failed";
    }
    receiver->setOnRead([&](Buffer::Ptr &buf, struct sockaddr *, int) {
        lock_guard<mutex> lck(mtx);
        auto done = !getTSTracks(ts).empty();
        if (!done && buf->size() > RtpPacket::kRtpHeaderSize) {
            ts.append(buf->data() + RtpPacket::kRtpHeaderSize, buf->size() - RtpPacket::kRtpHeaderSize);
            if (!getTSTracks(ts).empty()) {
                received.post();
            }
        }
    });

    MediaSourceEvent::SendRtpArgs args;
    args.data_type = MediaSourceEvent::SendRtpArgs::kRtpTS;
    args.ssrc = "1";
    args.dst_url = "127.0.0.1";
    args.dst_port = receiver->get_local_port();
    {
        // 使用系统分配的端口，防止默认的端口范围被其他程序占用
        // Use a port assigned by the system, in case the default port range is occupied by other programs
        auto sock = Socket::createSocket();
        if (sock->bindUdpSock(0, "127.0.0.1")) {
            args.src_port = sock->get_local_port();
        }
    }

    auto poller = EventPollerPool::Instance().getPoller();
    std::shared_ptr<Stream> stream;
    poller->sync([&]() {
        stream = std::make_shared<Stream>(moment, audio_data, [&](MultiMediaSourceMuxer &muxer) {
            muxer.startSendRtp(args, [&](uint16_t, const SockException &) { started.post(); });
        });
        stream->create();
    });
    if (moment != kInTrackReady && moment != kInAllTrackReady) {
        // 确保连接成功后才输入数据
        // Make sure that the data is input after connecting
        started.wait(10 * 1000);
    }
    poller->sync([&]() { stream->play(); });
    received.wait(10 * 1000);
    poller->sync([&]() { stream = nullptr; });
    // 等待发送对象和接收回调执行完毕
    // Wait for the sender and the callback of receiving to finish
    receiver->getPoller()->sync([&]() { receiver = nullptr; });
    return getTSTracks(ts);
}

void testSendRtp() {
    for (auto audio_data : { true, false }) {
        setAudioTimeout(audio_data);
        for (auto &moment : s_moments) {
            if (moment.first != kInMediaChanged) {
                check("rtp", moment, audio_data, sendRtp(moment.first, audio_data), "va");
            }
        }
    }
}
#else
void testSendRtp() {}
#endif // ENABLE_RTPPROXY

} // namespace

int main() {
    Logger::Instance().setWriter(std::make_shared<AsyncLogWriter>());
    auto dir = exeDir() + "test_record_late_tracks_files/";
    // 防止hls文件被延时删除
    // Prevent the hls files from being deleted later
    mINI::Instance()[Hls::kSegmentKeep] = 1;
    try {
        testRecord(dir);
        testEventRecord(dir);
        testUnreadyTrack();
        testSendRtp();
    } catch (const std::exception &ex) {
        cerr << ex.what() << endl;
        ++s_failed;
    }
    File::delete_file(dir);
    if (s_failed) {
        cerr << "test_record_late_tracks failed: " << s_failed << endl;
        return 1;
    }
    cout << "test_record_late_tracks passed" << endl;
    return 0;
}
