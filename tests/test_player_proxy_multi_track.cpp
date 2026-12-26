/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

// 拉流代理多track回归用例(不连接网络)
// Regression tests for multiple tracks in the player proxy (no network connection)

#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#include "Common/config.h"
#include "Extension/Factory.h"
#include "Http/HlsPlayer.h"
#include "Player/PlayerProxy.h"
#include "ext-codec/H264.h"

using namespace std;
using namespace toolkit;
using namespace mediakit;

namespace {

void expect(bool cond, const string &message) {
    if (!cond) {
        throw runtime_error(message);
    }
}

Track::Ptr makeTrack(CodecId codec, int index) {
    Track::Ptr track;
    if (codec == CodecH264) {
        static const string sps("\x67\x42\xC0\x1F\xDA\x01\x40\x16\xE8\x40\x00\x00\x03\x00\x40\x00\x00\x0F\x23\xC6\x0C\xA8", 22);
        static const string pps("\x68\xCE\x3C\x80", 4);
        track = std::make_shared<H264Track>(sps, pps, 0, 0);
    } else {
        track = Factory::getTrackByCodecId(codec, 8000, 1, 16);
    }
    track->setIndex(index);
    return track;
}

Frame::Ptr makeFrame(const Track::Ptr &track, uint64_t dts) {
    static string video("\x00\x00\x00\x01\x65\x88\x84\x00", 8);
    static string audio(160, '\x55');
    auto &data = track->getTrackType() == TrackVideo ? video : audio;
    auto frame = Factory::getFrameFromPtr(track->getCodecId(), &data[0], data.size(), dts, dts);
    frame->setIndex(track->getIndex());
    return frame;
}

// 返回track的index列表，视频index前加'v'，音频加'a'
// Returns the indexes of the tracks, prefixed with 'v' for video and 'a' for audio
string dump(const vector<Track::Ptr> &tracks) {
    string ret;
    for (auto &track : tracks) {
        ret += (track->getTrackType() == TrackVideo ? "v" : "a") + to_string(track->getIndex()) + " ";
    }
    return ret;
}

struct Listener : public TrackListener {
    bool addTrack(const Track::Ptr &) override { return true; }
    void addTrackCompleted() override {
        completed = true;
        for (auto &track : demuxer->getTracks(false)) {
            track->addDelegate([this](const Frame::Ptr &frame) {
                // 视频关键帧前会补发配置帧，同一track的连续帧只记录一次
                // Config frames are inserted before the video key frame, so consecutive frames of a track are recorded only once
                auto index = to_string(frame->getIndex()) + " ";
                if (frames.size() < index.size() || frames.compare(frames.size() - index.size(), index.size(), index) != 0) {
                    frames += index;
                }
                return true;
            });
        }
    }
    void resetTracks() override {}
    HlsDemuxer *demuxer = nullptr;
    bool completed = false;
    string frames;
};

void testDemuxer(const EventPoller::Ptr &poller) {
    Listener listener;
    auto demuxer = std::make_shared<HlsDemuxer>();
    listener.demuxer = demuxer.get();
    demuxer->start(poller, &listener);
    // 视频排在多个音频之后，且index不按顺序
    // The video comes after several audios, and the indexes are out of order
    vector<Track::Ptr> tracks = { makeTrack(CodecG711A, 258), makeTrack(CodecG711A, 256), makeTrack(CodecG711A, 300), makeTrack(CodecH264, 257) };
    for (auto &track : tracks) {
        expect(demuxer->addTrack(track), "demuxer should accept track " + to_string(track->getIndex()));
    }
    demuxer->addTrackCompleted();
    // 首帧到达顺序与添加顺序不同
    // The first frames arrive in a different order
    for (auto i : { 1, 3, 0, 2 }) {
        demuxer->inputFrame(makeFrame(tracks[i], 0));
    }
    expect(listener.completed, "demuxer should be ready");
    // track与缓存的帧都按添加顺序输出，确保只支持一个音频的协议选中首个音频
    // Both the tracks and the cached frames are output in the order of adding, so that protocols with only one audio take the first audio
    expect(dump(demuxer->getTracks()) == "a258 a256 a300 v257 ", "unexpected demuxer tracks: " + dump(demuxer->getTracks()));
    expect(listener.frames == "258 256 300 257 ", "unexpected order of cached frames: " + listener.frames);
}

// 多余的视频不会被转发，没有数据时不应等待它
// The extra video is not forwarded, so it should not be waited for when it has no data
void testExtraVideo(const EventPoller::Ptr &poller) {
    Listener listener;
    auto demuxer = std::make_shared<HlsDemuxer>();
    listener.demuxer = demuxer.get();
    demuxer->start(poller, &listener);
    vector<Track::Ptr> tracks = { makeTrack(CodecH264, 256), makeTrack(CodecG711A, 257), makeTrack(CodecH264, 258), makeTrack(CodecG711A, 259) };
    for (auto &track : tracks) {
        demuxer->addTrack(track);
    }
    demuxer->addTrackCompleted();
    for (auto i : { 0, 1, 3 }) {
        demuxer->inputFrame(makeFrame(tracks[i], 0));
    }
    expect(listener.completed, "should not wait for the extra video without data");
    expect(dump(demuxer->getTracks()) == "v256 a257 a259 ", "unexpected tracks with an extra video: " + dump(demuxer->getTracks()));

    // 前两个track都是视频时仍全部保留
    // Both videos are kept if they are the first two tracks
    demuxer = std::make_shared<HlsDemuxer>();
    Listener videos_listener;
    videos_listener.demuxer = demuxer.get();
    demuxer->start(poller, &videos_listener);
    demuxer->addTrack(tracks[0]);
    demuxer->addTrack(tracks[2]);
    expect(dump(demuxer->getTracks(false)) == "v256 v258 ", "unexpected tracks with two videos: " + dump(demuxer->getTracks(false)));
}

// 没有数据的静音音轨被移除后重新补上时，不应出现重复的track
// The track should not be duplicated when a mute audio track without data is removed and added again
void testMuteTrack(const EventPoller::Ptr &poller) {
    Listener listener;
    auto demuxer = std::make_shared<HlsDemuxer>();
    listener.demuxer = demuxer.get();
    demuxer->start(poller, &listener);
    auto video = makeTrack(CodecH264, 256);
    demuxer->addTrack(video);
    demuxer->addTrack(makeTrack(CodecG711A, 0xFFFF));
    demuxer->addTrackCompleted();
    demuxer->inputFrame(makeFrame(video, 0));
    usleep((mINI::Instance()[General::kWaitAudioTrackDataMS].as<int>() + 100) * 1000);
    demuxer->inputFrame(makeFrame(video, 40));
    expect(dump(demuxer->getTracks()) == "v256 a65535 ", "unexpected tracks with a mute audio: " + dump(demuxer->getTracks()));
}

// 没有视频时解复用器不会调用addTrackCompleted，多个音轨都有数据后应立即就绪，否则较短的文件会一直无法就绪
// The demuxer does not call addTrackCompleted without video, the audios should be ready as soon as they have data, otherwise a short
// file never gets ready
void testAudioOnly(const EventPoller::Ptr &poller) {
    Listener listener;
    auto demuxer = std::make_shared<HlsDemuxer>();
    listener.demuxer = demuxer.get();
    vector<Track::Ptr> tracks = { makeTrack(CodecG711A, 256), makeTrack(CodecG711A, 257), makeTrack(CodecG711A, 258) };
    demuxer->start(poller, &listener);
    for (auto &track : tracks) {
        expect(demuxer->addTrack(track), "audio only demuxer should accept track " + to_string(track->getIndex()));
    }
    for (auto &track : tracks) {
        expect(!listener.completed, "audio only tracks should not be ready before all of them have data");
        demuxer->inputFrame(makeFrame(track, 0));
    }
    expect(listener.completed, "audio only tracks should be ready when all of them have data");
    expect(dump(demuxer->getTracks()) == "a256 a257 a258 ", "unexpected audio only tracks: " + dump(demuxer->getTracks()));

    // 添加track后较久才收到首帧，应忽略其他没有数据的音轨并就绪
    // The first frame arrives long after the tracks are added, the other audios without data are ignored and it should be ready
    Listener late_listener;
    demuxer = std::make_shared<HlsDemuxer>();
    late_listener.demuxer = demuxer.get();
    demuxer->start(poller, &late_listener);
    for (auto &track : tracks) {
        demuxer->addTrack(track);
    }
    usleep((mINI::Instance()[General::kWaitAudioTrackDataMS].as<int>() + 100) * 1000);
    demuxer->inputFrame(makeFrame(tracks[1], 0));
    expect(late_listener.completed && dump(demuxer->getTracks()) == "a257 ", "unexpected tracks with a late first frame: " + dump(demuxer->getTracks()));

    // 只有一个音轨时后续可能还有视频，不应立即就绪
    // There may be a video later if there is only one audio, it should not be ready immediately
    Listener single_listener;
    demuxer = std::make_shared<HlsDemuxer>();
    single_listener.demuxer = demuxer.get();
    demuxer->start(poller, &single_listener);
    demuxer->addTrack(tracks[0]);
    demuxer->inputFrame(makeFrame(tracks[0], 0));
    expect(!single_listener.completed, "a single audio should wait for more tracks");
}

void setWaitAudioTrackData(int ms) {
    mINI::Instance()[General::kWaitAudioTrackDataMS] = ms;
    NOTICE_EMIT(BroadcastReloadConfigArgs, Broadcast::kBroadcastReloadConfig);
}

// 切片或文件的数据到达很快，声明了但没有数据的音轨应按数据时长忽略，不能等到超时
// The data of segments or files arrives fast, so the audio declared without data should be ignored by the data duration instead of
// waiting for the timeout
void testEmptyAudio(const EventPoller::Ptr &poller) {
    Listener listener;
    auto demuxer = std::make_shared<HlsDemuxer>();
    listener.demuxer = demuxer.get();
    vector<Track::Ptr> tracks = { makeTrack(CodecH264, 256), makeTrack(CodecG711A, 257), makeTrack(CodecG711A, 258), makeTrack(CodecG711A, 259) };
    demuxer->start(poller, &listener);
    for (auto &track : tracks) {
        demuxer->addTrack(track);
    }
    demuxer->addTrackCompleted();

    // 调大等待时长，确保不是因为超时而就绪
    // Increase the waiting time to make sure that it is not ready because of the timeout
    int old_ms = mINI::Instance()[General::kWaitAudioTrackDataMS];
    int wait_ms = 60 * 1000;
    setWaitAudioTrackData(wait_ms);
    onceToken token(nullptr, [old_ms]() { setWaitAudioTrackData(old_ms); });
    demuxer->inputFrame(makeFrame(tracks[0], 0));
    demuxer->inputFrame(makeFrame(tracks[1], 0));
    // 视频可能比音频提前较多，不能作为判断依据；未超过等待时长的音轨应保留
    // The video may be far ahead of the audio, so it is not a criterion; the audio within the waiting duration should be kept
    demuxer->inputFrame(makeFrame(tracks[0], wait_ms * 5));
    demuxer->inputFrame(makeFrame(tracks[1], wait_ms));
    demuxer->inputFrame(makeFrame(tracks[2], wait_ms));
    expect(!listener.completed, "should wait for the audio without data");
    demuxer->inputFrame(makeFrame(tracks[1], wait_ms + 20));
    expect(listener.completed, "should be ready when an audio has no data for long");
    expect(dump(demuxer->getTracks()) == "v256 a257 a258 ", "unexpected tracks with an empty audio: " + dump(demuxer->getTracks()));
}

// 使用不支持的url，把打开失败当做播放成功处理，从而不需要网络
// Uses an unsupported url and handles the failure as a success, so that no network is needed
class OfflinePlayerProxy : public PlayerProxy {
public:
    using PlayerProxy::PlayerProxy;

