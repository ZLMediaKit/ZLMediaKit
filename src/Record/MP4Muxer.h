/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#ifndef ZLMEDIAKIT_MP4MUXER_H
#define ZLMEDIAKIT_MP4MUXER_H

#if defined(ENABLE_MP4)

#include "Common/MediaSink.h"
#include "Common/Stamp.h"
#include "MP4.h"

namespace mediakit {

class MP4MuxerInterface : public MediaSinkInterface {
public:

    /**
     * 添加已经ready状态的track
     * Add tracks that are in ready state
     
     * [AUTO-TRANSLATED:ea4983df]
     */
    bool addTrack(const Track::Ptr &track) override;

    /**
     * 输入帧
     * Input frame
     
     * [AUTO-TRANSLATED:c91b5ec6]
     */
    bool inputFrame(const Frame::Ptr &frame) override;

    /**
     * 重置所有track
     * Reset all tracks
     
     * [AUTO-TRANSLATED:f203fa3e]
     */
    void resetTracks() override;

    /**
     * 刷新输出所有frame缓存
     * Refresh all frame cache output
     
     * [AUTO-TRANSLATED:adaea568]
     */
    void flush() override;

    /**
     * 是否包含视频
     * Whether it contains video
     
     * [AUTO-TRANSLATED:6d9e1039]
     */
    bool haveVideo() const;

    /**
     * 保存fmp4分片
     * Save fmp4 fragment
     
     * [AUTO-TRANSLATED:7b808759]
     */
    void saveSegment();

    /**
     * 创建新切片
     * Create new fragment
     
     * [AUTO-TRANSLATED:b27545cf]
     */
    void initSegment();

    /**
     * 获取mp4时长,单位毫秒
     * Get mp4 duration, in milliseconds
     
     * [AUTO-TRANSLATED:d87afcfb]
     */
    uint64_t getDuration() const;

protected:
    struct Sample {
        int track_id;
        bool video;
        const char *data;
        size_t size;
        // MOV_AV_FLAG_XXX
        int flags;
        // 原始的dts，以及经过Stamp修正后的时间戳
        // The original dts, and the timestamps revised by Stamp
        uint64_t raw_dts;
        int64_t dts;
        int64_t pts;
        // 到下一个sample的原始dts增量，以及修正后的dts增量，未知时为0
        // The step of the original dts to the next sample, and the one of the revised dts, 0 if it is unknown
        int64_t raw_next_step = 0;
        int64_t next_step = 0;
    };

    virtual MP4FileIO::Writer createWriter() = 0;

    /**
     * 写入一个sample，子类可以在此决定何时切割fmp4切片
     * Write a sample, subclasses can decide here when an fmp4 fragment is cut
     */
    virtual void writeSample(Sample sample);

private:
    bool _started = false;
    bool _have_video = false;
    MP4FileIO::Writer _mov_writter;
    int _non_iframe_video_count; // 非I帧个数

    class FrameMergerImp : public FrameMerger {
    public:
        FrameMergerImp() : FrameMerger(FrameMerger::mp4_nal_size) {}
    };

    struct MP4Track {
        int track_id = -1;
        // 最近输入的一帧的dts，即merger将要输出的画面的下一个画面的dts
        // The dts of the latest frame that was put in, which belongs to the picture after the one that the merger is going to output
        uint64_t next_dts = 0;
        Stamp stamp;
        FrameMergerImp merger;
    };
    std::unordered_map<int, MP4Track> _tracks;
    StampSync _stamp_sync;

private:
    void inputSample(MP4Track &track, bool video, const char *data, size_t size, uint64_t dts, uint64_t pts, uint64_t next_dts, bool key_frame);
};

class MP4Muxer : public MP4MuxerInterface{
public:
    using Ptr = std::shared_ptr<MP4Muxer>;
    ~MP4Muxer() override;
    /**
     * 重置所有track
     * Reset all tracks
     
     * [AUTO-TRANSLATED:f203fa3e]
     */
    void resetTracks() override;

    /**
     * 打开mp4
     * @param file 文件完整路径
     * Open mp4
     * @param file Full file path
     
     * [AUTO-TRANSLATED:416892f4]
     */
    void openMP4(const std::string &file);

    /**
     * 手动关闭文件(对象析构时会自动关闭)
     * Manually close the file (it will be closed automatically when the object is destructed)
     
     * [AUTO-TRANSLATED:9ca68ff9]
     */
    void closeMP4();

protected:
    MP4FileIO::Writer createWriter() override;

private:
    std::string _file_name;
    MP4FileDisk::Ptr _mp4_file;
};

class MP4MuxerMemory : public MP4MuxerInterface{
public:
    MP4MuxerMemory();

