/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#include <iostream>
#include <functional>
#include <algorithm>
#include <cctype>
#include <srtp2/srtp.h>
#include "Util/base64.h"
#include "Network/sockutil.h"
#include "Common/config.h"
#include "Nack.h"
#include "RtpExt.h"
#include "Rtcp/Rtcp.h"
#include "Rtcp/RtcpFCI.h"
#include "Rtcp/RtcpContext.h"
#include "Rtsp/Rtsp.h"
#include "Rtsp/RtpReceiver.h"
#include "WebRtcTransport.h"

#include "WebRtcEchoTest.h"
#include "WebRtcPlayer.h"
#include "WebRtcPusher.h"
#include "WebRtcTalk.h"
#include "Rtsp/RtspMediaSourceImp.h"

#define RTP_SSRC_OFFSET 1
#define RTX_SSRC_OFFSET 2
#define RTP_CNAME "zlmediakit-cname"
#define RTP_LABEL "zlmediakit-track"
#define RTP_MSLABEL "zlmediakit-stream"

using namespace std;

using namespace toolkit;
namespace mediakit {

// RTC配置项目  [AUTO-TRANSLATED:19940011]
// RTC configuration project
namespace Rtc {
#define RTC_FIELD "rtc."
// rtp和rtcp接受超时时间  [AUTO-TRANSLATED:0f318cc0]
// rtp and rtcp receive timeout
const string kTimeOutSec = RTC_FIELD "timeoutSec";
// 服务器外网ip  [AUTO-TRANSLATED:23283ba6]
// Server external network ip
const string kExternIP = RTC_FIELD "externIP";
const string kInterfaces = RTC_FIELD "interfaces";
// 设置remb比特率，非0时关闭twcc并开启remb。该设置在rtc推流时有效，可以控制推流画质  [AUTO-TRANSLATED:412801db]
// Set remb bitrate, when it is not 0, turn off twcc and turn on remb. This setting is valid when rtc pushes the stream, and can control the pushing stream quality
const string kRembBitRate = RTC_FIELD "rembBitRate";
// webrtc单端口udp服务器  [AUTO-TRANSLATED:d17271ea]
// webrtc single-port udp server
const string kPort = RTC_FIELD "port";
const string kTcpPort = RTC_FIELD "tcpPort";
// webrtc SignalingServerPort udp server
const string kSignalingPort = RTC_FIELD "signalingPort";
const string kSignalingSslPort = RTC_FIELD "signalingSslPort";
// webrtc iceServer udp server
const string kIcePort = RTC_FIELD "icePort";
const string kIceTcpPort = RTC_FIELD "iceTcpPort";
// webrtc enable turn or only enable stun
const string kEnableTurn = RTC_FIELD "enableTurn";
// webrtc ice ufrag and pwd  [AUTO-TRANSLATED:2f0d1b3c]
const string kIceUfrag = RTC_FIELD "iceUfrag";
const string kIcePwd = RTC_FIELD "icePwd";
const string kIceTransportPolicy = RTC_FIELD "iceTransportPolicy";
// UDP ICE 会话空闲超时(秒)，0 为关闭
const string kIceSessionTimeoutSec = RTC_FIELD "iceSessionTimeoutSec";

// 比特率设置  [AUTO-TRANSLATED:2c75f5bc]
// Bitrate setting
const string kStartBitrate = RTC_FIELD "start_bitrate";
const string kMaxBitrate = RTC_FIELD "max_bitrate";
const string kMinBitrate = RTC_FIELD "min_bitrate";

// 数据通道设置  [AUTO-TRANSLATED:2dc48bc3]
// Data channel setting
const string kDataChannelEcho = RTC_FIELD "datachannel_echo";
const string kPreferredTcp = RTC_FIELD "preferred_tcp";

// 音频jitter buffer参数  [AUTO-TRANSLATED]
// Audio jitter buffer parameters
// 音频包最大排序缓存个数  [AUTO-TRANSLATED]
// Maximum number of audio rtp sort cache
const string kJitterAudioMaxCache = RTC_FIELD "jitterAudioMaxCache";
// 音频jitter buffer最大延迟，单位毫秒  [AUTO-TRANSLATED]
// Audio jitter buffer maximum latency, in milliseconds
const string kJitterAudioMaxMS = RTC_FIELD "jitterAudioMaxMS";
// 音频jitter buffer最大跳跃rtp包数  [AUTO-TRANSLATED]
// Audio jitter buffer maximum rtp packet jump
const string kJitterAudioMaxJump = RTC_FIELD "jitterAudioMaxJump";

static onceToken token([]() {
    mINI::Instance()[kTimeOutSec] = 15;
    mINI::Instance()[kExternIP] = "";
    mINI::Instance()[kInterfaces] = "";
    mINI::Instance()[kRembBitRate] = 0;
    mINI::Instance()[kPort] = 8000;
    mINI::Instance()[kTcpPort] = 8000;

    mINI::Instance()[kStartBitrate] = 0;
    mINI::Instance()[kMaxBitrate] = 0;
    mINI::Instance()[kMinBitrate] = 0;

    mINI::Instance()[kDataChannelEcho] = true;

    mINI::Instance()[kSignalingPort] = 0;
    mINI::Instance()[kSignalingSslPort] = 0;
    mINI::Instance()[kIcePort] = 0;
    mINI::Instance()[kIceTcpPort] = 0;
    mINI::Instance()[kEnableTurn] = 1;
    mINI::Instance()[kIceTransportPolicy] = 0;  // 默认值：不限制(kAll)
    mINI::Instance()[kIceSessionTimeoutSec] = 60;
    mINI::Instance()[kIceUfrag] = "ZLMediaKit";
    mINI::Instance()[kIcePwd] = "ZLMediaKit";
    mINI::Instance()[kPreferredTcp] = 0;

    mINI::Instance()[kJitterAudioMaxCache] = 10;
    mINI::Instance()[kJitterAudioMaxMS] = 300;
    mINI::Instance()[kJitterAudioMaxJump] = 5;
});

} // namespace Rtc

static atomic<uint64_t> s_key { 0 };

static std::string getServerPrefix() {
    // stun_user_name格式: base64(ip+udp_port+tcp_port) + _ + number  [AUTO-TRANSLATED:cc3c5902]
    // stun_user_name format: base64(ip+udp_port+tcp_port) + _ + number
    // 其中ip为二进制char[4], udp_port/tcp_port为大端 uint16.  [AUTO-TRANSLATED:92ea5521]
    // Where ip is binary char[4], udp_port/tcp_port is big-endian uint16.
    // number为自增长数，确保短时间内唯一  [AUTO-TRANSLATED:d31aada9]
    // number is an auto-incrementing number, ensuring uniqueness in a short period of time
    GET_CONFIG(uint16_t, udp_port, Rtc::kPort);
    GET_CONFIG(uint16_t, tcp_port, Rtc::kTcpPort);
    char buf[8];
    auto host = SockUtil::get_local_ip();
    auto addr = SockUtil::make_sockaddr(host.data(), udp_port);
    // 拷贝ipv4地址  [AUTO-TRANSLATED:49c16eed]
    // Copy ipv4 address
    memcpy(buf, &(reinterpret_cast<sockaddr_in *>(&addr)->sin_addr), 4);
    // 拷贝udp端口  [AUTO-TRANSLATED:ebb750d3]
    // Copy udp port
    memcpy(buf + 4, &(reinterpret_cast<sockaddr_in *>(&addr)->sin_port), 2);
    // tcp端口转大端模式  [AUTO-TRANSLATED:4f2293de]
    // Convert tcp port to big-endian mode
    addr = SockUtil::make_sockaddr(host.data(), tcp_port);
    // 拷贝tcp端口  [AUTO-TRANSLATED:23191878]
    // Copy tcp port
    memcpy(buf + 6, &(reinterpret_cast<sockaddr_in *>(&addr)->sin_port), 2);
    // RFC 5245 §15.4: ice-char = ALPHA / DIGIT / "+" / "/"
    auto ret = encodeBase64(string(buf, 8));
    // Remove base64 '=' padding (not a valid ice-char)
    ret.erase(std::remove(ret.begin(), ret.end(), '='), ret.end());
    // Use '/' separator instead of '_' (not a valid ice-char)
    ret += '/';
    InfoL << "MediaServer(" << host << ":" << udp_port << ":" << tcp_port << ") prefix: " << ret;
    return ret;
}

static std::string mappingCandidateTypeEnum2Str(CandidateInfo::AddressType type) {
    switch (type) {
        case CandidateInfo::AddressType::HOST: return "host";
        case CandidateInfo::AddressType::SRFLX: return "srflx";
        case CandidateInfo::AddressType::PRFLX: return "prflx";
        case CandidateInfo::AddressType::RELAY: return "relay";
        default: break;
    }
    return "invalid";
}

static CandidateInfo::AddressType mappingCandidateTypeStr2Enum(const std::string &type) {
    if (strcasecmp(type.c_str(), "host") == 0) {
        return CandidateInfo::AddressType::HOST;
    }
    if (strcasecmp(type.c_str(), "srflx") == 0) {
        return CandidateInfo::AddressType::SRFLX;
    }
    if (strcasecmp(type.c_str(), "prflx") == 0) {
        return CandidateInfo::AddressType::PRFLX;
    }
    if (strcasecmp(type.c_str(), "relay") == 0) {
        return CandidateInfo::AddressType::RELAY;
    }
    return CandidateInfo::AddressType::INVALID;
}

// 根据RFC 5245标准计算foundation
// 1. IP地址类型（IPv4/IPv6）
// 2. 传输协议（UDP/TCP）
// 3. 候选类型（host/srflx/prflx/relay）
// 4. STUN/TURN服务器地址（对于srflx和relay类型）
static std::string calculateFoundation(const std::string& ip, const std::string& proto, const std::string& type, const std::string& stun_server = "") {
    // 将协议和类型转换为小写以确保一致性
    std::string proto_lower = proto;
    std::string type_lower = type;
    std::transform(proto_lower.begin(), proto_lower.end(), proto_lower.begin(), ::tolower);
    std::transform(type_lower.begin(), type_lower.end(), type_lower.begin(), ::tolower);

    std::string foundation_base = type_lower + "-" + ip + "-" + proto_lower;

    // 对于server reflexive和relay候选，需要包含STUN/TURN服务器地址
    if ((type_lower == "srflx" || type_lower == "relay") && !stun_server.empty()) {
        foundation_base += "-" + stun_server;
    }

    std::hash<std::string> hasher;
    size_t hash_value = hasher(foundation_base);
    char foundation_str[9];
    snprintf(foundation_str, sizeof(foundation_str), "%08x", (unsigned int)(hash_value & 0xFFFFFFFF));
    return foundation_str;
}

static SdpAttrCandidate::Ptr makeIceCandidate(std::string ip, uint16_t port, uint32_t priority = 100,
    const std::string &proto = "udp", const std::string &type = "host",
    const std::string &base_host = "", uint16_t base_port = 0, const std::string &stun_server = "") {
    auto candidate = std::make_shared<SdpAttrCandidate>();
    candidate->foundation = calculateFoundation(ip, proto, type, stun_server);
    candidate->component = 1;
    candidate->transport = proto;
    candidate->priority = priority;
    candidate->address = std::move(ip);
    candidate->port = port;
    candidate->type = type;
    if (strcasecmp(proto.c_str(), "tcp") == 0) {
        candidate->type += " tcptype passive";
    }

    if (type != "host" && !base_host.empty() && base_port > 0) {
        candidate->arr.emplace_back("raddr", base_host);
        candidate->arr.emplace_back("rport", std::to_string(base_port));
    }

    return candidate;
}

static CandidateInfo::Ptr makeCandidateInfoBySdpAttr(const SdpAttrCandidate& candidate_attr, const std::string& ufrag, const std::string& pwd) {
    auto candidate = std::make_shared<CandidateInfo>();
    candidate->_type = mappingCandidateTypeStr2Enum(candidate_attr.type);
    candidate->_priority = candidate_attr.priority;

    candidate->_addr._host = candidate_attr.address;
    candidate->_addr._port = candidate_attr.port;
    candidate->_base_addr._host = candidate->_addr._host;
    candidate->_base_addr._port = candidate->_addr._port;
    candidate->_priority = candidate_attr.priority;
    candidate->_ufrag = ufrag;
    candidate->_pwd = pwd;

    if (CandidateInfo::AddressType::HOST == candidate->_type) {
        candidate->_base_addr = candidate->_addr;
    } else {
        for (auto &pr : candidate_attr.arr) {
            if (pr.first == "raddr") {
                candidate->_base_addr._host = pr.second;
            }
            if (pr.first == "rport") {
                candidate->_base_addr._port = atoi(pr.second.data());
            }
        }
    }

    if (strcasecmp(candidate_attr.transport.c_str(), "udp") == 0) {
        candidate->_transport = CandidateTuple::TransportType::UDP;
        candidate->_secure = CandidateTuple::SecureType::NOT_SECURE;
    } else if (strcasecmp(candidate_attr.transport.c_str(), "tcp") == 0) {
        candidate->_transport = CandidateTuple::TransportType::TCP;
        candidate->_secure = CandidateTuple::SecureType::NOT_SECURE;
    }

    return candidate;
}

const char* WebRtcTransport::SignalingProtocolsStr(SignalingProtocols protocol) {
    switch (protocol) {
        case SignalingProtocols::WHEP_WHIP: return "whep_whip";
        case SignalingProtocols::WEBSOCKET: return "websocket";
        default: return "invalid";
    }
}

const char* WebRtcTransport::RoleStr(Role role) {
    switch (role) {
    case Role::CLIENT: return "client";
    case Role::PEER:   return "peer";
    default:           return "none";
    }
}

WebRtcTransport::WebRtcTransport(const EventPoller::Ptr &poller) {
    _poller = poller;
    // 防止ip发生变化，getServerPrefix()函数只执行一次获取ip
    _identifier = getServerPrefix() + to_string(++s_key);
    _packet_pool.setSize(64);
}

void WebRtcTransport::onCreate() {
    _dtls_transport = std::make_shared<RTC::DtlsTransport>(_poller, this);
    IceAgent::Role role = IceAgent::Role::Controlling;
    IceAgent::Implementation implementation = IceAgent::Implementation::Full;

    if (_role == Role::PEER) {
        role = IceAgent::Role::Controlled;
        if (_signaling_protocols == SignalingProtocols::WHEP_WHIP) {
            implementation = IceAgent::Implementation::Lite;
        }
    }

    _ice_agent = std::make_shared<RTC::IceAgent>(this, implementation, role, _identifier, makeRandStr(24), getPoller());
    _ice_agent->initialize();
}

void WebRtcTransport::onDestory() {
#ifdef ENABLE_SCTP
    _sctp = nullptr;
#endif
    _dtls_transport = nullptr;
    _ice_agent = nullptr;
}

const string &WebRtcTransport::getIdentifier() const {
    return _identifier;
}

const std::string &WebRtcTransport::deleteRandStr() const {
    if (_delete_rand_str.empty()) {
        _delete_rand_str = makeRandStr(32);
    }
    return _delete_rand_str;
}

void WebRtcTransport::getTransportInfo(const std::function<void(Json::Value)>& callback) const {
    if (!callback) {
        return;
    }

    std::weak_ptr<const WebRtcTransport> weak_self = shared_from_this();
    _poller->async([weak_self, callback]() {
        Json::Value result;
        auto strong_self = weak_self.lock();
        if (!strong_self) {
            result["error"] = "Transport object destroyed";
            callback(std::move(result));
            return;
        }

        try {
            result["transport_id"] = strong_self->_identifier;
            result["role"] = RoleStr(strong_self->_role);
            result["signaling_protocol"] = SignalingProtocolsStr(strong_self->_signaling_protocols);

            result["has_offer_sdp"] = (strong_self->_offer_sdp != nullptr);
            result["has_answer_sdp"] = (strong_self->_answer_sdp != nullptr);
            result["dtls_state"] = strong_self->_dtls_transport? "connected" : "disconnected";
            result["srtp_send_ready"] = (strong_self->_srtp_session_send != nullptr);
            result["srtp_recv_ready"] = (strong_self->_srtp_session_recv != nullptr);

            // ICE 连接检查列表信息
            if (strong_self->_ice_agent) {
                Json::Value ice_info = strong_self->_ice_agent->getChecklistInfo();
                result["ice_checklists"] = ice_info;
            } else {
                result["ice_checklists"] = Json::nullValue;
            }


        } catch (const std::exception& ex) {
            result["error"] = std::string("Exception occurred: ") + ex.what();
        }

        callback(std::move(result));
    });
}

void WebRtcTransport::gatheringCandidate(IceServerInfo::Ptr ice_server, onGatheringCandidateCB cb) {
    _on_gathering_candidate = std::move(cb);
    _ice_agent->setIceServer(ice_server);
    return _ice_agent->gatheringCandidate(ice_server, true, ice_server->_schema == IceServerInfo::SchemaType::TURN);
}

void WebRtcTransport::connectivityCheck(SdpAttrCandidate candidate_attr, const std::string& ufrag, const std::string& pwd) {
    DebugL;
    auto candidate = makeCandidateInfoBySdpAttr(candidate_attr, ufrag, pwd);
    return _ice_agent->connectivityCheck(*candidate);
}

void WebRtcTransport::connectivityCheckForSFU() {
    DebugL;
    // Connectivity Checks 连通性测试

    auto answer_sdp = answerSdp();
    // TODO: 暂不支持每个媒体源,RTP,RTCP独立的candidates
    for (auto &media : answer_sdp->media) {
        for (auto &item : media.candidate) {
            auto candidate = makeCandidateInfoBySdpAttr(item, media.ice_ufrag, media.ice_pwd);
            _ice_agent->gatheringCandidate(candidate, false, false);
            _ice_agent->connectivityCheck(*candidate);
        }
    }
}

//////////////////////////////////////////////////////////////////////////////////////////////////////////////////////

void WebRtcTransport::onIceTransportCompleted() {
    InfoL << getIdentifier();

    if (!_answer_sdp) {
        onShutdown(SockException(Err_other, "answer sdp not ready"));
        return;
    }

    _recv_ticker.resetTime();
    auto timeout = getTimeOutSec();
    weak_ptr<WebRtcTransport> weakSelf = static_pointer_cast<WebRtcTransport>(shared_from_this());
    _check_timer = std::make_shared<Timer>(timeout / 2, [weakSelf, timeout]() {
        auto strongSelf = weakSelf.lock();
        if (!strongSelf) {
            return false;
        }
        if (strongSelf->_recv_ticker.elapsedTime() > timeout * 1000) {
            // 接收媒体数据包超时
            strongSelf->onShutdown(SockException(Err_timeout, "webrtc data receive timeout"));
            return false;
        }

        return true;
    }, getPoller());

    if ((getRole() == Role::PEER && _answer_sdp->media[0].role == DtlsRole::passive)
        || (getRole() == Role::CLIENT && _answer_sdp->media[0].role == DtlsRole::active)) {
        _dtls_transport->Run(RTC::DtlsTransport::Role::SERVER);
    } else {
        _dtls_transport->Run(RTC::DtlsTransport::Role::CLIENT);
    }
}

void WebRtcTransport::onIceTransportDisconnected() {
    InfoL << getIdentifier();
}

void WebRtcTransport::onIceTransportSelectedTuple(const IceTransport::Pair::Ptr& pair) {
    if (pair && pair->_socket) {
        pair->_socket->setSendFlushFlag(false);
    }
}

void WebRtcTransport::onIceTransportGatheringCandidate(const IceTransport::Pair::Ptr &pair, const CandidateInfo &candidate) {
    InfoL << getIdentifier() << " get local candidate type " << candidate.dumpString();
    if (_on_gathering_candidate) {
        auto type = mappingCandidateTypeEnum2Str(candidate._type);
        auto sdpAttrCandidate = makeIceCandidate(candidate._addr._host, candidate._addr._port, candidate._priority, "udp", type, candidate._base_addr._host, candidate._base_addr._port);
        _on_gathering_candidate(getIdentifier(), sdpAttrCandidate->toString(), candidate._ufrag, candidate._pwd);
    }
}

//////////////////////////////////////////////////////////////////////////////////////////////////////////////////////

void WebRtcTransport::setOnStartWebRTC(std::function<void()> on_start) {
    _on_start = std::move(on_start);
}

void WebRtcTransport::setRembBitrate(size_t remb_bitrate) {
    _remb_bitrate = remb_bitrate;
}

void WebRtcTransport::OnDtlsTransportConnected(
    const RTC::DtlsTransport *dtlsTransport, RTC::SrtpSession::CryptoSuite srtpCryptoSuite, uint8_t *srtpLocalKey,
    size_t srtpLocalKeyLen, uint8_t *srtpRemoteKey, size_t srtpRemoteKeyLen, std::string &remoteCert) {
    InfoL << getIdentifier();
    _srtp_session_send = std::make_shared<RTC::SrtpSession>(
        RTC::SrtpSession::Type::OUTBOUND, srtpCryptoSuite, srtpLocalKey, srtpLocalKeyLen);
    _srtp_session_recv = std::make_shared<RTC::SrtpSession>(
        RTC::SrtpSession::Type::INBOUND, srtpCryptoSuite, srtpRemoteKey, srtpRemoteKeyLen);
#ifdef ENABLE_SCTP
    _sctp = std::make_shared<RTC::SctpAssociationImp>(getPoller(), this, 128, 128, 262144, true);
    _sctp->TransportConnected();
#endif
    onStartWebRTC();
    if (_on_start) {
        _on_start();
    }
}

#pragma pack(push, 1)
struct DtlsHeader {
    uint8_t content_type;
    uint16_t dtls_version;
    uint16_t epoch;
    uint8_t seq[6];
    uint16_t length;
    uint8_t payload[1];
};
#pragma pack(pop)

void WebRtcTransport::OnDtlsTransportSendData(const RTC::DtlsTransport *dtlsTransport, const uint8_t *data, size_t len) {
    size_t offset = 0;
    while (offset < len) {
        auto *header = reinterpret_cast<const DtlsHeader *>(data + offset);
        auto length = ntohs(header->length) + offsetof(DtlsHeader, payload);
        sendSockData((char *)data + offset, length);
        offset += length;
    }
}

void WebRtcTransport::OnDtlsTransportConnecting(const RTC::DtlsTransport *dtlsTransport) {
    InfoL << getIdentifier();
}

void WebRtcTransport::OnDtlsTransportFailed(const RTC::DtlsTransport *dtlsTransport) {
    InfoL << getIdentifier();
    onShutdown(SockException(Err_shutdown, "dtls transport failed"));
}

void WebRtcTransport::OnDtlsTransportClosed(const RTC::DtlsTransport *dtlsTransport) {
    InfoL << getIdentifier();
    onShutdown(SockException(Err_shutdown, "dtls close notify received"));
}

void WebRtcTransport::OnDtlsTransportApplicationDataReceived(
    const RTC::DtlsTransport *dtlsTransport, const uint8_t *data, size_t len) {
#ifdef ENABLE_SCTP
    _sctp->ProcessSctpData(data, len);
#else
    InfoL << hexdump(data, len);
#endif
}

//////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
#ifdef ENABLE_SCTP
void WebRtcTransport::OnSctpAssociationConnecting(RTC::SctpAssociation *sctpAssociation) {
    TraceL << getIdentifier();
    try {
        NOTICE_EMIT(BroadcastRtcSctpConnectArgs, Broadcast::kBroadcastRtcSctpConnecting, *this);
    } catch (std::exception &ex) {
        WarnL << "Exception occurred: " << ex.what();
    }
}

void WebRtcTransport::OnSctpAssociationConnected(RTC::SctpAssociation *sctpAssociation) {
    InfoL << getIdentifier();
    try {
        NOTICE_EMIT(BroadcastRtcSctpConnectArgs, Broadcast::kBroadcastRtcSctpConnected, *this);
    } catch (std::exception &ex) {
        WarnL << "Exception occurred: " << ex.what();
    }
}

void WebRtcTransport::OnSctpAssociationFailed(RTC::SctpAssociation *sctpAssociation) {
    WarnL << getIdentifier();
    try {
        NOTICE_EMIT(BroadcastRtcSctpConnectArgs, Broadcast::kBroadcastRtcSctpFailed, *this);
    } catch (std::exception &ex) {
        WarnL << "Exception occurred: " << ex.what();
    }
}

void WebRtcTransport::OnSctpAssociationClosed(RTC::SctpAssociation *sctpAssociation) {
    InfoL << getIdentifier();
    try {
        NOTICE_EMIT(BroadcastRtcSctpConnectArgs, Broadcast::kBroadcastRtcSctpClosed, *this);
    } catch (std::exception &ex) {
        WarnL << "Exception occurred: " << ex.what();
    }
}

void WebRtcTransport::OnSctpAssociationSendData(
    RTC::SctpAssociation *sctpAssociation, const uint8_t *data, size_t len) {
    try {
        NOTICE_EMIT(BroadcastRtcSctpSendArgs, Broadcast::kBroadcastRtcSctpSend, *this, data, len);
    } catch (std::exception &ex) {
        WarnL << "Exception occurred: " << ex.what();
    }
    _dtls_transport->SendApplicationData(data, len);
}

void WebRtcTransport::OnSctpAssociationMessageReceived(
    RTC::SctpAssociation *sctpAssociation, uint16_t streamId, uint32_t ppid, const uint8_t *msg, size_t len) {
    InfoL << getIdentifier() << " " << streamId << " " << ppid << " " << len << " " << string((char *)msg, len);
    RTC::SctpStreamParameters params;
    params.streamId = streamId;

    GET_CONFIG(bool, datachannel_echo, Rtc::kDataChannelEcho);
    if (datachannel_echo) {
        // 回显数据  [AUTO-TRANSLATED:7868d3a4]
        // Echo data
        _sctp->SendSctpMessage(params, ppid, msg, len);
    }

    try {
        NOTICE_EMIT(BroadcastRtcSctpReceivedArgs, Broadcast::kBroadcastRtcSctpReceived, *this, streamId, ppid, msg, len);
    } catch (std::exception &ex) {
        WarnL << "Exception occurred: " << ex.what();
    }
}
#endif

void WebRtcTransport::sendDatachannel(uint16_t streamId, uint32_t ppid, const char *msg, size_t len) {
#ifdef ENABLE_SCTP
    if (_sctp) {
        RTC::SctpStreamParameters params;
        params.streamId = streamId;
        _sctp->SendSctpMessage(params, ppid, (uint8_t *)msg, len);
    }
#else
    WarnL << "WebRTC datachannel disabled!";
#endif
}

//////////////////////////////////////////////////////////////////////////////////////////////////////////////////////

void WebRtcTransport::sendSockData(const char *buf, size_t len, const IceTransport::Pair::Ptr &pair) {
    auto pkt = _packet_pool.obtain2();
    pkt->assign(buf, len);
    onSendSockData(std::move(pkt), true, pair);
}

Session::Ptr WebRtcTransport::getSession() const {
    auto pair = _ice_agent->getSelectedPair();
    return pair ? static_pointer_cast<Session>(pair->_socket->shared_from_this()) : nullptr;
}

void WebRtcTransport::removePair(const SocketHelper *socket) {
    _ice_agent->removePair(socket);
}

void WebRtcTransport::setOnShutdown(function<void(const SockException &ex)> cb) {
    _on_shutdown = cb ? std::move(cb) : [](const SockException &) {};
}

void WebRtcTransport::onShutdown(const SockException &ex) {
    TraceL << ex;
    _ex = ex;
    if (_on_shutdown) {
        _on_shutdown(ex);
    }
    if (_ice_agent) {
        for (auto &pair : _ice_agent->getPairs()) {
            if (pair->_socket) {
                pair->_socket->shutdown(ex);
            }
        }
    }
}

void WebRtcTransport::sendRtcpRemb(uint32_t ssrc, size_t bit_rate) {
    auto remb = FCI_REMB::create({ ssrc }, (uint32_t)bit_rate);
    auto fb = RtcpFB::create(PSFBType::RTCP_PSFB_REMB, remb.data(), remb.size());
    fb->ssrc = htonl(0);
    fb->ssrc_media = htonl(ssrc);
    sendRtcpPacket((char *)fb.get(), fb->getSize(), true);
}

void WebRtcTransport::sendRtcpPli(uint32_t ssrc) {
    auto pli = RtcpFB::create(PSFBType::RTCP_PSFB_PLI);
    pli->ssrc = htonl(0);
    pli->ssrc_media = htonl(ssrc);
    sendRtcpPacket((char *)pli.get(), pli->getSize(), true);
}

string getFingerprint(const string &algorithm_str, const std::shared_ptr<RTC::DtlsTransport> &transport) {
    auto algorithm = RTC::DtlsTransport::GetFingerprintAlgorithm(algorithm_str);
    for (auto &finger_prints : transport->GetLocalFingerprints()) {
        if (finger_prints.algorithm == algorithm) {
            return finger_prints.value;
        }
    }
    throw std::invalid_argument(StrPrinter << "不支持的加密算法:" << algorithm_str);
}

void WebRtcTransport::setRemoteDtlsFingerprint(SdpType type, const RtcSession &remote) {
    // 设置远端dtls签名  [AUTO-TRANSLATED:746d5f9c]
    // Set remote dtls signature
    auto &media = (type == SdpType::answer) ? _answer_sdp->media[0] : _offer_sdp->media[0];
    RTC::DtlsTransport::Fingerprint remote_fingerprint;
    remote_fingerprint.algorithm = RTC::DtlsTransport::GetFingerprintAlgorithm(media.fingerprint.algorithm);
    remote_fingerprint.value = media.fingerprint.hash;
    _dtls_transport->SetRemoteFingerprint(remote_fingerprint);
}

void WebRtcTransport::onRtcConfigure(RtcConfigure &configure) const {
    SdpAttrFingerprint fingerprint;
    fingerprint.algorithm = _offer_sdp ? _offer_sdp->media[0].fingerprint.algorithm : "sha-256";
    fingerprint.hash = getFingerprint(fingerprint.algorithm, _dtls_transport);
    configure.setDefaultSetting(_ice_agent->getUfrag(), _ice_agent->getPassword(), RtpDirection::sendrecv, fingerprint);

    if (_remb_bitrate == -1) {
        // 开启remb后关闭twcc，因为开启twcc后remb无效  [AUTO-TRANSLATED:8a8feca2]
        // Turn off twcc after turning on remb, because remb is invalid after turning on twcc
        GET_CONFIG(size_t, remb_bit_rate, Rtc::kRembBitRate);
        _remb_bitrate = remb_bit_rate;
    }
    configure.enableTWCC(!_remb_bitrate);
}

static void setSdpBitrate(RtcSession &sdp) {
    GET_CONFIG(size_t, max_bitrate, Rtc::kMaxBitrate);
    GET_CONFIG(size_t, min_bitrate, Rtc::kMinBitrate);
    GET_CONFIG(size_t, start_bitrate, Rtc::kStartBitrate);

    auto m = (RtcMedia *)(sdp.getMedia(TrackType::TrackVideo));
    if (m) {
        auto &plan = m->plan[0];
        if (max_bitrate) plan.fmtp["x-google-max-bitrate"] = std::to_string(max_bitrate);
        if (min_bitrate) plan.fmtp["x-google-min-bitrate"] = std::to_string(min_bitrate);
        if (start_bitrate) plan.fmtp["x-google-start-bitrate"] = std::to_string(start_bitrate);
    }
}

std::string WebRtcTransport::createOfferSdp() {
    try {
        RtcConfigure configure;
        onRtcConfigure(configure);
        _offer_sdp = configure.createOffer();
        return _offer_sdp->toString();
    } catch (exception &ex) {
        onShutdown(SockException(Err_shutdown, ex.what()));
        throw;
    }
}

std::string WebRtcTransport::getAnswerSdp(const string &offer) {
    try {
        // // 解析offer sdp ////  [AUTO-TRANSLATED:87c1f337]
        // // Parse offer sdp ////
        _offer_sdp = std::make_shared<RtcSession>();
        _offer_sdp->loadFrom(offer);
        onCheckSdp(SdpType::offer, *_offer_sdp);
        _offer_sdp->checkValid();
        setRemoteDtlsFingerprint(SdpType::offer, *_offer_sdp);

        // // sdp 配置 ////  [AUTO-TRANSLATED:718a72e2]
        // // sdp configuration ////
        RtcConfigure configure;
        onRtcConfigure(configure);

        // // 生成answer sdp ////  [AUTO-TRANSLATED:a139475e]
        // // Generate answer sdp ////
        _answer_sdp = configure.createAnswer(*_offer_sdp);
        onCheckSdp(SdpType::answer, *_answer_sdp);
        setSdpBitrate(*_answer_sdp);
        _answer_sdp->checkValid();
        return _answer_sdp->toString();
    } catch (exception &ex) {
        onShutdown(SockException(Err_shutdown, ex.what()));
        throw;
    }
}

void WebRtcTransport::setAnswerSdp(const std::string &answer) {
    try {
        _answer_sdp = std::make_shared<RtcSession>();
        _answer_sdp->loadFrom(answer);
        onCheckSdp(SdpType::answer, *_answer_sdp);
        _answer_sdp->checkValid();
        setRemoteDtlsFingerprint(SdpType::answer, *_answer_sdp);
    } catch (exception &ex) {
        onShutdown(SockException(Err_shutdown, ex.what()));
        throw;
    }
}

bool isDtls(const char *buf) {
    return ((*buf > 19) && (*buf < 64));
}

void WebRtcTransport::inputSockData(const char *buf, int len, const SocketHelper::Ptr& socket, struct sockaddr *addr, int addr_len) {
    if (_ex) {
        throw _ex;
    }
    IceTransport::Pair::Ptr pair;
    if (addr != nullptr) {
        auto peer_host = SockUtil::inet_ntoa(addr);
        auto peer_port = SockUtil::inet_port(addr);
        pair = std::make_shared<IceTransport::Pair>(socket, std::move(peer_host), peer_port);
    } else {
        pair = std::make_shared<IceTransport::Pair>(socket);
    }
    return inputSockData(buf, len, pair);
}

void WebRtcTransport::inputSockData(const char *buf, int len, const IceTransport::Pair::Ptr& pair) {
    // DebugL;
    _recv_ticker.resetTime();
    if (_ice_agent->processSocketData((const uint8_t *)buf, len, pair)) {
        return;
    }
    if (isDtls(buf)) {
        _dtls_transport->ProcessDtlsData((uint8_t *)buf, len);
        return;
    }
    if (isRtp(buf, len)) {
        if (!_srtp_session_recv) {
            WarnL << "received rtp packet when dtls not completed from:" << pair->get_peer_ip();
            return;
        }
        if (_srtp_session_recv->DecryptSrtp((uint8_t *)buf, &len)) {
            onRtp(buf, len, _ticker.createdTime());
        }
        return;
    }
    if (isRtcp(buf, len)) {
        if (!_srtp_session_recv) {
            WarnL << "received rtcp packet when dtls not completed from:" << pair->get_peer_ip();
            return;
        }
        if (_srtp_session_recv->DecryptSrtcp((uint8_t *)buf, &len)) {
            onRtcp(buf, len);
        }
        return;
    }
}

void WebRtcTransport::sendRtpPacket(const char *buf, int len, bool flush, void *ctx) {
    if (_srtp_session_send) {
        auto pkt = _packet_pool.obtain2();
        // 预留rtx加入的两个字节  [AUTO-TRANSLATED:d1eb5cd7]
        // Reserve two bytes for rtx joining
        pkt->setCapacity((size_t)len + SRTP_MAX_TRAILER_LEN + 2);
        memcpy(pkt->data(), buf, len);
        onBeforeEncryptRtp(pkt->data(), len, ctx);
        if (_srtp_session_send->EncryptRtp(reinterpret_cast<uint8_t *>(pkt->data()), &len)) {
            pkt->setSize(len);
            onSendSockData(std::move(pkt), flush);
        }
    }
}

void WebRtcTransport::sendRtcpPacket(const char *buf, int len, bool flush, void *ctx) {
    if (_srtp_session_send) {
        auto pkt = _packet_pool.obtain2();
        // 预留rtx加入的两个字节  [AUTO-TRANSLATED:d1eb5cd7]
        // Reserve two bytes for rtx joining
        pkt->setCapacity((size_t)len + SRTP_MAX_TRAILER_LEN + 2);
        memcpy(pkt->data(), buf, len);
        onBeforeEncryptRtcp(pkt->data(), len, ctx);
        if (_srtp_session_send->EncryptRtcp(reinterpret_cast<uint8_t *>(pkt->data()), &len)) {
            pkt->setSize(len);
            onSendSockData(std::move(pkt), flush);
        }
    }
}

///////////////////////////////////////////////////////////////////////////////////

void WebRtcTransportImp::onCreate() {
    WebRtcTransport::onCreate();
    registerSelf();

    weak_ptr<WebRtcTransportImp> weak_self = static_pointer_cast<WebRtcTransportImp>(shared_from_this());
    GET_CONFIG(float, timeoutSec, Rtc::kTimeOutSec);
    _timer = std::make_shared<Timer>(
        timeoutSec / 2,
        [weak_self]() {
            auto strong_self = weak_self.lock();
            if (!strong_self) {
                return false;
            }
            if (strong_self->_alive_ticker.elapsedTime() > timeoutSec * 1000) {
                strong_self->onShutdown(SockException(Err_timeout, "接受rtp/rtcp/datachannel超时"));
            }
            return true;
        },
        getPoller());

    _twcc_ctx.setOnSendTwccCB([this](uint32_t ssrc, string fci) { onSendTwcc(ssrc, fci); });
}

void WebRtcTransportImp::OnDtlsTransportApplicationDataReceived(const RTC::DtlsTransport *dtlsTransport, const uint8_t *data, size_t len) {
    WebRtcTransport::OnDtlsTransportApplicationDataReceived(dtlsTransport, data, len);
#ifdef ENABLE_SCTP
    if (_answer_sdp->isOnlyDatachannel()) {
        _alive_ticker.resetTime();
    }
#endif
}

WebRtcTransportImp::WebRtcTransportImp(const EventPoller::Ptr &poller) : WebRtcTransport(poller) {
    InfoL << getIdentifier();
}

WebRtcTransportImp::~WebRtcTransportImp() {
    InfoL << getIdentifier();
}

void WebRtcTransportImp::onDestory() {
    WebRtcTransport::onDestory();
    unregisterSelf();
}

void WebRtcTransportImp::onSendSockData(Buffer::Ptr buf, bool flush, const IceTransport::Pair::Ptr& pair) {
    return _ice_agent->sendSocketData(buf, pair, flush);
}

///////////////////////////////////////////////////////////////////
bool WebRtcTransportImp::canSendRtp(const RtcMedia& m) const {
    return (getRole() == WebRtcTransport::Role::PEER && m.direction == RtpDirection::sendonly)
            || (getRole() == WebRtcTransport::Role::CLIENT && m.direction == RtpDirection::recvonly)
            || (m.direction == RtpDirection::sendrecv);
}

bool WebRtcTransportImp::canRecvRtp(const RtcMedia& m) const {
    return (getRole() == WebRtcTransport::Role::PEER && m.direction == RtpDirection::recvonly)
            || (getRole() == WebRtcTransport::Role::CLIENT && m.direction == RtpDirection::sendonly)
            || (m.direction == RtpDirection::sendrecv);
}

bool WebRtcTransportImp::canSendRtp() const {
    for (auto &m : _answer_sdp->media) {
        if (canSendRtp(m)) {
            return true;
        }
    }
    return false;
}

bool WebRtcTransportImp::canRecvRtp() const {
    for (auto &m : _answer_sdp->media) {
        if (canRecvRtp(m)) {
            return true;
        }
    }
    return false;
}

static constexpr size_t kMaxRecvSsrcTrackMapSize = 64;
static constexpr size_t kMaxTrackRtpChannels = RtpExtContext::kMaxSimulcastRids;

void WebRtcTransportImp::onStartWebRTC() {
    auto bindRecvSsrc = [&](uint32_t ssrc, const MediaTrack::Ptr &owner_track, const string *rid) -> bool {
        if (!ssrc || !owner_track) {
            return false;
        }
        auto it = _ssrc_to_track_recv.find(ssrc);
        if (it != _ssrc_to_track_recv.end() && it->second) {
            if (it->second != owner_track) {
                WarnL << "Reject conflicting SDP recv ssrc: " << ssrc
                      << " already owned by mid: " << (it->second->media ? it->second->media->mid : "")
                      << ", refusing mid: " << (owner_track->media ? owner_track->media->mid : "");
                return false;
            }
        } else {
            if (_ssrc_to_track_recv.size() >= kMaxRecvSsrcTrackMapSize) {
                WarnL << "Reject SDP recv ssrc due to recv ssrc table limit: " << ssrc;
                return false;
            }
            _ssrc_to_track_recv.emplace(ssrc, owner_track);
        }
        if (rid && !rid->empty()) {
            _rtp_ext_ctx.setRid(ssrc, *rid);
        }
        return true;
    };

    // 获取ssrc和pt相关信息,届时收到rtp和rtcp时分别可以根据pt和ssrc找到相关的信息  [AUTO-TRANSLATED:39828247]
    // Get ssrc and pt related information, so that when receiving rtp and rtcp, you can find the relevant information according to pt and ssrc respectively
    for (auto &m_answer : _answer_sdp->media) {
        if (m_answer.type == TrackApplication) {
            continue;
        }
        // 多mline场景按mid精确匹配offer/answer mline，匹配失败时回退按类型匹配(单mline兼容)
        auto m_offer = _offer_sdp->getMediaByMid(m_answer.mid);
        CHECK(m_offer, "got mline from offer sdp failed");

        auto track = std::make_shared<MediaTrack>();
        track->media = &m_answer;
        track->answer_ssrc_rtp = m_answer.getRtpSSRC();
        track->answer_ssrc_rtx = m_answer.getRtxSSRC();
        track->offer_ssrc_rtp = m_offer->getRtpSSRC();
        track->offer_ssrc_rtx = m_offer->getRtxSSRC();
        track->plan_rtp = &m_answer.plan[0];
        track->plan_rtx = m_answer.getRelatedRtxPlan(track->plan_rtp->pt);

        // rtp track type --> MediaTrack
        if (canSendRtp(m_answer)) {
            // 该类型的track 才支持发送  [AUTO-TRANSLATED:b7c1e631]
            // This type of track supports sending
            track->rtcp_context_send = std::make_shared<RtcpContextForSend>();

            // send ssrc --> MediaTrack
            if (track->answer_ssrc_rtp) {
                _ssrc_to_track_send[track->answer_ssrc_rtp] = track;
                InfoL << "register outgoing rtp stream: " << track->answer_ssrc_rtp << ", pt: " << (int)track->plan_rtp->pt << ", mid: " << track->media->mid << ", codec: " << track->plan_rtp->codec;
            }
            if (track->plan_rtx && track->answer_ssrc_rtx) {
                _ssrc_to_track_send[track->answer_ssrc_rtx] = track;
                InfoL << "register outgoing rtp stream: " << track->answer_ssrc_rtx << ", pt: " << (int)track->plan_rtx->pt << ", mid: " << track->media->mid << ", codec: " << track->plan_rtx->codec;
            }
        }

        if (canRecvRtp(m_answer)) {
            // rtp pt --> MediaTrack
            _mid_to_track_recv[track->media->mid][track->plan_rtp->pt] = std::unique_ptr<WrappedMediaTrack>(new WrappedRtpTrack(track, *this));
            if (track->plan_rtx) {
                // rtx pt --> MediaTrack
                _mid_to_track_recv[track->media->mid][track->plan_rtx->pt] = std::unique_ptr<WrappedMediaTrack>(new WrappedRtxTrack(track, *this));
            }
            // red pt --> MediaTrack (RFC 2198 音频冗余编码FEC)
            auto plan_red = m_answer.getPlan("red");
            if (plan_red && m_answer.type == TrackAudio) {
                _mid_to_track_recv[track->media->mid][plan_red->pt] = std::unique_ptr<WrappedMediaTrack>(new WrappedRedTrack(track, *this));
            }

            // recv ssrc --> MediaTrack
            // 独立于 simulcast RID 过滤，对所有 SDP 声明的主/RTX SSRC 建立 track 归属（冲突仍拒绝）
            auto bindOfferTrackSsrc = [&](const RtcSSRC &ssrc) {
                if (ssrc.ssrc && _ssrc_to_track_recv.find(ssrc.ssrc) == _ssrc_to_track_recv.end()) {
                    if (bindRecvSsrc(ssrc.ssrc, track, nullptr)) {
                        InfoL << "register incoming rtp stream: " << ssrc.ssrc
                              << ", pt: " << (int)track->plan_rtp->pt << ", mid: " << track->media->mid
                              << ", codec: " << track->plan_rtp->codec;
                    }
                } else if (ssrc.ssrc) {
                    bindRecvSsrc(ssrc.ssrc, track, nullptr);
                }
                if (track->plan_rtx && ssrc.rtx_ssrc) {
                    const bool is_new = (_ssrc_to_track_recv.find(ssrc.rtx_ssrc) == _ssrc_to_track_recv.end());
                    if (bindRecvSsrc(ssrc.rtx_ssrc, track, nullptr) && is_new) {
                        InfoL << "register incoming rtx stream: " << ssrc.rtx_ssrc
                              << ", pt: " << (int)track->plan_rtx->pt << ", mid: " << track->media->mid
                              << ", codec: " << track->plan_rtx->codec;
                    }
                }
            };
            for (const auto &ssrc : m_offer->rtp_rtx_ssrc) {
                bindOfferTrackSsrc(ssrc);
            }
            for (const auto &ssrc : m_offer->rtp_ssrc_sim) {
                bindOfferTrackSsrc(ssrc);
            }

            // simulcast 收流ssrc到track/rid映射相关设置
            if (m_offer->rtp_rids.empty() && !m_offer->has_simulcast_attr && !m_offer->rtp_ssrc_sim.empty()) {
                // SDP munging没有rid, 它通过group-ssrc:SIM给出ssrc列表;
                // 严格限制手工生成rid的数量上限，再写入m_answer.rtp_rids白名单
                const size_t sim_limit = (std::min)(m_offer->rtp_ssrc_sim.size(), RtpExtContext::kMaxSimulcastRids);
                for (size_t i = 0; i < sim_limit; ++i) {
                    m_answer.rtp_rids.emplace_back("r" + std::to_string(i));
                    m_answer.rtp_rid_slots.emplace_back(i);
                }
            }
        }

        // 记录rtp ext类型与id的关系及协商的rtp_rids白名单，方便接收或发送rtp时校验rid并修改rtp ext id
        _rtp_ext_ctx.addExtMap(m_answer, getRole() == WebRtcTransport::Role::CLIENT);

        if (canRecvRtp(m_answer)) {
            // 仅对存活的合法 simulcast encoding 按原始槽位写入 SSRC -> RID 映射，
            // 避免靠前未声明/方向不匹配的 RID 被过滤后发生位置错位。
            const size_t rid_count = (std::min)(m_answer.rtp_rids.size(), RtpExtContext::kMaxSimulcastRids);
            const bool has_slot_map = (m_answer.rtp_rid_slots.size() == m_answer.rtp_rids.size());
            for (size_t i = 0; i < rid_count; ++i) {
                const size_t slot = has_slot_map ? m_answer.rtp_rid_slots[i] : i;
                if (slot >= m_offer->rtp_ssrc_sim.size()) {
                    continue;
                }
                const auto &ssrc = m_offer->rtp_ssrc_sim[slot];
                const auto &rid = m_answer.rtp_rids[i];
                if (ssrc.ssrc && bindRecvSsrc(ssrc.ssrc, track, &rid)) {
                    InfoL << "register incoming rtp simulcast stream: " << ssrc.ssrc
                          << ", pt: " << (int)track->plan_rtp->pt << ", mid: " << track->media->mid
                          << ", rid: " << rid << ", codec: " << track->plan_rtp->codec;
                }
                if (track->plan_rtx && ssrc.rtx_ssrc && bindRecvSsrc(ssrc.rtx_ssrc, track, &rid)) {
                    InfoL << "register incoming rtx simulcast stream: " << ssrc.rtx_ssrc
                          << ", pt: " << (int)track->plan_rtx->pt << ", mid: " << track->media->mid
                          << ", rid: " << rid << ", codec: " << track->plan_rtx->codec;
                }
            }
        }
    }
}

void WebRtcTransportImp::onCheckAnswer(RtcSession &sdp) {
    // 修改answer sdp的ip、端口信息  [AUTO-TRANSLATED:ff72ec1e]
    // Modify the ip and port information of the answer sdp
    GET_CONFIG_FUNC(std::vector<std::string>, extern_ips, Rtc::kExternIP, [](string str) {
        std::vector<std::string> ret;
        if (str.length()) {
            ret = split(str, ",");
        }
        translateIPFromEnv(ret);
        return ret;
    });
    for (auto &m : sdp.media) {
        m.addr.reset();
        m.addr.address = extern_ips.empty() ? _local_ip.empty() ? SockUtil::get_local_ip() : _local_ip : extern_ips[0];
        m.rtcp_addr.reset();
        m.rtcp_addr.address = m.addr.address;

        GET_CONFIG(uint16_t, udp_port, Rtc::kPort);
        GET_CONFIG(uint16_t, tcp_port, Rtc::kTcpPort);
        m.port = m.port ? (udp_port ? udp_port : tcp_port) : 0;
        if (m.type != TrackApplication) {
            m.rtcp_addr.port = m.port;
        }
        sdp.origin.address = m.addr.address;
    }

    if (!canSendRtp()) {
        // 设置我们发送的rtp的ssrc  [AUTO-TRANSLATED:3704484a]
        // Set the ssrc of the rtp we send
        return;
    }

    uint32_t mline_index = 0;
    for (auto &m : sdp.media) {
        if (m.type == TrackApplication) {
            continue;
        }
        if (!m.rtp_rtx_ssrc.empty()) {
            // 已经生成了ssrc  [AUTO-TRANSLATED:5883cab8]
            // The ssrc has been generated
            ++mline_index;
            continue;
        }
        // 添加answer sdp的ssrc信息  [AUTO-TRANSLATED:ab4c3fad]
        // Add the ssrc information to the answer sdp
        m.rtp_rtx_ssrc.emplace_back();
        auto &ssrc = m.rtp_rtx_ssrc.back();
        // 发送的ssrc我们随便定义，因为在发送rtp时会修改为此值  [AUTO-TRANSLATED:ee8d77f0]
        // We can define the ssrc we send at will, because it will be modified to this value when sending rtp
        // 多mline场景下按mline索引错开，确保同类型多条mline的ssrc互不冲突
        ssrc.ssrc = m.type + RTP_SSRC_OFFSET + mline_index * 4;
        ssrc.cname = RTP_CNAME;
        ssrc.label = std::string(RTP_LABEL) + '-' + m.mid;
        ssrc.mslabel = std::string(RTP_MSLABEL);
        ssrc.msid = ssrc.mslabel + ' ' + ssrc.label;

        if (m.getRelatedRtxPlan(m.plan[0].pt)) {
            // rtx ssrc
            ssrc.rtx_ssrc = ssrc.ssrc + RTX_SSRC_OFFSET;
        }
        ++mline_index;
        InfoL << "register outgoing rtp stream: " << ssrc.ssrc << ", pt: " << (int)m.plan[0].pt << ", mid: " << m.mid << ", codec: " << m.plan[0].codec;
    }
}

void WebRtcTransportImp::onCheckSdp(SdpType type, RtcSession &sdp) {
    switch (type) {
    case SdpType::answer:
        onCheckAnswer(sdp);
        break;
    case SdpType::offer:
        break;
    default: /*不可达*/
        assert(0);
        break;
    }
}


void WebRtcTransportImp::onRtcConfigure(RtcConfigure &configure) const {
    WebRtcTransport::onRtcConfigure(configure);
    if (!_cands.empty()) {
        for (auto &cand : _cands) {
            configure.addCandidate(cand);
        }
        return;
    }

    //P2P的不直接在answer中返回candication
    if (getSignalingProtocols() == SignalingProtocols::WHEP_WHIP) {

        GET_CONFIG(uint16_t, local_udp_port, Rtc::kPort);
        GET_CONFIG(uint16_t, local_tcp_port, Rtc::kTcpPort);
        // 添加接收端口candidate信息  [AUTO-TRANSLATED:cc9a6a90]
        // Add the receiving port candidate information
        GET_CONFIG_FUNC(std::vector<std::string>, extern_ips, Rtc::kExternIP, [](string str) {
            std::vector<std::string> ret;
            if (str.length()) {
                ret = split(str, ",");
            }
            translateIPFromEnv(ret);
            return ret;
        });
        if (extern_ips.empty()) {
            std::string local_ip = _local_ip.empty() ? SockUtil::get_local_ip() : _local_ip;
            if (local_udp_port) {
                configure.addCandidate(*makeIceCandidate(local_ip, local_udp_port, 120, "udp"));
            }
            if (local_tcp_port) {
                configure.addCandidate(*makeIceCandidate(local_ip, local_tcp_port, _preferred_tcp ? 125 : 115, "tcp"));
            }
        } else {
            const uint32_t delta = 10;
            uint32_t priority = 100 + delta * extern_ips.size();
            for (auto ip : extern_ips) {
                if (local_udp_port) {
                    configure.addCandidate(*makeIceCandidate(ip, local_udp_port, priority, "udp"));
                }
                if (local_tcp_port) {
                    configure.addCandidate(*makeIceCandidate(ip, local_tcp_port, priority - (_preferred_tcp ? -5 : 5), "tcp"));
                }
                priority -= delta;
            }
        }
    }
}

void WebRtcTransportImp::setPreferredTcp(bool flag) {
    _preferred_tcp = flag;
}

void WebRtcTransportImp::setLocalIp(std::string local_ip) {
    _local_ip = std::move(local_ip);
}

void WebRtcTransportImp::setIceCandidate(vector<SdpAttrCandidate> cands) {
    _cands = std::move(cands);
}

void WebRtcTransportImp::setOriginRtpSdp(const std::string &origin_sdp) {
    auto offer_sdp = std::make_shared<RtcSession>();
    offer_sdp->loadFrom(origin_sdp);
    auto origin_rtp_ext_ctx = std::make_shared<RtpExtContext>();
    for (auto &mline : offer_sdp->media) {
        if (mline.type == TrackApplication) {
            continue;
        }
        // 记录rtp ext类型与id的关系
        origin_rtp_ext_ctx->addExtMap(mline);
    }
    for (auto &pr : _ssrc_to_track_send) {
        pr.second->origin_rtp_ext_ctx = origin_rtp_ext_ctx;
    }
}

const RtpExtContext &WebRtcTransportImp::getExtContext() const {
    return _rtp_ext_ctx;
}

///////////////////////////////////////////////////////////////////

class RtpChannel : public RtpTrackImp, public std::enable_shared_from_this<RtpChannel> {
public:
    RtpChannel(TrackType type, EventPoller::Ptr poller, RtpTrackImp::OnSorted cb, function<void(const FCI_NACK &nack)> on_nack) : _nack_ctx(type){
        _poller = std::move(poller);
        _on_nack = std::move(on_nack);
        setOnSorted(std::move(cb));
        // 设置jitter buffer参数  [AUTO-TRANSLATED:eede98b6]
        // Set jitter buffer parameters
        if (type == TrackVideo) {
            GET_CONFIG(uint32_t, nack_max_rtp, Rtc::kNackMaxSize);
            GET_CONFIG(uint32_t, nack_maxms, Rtc::kNackMaxMS);
            RtpTrackImp::setParams(nack_max_rtp, nack_maxms, nack_max_rtp / 2);
        } else {
            // 音频jitter buffer参数：最大排序缓存个数、最大延迟ms、最大跳跃rtp包数
            // Audio jitter buffer parameters: max sort cache, max latency ms, max rtp jump
            GET_CONFIG(uint32_t, audio_max_cache, Rtc::kJitterAudioMaxCache);
            GET_CONFIG(uint32_t, audio_max_ms, Rtc::kJitterAudioMaxMS);
            GET_CONFIG(uint32_t, audio_max_jump, Rtc::kJitterAudioMaxJump);
            RtpTrackImp::setParams(audio_max_cache, audio_max_ms, audio_max_jump);
        }
        _nack_ctx.setOnNack([this](const FCI_NACK &nack) { onNack(nack); });
    }

