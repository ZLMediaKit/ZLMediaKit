/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#include "MP3.h"
#include "MP3Frame.h"
#include "MP3Rtp.h"
#include "Extension/Factory.h"
#include "Extension/CommonRtp.h"
#include "Extension/CommonRtmp.h"

using namespace std;
using namespace toolkit;

namespace mediakit {

Sdp::Ptr MP3Track::getSdp(uint8_t payload_type) const {
    // RFC 2250/3551: MPA 的 RTP 时钟频率固定为 90000，而不是音频采样率。
    // RFC 2250/3551: the MPA RTP clock rate is fixed at 90000, not the audio sample rate.
    class MP3Sdp : public Sdp {
    public:
        MP3Sdp(uint8_t payload_type, int channels, int bitrate) : Sdp(90000, payload_type) {
            _printer << "m=audio 0 RTP/AVP " << (int)payload_type << "\r\n";
            if (bitrate) {
                _printer << "b=AS:" << bitrate << "\r\n";
            }
            if (payload_type >= 96) {
                _printer << "a=rtpmap:" << (int)payload_type << " MP3/90000/" << channels << "\r\n";
            }
        }

        std::string getSdp() const override { return _printer; }

    private:
        toolkit::_StrPrinter _printer;
    };
    return std::make_shared<MP3Sdp>(payload_type, getAudioChannel(), getBitRate() >> 10);
}

Track::Ptr MP3Track::clone() const {
    return std::make_shared<MP3Track>(*this);
}

bool MP3Track::inputFrame(const Frame::Ptr &frame) {
    if (!_header_parsed && frame->size() > frame->prefixSize()) {
        auto data = (const uint8_t *)frame->data() + frame->prefixSize();
        auto size = frame->size() - frame->prefixSize();
        MP3FrameInfo info;
        if (parseMP3FrameInfo(data, size, info)) {
            // 静态 PT 14 的 SDP 只携带 90000 时钟，无法得知真实媒体采样率；
            // 在首帧到达、onTrackReady 之前从 MPEG 帧头更新 track 信息。
            // A static PT 14 SDP only carries the 90000 clock; derive the media
            // sample rate from the first MPEG frame before onTrackReady is fired.
            _sample_rate = info.sample_rate;
            _channels = info.channels;
            _header_parsed = true;
        }
    }
    return FrameDispatcher::inputFrame(frame);
}

namespace {

CodecId getCodec() {
    return CodecMP3;
}

Track::Ptr getTrackByCodecId(int sample_rate, int channels, int sample_bit) {
    return std::make_shared<MP3Track>(sample_rate, channels);
}

Track::Ptr getTrackBySdp(const SdpTrack::Ptr &track) {
    // sdp中的该字段实际为rtp时钟频率(mpeg audio固定为90000)，并非音频采样率，
    // 无rtpmap时无从得知真实采样率，这里回退为默认值，避免影响rtmp/mp4等封装
    auto sample_rate = track->_samplerate == 90000 ? 44100 : track->_samplerate;
    return std::make_shared<MP3Track>(sample_rate, track->_channel);
}

RtpCodec::Ptr getRtpEncoderByCodecId(uint8_t pt) {
    return std::make_shared<MP3RtpEncoder>();
}

RtpCodec::Ptr getRtpDecoderByCodecId() {
    return std::make_shared<MP3RtpDecoder>();
}

RtmpCodec::Ptr getRtmpEncoderByTrack(const Track::Ptr &track) {
    return std::make_shared<CommonRtmpEncoder>(track);
}

RtmpCodec::Ptr getRtmpDecoderByTrack(const Track::Ptr &track) {
    return std::make_shared<CommonRtmpDecoder>(track);
}

Frame::Ptr getFrameFromPtr(const char *data, size_t bytes, uint64_t dts, uint64_t pts) {
    return std::make_shared<FrameFromPtr>(CodecMP3, (char *)data, bytes, dts, pts);
}

} // namespace

CodecPlugin mp3_plugin = { getCodec,
                           getTrackByCodecId,
                           getTrackBySdp,
                           getRtpEncoderByCodecId,
                           getRtpDecoderByCodecId,
                           getRtmpEncoderByTrack,
                           getRtmpDecoderByTrack,
                           getFrameFromPtr };

}//namespace mediakit


