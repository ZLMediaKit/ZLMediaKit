/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

// fmp4切片中sample时长回归用例
// 覆盖: 帧间隔不均匀时，每个sample的时长仍应等于它到下一个sample的间隔；帧间隔均匀或仅有少量抖动时不应增加延时；视频不应等待刚开始的音频；
//       关键帧标记和末尾时间戳应与切片内容一致；track中断、flush、重置时sample既不滞留，也不丢失或重复。
// Regression tests for the sample durations in fmp4 fragments: the duration of a sample is the step to the next one even if the frames
// come at uneven intervals, the delay does not grow if the intervals are even or jitter only a little, the video does not wait for audio that has
// just started, the key frame flag and the end timestamp describe the fragment they belong to, and samples are neither stuck nor lost nor repeated
// if a track stalls, on a flush and after a reset.

#include <algorithm>
#include <cstdlib>
#include <functional>
#include <iostream>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>

#include "Common/config.h"
#include "Extension/Factory.h"
#include "Record/MP4Muxer.h"
#include "Util/File.h"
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

// 一个track的输入: 循环使用steps作为dts的增量、cts作为pts与dts之差；gop为关键帧间隔的帧数，0代表音频
// The input of a track: steps are the dts steps and cts the differences of pts and dts, both are used in turn;
// gop is the number of frames between two key frames, 0 stands for audio
struct Source {
    int64_t start;
    vector<int64_t> steps;
    int gop;
    vector<int64_t> cts;
};

struct Input {
    int track;
    int64_t dts;
    int64_t cts;
    bool key;
};

// 所有track按dts交错
// All tracks are interleaved by dts
vector<Input> makeInputs(const vector<Source> &sources, int64_t end) {
    vector<Input> ret;
    for (size_t i = 0; i < sources.size(); ++i) {
        auto &src = sources[i];
        size_t n = 0;
        for (auto dts = src.start; dts < end; dts += src.steps[n++ % src.steps.size()]) {
            ret.emplace_back(Input { (int)i, dts, src.cts.empty() ? 0 : src.cts[n % src.cts.size()], src.gop && n % src.gop == 0 });
        }
    }
    stable_sort(ret.begin(), ret.end(), [](const Input &a, const Input &b) { return a.dts < b.dts; });
    return ret;
}

Track::Ptr makeTrack(CodecId codec) {
    static const string sps("\x67\x42\xC0\x1F\xDA\x01\x40\x16\xE8\x40\x00\x00\x03\x00\x40\x00\x00\x0F\x23\xC6\x0C\xA8", 22);
    static const string pps("\x68\xCE\x3C\x80", 4);
    switch (codec) {
        case CodecH264: return std::make_shared<H264Track>(sps, pps, 0, 0);
        case CodecVP8: return std::make_shared<VideoTrackImp>(codec, 640, 480, 25);
        default: return Factory::getTrackByCodecId(codec, 8000, 1, 16);
    }
}

// 帧内容以输入的dts结尾，用于与输出的sample对应
// The content of a frame ends with its input dts, which identifies the sample in the output
Frame::Ptr makeFrame(CodecId codec, const Input &in) {
    string data;
    switch (codec) {
        case CodecH264: data = string("\x00\x00\x00\x01", 4) + (in.key ? "\x65\x88\x84" : "\x41\x9A\x02"); break;
        case CodecVP8: data = in.key ? string("\x00\x00\x00\x9D\x01\x2A\x80\x02\xE0\x01", 10) : string("\x01"); break;
        default: break;
    }
    auto frame = Factory::getFrameFromBuffer(codec, std::make_shared<BufferString>(data + "#" + to_string(in.dts)), in.dts, in.dts + in.cts);
    frame->setIndex(in.track);
    return frame;
}

struct Sample {
    int track;
    int64_t dts;
    int64_t duration;
    int64_t cts;
    int64_t input_dts;
    bool key;
};

int64_t load(const string &data, size_t pos, int bytes) {
    int64_t ret = 0;
    while (bytes--) {
        ret = ret << 8 | (uint8_t)data.at(pos++);
    }
    return ret;
}

void forEachBox(const string &data, size_t pos, size_t end, const function<void(const string &type, size_t pos, size_t end)> &cb) {
    while (pos < end) {
        auto size = load(data, pos, 4);
        expect(size >= 8 && pos + size <= end, "bad box size");
        cb(data.substr(pos + 4, 4), pos + 8, pos + size);
        pos += size;
    }
}

