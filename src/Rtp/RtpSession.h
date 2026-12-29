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
    ssize_t onRecvHeader(const char *data, size_t len) override;
    const char *onSearchPacketTail(const char *data, size_t len) override;
    // 搜寻SSRC，min_offset 保证匹配点前有足够字节供回退  [AUTO-TRANSLATED:2cfec2e1]
    // Search for SSRC, min_offset ensures enough bytes are available before the match to rewind
    static const char *findSSRC(const char *data, ssize_t len, uint32_t ssrc, ssize_t min_offset = 2);
    // 搜寻PS包里的关键帧标头，min_offset 保证匹配点前可回退到 RTP 起始位置  [AUTO-TRANSLATED:d8e88339]
    // Search for keyframe header in PS packet, min_offset ensures the match can rewind to the RTP start
    static const char *findPsHeaderFlag(const char *data, ssize_t len, ssize_t min_offset = 2);
    // 搜寻SSRC：回退偏移内聚在函数内部，调用方无法遗漏，便于单元测试  [AUTO-TRANSLATED:2cfec2e1]
    // Search for SSRC: the rewind offset is encapsulated inside so callers cannot omit it
    // interleaved: 恢复点是否为4字节的rtp头，仅在成功时有效
    // interleaved: whether the recovery point is a 4-byte rtp header, only valid on success
    static const char *searchBySSRC(const char *data, size_t len, uint32_t ssrc,
                                    bool &search_rtp_finished, bool &search_rtp, bool &interleaved);
    // 搜寻PS包里的关键帧标头，成功时更新ssrc；回退偏移同样内聚在函数内部  [AUTO-TRANSLATED:d8e88339]
    // Search for keyframe header in PS packet and update ssrc on success
    static const char *searchByPsHeaderFlag(const char *data, size_t len, uint32_t &ssrc,
                                            bool &search_rtp_finished, bool &search_rtp, bool &interleaved);

private:
    bool _is_udp = false;
    bool _search_rtp = false;
    bool _search_rtp_finished = false;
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
