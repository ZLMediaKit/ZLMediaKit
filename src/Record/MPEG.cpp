/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#include <assert.h>
#include "MPEG.h"

#if defined(ENABLE_HLS) || defined(ENABLE_RTPPROXY)

#include "mpeg-ts.h"
#include "mpeg-muxer.h"
#ifdef ENABLE_RUST_PARSER
#include "zlm_ffi.h"
#endif

using namespace toolkit;

namespace mediakit {

MpegMuxer::MpegMuxer(bool is_ps) {
    _is_ps = is_ps;
    createContext();
    _buffer_pool.setSize(64);
}

MpegMuxer::~MpegMuxer() {
    releaseContext();
}

int MpegMuxer::addStream(int mpeg_id) {
    // msvc在/EHsc下假定extern "C"函数不抛异常，会把下面的catch优化掉，因此通过volatile函数指针调用
    // With /EHsc msvc assumes that extern "C" functions never throw and optimizes the catch below away, so call it through a volatile pointer
    decltype(&mpeg_muxer_add_stream) volatile add_stream = &mpeg_muxer_add_stream;
    try {
        auto id = add_stream((::mpeg_muxer_t *)_context, mpeg_id, nullptr, 0);
#ifdef ENABLE_RUST_PARSER
        // libmpeg owns PID allocation and track limits. A program must use just one packetizer.
        if (_rust_ts && id >= 0 && zlm_mpeg_ts_add(_rust_ts, id, mpeg_id) != 0) {
            zlm_mpeg_ts_destroy(_rust_ts);
            _rust_ts = nullptr;
        }
#endif
        return id;
    } catch (const AssertFailedException &ex) {
        // track数超过封装器上限时会触发断言，此时只忽略该track，不影响其他track
        // The muxer asserts when there are too many tracks; only ignore this one and keep the others working
        WarnL << ex.what();
        return -1;
    }
}

bool MpegMuxer::addTrack(const Track::Ptr &track) {
    if (_tracks.find(track->getIndex()) != _tracks.end()) {
        // 录制可能在所有track就绪前开始，此时已添加的track就绪后会再次添加，忽略之，否则会多出一个没有数据的track
        // The recording may start before all the tracks are ready, then the track already added is added again once it is ready, ignore it,
        // otherwise there is an extra track without data
        return false;
    }

    auto mpeg_id = getMpegIdByCodec(track->getCodecId());
    if (mpeg_id == PSI_STREAM_RESERVED) {
        WarnL << "Unsupported codec: " << track->getCodecName();
        return false;
    }

    auto is_video = track->getTrackType() == TrackVideo;
    auto track_id = addStream(mpeg_id);
    if (track_id < 0 && is_video && !_have_video) {
        // 封装器已被音频占满，重建封装器优先添加视频，再按index依次加回音频，放不下的忽略
        // The muxer is full of audio; rebuild it with the video first, then add the audio back by index and ignore the rest
        decltype(_tracks) tracks;
        tracks.swap(_tracks);
        releaseContext();
        createContext();
        tracks.swap(_tracks);
        track_id = addStream(mpeg_id);
        for (auto it = _tracks.begin(); it != _tracks.end();) {
            it->second.track_id = addStream(it->second.mpeg_id);
            it = it->second.track_id < 0 ? _tracks.erase(it) : std::next(it);
        }
    }
    if (track_id < 0) {
        WarnL << "Add track to mpeg muxer failed, ignored: " << track->getCodecName();
        return false;
    }

    _have_video = is_video || _have_video;
    auto &ref = _tracks[track->getIndex()];
    ref.track_id = track_id;
    ref.mpeg_id = mpeg_id;
    return true;
}

bool MpegMuxer::inputFrame(const Frame::Ptr &frame) {
    auto it = _tracks.find(frame->getIndex());
    if (it == _tracks.end()) {
        return false;
    }
    auto &track = it->second;
    _key_pos = !_have_video;
    switch (frame->getCodecId()) {
        case CodecH264:
        case CodecH265: {
            // 这里的代码逻辑是让SPS、PPS、IDR这些时间戳相同的帧打包到一起当做一个帧处理，  [AUTO-TRANSLATED:edf57c32]
            // The code logic here is to package frames with the same timestamp, such as SPS, PPS, and IDR, together as one frame.
            return track.merger.inputFrame(frame, [this, &track](uint64_t dts, uint64_t pts, const Buffer::Ptr &buffer, bool have_idr) {
                _key_pos = have_idr;
                // 取视频时间戳为TS的时间戳  [AUTO-TRANSLATED:5ff7796d]
                // Take the video timestamp as the TS timestamp.
                _timestamp = dts;
                writeFrame(track.track_id, have_idr, pts, dts, *buffer);
            });
        }

        case CodecAAC: {
            CHECK(frame->prefixSize(), "Mpeg muxer required aac frame with adts header");
        }

        default: {
            if (!_have_video) {
                // 没有视频时，才以音频时间戳为TS的时间戳  [AUTO-TRANSLATED:17cef4f7]
                // When there is no video, use the audio timestamp as the TS timestamp.
                _timestamp = frame->dts();
            }

            if (frame->getTrackType() == TrackType::TrackVideo) {
                _key_pos = frame->keyFrame();
                _timestamp = frame->dts();
            }
            writeFrame(track.track_id, frame->keyFrame(), frame->pts(), frame->dts(), *frame);
            return true;
        }
    }
}

void MpegMuxer::writeFrame(int track_id, bool key, uint64_t pts, uint64_t dts, const Buffer &buffer) {
    _max_cache_size = 512 + 1.2 * buffer.size();
#ifdef ENABLE_RUST_PARSER
    if (_rust_ts) {
        auto out = _buffer_pool.obtain2();
        out->setCapacity(_max_cache_size);
        // Preserve the original whole-packet callback boundaries for short frames with tables.
        const auto batch = out->getCapacity() / 188 * 188;
        auto bound = zlm_mpeg_ts_bound(buffer.size());
        if (bound > out->getCapacity()) {
            out->setCapacity(bound);
        }
        size_t written = 0;
        auto rc = zlm_mpeg_ts_write(_rust_ts, track_id, reinterpret_cast<const uint8_t *>(buffer.data()), buffer.size(),
                                    pts * 90LL, dts * 90LL, key, reinterpret_cast<uint8_t *>(out->data()), out->getCapacity(), &written);
        CHECK(rc == 0, "MPEG-TS packetization failed", rc);
        out->setSize(written);
        if (written > batch) {
            for (size_t offset = 0; offset < written; offset += batch) {
                onWrite(std::make_shared<BufferOffset<BufferRaw::Ptr>>(out, offset, MIN(batch, written - offset)), _timestamp, _key_pos);
                _key_pos = false;
            }
            return;
        }
        if (written) {
            _current_buffer = std::move(out);
        }
        flushCache();
        return;
    }
#endif
    mpeg_muxer_input((::mpeg_muxer_t *)_context, track_id, key ? 0x0001 : 0, pts * 90LL, dts * 90LL, buffer.data(), buffer.size());
    flushCache();
}

void MpegMuxer::resetTracks() {
    _have_video = false;
    // 通知片段中断  [AUTO-TRANSLATED:ed3d87ba]
    // Notify fragment interruption.
    onWrite(nullptr, _timestamp, false);
    releaseContext();
    createContext();
}

void MpegMuxer::createContext() {
    static mpeg_muxer_func_t func = {
            /*alloc*/
            [](void *param, size_t bytes) {
                MpegMuxer *thiz = (MpegMuxer *)param;
                if (!thiz->_current_buffer
                    || thiz->_current_buffer->size() + bytes > thiz->_current_buffer->getCapacity()) {
                    if (thiz->_current_buffer) {
                        thiz->flushCache();
                    }
                    thiz->_current_buffer = thiz->_buffer_pool.obtain2();
                    thiz->_current_buffer->setSize(0);
                    thiz->_current_buffer->setCapacity(MAX(thiz->_max_cache_size, bytes));
                }
                return (void *)(thiz->_current_buffer->data() + thiz->_current_buffer->size());
            },
            /*free*/
            [](void *param, void *packet) {
                // 什么也不做  [AUTO-TRANSLATED:e2f8de75]
                // Do nothing.
            },
            /*wtite*/
            [](void *param, int stream, void *packet, size_t bytes) {
                MpegMuxer *thiz = (MpegMuxer *) param;
                thiz->onWrite_l(packet, bytes);
                return 0;
            }
    };
    if (_context == nullptr) {
        _context = (struct mpeg_muxer_t *)mpeg_muxer_create(_is_ps, &func, this);
#ifdef ENABLE_RUST_PARSER
        if (!_is_ps) {
            _rust_ts = zlm_mpeg_ts_create();
        }
#endif
    }
}

void MpegMuxer::onWrite_l(const void *packet, size_t bytes) {
    assert(_current_buffer && _current_buffer->data() + _current_buffer->size() == packet);
    _current_buffer->setSize(_current_buffer->size() + bytes);
}

void MpegMuxer::flushCache() {
    onWrite(std::move(_current_buffer), _timestamp, _key_pos);
    _key_pos = false;
}

void MpegMuxer::releaseContext() {
#ifdef ENABLE_RUST_PARSER
    zlm_mpeg_ts_destroy(_rust_ts);
    _rust_ts = nullptr;
#endif
    if (_context) {
        mpeg_muxer_destroy((::mpeg_muxer_t *)_context);
        _context = nullptr;
    }
    _tracks.clear();
}

void MpegMuxer::flush() {
    for (auto &pr : _tracks) {
        pr.second.merger.flush();
    }
}

}//mediakit

#endif
