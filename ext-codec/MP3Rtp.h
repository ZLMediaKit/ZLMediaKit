/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#ifndef ZLMEDIAKIT_MP3RTP_H
#define ZLMEDIAKIT_MP3RTP_H

#include "Rtsp/RtpCodec.h"
#include "Extension/Frame.h"
#include "Extension/CommonRtp.h"

namespace mediakit {

class MP3RtpEncoder : public RtpCodec {
public:
    using Ptr = std::shared_ptr<MP3RtpEncoder>;

    MP3RtpEncoder(int sample_rate = 44100, int channels = 2, int sample_bit = 16);

    void outputRtp(const char *data, size_t len, size_t offset, bool mark, uint64_t stamp);

    bool inputFrame(const Frame::Ptr &frame) override;

private:
    int _channels;
    int _sample_rate;
    int _sample_bit;
};


class MP3RtpDecoder : public RtpCodec {
public:
    using Ptr = std::shared_ptr<MP3RtpDecoder>;

    MP3RtpDecoder();

    bool inputRtp(const RtpPacket::Ptr &rtp, bool key_pos = false) override;

private:
    uint16_t _last_seq = 0;
    uint64_t _current_stamp = 0;
    // 聚合流可以一直以非零 frag_offset 续包，此时不会命中 frag_offset == 0 的重置分支，
    // _current_samples 会跨整个时长持续累加；必须使用 64 位，否则 48kHz 下约 25 小时就会回绕，
    // 导致 DTS/PTS 倒退。 _current_samples keeps accumulating for aggregated streams whose
    // frag_offset never resets; use 64 bits so the counter cannot wrap after ~25 hours at 48kHz.
    uint64_t _current_samples = 0;
    static_assert(sizeof(_current_samples) == sizeof(uint64_t), "MP3 RTP sample counter must stay 64-bit");
    size_t _received_offset = 0;
    toolkit::BufferLikeString _buffer;
};

}//namespace mediakit
#endif //ZLMEDIAKIT_MP3RTP_H
