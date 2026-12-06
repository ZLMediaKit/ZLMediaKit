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

MP3RtpDecoder::MP3RtpDecoder() {
    obtainFrame();
}

void MP3RtpDecoder::obtainFrame() {
    _frame = FrameImp::create();
    _frame->_codec_id = CodecMP3;
}

bool MP3RtpDecoder::inputRtp(const RtpPacket::Ptr &rtp, bool key_pos) {
    auto payload_size = rtp->getPayloadSize();
    if (payload_size <= MPEG12_HEADER_LEN) {
        return false;
    }
    auto payload = rtp->getPayload();
    auto seq = rtp->getSeq();

    // 解析 MPEG Audio-specific header(RFC 2250 Section 3.5)
    // MBZ (16 bits) + Frag_offset (16 bits)
    auto frag_offset = (uint16_t)((payload[2] << 8) | payload[3]);

    if (frag_offset == 0) {
        // frag_offset == 0 表示这是一个新帧(或完整帧)的开始，先输出之前缓存的帧
        flushData();
        _frame->_dts = rtp->getStampMS();
        _frame->_pts = _frame->_dts;
    } else if (_frame->_buffer.empty()) {
        // frag_offset != 0 但 buffer 为空，说明丢了第一个分片包，丢弃
        _last_seq = seq;
        return false;
    } else if (seq != (uint16_t)(_last_seq + 1)) {
        // 分片包 seq 不连续，丢包了，丢弃当前帧
        WarnL << "mp3 rtp packet loss:" << _last_seq << " -> " << seq;
        _frame->_buffer.clear();
        _last_seq = seq;
        return false;
    }

    _last_seq = seq;

    // 追加 ES 数据
    _frame->_buffer.append((char *)payload + MPEG12_HEADER_LEN, payload_size - MPEG12_HEADER_LEN);

    // mark bit 表示帧的最后一个 RTP 包，立即输出
    if (rtp->getHeader()->mark) {
        flushData();
    }
    return false;
}

void MP3RtpDecoder::flushData() {
    if (_frame->_buffer.empty()) {
        return;
    }
    RtpCodec::inputFrame(_frame);
    obtainFrame();
}

} // namespace mediakit