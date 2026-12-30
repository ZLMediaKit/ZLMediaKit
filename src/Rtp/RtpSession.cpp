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

const char *RtpSession::onRtpTooLarge(const char *data, size_t len) {
    WarnL << "rtp包长度异常(" << len << ")，发送端可能缓存溢出并覆盖，开始搜索ssrc以便恢复上下文";
    _search_rtp = true;
    // 只丢弃一个字节，其后的数据可能都是正常的包
    // Only one byte is discarded, the data after it may be normal packets
    return data + 1;
}

ssize_t RtpSession::onRecvHeader(const char *data, size_t len) {
    if (!_search_rtp) {
        return RtpSplitter::onRecvHeader(data, len);
    }
    // 搜索上下文期间，这一段是待丢弃的残余数据，不是完整的rtp包，不能按包解析
    // While searching for the context, this segment is residual data to be discarded, not a complete rtp packet
    return 0;
}

const char *RtpSession::onSearchPacketTail(const char *data, size_t len) {
    if (_search_rtp) {
        bool found = false, interleaved = false;
        auto rtp_ptr = searchRtp(data, len, _ssrc, found, interleaved);
        if (!found || rtp_ptr != data) {
            // 返回位置之前的数据会被丢弃，然后从该位置再次搜索
            // The data before the returned position will be discarded, then the search goes on from this position
            return rtp_ptr;
        }
        InfoP(this) << "tcp上下文恢复成功, ssrc:" << _ssrc;
        _search_rtp = false;
        resetHeaderFormat(interleaved);
    }
    return RtpSplitter::onSearchPacketTail(data, len);
}

