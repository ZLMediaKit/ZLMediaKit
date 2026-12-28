/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#if defined(ENABLE_MP4)

#include <cstdlib>
#include <limits>

#include "MP4Muxer.h"
#include "Common/config.h"

using namespace std;
using namespace toolkit;

namespace mediakit {

static constexpr int kMaxMovVideoDimension = (std::numeric_limits<int>::max)() >> 16;

// DeltaStamp认为超过300毫秒的增量是时间戳跳变，即它认为连续的流的帧间隔不超过该值
// DeltaStamp takes a step of more than 300 ms for a timestamp jump, so this is the longest frame interval that it regards as continuous
static constexpr int64_t kMaxFrameIntervalMS = 300;
// fmp4切片中的音频最多等待视频多少个sample，用于时间戳停滞或者还不知道帧间隔时，防止延时和内存上涨。
// 100个aac帧在8kHz时约13秒，短于http.keepAliveSecond的默认值15秒，播放器不会因此被断开
// How many samples of the audio in an fmp4 fragment wait for the video at most, so that neither the delay nor the memory grows if the timestamps do
// not advance or the frame interval is not known yet. 100 aac frames are about 13 seconds at 8 kHz, which is less than the default of
// http.keepAliveSecond (15), so that the players are not disconnected in the meantime
static constexpr size_t kMaxSegmentWaitSamples = 100;

static bool isMovVideoDimensionSafe(int width, int height) {
    // libmov 将有符号 int 类型的视频宽高左移 16 位写入 16.16 定点数字段，超出此范围会触发未定义行为。
    // libmov shifts signed int video dimensions left by 16 for a 16.16 fixed-point field; values outside this range cause undefined behavior.
    return width >= 0 && height >= 0 &&
           width <= kMaxMovVideoDimension && height <= kMaxMovVideoDimension;
}

MP4Muxer::~MP4Muxer() {
    try {
        closeMP4();
    } catch (std::exception &e) {
        WarnL << e.what();
    }
}

void MP4Muxer::openMP4(const string &file) {
    closeMP4();
    _file_name = file;
    _mp4_file = std::make_shared<MP4FileDisk>();
    _mp4_file->openFile(_file_name.data(), "wb+");
}

MP4FileIO::Writer MP4Muxer::createWriter() {
    GET_CONFIG(bool, mp4FastStart, Record::kFastStart);
    GET_CONFIG(bool, recordEnableFmp4, Record::kEnableFmp4);
    return _mp4_file->createWriter(mp4FastStart ? MOV_FLAG_FASTSTART : 0, recordEnableFmp4);
}

void MP4Muxer::closeMP4() {
    MP4MuxerInterface::resetTracks();
    _mp4_file = nullptr;
}

void MP4Muxer::resetTracks() {
    MP4MuxerInterface::resetTracks();
    openMP4(_file_name);
}

/////////////////////////////////////////// MP4MuxerInterface /////////////////////////////////////////////

void MP4MuxerInterface::saveSegment() {
    mp4_writer_save_segment(_mov_writter.get());
}

void MP4MuxerInterface::initSegment() {
    mp4_writer_init_segment(_mov_writter.get());
}

bool MP4MuxerInterface::haveVideo() const {
    return _have_video;
}

uint64_t MP4MuxerInterface::getDuration() const {
    uint64_t ret = 0;
    for (auto &pr : _tracks) {
        if (pr.second.stamp.getRelativeStamp() > (int64_t)ret) {
            ret = pr.second.stamp.getRelativeStamp();
        }
    }
    return ret;
}

void MP4MuxerInterface::resetTracks() {
    _started = false;
    _have_video = false;
    _mov_writter = nullptr;
    _tracks.clear();
    _stamp_sync = StampSync();
}

void MP4MuxerInterface::flush() {
    for (auto &pr : _tracks) {
        // 输出的是最后一个画面，下一个画面未知
        // This outputs the last picture, the next one is unknown
        pr.second.next_dts = 0;
        pr.second.merger.flush();
    }
}

bool MP4MuxerInterface::inputFrame(const Frame::Ptr &frame) {
    auto it = _tracks.find(frame->getIndex());
    if (it == _tracks.end()) {
        // 该Track不存在或初始化失败  [AUTO-TRANSLATED:316597dc]
        // This Track does not exist or initialization failed
        return false;
    }

    if (!_started) {
        // 该逻辑确保含有视频时，第一帧为关键帧  [AUTO-TRANSLATED:04f177fb]
        // This logic ensures that the first frame is a keyframe when there is video
        if (_have_video && !frame->keyFrame()) {
            // 含有视频，但是不是关键帧，那么前面的帧丢弃  [AUTO-TRANSLATED:5f0ba99e]
            // Contains video, but not a keyframe, then the previous frames are discarded
            return false;
        }
        // 开始写文件  [AUTO-TRANSLATED:bc3f11e2]
        // Start writing the file
        _started = true;
    }

    // fmp4封装超过一定I帧间隔，强制刷新segment，防止内存上涨  [AUTO-TRANSLATED:0be6ef15]
    // fmp4 encapsulation exceeds a certain I-frame interval, force refresh segment to prevent memory increase
    if (frame->getTrackType() == TrackVideo && _mov_writter->fmp4) {
        if (frame->keyFrame()) {
            _non_iframe_video_count = 0;
        } else {
            _non_iframe_video_count++;
        }
    }

    // mp4文件时间戳需要从0开始  [AUTO-TRANSLATED:c963b841]
    // The mp4 file timestamp needs to start from 0
    auto &track = it->second;
    switch (frame->getCodecId()) {
        case CodecH264:
        case CodecH265: {
            // 这里的代码逻辑是让SPS、PPS、IDR这些时间戳相同的帧打包到一起当做一个帧处理，  [AUTO-TRANSLATED:edf57c32]
            // The code logic here is to package frames with the same timestamp, such as SPS, PPS, and IDR, as one frame,
            // 收到下一个画面的首帧时才会输出上一个画面，所以此时下一个画面的dts是已知的
            // A picture is output when the first frame of the next one comes in, so the dts of the next picture is known by then
            track.next_dts = frame->dts();
            track.merger.inputFrame(frame, [this, &track](uint64_t dts, uint64_t pts, const Buffer::Ptr &buffer, bool have_idr) {
                inputSample(track, true, buffer->data(), buffer->size(), dts, pts, track.next_dts, have_idr);
            });
            break;
        }

        default: {
            inputSample(track, frame->getTrackType() == TrackVideo, frame->data() + frame->prefixSize(), frame->size() - frame->prefixSize(),
                        frame->dts(), frame->pts(), frame->dts(), frame->keyFrame());
            break;
        }
    }
    return true;
}

void MP4MuxerInterface::inputSample(MP4Track &track, bool video, const char *data, size_t size, uint64_t dts, uint64_t pts, uint64_t next_dts, bool key_frame) {
    Sample sample;
    sample.track_id = track.track_id;
    sample.video = video;
    sample.data = data;
    sample.size = size;
    sample.flags = key_frame ? MOV_AV_FLAG_KEYFREAME : 0;
    sample.raw_dts = dts;
    track.stamp.revise(dts, pts, sample.dts, sample.pts);
    if (next_dts > dts && _mov_writter->fmp4) {
        // 用副本预测下一个sample修正后的dts，不影响track.stamp；普通mp4没有切片，用不到
        // Predict the revised dts of the next sample with a copy, so that track.stamp is not affected; ordinary mp4 has no fragments and does not need it
        auto stamp = track.stamp;
        sample.raw_next_step = next_dts - dts;
        sample.next_step = stamp.getRelativeStamp() + stamp.deltaStamp(next_dts, false) - sample.dts;
    }
    if (video && _non_iframe_video_count > 200) {
        // 在写入的过程中刷新segment，而不是在写入之前，否则上一个视频sample的时长是错误的
        // Refresh the segment inside the write and not in front of it, otherwise the duration of the previous video sample is wrong
        sample.flags |= MOV_AV_FLAG_SEGMENT_FORCE;
        _non_iframe_video_count = 0;
    }
    writeSample(sample);
}

void MP4MuxerInterface::writeSample(Sample sample) {
    mp4_writer_write(_mov_writter.get(), sample.track_id, sample.data, sample.size, sample.pts, sample.dts, sample.flags);
}

bool MP4MuxerInterface::addTrack(const Track::Ptr &track) {
    if (_tracks.find(track->getIndex()) != _tracks.end()) {
        // 录制可能在所有track就绪前开始，此时已添加的track就绪后会再次添加，忽略之，否则会多出一个没有数据的track
        // The recording may start before all the tracks are ready, then the track already added is added again once it is ready, ignore it,
        // otherwise there is an extra track without data
        return false;
    }

    if (!_mov_writter) {
        _mov_writter = createWriter();
    }
    auto mp4_object = getMovIdByCodec(track->getCodecId());
    if (mp4_object == MOV_OBJECT_NONE) {
        WarnL << "Unsupported codec: " << track->getCodecName();
        return false;
    }

    if (!track->ready()) {
        WarnL << "Track " << track->getCodecName() << " unready";
        return false;
    }

    track->update();

    auto extra = track->getExtraData();
    auto extra_data = extra ? extra->data() : nullptr;
    auto extra_size = extra ? extra->size() : 0;
    if (track->getTrackType() == TrackVideo) {
        auto video_track = dynamic_pointer_cast<VideoTrack>(track);
        CHECK(video_track);
        auto width = video_track->getVideoWidth();
        auto height = video_track->getVideoHeight();
        if (!isMovVideoDimensionSafe(width, height)) {
            WarnL << "Unsafe MP4 video dimensions: " << width << "x" << height
                  << ", safe range for each dimension: [0, " << kMaxMovVideoDimension << "]";
            return false;
        }
        auto track_id = mp4_writer_add_video(_mov_writter.get(), mp4_object, width, height, extra_data, extra_size);
        if (track_id < 0) {
            WarnL << "mp4_writer_add_video failed: " << video_track->getCodecName();
            return false;
        }
        _tracks[track->getIndex()].track_id = track_id;
        _have_video = true;
        _non_iframe_video_count = 0;
    } else if (track->getTrackType() == TrackAudio) {
        auto audio_track = dynamic_pointer_cast<AudioTrack>(track);
        CHECK(audio_track);
        auto track_id = mp4_writer_add_audio(_mov_writter.get(), mp4_object, audio_track->getAudioChannel(), audio_track->getAudioSampleBit() * audio_track->getAudioChannel(), audio_track->getAudioSampleRate(), extra_data, extra_size);
        if (track_id < 0) {
            WarnL << "mp4_writer_add_audio failed: " << audio_track->getCodecName();
            return false;
        }
        _tracks[track->getIndex()].track_id = track_id;
    }

    // 尝试音视频同步  [AUTO-TRANSLATED:5f8b8040]
    // Try audio and video synchronization
    _stamp_sync.addTrack(track->getTrackType() == TrackVideo, _tracks[track->getIndex()].stamp);
    return true;
}

/////////////////////////////////////////// MP4MuxerMemory /////////////////////////////////////////////

MP4MuxerMemory::MP4MuxerMemory() {
    _memory_file = std::make_shared<MP4FileMemory>();
}

MP4FileIO::Writer MP4MuxerMemory::createWriter() {
    return _memory_file->createWriter(MOV_FLAG_SEGMENT, true);
}

const string &MP4MuxerMemory::getInitSegment() {
    if (_init_segment.empty()) {
        initSegment();
        saveSegment();
        _init_segment = _memory_file->getAndClearMemory();
    }
    return _init_segment;
}

void MP4MuxerMemory::resetTracks() {
    MP4MuxerInterface::resetTracks();
    _memory_file = std::make_shared<MP4FileMemory>();
    _init_segment.clear();
    _track_states.clear();
    _max_interval = INT64_MAX;
    _wait_video = true;
    _key_frame = false;
    _last_dst = 0;
}

void MP4MuxerMemory::flush() {
    if (_init_segment.empty()) {
        // 尚未写入过sample
        // No sample has been written yet
        return;
    }
    MP4MuxerInterface::flush();
    for (auto &pr : _track_states) {
        writeCache(pr.second);
    }
    saveSegment();
    outputSegment();
}

bool MP4MuxerMemory::inputFrame(const Frame::Ptr &frame) {
    if (_init_segment.empty()) {
        // 尚未生成init segment  [AUTO-TRANSLATED:b4baa65f]
        // Init segment has not been generated yet
        return false;
    }

    return MP4MuxerInterface::inputFrame(frame);
}

void MP4MuxerMemory::writeSample(Sample sample) {
    auto &track = _track_states[sample.track_id];
    const int64_t step = track.last_dts < 0 ? 0 : sample.dts - track.last_dts;
    track.last_dts = sample.dts;

    // 切片的末尾时间戳以视频为准，没有视频时以音频为准；上一个切片到该sample为止
    // The end timestamp of a fragment is the one of the video, or of the audio if there is no video; the previous fragment ends at this sample
    const bool main_track = sample.video || !haveVideo();
    if (main_track) {
        _last_dst = sample.raw_dts;
    }

    // 音频跟随视频输出时，以最近一次的dts增量作为时长。如果时间戳没有增长，声明的时长为0，MSE播放器会认为下一个sample的时间戳不连续，
    // 丢弃画面直到下一个关键帧。所以先缓存这样的音频(包括首个sample)，等到时间戳增长时再写入，期间视频照常输出
    // Audio that is output together with the video gets the latest dts step as its duration. If the timestamp has not advanced, this is 0, and an
    // MSE player takes the next sample for a discontinuity and drops the pictures until the next key frame. So such audio samples (this includes
    // the first one) are cached and written as soon as the timestamp advances, the video is output as usual in the meantime
    if (!sample.video && !step && track.count + track.cache.size() < kMaxSegmentWaitSamples) {
        track.cache.emplace_back(sample, std::string(sample.data, sample.size));
        return;
    }
    if (!track.cache.empty()) {
        if (!track.count) {
            track.wait_from = sample.raw_dts;
        }
        writeCache(track);
    }

    // libmov以track最近一次的dts增量作为它在切片中最后一个sample的时长；写入sample时，先更新增量再切割。
    // 因此需要在写入同一个track的下一个sample时切割(MOV_AV_FLAG_SEGMENT_FORCE)，在写入之前切割得到的是更早的增量。
    // 一次切割只能保证一个track的时长准确，切片中有视频时以视频为准，音频跟随视频一起输出，除非视频中断
    // libmov declares the latest dts step of a track as the duration of its last sample in the fragment, and a write updates that step before
    // it cuts. So the fragment has to be cut inside the write of the next sample of the same track (MOV_AV_FLAG_SEGMENT_FORCE), a cut in front
    // of that write would declare the step before the sample. Only one track gets its exact duration this way: the video if there is any in the
    // fragment, the audio is output together with it unless the video stalls
    const int64_t raw_step = sample.raw_dts - track.wait_from;
    bool cut = track.count != 0;
    if (cut && !main_track && _wait_video) {
        // 视频中断时，音频最多等待两个帧间隔，因为流的首个画面要等到第三个画面到来时才能输出；知道首个帧间隔之前不限时长，
        // 因为HLS会丢弃首个关键帧切片之前的数据，而且此时还不知道首个画面的时长。
        // 以原始dts计算，因为track之间同步时修正后的时间戳会跳跃；不用乘法，因为原始dts跳变很大时会溢出
        // If the video stalls, the audio waits for two frame intervals at most, because the first picture of a stream cannot be output before the third
        // one comes in. There is no time limit until the first frame interval is known, because HLS drops the data in front of the first fragment with a
        // key frame, and the duration of the first picture is not known yet either.
        // Measure the wait by the original dts, the revised timestamps jump when the tracks are synchronized with each other; do not multiply, this
        // overflows if the original dts jumps very far
        const bool too_long = std::abs(raw_step / 2) >= _max_interval;
        cut = too_long || track.count >= kMaxSegmentWaitSamples;
    }

    // 是否切割只由上述条件决定，不切割时必须禁止，否则libmov遇到关键帧就会切割
    // Only the conditions above decide about the cut, it has to be disabled explicitly because libmov cuts at every key frame otherwise
    sample.flags = (sample.flags & MOV_AV_FLAG_KEYFREAME) | (cut ? MOV_AV_FLAG_SEGMENT_FORCE : MOV_AV_FLAG_SEGMENT_DISABLE);
    MP4MuxerInterface::writeSample(sample);
    if (cut) {
        outputSegment();
    }

    if (!track.count++) {
        track.wait_from = sample.raw_dts;
        if (sample.video && (sample.flags & MOV_AV_FLAG_KEYFREAME)) {
            _key_frame = true;
        }
    }
    if (main_track) {
        // 下一个sample的dts未知时不作估计，否则末尾时间戳可能回退，导致HLS切片的时长错误
        // Do not make a guess if the dts of the next sample is unknown, otherwise the end timestamp may go back and HLS gets wrong segment durations
        _last_dst = sample.raw_dts + sample.raw_next_step;
    }

    if (sample.video) {
        if (step) {
            // step为0时(例如首个视频sample)还不知道帧间隔；低帧率时上限随帧间隔放宽，否则音频会在下一个视频sample之前触发切割，视频的时长就错了
            // The interval is not known yet if step is 0, as it is for the first video sample. The limit grows with the interval at a low frame rate,
            // otherwise the audio cuts the fragment in front of the next video sample and the video gets a wrong duration
            _max_interval = (std::max)(kMaxFrameIntervalMS, (std::max)(raw_step, sample.raw_next_step));
        }
        _wait_video = true;
        const bool next_known = sample.raw_next_step > 0;
        // 已知下一个增量与将要声明的时长(即上一个增量)接近时，不必等待下一个视频sample，立即输出以降低延时。
        // 允许相差1/4，因为很多流的时间戳有几毫秒的抖动，而MSE播放器能接受的增量是声明的时长的2倍
        // If the next step is known to be close to the duration that is going to be declared, which is the latest step, do not wait for the next video
        // sample but output at once to lower the delay. It may differ by 1/4, because the timestamps of many streams jitter by a few milliseconds,
        // and an MSE player accepts a step of up to twice the declared duration
        const bool steady = next_known && std::abs(sample.next_step - step) <= step / 4;
        // 帧率很低时等待的时间太长，只要MSE播放器能接受就立即输出；下一个增量未知时假设它不变
        // If the frame rate is very low it takes too long to wait, so output at once if only an MSE player accepts it; if the next step is unknown,
        // assume that it does not change
        const int64_t next_step = next_known ? sample.next_step : step;
        const bool low_fps = next_step > kMaxFrameIntervalMS && next_step <= 2 * step;
        if (steady || low_fps) {
            saveSegment();
            outputSegment();
        }
    }
}

void MP4MuxerMemory::writeCache(TrackState &track) {
    for (auto &pr : track.cache) {
        pr.first.data = pr.second.data();
        MP4MuxerInterface::writeSample(pr.first);
    }
    track.count += track.cache.size();
    track.cache.clear();
}

void MP4MuxerMemory::outputSegment() {
    auto data = _memory_file->getAndClearMemory();
    if (data.empty()) {
        return;
    }
    // only audio all frame is key frame
    bool key_frame = _key_frame || !haveVideo();
    for (auto &pr : _track_states) {
        pr.second.count = 0;
    }
    _wait_video = false;
    _key_frame = false;
    // 输出切片数据  [AUTO-TRANSLATED:4bc994c9]
    // Output segment data
    onSegmentData(std::move(data), _last_dst, key_frame);
}

} // namespace mediakit
#endif // defined(ENABLE_MP4)
