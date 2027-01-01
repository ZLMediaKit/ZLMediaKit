/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#include "WebRtcPusher.h"
#include <algorithm>
#include <atomic>
#include <thread>
#include <utility>
#include <vector>
#include "Common/config.h"
#include "Rtsp/RtspMediaSourceImp.h"

using namespace std;
using namespace toolkit;

namespace mediakit {

WebRtcPusher::Ptr WebRtcPusher::create(const EventPoller::Ptr &poller,
                                       const RtspMediaSource::Ptr &src,
                                       const std::shared_ptr<void> &ownership,
                                       const MediaInfo &info,
                                       const ProtocolOption &option,
                                       WebRtcTransport::Role role,
                                       WebRtcTransport::SignalingProtocols signaling_protocols) {
    WebRtcPusher::Ptr pusher(new WebRtcPusher(poller, src, ownership, info, option), [](WebRtcPusher *ptr) {
        ptr->onDestory();
        delete ptr;
    });

    pusher->setRole(role);
    pusher->setSignalingProtocols(signaling_protocols);
    pusher->onCreate();
    return pusher;
}

WebRtcPusher::WebRtcPusher(const EventPoller::Ptr &poller,
                           const RtspMediaSource::Ptr &src,
                           const std::shared_ptr<void> &ownership,
                           const MediaInfo &info,
                           const ProtocolOption &option) : WebRtcTransportImp(poller) {
    _media_info = info;
    _push_src = src;
    _push_src_ownership = ownership;
    _continue_push_ms = option.continue_push_ms;
    CHECK(_push_src);
}

constexpr size_t WebRtcPusher::kMaxPendingSimRtpPackets;

namespace {

class SimulcastPublishSockInfo : public toolkit::SockInfo {
public:
    explicit SimulcastPublishSockInfo(const WebRtcPusher &pusher)
        : _session(pusher.getSession())
        , _id(pusher.getIdentifier()) {}

    string get_local_ip() override {
        return _session ? _session->get_local_ip() : "0.0.0.0";
    }

    uint16_t get_local_port() override {
        return _session ? _session->get_local_port() : 0;
    }

    string get_peer_ip() override {
        return _session ? _session->get_peer_ip() : "0.0.0.0";
    }

    uint16_t get_peer_port() override {
        return _session ? _session->get_peer_port() : 0;
    }