// 解析每个moof中的sample，track从0开始
// Parse the samples of each moof, the tracks start from 0
vector<vector<Sample>> parseFragments(const string &data) {
    vector<vector<Sample>> ret;
    forEachBox(data, 0, data.size(), [&](const string &type, size_t moof, size_t moof_end) {
        if (type != "moof") {
            return;
        }
        ret.emplace_back();
        forEachBox(data, moof, moof_end, [&](const string &type, size_t traf, size_t traf_end) {
            if (type != "traf") {
                return;
            }
            int64_t track = 0, dts = 0, default_duration = 0, default_size = 0, default_flags = 0;
            forEachBox(data, traf, traf_end, [&](const string &type, size_t pos, size_t) {
                auto next = [&](int bytes) {
                    pos += bytes;
                    return load(data, pos - bytes, bytes);
                };
                auto version = next(1), flags = next(3);
                if (type == "tfhd") {
                    track = next(4) - 1;
                    next((flags & 0x01 ? 8 : 0) + (flags & 0x02 ? 4 : 0));
                    default_duration = flags & 0x08 ? next(4) : 0;
                    default_size = flags & 0x10 ? next(4) : 0;
                    default_flags = flags & 0x20 ? next(4) : 0;
                } else if (type == "tfdt") {
                    dts = next(version ? 8 : 4);
                } else if (type == "trun") {
                    auto count = next(4);
                    auto offset = moof - 8 + next(4);
                    auto first_flags = flags & 0x04 ? next(4) : default_flags;
                    for (bool first = true; count--; first = false) {
                        auto duration = flags & 0x100 ? next(4) : default_duration;
                        auto size = flags & 0x200 ? next(4) : default_size;
                        auto sample_flags = flags & 0x400 ? next(4) : (first ? first_flags : default_flags);
                        auto cts = flags & 0x800 ? next(4) : 0;
                        auto content = data.substr(offset, size);
                        auto input_dts = stoll(content.substr(content.rfind('#') + 1));
                        // sample_is_non_sync_sample
                        ret.back().emplace_back(Sample { (int)track, dts, duration, cts, input_dts, !(sample_flags & 0x10000) });
                        dts += duration;
                        offset += size;
                    }
                }
            });
        });
    });
    return ret;
}

struct Fragment {
    vector<Sample> samples;
    int64_t stamp;
    bool key;
    // 输出切片时已输入的最大dts
    // The highest dts that has been put in when the fragment comes out
    int64_t now;
};

struct TestMuxer : public MP4MuxerMemory {
    vector<Fragment> fragments;
    int64_t now = 0;

    void onSegmentData(string data, uint64_t stamp, bool key) override {
        auto parsed = parseFragments(data);
        expect(parsed.size() == 1, "not exactly one fragment is output");
        fragments.emplace_back(Fragment { std::move(parsed[0]), (int64_t)stamp, key, now });
    }

    void start(const vector<CodecId> &codecs) {
        now = 0;
        for (size_t i = 0; i < codecs.size(); ++i) {
            auto track = makeTrack(codecs[i]);
            track->setIndex((int)i);
            expect(addTrack(track), "add track failed");
        }
        addTrackCompleted();
        expect(!getInitSegment().empty(), "no init segment");
    }

    void input(const vector<CodecId> &codecs, const vector<Input> &inputs) {
        for (auto &in : inputs) {
            now = (std::max)(now, in.dts);
            inputFrame(makeFrame(codecs[in.track], in));
        }
    }
};

// 从steady_from开始检查延时: 输入其后第video_lag个视频帧时，视频帧应已输出；音频的延时不超过audio_delay毫秒
// The delay is checked from steady_from on: a video frame has to be output when the video_lag-th frame after it is put in,
// audio is not delayed by more than audio_delay ms
struct Delay {
    int64_t steady_from;
    int video_lag;
    int64_t audio_delay;
};

using Range = pair<int64_t, int64_t>;

