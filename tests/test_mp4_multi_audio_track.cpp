/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

// MP4点播多音轨回归用例
// 覆盖: 同一文件的多个音轨互不混淆；多个文件的track_id不同时仍能互相对应；
//       某个音轨没有数据或很晚才有数据时仍能正常点播；track数超过TS封装器上限时不影响其他track；
//       文件中未指定声道数时使用默认值。
// Regression tests for MP4 VOD with multiple audio tracks: the audio tracks of one file are not mixed up, the tracks of
// several files still match when their track_id differ, an audio track without data or with late data does not break the playback,
// exceeding the track limit of the TS muxer keeps other tracks working, and the default value is used if the channel count is not specified in the
// file.

#include <algorithm>
#include <functional>
#include <iostream>
#include <map>
#include <mutex>
#include <stdexcept>
#include <string>
#include <vector>

#include "Common/config.h"
#include "Extension/Factory.h"
#include "Record/MP4Demuxer.h"
#include "Record/MP4Muxer.h"
#include "Record/MP4Reader.h"
#include "Record/MPEG.h"
#include "Util/File.h"
#include "Util/logger.h"
#include "ext-codec/H264.h"

using namespace std;
using namespace toolkit;
using namespace mediakit;

#ifdef ENABLE_MP4

namespace {

void expect(bool cond, const string &message) {
    if (!cond) {
        throw runtime_error(message);
    }
}

constexpr int kFrameMS = 20;
constexpr char kVideo = 'v';

Track::Ptr makeTrack(char name) {
    if (name == kVideo) {
        static const string sps("\x67\x42\xC0\x1F\xDA\x01\x40\x16\xE8\x40\x00\x00\x03\x00\x40\x00\x00\x0F\x23\xC6\x0C\xA8", 22);
        static const string pps("\x68\xCE\x3C\x80", 4);
        return std::make_shared<H264Track>(sps, pps, 0, 0);
    }
    return Factory::getTrackByCodecId(CodecG711A, 8000, 1, 16);
}

Frame::Ptr makeFrame(char name, int index, uint64_t dts) {
    auto data = std::make_shared<BufferString>(name == kVideo ? string("\x00\x00\x00\x01\x65\x88\x84", 7) : string(160, name));
    auto frame = Factory::getFrameFromBuffer(name == kVideo ? CodecH264 : CodecG711A, std::move(data), dts, dts);
    frame->setIndex(index);
    return frame;
}

// 按names的顺序添加track，'v'为视频，其余为音频，音频内容全部为其名称
// Adds the tracks in the order of names, 'v' is video and the others are audio filled with their names
void makeMP4(const string &path, const string &names, int frames) {
    MP4Muxer muxer;
    muxer.openMP4(path);
    for (size_t i = 0; i < names.size(); ++i) {
        auto track = makeTrack(names[i]);
        track->setIndex((int)i);
        expect(muxer.addTrack(track), "add track failed: " + path);
    }
    for (int n = 0; n < frames; ++n) {
        for (size_t i = 0; i < names.size(); ++i) {
            muxer.inputFrame(makeFrame(names[i], (int)i, n * kFrameMS));
        }
    }
    muxer.closeMP4();
}

// 返回每个track的内容，例如"0=vv 1=aA"表示index为0的track先后收到两种内容
// Returns the content of every track, e.g. "0=v 1=aA" means the track with index 1 got two kinds of content in turn
string readAll(const string &files) {
    MultiMP4Demuxer demuxer;
    demuxer.openMP4(files);
    map<int, string> content;
    for (auto &track : demuxer.getTracks(false)) {
        content[track->getIndex()];
    }
    bool key = false, eof = false;
    int64_t last_dts = 0;
    while (!eof) {
        auto frame = demuxer.readFrame(key, eof);
        if (!frame) {
            continue;
        }
        expect((int64_t)frame->dts() + 5 * kFrameMS >= last_dts, "timestamp goes back: " + to_string(frame->dts()) + " < " + to_string(last_dts));
        last_dts = frame->dts();
        auto it = content.find(frame->getIndex());
        if (it == content.end()) {
            // 首个文件中不存在的track
            // The track does not exist in the first file
            continue;
        }
        auto name = frame->getTrackType() == TrackVideo ? kVideo : frame->data()[frame->size() - 1];
        if (it->second.empty() || it->second.back() != name) {
            it->second.push_back(name);
        }
    }
    string ret;
    for (auto &pr : content) {
        ret += to_string(pr.first) + "=" + pr.second + " ";
    }
    return ret;
}

void check(const string &files, const string &expected) {
    auto got = readAll(files);
    expect(got == expected, "expected: " + expected + ", got: " + got);
}

void testDemuxer(const string &dir) {
    makeMP4(dir + "1.mp4", "vabc", 50);
    makeMP4(dir + "2.mp4", "ABvC", 50);
    makeMP4(dir + "3.mp4", "va", 50);
    // 首个视频、首个音频的index固定为TrackVideo、TrackAudio，后续同类型的track依次加TrackMax
    // The first video and the first audio always use TrackVideo and TrackAudio, later tracks of the same type add TrackMax in turn
    check(dir + "1.mp4", "0=v 1=a 5=b 9=c ");
    check(dir + "1.mp4;" + dir + "2.mp4", "0=v 1=aA 5=bB 9=cC ");
    check(dir + "3.mp4;" + dir + "1.mp4", "0=v 1=a ");
}

// 生成mp4文件，每个track从start_ms对应的时间开始有数据，小于0代表始终没有数据；没有数据的track仅fmp4支持，晚开始的track仅普通mp4支持；
// 每gop帧为一组(视频首帧为关键帧，fmp4为一个分片)，组内按track依次写入；stamp返回第n帧的时间戳，默认每帧递增kFrameMS
// Makes a mp4 file, every track has data from start_ms, negative means no data at all; tracks without data are only supported by fmp4 and
// late tracks are only supported by normal mp4; every gop frames are a group (the first video frame is a key frame, and it is a fragment of fmp4),
// the tracks are written in turn within a group; stamp returns the timestamp of the nth frame, kFrameMS per frame by default
void makeSparseMP4(const string &path, const string &names, int frames, const vector<int> &start_ms, bool fmp4, int gop = 50, const function<int(int)> &stamp = nullptr) {
    auto file = std::make_shared<MP4FileDisk>();
    file->openFile(path.data(), "wb+");
    auto writer = file->createWriter(0, fmp4);
    vector<int> ids;
    for (auto name : names) {
        auto extra = makeTrack(name)->getExtraData();
        ids.push_back(name == kVideo ? mp4_writer_add_video(writer.get(), MOV_OBJECT_H264, 1280, 720, extra->data(), extra->size())
                                     : mp4_writer_add_audio(writer.get(), MOV_OBJECT_G711a, 1, 16, 8000, nullptr, 0));
        expect(ids.back() >= 0, "add track failed: " + path);
    }
    for (int begin = 0; begin < frames; begin += gop) {
        for (size_t i = 0; i < names.size(); ++i) {
            for (int n = begin; n < begin + gop && n < frames; ++n) {
                auto dts = n * kFrameMS;
                if (start_ms[i] < 0 || dts < start_ms[i]) {
                    continue;
                }
                dts = stamp ? stamp(n) : dts;
                auto data = names[i] == kVideo ? string("\x00\x00\x00\x03\x65\x88\x84", 7) : string(160, names[i]);
                mp4_writer_write(writer.get(), ids[i], data.data(), data.size(), dts, dts, names[i] != kVideo || n == begin ? MOV_AV_FLAG_KEYFREAME : 0);
            }
        }
    }
}

// 音频参数应与文件一致，未指定声道数时使用默认值
// The audio parameters should be the same as the file, the default value is used if the channel count is not specified
void testAudioParams(const string &dir) {
    static constexpr int kSampleRate = 24000;
    // 文件中的声道数，以及期望的声道数
    // The channel count in the file and the expected one
    for (auto &pr : vector<pair<int, int>> { { 2, 2 }, { 1, 1 }, { 0, 1 } }) {
        {
            auto file = std::make_shared<MP4FileDisk>();
            file->openFile((dir + "params.mp4").data(), "wb+");
            auto writer = file->createWriter(0, false);
            auto id = mp4_writer_add_audio(writer.get(), MOV_OBJECT_MP3, pr.first, 16 * pr.second, kSampleRate, nullptr, 0);
            string data(160, 'a');
            mp4_writer_write(writer.get(), id, data.data(), data.size(), 0, 0, MOV_AV_FLAG_KEYFREAME);
        }
        MP4Demuxer demuxer;
        demuxer.openMP4(dir + "params.mp4");
        auto tracks = demuxer.getTracks(false);
        expect(tracks.size() == 1, "there should be one track, got: " + to_string(tracks.size()));
        auto audio = dynamic_pointer_cast<AudioTrack>(tracks[0]);
        expect(audio && audio->getAudioSampleRate() == kSampleRate && audio->getAudioChannel() == pr.second && audio->getAudioSampleBit() == 16,
               "unexpected audio parameters, channel count in the file: " + to_string(pr.first));
    }
}

// 点播文件，返回track类型；startReadMP4返回时必须已经注册，否则点播时会找不到流
// Plays the file, returns the types of the tracks; it must be registered when startReadMP4 returns, otherwise the stream is not found
string play(const string &path, const string &stream, uint64_t max_frames = 250) {
    ProtocolOption option;
    option.max_track = 16;
    // 防止静音音频掩盖音轨丢失
    // Prevent the mute audio from hiding a lost audio track
    option.add_mute_audio = false;
    option.enable_mp4 = option.enable_hls = option.enable_hls_fmp4 = false;
    auto reader = std::make_shared<MP4Reader>(MediaTuple { DEFAULT_VHOST, "record", stream, "" }, path, option);
    reader->startReadMP4(100, false);
    auto src = MediaSource::find(FMP4_SCHEMA, DEFAULT_VHOST, "record", stream);
    expect(src != nullptr, stream + " should be registered");
    string types;
    for (auto &track : src->getTracks()) {
        types += track->getTrackType() == TrackVideo ? 'v' : 'a';
        // 注册时不应已经输出大量数据，否则播放器会错过文件开头；就绪前缓存的帧会被统计两次
        // Not too much data should be output when it is registered, otherwise players miss the beginning of the file;
        // the frames cached before the track is ready are counted twice
        expect(track->getFrames() <= max_frames, stream + " skips the beginning, frames: " + to_string(track->getFrames()));
    }
    reader->stopReadMP4();
    // track的顺序不固定，视频统一排在前面
    // The order of tracks is not fixed, put the video first
    std::sort(types.rbegin(), types.rend());
    return types;
}

void testSparseTrack(const string &dir) {
    // 所有音轨都有数据，按1秒分片，读取时各track最多相差1秒
    // All audios have data in 1 second fragments, the tracks are up to 1 second apart when reading
    makeSparseMP4(dir + "normal.mp4", "vab", 500, { 0, 0, 0 }, true);
    auto types = play(dir + "normal.mp4", "normal");
    expect(types == "vaa", "unexpected tracks: " + types);

    // 第二个音轨没有数据，忽略该音轨；短文件探测到结尾后仍能播放
    // The second audio has no data and is ignored; a short file can still be played after probing to its end
    for (auto frames : { 40, 500 }) {
        makeSparseMP4(dir + "empty.mp4", "vab", frames, { 0, 0, -1 }, true);
        types = play(dir + "empty.mp4", "empty" + to_string(frames));
        expect(types == "va", "unexpected tracks with an empty audio: " + types);
    }

    // 第二个音轨2秒后才有数据，应保留
    // The second audio has data after 2 seconds, it should be kept
    makeSparseMP4(dir + "late.mp4", "vab", 500, { 0, 0, 2000 }, false);
    types = play(dir + "late.mp4", "late");
    expect(types == "vaa", "unexpected tracks with a late audio: " + types);

    // 第二个音轨60秒后才有数据，忽略该音轨，不跳过文件开头
    // The second audio has data after 60 seconds, it is ignored and the beginning is not skipped
    makeSparseMP4(dir + "very_late.mp4", "vab", 4000, { 0, 0, 60 * 1000 }, false);
    types = play(dir + "very_late.mp4", "very_late");
    expect(types == "va", "unexpected tracks with a very late audio: " + types);

    // 第二个音轨4.8秒后才有数据，每2秒一组时视频会先读到5秒以后，应保留
    // The second audio has data after 4.8 seconds, the video is read beyond 5 seconds before it with 2 seconds groups, it should be kept
    makeSparseMP4(dir + "edge.mp4", "vab", 500, { 0, 0, 4800 }, false, 100);
    types = play(dir + "edge.mp4", "edge", 700);
    expect(types == "vaa", "unexpected tracks with an audio at the edge: " + types);

    // 所有时间戳跳到60秒后，其中一个音轨才有数据，忽略该音轨
    // One of the audios only has data after all timestamps jump to 60 seconds, it is ignored
    makeSparseMP4(dir + "jump.mp4", "bva", 500, { 100, 0, 0 }, false, 50, [](int n) { return n * kFrameMS + (n >= 5 ? 60 * 1000 : 0); });
    types = play(dir + "jump.mp4", "jump");
    expect(types == "va", "unexpected tracks with a timestamp jump: " + types);

    // 1秒内有大量数据，达到读取上限时还未读到最后一个音轨，不能确认其没有数据，应保留
    // There is a lot of data within 1 second, the last audio is not read yet when the limit is reached, it should be kept
    makeSparseMP4(dir + "limit.mp4", "acdefvb", 1000, vector<int>(7, 0), false, 1000, [](int n) { return n; });
    types = play(dir + "limit.mp4", "limit", 3000);
    expect(types == "vaaaaaa", "unexpected tracks when the limit is reached: " + types);

    // 达到读取上限时已读取2秒以上，第二个音轨没有数据，应忽略，否则会因一直等待其就绪而无法播放
    // More than 2 seconds are read when the limit is reached, the second audio has no data and should be ignored, otherwise it cannot be
    // played because of waiting for it to be ready
    makeSparseMP4(dir + "limit_empty.mp4", "vab", 4000, { 0, 0, -1 }, true, 100, [](int n) { return n; });
    types = play(dir + "limit_empty.mp4", "limit_empty", 3000);
    expect(types == "va", "unexpected tracks with an empty audio when the limit is reached: " + types);

    // 音轨都在8秒后才有数据，应保留
    // All audios have data after 8 seconds, they should be kept
    makeSparseMP4(dir + "late_all.mp4", "vab", 600, { 0, 8000, 8000 }, false);
    types = play(dir + "late_all.mp4", "late_all", 700);
    expect(types == "vaa", "unexpected tracks with all audios late: " + types);
}

// 探测时读取的帧应连续输出，拖动后不应再输出
// The frames read when probing should be output continuously, and should not be output after seeking
void testProbeFrames(const string &dir) {
    const int total = 100;
    makeSparseMP4(dir + "probe.mp4", "vab", total, { 0, 0, -1 }, true);
    ProtocolOption option;
    option.max_track = 16;
    option.enable_mp4 = option.enable_hls = option.enable_hls_fmp4 = false;
    for (auto seek : { false, true }) {
        string stream = seek ? "probe_seek" : "probe";
        auto reader = std::make_shared<MP4Reader>(MediaTuple { DEFAULT_VHOST, "record", stream, "" }, dir + "probe.mp4", option);
        reader->startReadMP4(10, false);
        auto src = MediaSource::find(FMP4_SCHEMA, DEFAULT_VHOST, "record", stream);
        expect(src != nullptr, stream + " should be registered");

        mutex mtx;
        vector<int> stamps;
        auto tracks = src->getTracks();
        auto video = *std::find_if(tracks.begin(), tracks.end(), [](const Track::Ptr &track) { return track->getTrackType() == TrackVideo; });
        auto delegate = video->addDelegate([&](const Frame::Ptr &frame) {
            lock_guard<mutex> lck(mtx);
            if (stamps.empty() || stamps.back() != (int)frame->dts()) {
                stamps.emplace_back((int)frame->dts());
            }
            return true;
        });
        // 注册时已输出约1秒，拖动回开头
        // About 1 second is already output when it is registered, seek back to the beginning
        expect(!seek || src->seekTo(0), "seek failed");
        auto last = (total - 1) * kFrameMS;
        for (int i = 0; i < 100; ++i) {
            usleep(100 * 1000);
            lock_guard<mutex> lck(mtx);
            if (!stamps.empty() && stamps.back() == last) {
                break;
            }
        }
        reader->stopReadMP4();
        video->delDelegate(delegate);

        lock_guard<mutex> lck(mtx);
        auto it = seek ? std::find(stamps.begin(), stamps.end(), 0) : stamps.begin();
        expect(it != stamps.end(), stream + " should output frames");
        for (auto stamp = *it; stamp <= last; stamp += kFrameMS, ++it) {
            expect(it != stamps.end() && *it == stamp, stream + " should output frame " + to_string(stamp) + ", got " + (it == stamps.end() ? "end" : to_string(*it)));
        }
    }
}

#if defined(ENABLE_HLS) || defined(ENABLE_RTPPROXY)
class TestMpegMuxer : public MpegMuxer {
public:
    TestMpegMuxer() : MpegMuxer(false) {}
    size_t bytes = 0;

protected:
    void onWrite(Buffer::Ptr buffer, uint64_t, bool) override { bytes += buffer ? buffer->size() : 0; }
};

// 依次添加names中的track(index从0开始)，返回能写入的track的index
// Adds the tracks in names in turn (the index starts from 0), returns the indexes of the tracks that can be written
string muxAll(const string &names) {
    TestMpegMuxer muxer;
    for (size_t i = 0; i < names.size(); ++i) {
        auto track = makeTrack(names[i]);
        track->setIndex((int)i);
        muxer.addTrack(track);
    }
    string ret;
    for (size_t i = 0; i < names.size(); ++i) {
        auto bytes = muxer.bytes;
        // 视频帧在时间戳变化时才输出
        // Video frames are written when the timestamp changes
        muxer.inputFrame(makeFrame(names[i], (int)i, 0));
        muxer.inputFrame(makeFrame(names[i], (int)i, kFrameMS));
        if (muxer.bytes > bytes) {
            ret += to_string(i) + " ";
        }
    }
    return ret;
}

void testMuxerLimit() {
    expect(muxAll("va") == "0 1 " && muxAll("av") == "0 1 ", "ts tracks within the limit should be muxed");
    // 超过上限时，保留视频与靠前的音频
    // The video and the leading audio tracks are kept when there are too many tracks
    auto video_first = muxAll(string(1, kVideo) + string(63, 'a'));
    expect(video_first.find("0 1 2 ") == 0 && video_first.find(" 63 ") == string::npos, "unexpected ts tracks: " + video_first);
    auto video_last = muxAll(string(63, 'a') + string(1, kVideo));
    expect(video_last.find("0 1 ") == 0 && video_last.find(" 62 ") == string::npos && end_with(video_last, " 63 "), "unexpected ts tracks: " + video_last);
}
#else
void testMuxerLimit() {}
#endif

} // namespace

int main() {
    const string work_dir = exeDir() + "test_mp4_multi_audio_track_tmp/";
    int ret = 0;
    Logger::Instance().add(std::make_shared<ConsoleChannel>());
    Logger::Instance().setWriter(std::make_shared<AsyncLogWriter>());
    File::delete_file(work_dir);
    // 防止机器繁忙时音轨因超时被忽略
    // Prevent audio tracks from being ignored for timeout when the machine is busy
    mINI::Instance()[General::kWaitAudioTrackDataMS] = 10 * 1000;
    try {
        testDemuxer(work_dir);
        testAudioParams(work_dir);
        testSparseTrack(work_dir);
        testProbeFrames(work_dir);
        testMuxerLimit();
        cout << "test_mp4_multi_audio_track passed" << endl;
    } catch (const exception &ex) {
        cerr << "test_mp4_multi_audio_track failed: " << ex.what() << endl;
        ret = -1;
    }
    File::delete_file(work_dir);
    return ret;
}

#else

int main() {
    cout << "ENABLE_MP4 is off, skipped" << endl;
    return 0;
}

#endif // ENABLE_MP4
