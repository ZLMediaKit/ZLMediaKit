/*
 * Copyright (c) 2020 The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#ifndef HTTP_HLSPLAYER_H
#define HTTP_HLSPLAYER_H

#include "Player/PlayerBase.h"
#include "HttpTSPlayer.h"
#include "HlsParser.h"
#include "Rtp/TSDecoder.h"

#define MIN_TIMEOUT_MULTIPLE 2
#define MAX_TIMEOUT_MULTIPLE 5
#define MAX_TRY_FETCH_INDEX_TIMES 5
#define MAX_TS_DOWNLOAD_FAILED_COUNT 10

namespace mediakit {

class HlsDemuxer : public MediaSinkInterface , public TrackSource, public std::enable_shared_from_this<HlsDemuxer> {
public:
    ~HlsDemuxer() override { _timer = nullptr; }

    void start(const toolkit::EventPoller::Ptr &poller, TrackListener *listener);
    bool inputFrame(const Frame::Ptr &frame) override;
    bool addTrack(const Track::Ptr &track) override { return _delegate.addTrack(track); }
    void addTrackCompleted() override { _delegate.addTrackCompleted(); }
    void resetTracks() override { ((MediaSink &)_delegate).resetTracks(); _audio_index = -1; }
    std::vector<Track::Ptr> getTracks(bool ready = true) const override { return _delegate.getTracks(ready); }
    // 返回已进入媒体消费链的 frame 数，用于 HTTP-TS 输入健康检查。
    // Return the number of frames entering the media pipeline for HTTP-TS health checks.
    uint64_t getInputFrameCount() const { return _input_frame_count; }
    void pushTask(std::function<void()> task);

private:
    void onTick();
    int64_t getBufferMS();
    int64_t getPlayPosition();
    void setPlayPosition(int64_t pos);

private:
    int64_t _ticker_offset = 0;
    toolkit::Ticker _ticker;
    toolkit::Timer::Ptr _timer;
    MediaSinkDelegate _delegate;
    std::deque<std::pair<int64_t, std::function<void()> > > _frame_cache;
    uint64_t _input_frame_count = 0;
    // 就绪前首个有数据的音频及其首帧时间戳
    // The first audio with data before it is ready, and the timestamp of its first frame
    int _audio_index = -1;
    uint64_t _audio_stamp = 0;
};

class HlsPlayer: public  HttpClientImp, public PlayerBase, public HlsParser {
public:
    HlsPlayer(const toolkit::EventPoller::Ptr &poller);

    /**
     * 开始播放
     * start play
     * Start playing
     * start play
     
     * [AUTO-TRANSLATED:03d41cf7]
     */
    void play(const std::string &url) override;

    /**
     * 停止播放
     * stop play
     * Stop playing
     * stop play
     
     * [AUTO-TRANSLATED:88068dac]
     */
    void teardown() override;

    size_t getRecvSpeed() override;
    size_t getRecvTotalBytes() override;

protected:
    /**
     * 收到ts包
     * Received ts package
     * @param data ts数据负载 ts data payload
     * @param len ts包长度 ts package length
     * Received ts package
     * Received ts package
     * @param data ts data payload
     * @param len ts package length
     
     * [AUTO-TRANSLATED:159a6559]
     */
    virtual void onPacket(const char *data, size_t len) = 0;
    // TS 切片下载失败通知；派生类可清理该切片遗留的输入状态。
    // Notify derived classes to clear input state left by a failed TS segment.
    virtual void onSegmentDownloadFailed(const toolkit::SockException &ex) {}

private:
    bool onParsed(bool is_m3u8_inner, int64_t sequence, const map<int, ts_segment> &ts_map) override;
    void onResponseHeader(const std::string &status, const HttpHeader &headers) override;
    void onResponseBody(const char *buf, size_t size) override;
    void onResponseCompleted(const toolkit::SockException &e) override;
    bool onRedirectUrl(const std::string &url, bool temporary) override;

private:
    // 跟随主播放列表时使用的内部播放入口，不重置主播放列表深度
    // Internal play entry used when following a master playlist; it does not reset the master depth.
    void play_l(const std::string &url);
    void playDelay(float delay_sec = 0);
    float delaySecond();
    void fetchSegment();
    void teardown_l(const toolkit::SockException &ex);
    void fetchIndexFile();

private:
    struct UrlComp {
        // url忽略？后面的参数  [AUTO-TRANSLATED:788784c3]
        // url ignore? parameters after
        // Ignore the parameters after the url?
        bool operator()(const std::string& __x, const std::string& __y) const {
            return toolkit::split(__x,"?")[0] < toolkit::split(__y,"?")[0];
        }
    };

private:
    bool _play_result = false;
    int64_t _last_sequence = -1;
    std::string _m3u8;
    std::string _play_url;
    toolkit::Timer::Ptr _timer;
    toolkit::Timer::Ptr _timer_ts;
    toolkit::Ticker _wait_index_update_ticker;
    std::list<ts_segment> _ts_list;
    std::list<std::string> _ts_url_sort;
    std::set<std::string, UrlComp> _ts_url_cache;
    HttpTSPlayer::Ptr _http_ts_player;
    int _timeout_multiple = MIN_TIMEOUT_MULTIPLE;
    int _try_fetch_index_times = 0;
    int _ts_download_failed_count = 0;
    // RFC 8216 reload interval depends on whether the last media sequence
    // changed. We intentionally keep this lightweight and only track the
    // sequence number for live playlist refresh timing.
    bool _playlist_reload_changed = true;
    // RFC 8216 Section 4.3.4.2: master playlist URIs must resolve to media
    // playlists. Only one master -> media hop is allowed; the depth stays at 1
    // after following a master, so nested or cyclic masters (including a media
    // playlist that later turns back into a master on refresh) are rejected
    // instead of spinning in a zero-delay fetch loop.
    int _master_depth = 0;
    // 解析失败原因，由 onParsed() 写入、onResponseCompleted() 读取，
    // 避免异常从 parse()/onResponseCompleted() 穿透到网络回调。
    // Parse failure reason written by onParsed() and read by onResponseCompleted()
    // so exceptions do not escape parse()/onResponseCompleted() into network callbacks.
    std::string _parse_err_msg;

protected:
    size_t _recvtotalbytes = 0;
};

class HlsPlayerImp final: public PlayerImp<HlsPlayer, PlayerBase>, private TrackListener {
public:
    using Ptr = std::shared_ptr<HlsPlayerImp>;
    HlsPlayerImp(const toolkit::EventPoller::Ptr &poller = nullptr);
    size_t getRecvSpeed() override;
    size_t getRecvTotalBytes() override;

private:
    //// HlsPlayer override////
    void onPacket(const char *data, size_t len) override;
    void onSegmentDownloadFailed(const toolkit::SockException &ex) override;

private:
    //// PlayerBase override////
    void onPlayResult(const toolkit::SockException &ex) override;
    std::vector<Track::Ptr> getTracks(bool ready = true) const override;
    void onShutdown(const toolkit::SockException &ex) override;

private:
    //// TrackListener override////
    bool addTrack(const Track::Ptr &track) override { return true; };
    void addTrackCompleted() override;

private:
    DecoderImp::Ptr _decoder;
    MediaSinkInterface::Ptr _demuxer;
};

}//namespace mediakit 
#endif //HTTP_HLSPLAYER_H