// 检查输出与输入是否一致，dts在inexact范围内的sample无法得知准确的时长和末尾时间戳
// Check the output against the input, the exact durations and ends of the samples with a dts in the range of inexact cannot be known
void check(const vector<CodecId> &codecs, const vector<Input> &inputs, const vector<Fragment> &fragments, const Delay &delay, const Range &inexact = Range()) {
    map<int, vector<Input>> in;
    map<int, vector<Sample>> out;
    for (auto &input : inputs) {
        in[input.track].emplace_back(input);
    }
    bool have_video = getTrackType(codecs[0]) == TrackVideo;
    auto exact = [&](int64_t dts) { return dts < inexact.first || dts >= inexact.second; };

    for (auto &fragment : fragments) {
        int pictures = 0;
        for (auto &sample : fragment.samples) {
            auto &sent = in[sample.track];
            auto &got = out[sample.track];
            auto pos = got.size();
            bool video = have_video && !sample.track;
            auto name = to_string(sample.track) + "/" + to_string(sample.input_dts) + ": ";
            expect(pos < sent.size() && sample.input_dts == sent[pos].dts, name + "lost or repeated");
            if (pos && exact(got.back().input_dts)) {
                // 间隔相差不超过1/4时，为了降低延时，时长可以不准确；毫秒取整有1毫秒误差
                // The duration may be off by 1/4 if this lowers the delay, and rounding to milliseconds makes a difference of 1
                auto duration = got.back().duration, step = sample.dts - got.back().dts;
                expect(step >= 0 && std::abs(step - duration) <= std::max<int64_t>(1, duration / 4) && step <= 2 * duration,
                       name + "the duration of the previous sample is " + to_string(duration) + ", the step is " + to_string(step));
            }
            expect(sample.cts == sent[pos].cts, name + "wrong composition time");
            expect(sample.key == (!video || sent[pos].key), name + "wrong sync flag");
            auto deadline = sample.input_dts + delay.audio_delay;
            if (video) {
                // 每个切片最多一个画面，这样延时最低，关键帧也总是在切片的开头；
                // 而且HLS以首个切片的末尾作为首个文件的开头，如果该切片有多个画面，首个文件可能多出一个GOP
                // There is not more than one picture in a fragment, this gives the lowest delay and puts every key frame at the beginning of a fragment;
                // besides, HLS takes the end of the first fragment for the beginning of the first file, which may get one more GOP if there are
                // several pictures in this fragment
                expect(++pictures == 1, name + "more than one picture in a fragment");
                deadline = pos + delay.video_lag < sent.size() ? sent[pos + delay.video_lag].dts : inputs.back().dts;
            }
            expect(sample.input_dts < delay.steady_from || fragment.now <= deadline, name + "output too late, at " + to_string(fragment.now));
            got.emplace_back(sample);
        }
    }
    for (auto &pr : in) {
        expect(out[pr.first].size() == pr.second.size(), "the tail of track " + to_string(pr.first) + " is lost");
    }

    // 首个track是视频，没有视频时是音频，切片的关键帧标记和末尾时间戳以它为准
    // The first track is the video, or the audio if there is no video, the key frame flag and the end timestamp of a fragment are those of this track
    auto &sent = in[0];
    size_t pos = 0;
    for (auto &fragment : fragments) {
        auto name = "fragment that ends at " + to_string(fragment.stamp) + ": ";
        bool key = !have_video;
        for (auto &sample : fragment.samples) {
            if (!sample.track) {
                key = !have_video || sent[pos].key;
                ++pos;
            }
        }
        expect(fragment.key == key, name + "wrong key frame flag");
        // HLS会丢弃首个关键帧切片之前的数据
        // HLS drops the data in front of the first fragment with the key frame flag
        expect(fragment.key || &fragment != &fragments.front(), name + "the first fragment has no key frame flag");
        // 切片到下一个sample为止，尚未输入下一个sample时以最后一个sample的dts为准
        // The fragment ends at the next sample, or it is the dts of its last one if the next one has not been put in yet
        auto last = sent.at(pos - 1).dts;
        auto end = pos < sent.size() && sent[pos].dts <= fragment.now ? sent[pos].dts : last;
        expect(fragment.stamp == end || (fragment.stamp == last && !exact(last)), name + "it should end at " + to_string(end));
    }
}

// 时长不准确时，视频的间隔也不能超过时长的2倍，否则MSE播放器认为时间戳不连续
// If the durations are not exact, the steps of the video still must not be more than twice as large, otherwise an MSE player takes them for a discontinuity
void checkNoGap(const vector<Fragment> &fragments) {
    const Sample *last = nullptr;
    for (auto &fragment : fragments) {
        for (auto &sample : fragment.samples) {
            if (sample.track == 0) {
                expect(!last || sample.dts - last->dts <= 2 * last->duration, "discontinuity at " + to_string(sample.input_dts));
                last = &sample;
            }
        }
    }
}

