#include "MP3Frame.h"
#include "MP3Rtp.h"
#define MPEG12_HEADER_LEN 4

namespace mediakit {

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
    auto remain_size = size;
    auto max_size = getRtpInfo().getMaxSize() - MPEG12_HEADER_LEN;
    int  offset = 0;
    while (remain_size > 0) {
        if (remain_size <= max_size) {
            outputRtp(ptr, remain_size, offset, true, frame->dts());
            break;
        }
        outputRtp(ptr, max_size, offset, false, frame->dts());
        ptr += max_size;
        remain_size -= max_size;
        offset += max_size;
    }
    return true;
}

/////////////////////////////////////////////////////////////////////////////////////

MP3RtpDecoder::MP3RtpDecoder() = default;

bool MP3RtpDecoder::inputRtp(const RtpPacket::Ptr &rtp, bool key_pos) {
    auto payload_size = rtp->getPayloadSize();
    if (payload_size <= MPEG12_HEADER_LEN) {
        _last_seq = rtp->getSeq();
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
    }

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
        _current_stamp = rtp->getStampMS();
    } else {
        if (_buffer.empty()) {
            // frag_offset != 0 但 buffer 为空，说明丢了第一个分片包，丢弃。
            // The first fragment was lost; drop the remainder.
            WarnL << "mp3 rtp first fragment lost:" << frag_offset;
            _last_seq = seq;
            return false;
        }
        if (frag_offset != _buffer.size()) {
            // 分片偏移与已缓存长度不一致，数据不连续，丢弃当前帧。
            // The fragment offset does not match the buffered length; drop the frame.
            WarnL << "mp3 rtp fragment offset mismatch:" << frag_offset << " != " << _buffer.size();
            _buffer.clear();
            _current_samples = 0;
            _last_seq = seq;
            return false;
        }
    }

    _last_seq = seq;

    // 追加 ES 数据
    _buffer.append((char *)payload + MPEG12_HEADER_LEN, payload_size - MPEG12_HEADER_LEN);

    // 一个 RTP 包可能包含多个完整 MP3 帧，逐帧解析并按帧长输出。
    // An RTP packet may contain multiple complete MP3 frames; parse them one by one.
    size_t offset = 0;
    while (_buffer.size() - offset >= 4) {
        MP3FrameInfo info;
        if (!parseMP3FrameInfo((const uint8_t *)_buffer.data() + offset, _buffer.size() - offset, info)) {
            WarnL << "mp3 rtp invalid frame header";
            _buffer.clear();
            _current_samples = 0;
            return false;
        }
        if (_buffer.size() - offset < info.frame_size) {
            break;
        }

        auto frame = FrameImp::create();
        frame->_codec_id = CodecMP3;
        frame->_dts = _current_stamp + (uint64_t)_current_samples * 1000 / info.sample_rate;
        frame->_pts = frame->_dts;
        frame->_buffer.assign(_buffer.data() + offset, info.frame_size);
        RtpCodec::inputFrame(frame);
        offset += info.frame_size;
        _current_samples += info.samples;
    }

    if (offset > 0) {
        _buffer.erase(0, offset);
    }

    // 只限制未完成重组尾部，避免聚合包中的完整帧被整包丢弃。
    // Only cap the unfinished reassembly tail so complete frames in an aggregate packet are not dropped.
    if (_buffer.size() > kMaxMP3FrameSize) {
        WarnL << "mp3 rtp frame too large:" << _buffer.size();
        _buffer.clear();
        _current_samples = 0;
        return false;
    }
    return false;
}

} // namespace mediakit