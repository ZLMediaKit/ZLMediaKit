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

namespace {

// MP3 单帧最大长度约为 1441 字节，这里留出余量并防止恶意分片无限增长。
// The maximum size of an MP3 frame is about 1441 bytes; allow some headroom and
// prevent malicious fragments from growing the buffer without bound.
const size_t kMaxMP3FrameSize = 4096;

struct MP3FrameInfo {
    size_t frame_size;
    uint32_t sample_rate;
    uint32_t samples;
};

bool parseMP3FrameInfo(const uint8_t *data, size_t size, MP3FrameInfo &info) {
    if (size < 4 || data[0] != 0xFF || (data[1] & 0xE0) != 0xE0) {
        return false;
    }

    auto version = (data[1] >> 3) & 0x03;
    auto layer = (data[1] >> 1) & 0x03;
    auto bitrate_index = (data[2] >> 4) & 0x0F;
    auto sample_index = (data[2] >> 2) & 0x03;
    auto padding = (data[2] >> 1) & 0x01;
    if (version == 1 || layer == 0 || bitrate_index == 0 || bitrate_index == 15 || sample_index == 3) {
        return false;
    }

    static const int s_bitrate_v1_l1[] = {0, 32, 64, 96, 128, 160, 192, 224, 256, 288, 320, 352, 384, 416, 448, 0};
    static const int s_bitrate_v1_l2[] = {0, 32, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 384, 0};
    static const int s_bitrate_v1_l3[] = {0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 0};
    static const int s_bitrate_v2_l1[] = {0, 32, 48, 56, 64, 80, 96, 112, 128, 144, 160, 176, 192, 224, 256, 0};
    static const int s_bitrate_v2_l23[] = {0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160, 0};
    static const int s_sample_rate_v1[] = {44100, 48000, 32000, 0};
    static const int s_sample_rate_v2[] = {22050, 24000, 16000, 0};
    static const int s_sample_rate_v25[] = {11025, 12000, 8000, 0};

    int sample_rate;
    if (version == 3) {
        sample_rate = s_sample_rate_v1[sample_index];
    } else if (version == 2) {
        sample_rate = s_sample_rate_v2[sample_index];
    } else {
        sample_rate = s_sample_rate_v25[sample_index];
    }

    int bitrate;
    if (version == 3) {
        bitrate = layer == 3 ? s_bitrate_v1_l1[bitrate_index] : (layer == 2 ? s_bitrate_v1_l2[bitrate_index] : s_bitrate_v1_l3[bitrate_index]);
    } else {
        bitrate = layer == 3 ? s_bitrate_v2_l1[bitrate_index] : s_bitrate_v2_l23[bitrate_index];
    }

    size_t frame_size;
    if (layer == 3) {
        frame_size = (12 * bitrate * 1000 / sample_rate + padding) * 4;
    } else if (layer == 2) {
        frame_size = 144 * bitrate * 1000 / sample_rate + padding;
    } else {
        frame_size = (version == 3 ? 144 : 72) * bitrate * 1000 / sample_rate + padding;
    }

    uint32_t samples;
    if (layer == 3) {
        samples = 384;
    } else if (layer == 2) {
        samples = 1152;
    } else {
        samples = version == 3 ? 1152 : 576;
    }

    if (frame_size < 4 || frame_size > kMaxMP3FrameSize) {
        return false;
    }
    info.frame_size = frame_size;
    info.sample_rate = sample_rate;
    info.samples = samples;
    return true;
}

} // namespace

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
    if (_buffer.size() > kMaxMP3FrameSize) {
        WarnL << "mp3 rtp frame too large:" << _buffer.size();
        _buffer.clear();
        _current_samples = 0;
        return false;
    }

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
    return false;
}

} // namespace mediakit