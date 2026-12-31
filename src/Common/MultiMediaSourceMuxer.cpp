/*
* Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
*
* This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
*
* Use of this source code is governed by MIT-like license that can be found in the
* LICENSE file in the root of the source tree. All contributing project authors
* may be found in the AUTHORS file in the root of the source tree.
*/

#include <math.h>
#include <set>
#include <unordered_map>
#include "Common/config.h"
#include "MultiMediaSourceMuxer.h"
#include "Thread/WorkThreadPool.h"

using namespace std;
using namespace toolkit;

namespace toolkit {
    StatisticImp(mediakit::MultiMediaSourceMuxer);
}

namespace mediakit {

namespace {
class MediaSourceForMuxer : public MediaSource {
public:
    MediaSourceForMuxer(const MultiMediaSourceMuxer::Ptr &muxer)
        : MediaSource("muxer", muxer->getMediaTuple()) {
        MediaSource::setListener(muxer);
    }
    int readerCount() override { return 0; }
};
} // namespace

class FramePacedSender : public FrameWriterInterface, public std::enable_shared_from_this<FramePacedSender> {
public:
    using OnFrame = std::function<void(const Frame::Ptr &frame)>;

    // Buffer depth thresholds (ms)
    static constexpr int kLowMS    = 100;  // Below this → slow down
    static constexpr int kTargetMS = 200;  // Upper bound of normal-speed zone
    static constexpr int kHighMS   = 500;  // Above this → max speed + force flush
    // Speed bounds
    static constexpr float kMinSpeed = 0.5f;
    static constexpr float kMaxSpeed = 1.5f;
    // Keep the cache bounded even when publisher timestamps are identical or tightly clustered.
    static constexpr size_t kMaxCacheSize = 25 * 5;

    FramePacedSender(uint32_t paced_sender_ms, std::function<EventPoller::Ptr()> get_poller, OnFrame cb)
        : _paced_sender_ms(paced_sender_ms), _get_poller(std::move(get_poller)), _cb(std::move(cb)) {}

    // 持锁后才获取定时器所在线程，这样多个线程同时重置时，以最后一次获取的为准
    // The thread of the timer is got after locking, so the last one that is got takes effect if several threads reset it at the same time
    void resetTimer() {
        std::lock_guard<std::recursive_mutex> lck(_mtx);
        std::weak_ptr<FramePacedSender> weak_self = shared_from_this();
        _timer = std::make_shared<Timer>(_paced_sender_ms / 1000.0f, [weak_self]() {
            if (auto strong_self = weak_self.lock()) {
                strong_self->onTick();
                return true;
            }
            return false;
        }, _get_poller());
    }

    // 输出时持锁，因此加锁成功即表示之前的输出已结束
    // It is locked during the output, so the previous output has finished once it is locked here
    void waitOutput() {
        std::lock_guard<std::recursive_mutex> lck(_mtx);
    }

    // 轨道重置前调用：输出缓存的帧，并恢复到初始状态，定时器不变
    // Called before the tracks are reset: output the cached frames and restore the initial state, the timer is kept
    void reset() {
        std::lock_guard<std::recursive_mutex> lck(_mtx);
        flushCache(0);
        _last_dts.clear();
    }

    bool inputFrame(const Frame::Ptr &frame) override {
        std::lock_guard<std::recursive_mutex> lck(_mtx);
        if (_last_dts.empty()) {
            // 归属线程可能在首帧之前切换，此时定时器已存在，因此不能由其判断是否为首帧
            // The owner thread may be switched before the first frame, the timer exists then, so it does not tell whether this is the first frame
            setCurrentStamp(frame->dts());
        }
        if (!_timer) {
            resetTimer();
        }
        auto &last_dts = _last_dts[frame->getIndex()];
        if (last_dts > frame->dts()) {
            WarnL << "Dts decrease: " << last_dts << "->" << frame->dts()
                  << ", flush paced sender cache: " << _cache.size();
            flushCache(frame->dts());
            // 输出时可能重置，之前的引用会失效，因此重新获取
            // It may be reset during the output, and the previous reference is invalid then, so get it again
            _last_dts[frame->getIndex()] = frame->dts();
        } else {
            last_dts = frame->dts();
        }
        _cache.emplace(frame->dts(), Frame::getCacheAbleFrame(frame));
        if (_cache.size() > kMaxCacheSize) {
            WarnL << "Force flush paced sender cache: size=" << _cache.size();
            flushCache(frame->dts());
        }
        return true;
    }

private:
    /**
     * Compute playback speed multiplier from buffer depth (ms).
     *
     *   buf < kLowMS       → slow down  (kMinSpeed … 1.0)
     *   kLowMS ≤ buf ≤ kTargetMS → normal     (1.0)
     *   kTargetMS < buf ≤ kHighMS → speed up   (1.0 … kMaxSpeed)
     *   buf > kHighMS      → max speed  (kMaxSpeed) + force flush
     */
    float calcSpeed(int buf_ms) const {
        if (buf_ms < kLowMS) {
            float t = (float)buf_ms / kLowMS;
            return kMinSpeed + t * (1.0f - kMinSpeed);
        }
        if (buf_ms <= kTargetMS) {
            return 1.0f;
        }
        if (buf_ms <= kHighMS) {
            float t = (float)(buf_ms - kTargetMS) / (kHighMS - kTargetMS);
            return 1.0f + t * (kMaxSpeed - 1.0f);
        }
        return kMaxSpeed;
    }

    void onTick() {
        std::lock_guard<std::recursive_mutex> lck(_mtx);
        auto poller = _get_poller();
        if (!poller || !poller->isCurrentThread()) {
            // 复用器已析构；或者归属线程已变更，不能再在之前的线程输出，变更者随后会重置定时器，也可能重置时本次已在等待锁
            // The muxer is destroyed, or the owner thread is changed, so do not output in the previous thread any more. The one that changed it resets
            // the timer after that, or has reset it while this was already waiting for the lock
            return;
        }

        uint64_t wall_ms = _ticker.elapsedTime();
        _ticker.resetTime();

        // Buffer depth = newest dts − oldest dts in cache
        int buf_ms = 0;
        if (_cache.size() >= 2) {
            buf_ms = (int)(_cache.rbegin()->first - _cache.begin()->first);
        }

        float speed = calcSpeed(buf_ms);
        _virtual_pos += (uint64_t)(wall_ms * speed);

        // Consume frames whose dts ≤ virtual position
        while (!_cache.empty() && _cache.begin()->first <= _virtual_pos) {
            outputFront();
        }

        // Safety flush when buffer grows too deep
        if (buf_ms > kHighMS * 2) {
            WarnL << "Force flush paced sender cache: buf=" << buf_ms << "ms";
            flushCache(_cache.empty() ? _virtual_pos : _cache.rbegin()->first);
        }
    }

