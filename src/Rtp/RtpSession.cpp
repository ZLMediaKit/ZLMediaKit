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
#include "RtpSession.h"
#include "RtpProcess.h"
#include "Network/TcpServer.h"
#include "Rtsp/Rtsp.h"
#include "Rtsp/RtpReceiver.h"
#include "Common/config.h"

using namespace std;
using namespace toolkit;

namespace mediakit{

const string RtpSession::kVhost = "vhost";
const string RtpSession::kApp = "app";
const string RtpSession::kStreamID = "stream_id";
const string RtpSession::kSSRC = "ssrc";
const string RtpSession::kOnlyTrack = "only_track";
const string RtpSession::kUdpRecvBuffer = "udp_recv_socket_buffer";

void RtpSession::attachServer(const Server &server) {
    setParams(const_cast<Server &>(server));
}

void RtpSession::setParams(mINI &ini) {
    _tuple.vhost = ini[kVhost];
    _tuple.app = ini[kApp];
    _tuple.stream = ini[kStreamID];
    _ssrc = ini[kSSRC];
    _only_track = ini[kOnlyTrack];
    int udp_socket_buffer = ini[kUdpRecvBuffer];
    if (_is_udp) {
        // 设置udp socket读缓存  [AUTO-TRANSLATED:80cfb6e3]
        // Set udp socket read buffer
        SockUtil::setRecvBuf(getSock()->rawFD(),
            (udp_socket_buffer > 0) ? udp_socket_buffer : (4 * 1024 * 1024));
    }
}

RtpSession::RtpSession(const Socket::Ptr &sock)
    : Session(sock) {
    socklen_t addr_len = sizeof(_addr);
    getpeername(sock->rawFD(), (struct sockaddr *)&_addr, &addr_len);
    _is_udp = sock->sockType() == SockNum::Sock_UDP;
}

RtpSession::~RtpSession() = default;

void RtpSession::onRecv(const Buffer::Ptr &data) {
    if (_is_udp) {
        onRtpPacket(data->data(), data->size());
        return;
    }
    RtpSplitter::input(data->data(), data->size());
}

void RtpSession::onError(const SockException &err) {
    if (_emit_detach) {
        _process->onDetach(err);
    }
    WarnP(this) << _tuple.shortUrl() << " " << err;
}

void RtpSession::onManager() {
    if (!_process && _ticker.createdTime() > 10 * 1000) {
        shutdown(SockException(Err_timeout, "illegal connection"));
    }
}

void RtpSession::setRtpProcess(RtpProcess::Ptr process) {
    _emit_detach = (bool)process;
    _process = std::move(process);
}

void RtpSession::onRtpPacket(const char *data, size_t len) {
    if (!isRtp(data, len)) {
        // 忽略非rtp数据  [AUTO-TRANSLATED:771b77d8]
        // Ignore non-rtp data
        WarnP(this) << "Not rtp packet";
        return;
    }
    if (!_is_udp) {
        GET_CONFIG(uint32_t, rtpMaxSize, Rtp::kRtpMaxSize);
        if (len > 1024 * rtpMaxSize) {
            _search_rtp = true;
            WarnL << "rtp包长度异常(" << len << ")，发送端可能缓存溢出并覆盖，开始搜索ssrc以便恢复上下文";
            return;
        }
    }

    // 未设置ssrc时，尝试获取ssrc  [AUTO-TRANSLATED:30f31a81]
    // Try to get ssrc when ssrc is not set
    if (!_ssrc && !getSSRC(data, len, _ssrc)) {
        return;
    }

    // 未指定流id就使用ssrc为流id  [AUTO-TRANSLATED:9eb98394]
    // Use ssrc as stream id if stream id is not specified
    if (_tuple.stream.empty()) {
        _tuple.stream = printSSRC(_ssrc);
    }

    if (!_process) {
        _process = RtpProcess::createProcess(_tuple);
        _process->setOnlyTrack((RtpProcess::OnlyTrack)_only_track);
        weak_ptr<RtpSession>  weak_self = static_pointer_cast<RtpSession>(shared_from_this());
        _process->setOnDetach([weak_self](const SockException &ex) {
            if (auto strong_self = weak_self.lock()) {
                strong_self->safeShutdown(ex);
            }
        });
    }
    try {
        uint32_t rtp_ssrc = 0;
        getSSRC(data, len, rtp_ssrc);
        if (rtp_ssrc != _ssrc) {
            WarnP(this) << "ssrc mismatched, rtp dropped: " << rtp_ssrc << " != " << _ssrc;
            return;
        }
        _process->inputRtp(false, getSock(), data, len, (struct sockaddr *)&_addr);
    } catch (RtpTrack::BadRtpException &ex) {
        if (!_is_udp) {
            WarnL << ex.what() << "，开始搜索ssrc以便恢复上下文";
            _search_rtp = true;
        } else {
            throw;
        }
    }
    _ticker.resetTime();
}

const char *RtpSession::findSSRC(const char *data, ssize_t len, uint32_t ssrc, ssize_t min_offset) {
    // 搜索起点必须保证匹配点前有 min_offset 字节可回退，否则回退后会读到 data 之前  [AUTO-TRANSLATED:2af4e647]
    // The scan must start at min_offset so rewinding from the match never reads before data
    for (ssize_t i = min_offset; i <= len - 4; ++i) {
        auto ptr = (const uint8_t *)data + i;
        if (ptr[0] == (ssrc >> 24) && ptr[1] == ((ssrc >> 16) & 0xFF) && ptr[2] == ((ssrc >> 8) & 0xFF)
            && ptr[3] == (ssrc & 0xFF)) {
            return (const char *)ptr;
        }
    }
    return nullptr;
}

const char *RtpSession::findPsHeaderFlag(const char *data, ssize_t len, ssize_t min_offset) {
    for (ssize_t i = min_offset; i <= len - 4; ++i) {
        auto ptr = (const uint8_t *)data + i;
        // PsHeader 0x000001ba、PsSystemHeader0x000001bb（关键帧标识）  [AUTO-TRANSLATED:f8146534]
        // PsHeader 0x000001ba, PsSystemHeader 0x000001bb (keyframe identifier)
        if (ptr[0] == (0x00) && ptr[1] == (0x00) && ptr[2] == (0x01) && ptr[3] == (0xbb)) {
            return (const char *)ptr;
        }
    }

    return nullptr;
}

// rtp长度到ssrc间的长度固定为10  [AUTO-TRANSLATED:7428bd59]
// The length between rtp length and ssrc is fixed to 10
static size_t constexpr kSSRCOffset = 2 + 4 + 4;
// rtp长度到ps header间的长度固定为14 （暂时不采用找ps header,采用找system header代替）  [AUTO-TRANSLATED:cf6b289c]
// The length between rtp length and ps header is fixed to 14 (temporarily not using ps header, using system header instead)
// rtp长度到ps system header间的长度固定为20 (关键帧标识)  [AUTO-TRANSLATED:abe8bb8e]
// The length between rtp length and ps system header is fixed to 20 (keyframe identifier)
static size_t constexpr kPSHeaderOffset = 2 + 4 + 4 + 4 + 20;
// 4字节的rtp头中，长度字段之前是'$'和通道号
// In the 4-byte rtp header, '$' and the channel are before the length field
static size_t constexpr kInterleavedSize = 2;

ssize_t RtpSession::onRecvHeader(const char *data, size_t len) {
    if (!_search_rtp) {
        return RtpSplitter::onRecvHeader(data, len);
    }
    // 搜索上下文期间，这一段是待丢弃的残余数据，不是完整的rtp包，不能按包解析
    // While searching for the context, this segment is residual data to be discarded, not a complete rtp packet
    if (_search_rtp_finished) {
        // 下个包开始就是正确的rtp包了  [AUTO-TRANSLATED:a73a3a61]
        // The next packet is the correct rtp packet
        _search_rtp_finished = false;
        _search_rtp = false;
    }
    return 0;
}

const char *RtpSession::onSearchPacketTail(const char *data, size_t len) {
    if (!_search_rtp) {
        // tcp上下文正常，不用搜索ssrc  [AUTO-TRANSLATED:cab86669]
        // Tcp context is normal, no need to search ssrc
        return RtpSplitter::onSearchPacketTail(data, len);
    }
    // 每轮搜索都重新判定，避免沿用上一次恢复的结果
    // Re-evaluate on every search so that the result of the previous recovery is never reused
    _search_rtp_finished = false;
    bool interleaved = false;
    const char *rtp_ptr = nullptr;
    if (!_process) {
        InfoL << "ssrc未获取到，无法通过ssrc恢复tcp上下文；尝试搜索PsSystemHeader恢复tcp上下文。";
        rtp_ptr = searchByPsHeaderFlag(data, len, _ssrc, _search_rtp_finished, _search_rtp, interleaved);
    } else {
        rtp_ptr = searchBySSRC(data, len, _ssrc, _search_rtp_finished, _search_rtp, interleaved);
        if (!rtp_ptr) {
            // ssrc搜索失败继续尝试搜索ps header flag  [AUTO-TRANSLATED:e8f65bd2]
            // Continue to search for ps header flag if ssrc search fails
            rtp_ptr = searchByPsHeaderFlag(data, len, _ssrc, _search_rtp_finished, _search_rtp, interleaved);
        }
    }
    if (_search_rtp_finished) {
        resetHeaderFormat(interleaved);
    }
    // 纵深防御：搜索结果必须落在本次缓冲区内  [AUTO-TRANSLATED:cab86669]
    // Defense in depth: the search result must point inside this buffer
    if (rtp_ptr && (rtp_ptr < data || rtp_ptr > data + (ssize_t)len)) {
        WarnL << "rtp搜索结果指针越界，丢弃本次搜索结果";
        return nullptr;
    }
    return rtp_ptr;
}

const char *RtpSession::searchBySSRC(const char *data, size_t len, uint32_t ssrc,
                                     bool &search_rtp_finished, bool &search_rtp, bool &interleaved) {
    InfoL << "尝试rtp搜索ssrc..._ssrc=" << ssrc;
    // 第一个ssrc至少要在 kSSRCOffset 之后，否则回退读取长度字段时会越过 data 起始处  [AUTO-TRANSLATED:6b010df0]
    // The first ssrc must be at least kSSRCOffset bytes in, otherwise rewinding to read the length field reads before data
    auto ssrc_ptr0 = findSSRC(data, (ssize_t)len, ssrc, (ssize_t)kSSRCOffset);
    if (!ssrc_ptr0) {
        // 未搜索到任意rtp，返回数据不够  [AUTO-TRANSLATED:50db17ed]
        // Return insufficient data if no rtp is found
        InfoL << "rtp搜索ssrc失败（第一个数据不够），丢弃rtp数据为：" << len;
        return nullptr;
    }
    // 这两个字节是第一个rtp的长度字段  [AUTO-TRANSLATED:75816ba4]
    // These two bytes are the length field of the first rtp
    auto rtp_len_ptr = (ssrc_ptr0 - kSSRCOffset);
    auto rtp_len = ((uint8_t *)rtp_len_ptr)[0] << 8 | ((uint8_t *)rtp_len_ptr)[1];

    // 长度字段必须落在本缓冲区内，否则后续 findSSRC 的起点无效  [AUTO-TRANSLATED:238eaa43]
    // The length field must stay inside the buffer, otherwise the next findSSRC start is invalid
    auto remaining = data + (ssize_t)len - ssrc_ptr0;
    if (rtp_len > remaining) {
        InfoL << "rtp搜索ssrc失败(长度字段越界)，丢弃rtp数据为：" << len;
        return nullptr;
    }
    // 搜索第二个rtp的ssrc，此处起点为下一帧长度字段前8字节，offset 2 正好对应ssrc
    // Search for the second rtp's ssrc; the start here is 8 bytes before the next frame length field, so offset 2 is the ssrc
    auto ssrc_ptr1 = findSSRC(ssrc_ptr0 + rtp_len, remaining - rtp_len, ssrc);
    if (!ssrc_ptr1) {
        // 未搜索到第二个rtp，返回数据不够  [AUTO-TRANSLATED:3a78a586]
        // Return insufficient data if the second rtp is not found
        InfoL << "rtp搜索ssrc失败(第二个数据不够)，丢弃rtp数据为：" << len;
        return nullptr;
    }

    // 两个ssrc的间隔正好等于rtp的长度外加包头，那么说明找到rtp；包头为2字节长度字段，或以'$'开头的4字节，后者之前可能还有ehome私有头
    // The interval between the two ssrcs is exactly equal to the length of the rtp plus the packet header, which means that the rtp is found. The header is
    // the 2-byte length field, or 4 bytes beginning with '$', which may follow the ehome private header
    auto header_size = ssrc_ptr1 - ssrc_ptr0 - rtp_len;
    interleaved = (header_size == 4 || header_size == kEhomeHeaderSize + 4) && ssrc_ptr1[-(ssize_t)(kSSRCOffset + kInterleavedSize)] == '$';
    if (header_size == 2 || interleaved) {
        if (interleaved) {
            // 恢复点必须包含'$'和通道号，如果它们已不在缓冲区内，就从第二个rtp开始恢复
            // The recovery point must include '$' and the channel. If they are no longer in the buffer, recover from the second rtp
            if (rtp_len_ptr - data < (ssize_t)kInterleavedSize) {
                rtp_len_ptr = ssrc_ptr1 - kSSRCOffset;
            }
            rtp_len_ptr -= kInterleavedSize;
        }
        InfoL << "rtp搜索ssrc成功，tcp上下文恢复成功，丢弃的rtp残余数据为：" << rtp_len_ptr - data;
        search_rtp_finished = true;
        if (rtp_len_ptr == data) {
            // 停止搜索rtp，否则会进入死循环  [AUTO-TRANSLATED:319eefa7]
            // Stop searching for rtp, otherwise it will enter an infinite loop
            search_rtp = false;
        }
        // 前面的数据都需要丢弃，这个是rtp的起始  [AUTO-TRANSLATED:129082d2]
        // All previous data needs to be discarded, this is the start of rtp
        return rtp_len_ptr;
    }
    // 第一个rtp长度不匹配，说明第一个找到的ssrc不是rtp，丢弃之，我们从第二个ssrc所在rtp开始搜索  [AUTO-TRANSLATED:ec35b2ba]
    // The length of the first rtp does not match, which means that the first ssrc found is not rtp, discard it, we start searching from the second ssrc rtp
    // 保留第二个rtp长度字段之前的'$'和通道号；此时header_size至少为3，因此必定越过了第一个ssrc所在的位置，不会进入死循环
    // Keep '$' and the channel before the length field of the second rtp. header_size is at least 3 here, so it always goes beyond the position of the first
    // ssrc and never enters an infinite loop
    return ssrc_ptr1 - kSSRCOffset - kInterleavedSize;
}

const char *RtpSession::searchByPsHeaderFlag(const char *data, size_t len, uint32_t &ssrc,
                                             bool &search_rtp_finished, bool &search_rtp, bool &interleaved) {
    InfoL << "尝试rtp搜索PsSystemHeaderFlag..._ssrc=" << ssrc;
    // flag至少要在 kPSHeaderOffset 之后，否则回退得到的 rtp_ptr 会落在 data 之前  [AUTO-TRANSLATED:77a18970]
    // The flag must be at least kPSHeaderOffset bytes in, otherwise the rewound rtp_ptr falls before data
    const char *rtp_ptr = data;
    const char *rtp_data_ptr = nullptr;
    ssize_t rtp_data_len = 0;
    while (true) {
        auto ps_header_flag_ptr = findPsHeaderFlag(rtp_ptr, data + (ssize_t)len - rtp_ptr, (ssize_t)kPSHeaderOffset);
        if (!ps_header_flag_ptr) {
            InfoL << "rtp搜索flag失败，丢弃rtp数据为：" << len;
            return nullptr;
        }
        rtp_ptr = ps_header_flag_ptr - kPSHeaderOffset;
        rtp_data_ptr = rtp_ptr + 2;
        rtp_data_len = data + (ssize_t)len - rtp_data_ptr;
        // 以下两种情况不能用于恢复，继续搜索下一个：
        // 1. flag与rtp头的间隔不是固定值，推算出的位置不是rtp，例如ehome的rtp头后多一个字节
        // 2. 长度字段之前的数据已不在缓冲区内，无法得知是2字节还是4字节的rtp头；已知ssrc时，收到下一个rtp后可通过ssrc恢复
        // It can not be used for the recovery in these two cases, search for the next one:
        // 1. The distance between the flag and the rtp header is not the fixed one, so the deduced position is not rtp, e.g. there is one more byte after the
        //    rtp header of ehome
        // 2. The data before the length field is no longer in the buffer, so it is unknown whether it is a 2-byte or 4-byte rtp header. If the ssrc is known,
        //    it can be recovered by the ssrc after the next rtp is received
        if (isRtp(rtp_data_ptr, rtp_data_len) && (!ssrc || rtp_ptr - data >= (ssize_t)kInterleavedSize)) {
            break;
        }
        ++rtp_ptr;
    }
    // 长度字段之前是'$'时为4字节的rtp头，恢复点必须包含它；若只是上一个包的数据恰好为'$'，首包仍能正确分包，下一个包会重新识别为2字节的rtp头
    // It is a 4-byte rtp header if '$' is before the length field, and the recovery point must include it. If it is just the data of the previous packet that
    // happens to be '$', the first packet is still split correctly, and the next one is recognized as a 2-byte rtp header again
    interleaved = rtp_ptr - data >= (ssize_t)kInterleavedSize && *(rtp_ptr - kInterleavedSize) == '$';
    if (interleaved) {
        rtp_ptr -= kInterleavedSize;
    }
    search_rtp_finished = true;
    if (rtp_ptr == data) {
        // 停止搜索rtp，否则会进入死循环  [AUTO-TRANSLATED:319eefa7]
        // Stop searching for rtp, otherwise it will enter an infinite loop
        search_rtp = false;
    }
    InfoL << "rtp搜索flag成功，tcp上下文恢复成功，丢弃的rtp残余数据为：" << rtp_ptr - data;

    // TODO or Not ? 更新设置ssrc  [AUTO-TRANSLATED:9c21db0a]
    // TODO or Not ? Update setting ssrc
    uint32_t rtp_ssrc = 0;
    if (getSSRC(rtp_data_ptr, rtp_data_len, rtp_ssrc)) {
        ssrc = rtp_ssrc;
        InfoL << "设置ssrc为：" << ssrc;
    } else {
        WarnL << "从搜索结果获取ssrc失败，保持原ssrc=" << ssrc;
    }
    // RtpServer::updateSSRC(uint32_t ssrc)
    return rtp_ptr;
}

}//namespace mediakit
#endif//defined(ENABLE_RTPPROXY)