vector<Fragment> testStream(const vector<CodecId> &codecs, const vector<Input> &inputs, const Delay &delay, const Range &inexact = Range()) {
    TestMuxer muxer;
    // 流进行到一半时重置，残留未输出的sample不应影响之后的流
    // Reset in the middle of the stream, the samples that are left behind must not affect the stream after it
    muxer.start(codecs);
    muxer.input(codecs, { inputs.begin(), inputs.begin() + inputs.size() / 2 });
    muxer.resetTracks();
    muxer.fragments.clear();
    muxer.start(codecs);
    muxer.input(codecs, inputs);
    muxer.flush();
    check(codecs, inputs, muxer.fragments, delay, inexact);
    return std::move(muxer.fragments);
}

const vector<int64_t> kUneven { 60, 20 };
const vector<int64_t> kAudioSteps { 23, 23, 24 };
const Source kUnevenVideo { 1000, kUneven, 25, {} };
const Source kEvenVideo { 1000, { 40 }, 25, {} };
const Source kAudio { 1000, kAudioSteps, 0, {} };
// 每3个音频帧的时间戳相同，例如同一个rtp包中的aac
// Every 3 audio frames have the same timestamp, for example aac frames in one rtp packet
const Source kGroupedAudio { 1000, { 0, 0, 120 }, 0, {} };
const vector<CodecId> kVideoAudio { CodecH264, CodecG711A };

// 视频在1480之后中断，4000才恢复，期间音频仍应及时输出，恢复后时长仍应准确；中断时尚在等待的1460除外
// The video stalls after 1480 until 4000. In between the audio still has to come out in time, and the durations have to be exact when the video
// goes on, except for 1460 which is still waiting when the video stalls
void testStall(const Source &video, const Source &audio, const Range &inexact) {
    auto step = *max_element(audio.steps.begin(), audio.steps.end());
    auto inputs = makeInputs({ video, audio }, 5000);
    auto stalled = [](const Input &in) { return in.track == 0 && in.dts > 1480 && in.dts < 4000; };
    inputs.erase(remove_if(inputs.begin(), inputs.end(), stalled), inputs.end());
    for (auto &fragment : testStream(kVideoAudio, inputs, { 4000, 2, step + 80 }, inexact)) {
        for (auto &sample : fragment.samples) {
            expect(sample.track == 0 || fragment.now - sample.input_dts <= 600 + step, "audio is stuck at " + to_string(sample.input_dts));
        }
    }
}

// 长时间停顿后视频只来了几张又中断，此时的帧间隔就是停顿的时长，音频最多等待两个间隔，它自己的时间戳回退时也一样
// The video goes on after a long pause and stalls again after a few pictures. The frame interval is the length of the pause then, the audio waits for two
// of them at most, also if its own timestamps go back
void testStallAfterPause() {
    vector<int64_t> steps(12, 40);
    steps.emplace_back(1000);
    for (int count : { 1, 2, 3 }) {
        for (int64_t resume : { 102664, 1000 }) {
            auto inputs = makeInputs({ { 101000, steps, 100, {} }, { 101000, { 128 }, 0, {} } }, 102441 + count * 40);
            for (int i = 0; i < 150; ++i) {
                inputs.emplace_back(Input { 1, resume + i * 128, 0, false });
            }
            TestMuxer muxer;
            muxer.start(kVideoAudio);
            muxer.input(kVideoAudio, inputs);
            for (auto &fragment : muxer.fragments) {
                expect(fragment.samples.size() <= 2000 / 128 + 3, "too many samples in a fragment: " + to_string(fragment.samples.size()));
            }
        }
    }
}

// 音频时间戳不再增长，或者从未增长时，音频也不能一直累积；video为true时视频仍正常
// Audio does not pile up without a limit if its timestamps do not advance any more, or never did; the video goes on if video is true
void testFrozenTimestamp(int64_t start, bool video) {
    auto inputs = makeInputs({ kUnevenVideo, kAudio }, start);
    for (int i = 0; i < 1000; ++i) {
        if (video && i % 4 == 0) {
            inputs.emplace_back(Input { 0, start + i / 4 * 40, 0, i % 100 == 0 });
        }
        inputs.emplace_back(Input { 1, start, 0, false });
    }
    TestMuxer muxer;
    muxer.start(kVideoAudio);
    muxer.input(kVideoAudio, inputs);
    size_t samples = 0;
    for (auto &fragment : muxer.fragments) {
        samples += fragment.samples.size();
        expect(fragment.samples.size() <= 102, "too many samples in a fragment: " + to_string(fragment.samples.size()));
    }
    expect(inputs.size() - samples <= 102, "too many samples are held back: " + to_string(inputs.size() - samples));
    muxer.flush();
    check(kVideoAudio, inputs, muxer.fragments, { start + 20000, 2, 80 }, { start - 40, start + 1 });
}