    void play(const string &url, vector<Track::Ptr> tracks) {
        _tracks = std::move(tracks);
        PlayerProxy::play(url);
        for (auto &track : _tracks) {
            track->inputFrame(makeFrame(track, 0));
        }
    }

    vector<Track::Ptr> getTracks(bool) const override { return _tracks; }

protected:
    void onPlayResult(const SockException &) override { PlayerProxy::onPlayResult(SockException()); }

private:
    vector<Track::Ptr> _tracks;
};

vector<Track::Ptr> getSourceTracks(const string &stream) {
    auto src = MediaSource::find(RTSP_SCHEMA, DEFAULT_VHOST, "live", stream);
    expect(src != nullptr, stream + " should be registered");
    return src->getTracks();
}

vector<Track::Ptr> makeTracks(CodecId last_codec = CodecG711A) {
    return { makeTrack(CodecH264, 256), makeTrack(CodecG711A, 257), makeTrack(CodecG711A, 258), makeTrack(last_codec, 259) };
}

void testProxy(const EventPoller::Ptr &poller) {
    ProtocolOption option;
    // 仅检查rtsp，关闭其他依赖编译选项的协议
    // Only rtsp is checked, disable other protocols that depend on the build options
    option.enable_mp4 = option.enable_hls = option.enable_hls_fmp4 = option.enable_ts = option.enable_fmp4 = false;
    auto proxy = std::make_shared<OfflinePlayerProxy>(MediaTuple { DEFAULT_VHOST, "live", "multi", "" }, option, 0, poller);
    proxy->play("test://127.0.0.1/multi.ts", makeTracks());
    auto tracks = getSourceTracks("multi");
    expect(dump(tracks) == "v256 a257 a258 a259 ", "unexpected proxy tracks: " + dump(tracks));

    // track未变化时重连，保留原输出track
    // Reconnecting with the same tracks keeps the output tracks
    proxy->play("test://127.0.0.1/multi.ts", makeTracks());
    expect(getSourceTracks("multi") == tracks, "output tracks should be kept when tracks are not changed");

    // 最后一个track的编码变化时重连，重建输出track
    // Reconnecting with the codec of the last track changed rebuilds the output tracks
    proxy->play("test://127.0.0.1/multi.ts", makeTracks(CodecG711U));
    tracks = getSourceTracks("multi");
    expect(dump(tracks) == "v256 a257 a258 a259 ", "unexpected tracks after rebuilding: " + dump(tracks));
    expect(tracks.back()->getCodecId() == CodecG711U, "output tracks should be rebuilt when a track is changed");

    // track数减少时重连，重建输出track
    // Reconnecting with fewer tracks rebuilds the output tracks
    auto less = makeTracks();
    less.pop_back();
    proxy->play("test://127.0.0.1/multi.ts", less);
    tracks = getSourceTracks("multi");
    expect(dump(tracks) == "v256 a257 a258 ", "unexpected tracks after removing a track: " + dump(tracks));

    // track数增加时重连，重建一次后不再重复重建
    // Reconnecting with more tracks rebuilds the output tracks only once
    proxy->play("test://127.0.0.1/multi.ts", makeTracks());
    tracks = getSourceTracks("multi");
    expect(dump(tracks) == "v256 a257 a258 a259 ", "unexpected tracks after adding a track: " + dump(tracks));
    proxy->play("test://127.0.0.1/multi.ts", makeTracks());
    expect(getSourceTracks("multi") == tracks, "output tracks should be kept after adding a track");

    // 只转发首个视频；没有视频时只转发首个音频
    // Only the first video is forwarded, and only the first audio without video
    proxy->play("test://127.0.0.1/multi.ts", { makeTrack(CodecH264, 256), makeTrack(CodecG711A, 257), makeTrack(CodecH264, 258), makeTrack(CodecG711A, 259) });
    expect(dump(getSourceTracks("multi")) == "v256 a257 a259 ", "unexpected tracks with two videos: " + dump(getSourceTracks("multi")));
    proxy->play("test://127.0.0.1/multi.ts", { makeTrack(CodecG711A, 257), makeTrack(CodecG711A, 258) });
    expect(dump(getSourceTracks("multi")) == "a257 ", "unexpected tracks without video: " + dump(getSourceTracks("multi")));

    // 不支持多track的协议，保留首个视频和首个音频
    // Protocols without multiple tracks keep the first video and the first audio
    auto single = std::make_shared<OfflinePlayerProxy>(MediaTuple { DEFAULT_VHOST, "live", "single", "" }, option, 0, poller);
    auto reversed = makeTracks();
    std::swap(reversed[0], reversed[3]);
    single->play("test://127.0.0.1/single", reversed);
    tracks = getSourceTracks("single");
    expect(dump(tracks) == "v256 a259 ", "unexpected single proxy tracks: " + dump(tracks));
    single->play("test://127.0.0.1/single", reversed);
    expect(getSourceTracks("single") == tracks, "single output tracks should be kept when tracks are not changed");

    // 通过schema指定协议时同样支持多track
    // Multiple tracks are also supported when the protocol is specified by schema
    (*single)[Client::kSchema] = "ts";
    single->play("test://127.0.0.1/single", makeTracks());
    expect(dump(getSourceTracks("single")) == "v256 a257 a258 a259 ", "unexpected tracks with schema: " + dump(getSourceTracks("single")));
}

} // namespace

int main() {
    mINI::Instance()[General::kResetWhenRePlay] = 0;
    int ret = -1;
    auto poller = EventPollerPool::Instance().getPoller();
    poller->sync([&]() {
        try {
            testDemuxer(poller);
            testExtraVideo(poller);
            testAudioOnly(poller);
            testEmptyAudio(poller);
            testMuteTrack(poller);
            testProxy(poller);
            ret = 0;
            cout << "test_player_proxy_multi_track passed" << endl;
        } catch (const exception &ex) {
            cerr << "test_player_proxy_multi_track failed: " << ex.what() << endl;
        }
    });
    return ret;
}