const char *RtpSession::searchRtp(const char *data, size_t len, uint32_t ssrc, bool &found, bool &interleaved) {
    GET_CONFIG(uint32_t, rtpMaxSize, Rtp::kRtpMaxSize);
    // rtp长度字段，4字节的rtp头中它之前是'$'和通道号
    // The length field of the rtp, it follows '$' and the channel in the 4-byte rtp header
    static constexpr size_t kLengthSize = 2;
    static constexpr size_t kInterleavedSize = 2;
    static constexpr size_t kHeaderSize = RtpPacket::kRtpHeaderSize;
    // 首个rtp之后必须以相同格式的包头相接的包数。只检查一个包不能确定包头格式：
    // 首个rtp的末尾被截断时，它的长度可能恰好落在后面某个包之前，看似另一种格式；而再下一个包的位置由后者自身的长度决定，与格式不符
    // The number of packets which must follow the first rtp with the same header format. The format can not be determined from a single one: if the end of the
    // first rtp is cut off, its length may happen to end before one of the later packets, which looks like another format. The position of the packet after that
    // one is given by its own length, and does not match this format
    static constexpr int kFollowingCount = 2;
    // 首个rtp之后最多检查的帧数。流中可能夹有私有数据或空帧，正常接收时只是忽略，因此搜索时也跳过，但不计入上面的包数；每个rtp之后有两个这样的帧时，需要检查6个。
    // ssrc未知时，被跳过的数据可能正是错误位置的证据，因此不跳过
    // The maximum number of frames which are checked after the first rtp. There may be private data or empty frames in the stream. They are just ignored while
    // receiving normally, so the search skips them as well, but does not count them as the packets above; if two of them follow each rtp, 6 frames have to be
    // checked. If the ssrc is unknown, the skipped data may be the very evidence of a wrong position, so nothing is skipped
    const int max_frames = ssrc ? 3 * kFollowingCount : kFollowingCount;

    found = false;
    // 首个因数据不够而无法判断的位置
    // The first position that can not be judged yet, because there is not enough data
    size_t pending = len;
    size_t pos = 0;
    for (; pos + kLengthSize + kHeaderSize <= len; ++pos) {
        auto rtp = data + pos + kLengthSize;
        uint32_t rtp_ssrc = 0;
        if (!isRtp(rtp, kHeaderSize) || !getSSRC(rtp, kHeaderSize, rtp_ssrc) || (ssrc && rtp_ssrc != ssrc)) {
            continue;
        }
        // 长度字段之前的数据：没有，或'$'和通道号，后者之前可能还有ehome私有头
        // The data before the length field: nothing, or '$' and the channel, which may follow the ehome private header
        const bool has_dollar = pos >= kInterleavedSize && data[pos - kInterleavedSize] == '$';
        for (size_t prefix_size : { (size_t)0, kInterleavedSize, kEhomeHeaderSize + kInterleavedSize }) {
            interleaved = prefix_size != 0;
            if (interleaved && !has_dollar) {
                break;
            }
            // 4字节的rtp头可能是ehome，它的rtp头之后多一个'\r'，不计入rtp的长度
            // The 4-byte rtp header may be ehome, which has another byte '\r' after the rtp header, it does not count as the length of the rtp
            const size_t max_len = 1024 * rtpMaxSize + (interleaved ? 1 : 0);
            auto cur = pos;
            int following = 0;
            bool same_ssrc = false, confirmed = false;
            for (int i = 0; i < max_frames && !confirmed; ++i) {
                size_t rtp_len = (uint8_t)data[cur] << 8 | (uint8_t)data[cur + 1];
                if (rtp_len > max_len) {
                    // 恢复后读到超长的长度时会重新搜索，因此不必再检查其后的数据；如果首个rtp之后已有相同ssrc的rtp，它就是流中真实的包，不能丢弃
                    // The search starts again when a length that is too large is read after the recovery, so the data after it is not checked. If there is already an
                    // rtp with the same ssrc after the first one, the first one is a real packet of the stream and must not be discarded
                    confirmed = same_ssrc;
                    break;
                }
                // 首个必须是rtp，其后的可能是更短的rtcp或其他数据
                // The first one must be rtp, the later ones may be rtcp or other data, which can be shorter
                if (i == 0 && rtp_len < kHeaderSize) {
                    break;
                }
                cur += kLengthSize + rtp_len + prefix_size;
                if (cur + kLengthSize + kHeaderSize > len) {
                    pending = (std::min)(pending, pos);
                    break;
                }
                if ((interleaved && data[cur - kInterleavedSize] != '$')
                    || (prefix_size > kInterleavedSize && !isEhome(data + cur - prefix_size, prefix_size))) {
                    break;
                }
                auto next_rtp = data + cur + kLengthSize;
                // 也可能是rtcp，两者的版本号位置相同
                // It may be rtcp as well, the version is at the same position in both of them
                if ((uint8_t)next_rtp[0] >> 6 != RtpPacket::kRtpVersion) {
                    // 以4字节的rtp头或ehome私有头开头时，说明实际上不是2字节的rtp头。私有数据的长度字段也可能恰好像它们，因此还要检查真正的包头一定有的'$'：
                    // 首个rtp的长度字段之前，或ehome私有头之后
                    // If it begins with the 4-byte rtp header or the ehome private header, it is not the 2-byte rtp header in fact. The length field of private data may
                    // happen to look like them as well, so the '$' which the real headers always have is also checked: before the length field of the first rtp, or
                    // after the ehome private header
                    bool is_interleaved = has_dollar && data[cur] == '$';
                    bool is_ehome = isEhome(data + cur, len - cur) && cur + kEhomeHeaderSize < len && data[cur + kEhomeHeaderSize] == '$';
                    if (!ssrc || (!interleaved && (is_interleaved || is_ehome))) {
                        break;
                    }
                    continue;
                }
                uint32_t next_ssrc = 0;
                getSSRC(next_rtp, kHeaderSize, next_ssrc);
                // ssrc未知时，两个ssrc都来自待检查的数据，不足以确认，因此序号也必须相接，中间可能有其他包
                // If the ssrc is unknown, both of them come from the data being checked, which is not enough to confirm it, so the sequence numbers must follow
                // each other as well, there may be another packet between them
                uint16_t seq_diff = ((uint8_t)next_rtp[2] << 8 | (uint8_t)next_rtp[3]) - ((uint8_t)rtp[2] << 8 | (uint8_t)rtp[3]);
                same_ssrc = same_ssrc || (next_ssrc == rtp_ssrc && (ssrc || (seq_diff && seq_diff <= kFollowingCount)));
                // 其他的可以是rtcp或其他ssrc的rtp
                // The others may be rtcp or rtp with another ssrc
                confirmed = ++following >= kFollowingCount && same_ssrc;
            }
            if (confirmed) {
                found = true;
                return data + pos - (interleaved ? kInterleavedSize : 0);
            }
        }
    }
    // 之前的位置都已排除，不必保留，避免重复扫描；'$'和通道号可能在其之前，需要保留
    // All the positions before are excluded, so they are not kept and not scanned again; '$' and the channel may be before it and have to be kept
    pos = (std::min)(pos, pending);
    return data + (pos > kInterleavedSize ? pos - kInterleavedSize : 0);
}

}//namespace mediakit
#endif//defined(ENABLE_RTPPROXY)