    /**
     * 重置所有track
     * Reset all tracks
     
     * [AUTO-TRANSLATED:f203fa3e]
     */
    void resetTracks() override;

    /**
     * 输入帧
     * Input frame
     
     * [AUTO-TRANSLATED:c91b5ec6]
     */
    bool inputFrame(const Frame::Ptr &frame) override;

    /**
     * 刷新输出所有frame缓存，包括尚未输出的切片
     * Refresh all frame cache output, including the fragment that has not been output yet
     */
    void flush() override;

    /**
     * 获取fmp4 init segment
     * Get fmp4 init segment
     
     * [AUTO-TRANSLATED:6c704ec9]
     */
    const std::string &getInitSegment();

protected:
    /**
     * 输出fmp4切片回调函数，不能在其中调用resetTracks()
     * @param std::string 切片内容
     * @param stamp 切片末尾时间戳
     * @param key_frame 切片的首个视频sample是否为关键帧，流中没有视频时总是true
     * Output fmp4 fragment callback function, resetTracks() must not be called inside of it
     * @param std::string Fragment content
     * @param stamp Fragment end timestamp
     * @param key_frame Whether the first video sample of the fragment is a key frame, always true if the stream has no video
     
     * [AUTO-TRANSLATED:dd742da5]
     */
    virtual void onSegmentData(std::string string, uint64_t stamp, bool key_frame) = 0;

protected:
    MP4FileIO::Writer createWriter() override;
    void writeSample(Sample sample) override;

private:
    struct TrackState {
        // 最近一个sample的dts
        // The dts of the latest sample
        int64_t last_dts = -1;
        // 未输出切片中该track的sample个数，以及它们从哪个原始dts开始等待输出
        // Number of samples of this track in the pending fragment, and the original dts from which on they wait for the output
        size_t count = 0;
        uint64_t wait_from = 0;
        // 时间戳没有增长而尚未写入的音频sample，及其数据
        // Audio samples that have not been written yet because their timestamps have not advanced, and their data
        std::vector<std::pair<Sample, std::string>> cache;
    };

    void writeCache(TrackState &track);
    void outputSegment();

private:
    std::unordered_map<int, TrackState> _track_states;
    // 视频的帧间隔，至少为kMaxFrameIntervalMS，还不知道时为INT64_MAX；音频最多等待视频两个帧间隔
    // The frame interval of the video, at least kMaxFrameIntervalMS, or INT64_MAX as long as it is unknown; audio waits for the video for two of them at most
    int64_t _max_interval = INT64_MAX;
    // 音频是否跟随视频输出: 未输出切片中有视频，或者首个视频sample尚未写入
    // Whether audio is output together with the video: there is video in the pending fragment, or the first video sample has not been written yet
    bool _wait_video = true;
    // 未输出切片的首个视频sample是否为关键帧，及该切片的末尾时间戳
    // Whether the first video sample of the pending fragment is a key frame, and the end timestamp of that fragment
    bool _key_frame = false;
    uint64_t _last_dst = 0;
    std::string _init_segment;
    MP4FileMemory::Ptr _memory_file;
};

} // namespace mediakit

#else

#include "Common/MediaSink.h"

namespace mediakit {

class MP4MuxerMemory : public MediaSinkInterface {
public:
    bool addTrack(const Track::Ptr & track) override { return false; }
    bool inputFrame(const Frame::Ptr &frame) override { return false; }
    bool haveVideo() const { return false; }
    const std::string &getInitSegment() { static std::string kNull; return kNull; };

protected:
    /**
     * 输出fmp4切片回调函数，不能在其中调用resetTracks()
     * @param std::string 切片内容
     * @param stamp 切片末尾时间戳
     * @param key_frame 切片的首个视频sample是否为关键帧，流中没有视频时总是true
     * Output fmp4 fragment callback function, resetTracks() must not be called inside of it
     * @param std::string Fragment content
     * @param stamp Fragment end timestamp
     * @param key_frame Whether the first video sample of the fragment is a key frame, always true if the stream has no video
     
     
     * [AUTO-TRANSLATED:dd742da5]
     */
    virtual void onSegmentData(std::string string, uint64_t stamp, bool key_frame) = 0;
};

} // namespace mediakit

#endif //defined(ENABLE_MP4)
#endif //ZLMEDIAKIT_MP4MUXER_H
