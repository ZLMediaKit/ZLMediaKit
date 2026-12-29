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
        // tcp上下文正常，不用搜索  [AUTO-TRANSLATED:cab86669]
        // Tcp context is normal, no need to search
        return RtpSplitter::onSearchPacketTail(data, len);
    }
    bool found = false, interleaved = false;
    auto rtp_ptr = searchRtp(data, len, _ssrc, found, interleaved);
    if (!found) {
        // 返回位置之前的数据会被丢弃
        // The data before the returned position will be discarded
        return rtp_ptr;
    }
    InfoP(this) << "tcp上下文恢复成功, ssrc:" << _ssrc;
    resetHeaderFormat(interleaved);
    if (rtp_ptr == data) {
        _search_rtp = false;
        return RtpSplitter::onSearchPacketTail(data, len);
    }
    _search_rtp_finished = true;
    return rtp_ptr;
}

const char *RtpSession::searchRtp(const char *data, size_t len, uint32_t ssrc, bool &found, bool &interleaved) {
    GET_CONFIG(uint32_t, rtpMaxSize, Rtp::kRtpMaxSize);
    // rtp长度字段，4字节的rtp头中它之前是'$'和通道号
    // The length field of the rtp, it follows '$' and the channel in the 4-byte rtp header
    static constexpr size_t kLengthSize = 2;
    static constexpr size_t kInterleavedSize = 2;
    static constexpr size_t kHeaderSize = RtpPacket::kRtpHeaderSize;

    found = false;
    // 首个因数据不够而无法判断的位置
    // The first position that can not be judged yet, because there is not enough data
    size_t pending = len;
    size_t pos = 0;
    for (; pos + kLengthSize + kHeaderSize <= len; ++pos) {
        size_t rtp_len = (uint8_t)data[pos] << 8 | (uint8_t)data[pos + 1];
        auto rtp_pos = pos + kLengthSize;
        uint32_t rtp_ssrc = 0;
        if (rtp_len < kHeaderSize || rtp_len > 1024 * rtpMaxSize || !isRtp(data + rtp_pos, kHeaderSize)
            || !getSSRC(data + rtp_pos, kHeaderSize, rtp_ssrc) || (ssrc && rtp_ssrc != ssrc)) {
            continue;
        }
        // 该长度之后必须是相同ssrc的rtp。两者之间为2字节的长度字段，或以'$'开头的4字节，后者之前可能还有ehome私有头
        // An rtp with the same ssrc must follow after this length. Between them is the 2-byte length field, or 4 bytes beginning with '$', which may follow
        // the ehome private header
        for (size_t header_size : { kLengthSize, kInterleavedSize + kLengthSize, kEhomeHeaderSize + kInterleavedSize + kLengthSize }) {
            auto next_pos = rtp_pos + rtp_len + header_size;
            if (next_pos + kHeaderSize > len) {
                pending = (std::min)(pending, pos);
                break;
            }
            interleaved = header_size != kLengthSize;
            auto next_begin = next_pos - kLengthSize - (interleaved ? kInterleavedSize : 0);
            uint32_t next_ssrc = 0;
            if (!isRtp(data + next_pos, kHeaderSize) || !getSSRC(data + next_pos, kHeaderSize, next_ssrc) || next_ssrc != rtp_ssrc
                || (interleaved && data[next_begin] != '$')) {
                continue;
            }
            found = true;
            if (!interleaved) {
                return data + pos;
            }
            // 首个rtp的'$'已损坏或不在缓冲区内时，从第二个rtp恢复
            // If '$' of the first rtp is damaged or not in the buffer, recover from the second one
            return data + (pos >= kInterleavedSize && data[pos - kInterleavedSize] == '$' ? pos - kInterleavedSize : next_begin);
        }
    }
    // 之前的位置都已排除，不必保留，避免重复扫描；'$'和通道号可能在其之前，需要保留
    // All the positions before are excluded, so they are not kept and not scanned again; '$' and the channel may be before it and have to be kept
    pos = (std::min)(pos, pending);
    return data + (pos > kInterleavedSize ? pos - kInterleavedSize : 0);
}

}//namespace mediakit
#endif//defined(ENABLE_RTPPROXY)