    RtpPacket::Ptr inputRtp(TrackType type, int sample_rate, uint8_t *ptr, size_t len, bool is_rtx) {
        auto rtp = RtpTrack::inputRtp(type, sample_rate, ptr, len);
        if (!rtp) {
            return rtp;
        }
        auto seq = rtp->getSeq();
        _nack_ctx.received(seq, is_rtx);
        if (!is_rtx) {
            // 统计rtp接受情况，便于生成nack rtcp包  [AUTO-TRANSLATED:57e0f80d]
            // Statistics of rtp reception, which is convenient for generating nack rtcp packets
            _rtcp_context.onRtp(seq, rtp->getStamp(), rtp->ntp_stamp, sample_rate, len);
        }
        return rtp;
    }
    void onRtcp(RtcpHeader *sr) {
        _rtcp_context.onRtcp(sr);
    }
    Buffer::Ptr createRtcpRR(uint32_t ssrc) {
        return _rtcp_context.createRtcpRR(ssrc, getSSRC());
    }

    float getLossRate() {
        auto expected = _rtcp_context.getExpectedPacketsInterval();
        if (!expected) {
            return -1;
        }
        return _rtcp_context.getLostInterval() * 100 / expected;
    }

private:
    void starNackTimer() {
        if (_delay_task) {
            return;
        }
        weak_ptr<RtpChannel> weak_self = shared_from_this();
        _delay_task = _poller->doDelayTask(10, [weak_self]() -> uint64_t {
            auto strong_self = weak_self.lock();
            if (!strong_self) {
                return 0;
            }
            auto ret = strong_self->_nack_ctx.reSendNack();
            if (!ret) {
                strong_self->_delay_task = nullptr;
            }
            return ret;
        });
    }