    string getIdentifier() const override {
        return _session ? _session->getIdentifier() : _id;
    }

private:
    toolkit::Session::Ptr _session;
    string _id;
};

bool isStandaloneInboundRid(const RtcMedia &media, WebRtcTransport::Role role, const string &rid) {
    if (rid.empty() || !RtpExtContext::isValidRid(rid)) {
        return false;
    }
    const auto &standalone = (role == WebRtcTransport::Role::CLIENT)
        ? media.standalone_rids_send
        : media.standalone_rids_recv;
    return std::find(standalone.begin(), standalone.end(), rid) != standalone.end();
}

} // namespace

void WebRtcPusher::detachSimulcastSourcesLocked(
    std::unordered_map<std::string/*rid*/, RtspMediaSource::Ptr> &sim_sources,
    std::unordered_map<std::string/*rid*/, std::shared_ptr<void> > &sim_ownerships,
    std::unordered_map<std::string/*rid*/, std::deque<RtpPacket::Ptr> > &sim_pending) {
    sim_sources.swap(_push_src_sim);
    sim_ownerships.swap(_push_src_sim_ownership);
    sim_pending.swap(_push_src_sim_pending);
}

void WebRtcPusher::removeSimulcastSource(
    const string &rid, const RtspMediaSource::Ptr &expected_src, bool mark_denied) {
    RtspMediaSource::Ptr removed_src;
    std::shared_ptr<void> removed_ownership;
    std::deque<RtpPacket::Ptr> removed_pending;
    {
        std::lock_guard<std::recursive_mutex> lock(_mtx);
        auto it_cur = _push_src_sim.find(rid);
        if (it_cur == _push_src_sim.end() || it_cur->second != expected_src) {
            return;
        }
        removed_src = std::move(it_cur->second);
        _push_src_sim.erase(it_cur);

        auto it_own = _push_src_sim_ownership.find(rid);
        if (it_own != _push_src_sim_ownership.end()) {
            removed_ownership = std::move(it_own->second);
            _push_src_sim_ownership.erase(it_own);
        }

        auto it_pending = _push_src_sim_pending.find(rid);
        if (it_pending != _push_src_sim_pending.end()) {
            removed_pending = std::move(it_pending->second);
            _push_src_sim_pending.erase(it_pending);
        }

        if (mark_denied) {
            _push_src_sim_auth[rid] = SimAuthState::kDenied;
        }
    }
    removed_pending.clear();
    removed_ownership.reset();
    removed_src.reset();
}

void WebRtcPusher::clearSimulcastSources() {
    decltype(_push_src_sim) sim_sources;
    decltype(_push_src_sim_ownership) sim_ownerships;
    decltype(_push_src_sim_pending) sim_pending;
    {
        std::lock_guard<std::recursive_mutex> lock(_mtx);
        detachSimulcastSourcesLocked(sim_sources, sim_ownerships, sim_pending);
    }
    sim_pending.clear();
    sim_ownerships.clear();
    sim_sources.clear();
}

bool WebRtcPusher::close(MediaSource &sender) {
    onShutdown(SockException(Err_shutdown, "close media: " + sender.getUrl()));
    // 主动关闭推流，那么不延时注销  [AUTO-TRANSLATED:ee7cc580]
    // Actively close the stream, then do not delay the logout
    return true;
}

int WebRtcPusher::totalReaderCount(MediaSource &sender) {
    RtspMediaSource::Ptr push_src;
    std::vector<RtspMediaSource::Ptr> sim_srcs;
    {
        std::lock_guard<std::recursive_mutex> lock(_mtx);
        push_src = _push_src;
        if (_simulcast) {
            sim_srcs.reserve(_push_src_sim.size());
            for (auto &src : _push_src_sim) {
                if (src.second) {
                    sim_srcs.emplace_back(src.second);
                }
            }
        }
    }
    auto total_count = push_src ? push_src->totalReaderCount() : 0;
    for (auto &src : sim_srcs) {
        total_count += src->totalReaderCount();
    }
    return total_count;
}

MediaOriginType WebRtcPusher::getOriginType(MediaSource &sender) const {
    return MediaOriginType::rtc_push;
}

string WebRtcPusher::getOriginUrl(MediaSource &sender) const {
    return _media_info.full_url;
}

std::shared_ptr<SockInfo> WebRtcPusher::getOriginSock(MediaSource &sender) const {
    return static_pointer_cast<SockInfo>(getSession());
}

toolkit::EventPoller::Ptr WebRtcPusher::getOwnerPoller(MediaSource &sender) {
    return getPoller();
}

void WebRtcPusher::finalizeSimulcastPublish(
    const string &rid, const string &sim_stream, const string &err, const ProtocolOption &option) {
    auto strong_self = shared_from_this();
    RtspMediaSource::Ptr src_imp;
    std::deque<RtpPacket::Ptr> pending;
    {
        std::lock_guard<std::recursive_mutex> lock(_mtx);
        auto detach_pending = [&]() {
            auto it_pending = _push_src_sim_pending.find(rid);
            if (it_pending != _push_src_sim_pending.end()) {
                pending = std::move(it_pending->second);
                _push_src_sim_pending.erase(it_pending);
            }
        };
        auto it_auth = _push_src_sim_auth.find(rid);
        if (it_auth == _push_src_sim_auth.end() || it_auth->second != SimAuthState::kPending) {
            return;
        }
        if (_shutdown || !err.empty() || !_push_src) {
            WarnL << "Simulcast stream publish denied (" << sim_stream << "): " << err;
            it_auth->second = SimAuthState::kDenied;
            detach_pending();
            return;
        }

        ProtocolOption sim_option = option;
        sim_option.stream_replace.clear();
        try {
            if (auto push_imp = std::dynamic_pointer_cast<RtspMediaSourceImp>(_push_src)) {
                src_imp = push_imp->clone(sim_stream, sim_option);
            } else {
                src_imp = _push_src->clone(sim_stream);
                if (auto rtsp_imp = std::dynamic_pointer_cast<RtspMediaSourceImp>(src_imp)) {
                    rtsp_imp->setProtocolOption(sim_option);
                }
            }
        } catch (const std::exception &ex) {
            WarnL << "Failed to initialize cloned simulcast stream (" << sim_stream << "): " << ex.what();
            it_auth->second = SimAuthState::kDenied;
            detach_pending();
            return;
        }
        if (!src_imp) {
            WarnL << "Failed to clone simulcast stream: " << sim_stream;
            it_auth->second = SimAuthState::kDenied;
            detach_pending();
            return;
        }
        auto ownership = src_imp->getOwnership();
        if (!ownership) {
            WarnL << "Failed to acquire ownership for simulcast stream: " << sim_stream;
            it_auth->second = SimAuthState::kDenied;
            detach_pending();
            return;
        }

        src_imp->setListener(static_pointer_cast<WebRtcPusher>(strong_self));
        _push_src_sim_ownership[rid] = std::move(ownership);
        _push_src_sim[rid] = src_imp;
        it_auth->second = SimAuthState::kAuthorized;

        detach_pending();
    }

    while (!pending.empty()) {
        {
            std::lock_guard<std::recursive_mutex> lock(_mtx);
            if (_shutdown || !_push_src) {
                return;
            }
            auto it_cur = _push_src_sim.find(rid);
            if (it_cur == _push_src_sim.end() || it_cur->second != src_imp) {
                return;
            }
        }
        try {
            src_imp->onWrite(std::move(pending.front()), false);
        } catch (const std::exception &ex) {
            WarnL << "Simulcast stream onWrite failed (" << sim_stream << "): " << ex.what();
            removeSimulcastSource(rid, src_imp, true);
            return;
        }
        pending.pop_front();
    }
}

void WebRtcPusher::onRecvRtp(MediaTrack &track, const string &rid, RtpPacket::Ptr rtp) {
    if (!rtp) {
        return;
    }
    auto self_guard = shared_from_this();

    if (!_simulcast || (rtp->type != TrackAudio && track.media && !track.media->supportSimulcast())) {
        if (!rid.empty() && (!track.media || !isStandaloneInboundRid(*track.media, getRole(), rid))) {
            return;
        }
        RtspMediaSource::Ptr push_src;
        {
            std::lock_guard<std::recursive_mutex> lock(_mtx);
            if (_shutdown || !_push_src) {
                return;
            }
            push_src = _push_src;
        }
        push_src->onWrite(std::move(rtp), false);
        return;
    }

    if (rtp->type == TrackAudio) {
        // 音频  [AUTO-TRANSLATED:a577d8e1]
        // Audio
        if (!rid.empty()
            && (!track.media || track.media->supportSimulcast()
                || !isStandaloneInboundRid(*track.media, getRole(), rid))) {
            return;
        }
        std::vector<std::pair<std::string, RtspMediaSource::Ptr>> targets;
        {
            std::lock_guard<std::recursive_mutex> lock(_mtx);
            if (_shutdown || !_push_src) {
                return;
            }
            targets.reserve(_push_src_sim.size());
            for (auto &pr : _push_src_sim) {
                if (pr.second) {
                    targets.emplace_back(pr.first, pr.second);
                }
            }
        }
        for (size_t i = 0; i < targets.size(); ++i) {
            const string &target_rid = targets[i].first;
            const RtspMediaSource::Ptr &target_src = targets[i].second;
            {
                std::lock_guard<std::recursive_mutex> lock(_mtx);
                if (_shutdown || !_push_src) {
                    break;
                }
                auto it = _push_src_sim.find(target_rid);
                if (it == _push_src_sim.end() || it->second != target_src) {
                    continue;
                }
            }
            try {
                target_src->onWrite(rtp, false);
            } catch (const std::exception &ex) {
                WarnL << "Simulcast stream audio onWrite failed (rid=" << target_rid << "): " << ex.what();
                removeSimulcastSource(target_rid, target_src, true);
            }
        }
        return;
    }

    // 视频 simulcast：严格按 SDP 协商 rtp_rids 白名单与 RFC 8851 字符集/上限校验
    if (rid.empty() || !RtpExtContext::isValidRid(rid) || !track.media) {
        WarnL << "Drop simulcast RTP with invalid rid: " << rid;
        return;
    }
    const auto &negotiated_rids = track.media->rtp_rids;
    if (negotiated_rids.empty()
        || std::find(negotiated_rids.begin(), negotiated_rids.end(), rid) == negotiated_rids.end()) {
        WarnL << "Drop simulcast RTP with unnegotiated rid: " << rid;
        return;
    }

    RtspMediaSource::Ptr sim_src;
    RtspMediaSource::Ptr base_src;
    string sim_stream;
    MediaInfo sim_info;
    {
        std::lock_guard<std::recursive_mutex> lock(_mtx);
        if (_shutdown || !_push_src) {
            return;
        }

        auto it_src = _push_src_sim.find(rid);
        if (it_src != _push_src_sim.end() && it_src->second) {
            sim_src = it_src->second;
        } else {
            auto it_auth = _push_src_sim_auth.find(rid);
            if (it_auth != _push_src_sim_auth.end()) {
                if (it_auth->second == SimAuthState::kPending) {
                    auto &pending = _push_src_sim_pending[rid];
                    if (pending.size() < kMaxPendingSimRtpPackets) {
                        pending.push_back(std::move(rtp));
                    }
                }
                return;
            }

            const size_t max_sim = (std::min)(negotiated_rids.size(), RtpExtContext::kMaxSimulcastRids);
            if (_push_src_sim.size() >= max_sim || _push_src_sim_auth.size() >= max_sim) {
                WarnL << "Reject simulcast stream beyond negotiated limit: " << rid;
                return;
            }

            sim_stream = _push_src->getMediaTuple().stream + '_' + rid;
            if (MediaSource::find(_media_info.vhost, _media_info.app, sim_stream)) {
                WarnL << "Reject simulcast clone colliding with active stream: " << sim_stream;
                _push_src_sim_auth[rid] = SimAuthState::kDenied;
                return;
            }

            _push_src_sim_auth[rid] = SimAuthState::kPending;
            _push_src_sim_pending[rid].push_back(std::move(rtp));
            base_src = _push_src;
            sim_info = _media_info;
            sim_info.stream = sim_stream;
        }
    }

    if (sim_src) {
        try {
            sim_src->onWrite(std::move(rtp), false);
        } catch (const std::exception &ex) {
            WarnL << "Simulcast stream onWrite failed (rid=" << rid << "): " << ex.what();
            removeSimulcastSource(rid, sim_src, true);
        }
        return;
    }

    weak_ptr<WebRtcPusher> weak_self = static_pointer_cast<WebRtcPusher>(self_guard);
    const std::thread::id caller_tid = std::this_thread::get_id();
    auto sync_flag = std::make_shared<bool>(true);
    auto settled = std::make_shared<std::atomic_flag>();
    settled->clear(std::memory_order_relaxed);
    Broadcast::PublishAuthInvoker invoker = [weak_self, rid, sim_stream, caller_tid, sync_flag, settled](
                                                const string &err, const ProtocolOption &option) {
        if (settled->test_and_set(std::memory_order_acq_rel)) {
            return;
        }
        auto strong_self = weak_self.lock();
        if (!strong_self) {
            return;
        }
        if (std::this_thread::get_id() == caller_tid && *sync_flag) {
            strong_self->finalizeSimulcastPublish(rid, sim_stream, err, option);
            return;
        }
        strong_self->getPoller()->async([weak_self, rid, sim_stream, err, option]() {
            if (auto self = weak_self.lock()) {
                self->finalizeSimulcastPublish(rid, sim_stream, err, option);
            }
        });
    };

    SimulcastPublishSockInfo sock_info(*this);
    auto flag = NOTICE_EMIT(
        BroadcastMediaPublishArgs,
        Broadcast::kBroadcastMediaPublish,
        MediaOriginType::rtc_push,
        sim_info,
        invoker,
        sock_info);
    if (!flag) {
        ProtocolOption default_option;
        if (auto push_imp = std::dynamic_pointer_cast<RtspMediaSourceImp>(base_src)) {
            default_option = push_imp->getProtocolOption();
        }
        invoker("", default_option);
    }
    *sync_flag = false;
}

void WebRtcPusher::onStartWebRTC() {
    WebRtcTransportImp::onStartWebRTC();
    _simulcast = _answer_sdp->supportSimulcast();
    RtspMediaSource::Ptr push_src;
    {
        std::lock_guard<std::recursive_mutex> lock(_mtx);
        if (!_shutdown) {
            push_src = _push_src;
        }
    }
    if (canRecvRtp() && push_src) {
        push_src->setSdp(_answer_sdp->toRtspSdp());
    }
}

void WebRtcPusher::onDestory() {
    auto duration = getDuration();
    auto bytes_usage = getBytesUsage();
    // 流量统计事件广播  [AUTO-TRANSLATED:6b0b1234]
    // Traffic statistics event broadcast
    GET_CONFIG(uint32_t, iFlowThreshold, General::kFlowThreshold);

    if (getSession()) {
        WarnL << "RTC推流器(" << _media_info.shortUrl() << ")结束推流,耗时(s):" << duration;
        if (bytes_usage >= iFlowThreshold * 1024) {
            NOTICE_EMIT(BroadcastFlowReportArgs, Broadcast::kBroadcastFlowReport, _media_info, bytes_usage, duration, false, *getSession());
        }
    }

    RtspMediaSource::Ptr push_src;
    std::shared_ptr<void> push_src_ownership;
    decltype(_push_src_sim) sim_sources;
    decltype(_push_src_sim_ownership) sim_ownerships;
    decltype(_push_src_sim_pending) sim_pending;
    {
        std::lock_guard<std::recursive_mutex> lock(_mtx);
        _shutdown = true;
        detachSimulcastSourcesLocked(sim_sources, sim_ownerships, sim_pending);
        if (_push_src && _continue_push_ms) {
            // 取消所有权  [AUTO-TRANSLATED:4895d8fa]
            // Cancel ownership
            push_src_ownership = std::move(_push_src_ownership);
            // 延时10秒注销流  [AUTO-TRANSLATED:e1bb11f9]
            // Delay 10 seconds to log out the stream
            push_src = std::move(_push_src);
        }
    }
    sim_pending.clear();
    sim_ownerships.clear();
    sim_sources.clear();
    push_src_ownership.reset();
    if (push_src) {
        getPoller()->doDelayTask(_continue_push_ms, [push_src]() { return 0; });
    }
    WebRtcTransportImp::onDestory();
}

void WebRtcPusher::onRtcConfigure(RtcConfigure &configure) const {
    WebRtcTransportImp::onRtcConfigure(configure);
    // 这只是推流  [AUTO-TRANSLATED:f877bf98]
    // This is just pushing the stream
    configure.audio.direction = configure.video.direction = RtpDirection::recvonly;
}

float WebRtcPusher::getLossRate(MediaSource &sender,TrackType type) {
    return WebRtcTransportImp::getLossRate(type);
}

void WebRtcPusher::OnDtlsTransportClosed(const RTC::DtlsTransport *dtlsTransport) {
    // 主动关闭推流，那么不等待重推  [AUTO-TRANSLATED:1ff514d7]
    // Actively close the stream, then do not wait for re-pushing
    auto self_guard = shared_from_this();
    RtspMediaSource::Ptr push_src;
    decltype(_push_src_sim) sim_sources;
    decltype(_push_src_sim_ownership) sim_ownerships;
    decltype(_push_src_sim_pending) sim_pending;
    {
        std::lock_guard<std::recursive_mutex> lock(_mtx);
        _shutdown = true;
        push_src = std::move(_push_src);
        detachSimulcastSourcesLocked(sim_sources, sim_ownerships, sim_pending);
    }
    sim_pending.clear();
    sim_ownerships.clear();
    sim_sources.clear();
    push_src.reset();
    WebRtcTransportImp::OnDtlsTransportClosed(dtlsTransport);
}

void WebRtcPusher::onRtcpBye() {
     WebRtcTransportImp::onRtcpBye();
}

void WebRtcPusher::onShutdown(const SockException &ex) {
    auto self_guard = shared_from_this();
    bool do_notify = false;
    RtspMediaSource::Ptr push_src;
    decltype(_push_src_sim) sim_sources;
    decltype(_push_src_sim_ownership) sim_ownerships;
    decltype(_push_src_sim_pending) sim_pending;
    {
        std::lock_guard<std::recursive_mutex> lock(_mtx);
        _shutdown = true;
        if (!_shutdown_notified) {
            _shutdown_notified = true;
            do_notify = true;
        }
        push_src = std::move(_push_src);
        detachSimulcastSourcesLocked(sim_sources, sim_ownerships, sim_pending);
    }
    sim_pending.clear();
    sim_ownerships.clear();
    sim_sources.clear();
    push_src.reset();
    if (do_notify) {
        WebRtcTransportImp::onShutdown(ex);
    }
}

////////////////////////////////////////////////////////////////////////////////////////

WebRtcPlayerClient::Ptr WebRtcPlayerClient::create(const EventPoller::Ptr &poller, WebRtcTransport::Role role,
                                                   WebRtcTransport::SignalingProtocols signaling_protocols) {
    WebRtcPlayerClient::Ptr pusher(new WebRtcPlayerClient(poller), [](WebRtcPlayerClient *ptr) {
        ptr->onDestory();
        delete ptr;
    });

    pusher->setRole(role);
    pusher->setSignalingProtocols(signaling_protocols);
    pusher->onCreate();
    return pusher;
}

WebRtcPlayerClient::WebRtcPlayerClient(const EventPoller::Ptr &poller)
    : WebRtcTransportImp(poller) {
    _demuxer = std::make_shared<RtspDemuxer>();
}

void WebRtcPlayerClient::onRecvRtp(MediaTrack &track, const string &rid, RtpPacket::Ptr rtp) {
    auto key_pos = _demuxer->inputRtp(rtp);
    if (_push_src) {
        _push_src->onWrite(rtp, key_pos);
    }
}

void WebRtcPlayerClient::onStartWebRTC() {
    WebRtcTransportImp::onStartWebRTC();
    CHECK(!_answer_sdp->supportSimulcast());
    auto sdp = _answer_sdp->toRtspSdp();
    if (canRecvRtp()) {
        if (_push_src) {
            _push_src->setSdp(sdp);
        }
        _demuxer->loadSdp(sdp);
    }
}

void WebRtcPlayerClient::onRtcConfigure(RtcConfigure &configure) const {
    WebRtcTransportImp::onRtcConfigure(configure);
    // 这只是推流  [AUTO-TRANSLATED:f877bf98]
    // This is just pushing the stream
    configure.audio.direction = configure.video.direction = RtpDirection::recvonly;
}

vector<Track::Ptr> WebRtcPlayerClient::getTracks(bool ready) const {
    return _demuxer->getTracks(ready);
}

void WebRtcPlayerClient::setMediaSource(RtspMediaSource::Ptr src) {
    _push_src = std::move(src);
    if (_push_src && canRecvRtp()) {
        _push_src->setSdp(_answer_sdp->toRtspSdp());
    }
}

}// namespace mediakit
