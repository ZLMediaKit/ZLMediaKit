/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#ifdef ENABLE_MP4

#include <algorithm>
#include <map>
#include <set>
#include "MP4Reader.h"
#include "Common/config.h"
#include "Thread/WorkThreadPool.h"
#include "Util/File.h"

using namespace std;
using namespace toolkit;

namespace mediakit {

MP4Reader::MP4Reader(const MediaTuple &tuple, const string &file_path,
                     toolkit::EventPoller::Ptr poller) {
    ProtocolOption option;
    // 读取mp4文件并流化时，不重复生成mp4/hls文件  [AUTO-TRANSLATED:5d414546]
    // Read mp4 file and stream it, do not regenerate mp4/hls file repeatedly
    option.enable_mp4 = false;
    option.enable_hls = false;
    option.enable_hls_fmp4 = false;
    // mp4支持多track  [AUTO-TRANSLATED:b9688762]
    // mp4 supports multiple tracks
    option.max_track = 16;
    setup(tuple, file_path, option, std::move(poller));
}

MP4Reader::MP4Reader(const MediaTuple &tuple, const string &file_path, const ProtocolOption &option, toolkit::EventPoller::Ptr poller) {
    setup(tuple, file_path, option, std::move(poller));
}

void MP4Reader::setup(const MediaTuple &tuple, const std::string &file_path, const ProtocolOption &option, toolkit::EventPoller::Ptr poller) {
    // 读写文件建议放在后台线程  [AUTO-TRANSLATED:6f09ef53]
    // It is recommended to read and write files in the background thread
    _poller = poller ? std::move(poller) : WorkThreadPool::Instance().getPoller();
    _file_path = file_path;
    // 明确指定文件路径时(api加载)不限制目录
    string root_dir;
    if (_file_path.empty()) {
        // 先校验媒体源标识，避免非法 vhost/app/stream 在打开文件阶段触发路径穿越或目录扫描
        // Validate the media tuple before touching the filesystem to prevent path traversal or directory scans during openMP4
        tuple.check();
        GET_CONFIG(string, recordPath, Protocol::kMP4SavePath);
        GET_CONFIG(bool, enableVhost, General::kEnableVhost);
        // 流名来自播放端，可能含分号从而被拆分成多个文件，每个文件都只能位于该应用的点播目录内
        root_dir = File::absolutePath(enableVhost ? tuple.vhost + "/" + tuple.app : tuple.app, recordPath);
        _file_path = File::absolutePath(tuple.stream, root_dir);
    } else if (!tuple.stream.empty()) {
        // 明确指定文件路径且需要创建 MediaSource 时，同样先校验媒体源标识
        // Also validate the media tuple before opening files when creating a MediaSource from an explicit path
        auto checked_tuple = tuple;
        if (!option.stream_replace.empty()) {
            checked_tuple.stream = option.stream_replace;
        }
        checked_tuple.check();
    }

    _demuxer = std::make_shared<MultiMP4Demuxer>();
    _demuxer->openMP4(_file_path, root_dir);

    if (tuple.stream.empty()) {
        return;
    }

    _muxer = std::make_shared<MultiMediaSourceMuxer>(tuple, _demuxer->getDurationMS() / 1000.0f, option);
    auto tracks = _demuxer->getTracks(false);
    if (tracks.empty()) {
        throw std::runtime_error(StrPrinter << "该mp4文件没有有效的track:" << _file_path);
    }
    removeEmptyTracks(tracks);
    for (auto &track : tracks) {
        _muxer->addTrack(track);
        if (track->getTrackType() == TrackVideo) {
            _have_video = true;
        }
    }
    // 添加完毕所有track，防止单track情况下最大等待3秒  [AUTO-TRANSLATED:445e3403]
    // After all tracks are added, prevent the maximum waiting time of 3 seconds in the case of a single track
    _muxer->addTrackCompleted();
}

void MP4Reader::removeEmptyTracks(std::vector<Track::Ptr> &tracks) {
    std::set<TrackType> types;
    std::map<int, TrackType> empty_tracks;
    for (auto &track : tracks) {
        types.emplace(track->getTrackType());
        empty_tracks.emplace(track->getIndex(), track->getTrackType());
    }
    if (types.size() == tracks.size()) {
        // 没有同类型的多个track，不需要探测
        // There are no multiple tracks of the same type, no need to probe
        return;
    }

    // 文件头不能说明track是否有数据，因此预读文件开头；读到的帧保存下来，播放时再输出
    // The file header does not tell whether a track has data, so read the beginning of the file; the frames are saved and output when playing
    static constexpr uint64_t kProbeMS = 5000;
    // 各track的读取进度最多相差约1秒，多读一些才能确认kProbeMS以内没有数据
    // The tracks are read up to about 1 second apart, so read a little more to make sure there is no data within kProbeMS
    static constexpr uint64_t kTrackGapMS = 1000;
    // 限制读取量，防止数据异常的文件被全部读取
    // Limit the amount of reading, so that a file with abnormal data is not entirely read
    static constexpr size_t kProbeBytes = 32 * 1024 * 1024;
    static constexpr size_t kProbeCount = 5000;

    types.clear();
    bool keyFrame = false;
    bool eof = false;
    size_t bytes = 0;
    size_t count = 0;
    while (!eof && !empty_tracks.empty()) {
        if (bytes >= kProbeBytes || ++count > kProbeCount) {
            if (_probe_frames.empty() || _probe_frames.back()->dts() < _probe_frames.front()->dts() + 2 * kTrackGapMS) {
                // 读取的时长太短，不能确认剩余的track没有数据，全部保留
                // The duration read is too short to confirm that the remaining tracks have no data, so keep them all
                return;
            }
            // 码率很高时读取的时长不足kProbeMS，仍忽略没有数据的track，否则会因一直等待其就绪而无法播放
            // The duration read is less than kProbeMS for a very high bitrate, still ignore the tracks without data, otherwise it cannot be
            // played because of waiting for them to be ready
            break;
        }
        auto frame = _demuxer->readFrame(keyFrame, eof);
        if (!frame) {
            continue;
        }
        _probe_frames.emplace_back(Frame::getCacheAbleFrame(frame));
        bytes += frame->size();
        auto end_dts = _probe_frames.front()->dts() + kProbeMS;
        if (frame->dts() < end_dts) {
            types.emplace(frame->getTrackType());
            empty_tracks.erase(frame->getIndex());
        } else if (frame->dts() >= end_dts + kTrackGapMS) {
            break;
        }
    }

    // 只忽略已有其他同类型track可用的，防止丢失唯一的音频或视频
    // Only ignore the ones with another track of the same type available, so that the only audio or video is not lost
    tracks.erase(std::remove_if(tracks.begin(), tracks.end(), [&](const Track::Ptr &track) {
        if (!empty_tracks.count(track->getIndex()) || !types.count(track->getTrackType())) {
            return false;
        }
        WarnL << "Track index " << track->getIndex() << " codec " << track->getCodecName() << " has no data at the beginning of the file, ignored: " << _file_path;
        return true;
    }), tracks.end());
}

Frame::Ptr MP4Reader::readFrame(bool &eof) {
    if (!_probe_frames.empty()) {
        auto frame = std::move(_probe_frames.front());
        _probe_frames.pop_front();
        eof = false;
        return frame;
    }
    bool keyFrame = false;
    return _demuxer->readFrame(keyFrame, eof);
}

bool MP4Reader::readSample() {
    if (_paused) {
        // 确保暂停时，时间轴不走动  [AUTO-TRANSLATED:3d38dd31]
        // Ensure that the timeline does not move when paused
        _seek_ticker.resetTime();
        return true;
    }

    bool eof = false;
    while (!eof && _last_dts < getCurrentStamp()) {
        auto frame = readFrame(eof);
        if (!frame) {
            continue;
        }
        _last_dts = frame->dts();
        if (_muxer) {
            _muxer->inputFrame(frame);
        }
    }

    GET_CONFIG(bool, file_repeat, Record::kFileRepeat);
    if (eof && (file_repeat || _file_repeat)) {
        // 需要从头开始看  [AUTO-TRANSLATED:5b563a35]
        // Need to start from the beginning
        seekTo(0);
        return true;
    }

    return !eof;
}

bool MP4Reader::readNextSample() {
    bool eof = false;
    auto frame = readFrame(eof);
    if (!frame) {
        return false;
    }
    if (_muxer) {
        _muxer->inputFrame(frame);
    }
    setCurrentStamp(frame->dts());
    return true;
}

void MP4Reader::stopReadMP4() {
    _timer = nullptr;
}

void MP4Reader::startReadMP4(uint64_t sample_ms, bool ref_self, bool file_repeat) {
    GET_CONFIG(uint32_t, sampleMS, Record::kSampleMS);
    setCurrentStamp(0);
    auto strong_self = shared_from_this();
    if (_muxer) {
        // 一直读到所有track就绪为止  [AUTO-TRANSLATED:410f9ecc]
        // Keep reading until all tracks are ready
        while (!_muxer->isAllTrackReady() && readNextSample());
        // 开启平滑发送时，已读取的帧还在缓存中，将其输出以完成注册，否则返回后会找不到流
        // The frames read are still cached if the paced sender is enabled, output them to finish the registration, otherwise the stream is not
        // found after returning
        _muxer->flushPacedSender();
        // 注册后再切换OwnerPoller  [AUTO-TRANSLATED:4a483e23]
        // Register and then switch OwnerPoller
        _muxer->setMediaListener(strong_self);
        // 立即切换OwnerPoller，否则没有观看者时不会切换，平滑发送的定时器会一直占用当前线程，而不是读取文件的线程
        // Switch OwnerPoller at once, otherwise it is not switched until there is a viewer, and the timer of the paced sender keeps using the current
        // thread rather than the one reading the file
        _muxer->getOwnerPoller(MediaSource::NullMediaSource());
    }

    auto timer_sec = (sample_ms ? sample_ms : sampleMS) / 1000.0f;

    // 启动定时器  [AUTO-TRANSLATED:0b93ed77]
    // Start the timer
    if (ref_self) {
        _timer = std::make_shared<Timer>(timer_sec, [strong_self]() {
            lock_guard<recursive_mutex> lck(strong_self->_mtx);
            if (strong_self->readSample()) {
                return true;
            }
            // 最后读取的帧可能缓存在平滑发送中，且还在异步分发，将其输出并等分发完成后再销毁，防止丢失文件末尾的数据
            // The last frames read may be cached for paced sending and are still being dispatched asynchronously, output them and destroy it after
            // the dispatching, to avoid losing the data at the end of the file
            if (strong_self->_muxer) {
                strong_self->_muxer->flushPacedSender();
            }
            strong_self->_poller->async([strong_self]() {}, false);
            return false;
        }, _poller);
    } else {
        weak_ptr<MP4Reader> weak_self = strong_self;
        _timer = std::make_shared<Timer>(timer_sec, [weak_self]() {
            auto strong_self = weak_self.lock();
            if (!strong_self) {
                return false;
            }
            lock_guard<recursive_mutex> lck(strong_self->_mtx);
            return strong_self->readSample();
        }, _poller);
    }

    _file_repeat = file_repeat;
}

const MultiMP4Demuxer::Ptr &MP4Reader::getDemuxer() const {
    return _demuxer;
}

uint32_t MP4Reader::getCurrentStamp() {
    return (uint32_t) (_seek_to + !_paused * _speed * _seek_ticker.elapsedTime());
}

void MP4Reader::setCurrentStamp(uint32_t new_stamp) {
    _seek_to = new_stamp;
    _last_dts = new_stamp;
    _seek_ticker.resetTime();
}

bool MP4Reader::seekTo(MediaSource &sender, uint32_t stamp) {
    // 拖动进度条后应该恢复播放  [AUTO-TRANSLATED:8a6d11f7]
    // Playback should resume after dragging the progress bar
    pause(sender, false);
    TraceL << getOriginUrl(sender) << ",stamp:" << stamp;
    return seekTo(stamp);
}

bool MP4Reader::pause(MediaSource &sender, bool pause) {
    if (_paused == pause) {
        return true;
    }
    // _seek_ticker重新计时，不管是暂停还是seek都不影响总的播放进度  [AUTO-TRANSLATED:96051076]
    // _seek_ticker restarts the timer, whether it is paused or seek does not affect the total playback progress
    setCurrentStamp(getCurrentStamp());
    _paused = pause;
    TraceL << getOriginUrl(sender) << ",pause:" << pause;
    return true;
}

bool MP4Reader::speed(MediaSource &sender, float speed) {
    if (speed < 0.1 || speed > 20) {
        WarnL << "播放速度取值范围非法:" << speed;
        return false;
    }
    // _seek_ticker重置，赋值_seek_to  [AUTO-TRANSLATED:b30a3f06]
    // _seek_ticker reset, assign _seek_to
    setCurrentStamp(getCurrentStamp());
    // 设置播放速度后应该恢复播放  [AUTO-TRANSLATED:851fcde9]
    // Playback should resume after setting the playback speed
    _paused = false;
    if (_speed == speed) {
        return true;
    }
    _speed = speed;
    TraceL << getOriginUrl(sender) << ",speed:" << speed;
    return true;
}

bool MP4Reader::seekTo(uint32_t stamp_seek) {
    lock_guard<recursive_mutex> lck(_mtx);
    if (stamp_seek > _demuxer->getDurationMS()) {
        // 超过文件长度  [AUTO-TRANSLATED:b4361054]
        // Exceeds the file length
        return false;
    }
    auto stamp = _demuxer->seekTo(stamp_seek);
    if (stamp == -1) {
        // seek失败  [AUTO-TRANSLATED:88cc8444]
        // Seek failed
        return false;
    }
    _probe_frames.clear();

    if (!_have_video) {
        // 没有视频，不需要搜索关键帧；设置当前时间戳  [AUTO-TRANSLATED:82f87f21]
        // There is no video, no need to search for keyframes; set the current timestamp
        setCurrentStamp((uint32_t) stamp);
        return true;
    }
    // 搜索到下一帧关键帧  [AUTO-TRANSLATED:aa2ec689]
    // Search for the next keyframe
    bool keyFrame = false;
    bool eof = false;
    while (!eof) {
        auto frame = _demuxer->readFrame(keyFrame, eof);
        if (!frame) {
            // 文件读完了都未找到下一帧关键帧  [AUTO-TRANSLATED:49a8d3a7]
            // The file has been read but the next keyframe has not been found
            continue;
        }
        if (keyFrame || frame->keyFrame() || frame->configFrame()) {
            // 定位到key帧  [AUTO-TRANSLATED:0300901d]
            // Locate to the keyframe
            if (_muxer) {
                _muxer->inputFrame(frame);
            }
            // 设置当前时间戳  [AUTO-TRANSLATED:88949974]
            // Set the current timestamp
            setCurrentStamp(frame->dts());
            return true;
        }
    }
    return false;
}

bool MP4Reader::close(MediaSource &sender) {
    _timer = nullptr;
    WarnL << "close media: " << sender.getUrl();
    return true;
}

MediaOriginType MP4Reader::getOriginType(MediaSource &sender) const {
    return MediaOriginType::mp4_vod;
}

string MP4Reader::getOriginUrl(MediaSource &sender) const {
    return _file_path;
}

toolkit::EventPoller::Ptr MP4Reader::getOwnerPoller(MediaSource &sender) {
    return _poller;
}

} /* namespace mediakit */
#endif //ENABLE_MP4