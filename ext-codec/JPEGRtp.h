/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#ifndef ZLMEDIAKIT_JPEGRTP_H
#define ZLMEDIAKIT_JPEGRTP_H

#include <map>
#include <memory>
#include <string>
#include "Extension/Frame.h"
#include "Rtsp/RtpCodec.h"

namespace mediakit {

/**
 * jpeg rtp解码类，将 jpeg over rtp (RFC 2435) 解复用出可独立解码的完整jpeg
 * JPEG RTP decoder, demuxes JPEG over RTP (RFC 2435) into complete, self-contained JPEG images
 */
class JPEGRtpDecoder : public RtpCodec {
public:
    using Ptr = std::shared_ptr<JPEGRtpDecoder>;

    /**
     * 输入jpeg rtp包
     * @param rtp rtp包
     * @param key_pos 此参数忽略之
     * @return 固定返回false
     * Input a JPEG RTP packet
     * @param rtp RTP packet
     * @param key_pos This parameter is ignored
     * @return Always false
     */
    bool inputRtp(const RtpPacket::Ptr &rtp, bool key_pos = false) override;

private:
    std::string parseQuantTables(uint8_t q, const uint8_t *&ptr, const uint8_t *end);
    void outputFrame();

private:
    // 重组中的帧(jpeg头 + 已收到的扫描数据)，为空代表没有已开始的帧
    // Frame being reassembled (JPEG headers + scan data received so far), null when no frame has started
    std::shared_ptr<toolkit::BufferLikeString> _buffer;
    // _buffer中jpeg头的长度
    // Length of the JPEG headers in _buffer
    size_t _header_size = 0;
    // 上一帧的长度，用于预留下一帧的内存
    // Length of the previous frame, used to reserve memory for the next one
    size_t _last_frame_size = 0;
    uint32_t _stamp = 0;
    uint8_t _type = 0;
    // Q值为128~254时，发送端可以只发一次量化表
    // For Q values 128 to 254 the sender may transmit the quantization tables only once
    std::map<uint8_t /*Q*/, std::string> _quant_tables;
};

/**
 * jpeg rtp打包类，只支持RFC 2435能表示的jpeg：
 * 基线、8位精度、4:2:0或4:2:2、三分量交错扫描、标准霍夫曼表，其他jpeg不输出rtp
 * JPEG RTP encoder, supports only what RFC 2435 can describe:
 * baseline, 8-bit, 4:2:0 or 4:2:2, one interleaved scan, standard Huffman tables. Nothing is output for other images
 */
class JPEGRtpEncoder : public RtpCodec {
public:
    using Ptr = std::shared_ptr<JPEGRtpEncoder>;

    /**
     * 输入jpeg帧
     * @param frame 从SOI开始的完整jpeg
     * @return 是否有输入数据，不代表是否输出了rtp
     * Input a JPEG frame
     * @param frame A complete JPEG image starting with SOI
     * @return Whether there is input data, it does not tell whether RTP was output
     */
    bool inputFrame(const Frame::Ptr &frame) override;

private:
    // 分辨率超限的日志只打印一次
    // The log about the resolution limit is printed only once
    bool _resolution_warned = false;
};

} // namespace mediakit

#endif // ZLMEDIAKIT_JPEGRTP_H
