#include "MP3Frame.h"
#include "MP3Rtp.h"
#define MPEG12_HEADER_LEN 4

namespace mediakit {

static bool findNextMP3Frame(const char *data, size_t size, size_t offset, const MP3FrameInfo &current, bool allow_single, size_t &frame_size);

//MPEG Audio-specific header
/*
 0               1               2               3
 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|             MBZ               |            Frag_offset        |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
*/
    

MP3RtpEncoder::MP3RtpEncoder(int sample_rate, int channels, int sample_bit) {
    _sample_rate = sample_rate;
    _channels = channels;
    _sample_bit = sample_bit;
}

void MP3RtpEncoder::outputRtp(const char *data, size_t len, size_t offset, bool mark, uint64_t stamp) {
    auto rtp = getRtpInfo().makeRtp(TrackAudio, nullptr, len + 4, mark, stamp);
    auto payload = rtp->data() + RtpPacket::kRtpTcpHeaderSize + RtpPacket::kRtpHeaderSize;
    payload[0] = 0;
    payload[1] = 0;
    payload[2] = offset >> 8;
    payload[3] = offset ;
    memcpy(payload + 4, data, len);
    RtpCodec::inputRtp(std::move(rtp), false);
}

bool MP3RtpEncoder::inputFrame(const Frame::Ptr &frame) {
    auto ptr = frame->data() + frame->prefixSize();
    auto size = frame->size() - frame->prefixSize();
    auto max_size = getRtpInfo().getMaxSize() - MPEG12_HEADER_LEN;
    auto base_dts = frame->dts();

    auto send_frame = [&](const char *data, size_t len, uint64_t stamp) {
        size_t offset = 0;
        while (offset < len) {
            auto remain = len - offset;
            auto chunk = remain > max_size ? max_size : remain;
            outputRtp(data + offset, chunk, offset, offset + chunk == len, stamp);
            offset += chunk;
        }
    };

    // 一个 Frame 可能包含多个完整 MP3 帧，按帧边界拆分，避免把聚合包当成单帧。
    // One Frame may contain multiple complete MP3 frames; split at frame boundaries.
    size_t pos = 0;
    uint64_t samples = 0;
    while (pos + 4 <= size) {
        MP3FrameInfo info;
        if (!parseMP3FrameInfo((const uint8_t *)ptr + pos, size - pos, info)) {
            break;
        }

        size_t frame_size = info.frame_size;
        if (info.free_format && !findNextMP3Frame(ptr, size, pos, info, true, frame_size)) {
            frame_size = size - pos;
        }
        // free-format 帧长由同步字决定，可以超过常规单帧上限。
        // A free-format frame is delimited by sync words and may exceed the regular cap.
        auto max_frame_size = info.free_format ? kMaxMP3FreeFormatFrameSize : kMaxMP3FrameSize;
        if (frame_size < 4 || frame_size > max_frame_size || pos + frame_size > size) {
            break;
        }

        uint64_t stamp = base_dts;
        if (info.sample_rate > 0) {
            stamp += samples * 1000 / info.sample_rate;
        }
        send_frame(ptr + pos, frame_size, stamp);
        pos += frame_size;
        samples += info.samples;
    }

    if (pos == 0 && size > 0) {
        // 非标准/不完整 MP3 数据，保持旧行为整帧发送。
        // Non-standard or incomplete MP3 data: keep the old behavior and send it as one frame.
        send_frame(ptr, size, base_dts);
    }
    return true;
}

/////////////////////////////////////////////////////////////////////////////////////

// Free-format MP3 has no bitrate index; the frame size is the distance to the
// next MPEG sync word. Only accept candidates with matching audio parameters to
// avoid treating a payload byte pair as a false sync.
static bool findNextMP3Frame(const char *data, size_t size, size_t offset, const MP3FrameInfo &current, bool allow_single, size_t &frame_size) {
    bool found = false;
    for (size_t i = offset + 4; i + 4 <= size; ++i) {
        MP3FrameInfo next;
        if (!parseMP3FrameInfo((const uint8_t *)data + i, size - i, next)) {
            continue;
        }
        if (next.version != current.version || next.layer != current.layer || next.sample_rate != current.sample_rate ||
            next.channels != current.channels) {
            continue;
        }
        auto candidate = i - offset;
        if (candidate < 4 || candidate > kMaxMP3FreeFormatFrameSize) {
            continue;
        }
        // 要求下一个候选按相同步长再次出现，避免把压缩数据中的伪同步字当成帧边界。
        // Require the next candidate at the same stride so a false sync word inside the payload is ignored.
        if (i + candidate + 4 <= size) {
            MP3FrameInfo follow;
            if (parseMP3FrameInfo((const uint8_t *)data + i + candidate, size - i - candidate, follow) &&
                follow.version == current.version && follow.layer == current.layer && follow.sample_rate == current.sample_rate &&
                follow.channels == current.channels) {
                frame_size = candidate;
                return true;
            }
        }
        // 没有重复候选时保留最后一个候选，供“最后一片/最后一帧”兜底。
        // Remember the last candidate for the final fragment/frame fallback.
        frame_size = candidate;
        found = true;
    }
    if (!allow_single) {
        // 非末包不能仅凭单个候选截断，否则压缩数据中的伪同步字会产生半帧。
        // A non-final packet must not split on a single candidate; a false sync would emit a partial frame.
        frame_size = 0;
        return false;
    }
    return found;
}

static bool isSameMP3Stream(const MP3FrameInfo &lhs, const MP3FrameInfo &rhs) {
    return lhs.version == rhs.version && lhs.layer == rhs.layer && lhs.sample_rate == rhs.sample_rate &&
           lhs.channels == rhs.channels && lhs.free_format == rhs.free_format;
}

// 在从帧中间开始的数据中查找下一个可恢复的完整 MP3 帧。
// 丢包后收到的续包(frag_offset != 0)可能以残缺帧的尾部和若干完整帧开头，需要跳过残缺部分。
// 对常规帧要求其下一个帧边界处还能解析出同参数帧头，避免把帧数据里的伪同步字误判为帧起点；
// free-format 帧没有长度字段，沿用 findNextMP3Frame 的双同步字校验。
// Locate the next resumable MP3 frame in data that starts in the middle of a frame.
// The head of a continuation packet (frag_offset != 0) after a loss may be the tail of a
// damaged frame followed by complete frames. For regular frames, require a matching frame
// header at the next boundary so a false sync word inside frame data is not accepted.
static bool findMP3ResumePoint(const char *data, size_t size, size_t &resume) {
    for (size_t i = 0; i + 4 <= size; ++i) {
        MP3FrameInfo info;
        if (!parseMP3FrameInfo((const uint8_t *)data + i, size - i, info)) {
            continue;
        }
        if (info.free_format) {
            size_t frame_size = 0;
            if (!findNextMP3Frame(data, size, i, info, false, frame_size) || frame_size < 4) {
                continue;
            }
            resume = i;
            return true;
        }
        auto frame_size = info.frame_size;
        if (frame_size < 4 || frame_size > kMaxMP3FrameSize || i + frame_size > size) {
            continue;
        }
        if (i + frame_size + 4 <= size) {
            MP3FrameInfo next;
            if (!parseMP3FrameInfo((const uint8_t *)data + i + frame_size, size - i - frame_size, next) ||
                !isSameMP3Stream(info, next)) {
                continue;
            }
            // 若下一帧也完整落在本次负载中，再校验它之后的帧头，进一步排除伪同步字。
            // If the following frame is also complete in this payload, check one more boundary as well.
            if (!next.free_format && i + frame_size + next.frame_size + 4 <= size) {
                MP3FrameInfo next_next;
                if (!parseMP3FrameInfo((const uint8_t *)data + i + frame_size + next.frame_size,
                                       size - i - frame_size - next.frame_size, next_next) ||
                    !isSameMP3Stream(info, next_next)) {
                    continue;
                }
            }
        }
        resume = i;
        return true;
    }
    return false;
}

MP3RtpDecoder::MP3RtpDecoder() = default;

bool MP3RtpDecoder::inputRtp(const RtpPacket::Ptr &rtp, bool key_pos) {
    auto payload_size = rtp->getPayloadSize();
    if (payload_size <= MPEG12_HEADER_LEN) {
        _buffer.clear();
        _current_samples = 0;
        _last_seq = rtp->getSeq();
        _received_offset = 0;
        return false;
    }
    auto payload = rtp->getPayload();
    auto seq = rtp->getSeq();

    // 解析 MPEG Audio-specific header(RFC 2250 Section 3.5)
    // MBZ (16 bits) + Frag_offset (16 bits)
    auto frag_offset = (uint16_t)((payload[2] << 8) | payload[3]);

    // 先检查序列号，避免把丢包后的残缺帧当成完整帧输出。
    // Check the sequence number first so a frame with a missing fragment is not emitted as complete.
    if (!_buffer.empty() && seq != (uint16_t)(_last_seq + 1)) {
        WarnL << "mp3 rtp packet loss:" << _last_seq << " -> " << seq;
        _buffer.clear();
        _current_samples = 0;
        _received_offset = 0;
    }

    // 追加 ES 数据
    auto data = (const char *)payload + MPEG12_HEADER_LEN;
    size_t data_size = payload_size - MPEG12_HEADER_LEN;

    if (frag_offset == 0) {
        // frag_offset == 0 表示这是一个新帧(或完整帧)的开始。
        // frag_offset == 0 marks the beginning of a new (or complete) frame.
        if (!_buffer.empty()) {
            WarnL << "mp3 rtp incomplete frame dropped:" << _buffer.size();
            _buffer.clear();
        }
        // 每个新 RTP 时间戳都从 0 样本偏移开始；只在非零 offset 的续包中累加。
        // Every new RTP timestamp starts at sample offset 0; only continue accumulating on non-zero fragments.
        _current_samples = 0;
        _received_offset = 0;
        _current_stamp = rtp->getStampMS();
    } else if (_buffer.empty() || frag_offset != _received_offset) {
        // 丢包、中途接入或偏移不连续时，收到的可能是某个残缺帧的续包(frag_offset != 0)。
        // 聚合流中后续包可能一直以非零偏移开始，不能只等待 frag_offset == 0 的新帧。
        // 丢弃残缺帧的剩余部分，在本次负载中寻找下一个可恢复的完整 MP3 帧边界。
        // After loss / joining mid-stream, an incoming packet with a non-zero offset may be
        // the tail of a frame we no longer have. Aggregated streams need not send another
        // offset-zero packet, so skip the damaged tail and resume at the next frame boundary.
        if (_buffer.empty()) {
            WarnL << "mp3 rtp first fragment lost:" << frag_offset;
        } else {
            WarnL << "mp3 rtp fragment offset mismatch:" << frag_offset << " != " << _received_offset;
        }
        _buffer.clear();
        _current_samples = 0;
        _received_offset = 0;
        size_t resume = 0;
        if (!findMP3ResumePoint(data, data_size, resume)) {
            _last_seq = seq;
            return false;
        }
        WarnL << "mp3 rtp resync dropped bytes:" << resume;
        data += resume;
        data_size -= resume;
        // 以当前 RTP 时间戳作为恢复后第一帧的时间基准。
        // Use this packet's timestamp as the base for the resumed frames.
        _current_stamp = rtp->getStampMS();
    }

    _last_seq = seq;

    _buffer.append(data, data_size);
    _received_offset += data_size;

    // 一个 RTP 包可能包含多个完整 MP3 帧，逐帧解析并按帧长输出。
    // An RTP packet may contain multiple complete MP3 frames; parse them one by one.
    size_t offset = 0;
    auto mark = rtp->getHeader()->mark;
    while (_buffer.size() - offset >= 4) {
        MP3FrameInfo info;
        if (!parseMP3FrameInfo((const uint8_t *)_buffer.data() + offset, _buffer.size() - offset, info)) {
            WarnL << "mp3 rtp invalid frame header";
            _buffer.clear();
            _current_samples = 0;
            _received_offset = 0;
            return false;
        }

        size_t frame_size = info.frame_size;
        if (info.free_format) {
            // Free-format MP3 has no bitrate index; find the next sync word or
            // use the RTP marker as the end of the final frame in this packet.
            if (!findNextMP3Frame(_buffer.data(), _buffer.size(), offset, info, mark, frame_size) && mark) {
                frame_size = _buffer.size() - offset;
            }
            if (frame_size == 0) {
                break;
            }
        }

        if (frame_size < 4 || frame_size > (info.free_format ? kMaxMP3FreeFormatFrameSize : kMaxMP3FrameSize)) {
            WarnL << "mp3 rtp invalid frame size:" << frame_size;
            _buffer.clear();
            _current_samples = 0;
            _received_offset = 0;
            return false;
        }
        if (_buffer.size() - offset < frame_size) {
            break;
        }

        auto frame = FrameImp::create();
        frame->_codec_id = CodecMP3;
        frame->_dts = _current_stamp + (uint64_t)_current_samples * 1000 / info.sample_rate;
        frame->_pts = frame->_dts;
        frame->_buffer.assign(_buffer.data() + offset, frame_size);
        RtpCodec::inputFrame(frame);
        offset += frame_size;
        _current_samples += info.samples;
    }

    if (offset > 0) {
        _buffer.erase(0, offset);
        // 分片 offset 是当前未完成帧内的偏移，完整帧消费后需要重算 pending 长度。
        // Frag_offset is relative to the pending frame; recalculate it after complete frames are consumed.
        _received_offset = _buffer.size();
    }

    // 只限制未完成重组尾部，避免聚合包中的完整帧被整包丢弃；
    // free-format 帧可能超过常规单帧上限，这里按重组上限判断。
    // Only cap the unfinished reassembly tail so complete frames in an aggregate packet are not dropped;
    // a free-format frame may exceed the regular frame cap, so use the reassembly limit here.
    if (_buffer.size() > kMaxMP3FreeFormatFrameSize) {
        WarnL << "mp3 rtp frame too large:" << _buffer.size();
        _buffer.clear();
        _current_samples = 0;
        _received_offset = 0;
        return false;
    }
    return false;
}

} // namespace mediakit
