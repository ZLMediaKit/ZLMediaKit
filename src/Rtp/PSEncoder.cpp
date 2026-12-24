/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#if defined(ENABLE_RTPPROXY)

#include "PSEncoder.h"
#include <limits>
#include "Common/config.h"
#include "Extension/CommonRtp.h"
#include "Rtsp/RtspMuxer.h"

using namespace toolkit;

namespace mediakit{

PSEncoderImp::PSEncoderImp(uint32_t ssrc, uint8_t payload_type, bool ps_or_ts) : MpegMuxer(ps_or_ts) {
    GET_CONFIG(uint32_t, s_video_mtu, Rtp::kVideoMtuSize);
    _rtp_encoder = std::make_shared<CommonRtpEncoder>();
    auto video_mtu = s_video_mtu;
    if (!ps_or_ts) {
        // 确保ts rtp负载部分长度是188的倍数，且落在合法RTP包长范围内
        // Ensure the ts rtp payload length is a multiple of 188 within valid RTP packet bounds
        constexpr uint32_t kTsPacketSize = 188;
        constexpr uint32_t kMaxTsPayload =
            ((std::numeric_limits<uint16_t>::max)() - RtpPacket::kRtpHeaderSize) / kTsPacketSize * kTsPacketSize;
        uint32_t max_payload = s_video_mtu > RtpPacket::kRtpHeaderSize ? (s_video_mtu - RtpPacket::kRtpHeaderSize) : 0;
        uint32_t ts_payload = (max_payload / kTsPacketSize) * kTsPacketSize;
        if (ts_payload < kTsPacketSize) {
            ts_payload = kTsPacketSize;
        } else if (ts_payload > kMaxTsPayload) {
            ts_payload = kMaxTsPayload;
        }
        video_mtu = RtpPacket::kRtpHeaderSize + ts_payload;
    }
    _rtp_encoder->setRtpInfo(ssrc, video_mtu, 90000, payload_type);
    auto ring = std::make_shared<RtpRing::RingType>();
    ring->setDelegate(std::make_shared<RingDelegateHelper>([this](RtpPacket::Ptr rtp, bool is_key) { onRTP(std::move(rtp), is_key); }));
    _rtp_encoder->setRtpRing(std::move(ring));
    InfoL << this << " " << ssrc;
}

PSEncoderImp::~PSEncoderImp() {
    InfoL << this;
}

void PSEncoderImp::onWrite(std::shared_ptr<Buffer> buffer, uint64_t stamp, bool key_pos) {
    if (!buffer) {
        return;
    }
    _rtp_encoder->inputFrame(std::make_shared<FrameFromPtr>(CodecH264/*只用于识别为视频*/, buffer->data(), buffer->size(), stamp, stamp, 0, key_pos));
}

}//namespace mediakit

#endif//defined(ENABLE_RTPPROXY)