// 多个音频帧的时间戳相同时，不能声明时长为0，否则MSE播放器会认为下一个sample的时间戳不连续
// If several audio frames have the same timestamp, the declared duration must not be 0, otherwise an MSE player takes the next sample for a discontinuity
void testRepeatedTimestamp() {
    testStream({ CodecG711A }, makeInputs({ kGroupedAudio }, 5000), { 1000, 0, 120 }, { 1000, 5000 });
    for (auto &video : { kUnevenVideo, kEvenVideo }) {
        map<int, Sample> last;
        for (auto &fragment : testStream(kVideoAudio, makeInputs({ video, kGroupedAudio }, 5000), { 1000, 2, 120 + 80 }, { 1000, 5000 })) {
            for (auto &sample : fragment.samples) {
                auto it = last.find(sample.track);
                expect(it == last.end() || sample.dts - it->second.dts <= 2 * it->second.duration, "discontinuity at " + to_string(sample.input_dts));
                last[sample.track] = sample;
            }
        }
    }
}

// 流刚开始就结束时，尚不知道时长的sample也不能丢失
// If a stream ends right after it has started, the samples with unknown durations are not lost either
void testShortStream() {
    for (int64_t end = 1001; end < 1130; end += 8) {
        testStream(kVideoAudio, makeInputs({ kUnevenVideo, kAudio }, end), { end, 2, 80 }, { 1000, end });
        testStream({ CodecG711A }, makeInputs({ kAudio }, end), { end, 0, 24 }, { 1000, end });
    }
}

// 在流的中途flush不影响后续数据；没有数据时flush不应崩溃
// A flush in the middle of a stream does no harm to the following data; it should not crash if there is no data
void testFlush() {
    auto inputs = makeInputs({ kEvenVideo, kAudio }, 3000);
    auto half = inputs.begin() + inputs.size() / 2;
    TestMuxer muxer;
    muxer.flush();
    muxer.start(kVideoAudio);
    muxer.input(kVideoAudio, { inputs.begin(), half });
    muxer.flush();
    muxer.flush();
    muxer.input(kVideoAudio, { half, inputs.end() });
    muxer.flush();
    check(kVideoAudio, inputs, muxer.fragments, { 1100, 1, 24 }, { 1960, 1961 });
    muxer.resetTracks();
    muxer.flush();
}

// 回调抛出异常后flush，画面会再次输出，此时下一个画面未知，切片以该画面为末尾
// After an exception in the callback, flush outputs the picture once more, the next one is unknown then and the fragment ends at this picture
void testException() {
    struct ThrowingMuxer : public TestMuxer {
        void onSegmentData(string data, uint64_t stamp, bool key) override {
            TestMuxer::onSegmentData(std::move(data), stamp, key);
            expect(fragments.size() != 1, "");
        }
    } muxer;
    muxer.start({ CodecH264 });
    bool thrown = false;
    try {
        muxer.input({ CodecH264 }, makeInputs({ kEvenVideo }, 1200));
    } catch (const std::exception &) {
        thrown = true;
    }
    expect(thrown, "the exception is not passed on");
    muxer.flush();
    auto &last = muxer.fragments.back();
    expect(last.stamp == last.samples.back().input_dts, "the last fragment ends at " + to_string(last.stamp));
}

// 重置时尚未输出的关键帧，不应影响之后的流：第二个视频帧迟迟不来时，音频先单独输出，此时还没有视频
// A key frame that is still pending on a reset must not affect the stream after it: if the second video frame does not come in for a long time, the audio
// comes out alone, and there is no video yet
void testReset() {
    TestMuxer muxer;
    muxer.start(kVideoAudio);
    muxer.input(kVideoAudio, makeInputs({ { 1000, { 40 }, 25, {} } }, 1050));
    muxer.resetTracks();
    expect(muxer.fragments.empty(), "the key frame is not pending");
    muxer.start(kVideoAudio);
    muxer.input(kVideoAudio, makeInputs({ { 1000, { 5000 }, 25, {} }, kAudio }, 5000));
    expect(!muxer.fragments.empty(), "audio is stuck");
    expect(!muxer.fragments[0].key && !muxer.fragments[0].stamp, "the state is not reset");
}

