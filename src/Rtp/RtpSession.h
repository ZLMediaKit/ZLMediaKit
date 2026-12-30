/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#ifndef ZLMEDIAKIT_RTPSESSION_H
#define ZLMEDIAKIT_RTPSESSION_H

#if defined(ENABLE_RTPPROXY)

#include "Network/Session.h"
#include "RtpSplitter.h"
#include "RtpProcess.h"
#include "Util/TimeTicker.h"

namespace mediakit{

class RtpSession : public toolkit::Session, public RtpSplitter {
public:
    static const std::string kVhost;
    static const std::string kApp;
    static const std::string kStreamID;
    static const std::string kSSRC;
    static const std::string kOnlyTrack;
    static const std::string kUdpRecvBuffer;

    RtpSession(const toolkit::Socket::Ptr &sock);
    ~RtpSession() override;
    void onRecv(const toolkit::Buffer::Ptr &) override;
    void onError(const toolkit::SockException &err) override;
    void onManager() override;
    void setParams(toolkit::mINI &ini);
    void attachServer(const toolkit::Server &server) override;
    void setRtpProcess(RtpProcess::Ptr process);

protected:
    // 收到rtp回调  [AUTO-TRANSLATED:446b2cda]
    // Received RTP callback
    void onRtpPacket(const char *data, size_t len) override;
    // RtpSplitter override
    const char *onRtpTooLarge(const char *data, size_t len) override;
    ssize_t onRecvHeader(const char *data, size_t len) override;
    const char *onSearchPacketTail(const char *data, size_t len) override;
    /**
     * 在错位的tcp数据中搜索rtp，其后的两个包必须依长度以相同格式的包头相接，且至少一个的ssrc相同；遇到超长的长度时，只检查到该处为止
     * @param ssrc 已知的ssrc，此时包之间可以夹有非rtp的数据；0则不限，但序号必须相接
     * @param found 是否找到
     * @param interleaved 恢复点是否为4字节的rtp头，仅在找到时有效
     * @return 找到时为恢复点，否则之前的数据不会再用到；一定在data与data+len之间
     * Search for an rtp packet in the tcp data whose context is lost. Two packets must follow according to the lengths, with the same header format, and at least
     * one of them must have the same ssrc. If a length is too large, nothing after it is checked
     * @param ssrc The known ssrc, there may be data other than rtp between the packets in this case; any ssrc if it is 0, but then the sequence numbers must
     * follow each other
     * @param found Whether they are found
     * @param interleaved Whether the recovery point is a 4-byte rtp header, only valid if they are found
     * @return The recovery point if they are found, otherwise the data before it is not needed any more; it is always between data and data+len
     */
    static const char *searchRtp(const char *data, size_t len, uint32_t ssrc, bool &found, bool &interleaved);

private:
    bool _is_udp = false;
    bool _search_rtp = false;
    bool _emit_detach = false;
    int _only_track = 0;
    uint32_t _ssrc = 0;
    toolkit::Ticker _ticker;
    MediaTuple _tuple;
    struct sockaddr_storage _addr;
    RtpProcess::Ptr _process;
};

}//namespace mediakit
#endif//defined(ENABLE_RTPPROXY)
#endif //ZLMEDIAKIT_RTPSESSION_H