    void outputFront() {
        // 先移除再输出：输出时可能重置，之前的迭代器会失效；输出抛异常时也只丢弃这一帧，不影响其他缓存的帧、正在输入的帧以及轨道的重置
        // Remove it before the output. It may be reset during the output, and the previous iterator is invalid then. If the output throws an exception,
        // only this frame is dropped, the other cached frames, the frame that is being input and resetting the tracks are not affected
        auto frame = std::move(_cache.begin()->second);
        _cache.erase(_cache.begin());
        try {
            _cb(frame);
        } catch (std::exception &ex) {
            WarnL << "Output cached frame failed: " << ex.what();
        }
    }

    void flushCache(uint64_t dts) {
        while (!_cache.empty()) {
            outputFront();
        }
        setCurrentStamp(dts);
    }

    void setCurrentStamp(uint64_t stamp) {
        _virtual_pos = stamp;
        _ticker.resetTime();
    }

private:
    uint32_t _paced_sender_ms;
    std::function<EventPoller::Ptr()> _get_poller;
    uint64_t _virtual_pos = 0;
    std::unordered_map<int/*track index*/, uint64_t> _last_dts;
    OnFrame _cb;
    Ticker _ticker;
    Timer::Ptr _timer;
    std::recursive_mutex _mtx;
    std::multimap<uint64_t, Frame::Ptr> _cache;
};

std::shared_ptr<MediaSinkInterface> MultiMediaSourceMuxer::makeRecorder(Recorder::type type) {
    auto recorder = Recorder::createRecorder(type, getMediaTuple(), _option);
    for (auto &track : getTracks()) {
        recorder->addTrack(track);
    }
    recorder->addTrackCompleted();
    if (_ring) {
        _ring->flushGop([&](const Frame::Ptr &frame) {
            recorder->inputFrame(frame);
        });
    }
    return recorder;
}

static string getTrackInfoStr(const TrackSource *track_src){
    _StrPrinter codec_info;
    auto tracks = track_src->getTracks(true);
    for (auto &track : tracks) {
        track->update();
        auto codec_type = track->getTrackType();
        codec_info << track->getCodecName();
        switch (codec_type) {
            case TrackAudio : {
                auto audio_track = dynamic_pointer_cast<AudioTrack>(track);
                codec_info << "["
                           << audio_track->getAudioSampleRate() << "/"
                           << audio_track->getAudioChannel() << "/"
                           << audio_track->getAudioSampleBit() << "] ";
                break;
            }
            case TrackVideo : {
                auto video_track = dynamic_pointer_cast<VideoTrack>(track);
                codec_info << "["
                           << video_track->getVideoWidth() << "/"
                           << video_track->getVideoHeight() << "/"
                           << round(video_track->getVideoFps()) << "] ";
                break;
            }
            default:
                break;
        }
    }
    return codec_info;
}

const ProtocolOption &MultiMediaSourceMuxer::getOption() const {
    return _option;
}

const MediaTuple &MultiMediaSourceMuxer::getMediaTuple() const {
    return _tuple;
}

std::string MultiMediaSourceMuxer::shortUrl() const {
    auto ret = getOriginUrl(MediaSource::NullMediaSource());
    if (!ret.empty()) {
        return ret;
    }
    return _tuple.shortUrl();
}
#if defined(ENABLE_RTPPROXY)
void MultiMediaSourceMuxer::forEachRtpSender(const std::function<void(const std::string &ssrc, const RtpSender &sender)> &cb) const {
    for (auto &pr : _rtp_sender) {
        auto sender = std::get<1>(pr.second).lock();
        if (sender) {
            cb(pr.first, *sender);
        }
    }
}
#endif // ENABLE_RTPPROXY
MultiMediaSourceMuxer::MultiMediaSourceMuxer(const MediaTuple& tuple, float dur_sec, const ProtocolOption &option)
    : _tuple(tuple), _origin_stream(tuple.stream) {
    if (!option.stream_replace.empty()) {
        // 支持在on_publish hook中替换stream_id  [AUTO-TRANSLATED:375eb2ff]
        // Support replacing stream_id in on_publish hook
        _tuple.stream = option.stream_replace;
    }
    _tuple.check();
    _poller = EventPollerPool::Instance().getPoller();
    _create_in_poller = _poller->isCurrentThread();
    _option = option;
    _dur_sec = dur_sec;
    setMaxTrackCount(option.max_track);

    if (option.enable_rtmp) {
        _rtmp = std::make_shared<RtmpMediaSourceMuxer>(_tuple, option, std::make_shared<TitleMeta>(dur_sec));
    }
    if (option.enable_rtsp) {
        _rtsp = std::make_shared<RtspMediaSourceMuxer>(_tuple, option, std::make_shared<TitleSdp>(dur_sec));
    }
    if (option.enable_hls) {
        _hls = dynamic_pointer_cast<HlsRecorder>(Recorder::createRecorder(Recorder::type_hls, _tuple, option));
    }
    if (option.enable_hls_fmp4) {
        _hls_fmp4 = dynamic_pointer_cast<HlsFMP4Recorder>(Recorder::createRecorder(Recorder::type_hls_fmp4, _tuple, option));
    }
    if (option.enable_mp4) {
        _mp4 = Recorder::createRecorder(Recorder::type_mp4, _tuple, option);
    }
    if (option.enable_ts) {
        _ts = dynamic_pointer_cast<TSMediaSourceMuxer>(Recorder::createRecorder(Recorder::type_ts, _tuple, option));
    }
    if (option.enable_fmp4) {
        _fmp4 = dynamic_pointer_cast<FMP4MediaSourceMuxer>(Recorder::createRecorder(Recorder::type_fmp4, _tuple, option));
    }

    // 音频相关设置  [AUTO-TRANSLATED:6ee58d57]
    // Audio related settings
    enableAudio(option.enable_audio);
    enableMuteAudio(option.add_mute_audio);

    NOTICE_EMIT(BroadcastCreateMuxerArgs, Broadcast::kBroadcastCreateMuxer, _delegate, *this);
}

void MultiMediaSourceMuxer::setMediaListener(const std::weak_ptr<MediaSourceEvent> &listener) {
    setDelegate(listener);
    interceptEvents();

    // 立即切换到监听者的归属线程，不必等到有人查询
    // Switch to the owner thread of the listener at once, instead of when anyone queries it
    getOwnerPoller(MediaSource::NullMediaSource());
}

void MultiMediaSourceMuxer::interceptEvents() {
    auto self = shared_from_this();
    // 拦截事件  [AUTO-TRANSLATED:100ca068]
    // Intercept events
    if (_rtmp) {
        _rtmp->setListener(self);
    }
    if (_rtsp) {
        _rtsp->setListener(self);
    }
    if (_ts) {
        _ts->setListener(self);
    }
    if (_fmp4) {
        _fmp4->setListener(self);
    }
    if (_hls_fmp4) {
        _hls_fmp4->setListener(self);
    }
    if (_hls) {
        _hls->setListener(self);
    }
}

void MultiMediaSourceMuxer::setTrackListener(const std::weak_ptr<Listener> &listener) {
    _track_listener = listener;
}

int MultiMediaSourceMuxer::totalReaderCount() const {
    return (_rtsp ? _rtsp->readerCount() : 0) +
           (_rtmp ? _rtmp->readerCount() : 0) +
           (_ts ? _ts->readerCount() : 0) +
           (_fmp4 ? _fmp4->readerCount() : 0) +
           (_mp4 ? _option.mp4_as_player : 0) +
           (_hls ? _hls->readerCount() : 0) +
           (_hls_fmp4 ? _hls_fmp4->readerCount() : 0) +
           (_ring ? _ring->readerCount() : 0);
}

int MultiMediaSourceMuxer::totalReaderCount(MediaSource &sender) {
    if (auto listener = getDelegate()) {
        try {
            return listener->totalReaderCount(sender);
        } catch (MediaSourceEvent::NotImplemented &) {
            // listener未重载totalReaderCount  [AUTO-TRANSLATED:f098007e]
            // Listener did not reload totalReaderCount
        }
    }
    // 推流端断开后的保留期间，也要统计原始媒体源的观看者
    // The viewers of the original source are also counted while it is kept after the publisher is disconnected
    auto src = dynamic_pointer_cast<MediaSource>(_track_listener.lock());
    return src ? src->totalReaderCount() : totalReaderCount();
}

// 此函数可能跨线程调用  [AUTO-TRANSLATED:e8c5f74d]
// This function may be called across threads
bool MultiMediaSourceMuxer::setupRecord(MediaSource &sender, Recorder::type type, bool start, const string &custom_path, size_t max_second) {
    CHECK(getOwnerPoller(MediaSource::NullMediaSource())->isCurrentThread(), "Can only call setupRecord in it's owner poller");
    onceToken token(nullptr, [&]() {
        if (_option.mp4_as_player && type == Recorder::type_mp4) {
            // 开启关闭mp4录制，触发观看人数变化相关事件  [AUTO-TRANSLATED:b63a8deb]
            // Turn on/off mp4 recording, trigger events related to changes in the number of viewers
            onReaderChanged(sender, totalReaderCount());
        }
    });
    switch (type) {
        case Recorder::type_hls : {
            if (start && !_hls) {
                // 开始录制  [AUTO-TRANSLATED:36d99250]
                // Start recording
                _option.hls_save_path = custom_path;
                auto hls = dynamic_pointer_cast<HlsRecorder>(makeRecorder(type));
                if (hls) {
                    // 设置HlsMediaSource的事件监听器  [AUTO-TRANSLATED:69990c92]
                    // Set the event listener for HlsMediaSource
                    hls->setListener(shared_from_this());
                }
                _hls = hls;
            } else if (!start && _hls) {
                // 停止录制  [AUTO-TRANSLATED:3dee9292]
                // Stop recording
                _hls = nullptr;
            }
            return true;
        }
        case Recorder::type_mp4 : {
            if (start && !_mp4) {
                // 开始录制  [AUTO-TRANSLATED:36d99250]
                // Start recording
                _option.mp4_save_path = custom_path;
                _option.mp4_max_second = max_second;
                _mp4 = makeRecorder(type);
            } else if (!start && _mp4) {
                // 停止录制  [AUTO-TRANSLATED:3dee9292]
                // Stop recording
                _mp4 = nullptr;
            }
            return true;
        }
        case Recorder::type_hls_fmp4: {
            if (start && !_hls_fmp4) {
                // 开始录制  [AUTO-TRANSLATED:36d99250]
                // Start recording
                _option.hls_save_path = custom_path;
                auto hls = dynamic_pointer_cast<HlsFMP4Recorder>(makeRecorder(type));
                if (hls) {
                    // 设置HlsMediaSource的事件监听器  [AUTO-TRANSLATED:69990c92]
                    // Set the event listener for HlsMediaSource
                    hls->setListener(shared_from_this());
                }
                _hls_fmp4 = hls;
            } else if (!start && _hls_fmp4) {
                // 停止录制  [AUTO-TRANSLATED:3dee9292]
                // Stop recording
                _hls_fmp4 = nullptr;
            }
            return true;
        }
        case Recorder::type_fmp4: {
            if (start && !_fmp4) {
                auto fmp4 = dynamic_pointer_cast<FMP4MediaSourceMuxer>(makeRecorder(type));
                if (fmp4) {
                    fmp4->setListener(shared_from_this());
                }
                _fmp4 = fmp4;
            } else if (!start && _fmp4) {
                _fmp4 = nullptr;
            }
            return true;
        }
        case Recorder::type_ts: {
            if (start && !_ts) {
                auto ts = dynamic_pointer_cast<TSMediaSourceMuxer>(makeRecorder(type));
                if (ts) {
                    ts->setListener(shared_from_this());
                }
                _ts = ts;
            } else if (!start && _ts) {
                _ts = nullptr;
            }
            return true;
        }
        default : return false;
    }
}

std::string MultiMediaSourceMuxer::startRecord(const std::string &file_path, int back_time_ms, int forward_time_ms) {
#if !defined(ENABLE_MP4)
    throw std::invalid_argument("mp4相关功能未打开，请开启ENABLE_MP4宏后编译再测试");
#else
    if (!_ring) {
        throw std::runtime_error("frame gop cache disabled, start record event video failed");
    }
    std::string path;
    if (!start_with(file_path, "/")) {
        path = Recorder::getRecordPath(Recorder::type_mp4, _tuple, _option.mp4_save_path);
        path += file_path;
    } else {
        path = file_path;
    }
    TraceL << "mp4 save path: " << path;

    auto muxer = std::make_shared<MP4Muxer>();
    muxer->openMP4(path);
    for (auto &track : MediaSink::getTracks()) {
        muxer->addTrack(track);
    }
    muxer->addTrackCompleted();

    bool have_history = false;
    if (back_time_ms > 0) {
        // 回溯录制
        std::list<Frame::Ptr> history;
        _ring->flushGop([&](const Frame::Ptr &frame) { history.emplace_back(frame); });
        if (!history.empty()) {
            auto now_dts = history.back()->dts();

            decltype(history)::iterator pos = history.end();
            for (auto it = history.rbegin(); it != history.rend(); ++it) {
                auto &frame = *it;
                if (frame->getTrackType() != TrackVideo || (!frame->configFrame() && !frame->keyFrame())) {
                    continue;
                }
                // 如果视频关键帧到末尾的时长超过一定的时间，那前面的数据应该全部删除
                if (frame->dts() + back_time_ms < now_dts) {
                    pos = it.base();
                    --pos;
                    break;
                }
            }
            if (pos != history.end()) {
                // 移除历史视频前面过多的数据
                DebugL << "clear history front video: " << history.front()->dts() << " -> " << (*pos)->dts();
                history.erase(history.begin(), pos);
            }

            if (forward_time_ms < 0) {
                // 如果后向录制时长为负，说明回溯录制要截取一段尾部
                pos = history.end();
                for (auto it = history.rbegin(); it != history.rend(); ++it) {
                    auto &frame = *it;
                    if (frame->getTrackType() != TrackVideo) {
                        continue;
                    }
                    if (frame->dts() < now_dts + forward_time_ms) {
                        pos = it.base();
                        ++pos;
                        break;
                    }
                }

                if (pos != history.end()) {
                    // 移除历史视频后面过多的数据
                    DebugL << "clear history tail video: " << (*pos)->dts() << " -> " << now_dts;
                    history.erase(pos, history.end());
                }
            }

            if (!history.empty()) {
                auto &front = history.front();
                InfoL << "start record: " << path
                      << ", start_dts: " << front->dts() << ", key_frame: " << front->keyFrame() << ", config_frame: " << front->configFrame()
                      << ", now_dts: " << now_dts;
                have_history = true;
            }

            for (auto &frame : history) {
                muxer->inputFrame(frame);
            }
        }
    }

    if (forward_time_ms > 0) {
        if (!have_history) {
            InfoL << "start record: " << path << ", back_time_ms: " << back_time_ms << ", forward_time_ms: " << forward_time_ms;
        }

        weak_ptr<MultiMediaSourceMuxer> weak_self = shared_from_this();
        auto lam = [weak_self, muxer, forward_time_ms, have_history, path]() {
            auto strong_self = weak_self.lock();
            if (!strong_self) {
                return;
            }
            uint64_t now_dts = 0;
            int selected_index = -1;
            Ticker ticker;
            bool is_live_stream = strong_self->_dur_sec < 0.01;
            auto reader = strong_self->_ring->attach(strong_self->MultiMediaSourceMuxer::getOwnerPoller(MediaSource::NullMediaSource()), !have_history, 1);
            reader->setReadCB([muxer, now_dts, selected_index, forward_time_ms, reader, path, ticker, is_live_stream](const Frame::Ptr &frame) mutable {
                if (!reader) {
                    // 已经关闭录制
                    return;
                }
                // 循环引用自身
                if (!now_dts) {
                    now_dts = frame->dts();
                    selected_index = frame->getIndex();
                }
                // 新增兜底机制，如果直播录制任务时长超过预期时间3秒，不管数据时间戳是否增长是否达到预期，都强制停止录制
                if ((frame->getIndex() == selected_index && now_dts + forward_time_ms < frame->dts())
                    || (is_live_stream && ticker.createdTime() > forward_time_ms + 3000ULL)) {
                    InfoL << "stop record: " << path << ", end dts: " << frame->dts();
                    WorkThreadPool::Instance().getPoller()->async([muxer]() { muxer->closeMP4(); });
                    reader = nullptr;
                    return;
                }
                muxer->inputFrame(frame);
            });
            std::weak_ptr<RingType::RingReader> weak_reader = reader;
            reader->setDetachCB([weak_reader]() {
                if (auto strong_reader = weak_reader.lock()) {
                    // 防止循环引用
                    strong_reader->setReadCB(nullptr);
                }
            });
        };
        if (back_time_ms >= 0) {
            // 立即前向录制
            lam();
        } else {
            // 延时启动录制
            MultiMediaSourceMuxer::getOwnerPoller(MediaSource::NullMediaSource())->doDelayTask(-back_time_ms, [lam]() {
                lam();
                return 0;
            });
        }
    }

    return path;
#endif
}

// 此函数可能跨线程调用  [AUTO-TRANSLATED:e8c5f74d]
// This function may be called across threads
bool MultiMediaSourceMuxer::isRecording(Recorder::type type) {
    switch (type) {
        case Recorder::type_hls: return !!_hls;
        case Recorder::type_mp4: return !!_mp4;
        case Recorder::type_hls_fmp4: return !!_hls_fmp4;
        case Recorder::type_fmp4: return !!_fmp4;
        case Recorder::type_ts: return !!_ts;
        default: return false;
    }
}

void MultiMediaSourceMuxer::startSendRtp(const MediaSourceEvent::SendRtpArgs &args, const std::function<void(uint16_t, const toolkit::SockException &)> cb) {
#if defined(ENABLE_RTPPROXY)
    createGopCacheIfNeed();

    auto ring = _ring;
    auto ssrc = args.ssrc;
    auto ssrc_multi_send = args.ssrc_multi_send;
    auto tracks = getTracks(false);
    auto poller = getOwnerPoller(MediaSource::NullMediaSource());
    auto rtp_sender = std::make_shared<RtpSender>(poller);
    // es只能发送一个音频，其他方式发送全部音频
    // Only one audio can be sent in es mode, all the audios are sent in other modes
    auto first_audio_index = args.data_type == MediaSourceEvent::SendRtpArgs::kRtpES ? _first_audio_index : nullptr;

    weak_ptr<MultiMediaSourceMuxer> weak_self = shared_from_this();

    rtp_sender->setOnClose([weak_self, ssrc](const toolkit::SockException &ex) {
        if (auto strong_self = weak_self.lock()) {
            // 可能归属线程发生变更  [AUTO-TRANSLATED:2b379e30]
            // The owning thread may change
            strong_self->getOwnerPoller(MediaSource::NullMediaSource())->async([=]() {
                WarnL << "stream:" << strong_self->shortUrl() << " stop send rtp:" << ssrc << ", reason:" << ex;
                strong_self->_rtp_sender.erase(ssrc);
                NOTICE_EMIT(BroadcastSendRtpStoppedArgs, Broadcast::kBroadcastSendRtpStopped, *strong_self, ssrc, ex);
            });
        }
    });

    rtp_sender->startSend(*this, args, [ssrc,ssrc_multi_send, weak_self, rtp_sender, cb, tracks, ring, poller, first_audio_index](uint16_t local_port, const SockException &ex) mutable {
        cb(local_port, ex);
        auto strong_self = weak_self.lock();
        if (!strong_self || ex) {
            return;
        }

        for (auto &track : tracks) {
            rtp_sender->addTrack(track);
        }
        rtp_sender->addTrackCompleted();

        auto reader = ring->attach(poller);
        reader->setReadCB([rtp_sender, first_audio_index](const Frame::Ptr &frame) {
            if (first_audio_index && frame->getTrackType() == TrackAudio && frame->getIndex() != *first_audio_index) {
                return;
            }
            rtp_sender->inputFrame(frame);
        });

        // 可能归属线程发生变更  [AUTO-TRANSLATED:2b379e30]
        // The owning thread may change
        strong_self->getOwnerPoller(MediaSource::NullMediaSource())->async([=]() {
            if (strong_self->_closed) {
                // 关流时会清空，之后不能再登记。返回后即释放发送者，与关流时已登记的一样，不触发停止发送的事件
                // The senders are cleared by the closing, so do not record it after that. The sender is released after returning, without the event that
                // the sending is stopped, the same as those that are recorded when closing
                return;
            }
            if (!ssrc_multi_send) {
                strong_self->_rtp_sender.erase(ssrc);
            }
            std::weak_ptr<RtpSender> sender = rtp_sender;
            strong_self->_rtp_sender.emplace(ssrc, make_tuple(reader, sender));
        });
    });
#else
    cb(0, SockException(Err_other, "该功能未启用，编译时请打开ENABLE_RTPPROXY宏"));
#endif//ENABLE_RTPPROXY
}

bool MultiMediaSourceMuxer::stopSendRtp(const string &ssrc) {
#if defined(ENABLE_RTPPROXY)
    if (ssrc.empty()) {
        // 关闭全部  [AUTO-TRANSLATED:ffaadfda]
        // Close all
        auto size = _rtp_sender.size();
        _rtp_sender.clear();
        return size;
    }
    // 关闭特定的  [AUTO-TRANSLATED:2286322a]
    // Close specific
    return _rtp_sender.erase(ssrc);
#else
    return false;
#endif//ENABLE_RTPPROXY
}

MultiMediaSourceMuxer::RingType::RingReader::Ptr MultiMediaSourceMuxer::getFrameReader() {
    auto poller = getOwnerPoller(MediaSource::NullMediaSource());
    CHECK(poller->isCurrentThread());
    createGopCacheIfNeed();
    return _ring->attach(poller);
}

EventPoller::Ptr MultiMediaSourceMuxer::getOwnerPoller(MediaSource &sender) {
    while (true) {
        std::shared_ptr<MediaSourceEvent> listener;
        EventPoller::Ptr poller;
        EventPoller *last;
        std::shared_ptr<FramePacedSender> paced_sender;
        {
            std::lock_guard<std::mutex> lck(_mtx_listener);
            if (!_closed) {
                // 关流后归属线程不再变更，因为正在或即将在该线程清空，因此不再询问监听者
                // The owner thread is not changed any more after closing, because the objects are being cleared in it, or will be soon, so the listener is
                // not asked any more
                listener = _listener.lock();
            }
            if (!listener) {
                poller = _poller;
            }
            last = _poller.get();
            paced_sender = _paced_sender;
        }
        if (listener) {
            try {
                poller = listener->getOwnerPoller(sender);
            } catch (MediaSourceEvent::NotImplemented &) {
                // listener未重载getOwnerPoller  [AUTO-TRANSLATED:0ebf2e53]
                // Listener did not reload getOwnerPoller
            } catch (std::exception &ex) {
                // listener暂时无法确定归属线程，使用之前的归属线程，否则关流会中途失败且不会再执行一次
                // The listener can not tell its owner thread for now. Use the previous one, otherwise closing the stream would fail halfway, and it is
                // not executed again
                WarnL << "Exception occurred: " << ex.what();
            }
            if (!poller) {
                // 监听者没有归属线程，使用之前的
                // The listener has no owner thread, so use the previous one
                poller = lastOwnerPoller();
                last = poller.get();
            }
        }
        if (poller.get() == last) {
            if (paced_sender && poller->isCurrentThread()) {
                // 可能刚被其他线程变更为当前线程，返回后即可使用复用器，因此先等待之前的线程输出结束
                // Another thread may have just changed it to the current thread, which can use the muxer after this returns, so wait for the
                // output in the previous thread to finish first
                paced_sender->waitOutput();
            }
            return poller;
        }
        EventPoller::Ptr old;
        {
            std::lock_guard<std::mutex> lck(_mtx_listener);
            if (_closed || _listener.owner_before(listener) || listener.owner_before(_listener)) {
                // 询问期间已关流；或者监听者已被替换，不能用旧的结果覆盖新监听者的归属线程，因此重新询问
                // The stream has been closed while the listener was asked, or the listener has been replaced. Its answer must not overwrite the owner
                // thread of the new listener, so ask again
                continue;
            }
            old = _poller;
            _poller = poller;
            // 询问期间可能刚创建
            // It may have just been created while the listener was asked
            paced_sender = _paced_sender;
        }
        if (paced_sender) {
            // 多个线程可能先后变更归属线程，因此重置时再读取一次，而不是使用本次的结果
            // The owner thread may be changed by several threads one after the other, so read it again when resetting, instead of using this result
            paced_sender->resetTimer();
        }
        WarnL << "OwnerPoller changed " << old->getThreadName() << " -> " << poller->getThreadName() << " : " << _tuple.shortUrl();
        return poller;
    }
}

EventPoller::Ptr MultiMediaSourceMuxer::lastOwnerPoller() const {
    std::lock_guard<std::mutex> lck(_mtx_listener);
    return _poller;
}

std::vector<MediaSource::Ptr> MultiMediaSourceMuxer::getSources() const {
    std::vector<MediaSource::Ptr> ret, last;
    auto origin = dynamic_pointer_cast<MediaSource>(_track_listener.lock());
    // 推流端只检查自己协议的名字，因此可以推流的协议最后才注销，以免新的推流端被接受后，因为其他协议的名字还被占用而注册失败
    // A publisher only checks the name of its own protocol, so the protocols that can be published with are unregistered last. Otherwise a new publisher
    // would be accepted, and then fail to register because the names of the other protocols are still in use
    for (auto schema : { FMP4_SCHEMA, TS_SCHEMA, HLS_SCHEMA, HLS_FMP4_SCHEMA, RTMP_SCHEMA, RTSP_SCHEMA }) {
        // 目前推流所用的协议是最后一个，因为重新推流时最常用同一协议
        // The protocol of the current publisher is the last one, because the stream is usually published again with the same protocol
        auto &list = origin && origin->getSchema() == schema ? last : ret;
        // 直接代理的源不经过本对象，仍使用替换前的名字
        // The source that is proxied directly does not pass through this object, so it still uses the name before being replaced
        for (auto &stream : std::set<std::string> { _tuple.stream, _origin_stream }) {
            auto src = MediaSource::find(schema, _tuple.vhost, _tuple.app, stream);
            try {
                if (src && src->getMuxer().get() == this) {
                    list.emplace_back(std::move(src));
                }
            } catch (std::exception &) {
                // 同名的另一个源，其监听者已释放
                // Another source with the same name, whose listener has been released
            }
        }
    }
    // 推流端的源不一定已注册，但在注销完之前都不能释放，否则同时关流的其他线程不知道推流协议
    // The source of the publisher may not be registered, but it must not be released before all of them are unregistered, otherwise another thread that
    // closes the stream at the same time does not know the protocol of the publisher
    last.emplace_back(std::move(origin));
    ret.insert(ret.end(), last.begin(), last.end());
    return ret;
}

void MultiMediaSourceMuxer::unregistSources(const std::vector<MediaSource::Ptr> &sources) {
    for (auto &src : sources) {
        try {
            if (src) {
                src->unregist();
            }
        } catch (std::exception &ex) {
            WarnL << "Exception occurred: " << ex.what();
        }
    }
}

template <typename T>
static void forbidRegist(const std::shared_ptr<T> &muxer) {
    if (muxer) {
        muxer->getMediaSource()->forbidRegist();
    }
}

bool MultiMediaSourceMuxer::close(MediaSource &sender) {
    EventPoller::Ptr poller;
    std::weak_ptr<MediaSourceEvent> listener;
    std::shared_ptr<FramePacedSender> paced_sender;
    std::shared_ptr<std::shared_ptr<void>> retained;
    while (true) {
        // 每次使用新的变量，这样之前的监听者的弱引用不会在持锁时释放
        // A new variable is used each time, so the weak reference of the previous listener is not released when it is locked
        std::weak_ptr<MediaSourceEvent> current;
        {
            std::lock_guard<std::mutex> lck(_mtx_listener);
            current = _listener;
        }
        poller = getOwnerPoller(sender);
        std::unique_lock<std::mutex> lck(_mtx_listener);
        if (_closed) {
            // 已经关流，不重复通知监听者。另一个线程可能还没有注销完，因此返回前同样要注销所有协议
            // It has been closed, do not tell the listener again. The other thread may not have unregistered all protocols yet, so unregister them
            // before returning here, too
            lck.unlock();
            unregistSources(getSources());
            return true;
        }
        if (poller != _poller || _listener.owner_before(current) || current.owner_before(_listener)) {
            // 查询期间被另一个推流端接管，由它的线程关流
            // Another publisher has taken over during the query, so close it in the thread of that publisher
            continue;
        }
        // 归属线程和需要通知的监听者从此固定。如果推流端刚取得所有权、还没有设置监听者，它设置后会发现已关流，不会继续推流
        // The owner thread and the listener to be told are fixed from now on. If a publisher has just got the ownership and not set the listener yet,
        // it finds that the stream is closed after setting it, and does not continue publishing
        _closed = true;
        listener = current;
        paced_sender = _paced_sender;
        retained = _retained.lock();
        break;
    }

    // 监听者和以下对象都在归属线程使用，必须在归属线程关闭和清空；当前线程可能不是归属线程，例如刚被另一个线程的推流端接管
    // The listener and the following objects are used in the owner thread, so they must be closed and cleared in it; the current thread
    // may not be the owner thread, e.g. when a publisher in another thread has just taken over
    auto strong_self = shared_from_this();
    MediaSource::Ptr strong_sender;
    try {
        strong_sender = sender.shared_from_this();
    } catch (std::bad_weak_ptr &) {
        // sender正在析构，例如在其注销事件里关流
        // The sender is being destroyed, e.g. the stream is closed in its unregistration event
    }
    if (!poller->isCurrentThread()) {
        // 返回后可能立即创建同名的流，因此先注销所有协议，否则新流会因为协议已存在而注册失败
        // A stream with the same name may be created right after returning, so unregister all protocols first, otherwise the new stream fails
        // to register them because they already exist
        unregistSources(getSources());
    }
    poller->async([strong_self, strong_sender, listener, paced_sender, retained]() {
        if (paced_sender) {
            // 归属线程可能刚变更为当前线程，因此先等待之前的线程输出结束
            // The owner thread may have just been changed to the current one, so wait for the output in the previous thread to finish first
            paced_sender->waitOutput();
        }
        // 监听者被通知后可能立即释放源，因此先取出并持有，注销后才释放。源在注销前不再被引用时，如果同名的新流刚好注册，它的注销事件会丢失
        // The listener may release a source as soon as it is told, so get and hold them first, and release them after they are unregistered. If a source is
        // not referenced any more before that, its unregistration event is lost in case a new stream with the same name is registered at that moment
        auto sources = strong_self->getSources();
        try {
            if (auto strong_listener = listener.lock()) {
                strong_listener->close(strong_sender ? *strong_sender : MediaSource::NullMediaSource());
            }
        } catch (std::exception &ex) {
            // 已标记为关流，不会再执行一次，因此监听者抛异常时仍要清空
            // It is marked as closed and this is not executed again, so the objects are still cleared if the listener throws an exception
            WarnL << "Exception occurred: " << ex.what();
        }
        unregistSources(sources);
        // 以下协议在析构时会写入缓存的数据，如果尚未注册则会在那时注册，可能与返回后创建的同名流冲突；fmp4在写入数据前就已注册
        // The following protocols write their cached data when they are destroyed. If they are not registered yet, they would be registered at
        // that time, which may conflict with a stream with the same name that is created after returning. fmp4 is registered before writing any
        // data
        forbidRegist(strong_self->_rtmp);
        forbidRegist(strong_self->_rtsp);
        forbidRegist(strong_self->_ts);
        forbidRegist(strong_self->_hls);
        forbidRegist(strong_self->_hls_fmp4);
        strong_self->_rtmp = nullptr;
        strong_self->_rtsp = nullptr;
        strong_self->_fmp4 = nullptr;
        strong_self->_ts = nullptr;
        strong_self->_mp4 = nullptr;
        strong_self->_hls = nullptr;
        strong_self->_hls_fmp4 = nullptr;
#if defined(ENABLE_RTPPROXY)
        strong_self->_rtp_sender.clear();
#endif // ENABLE_RTPPROXY
        // 推流端断开后保留的媒体源也要释放，否则观看它的播放器会一直等到保留到期
        // The source kept after the publisher is disconnected is also released, otherwise its viewers would wait until the time is up
        if (retained) {
            retained->reset();
        }
    });
    return true;
}

void MultiMediaSourceMuxer::retainSource(const EventPoller::Ptr &poller, uint32_t ms) {
    std::shared_ptr<void> src = _track_listener.lock();
    std::shared_ptr<std::shared_ptr<void>> retained;
    {
        std::lock_guard<std::mutex> lck(_mtx_listener);
        if (_closed) {
            return;
        }
        // 多次断开时共用，全部到期后才释放
        // It is shared if the publisher is disconnected several times, and released after the time of all of them is up
        retained = _retained.lock();
        if (!retained) {
            _retained = retained = std::make_shared<std::shared_ptr<void>>(std::move(src));
        }
    }
    poller->doDelayTask(ms, [retained]() { return 0; });
}

std::shared_ptr<MultiMediaSourceMuxer> MultiMediaSourceMuxer::getMuxer(MediaSource &sender) const {
    return const_cast<MultiMediaSourceMuxer*>(this)->shared_from_this();
}

bool MultiMediaSourceMuxer::onTrackReady(const Track::Ptr &track) {
    bool ret = false;
    if (_rtmp) {
        ret = _rtmp->addTrack(track) ? true : ret;
    }
    if (_rtsp) {
        ret = _rtsp->addTrack(track) ? true : ret;
    }
    if (_ts) {
        ret = _ts->addTrack(track) ? true : ret;
    }
    if (_fmp4) {
        ret = _fmp4->addTrack(track) ? true : ret;
    }
    if (_hls) {
        ret = _hls->addTrack(track) ? true : ret;
    }
    if (_hls_fmp4) {
        ret = _hls_fmp4->addTrack(track) ? true : ret;
    }
    if (_mp4) {
        ret = _mp4->addTrack(track) ? true : ret;
    }
    if (_delegate) {
        _delegate->addTrack(track);
    }
    return ret;
}

void MultiMediaSourceMuxer::onAllTrackReady() {
    CHECK(!_create_in_poller || getOwnerPoller(MediaSource::NullMediaSource())->isCurrentThread());

    if (_option.paced_sender_ms && !_paced_sender) {
        std::weak_ptr<MultiMediaSourceMuxer> weak_self = shared_from_this();
        auto get_poller = [weak_self]() {
            auto strong_self = weak_self.lock();
            return strong_self ? strong_self->lastOwnerPoller() : nullptr;
        };
        auto paced_sender = std::make_shared<FramePacedSender>(_option.paced_sender_ms, get_poller, [weak_self](const Frame::Ptr &frame) {
            if (auto strong_self = weak_self.lock()) {
                strong_self->onTrackFrame_l(frame);
            }
        });
        // 其他线程可能正在变更归属线程。轨道重新就绪时不再创建，因此其他线程不会持有旧的
        // Another thread may be changing the owner thread. It is not created again when the tracks become ready again, so no other thread holds an old one
        std::lock_guard<std::mutex> lck(_mtx_listener);
        _paced_sender = std::move(paced_sender);
    }

    // 监听者不变，不要重新设置，否则可能覆盖其他线程刚设置的
    // The listener is not changed, so do not set it again, otherwise the one just set by another thread may be overwritten
    interceptEvents();

    if (_rtmp) {
        _rtmp->addTrackCompleted();
    }
    if (_rtsp) {
        _rtsp->addTrackCompleted();
    }
    if (_ts) {
        _ts->addTrackCompleted();
    }
    if (_mp4) {
        _mp4->addTrackCompleted();
    }
    if (_fmp4) {
        _fmp4->addTrackCompleted();
    }
    if (_hls) {
        _hls->addTrackCompleted();
    }
    if (_hls_fmp4) {
        _hls_fmp4->addTrackCompleted();
    }

    auto listener = _track_listener.lock();
    if (listener) {
        listener->onAllTrackReady();
    }

#if defined(ENABLE_RTPPROXY)
    auto audio = getTrack(TrackAudio);
    *_first_audio_index = audio ? audio->getIndex() : -1;
#endif // ENABLE_RTPPROXY

    createGopCacheIfNeed();

    // 重连后track可能变化，因此重新同步，并从之前最大的时间戳(包括系统时间戳的计时)继续
    // The tracks may change after reconnection, so they are synchronized again and continue from the previous maximum timestamp, including
    // the timing of the system timestamp
    std::unordered_map<int, Stamp> last_stamps;
    last_stamps.swap(_stamps);
    Stamp init_stamp;
    auto last = &init_stamp;
    for (auto &pr : last_stamps) {
        if (pr.second.getRelativeStamp() >= last->getRelativeStamp()) {
            last = &pr.second;
        }
    }
    StampSync stamp_sync;
    for (auto &track : getTracks(false)) {
        auto &stamp = _stamps.emplace(track->getIndex(), *last).first->second;
        stamp.reset();
        // 点播  [AUTO-TRANSLATED:f0b0f74a]
        // On-demand
        stamp.setPlayBack(_dur_sec > 0.01);
        stamp.setRelativeStamp(last->getRelativeStamp());
        stamp_sync.addTrack(track->getTrackType() == TrackVideo, stamp);
    }
    if (_delegate) {
        _delegate->addTrackCompleted();
    }
    InfoL << "stream: " << shortUrl() << " , codec info: " << getTrackInfoStr(this);
}

void MultiMediaSourceMuxer::createGopCacheIfNeed() {
    if (_ring) {
        return;
    }
    GET_CONFIG(size_t, gop_cache, RtpProxy::kGopCache);
    weak_ptr<MultiMediaSourceMuxer> weak_self = shared_from_this();
    auto src = std::make_shared<MediaSourceForMuxer>(weak_self.lock());
    _ring = std::make_shared<RingType>(1024, [weak_self, src](int size) {
        if (auto strong_self = weak_self.lock()) {
            // 切换到归属线程  [AUTO-TRANSLATED:abcf859b]
            // Switch to the owning thread
            strong_self->getOwnerPoller(MediaSource::NullMediaSource())->async([=]() {
                strong_self->onReaderChanged(*src, strong_self->totalReaderCount());
            });
        }
    }, std::max<size_t>(gop_cache, 1));
}

void MultiMediaSourceMuxer::resetTracks() {
    if (_paced_sender) {
        // 缓存的帧属于之前的轨道，必须在重置封装器之前输出
        // The cached frames belong to the previous tracks, so they must be output before the muxers are reset
        _paced_sender->reset();
    }
    MediaSink::resetTracks();

    if (_rtmp) {
        _rtmp->resetTracks();
    }
    if (_rtsp) {
        _rtsp->resetTracks();
    }
    if (_ts) {
        _ts->resetTracks();
    }
    if (_fmp4) {
        _fmp4->resetTracks();
    }
    if (_hls_fmp4) {
        _hls_fmp4->resetTracks();
    }
    if (_hls) {
        _hls->resetTracks();
    }
    if (_mp4) {
        _mp4->resetTracks();
    }
}

void MultiMediaSourceMuxer::addProbe(uint32_t probe_ms, const std::function<void(const std::list<FrameInfo> &info_list)> &cb) {
    CHECK(getOwnerPoller(MediaSource::NullMediaSource())->isCurrentThread());
    auto info_list = std::make_shared<std::list<FrameInfo>>();
    Ticker ticker;
    _on_frame = [info_list, ticker](const Frame::Ptr &frame) mutable {
        FrameInfo info;
        info.codec_id = frame->getCodecId();
        info.dts = frame->dts();
        info.pts = frame->pts();
        info.recv_stamp = ticker.createdTime();
        info.frame_size = frame->size();
        info.index = frame->getIndex();
        info.key_frame = frame->keyFrame();
        info.config_frame = frame->configFrame();
        info_list->emplace_back(info);
    };
    std::weak_ptr<MultiMediaSourceMuxer> weak_self = shared_from_this();
    getOwnerPoller(MediaSource::NullMediaSource())->doDelayTask(probe_ms, [weak_self, cb, info_list]() {
        if (auto strong_self = weak_self.lock()) {
            strong_self->_on_frame = nullptr;
        }
        cb(*info_list);
        return 0;
    });
}

bool MultiMediaSourceMuxer::onTrackFrame(const Frame::Ptr &frame_in) {
    if (_on_frame) {
        _on_frame(frame_in);
    }
    auto frame = frame_in;
    if (_option.modify_stamp != ProtocolOption::kModifyStampOff) {
        // 时间戳不采用原始的绝对时间戳  [AUTO-TRANSLATED:8beb3bf7]
        // Timestamp does not use the original absolute timestamp
        frame = std::make_shared<FrameStamp>(frame, _stamps[frame->getIndex()], _option.modify_stamp);
    }
    return _paced_sender ? _paced_sender->inputFrame(frame) : onTrackFrame_l(frame);
}

bool MultiMediaSourceMuxer::onTrackFrame_l(const Frame::Ptr &frame_in) {
    auto frame = frame_in;
    bool ret = false;
    if (_rtmp) {
        ret = _rtmp->inputFrame(frame) ? true : ret;
    }
    if (_rtsp) {
        ret = _rtsp->inputFrame(frame) ? true : ret;
    }
    if (_ts) {
        ret = _ts->inputFrame(frame) ? true : ret;
    }

    if (_hls) {
        ret = _hls->inputFrame(frame) ? true : ret;
    }

    if (_hls_fmp4) {
        ret = _hls_fmp4->inputFrame(frame) ? true : ret;
    }

    if (_mp4) {
        ret = _mp4->inputFrame(frame) ? true : ret;
    }
    if (_fmp4) {
        ret = _fmp4->inputFrame(frame) ? true : ret;
    }
    if (_delegate) {
        _delegate->inputFrame(frame);
    }
    if (_ring) {
        // 此场景由于直接转发，可能存在切换线程引起的数据被缓存在管道，所以需要CacheAbleFrame  [AUTO-TRANSLATED:528afbb7]
        // In this scenario, due to direct forwarding, there may be data cached in the pipeline due to thread switching, so CacheAbleFrame is needed
        frame = Frame::getCacheAbleFrame(frame);
        if (frame->getTrackType() == TrackVideo) {
            // 视频时，遇到第一帧配置帧或关键帧则标记为gop开始处  [AUTO-TRANSLATED:66247aa8]
            // When it is a video, if the first frame configuration frame or key frame is encountered, it is marked as the beginning of the GOP
            auto video_key_pos = frame->keyFrame() || frame->configFrame();
            _ring->write(frame, video_key_pos && !_video_key_pos);
            if (!frame->dropAble()) {
                _video_key_pos = video_key_pos;
            }
        } else {
            // 没有视频时，设置is_key为true，目的是关闭gop缓存  [AUTO-TRANSLATED:f3223755]
            // When there is no video, set is_key to true to disable gop caching
            _ring->write(frame, !haveVideo());
        }
    }
    return ret;
}

bool MultiMediaSourceMuxer::isEnabled(){
    GET_CONFIG(uint32_t, stream_none_reader_delay_ms, General::kStreamNoneReaderDelayMS);
    if (!_is_enable || _last_check.elapsedTime() > stream_none_reader_delay_ms) {
        // 无人观看时，每次检查是否真的无人观看  [AUTO-TRANSLATED:48bc59c6]
        // When no one is watching, check each time if there is really no one watching
        // 有人观看时，则延迟一定时间检查一遍是否无人观看了(节省性能)  [AUTO-TRANSLATED:a7dfddc4]
        // When someone is watching, check again after a certain delay to see if no one is watching (save performance)
        _is_enable = (_rtmp ? _rtmp->isEnabled() : false) ||
                     (_rtsp ? _rtsp->isEnabled() : false) ||
                     (_ts ? _ts->isEnabled() : false) ||
                     (_fmp4 ? _fmp4->isEnabled() : false) ||
                     (_ring ? (bool)_ring->readerCount() : false)  ||
                     (_hls ? _hls->isEnabled() : false) ||
                     (_hls_fmp4 ? _hls_fmp4->isEnabled() : false) ||
                     _mp4;

        if (_is_enable) {
            // 无人观看时，不刷新计时器,因为无人观看时每次都会检查一遍，所以刷新计数器无意义且浪费cpu  [AUTO-TRANSLATED:03ab47cf]
            // When no one is watching, do not refresh the timer, because each time no one is watching, it will be checked, so refreshing the counter is meaningless and wastes cpu
            _last_check.resetTime();
        }
    }
    return _is_enable;
}

}//namespace mediakit
