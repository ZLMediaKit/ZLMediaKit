/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#ifndef ZLMEDIAKIT_RTPSPLITTER_H
#define ZLMEDIAKIT_RTPSPLITTER_H

#if defined(ENABLE_RTPPROXY)
#include "Http/HttpRequestSplitter.h"

namespace mediakit{

class RtpSplitter : public HttpRequestSplitter{
protected:
    RtpSplitter();

    /**
     * 收到rtp包回调
     * @param data RTP包数据指针
     * @param len RTP包数据长度
     * RTP packet received callback
     * @param data RTP packet data pointer
     * @param len RTP packet data length
     
     
     * [AUTO-TRANSLATED:18a85278]
     */
    virtual void onRtpPacket(const char *data, size_t len) = 0;

    /**
     * rtp包头中的长度超过rtpMaxSize，此时包可能尚未收全。长度可能已损坏，不能等到收全，否则其后的包都会被当成它的内容
     * @param data 包的起始位置，包括包头
     * @param len 包头中的长度
     * @return 从该位置继续拆包，之前的数据交给onRecvHeader
     * The length in the header of an rtp packet is greater than rtpMaxSize, the packet may not have been received completely yet. The length may be damaged,
     * so it must not be waited for, otherwise the packets after it are taken as its content
     * @param data The start of the packet, including its header
     * @param len The length in the header
     * @return The splitting goes on from this position, the data before it is passed to onRecvHeader
     */
    virtual const char *onRtpTooLarge(const char *data, size_t len) = 0;

protected:
    ssize_t onRecvHeader(const char *data, size_t len) override;
    const char *onSearchPacketTail(const char *data, size_t len) override;
    const char *onSearchPacketTail_l(const char *data, size_t len);

    /**
     * 上下文错位期间会误判包头的格式，恢复后需要重新设置
     * @param interleaved 恢复后的首包是否为4字节的rtp头('$' + 通道号 + 2字节长度)
     * The format of the packet header is misjudged while the context is lost, so it has to be set again after the recovery
     * @param interleaved Whether the first packet after the recovery has a 4-byte rtp header ('$' + channel + 2 bytes of length)
     */
    void resetHeaderFormat(bool interleaved);

    // 是否为ehome私有头
    // Whether it is the ehome private header
    static bool isEhome(const char *data, size_t len);

protected:
    // ehome私有头的长度，其后是4字节的rtp头
    // The length of the ehome private header, which is followed by the 4-byte rtp header
    static constexpr int kEhomeHeaderSize = 256;

private:
    static constexpr int kCheckEhomeCount = 3;

    bool _is_ehome = false;
    int _check_ehome_count = kCheckEhomeCount;
    bool _is_rtsp_interleaved = true;
    size_t _offset = 0;
    // 指向GET_CONFIG的变量，重新加载配置后仍然有效。逐包调用的函数直接使用GET_CONFIG会明显增加指令数
    // It points to the variable of GET_CONFIG, so it is still valid after the config is reloaded. Using GET_CONFIG in the function which is called for each packet
    // would add many more instructions
    const uint32_t *_rtp_max_size;
};

}//namespace mediakit
#endif//defined(ENABLE_RTPPROXY)
#endif //ZLMEDIAKIT_RTPSPLITTER_H