    void onNack(const FCI_NACK &nack) {
        _on_nack(nack);
        starNackTimer();
    }

private:
    NackContext _nack_ctx;
    RtcpContextForRecv _rtcp_context;
    EventPoller::Ptr _poller;
    EventPoller::DelayTask::Ptr _delay_task;
    function<void(const FCI_NACK &nack)> _on_nack;
};

std::shared_ptr<RtpChannel> MediaTrack::getRtpChannel(uint32_t ssrc) const {
    auto it_chn = rtp_channel_ssrc.find(ssrc);
    if (it_chn == rtp_channel_ssrc.end()) {
        return nullptr;
    }
    return it_chn->second;
}

float WebRtcTransportImp::getLossRate(TrackType type) {
    for (auto &pr : _ssrc_to_track_recv) {
        auto ssrc = pr.first;
        auto &track = pr.second;
        auto rtp_chn = track->getRtpChannel(ssrc);
        if (rtp_chn) {
            if (track->media && type == track->media->type) {
                return rtp_chn->getLossRate();
            }
        }
    }
    return -1;
}

void WebRtcTransportImp::onRtcp(const char *buf, size_t len) {
    _bytes_usage += len;
    auto rtcps = RtcpHeader::loadFromBytes((char *)buf, len);
    for (auto rtcp : rtcps) {
        switch ((RtcpType)rtcp->pt) {
        case RtcpType::RTCP_SR: {
            _alive_ticker.resetTime();
            // 对方汇报rtp发送情况  [AUTO-TRANSLATED:1389b0c8]
            // The other party reports the rtp sending situation
            RtcpSR *sr = (RtcpSR *)rtcp;
            auto it = _ssrc_to_track_recv.find(sr->ssrc);
            if (it != _ssrc_to_track_recv.end()) {
                auto &track = it->second;
                auto rtp_chn = track->getRtpChannel(sr->ssrc);
                if (!rtp_chn) {
                    WarnL << "未识别的sr rtcp包:" << rtcp->dumpString();
                } else {
                    // 设置rtp时间戳与ntp时间戳的对应关系  [AUTO-TRANSLATED:e92f4749]
                    // Set the correspondence between rtp timestamp and ntp timestamp
                    rtp_chn->setNtpStamp(sr->rtpts, sr->getNtpUnixStampMS());
                    rtp_chn->onRtcp(sr);
                }
            } else {
                WarnL << "未识别的sr rtcp包:" << rtcp->dumpString();
            }
            break;
        }
        case RtcpType::RTCP_RR: {
            _alive_ticker.resetTime();
            // 对方汇报rtp接收情况  [AUTO-TRANSLATED:77f50a28]
            // The other party reports the rtp receiving situation
            RtcpRR *rr = (RtcpRR *)rtcp;
            for (auto item : rr->getItemList()) {
                auto it = _ssrc_to_track_send.find(item->ssrc);
                if (it != _ssrc_to_track_send.end()) {
                    auto &track = it->second;
                    if (!track->rtcp_context_send) {
                        WarnL << "track is recvonly: " << track->media->mid;
                    } else {
                        track->rtcp_context_send->onRtcp(rtcp);
                    }
                } else {
                    WarnL << "未识别的rr rtcp包:" << rtcp->dumpString();
                }
            }
            break;
        }
        case RtcpType::RTCP_BYE: {
            // 对方汇报停止发送rtp  [AUTO-TRANSLATED:96ad0cf3]
            // The other party reports the stop sending rtp
            RtcpBye *bye = (RtcpBye *)rtcp;
            for (auto ssrc : bye->getSSRC()) {
                {
                    auto it = _ssrc_to_track_recv.find(*ssrc);
                    if (it != _ssrc_to_track_recv.end()) {
                        _ssrc_to_track_recv.erase(it);
                    }
                }
                {
                    auto it = _ssrc_to_track_send.find(*ssrc);
                    if (it != _ssrc_to_track_send.end()) {
                        _ssrc_to_track_send.erase(it);
                    }
                }
            }
            onRtcpBye();
            // bye 会在 sender audio track mute 时出现, 因此不能作为 shutdown 的依据  [AUTO-TRANSLATED:d9fdfaac]
            // Bye will appear when the sender audio track is muted, so it cannot be used as the basis for shutdown
            break;
        }
        case RtcpType::RTCP_PSFB:
        case RtcpType::RTCP_RTPFB: {
            if ((RtcpType)rtcp->pt == RtcpType::RTCP_PSFB) {
                break;
            }
            // RTPFB
            switch ((RTPFBType)rtcp->report_count) {
            case RTPFBType::RTCP_RTPFB_NACK: {
                RtcpFB *fb = (RtcpFB *)rtcp;
                auto it = _ssrc_to_track_send.find(fb->ssrc_media);
                if (it == _ssrc_to_track_send.end()) {
                    WarnL << "未识别的 rtcp包:" << rtcp->dumpString();
                    return;
                }
                auto &track = it->second;
                auto &fci = fb->getFci<FCI_NACK>();
                track->nack_list.forEach(fci, [&](const RtpPacket::Ptr &rtp) {
                    // rtp重传  [AUTO-TRANSLATED:62a37e46]
                    // rtp retransmission
                    onSendRtp(rtp, true, true, track.get());
                });
                break;
            }
            default:
                break;
            }
            break;
        }
        case RtcpType::RTCP_XR: {
            RtcpXRRRTR *xr = (RtcpXRRRTR *)rtcp;
            if (xr->bt != 4) {
                break;
            }
            auto it = _ssrc_to_track_send.find(xr->ssrc);
            if (it == _ssrc_to_track_send.end()) {
                WarnL << "未识别的 rtcp包:" << rtcp->dumpString();
                return;
            }
            auto &track = it->second;
            if (!track->rtcp_context_send) {
                WarnL << "track is recvonly: " << track->media->mid;
                return;
            }
            track->rtcp_context_send->onRtcp(rtcp);
            auto xrdlrr = track->rtcp_context_send->createRtcpXRDLRR(track->answer_ssrc_rtp, track->answer_ssrc_rtp);
            sendRtcpPacket(xrdlrr->data(), xrdlrr->size(), true);
            break;
        }
        default:
            break;
        }
    }
}

///////////////////////////////////////////////////////////////////

static bool isTrackRidAllowed(const MediaTrack &track, const string &rid, bool is_client_role) {
    if (!track.media) {
        return false;
    }
    if (!track.media->supportSimulcast()) {
        if (rid.empty()) {
            return true;
        }
        if (!RtpExtContext::isValidRid(rid)) {
            return false;
        }
        const auto &standalone = is_client_role
            ? track.media->standalone_rids_send
            : track.media->standalone_rids_recv;
        return std::find(standalone.begin(), standalone.end(), rid) != standalone.end();
    }
    if (rid.empty() || !RtpExtContext::isValidRid(rid)) {
        return false;
    }
    const auto &rids = track.media->rtp_rids;
    return std::find(rids.begin(), rids.end(), rid) != rids.end();
}

static const string &getEffectiveChannelRid(const MediaTrack &track, const string &rid) {
    static const string kEmptyRid;
    if (!track.media || !track.media->supportSimulcast()) {
        return kEmptyRid;
    }
    return rid;
}

void WebRtcTransportImp::createRtpChannel(const string &rid, uint32_t ssrc, const MediaTrack::Ptr &track) {
    if (!track || !isTrackRidAllowed(*track, rid, getRole() == WebRtcTransport::Role::CLIENT)) {
        WarnL << "Reject creating RtpChannel for unauthorized rid: " << rid << ", ssrc: " << ssrc;
        return;
    }
    const string &channel_rid = getEffectiveChannelRid(*track, rid);
    const size_t max_channels = track->media->supportSimulcast()
        ? (std::min)(track->media->rtp_rids.size(), kMaxTrackRtpChannels)
        : 1;
    auto it_chn = track->rtp_channel.find(channel_rid);
    if (it_chn == track->rtp_channel.end() && track->rtp_channel.size() >= max_channels) {
        WarnL << "Reject creating RtpChannel beyond track limit: " << max_channels
              << ", mid: " << track->media->mid << ", rid: " << channel_rid;
        return;
    }
    if (track->rtp_channel_ssrc.find(ssrc) == track->rtp_channel_ssrc.end()
        && track->rtp_channel_ssrc.size() >= kMaxTrackRtpChannels * 2) {
        WarnL << "Reject mapping RtpChannel ssrc beyond track limit, mid: " << track->media->mid << ", ssrc: " << ssrc;
        return;
    }

    // rid --> RtpReceiverImp
    auto &ref = track->rtp_channel[channel_rid];
    weak_ptr<WebRtcTransportImp> weak_self = static_pointer_cast<WebRtcTransportImp>(shared_from_this());
    // 使用 weak_ptr 捕获 track，打破 MediaTrack <-> RtpChannel 的循环引用：
    // MediaTrack 通过 rtp_channel/rtp_channel_ssrc 强引用 RtpChannel，
    // 若回调再强引用 track，则两者引用计数永不归零，导致内存泄漏。
    weak_ptr<MediaTrack> weak_track = track;
    ref = std::make_shared<RtpChannel>(track->media->type,
        getPoller(), [weak_track, this, channel_rid](RtpPacket::Ptr rtp) mutable {
            if (auto track = weak_track.lock()) {
                onSortedRtp(*track, channel_rid, std::move(rtp));
            }
        },
        [weak_track, weak_self, ssrc](const FCI_NACK &nack) mutable {
            // nack发送可能由定时器异步触发  [AUTO-TRANSLATED:186d6723]
            // Nack sending may be triggered asynchronously by a timer
            auto strong_self = weak_self.lock();
            auto track = weak_track.lock();
            if (strong_self && track) {
                strong_self->onSendNack(*track, nack, ssrc);
            }
        });
    track->rtp_channel_ssrc[ssrc] = ref;
}

void WebRtcTransportImp::updateTicker() {
    _alive_ticker.resetTime();
}

void WebRtcTransportImp::onRtp(const char *buf, size_t len, uint64_t stamp_ms) {
    if (!buf || len < RtpPacket::kRtpHeaderSize) {
        return;
    }
    _bytes_usage += len;
    _alive_ticker.resetTime();

    string mid;
    RtpHeader *rtp = (RtpHeader *)buf;
    auto ssrc = ntohl(rtp->ssrc);
    _rtp_ext_ctx.parseRtpExt(rtp, len, false);
    if (_rtp_ext_ctx.hasInvalidRid()) {
        WarnL << "Drop RTP with invalid or unnegotiated rid, ssrc: " << ssrc;
        return;
    }

    auto &ext_mid = _rtp_ext_ctx.getRtpExt(RtpExtType::sdes_mid);
    auto &ext_twcc = _rtp_ext_ctx.getRtpExt(RtpExtType::transport_cc);
    if (ext_twcc) {
        _twcc_ctx.onRtp(ssrc, ext_twcc.getTransportCCSeq(), stamp_ms);
    }

    if (ext_mid) {
        // got mid from rtp ext
        mid = ext_mid.getSdesMid();
        // 清除mid，因为原始mid和目标mid可能不一致，原始rtp包可能也放不下目标mid
        const_cast<RtpExt&>(ext_mid).clearExt();
    } else {
        auto it = _ssrc_to_track_recv.find(ssrc);
        if (it == _ssrc_to_track_recv.end()) {
            for (auto &pr : _mid_to_track_recv) {
                auto it2 = pr.second.find(rtp->pt);
                if (it2 != pr.second.end() && canRecvRtp(*(it2->second->track->media))) {
                    // got mid by pt
                    mid = pr.first;
                    break;
                }
            }
            if (mid.empty()) {
                WarnL << "mid ext not found: " << rtp->dumpString(len);
                return;
            }
        } else {
            // got mid by ssrc
            mid = it->second->media->mid;
        }
    }

    auto it_pt = _mid_to_track_recv.find(mid);
    if (it_pt == _mid_to_track_recv.end()) {
        WarnL << "mid not existed: " << mid << ", rtp: " << rtp->dumpString(len);
        return;
    }
    auto it_track = it_pt->second.find(rtp->pt);
    if (it_track == it_pt->second.end()) {
        WarnL << "pt not existed, mid: " << mid << ", rtp: " << rtp->dumpString(len);
        return;
    }
    auto &track = it_track->second;
    const auto &rid = _rtp_ext_ctx.getRid();
    if (!track->track || !isTrackRidAllowed(*track->track, rid, getRole() == WebRtcTransport::Role::CLIENT)) {
        WarnL << "Drop RTP with unauthorized rid for mid: " << mid << ", rid: " << rid << ", ssrc: " << ssrc;
        return;
    }

    MediaTrack::Ptr m_track;
    auto it_recv = _ssrc_to_track_recv.find(ssrc);
    if (it_recv != _ssrc_to_track_recv.end() && it_recv->second) {
        if (it_recv->second != track->track) {
            WarnL << "Drop RTP with ssrc bound to different track, ssrc: " << ssrc << ", mid: " << mid;
            return;
        }
        m_track = it_recv->second;
    } else {
        if (_ssrc_to_track_recv.size() >= kMaxRecvSsrcTrackMapSize) {
            WarnL << "Drop RTP from unknown ssrc due to recv ssrc table limit: " << ssrc;
            return;
        }
        m_track = track->track;
        _ssrc_to_track_recv[ssrc] = m_track;
        InfoL << "register incoming rtp stream: " << ssrc << ", pt: " << (int)rtp->pt << ", mid: " << mid << ", rid: " << rid << ", codec: " << m_track->plan_rtp->codec;
    }
    if (!rid.empty() && m_track->media && m_track->media->supportSimulcast()) {
        _rtp_ext_ctx.setRid(ssrc, rid);
    }
    // 如果是rtx包，会移动rtp payload
    track->inputRtp(buf, len, stamp_ms, rtp, rid);

    if (m_track->rtcp_rr_send_ticker.elapsedTime() > 5000) {
        m_track->rtcp_rr_send_ticker.resetTime();
        for (auto &pr : m_track->rtp_channel_ssrc) {
            auto rr = pr.second->createRtcpRR(pr.first);
            if (rr && rr->size() > 0) {
                sendRtcpPacket(rr->data(), rr->size(), true);
            }
        }
    }
}

void WrappedRtpTrack::inputRtp(const char *buf, size_t len, uint64_t stamp_ms, RtpHeader *rtp, const std::string &rid) {
#if 0
    auto seq = ntohs(rtp->seq);
    if (track->media->type == TrackVideo && seq % 100 == 0) {
        // 此处模拟接受丢包  [AUTO-TRANSLATED:7e8c2e5c]
        // Simulate packet loss here
        return;
    }
#endif

    if (!track || !isTrackRidAllowed(*track, rid, _transport.getRole() == WebRtcTransport::Role::CLIENT)) {
        WarnL << "Drop RTP with unauthorized rid: " << rid;
        return;
    }
    const string &channel_rid = getEffectiveChannelRid(*track, rid);
    auto ssrc = ntohl(rtp->ssrc);
    auto it = track->rtp_channel.find(channel_rid);
    if (it == track->rtp_channel.end() || !it->second) {
        _transport.createRtpChannel(channel_rid, ssrc, track);
        it = track->rtp_channel.find(channel_rid);
        if (it == track->rtp_channel.end() || !it->second) {
            return;
        }
    }
    // 解析并排序rtp  [AUTO-TRANSLATED:d382b65d]
    // Parse and sort rtp
    it->second->inputRtp(track->media->type, track->plan_rtp->sample_rate, (uint8_t *)buf, len, false);
}

void WrappedRtxTrack::inputRtp(const char *buf, size_t len, uint64_t stamp_ms, RtpHeader *rtp, const std::string &rid) {
    if (!track || !isTrackRidAllowed(*track, rid, _transport.getRole() == WebRtcTransport::Role::CLIENT)) {
        return;
    }
    const string &channel_rid = getEffectiveChannelRid(*track, rid);
    auto it = track->rtp_channel.find(channel_rid);
    if (it == track->rtp_channel.end() || !it->second) {
        // 再接收到对应的rtp前，丢弃rtx包（不向rtp_channel默认插空项）
        if (waring) {
            waring = false;
            WarnL << "unknown rtx rtp, rid:" << rid << ", codec:" << track->plan_rtp->codec
                  << ", rtp:" << rtp->dumpString(len);
        }
        return;
    }
    auto &ref = it->second;

    // 这里是rtx重传包  [AUTO-TRANSLATED:6efd3766]
    // This is the rtx retransmission packet
    //  https://datatracker.ietf.org/doc/html/rfc4588#section-4
    auto size = rtp->getPayloadSize(len);
    if (size < 2) {
        return;
    }
    auto payload = rtp->getPayloadData();

    // 前两个字节是原始的rtp的seq  [AUTO-TRANSLATED:c57ff92d]
    // The first two bytes are the original rtp seq
    auto origin_seq = payload[0] << 8 | payload[1];
    // rtx 转换为 rtp  [AUTO-TRANSLATED:be27f61b]
    // rtx converted to rtp
    rtp->pt = track->plan_rtp->pt;
    rtp->seq = htons(origin_seq);
    rtp->ssrc = htonl(ref->getSSRC());

    memmove((uint8_t *)buf + 2, buf, payload - (uint8_t *)buf);
    buf += 2;
    len -= 2;
    ref->inputRtp(track->media->type, track->plan_rtp->sample_rate, (uint8_t *)buf, len, true);
}

// RFC 2198: RTP Payload for Redundant Audio Data
// RED header format (non-last block):
//  0                   1                   2                   3
//  0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
// +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
// |1|   block PT  |  timestamp offset         |   block length    |
// +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
// last block header (1 byte):
// |0|   block PT  |
void WrappedRedTrack::inputRtp(const char *buf, size_t len, uint64_t stamp_ms, RtpHeader *rtp, const std::string &rid) {
    if (!track || !isTrackRidAllowed(*track, rid, _transport.getRole() == WebRtcTransport::Role::CLIENT)) {
        WarnL << "Drop RED RTP with unauthorized rid: " << rid;
        return;
    }
    const string &channel_rid = getEffectiveChannelRid(*track, rid);
    auto it = track->rtp_channel.find(channel_rid);
    if (it == track->rtp_channel.end() || !it->second) {
        _transport.createRtpChannel(channel_rid, ntohl(rtp->ssrc), track);
        it = track->rtp_channel.find(channel_rid);
        if (it == track->rtp_channel.end() || !it->second) {
            return;
        }
    }
    auto &ref = it->second;

    // 解析RED块头，提取主块和冗余块
    // RFC 2198: payload = [RED headers...] [block data...]
    auto payload_size = rtp->getPayloadSize(len);
    if (payload_size <= 0) {
        return;
    }
    auto *payload = rtp->getPayloadData();

    // 解析所有块头，最后一个块头只有1字节（F=0）
    struct RedBlockInfo {
        uint8_t pt;
        uint16_t timestamp_offset; // 仅冗余块有效
        uint16_t block_len;        // 仅冗余块有效；主块长度为剩余payload
        bool is_primary;
    };

    std::vector<RedBlockInfo> blocks;
    const uint8_t *p = payload;
    const uint8_t *payload_end = payload + payload_size;

    // 解析块头
    while (p < payload_end) {
        RedBlockInfo info;
        if ((*p & 0x80) == 0) {
            // F=0，最后一个块（主块），只有1字节头
            info.pt = *p & 0x7F;
            info.timestamp_offset = 0;
            info.block_len = 0; // 将在之后计算
            info.is_primary = true;
            p++;
            blocks.push_back(info);
            break;
        } else {
            // F=1，冗余块，4字节头
            if (p + 4 > payload_end) {
                break;
            }
            info.pt = *p & 0x7F;
            info.timestamp_offset = (((uint16_t)(p[1] & 0xFF) << 6) | ((p[2] >> 2) & 0x3F));
            info.block_len = (((uint16_t)(p[2] & 0x03) << 8) | p[3]);
            info.is_primary = false;
            p += 4;
            blocks.push_back(info);
        }
    }

    if (blocks.empty()) {
        return;
    }

    // p 现在指向数据区起始
    const uint8_t *data_ptr = p;

    // 计算主块长度（数据区剩余字节）
    size_t redundant_total = 0;
    for (auto &b : blocks) {
        if (!b.is_primary) {
            redundant_total += b.block_len;
        }
    }
    if (data_ptr + redundant_total > payload_end) {
        // 数据区不足，退回到原始RTP pt直接处理
        rtp->pt = track->plan_rtp->pt;
        ref->inputRtp(track->media->type, track->plan_rtp->sample_rate, (uint8_t *)buf, len, false);
        return;
    }

    // 复用一个栈上缓冲区，将冗余/主块重新包装成独立RTP包
    // 策略：先处理冗余块（历史帧），再处理主块（当前帧）
    // 为保证RtpChannel能正确排序，冗余块以is_rtx=true传入（不重置nack）
    const uint8_t *block_data = data_ptr;
    uint32_t primary_ts = ntohl(rtp->stamp);

    // 构造一个临时RTP缓冲区（复用原包头部）
    // 最大音频块不超过1500字节，使用栈缓冲足够
    static const size_t kMaxAudioFrameSize = 1500;
    uint8_t tmp_buf[sizeof(RtpHeader) + kMaxAudioFrameSize];
    size_t header_size = (uint8_t *)payload - (uint8_t *)rtp; // RTP固定头 + 扩展头

    for (auto &b : blocks) {
        size_t block_data_len = b.is_primary ? (size_t)(payload_end - block_data) : b.block_len;

        if (block_data_len == 0 || block_data_len > kMaxAudioFrameSize) {
            block_data += block_data_len;
            continue;
        }
        if (header_size + block_data_len > sizeof(tmp_buf)) {
            block_data += block_data_len;
            continue;
        }

        // 复制RTP头
        memcpy(tmp_buf, rtp, header_size);
        auto *fake_rtp = (RtpHeader *)tmp_buf;
        fake_rtp->pt = b.pt;
        if (!b.is_primary) {
            // 冗余块时间戳 = 主块时间戳 - offset
            uint32_t redundant_ts = primary_ts - b.timestamp_offset;
            fake_rtp->stamp = htonl(redundant_ts);
        }
        // 清除扩展头标志，避免解析错误
        fake_rtp->ext = 0;
        size_t fake_header_size = sizeof(RtpHeader); // 去掉扩展头后的纯头大小

        memcpy(tmp_buf + fake_header_size, block_data, block_data_len);
        size_t fake_len = fake_header_size + block_data_len;

        // 冗余块作为重传包传入（is_rtx=true跳过nack统计）
        ref->inputRtp(track->media->type, track->plan_rtp->sample_rate,
                      tmp_buf, fake_len, !b.is_primary);

        block_data += block_data_len;
    }
}

void WebRtcTransportImp::onSendNack(MediaTrack &track, const FCI_NACK &nack, uint32_t ssrc) {
    auto rtcp = RtcpFB::create(RTPFBType::RTCP_RTPFB_NACK, &nack, FCI_NACK::kSize);
    rtcp->ssrc = htonl(track.answer_ssrc_rtp);
    rtcp->ssrc_media = htonl(ssrc);
    sendRtcpPacket((char *)rtcp.get(), rtcp->getSize(), true);
}

void WebRtcTransportImp::onSendTwcc(uint32_t ssrc, const string &twcc_fci) {
    auto rtcp = RtcpFB::create(RTPFBType::RTCP_RTPFB_TWCC, twcc_fci.data(), twcc_fci.size());
    rtcp->ssrc = htonl(0);
    rtcp->ssrc_media = htonl(ssrc);
    sendRtcpPacket((char *)rtcp.get(), rtcp->getSize(), true);
}

///////////////////////////////////////////////////////////////////

void WebRtcTransportImp::onSortedRtp(MediaTrack &track, const string &rid, RtpPacket::Ptr rtp) {
    if (track.media->type == TrackVideo && track.pli_ticker.elapsedTime() > 2000) {
        // 定期发送pli请求关键帧，方便非rtc等协议  [AUTO-TRANSLATED:b992f020]
        // Regularly send pli requests for key frames, which is convenient for non-rtc protocols
        track.pli_ticker.resetTime();
        for (auto &pr : track.rtp_channel_ssrc) {
            sendRtcpPli(pr.first);

            if (_remb_bitrate == -1) {
                // 开启remb，则发送remb包调节比特率  [AUTO-TRANSLATED:20e98cea]
                // If remb is enabled, send remb packets to adjust the bitrate
                GET_CONFIG(size_t, remb_bit_rate, Rtc::kRembBitRate);
                _remb_bitrate = remb_bit_rate;
            }
            if (_remb_bitrate && _answer_sdp->supportRtcpFb(SdpConst::kRembRtcpFb)) {
                sendRtcpRemb(pr.first, _remb_bitrate);
            }
        }
    }

    onRecvRtp(track, rid, std::move(rtp));
}

///////////////////////////////////////////////////////////////////

void WebRtcTransportImp::clearSendRtpMap() {
    _send_rtp_map.clear();
    for (auto &pr : _ssrc_to_track_send) {
        if (!pr.second->rtp_id.empty()) {
            pr.second->rtp_id.clear();
            // 显式通知校正器：该 track 与旧源流的绑定已解除，下一次绑定的源流视为“源切换”。
            // 此处仅置位切换信号，seq/ts 固定映射偏移会在切换后第一个包到达时重算
            // （那时才同时具备上次输出值与新源流首包原始值）。
            pr.second->switch_corrector.onSourceSwitch();
        }
        pr.second->origin_rtp_ext_ctx = nullptr;
    }
}

Json::Value WebRtcTransportImp::getSendTrackInfoList() const {
    Json::Value result(Json::arrayValue);
    for (const auto &pr : _send_rtp_map) {
        const auto &track = pr.second;
        Json::Value item;
        item["ssrc"] = track->answer_ssrc_rtp;
        item["mid"] = track->media ? track->media->mid : "";
        item["rtp_id"] = track->rtp_id;
        if (track->rtcp_context_send) {
            item["bytes"] = (Json::UInt64)track->rtcp_context_send->getBytes();
            item["packets"] = (Json::UInt64)track->rtcp_context_send->getPackets();
            item["last_rtp_stamp"] = track->rtcp_context_send->getLastRtpStamp();
            item["last_ntp_stamp_ms"] = (Json::UInt64)track->rtcp_context_send->getLastNtpStampMs();
        } else {
            item["bytes"] = (Json::UInt64)0;
            item["packets"] = (Json::UInt64)0;
            item["last_rtp_stamp"] = (uint32_t)0;
            item["last_ntp_stamp_ms"] = (Json::UInt64)0;
        }
        result.append(std::move(item));
    }
    return result;
}

void WebRtcTransportImp::onSendRtp(const RtpPacket::Ptr &rtp_in, bool flush, bool rtx, MediaTrack *track, const RtpExtContext *ext_ctx, const std::string *rtp_id, const std::string *bind_mid) {
    auto rtp = rtp_in;
    if (!track) {
        auto ssrc = rtp->getSSRC();
        std::string ssrc_str;
        if (rtp_id) {
            ssrc_str = *rtp_id;
        } else {
            ssrc_str.assign((char *)&ssrc, sizeof(ssrc));
        }
        auto it = _send_rtp_map.find(ssrc_str);
        if (it != _send_rtp_map.end()) {
            track = it->second.get();
        } else {
            for (auto &pr : _ssrc_to_track_send) {
                auto &m_track = pr.second;
                if (m_track->media->type != rtp->type || !m_track->rtp_id.empty()) {
                    continue;
                }
                if (bind_mid && !bind_mid->empty() && m_track->media->mid != *bind_mid) {
                    // mid不匹配
                    continue;
                }
                m_track->rtp_id = rtp_id ? *rtp_id : std::to_string(ssrc);
                if (ext_ctx) {
                    m_track->origin_rtp_ext_ctx = std::make_shared<RtpExtContext>(*ext_ctx);
                }
                track = m_track.get();
                _send_rtp_map.emplace(ssrc_str, m_track);
                InfoL << "send ssrc: " << m_track->rtp_id << " mapped to track: " << track->answer_ssrc_rtp << ", mid: " << track->media->mid << ", codec: " << track->plan_rtp->codec;
                break;
            }
        }
    }
    if (!track) {
        // 忽略，对方不支持该编码类型  [AUTO-TRANSLATED:498ee936]
        // Ignore, the other party does not support this encoding type
        return;
    }
    if (!track->rtcp_context_send) {
        WarnL << "track is recvonly: " << track->media->mid;
        return;
    }

    if (!rtx) {
        // RTP seq/timestamp 源切换校正：
        // 同一输出 track（MID）可能先后复用多个上游源流，各源流 seq/ts 独立编号，
        // 直接转发会让接收端 jitter buffer 误判丢包或卡帧。源切换由 clearSendRtpMap
        // 显式触发（switch_corrector.onSourceSwitch）：切换后据上次输出值重算固定偏移，
        // 未切换时偏移恒定，输出 = 输入 + 偏移，完整保留源流内部 seq/ts 相对变化。
        // 注意：RTX 重传包来自 nack_list，已携带校正后的 seq/ts，不能再次校正，
        //       否则会重复叠加偏移并破坏 OSN 与接收端已见 seq 的一致性，故仅对非 RTX 处理。
        auto seq = rtp->getSeq();
        auto stamp = rtp->getStamp();
        bool first_pkt = !track->switch_corrector.isInitialized();
        // 源切换：已建立基准（非首包）且收到 clearSendRtpMap 的切换信号，本包将重算固定偏移
        bool source_switch = !first_pkt && track->switch_corrector.isSwitchPending();

        uint16_t corrected_seq = seq;
        uint32_t corrected_stamp = stamp;
        track->switch_corrector.input(seq, stamp, corrected_seq, corrected_stamp);

        // 诊断日志：仅在“源切换”重算偏移时打印（首包偏移为 0、无实际校正，不打印以免噪声）
        if (source_switch) {
            InfoL << "[mid=" << track->media->mid << "] source_switch"
                  << " rtp_id=" << track->rtp_id << " seq=" << seq << "->" << corrected_seq
                  << " stamp=" << stamp << "->" << corrected_stamp;
        }

        // 仅在 seq 或 timestamp 确实被修改时才克隆包（避免污染共享的 rtp_in）
        if (corrected_seq != seq || corrected_stamp != stamp) {
            // 这里拷贝rtp 原因是onSendRtp发送rtp时，可能mid随时切换不同的rtp流，内部会修改seq/ts，
            // 会导致seq/ts互相干扰；但是这样比较影响性能
            auto copy = RtpPacket::create();
            copy->clone(*rtp);
            rtp = std::move(copy);
            // 应用固定映射偏移（未改变的一侧回写原值，等价于保持不变）
            rtp->getHeader()->seq = htons(corrected_seq);
            rtp->getHeader()->stamp = htonl(corrected_stamp);
        }

        // 统计rtp发送情况，好做sr汇报  [AUTO-TRANSLATED:142028b2]
        // Statistics of RTP sending, for SR reporting
        track->rtcp_context_send->onRtp(
            rtp->getSeq(), rtp->getStamp(), rtp->ntp_stamp, rtp->sample_rate,
            rtp->size() - RtpPacket::kRtpTcpHeaderSize);
        track->nack_list.pushBack(rtp);
#if 0
        // 此处模拟发送丢包  [AUTO-TRANSLATED:9612f08e]
        // Simulate packet loss here
        if (rtp->type == TrackVideo && rtp->getSeq() % 100 == 0) {
            return;
        }
#endif
    } else {
        // 发送rtx重传包  [AUTO-TRANSLATED:ae60e1fd]
        // Send RTX retransmission packets
        // TraceL << "send rtx rtp:" << rtp->getSeq();
    }
    pair<bool /*rtx*/, MediaTrack *> ctx { rtx, track };
    sendRtpPacket(rtp->data() + RtpPacket::kRtpTcpHeaderSize, rtp->size() - RtpPacket::kRtpTcpHeaderSize, flush, &ctx);
    _bytes_usage += rtp->size() - RtpPacket::kRtpTcpHeaderSize;

    if (track->rtcp_sr_send_ticker.elapsedTime() > 5000) {
        track->rtcp_sr_send_ticker.resetTime();
        auto sr = track->rtcp_context_send->createRtcpSR(track->answer_ssrc_rtp);
        if (sr && sr->size() > 0) {
            sendRtcpPacket(sr->data(), sr->size(), true);
        }
    }
}

void WebRtcTransportImp::onBeforeEncryptRtp(const char *buf, int &len, void *ctx) {
    auto pr = (pair<bool /*rtx*/, MediaTrack *> *)ctx;
    auto header = (RtpHeader *)buf;

    if (pr->second->origin_rtp_ext_ctx) {
        pr->second->origin_rtp_ext_ctx->parseRtpExt(header, len);
        // ext id从本机映射到客户端
        pr->second->origin_rtp_ext_ctx->changeRtpExt(_rtp_ext_ctx);
    }

    if (!pr->first || !pr->second->plan_rtx) {
        // 普通的rtp,或者不支持rtx, 修改目标pt和ssrc  [AUTO-TRANSLATED:e1264971]
        // Ordinary RTP, or does not support RTX, modify the target PT and SSRC
        header->pt = pr->second->plan_rtp->pt;
        header->ssrc = htonl(pr->second->answer_ssrc_rtp);
    } else {
        // 重传的rtp, rtx  [AUTO-TRANSLATED:e863a518]
        // Retransmitted RTP, RTX
        header->pt = pr->second->plan_rtx->pt;
        if (pr->second->answer_ssrc_rtx) {
            // 有rtx单独的ssrc,有些情况下，浏览器支持rtx，但是未指定rtx单独的ssrc  [AUTO-TRANSLATED:181cee9a]
            // RTX has a separate SSRC, in some cases, the browser supports RTX, but does not specify a separate SSRC for RTX
            header->ssrc = htonl(pr->second->answer_ssrc_rtx);
        } else {
            // 未单独指定rtx的ssrc，那么使用rtp的ssrc  [AUTO-TRANSLATED:dcafdd75]
            // If RTX SSRC is not specified separately, use the RTP SSRC
            header->ssrc = htonl(pr->second->answer_ssrc_rtp);
        }

        auto origin_seq = ntohs(header->seq);
        // seq跟原来的不一样  [AUTO-TRANSLATED:803f9a5e]
        // The sequence is different from the original
        header->seq = htons(pr->second->rtx_seq);
        ++pr->second->rtx_seq;

        auto payload = header->getPayloadData();
        auto payload_size = header->getPayloadSize(len);
        if (payload_size) {
            // rtp负载后移两个字节，这两个字节用于存放osn  [AUTO-TRANSLATED:b7eed70e]
            // The RTP payload is shifted two bytes, these two bytes are used to store OSN
            // https://datatracker.ietf.org/doc/html/rfc4588#section-4
            memmove(payload + 2, payload, payload_size);
        }
        payload[0] = origin_seq >> 8;
        payload[1] = origin_seq & 0xFF;
        len += 2;
    }
}

void WebRtcTransportImp::safeShutdown(const SockException &ex) {
    std::weak_ptr<WebRtcTransportImp> weak_self = static_pointer_cast<WebRtcTransportImp>(shared_from_this());
    getPoller()->async([ex, weak_self]() {
        if (auto strong_self = weak_self.lock()) {
            strong_self->onShutdown(ex);
        }
    });
}

void WebRtcTransportImp::onShutdown(const SockException &ex) {
    WarnL << ex;
    WebRtcTransport::onShutdown(ex);
    unrefSelf();
}

uint64_t WebRtcTransportImp::getBytesUsage() const {
    return _bytes_usage;
}

uint64_t WebRtcTransportImp::getDuration() const {
    return _alive_ticker.createdTime() / 1000;
}

void WebRtcTransportImp::onRtcpBye(){}

/////////////////////////////////////////////////////////////////////////////////////////////

void WebRtcTransportImp::registerSelf() {
    _self = static_pointer_cast<WebRtcTransportImp>(shared_from_this());
    WebRtcTransportManager::Instance().addItem(getIdentifier(), _self);
}

void WebRtcTransportImp::unrefSelf() {
    _self = nullptr;
}

void WebRtcTransportImp::unregisterSelf() {
    DebugL;
    unrefSelf();
    WebRtcTransportManager::Instance().removeItem(getIdentifier());
}

WebRtcTransportManager &WebRtcTransportManager::Instance() {
    static WebRtcTransportManager s_instance;
    return s_instance;
}

void WebRtcTransportManager::addItem(const string &key, const WebRtcTransportImp::Ptr &ptr) {
    lock_guard<mutex> lck(_mtx);
    _map[key] = ptr;
}

WebRtcTransportImp::Ptr WebRtcTransportManager::getItem(const string &key) {
    if (key.empty()) {
        return nullptr;
    }
    lock_guard<mutex> lck(_mtx);
    auto it = _map.find(key);
    if (it == _map.end()) {
        return nullptr;
    }
    return it->second.lock();
}

void WebRtcTransportManager::removeItem(const string &key) {
    lock_guard<mutex> lck(_mtx);
    _map.erase(key);
}

//////////////////////////////////////////////////////////////////////////////////////////////

WebRtcPluginManager &WebRtcPluginManager::Instance() {
    static WebRtcPluginManager s_instance;
    return s_instance;
}

void WebRtcPluginManager::registerPlugin(const string &type, Plugin cb) {
    InfoL << "Load webrtc plugin:" << type;
    lock_guard<mutex> lck(_mtx_creator);
    _map_creator[type] = std::move(cb);
}

void WebRtcPluginManager::setListener(Listener cb) {
    lock_guard<mutex> lck(_mtx_creator);
    _listener = std::move(cb);
}

// 插件注册改为首次协商时懒加载，避免静态初始化顺序问题  [AUTO-TRANSLATED:1c7b6f2c]
// Plugin registration is deferred to the first negotiation to avoid static initialization order issues
static void registerWebrtcPluginOnce();

void WebRtcPluginManager::negotiateSdp(SocketHelper& sender, const string &type, const WebRtcArgs &args, const onCreateWebRtc &cb_in) {
    registerWebrtcPluginOnce();

    onCreateWebRtc cb;
    lock_guard<mutex> lck(_mtx_creator);
    if (_listener) {
        auto listener = _listener;
        auto args_ptr = args.shared_from_this();
        auto sender_ptr = static_pointer_cast<SocketHelper>(sender.shared_from_this());
        cb = [listener, sender_ptr, type, args_ptr, cb_in](const WebRtcInterface &rtc) {
            listener(*sender_ptr, type, *args_ptr, rtc);
            cb_in(rtc);
        };
    } else {
        cb = cb_in;
    }

    auto it = _map_creator.find(type);
    if (it == _map_creator.end()) {
        cb_in(WebRtcException(SockException(Err_other, "the type can not supported")));
        return;
    }
    it->second(sender, type, args, cb);
}

void echo_plugin(SocketHelper& sender, const std::string &type, const WebRtcArgs &args, const onCreateWebRtc &cb) {
    cb(*WebRtcEchoTest::create(EventPollerPool::Instance().getPoller()));
}

template<typename Type>
void push_plugin(SocketHelper& sender, const std::string &type, const WebRtcArgs &args, const onCreateWebRtc &cb) {
    MediaInfo info(args["url"]);
    Broadcast::PublishAuthInvoker invoker = [cb, info, type](const string &err, const ProtocolOption &option) mutable {
        if (!err.empty()) {
            cb(WebRtcException(SockException(Err_other, err)));
            return;
        }

        RtspMediaSourceImp::Ptr push_src;
        std::shared_ptr<void> push_src_ownership;
        auto src = MediaSource::find(RTSP_SCHEMA, info.vhost, info.app, info.stream);
        auto push_failed = (bool)src;

        while (src) {
            // 尝试断连后继续推流  [AUTO-TRANSLATED:9eaaa6dd]
            // Try to continue streaming after disconnecting
            auto rtsp_src = dynamic_pointer_cast<RtspMediaSourceImp>(src);
            if (!rtsp_src) {
                // 源不是rtsp推流产生的  [AUTO-TRANSLATED:47b87993]
                // The source is not generated by RTSP streaming
                break;
            }
            auto ownership = rtsp_src->getOwnership();
            if (!ownership) {
                // 获取推流源所有权失败  [AUTO-TRANSLATED:256190b2]
                // Failed to get the ownership of the streaming source
                break;
            }
            push_src = std::move(rtsp_src);
            push_src_ownership = std::move(ownership);
            push_failed = false;
            break;
        }

        if (push_failed) {
            cb(WebRtcException(SockException(Err_other, "already publishing")));
            return;
        }

        if (!push_src) {
            push_src = std::make_shared<RtspMediaSourceImp>(info);
            push_src_ownership = push_src->getOwnership();
            push_src->setProtocolOption(option);
        }
        auto rtc = Type::create(EventPollerPool::Instance().getPoller(), push_src, push_src_ownership, info, option,
            WebRtcTransport::Role::PEER, WebRtcTransport::SignalingProtocols::WHEP_WHIP);
        push_src->setListener(rtc);
        cb(*rtc);
    };

    // rtsp推流需要鉴权  [AUTO-TRANSLATED:c2cbb7ed]
    // RTSP streaming requires authentication
    auto flag = NOTICE_EMIT(BroadcastMediaPublishArgs, Broadcast::kBroadcastMediaPublish, MediaOriginType::rtc_push, info, invoker, sender);
    if (!flag) {
        // 该事件无人监听,默认不鉴权  [AUTO-TRANSLATED:e1fbc6ae]
        // No one is listening to this event, authentication is not enabled by default
        invoker("", ProtocolOption());
    }
}

template<typename Type>
void play_plugin(SocketHelper &sender, const std::string &type, const WebRtcArgs &args, const onCreateWebRtc &cb) {

    MediaInfo info(args["url"]);
    auto session_ptr = static_pointer_cast<Session>(sender.shared_from_this());
    Broadcast::AuthInvoker invoker = [cb, info, session_ptr](const string &err) mutable {
        if (!err.empty()) {
            cb(WebRtcException(SockException(Err_other, err)));
            return;
        }

        // webrtc播放的是rtsp的源  [AUTO-TRANSLATED:649ae489]
        // WebRTC plays the RTSP source
        info.schema = RTSP_SCHEMA;
        MediaSource::findAsync(info, session_ptr, [=](const MediaSource::Ptr &src_in) mutable {
            auto src = dynamic_pointer_cast<RtspMediaSource>(src_in);
            if (!src) {
                cb(WebRtcException(SockException(Err_other, "stream not found")));
                return;
            }
            // 还原成rtc，目的是为了hook时识别哪种播放协议  [AUTO-TRANSLATED:fe8dd2dc]
            // Restore to RTC, the purpose is to identify which playback protocol during hooking
            info.schema = "rtc";
            auto rtc = Type::create(EventPollerPool::Instance().getPoller(), src, info,
                WebRtcTransport::Role::PEER, WebRtcTransport::SignalingProtocols::WHEP_WHIP);
            cb(*rtc);
        });
    };

    // 广播通用播放url鉴权事件  [AUTO-TRANSLATED:81e24be4]
    // Broadcast a universal playback URL authentication event
    auto flag = NOTICE_EMIT(BroadcastMediaPlayedArgs, Broadcast::kBroadcastMediaPlayed, info, invoker, sender);
    if (!flag) {
        // 该事件无人监听,默认不鉴权  [AUTO-TRANSLATED:e1fbc6ae]
        // No one is listening to this event, authentication is not enabled by default
        invoker("");
    }
}

static void setWebRtcArgs(const WebRtcArgs &args, WebRtcInterface &rtc) {
    {
        static auto is_vaild_ip = [](const std::string &ip) -> bool {
            int a, b, c, d;
            return sscanf(ip.c_str(), "%d.%d.%d.%d", &a, &b, &c, &d) == 4;
        };
        std::string host = args["Host"];
        if (!host.empty()) {
            auto local_ip = host.substr(0, host.find(':'));
            if (!is_vaild_ip(local_ip) || local_ip == "127.0.0.1") {
                local_ip = "";
            }
            rtc.setLocalIp(std::move(local_ip));
        }
    }

    auto preferred_tcp = args["preferred_tcp"];
    if (!preferred_tcp.empty()) {
        rtc.setPreferredTcp(preferred_tcp);
    } else {
        GET_CONFIG(bool, s_preferred_tcp, Rtc::kPreferredTcp);
        rtc.setPreferredTcp(s_preferred_tcp);
    }

    auto remb_bitrate = args["remb_bitrate"];
    if (!remb_bitrate.empty()) {
        rtc.setRembBitrate(remb_bitrate);
    }

    {
        vector<SdpAttrCandidate> cands;
        {
            auto cand_str = trim(args["cand_udp"]);
            auto ip_port = toolkit::split(cand_str, ":");
            if (ip_port.size() == 2) {
                // udp优先  [AUTO-TRANSLATED:b428f63d]
                // UDP priority
                auto ice_cand = makeIceCandidate(ip_port[0], atoi(ip_port[1].data()), preferred_tcp ? 100 : 120, "udp");
                cands.emplace_back(std::move(*ice_cand));
            }
        }
        {
            auto cand_str = trim(args["cand_tcp"]);
            auto ip_port = toolkit::split(cand_str, ":");
            if (ip_port.size() == 2) {
                // tcp模式  [AUTO-TRANSLATED:62fddf91]
                // TCP mode
                auto ice_cand = makeIceCandidate(ip_port[0], atoi(ip_port[1].data()), preferred_tcp ? 120 : 100, "tcp");
                cands.emplace_back(std::move(*ice_cand));
            }
        }
        if (!cands.empty()) {
            // udp优先  [AUTO-TRANSLATED:b428f63d]
            // UDP priority
            rtc.setIceCandidate(std::move(cands));
        }
    }
}

float WebRtcTransport::getTimeOutSec() {
    GET_CONFIG(uint32_t, timeout, Rtc::kTimeOutSec);
    if (timeout <= 0) {
        WarnL << "config rtc. " << Rtc::kTimeOutSec << ": " << timeout << " not vaild";
        return 5;
    }
    return (float)timeout;
}

static void registerWebrtcPluginOnce() {
    static onceToken s_rtc_auto_register([]() {
#if !defined (NDEBUG)
        // debug模式才开启echo插件  [AUTO-TRANSLATED:48fcb116]
        // Enable echo plugin only in debug mode
        WebRtcPluginManager::Instance().registerPlugin("echo", echo_plugin);
#endif
        WebRtcPluginManager::Instance().registerPlugin("push", push_plugin<WebRtcPusher>);
        WebRtcPluginManager::Instance().registerPlugin("play", play_plugin<WebRtcPlayer>);
        WebRtcPluginManager::Instance().registerPlugin("talk", play_plugin<WebRtcTalk>);

        WebRtcPluginManager::Instance().setListener([](SocketHelper &sender, const std::string &type, const WebRtcArgs &args, const WebRtcInterface &rtc) {
            setWebRtcArgs(args, const_cast<WebRtcInterface &>(rtc));
        });
    });
}

void WebRtcTransport::onIceTransportRecvData(const toolkit::Buffer::Ptr& buffer, const IceTransport::Pair::Ptr& pair) {
    return inputSockData(buffer->data(), buffer->size(), pair);
}

void translateIPFromEnv(std::vector<std::string> &v) {
    for (auto iter = v.begin(); iter != v.end();) {
        if (start_with(*iter, "$")) {
            auto ip = toolkit::getEnv(*iter);
            if (ip.empty()) {
                iter = v.erase(iter);
            } else {
                *iter++ = ip;
            }
        } else {
            ++iter;
        }
    }
}

}// namespace mediakit