// 视频的时间戳回退后又中断，此时输出的切片以其中的画面为末尾，不应提前回退
// The video timestamps go back and then the video stalls, the fragment that comes out in the meantime ends at its picture and does not go back yet
void testTimestampsGoBack() {
    auto inputs = makeInputs({ kEvenVideo, kAudio }, 1500);
    inputs.emplace_back(Input { 0, 500, 0, false });
    for (int64_t dts = 1506; dts < 2300; dts += 23) {
        inputs.emplace_back(Input { 1, dts, 0, false });
    }
    TestMuxer muxer;
    muxer.start(kVideoAudio);
    muxer.input(kVideoAudio, inputs);
    auto stamp = muxer.fragments.back().stamp;
    expect(stamp == 1480, "the last fragment should end at 1480, not at " + to_string(stamp));
}

// 录制fmp4文件时，超过200帧没有关键帧也会切割
// An fmp4 file is also cut if there is no key frame for more than 200 frames
void testFile() {
    mINI::Instance()[Record::kEnableFmp4] = 1;
    auto inputs = makeInputs({ { 1000, kUneven, 450, {} } }, 19000);
    auto path = exeDir() + "test_fmp4_sample_duration.mp4";
    MP4Muxer muxer;
    muxer.openMP4(path);
    muxer.addTrack(makeTrack(CodecH264));
    for (auto &in : inputs) {
        muxer.inputFrame(makeFrame(CodecH264, in));
    }
    muxer.flush();
    muxer.closeMP4();
    auto fragments = parseFragments(File::loadFile(path));
    File::delete_file(path);
    expect(fragments.size() <= inputs.size() / 200 + 1, "too many fragments in the file: " + to_string(fragments.size()));
    vector<Sample> samples;
    for (auto &fragment : fragments) {
        expect(fragment.size() <= 201, "too many samples in a fragment of the file: " + to_string(fragment.size()));
        samples.insert(samples.end(), fragment.begin(), fragment.end());
    }
    expect(samples.size() == inputs.size(), "samples are lost in the file");
    for (size_t i = 1; i < samples.size(); ++i) {
        expect(samples[i - 1].dts + samples[i - 1].duration == samples[i].dts, "wrong duration in the file at " + to_string(samples[i - 1].input_dts));
    }
}

} // namespace
#endif // ENABLE_MP4

