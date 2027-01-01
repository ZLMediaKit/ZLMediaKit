/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

// 拉流代理多track回归用例(仅使用本机网络，不连接外部网络)
// Regression tests for multiple tracks in the player proxy (only the local network is used, no external network connection)

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <iostream>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>

#include "Common/MultiMediaSourceMuxer.h"
#include "Common/config.h"
#include "Extension/Factory.h"
#include "Http/HlsPlayer.h"
#include "Player/PlayerProxy.h"
#include "Record/MP4Demuxer.h"
#include "Record/MP4Muxer.h"
#include "Util/File.h"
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

// 指定adts_header时，替换音频开头的数据
// If adts_header is specified, the beginning of the audio data is replaced
Frame::Ptr makeFrame(const Track::Ptr &track, uint64_t dts, const string &adts_header = "") {
    static string video("\x00\x00\x00\x01\x65\x88\x84\x00", 8);
    static string audio;
    audio = adts_header + string(160 - adts_header.size(), '\x55');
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

// 等待超过wait_audio_track_data_ms；框架的时钟不计入系统卡顿的时间，因此不能只用usleep
// Waits for more than wait_audio_track_data_ms; the clock of the framework does not count the time when the system is stuck, so it can not
// be done with usleep only
void waitAudioTimeout() {
    Ticker ticker;
    while (ticker.elapsedTime() < mINI::Instance()[General::kWaitAudioTrackDataMS].as<uint64_t>() + 100) {
        usleep(10 * 1000);
    }
}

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
    // track与缓存的帧都先输出视频，再按添加顺序输出音频，确保只支持一个音频的协议选中首个音频
    // Both the tracks and the cached frames are output with the video first and then the audios in the order of adding, so that protocols
    // with only one audio take the first audio
    expect(dump(demuxer->getTracks()) == "v257 a258 a256 a300 ", "unexpected demuxer tracks: " + dump(demuxer->getTracks()));
    expect(listener.frames == "257 258 256 300 ", "unexpected order of cached frames: " + listener.frames);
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
    waitAudioTimeout();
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
    waitAudioTimeout();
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

void setConfig(const string &key, int value) {
    mINI::Instance()[key] = value;
    NOTICE_EMIT(BroadcastReloadConfigArgs, Broadcast::kBroadcastReloadConfig);
}

// 切片或文件的数据到达很快，没有数据或无法解析的音频应按数据时长忽略，不能等到超时
// The data of segments or files arrives fast, so the audio without data or that can not be parsed should be ignored by the data
// duration instead of waiting for the timeout
void testEmptyAudio(const EventPoller::Ptr &poller) {
    // 调大等待时长，确保不是因为超时而就绪
    // Increase the waiting time to make sure that it is not ready because of the timeout
    int old_ms = mINI::Instance()[General::kWaitAudioTrackDataMS];
    int wait_ms = 60 * 1000;
    setConfig(General::kWaitAudioTrackDataMS, wait_ms);
    onceToken token(nullptr, [old_ms]() { setConfig(General::kWaitAudioTrackDataMS, old_ms); });

    auto video = makeTrack(CodecH264, 256);
    auto audio = makeTrack(CodecG711A, 257);
    auto audio2 = makeTrack(CodecG711A, 258);
    auto audio3 = makeTrack(CodecG711A, 259);
    auto invalid = makeTrack(CodecAAC, 260);

    struct Input {
        Track::Ptr track;
        uint64_t dts;
        string adts_header;
    };
    // 采样率无效
    // The sample rate is invalid
    string bad_sample_rate("\xFF\xF1\x7C\x80\x14\x1F\xFC", 7);
    // 长度超过实际数据
    // The length exceeds the actual data
    string bad_length("\xFF\xF1\x60\x80\x28\x1F\xFC", 7);
    // 输入最后一帧前不应就绪，之后应就绪并得到指定的track
    // It should not be ready before the last frame is input, and should be ready with the specified tracks after that
    auto check = [&](const string &name, const vector<Track::Ptr> &tracks, const vector<Input> &inputs, const string &expected) {
        Listener listener;
        auto demuxer = std::make_shared<HlsDemuxer>();
        listener.demuxer = demuxer.get();
        demuxer->start(poller, &listener);
        for (auto &track : tracks) {
            demuxer->addTrack(track);
        }
        demuxer->addTrackCompleted();
        for (auto &input : inputs) {
            expect(!listener.completed, "ready too early: " + name);
            demuxer->inputFrame(makeFrame(input.track, input.dts, input.adts_header));
        }
        expect(listener.completed, "not ready: " + name);
        expect(dump(demuxer->getTracks()) == expected, "unexpected tracks, " + name + ": " + dump(demuxer->getTracks()));
    };
    uint64_t end = wait_ms, over = wait_ms + 20;
    // 视频可能比音频提前较多，收到音频后才开始计时；未超过等待时长的音频应保留
    // The video may be far ahead of the audio, so the timing starts after an audio is received; the audio within the waiting duration
    // is kept
    check("empty audio", { video, audio, audio2, audio3 },
          { { video, 0 }, { video, end * 5 }, { audio, 0 }, { video, end * 6 }, { audio2, end }, { video, end * 7 }, { video, end * 7 + 20 } }, "v256 a257 a258 ");
    // 上级整段输出每个音频的缓存时，后面的音频应保留
    // The later audio is kept when the upstream outputs the whole cache of each audio in turn
    check("burst cache", { video, audio, audio2 }, { { video, 0 }, { video, over }, { audio, 0 }, { audio, end }, { audio, over }, { audio2, 0 } }, "v256 a257 a258 ");
    // 有数据的音频很快结束时，仍能就绪
    // It can still be ready when the audio with data ends soon
    check("short audio", { video, audio, audio2 }, { { audio, 0 }, { video, 0 }, { video, end }, { video, over } }, "v256 a257 ");
    check("audio only", { audio, audio2 }, { { audio, 0 }, { audio, end }, { audio, over } }, "a257 ");
    // 时间戳回绕后重新计时
    // The timing restarts after the timestamp wraps around
    check("wrap around", { video, audio, audio2 }, { { audio, 95443717 }, { video, 95443717 }, { video, 0 }, { video, end }, { video, over } }, "v256 a257 ");
    // 无法解析的音频视为没有数据，全部音频都无法解析时补上静音音频
    // The audio that can not be parsed is regarded as having no data, and the mute audio is added if no audio can be parsed
    for (auto &header : { string(), bad_sample_rate, bad_length }) {
        check("invalid audio", { video, audio, invalid }, { { invalid, 0, header }, { video, 0 }, { audio, 0 }, { invalid, end, header }, { video, over } }, "v256 a257 ");
        check("only invalid audio", { video, invalid }, { { invalid, 0, header }, { video, 0 }, { invalid, over, header }, { video, over } }, "v256 a65535 ");
    }
}

// 帧数据末尾写入媒体时间，据此计算每个track输出的时间戳与媒体时间之差，全部相等即为同步
// The media time is written at the end of the frame, from which the difference between the output timestamp and the media time of each track
// is calculated, and the tracks are synchronized if all of them are equal
class StampChecker : public MediaSinkInterface {
public:
    struct Input {
        // 媒体时间的范围
        // The range of the media time
        int start;
        int end;
        // 原始时间戳与媒体时间之差，从jump_at开始再加上jump
        // The difference between the original timestamp and the media time, plus jump since jump_at
        int base;
        int jump_at;
        int jump;
        // 没有数据的track
        // The tracks without data
        vector<int> skip;
    };

    bool addTrack(const Track::Ptr &) override { return true; }
    void resetTracks() override {}
    bool inputFrame(const Frame::Ptr &frame) override {
        if (frame->configFrame()) {
            return true;
        }
        int64_t dts = frame->dts();
        int64_t media = stoll(string(frame->data() + frame->size() - 8, 8), nullptr, 16);
        auto name = "the timestamp of track " + to_string(frame->getIndex());
        auto it = _outputs.emplace(frame->getIndex(), Output { dts - 1, media, 0 }).first;
        auto &last = it->second;
        expect(dts >= last.dts, name + " goes back");
        last.frozen = dts == last.dts ? last.frozen + 1 : 0;
        expect(last.frozen <= 5, name + " is frozen");
        last.dts = dts;
        last.media = media;
        return true;
    }

    // 首个音频之后的音频提前ahead毫秒到达
    // The audios after the first one arrive ahead milliseconds earlier
    static void input(const vector<Track::Ptr> &tracks, int ahead, const Input &in, const function<void(const Frame::Ptr &)> &cb) {
        for (int stamp = in.start - std::abs(ahead); stamp < in.end + std::abs(ahead); stamp += 20) {
            int audios = 0;
            for (auto &track : tracks) {
                auto is_video = track->getTrackType() == TrackVideo;
                auto media = stamp + (!is_video && audios++ ? ahead : 0);
                if (media < in.start || media >= in.end || (is_video && media % 40)
                    || std::find(in.skip.begin(), in.skip.end(), track->getIndex()) != in.skip.end()) {
                    continue;
                }
                char mark[9];
                snprintf(mark, sizeof(mark), "%08x", media);
                auto data = (is_video ? string("\x00\x00\x00\x01\x65\x88\x84", 7) : string(152, '\x55')) + mark;
                auto dts = in.base + media + (media >= in.jump_at ? in.jump : 0);
                auto frame = Factory::getFrameFromPtr(track->getCodecId(), &data[0], data.size(), dts, dts);
                frame->setIndex(track->getIndex());
                cb(frame);
            }
        }
    }

    int64_t getStamp(int index) const { return _outputs.at(index).dts; }

    void check(const vector<int> &indexes, const string &message) {
        for (auto index : indexes) {
            auto &output = _outputs.at(index);
            auto &first = _outputs.at(indexes[0]);
            auto diff = (output.dts - output.media) - (first.dts - first.media);
            expect(std::abs(diff) <= 60, "track " + to_string(index) + " is not synchronized " + message + ": " + to_string(diff));
        }
    }

private:
    struct Output {
        int64_t dts;
        int64_t media;
        int frozen;
    };
    map<int, Output> _outputs;
};

// 创建最多3个track的muxer，由checker检查输出的时间戳
// Creates a muxer with up to 3 tracks, and the output timestamps are checked by the checker
std::shared_ptr<MultiMediaSourceMuxer> makeStampMuxer(const std::shared_ptr<StampChecker> &checker, float dur_sec = 0.0f, int modify_stamp = ProtocolOption::kModifyStampRelative) {
    NoticeCenter::Instance().addListener(checker.get(), Broadcast::kBroadcastCreateMuxer, [checker](BroadcastCreateMuxerArgs) { delegate = checker; });
    onceToken token(nullptr, [&]() { NoticeCenter::Instance().delListener(checker.get()); });
    ProtocolOption option;
    option.enable_mp4 = option.enable_hls = option.enable_hls_fmp4 = option.enable_ts = option.enable_fmp4 = false;
    option.modify_stamp = modify_stamp;
    option.max_track = 3;
    return std::make_shared<MultiMediaSourceMuxer>(MediaTuple { DEFAULT_VHOST, "live", "stamp", "" }, dur_sec, option);
}

// 多个音频时，全部track应始终保持同步，不受数据到达的先后、时间戳跳变、中断以及重连的影响
// With multiple audios, all the tracks should always be synchronized, regardless of the arrival order of the data, timestamp jumps,
// interruptions and reconnections
void testStampSync(bool video_first, int ahead) {
    auto checker = std::make_shared<StampChecker>();
    auto muxer = makeStampMuxer(checker);
    vector<Track::Ptr> tracks;
    auto start = [&](int audio, int audio2) {
        tracks = { makeTrack(CodecG711A, audio), makeTrack(CodecG711A, audio2) };
        tracks.insert(video_first ? tracks.begin() : tracks.end(), makeTrack(CodecH264, 256));
        for (auto &track : tracks) {
            muxer->addTrack(track);
        }
        muxer->addTrackCompleted();
    };
    int media = 0;
    int base = 1000000;
    auto input = [&](int jump = 0, const vector<int> &skip = {}) {
        StampChecker::input(tracks, ahead, { media, media + 4000, base, media + 2000, jump, skip }, [&](const Frame::Ptr &frame) { muxer->inputFrame(frame); });
        media += 4000;
        base += jump;
    };

    start(257, 258);
    input();
    checker->check({ 256, 257, 258 }, "at the beginning");
    for (auto jump : { 100000, -50000, -3000 }) {
        input(jump);
        checker->check({ 256, 257, 258 }, "after the timestamp jumps " + to_string(jump));
        // 全部track的数据都结束后再跳变
        // The timestamp jumps after the data of all the tracks ends
        base += 1000;
        input();
        checker->check({ 256, 257, 258 }, "after the timestamp jumps slightly");
    }
    for (auto &skip : vector<vector<int>> { { 256 }, { 257 }, { 258 }, { 257, 258 } }) {
        input(0, skip);
        input();
        checker->check({ 256, 257, 258 }, "after track " + to_string(skip[0]) + " is resumed");
    }
    // 重连后首个音频被移除，并新增一个音频
    // The first audio is removed and another one is added after reconnection
    muxer->resetTracks();
    muxer->setMaxTrackCount(3);
    start(258, 259);
    input();
    checker->check({ 256, 258, 259 }, "after reconnection");
    input(0, { 258 });
    input();
    checker->check({ 256, 258, 259 }, "after the new first audio is resumed");
}

// 使用系统时间戳时，重连后应继续计时，不能回到0
// When the system timestamp is used, the timing should continue after reconnection instead of going back to 0
void testSystemStamp() {
    auto checker = std::make_shared<StampChecker>();
    auto muxer = makeStampMuxer(checker, 0.0f, ProtocolOption::kModifyStampSystem);
    auto input = [&](int audio, int audio2) {
        vector<Track::Ptr> tracks = { makeTrack(CodecH264, 256), makeTrack(CodecG711A, audio), makeTrack(CodecG711A, audio2) };
        for (auto &track : tracks) {
            muxer->addTrack(track);
        }
        muxer->addTrackCompleted();
        StampChecker::input(tracks, 0, { 0, 200, 1000000, 0, 0, {} }, [&](const Frame::Ptr &frame) {
            usleep(5 * 1000);
            muxer->inputFrame(frame);
        });
    };
    input(257, 258);
    auto stamp = checker->getStamp(256);
    expect(stamp >= 50, "unexpected system timestamp: " + to_string(stamp));
    muxer->resetTracks();
    muxer->setMaxTrackCount(3);
    // StampChecker会检查时间戳不能回退
    // StampChecker checks that the timestamps do not go back
    input(258, 259);
    for (auto index : { 256, 258, 259 }) {
        expect(checker->getStamp(index) > stamp, "the system timestamp of track " + to_string(index) + " restarts after reconnection");
    }
}

// 点播时应保持原始时间戳，不做同步
// The original timestamps should be kept when playing back, without synchronization
void testPlaybackStamp() {
    auto checker = std::make_shared<StampChecker>();
    auto muxer = makeStampMuxer(checker, 10.0f);
    vector<Track::Ptr> tracks = { makeTrack(CodecH264, 256), makeTrack(CodecG711A, 257), makeTrack(CodecG711A, 258) };
    for (auto &track : tracks) {
        muxer->addTrack(track);
    }
    muxer->addTrackCompleted();
    StampChecker::input(tracks, 660, { 0, 4000, 5000, 2000, 1000, {} }, [&](const Frame::Ptr &frame) { muxer->inputFrame(frame); });
    for (auto &track : tracks) {
        auto stamp = checker->getStamp(track->getIndex());
        auto last = track->getTrackType() == TrackVideo ? 9960 : 9980;
        expect(stamp == last, "the timestamp of track " + to_string(track->getIndex()) + " is changed when playing back: " + to_string(stamp));
    }
}

#if defined(ENABLE_MP4)
// 录制mp4时会再次同步时间戳，结果应相同
// The timestamps are synchronized again when recording mp4, and the result should be the same
void testMP4Stamp() {
    auto file = exeDir() + "test_player_proxy_multi_track.mp4";
    onceToken token(nullptr, [&]() { File::delete_file(file); });
    for (auto video_first : { true, false }) {
        vector<Track::Ptr> tracks = { makeTrack(CodecG711A, 257), makeTrack(CodecG711A, 258) };
        tracks.insert(video_first ? tracks.begin() : tracks.end(), makeTrack(CodecH264, 256));
        MP4Muxer muxer;
        muxer.openMP4(file);
        // 重置后之前的track已经释放，应重新同步
        // The previous tracks are released after resetting, so they should be synchronized again
        for (auto reset : { false, true }) {
            if (reset) {
                muxer.resetTracks();
            }
            for (auto &track : tracks) {
                muxer.addTrack(track);
            }
            muxer.addTrackCompleted();
        }
        auto input = [&](int start, const vector<int> &skip) {
            StampChecker::input(tracks, 660, { start, start + 4000, 1000000, 0, 0, skip }, [&](const Frame::Ptr &frame) { muxer.inputFrame(frame); });
        };
        input(0, {});
        input(4000, { 257 });
        input(8000, {});
        muxer.closeMP4();

        MP4Demuxer demuxer;
        demuxer.openMP4(file);
        // 读取时的index与录制时不同
        // The indexes when reading are different from those when recording
        vector<int> indexes;
        for (auto &track : demuxer.getTracks(false)) {
            indexes.emplace_back(track->getIndex());
        }
        expect(indexes.size() == tracks.size(), "unexpected number of tracks in the mp4 file");
        StampChecker checker;
        bool key = false, eof = false;
        while (!eof) {
            auto frame = demuxer.readFrame(key, eof);
            if (frame) {
                checker.inputFrame(frame);
            }
        }
        checker.check(indexes, "in the mp4 file");
    }
}
#endif // defined(ENABLE_MP4)

// 使用不支持的url，把打开失败当做指定的播放结果处理，从而不需要网络
// Uses an unsupported url and handles the failure as the specified result of playing, so that no network is needed
class OfflinePlayerProxy : public PlayerProxy {
public:
    using PlayerProxy::PlayerProxy;

    void play(const string &url, vector<Track::Ptr> tracks, const SockException &result = SockException()) {
        _tracks = std::move(tracks);
        _result = result;
        PlayerProxy::play(url);
        if (url.compare(0, 7, "test://") != 0) {
            // 支持的url是异步连接的，直接返回播放结果
            // A supported url is connected asynchronously, return the result directly
            onPlayResult(result);
        }
        for (auto &track : _tracks) {
            track->inputFrame(makeFrame(track, 0));
        }
    }

    // 不支持的url，立即播放失败
    // Uses an unsupported url, playing it fails at once
    void playUnsupported() {
        _result = SockException(Err_other, "unsupported");
        PlayerProxy::play("test://127.0.0.1/unsupported");
    }

    void disconnect() {
        onShutdown(SockException(Err_eof, "disconnected"));
    }

    vector<Track::Ptr> getTracks(bool) const override { return _tracks; }

protected:
    void onPlayResult(const SockException &) override { PlayerProxy::onPlayResult(_result); }

private:
    SockException _result;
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

    // srt同样支持多track
    // Multiple tracks are also supported by srt
    auto srt = std::make_shared<OfflinePlayerProxy>(MediaTuple { DEFAULT_VHOST, "live", "srt", "" }, option, 0, poller);
    srt->play("srt://127.0.0.1:1/srt", makeTracks());
    expect(dump(getSourceTracks("srt")) == "v256 a257 a258 a259 ", "unexpected srt proxy tracks: " + dump(getSourceTracks("srt")));

    // 通过schema指定协议时同样支持多track
    // Multiple tracks are also supported when the protocol is specified by schema
    (*single)[Client::kSchema] = "ts";
    single->play("test://127.0.0.1/single", makeTracks());
    expect(dump(getSourceTracks("single")) == "v256 a257 a258 a259 ", "unexpected tracks with schema: " + dump(getSourceTracks("single")));
}

// 释放、替换muxer或重置track之前，应输出平滑发送缓存的帧；如果在其回调中关闭代理或重新播放，之前的流程应立即停止；回调抛出异常则不受影响
// The frames cached for paced sending should be output before the muxer is released or replaced, or its tracks are reset, and the previous procedure
// should stop at once if the proxy is closed or played again in the callback; an exception in the callback should not affect them
void testPacedFrames(const EventPoller::Ptr &poller) {
    struct Output : public MediaSinkInterface {
        string frames;
        // 输出下一帧时执行一次
        // Executed once when the next frame is output
        function<void()> on_frame;

        bool addTrack(const Track::Ptr &) override { return true; }
        bool inputFrame(const Frame::Ptr &frame) override {
            if (!frame->configFrame()) {
                frames += to_string(frame->getIndex()) + " ";
            }
            auto cb = std::move(on_frame);
            on_frame = nullptr;
            if (cb) {
                cb();
            }
            return true;
        }
    };
    struct Result {
        // 返回之前输出的帧
        // The frames output before returning
        string frames;
        int connected;
        int closed;
        int repull;
    };
    ProtocolOption option;
    option.enable_mp4 = option.enable_hls = option.enable_hls_fmp4 = option.enable_ts = option.enable_fmp4 = option.enable_rtmp = false;
    option.paced_sender_ms = 1000;
    // 该地址只会异步地连接失败，此时用例已结束
    // This address only fails asynchronously, the case has ended by then
    string url = "rtmp://127.0.0.1:1/live/paced";
    auto tracks = [](CodecId audio) { return vector<Track::Ptr> { makeTrack(CodecH264, 256), makeTrack(audio, 257) }; };

    auto check = [&](const string &name, int reset_when_replay, int retry_count, const function<void(OfflinePlayerProxy &)> &action, const Result &expected) {
        setConfig(General::kResetWhenRePlay, reset_when_replay);
        onceToken token(nullptr, []() { setConfig(General::kResetWhenRePlay, 0); });
        for (string callback : { "", "throw", "close", "play", "play unsupported" }) {
            if (expected.frames.empty() && !callback.empty()) {
                break;
            }
            auto output = std::make_shared<Output>();
            NoticeCenter::Instance().addListener(output.get(), Broadcast::kBroadcastCreateMuxer, [&](BroadcastCreateMuxerArgs) { delegate = output; });
            onceToken token(nullptr, [&]() { NoticeCenter::Instance().delListener(output.get()); });

            auto proxy = std::make_shared<OfflinePlayerProxy>(MediaTuple { DEFAULT_VHOST, "live", "paced", "" }, option, retry_count, poller);
            int connected = 0, closed = 0;
            proxy->setOnConnect([&](const TranslationInfo &) { ++connected; });
            proxy->setOnClose([&](const SockException &) { ++closed; });
            proxy->play(url, tracks(CodecG711A));
            expect(connected == 1 && output->frames.empty(), "the frames should be cached at first");

            if (callback == "close") {
                output->on_frame = [&]() { static_cast<MediaSourceEvent &>(*proxy).close(MediaSource::NullMediaSource()); };
            } else if (callback == "play") {
                output->on_frame = [&]() { proxy->PlayerProxy::play(url); };
            } else if (callback == "play unsupported") {
                output->on_frame = [&]() { proxy->playUnsupported(); };
            } else if (callback == "throw") {
                output->on_frame = []() { throw runtime_error("output failed"); };
            }
            action(*proxy);
            auto dump = [&](const Result &result) {
                return "frames: " + result.frames + ", connected: " + to_string(result.connected) + ", closed: " + to_string(result.closed)
                    + ", repull: " + to_string(result.repull);
            };
            // 播放失败且不再重试时也会关闭
            // It is also closed if playing fails and is not retried
            auto close = callback == "close" || (callback == "play unsupported" && !retry_count);
            auto want = callback.empty() || callback == "throw" ? expected : Result { expected.frames, 1, close, 0 };
            auto got = dump({ output->frames, connected, closed, (int)proxy->getRePullCount() });
            expect(got == dump(want), name + (callback.empty() ? "" : ", " + callback + " in the callback") + ", got " + got + "; expected " + dump(want));
        }
    };
    auto disconnect = [](OfflinePlayerProxy &proxy) { proxy.disconnect(); };
    auto play = [&](CodecId audio, const SockException &result) {
        return [=](OfflinePlayerProxy &proxy) { proxy.play(url, tracks(audio), result); };
    };
    string all = "256 257 ";
    check("disconnected", 1, -1, disconnect, { all, 1, 0, 1 });
    check("disconnected without retrying", 0, 0, disconnect, { all, 1, 1, 0 });
    check("failed to play again", 0, 0, play(CodecG711A, SockException(Err_refused, "refused")), { all, 1, 1, 0 });
    check("played again", 1, -1, play(CodecG711A, SockException()), { all, 2, 0, 0 });
    check("played again with different tracks", 0, -1, play(CodecG711U, SockException()), { all, 2, 0, 0 });
    // 保留muxer时，缓存的帧仍应平滑发送
    // The cached frames should still be paced if the muxer is kept
    check("disconnected with the muxer kept", 0, -1, disconnect, { "", 1, 0, 1 });
    check("played again with the same tracks", 0, 0, play(CodecG711A, SockException()), { "", 2, 0, 0 });
}

#if defined(ENABLE_RTPPROXY)
// 按负载内容统计收到的rtp字节数
// Counts the received rtp bytes by the payload
struct RtpBytes {
    mutex mtx;
    map<uint8_t, size_t> bytes;

    // 等待收到指定负载的4000字节
    // Waits for 4000 bytes of the payload
    bool wait(uint8_t payload) {
        for (int i = 0; i < 1000; ++i) {
            {
                lock_guard<mutex> lck(mtx);
                if (bytes[payload] >= 4000) {
                    return true;
                }
            }
            usleep(10 * 1000);
        }
        return false;
    }

    bool has(uint8_t payload) {
        lock_guard<mutex> lck(mtx);
        return bytes.count(payload) > 0;
    }
};

// es方式只能发送一个音频，应始终为首个音频，重连后音频变化时也一样；ps方式发送全部音频
// Only one audio can be sent in es mode, it should always be the first one, even if the audios are changed after reconnecting; all
// the audios are sent in ps mode
void testSendRtp(const EventPoller::Ptr &poller) {
    ProtocolOption option;
    option.enable_mp4 = option.enable_hls = option.enable_hls_fmp4 = option.enable_ts = option.enable_fmp4 = false;
    vector<Socket::Ptr> socks;
    std::shared_ptr<OfflinePlayerProxy> proxy;
    onceToken token(nullptr, [&]() {
        poller->sync([&]() {
            proxy = nullptr;
            socks.clear();
        });
    });

    vector<Track::Ptr> tracks;
    auto play = [&](const vector<int> &audios) {
        tracks = { makeTrack(CodecH264, 256) };
        for (auto index : audios) {
            tracks.emplace_back(makeTrack(CodecG711A, index));
        }
        proxy->play("test://127.0.0.1/es.ts", tracks);
    };
    poller->sync([&]() {
        proxy = std::make_shared<OfflinePlayerProxy>(MediaTuple { DEFAULT_VHOST, "live", "es", "" }, option, 0, poller);
        play({ 257, 258 });
    });
    auto start = [&](MediaSourceEvent::SendRtpArgs::DataType type) {
        auto received = std::make_shared<RtpBytes>();
        auto sock = Socket::createSocket(poller, false);
        socks.emplace_back(sock);
        expect(sock->bindUdpSock(0, "127.0.0.1", false), "bind udp port failed");
        sock->setOnRead([received](const Buffer::Ptr &buf, struct sockaddr *, int) {
            lock_guard<mutex> lck(received->mtx);
            for (size_t i = RtpPacket::kRtpHeaderSize; i < buf->size(); ++i) {
                ++received->bytes[(uint8_t)buf->data()[i]];
            }
        });
        MediaSourceEvent::SendRtpArgs args;
        args.data_type = type;
        args.con_type = MediaSourceEvent::SendRtpArgs::kUdpActive;
        args.only_audio = true;
        args.ssrc = to_string(socks.size());
        args.dst_url = "127.0.0.1";
        args.dst_port = sock->get_local_port();
        semaphore sem;
        string err;
        poller->sync([&]() {
            MediaSource::find(DEFAULT_VHOST, "live", "es")->startSendRtp(args, [&](uint16_t, const SockException &ex) {
                err = ex ? ex.what() : "";
                sem.post();
            });
        });
        sem.wait();
        expect(err.empty(), "start sending rtp failed: " + err);
        return received;
    };
    auto es = start(MediaSourceEvent::SendRtpArgs::kRtpES);
    auto ps = start(MediaSourceEvent::SendRtpArgs::kRtpPS);

    uint64_t dts = 0;
    uint8_t mark = 0;
    // 每次每个音频的负载内容都不同，防止被之前的数据干扰
    // The payload is different for each audio and each time, to avoid being disturbed by the previous data
    auto check = [&](const string &message) {
        mark += 0x10;
        poller->sync([&]() {
            // 后面的音频先到，发送1秒
            // The later audio comes first, send 1 second
            for (int i = 0; i < 50; ++i, dts += 20) {
                for (auto pos = tracks.size() - 1; pos > 0; --pos) {
                    string data(160, (char)(mark + pos));
                    auto frame = Factory::getFrameFromPtr(CodecG711A, &data[0], data.size(), dts, dts);
                    frame->setIndex(tracks[pos]->getIndex());
                    tracks[pos]->inputFrame(frame);
                }
            }
        });
        expect(es->wait(mark + 1), "the first audio is not sent " + message);
        // udp本地收发是有序的，此时混入的其他音频也已经收到
        // Local udp packets are in order, so any other audio mixed in has been received too
        expect(!es->has(mark + 2), "the other audio is also sent " + message);
    };
    auto replay = [&](const vector<int> &audios) { poller->sync([&]() { play(audios); }); };
    check("at the beginning");
    expect(ps->wait(mark + 1) && ps->wait(mark + 2), "all the audios should be sent in ps mode");
    replay({ 258 });
    check("after the first one is removed");
    replay({ 258, 259 });
    check("after another one is added");
    replay({ 261, 262 });
    check("after the indexes are changed");
}
#endif // defined(ENABLE_RTPPROXY)

} // namespace

int main() {
    // 多个线程同时打印日志
    // Logs are printed by several threads at the same time
    Logger::Instance().setWriter(std::make_shared<AsyncLogWriter>());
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
            testPacedFrames(poller);
            for (auto ahead : { 0, 660, -660 }) {
                testStampSync(true, ahead);
                testStampSync(false, ahead);
            }
            testSystemStamp();
            testPlaybackStamp();
#if defined(ENABLE_MP4)
            testMP4Stamp();
#endif // defined(ENABLE_MP4)
            testProxy(poller);
            ret = 0;
        } catch (const exception &ex) {
            cerr << "test_player_proxy_multi_track failed: " << ex.what() << endl;
        }
    });
#if defined(ENABLE_RTPPROXY)
    try {
        testSendRtp(poller);
    } catch (const exception &ex) {
        cerr << "test_player_proxy_multi_track failed: " << ex.what() << endl;
        ret = -1;
    }
#endif // defined(ENABLE_RTPPROXY)
    if (!ret) {
        cout << "test_player_proxy_multi_track passed" << endl;
    }
    return ret;
}