int main() {
    int ret = 0;
#ifdef ENABLE_MP4
    auto run = [&](const string &name, const function<void()> &test) {
        try {
            test();
        } catch (const std::exception &ex) {
            cerr << "test_fmp4_sample_duration failed, " << name << ": " << ex.what() << endl;
            ret = 1;
        }
    };
    const vector<CodecId> video { CodecH264 };
    const Source even30 { 1000, { 33, 33, 34 }, 30, {} };

    run("uneven video", [&]() { testStream(video, makeInputs({ kUnevenVideo }, 5000), { 1000, 2, 0 }); });
    run("large jitter", [&]() { testStream(video, makeInputs({ { 1000, { 30, 50 }, 25, {} } }, 5000), { 1000, 2, 0 }); });
    run("uneven video with audio", [&]() { testStream(kVideoAudio, makeInputs({ kUnevenVideo, kAudio }, 5000), { 1000, 2, 80 }); });
    run("B-frames", [&]() { testStream(kVideoAudio, makeInputs({ { 1000, kUneven, 24, { 80, 160, 0, 40 } }, kAudio }, 5000), { 1000, 2, 80 }); });
    run("equal timestamps", [&]() {
        for (auto codec : { CodecH264, CodecVP8 }) {
            testStream({ codec, CodecG711A }, makeInputs({ { 1000, { 40, 0, 1, 79 }, 25, {} }, kAudio }, 5000), { 1000, 2, 120 });
        }
    });
    // 原始dts为0时Stamp认为尚未设置，所以前两个sample的dts相同
    // Stamp takes an original dts of 0 for not set, so the first two samples have the same dts
    run("timestamps from 0", [&]() { testStream(kVideoAudio, makeInputs({ { 0, kUneven, 25, {} }, { 0, kAudioSteps, 0, {} } }, 5000), { 0, 2, 80 }); });
    run("more than 200 frames without a key frame", [&]() {
        testStream(kVideoAudio, makeInputs({ { 1000, kUneven, 500, {} }, kAudio }, 24000), { 1000, 2, 80 });
    });
    // 音频帧比视频帧长时(例如默认添加的静音音频)，视频也不等待音频
    // The video does not wait for the audio if the audio frames are longer than the video frames, as those of the silent audio added by default
    run("long audio frames", [&]() {
        for (int64_t start : { 0, 1000 }) {
            for (auto &steps : { kUneven, vector<int64_t> { 40 } }) {
                testStream(kVideoAudio, makeInputs({ { start, steps, 25, {} }, { start, { 128 }, 0, {} } }, 5000), { start, 2, 2 * 128 + 80 });
            }
        }
    });
    // 第二个音轨在不同的时刻开始；Stamp在其第二个sample与其他track同步，导致该sample的时长不准确
    // The second audio track starts at different times; Stamp synchronizes it with the others at its second sample, whose duration is not exact therefore
    run("late second audio track", [&]() {
        for (auto &src : { kUnevenVideo, kEvenVideo }) {
            for (int64_t start : { 1711, 2011, 2031 }) {
                testStream({ CodecH264, CodecG711A, CodecG711A }, makeInputs({ src, kAudio, { start, { 30 }, 0, {} } }, 5000), { 1000, 2, 30 + 80 },
                           { start + 30, start + 31 });
            }
        }
    });
    // vp8输出时还不知道下一帧的dts，停顿之后末尾时间戳也不能回退
    // The dts of the next frame is unknown when vp8 comes out, the end timestamps must not go back after a pause either
    run("next timestamp unknown", [&]() { testStream({ CodecVP8, CodecG711A }, makeInputs({ kUnevenVideo, kAudio }, 5000), { 1000, 1, 60 }); });
    run("next timestamp unknown, with pauses", [&]() {
        for (int64_t pause : { 400, 1000 }) {
            const Source src { 1000, { 40, 40, 40, 40, 40, pause }, 24, {} };
            testStream({ CodecVP8, CodecG711A }, makeInputs({ src, kAudio }, 9000), { 1000, 1, 600 + 24 }, { 1000, 9000 });
        }
    });
    run("audio only", [&]() { testStream({ CodecG711A }, makeInputs({ kAudio }, 5000), { 1000, 0, 24 }); });
    // 帧率恒定或仅有少量抖动时，输入下一帧时即可输出，不增加延时
    // At a constant frame rate, or if it jitters only a little, a frame is output as soon as the next one is put in, so there is no additional delay
    run("25 fps", [&]() { testStream(video, makeInputs({ kEvenVideo }, 5000), { 1040, 1, 0 }); });
    run("25 fps with small jitter", [&]() {
        testStream(kVideoAudio, makeInputs({ { 1000, { 38, 42, 45, 35 }, 25, {} }, kAudio }, 5000), { 1080, 1, 24 });
    });
    run("25 fps with audio", [&]() { testStream(kVideoAudio, makeInputs({ kEvenVideo, kAudio }, 5000), { 1080, 1, 24 }); });
    run("30 fps", [&]() { testStream(video, makeInputs({ even30 }, 5000), { 1033, 1, 0 }); });
    run("30 fps with audio", [&]() { testStream(kVideoAudio, makeInputs({ even30, kAudio }, 5000), { 1080, 1, 24 }); });
    run("3.5 fps with audio", [&]() { testStream(kVideoAudio, makeInputs({ { 1000, { 285, 286, 286 }, 7, {} }, kAudio }, 9000), { 1571, 1, 24 }); });
    // 帧间隔超过300毫秒时，Stamp认为时间戳跳变，视频时长不准确，音频也就不必等待视频；
    // 服务器中的时间戳在此之前已经修正过一次，音频仍可能等待，但不超过两个帧间隔左右
    // Stamp takes a frame interval of more than 300 ms for a timestamp jump, so the video durations are not exact and the audio does not wait for them;
    // in the server the timestamps have been revised once before, there the audio may still wait, but not for much more than two frame intervals
    run("2 fps with audio", [&]() {
        for (auto codec : { CodecH264, CodecVP8 }) {
            testStream({ codec, CodecG711A }, makeInputs({ { 1000, { 500 }, 4, {} }, kAudio }, 9000), { 2500, 2, 24 }, { 1000, 9000 });
        }
    });
    run("1 fps with audio", [&]() {
        for (auto codec : { CodecH264, CodecVP8 }) {
            checkNoGap(testStream({ codec, CodecG711A }, makeInputs({ { 1000, { 1000 }, 2, {} }, kAudio }, 19000), { 4000, 2, 24 }, { 1000, 19000 }));
        }
    });
    // 每次中断400毫秒后，Stamp稍后才将视频与音频重新同步，导致时间戳跳跃
    // After every pause of 400 ms Stamp synchronizes the video with the audio again some time later, which makes the timestamps jump
    run("10 fps with pauses", [&]() {
        testStream(kVideoAudio, makeInputs({ { 1000, { 100, 100, 100, 100, 100, 100, 100, 400 }, 20, {} }, kAudio }, 20000), { 1200, 2, 130 });
    });
    // 首个关键帧与其后一帧的间隔超过600毫秒(例如从gop中间开始拉流)，此时还不知道关键帧的时长，音频不能先触发切割
    // The first key frame is more than 600 ms ahead of the next picture (for example if a pull starts in the middle of a gop),
    // its duration is not known yet, so the audio must not cut the fragment
    run("gap after the first key frame", [&]() {
        for (auto &video : { kUnevenVideo, kEvenVideo }) {
            for (int64_t gap : { 400, 860, 2000 }) {
                auto src = video;
                src.start += gap;
                src.gop = 1000;
                auto inputs = makeInputs({ src, kAudio }, 1000 + gap + 3000);
                for (auto &in : inputs) { in.key = false; }
                inputs.insert(inputs.begin(), Input { 0, 1000, 0, true });
                testStream(kVideoAudio, inputs, { 1000 + gap + 100, 2, 80 });
                // 未曾重置过的封装器也一样
                // A muxer that has never been reset behaves the same way
                TestMuxer muxer;
                muxer.start(kVideoAudio);
                muxer.input(kVideoAudio, inputs);
                muxer.flush();
                check(kVideoAudio, inputs, muxer.fragments, { 1000 + gap + 100, 2, 80 });
            }
        }
    });
    // 低帧率的流经过上一级同步后，视频的时间戳比音频晚一个间隔，而且前两个画面几乎相同；每隔一个画面晚到100毫秒
    // After the timestamps have been revised once in the server, the video of a stream with a low frame rate is one interval behind the audio,
    // and its first two pictures have nearly the same timestamp; every second picture comes 100 ms late
    run("low frame rate behind another stamp", [&]() {
        for (int64_t interval : { 500, 667, 1000 }) {
            vector<Input> inputs;
            int64_t audio = 0;
            for (int i = 0; i < 20; ++i) {
                inputs.emplace_back(Input { 0, i < 2 ? i : (i - 1) * interval, 0, i == 0 });
                for (; audio < (i + 1) * interval + i % 2 * 100; audio += 23) {
                    inputs.emplace_back(Input { 1, audio, 0, false });
                }
            }
            checkNoGap(testStream(kVideoAudio, inputs, { INT64_MAX, 2, 0 }, { 0, INT64_MAX }));
        }
    });
    run("low frame rate with alternating steps", [&]() {
        for (auto &steps : { vector<int64_t> { 1, 999, 1000 }, vector<int64_t> { 1, 1999 } }) {
            testStream(kVideoAudio, makeInputs({ { 0, steps, 100, {} }, { 0, kAudioSteps, 0, {} } }, 18000), { 0, 2, 4100 });
        }
    });
    run("stalled video, uneven", []() { testStall(kUnevenVideo, kAudio, { 1460, 1461 }); });
    run("stalled video, even", []() { testStall(kEvenVideo, kAudio, Range()); });
    run("stalled video, repeated timestamps", []() { testStall(kUnevenVideo, kGroupedAudio, { 1000, 5000 }); });
    run("stalled video after a pause", testStallAfterPause);
    run("frozen timestamps", []() { testFrozenTimestamp(1500, false); });
    run("frozen audio timestamps", []() { testFrozenTimestamp(1500, true); });
    run("frozen audio timestamps from the beginning", []() { testFrozenTimestamp(1000, true); });
    run("repeated timestamps", testRepeatedTimestamp);
    run("short stream", testShortStream);
    run("flush", testFlush);
    run("exception", testException);
    run("reset", testReset);
    run("timestamps go back", testTimestampsGoBack);
    run("file", testFile);
#endif // ENABLE_MP4
    if (!ret) {
        cout << "test_fmp4_sample_duration passed" << endl;
    }
    return ret;
}
