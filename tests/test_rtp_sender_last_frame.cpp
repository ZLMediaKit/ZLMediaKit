/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

// rtp发送停止时最后一帧回归用例
// 覆盖:
// 1. 停止发送、源流正常结束(rtmp deleteStream、rtsp TEARDOWN)时，缓存的最后一帧应发送出去，且停止发送不触发发送中断事件。
// 2. 其他情况默认丢弃最后一帧，否则可能插入到以相同ssrc重新发送的流中间：源流被关闭、销毁，推流异常断线或被踢，直接重新发送，
//    源流的归属线程变更后停止发送。
// 3. 限制源流接收时，停止发送后必须恢复已被暂停的源流；但不能恢复被其他对象暂停的源流。
// 4. 语音对讲借用收流的socket：只能在其所属线程访问，不能占用其回调，也不支持限制源流接收；停止发送、收流断开与重连均正常。
// Regression test for the last frame when the rtp sending stops:
// 1. The last frame in the cache should be sent when the sending is stopped or the source ends normally (rtmp deleteStream, rtsp TEARDOWN), and
//    stopping does not trigger the event of the interrupted sending.
// 2. It is discarded by default otherwise, because it may be inserted into the stream restarted with the same ssrc: the source is closed or destroyed,
//    the publisher is disconnected abnormally or kicked, the sending is restarted without being stopped, and it is stopped after the owning
//    thread of the source has changed.
// 3. If the receiving of the source is limited, the source paused by the sender must be resumed after the sending stops; but it must not be
//    resumed if it is paused by others.
// 4. The voice talk borrows the receiving socket: it can only be accessed in its own thread, its callbacks must not be occupied, and limiting the
//    receiving of the source is not supported. Stopping, disconnecting and reconnecting the receiving all work.

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <functional>
#include <future>
#include <iostream>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "Common/MultiMediaSourceMuxer.h"
#include "Common/config.h"
#include "Extension/Factory.h"
#include "Network/Session.h"
#include "Network/Socket.h"
#include "Network/TcpServer.h"
#include "Rtmp/RtmpMediaSourceImp.h"
#include "Rtmp/RtmpPlayerImp.h"
#include "Rtmp/RtmpPusher.h"
#include "Rtmp/RtmpSession.h"
#include "Rtp/RtpProcess.h"
#include "Rtp/RtpSender.h"
#include "Rtp/RtpServer.h"
#include "Rtsp/RtspMediaSourceImp.h"
#include "Rtsp/RtspPlayerImp.h"
#include "Rtsp/RtspPusher.h"
#include "Rtsp/RtspSession.h"
#include "Util/NoticeCenter.h"
#include "Util/TimeTicker.h"
#include "Util/logger.h"
#include "ext-codec/H264.h"

using namespace std;
using namespace toolkit;
using namespace mediakit;

#if defined(ENABLE_RTPPROXY)
namespace {

using SendRtpArgs = MediaSourceEvent::SendRtpArgs;

static constexpr int kFrameCount = 10;

template <typename Func>
void waitFor(const Func &func, const string &message) {
    for (int i = 0; i < 1000; ++i) {
        if (func()) {
            return;
        }
        this_thread::sleep_for(chrono::milliseconds(10));
    }
    throw runtime_error("timeout: " + message);
}

// 记录日志的内容与所在线程
// Records the content and the thread of the logs
class LogRecorder : public LogChannel {
public:
    LogRecorder() : LogChannel("LogRecorder", LWarn) {}

    void write(const Logger &, const LogContextPtr &ctx) override {
        if (ctx->_level < LWarn) {
            return;
        }
        lock_guard<mutex> lck(_mtx);
        _logs.emplace_back(ctx->str(), ctx->_thread_name);
    }

    // 返回包含该内容的日志所在的线程
    // Return the threads of the logs containing the content
    vector<string> find(const string &content) {
        lock_guard<mutex> lck(_mtx);
        vector<string> ret;
        for (auto &log : _logs) {
            if (log.first.find(content) != string::npos) {
                ret.emplace_back(log.second);
            }
        }
        return ret;
    }

    void clear() {
        lock_guard<mutex> lck(_mtx);
        _logs.clear();
    }

private:
    mutex _mtx;
    vector<pair<string, string>> _logs;
};

std::shared_ptr<LogRecorder> s_logs = std::make_shared<LogRecorder>();

// 统计发送中断事件
// Counts the events of the interrupted sending
class StoppedCounter {
public:
    StoppedCounter() {
        NoticeCenter::Instance().addListener(this, Broadcast::kBroadcastSendRtpStopped, [this](BroadcastSendRtpStoppedArgs) { ++_count; });
    }
    ~StoppedCounter() { NoticeCenter::Instance().delListener(this); }

    int count() const { return _count; }
    void reset() { _count = 0; }

private:
    atomic<int> _count { 0 };
};

// 每帧内容为帧序号
// Each frame is filled with its index
void inputFrames(MediaSinkInterface &sink, const Track::Ptr &track, int begin, int end, size_t size = 3000) {
    for (int i = begin; i < end; ++i) {
        // 仅首帧为关键帧
        // Only the first frame is a key frame
        string data(i ? "\x00\x00\x00\x01\x41" : "\x00\x00\x00\x01\x65", 5);
        data.append(size, (char)(0x80 + i % 100));
        auto frame = Factory::getFrameFromPtr(CodecH264, data.data(), data.size(), i * 40, i * 40);
        frame->setIndex(track->getIndex());
        sink.inputFrame(frame);
    }
}

// 只有视频的直播源
// A live source with only video
class LiveSource : public MediaSourceEvent, public std::enable_shared_from_this<LiveSource> {
public:
    LiveSource(const string &stream = "test") {
        ProtocolOption option;
        option.enable_hls = option.enable_hls_fmp4 = option.enable_mp4 = option.enable_ts = option.enable_fmp4 = false;
        option.enable_rtsp = option.enable_rtmp = true;
        option.add_mute_audio = false;
        // 不修改时间戳
        // Do not modify the timestamps
        option.modify_stamp = 0;
        _muxer = std::make_shared<MultiMediaSourceMuxer>(MediaTuple { DEFAULT_VHOST, "live", stream, "" }, 0.0f, option);
        _poller = _muxer->getOwnerPoller(MediaSource::NullMediaSource());
    }

    void start() {
        static const string sps("\x67\x42\xC0\x1F\xDA\x01\x40\x16\xE8\x40\x00\x00\x03\x00\x40\x00\x00\x0F\x23\xC6\x0C\xA8", 22);
        static const string pps("\x68\xCE\x3C\x80", 4);
        _track = std::make_shared<H264Track>(sps, pps, 0, 0);
        _poller->sync([&]() {
            _muxer->setMediaListener(shared_from_this());
            _muxer->addTrack(_track);
            _muxer->addTrackCompleted();
        });
    }

    ~LiveSource() override {
        _poller->sync([&]() { _muxer = nullptr; });
    }

    void input(int count, size_t size = 3000) {
        _poller->sync([&]() { inputFrames(*_muxer, _track, _index, _index + count, size); });
        _index += count;
        // 帧是异步分发给发送者的，等待其完成
        // The frames are dispatched to the senders asynchronously, wait for it
        _poller->sync([]() {});
    }

    void startSend(const SendRtpArgs &args) {
        auto result = std::make_shared<promise<SockException>>();
        auto poller = _poller;
        _poller->async([&]() {
            _muxer->startSendRtp(args, [result, poller](uint16_t, const SockException &ex) {
                result->set_value(poller->isCurrentThread() ? ex : SockException(Err_other, "the callback is not in the thread of the sender"));
            });
        });
        auto future = result->get_future();
        if (future.wait_for(chrono::seconds(10)) != future_status::ready) {
            throw runtime_error("timeout: start sending");
        }
        auto ex = future.get();
        if (ex) {
            throw runtime_error(string("start sending failed: ") + ex.what());
        }
        // 回调之后才开始发送
        // The sending starts after the callback
        _poller->sync([]() {});
    }

    bool stopSend(const string &ssrc) {
        bool ret = false;
        _poller->sync([&]() {
            _stopping = true;
            ret = _muxer->stopSendRtp(ssrc);
            _stopping = false;
        });
        return ret;
    }

    // 源流正常结束：输入最后一帧后立即销毁
    // The source ends normally: it is destroyed right after the last frame is input
    void finish() {
        _poller->sync([&]() {
            inputFrames(*_muxer, _track, _index, _index + 1);
            ++_index;
            _muxer->flush();
            _muxer = nullptr;
        });
    }

    size_t senderCount() {
        size_t ret = 0;
        _poller->sync([&]() { _muxer->forEachRtpSender([&](const string &, const RtpSender &) { ++ret; }); });
        return ret;
    }

    void closeSource() {
        _poller->sync([&]() { _muxer->close(MediaSource::NullMediaSource()); });
    }

    const EventPoller::Ptr &poller() const { return _poller; }
    const MultiMediaSourceMuxer::Ptr &muxer() const { return _muxer; }
    const Track::Ptr &track() const { return _track; }
    // 变更归属线程，例如推流断开后在其他线程重连
    // Change the owning thread, for example the pusher reconnects in another thread
    void setPoller(const EventPoller::Ptr &poller) { _poller = poller; }

    // 最后一帧(或其之前若干帧)的内容
    // The content of the last frame (or some frames before it)
    int lastIndex(int before = 0) const { return 0x80 + (_index - 1 - before) % 100; }
    int pauseCount() const { return _pause_count; }
    bool paused() const { return _paused; }
    // 最近一次暂停或恢复是否在归属线程执行
    // Whether the source was paused or resumed in its owning thread the last time
    bool inOwnerThread() const { return _in_owner_thread; }
    // 是否曾在停止发送的过程中被暂停或恢复
    // Whether the source was ever paused or resumed while the sending was being stopped
    bool reentered() const { return _reentered; }
    // 下一次被暂停时执行一次
    // Executed once when it is paused the next time
    void setOnPause(function<void()> cb) { _on_pause = std::move(cb); }
    // 每次被恢复时执行
    // Executed each time it is resumed
    void setOnResume(function<void()> cb) { _on_resume = std::move(cb); }
    // 被其他对象暂停或恢复，例如播放器
    // Paused or resumed by others, for example a player
    void setPaused(bool paused) { _paused = paused; }

private:
    EventPoller::Ptr getOwnerPoller(MediaSource &) override {
        return _poller;
    }
    bool pause(MediaSource &, bool pause) override {
        if (pause) {
            ++_pause_count;
            if (_on_pause) {
                auto cb = std::move(_on_pause);
                _on_pause = nullptr;
                cb();
            }
        } else if (_on_resume) {
            _on_resume();
        }
        _in_owner_thread = _poller->isCurrentThread();
        if (_in_owner_thread && _stopping) {
            _reentered = true;
        }
        _paused = pause;
        return true;
    }

private:
    int _index = 0;
    atomic<int> _pause_count { 0 };
    atomic<bool> _paused { false };
    atomic<bool> _in_owner_thread { false };
    atomic<bool> _reentered { false };
    // 只在归属线程访问
    // Only accessed in the owning thread
    bool _stopping = false;
    function<void()> _on_pause;
    function<void()> _on_resume;
    Track::Ptr _track;
    EventPoller::Ptr _poller;
    MultiMediaSourceMuxer::Ptr _muxer;
};

// 记录每次收到数据的来源端口与最后一个字节(帧序号)，每次发送的来源端口不同
// Records the source port and the last byte (the index of the frame) of the data received each time, each sending has a different source port
class Receiver {
public:
    Receiver(const EventPoller::Ptr &poller, SendRtpArgs::ConType con_type = SendRtpArgs::kUdpActive) {
        _poller = poller;
        _sock = Socket::createSocket(poller);
        if (con_type == SendRtpArgs::kUdpActive) {
            // 不重用端口，否则系统可能分配其他进程正在使用的端口
            // Do not reuse the port, otherwise the system may assign one that is being used by another process
            if (!_sock->bindUdpSock(0, "127.0.0.1", false)) {
                throw runtime_error("bind udp port failed");
            }
            setOnRead(_sock);
            return;
        }
        _sock->setOnAccept([this](Socket::Ptr &sock, shared_ptr<void> &) {
            _peer = sock;
            setOnRead(sock);
        });
        if (!_sock->listen(0, "127.0.0.1")) {
            throw runtime_error("listen tcp port failed");
        }
    }

    ~Receiver() {
        _poller->sync([this]() {
            _sock = nullptr;
            _peer = nullptr;
        });
    }

    uint16_t port() { return _sock->get_local_port(); }

    // 最后收到的数据是否属于该帧
    // Whether the last data received belongs to this frame
    bool received(int index) {
        lock_guard<mutex> lck(_mtx);
        return !_packets.empty() && _packets.back().second == index;
    }

    // 来源端口变化的次数
    // The number of times that the source port changes
    int changedCount() {
        lock_guard<mutex> lck(_mtx);
        int ret = 0;
        for (size_t i = 1; i < _packets.size(); ++i) {
            ret += _packets[i].first != _packets[i - 1].first;
        }
        return ret;
    }

    // 首次发送(来源端口与第一个包相同)是否包含该帧
    // Whether the first sending (the same source port as the first packet) contains this frame
    bool firstContains(int index) {
        lock_guard<mutex> lck(_mtx);
        for (auto &packet : _packets) {
            if (packet.first == _packets.front().first && packet.second == index) {
                return true;
            }
        }
        return false;
    }

private:
    void setOnRead(const Socket::Ptr &sock) {
        sock->setOnRead([this](Buffer::Ptr &buf, struct sockaddr *addr, int) {
            lock_guard<mutex> lck(_mtx);
            _packets.emplace_back(SockUtil::inet_port(addr), (uint8_t)buf->data()[buf->size() - 1]);
        });
    }

private:
    EventPoller::Ptr _poller;
    Socket::Ptr _sock;
    Socket::Ptr _peer;
    mutex _mtx;
    vector<pair<uint16_t, int>> _packets;
};

SendRtpArgs makeArgs(uint16_t port, SendRtpArgs::DataType data_type = SendRtpArgs::kRtpPS, SendRtpArgs::ConType con_type = SendRtpArgs::kUdpActive) {
    SendRtpArgs args;
    args.data_type = data_type;
    args.con_type = con_type;
    args.ssrc = "1";
    args.dst_url = "127.0.0.1";
    args.dst_port = port;
    return args;
}

EventPoller::Ptr getOtherPoller(const EventPoller::Ptr &poller) {
    EventPoller::Ptr ret;
    EventPollerPool::Instance().for_each([&](const TaskExecutor::Ptr &executor) {
        if (executor != poller) {
            ret = static_pointer_cast<EventPoller>(executor);
        }
    });
    return ret;
}

// 停止发送与源流正常结束时，最后一帧应发送出去
// The last frame should be sent when the sending is stopped or the source ends normally
void testLastFrame(SendRtpArgs::DataType data_type, SendRtpArgs::ConType con_type) {
    auto name = "data_type=" + to_string((int)data_type) + ", con_type=" + to_string((int)con_type);
    auto source = std::make_shared<LiveSource>();
    source->start();
    StoppedCounter stopped;
    {
        Receiver receiver(source->poller(), con_type);
        auto args = makeArgs(receiver.port(), data_type, con_type);
        source->startSend(args);
        source->input(kFrameCount);
        if (!source->stopSend(args.ssrc)) {
            throw runtime_error("the sending is not stopped, " + name);
        }
        waitFor([&]() { return receiver.received(source->lastIndex()); }, "the last frame is not received when the sending stops, " + name);
        if (source->stopSend(args.ssrc) || source->stopSend("")) {
            throw runtime_error("the sending is stopped twice, " + name);
        }
    }
    Receiver receiver(source->poller(), con_type);
    source->startSend(makeArgs(receiver.port(), data_type, con_type));
    source->input(kFrameCount);
    source->finish();
    waitFor([&]() { return receiver.received(source->lastIndex()); }, "the last frame is not received when the source ends, " + name);
    if (stopped.count()) {
        throw runtime_error("the sending is reported as interrupted, " + name);
    }
}

// 停止发送时rtcp早已超时，最后一帧仍应发送，且不触发发送中断事件
// The rtcp has already timed out when the sending stops, the last frame should still be sent, and the event of the interrupted sending is not triggered
void testRtcpTimeout() {
    auto source = std::make_shared<LiveSource>();
    source->start();
    source->input(kFrameCount);
    Receiver receiver(source->poller());
    auto args = makeArgs(receiver.port());
    args.udp_rtcp_timeout = true;
    args.rtcp_timeout_ms = 1000;
    StoppedCounter stopped;
    source->startSend(args);
    this_thread::sleep_for(chrono::milliseconds(args.rtcp_timeout_ms + 100));
    source->stopSend(args.ssrc);
    waitFor([&]() { return receiver.received(source->lastIndex()); }, "the last frame is not received after the rtcp timeout");
    source->poller()->sync([]() {});
    source->poller()->sync([]() {});
    if (stopped.count()) {
        throw runtime_error("the sending is reported as interrupted when it is stopped after the rtcp timeout");
    }
}

// 输出最后一帧时抛异常
// An exception is thrown when the last frame is output
class ThrowingEncoder : public RtpCodec {
public:
    bool inputFrame(const Frame::Ptr &) override { return true; }
    void flush() override { throw runtime_error("the last frame can not be packed"); }
};

// 最后一帧无法打包时，仍应停止发送
// The sending should still be stopped if the last frame can not be packed
void testFlushException() {
    auto source = std::make_shared<LiveSource>();
    source->start();
    // 替换打包器，因此本用例须最后执行
    // The encoder is replaced, so this case must be the last one
    static CodecPlugin plugin = CodecPlugin();
    plugin.getCodec = []() { return CodecH264; };
    plugin.getRtpEncoderByCodecId = [](uint8_t) -> RtpCodec::Ptr { return std::make_shared<ThrowingEncoder>(); };
    Factory::registerPlugin(plugin);
    Receiver receiver(source->poller());
    auto args = makeArgs(receiver.port(), SendRtpArgs::kRtpES);
    source->startSend(args);
    if (!source->stopSend(args.ssrc) || source->senderCount()) {
        throw runtime_error("the sending is not stopped if the last frame can not be packed");
    }
}

enum class RestartMode {
    // 不停止直接重新发送
    // Restart without stopping
    kReplace,
    // 以相同ssrc发送另一个源流之后，旧的源流才被关闭或销毁，例如先回复再关闭、推流异常断线后延时注销
    // The old source is closed or destroyed after another one is sent with the same ssrc, for example it is closed after the response, or it is
    // unregistered later after the publisher is disconnected abnormally
    kClose,
    kDestroy,
    // 归属线程变更后，停止特定的、停止全部，或源流正常结束，再重新发送
    // After the owning thread has changed, stop the specific one, stop all, or the source ends normally, and then restart
    kStopSpecific,
    kStopAll,
    kFinish,
};

void testRestart(SendRtpArgs::DataType data_type, RestartMode mode) {
    auto name = "restart mode=" + to_string((int)mode) + ", data_type=" + to_string((int)data_type);
    auto source = std::make_shared<LiveSource>();
    source->start();
    auto old_poller = source->poller();
    // 旧线程可能会被阻塞，因此新的归属线程与接收都使用另一个线程
    // The old thread may be blocked, so another one is used for the new owning thread and the receiver
    auto new_poller = getOtherPoller(old_poller);
    Receiver receiver(new_poller);
    auto args = makeArgs(receiver.port(), data_type);
    source->startSend(args);
    source->input(kFrameCount);

    auto restart = [&]() {
        source->startSend(args);
        source->input(kFrameCount * 2);
        // 最后一帧仍在缓存中
        // The last frame is still in the cache
        waitFor([&]() { return receiver.received(source->lastIndex(1)); }, "the new stream is not received, " + name);
    };
    switch (mode) {
        case RestartMode::kReplace: restart(); break;
        case RestartMode::kClose:
        case RestartMode::kDestroy: {
            auto old_source = source;
            source = std::make_shared<LiveSource>("test2");
            source->start();
            restart();
            if (mode == RestartMode::kClose) {
                old_source->closeSource();
            }
            break;
        }
        default: {
            // 旧线程在新的流开始之后才能释放旧的发送者
            // The old thread can only release the old sender after the new stream has started
            promise<void> unblock;
            auto unblocked = unblock.get_future().share();
            old_poller->async([unblocked]() { unblocked.wait(); }, false);
            std::shared_ptr<void> unblocker(nullptr, [&](void *) { unblock.set_value(); });
            source->setPoller(new_poller);
            if (mode == RestartMode::kFinish) {
                source->finish();
                source = std::make_shared<LiveSource>("test2");
                source->setPoller(new_poller);
                source->start();
            } else {
                source->stopSend(mode == RestartMode::kStopAll ? "" : args.ssrc);
            }
            restart();
            break;
        }
    }
    old_poller->sync([]() {});
    old_poller->sync([]() {});
    source->input(kFrameCount);
    source->stopSend(args.ssrc);
    waitFor([&]() { return receiver.received(source->lastIndex()); }, "the last frame is not received, " + name);
    if (receiver.changedCount() != 1) {
        throw runtime_error("the old stream is mixed with the new one, " + name);
    }
}

// 增加发送deleteStream的功能
// Adds the ability to send deleteStream
template <typename Base>
class RtmpClient : public Base {
public:
    template <typename... Args>
    RtmpClient(Args &&...args) : Base(std::forward<Args>(args)...) {}

    void deleteStream() {
        AMFEncoder enc;
        enc << "deleteStream" << 0 << nullptr << 1;
        this->sendRequest(MSG_CMD, enc.data());
    }
};

enum class PushEnd {
    // 正常结束，应发送最后一帧
    // It ends normally, the last frame should be sent
    kNormal,
    // 被踢、异常断线后延时注销，不能发送最后一帧
    // It is kicked, or unregistered later after being disconnected abnormally, the last frame must not be sent
    kKicked,
    kDisconnected,
};

template <typename SessionType>
TcpServer::Ptr startServer() {
    auto server = std::make_shared<TcpServer>();
    server->start<SessionType>(0, "127.0.0.1");
    return server;
}

vector<Session::Ptr> getSessions() {
    vector<Session::Ptr> ret;
    SessionMap::Instance().for_each_session([&](const string &, const Session::Ptr &session) { ret.emplace_back(session); });
    return ret;
}

void testPush(bool rtsp, PushEnd end) {
    auto name = string(rtsp ? "rtsp" : "rtmp") + ", push end=" + to_string((int)end);
    auto source = std::make_shared<LiveSource>("origin");
    source->start();
    source->input(kFrameCount);

    auto server = rtsp ? startServer<RtspSession>() : startServer<RtmpSession>();
    auto url = "://127.0.0.1:" + to_string(server->getPort()) + "/live/push";
    auto poller = EventPollerPool::Instance().getPoller();
    auto origin = MediaSource::find(rtsp ? RTSP_SCHEMA : RTMP_SCHEMA, DEFAULT_VHOST, "live", string("origin"));
    std::shared_ptr<RtmpClient<RtmpPusherImp>> rtmp_pusher;
    std::shared_ptr<RtspPusherImp> rtsp_pusher;
    poller->sync([&]() {
        if (rtsp) {
            rtsp_pusher = std::make_shared<RtspPusherImp>(poller, dynamic_pointer_cast<RtspMediaSource>(origin));
            rtsp_pusher->publish("rtsp" + url);
        } else {
            rtmp_pusher = std::make_shared<RtmpClient<RtmpPusherImp>>(poller, dynamic_pointer_cast<RtmpMediaSource>(origin));
            rtmp_pusher->publish("rtmp" + url);
        }
    });
    origin = nullptr;
    std::shared_ptr<void> closer(nullptr, [&](void *) {
        poller->sync([&]() {
            rtmp_pusher = nullptr;
            rtsp_pusher = nullptr;
        });
    });

    MediaSource::Ptr src;
    waitFor([&]() { return (src = MediaSource::find(DEFAULT_VHOST, "live", "push")) != nullptr; }, "the stream is not online, " + name);
    auto push_poller = src->getOwnerPoller();
    Receiver receiver(poller);
    auto args = makeArgs(receiver.port());
    push_poller->sync([&]() { src->getMuxer()->startSendRtp(args, [](uint16_t, const SockException &) {}); });
    src = nullptr;
    source->input(kFrameCount);
    // 源流缓存了最后的帧(rtmp为1帧，rtsp为2帧)，因此推流的最后一帧是在它们之前的，它仍在发送者的缓存中
    // The last frames are cached by the source (1 for rtmp and 2 for rtsp), so the last one that is published is before them, and it is still in the
    // cache of the sender
    auto last_index = source->lastIndex(rtsp ? 2 : 1);
    waitFor([&]() { return receiver.received(last_index - 1); }, "the stream is not received, " + name);

    if (end == PushEnd::kKicked) {
        for (auto &session : getSessions()) {
            session->safeShutdown();
        }
    } else {
        poller->sync([&]() {
            if (end == PushEnd::kDisconnected) {
                // 销毁后才会断开；rtsp须先停止，否则销毁时会发送TEARDOWN
                // It is only disconnected when it is destroyed; rtsp must be stopped first, otherwise TEARDOWN is sent when it is destroyed
                SockException ex(Err_other, "disconnected by the test");
                rtsp ? rtsp_pusher->shutdown(ex) : rtmp_pusher->shutdown(ex);
                rtsp_pusher = nullptr;
                rtmp_pusher = nullptr;
            } else if (rtsp) {
                // 发送TEARDOWN
                // TEARDOWN is sent
                rtsp_pusher->teardown();
            } else {
                rtmp_pusher->deleteStream();
            }
        });
    }
    if (end == PushEnd::kNormal) {
        waitFor([&]() { return receiver.received(last_index); }, "the last frame is not received, " + name);
    }
    waitFor([&]() { return !MediaSource::find(DEFAULT_VHOST, "live", "push"); }, "the stream is not offline, " + name);
    if (end == PushEnd::kNormal) {
        return;
    }
    push_poller->sync([]() {});
    push_poller->sync([]() {});
    // 收到之后发送的流时，之前发送的均已收到
    // Everything sent before has been received when the stream sent later is received
    source->startSend(args);
    source->input(kFrameCount);
    waitFor([&]() { return receiver.received(source->lastIndex(1)) && receiver.changedCount(); }, "the new stream is not received, " + name);
    if (receiver.firstContains(last_index)) {
        throw runtime_error("the last frame is sent, " + name);
    }
}

// 播放器(没有推流)结束，以及track未就绪时结束
// A player ends (nothing is published), and a source ends before its tracks are ready
void testEndWithoutSending() {
    auto source = std::make_shared<LiveSource>("origin");
    source->start();
    source->input(kFrameCount);
    auto poller = EventPollerPool::Instance().getPoller();
    auto started = [&](const PlayerBase::Ptr &player) {
        bool ret = false;
        poller->sync([&]() { ret = !player->getTracks().empty(); });
        return ret;
    };
    {
        auto server = startServer<RtmpSession>();
        auto player = std::make_shared<RtmpClient<RtmpPlayerImp>>(poller);
        poller->sync([&]() { player->play("rtmp://127.0.0.1:" + to_string(server->getPort()) + "/live/origin"); });
        waitFor([&]() { return started(player); }, "the rtmp playing is not started");
        poller->sync([&]() { player->deleteStream(); });
        waitFor([&]() { return getSessions().empty(); }, "the rtmp player is not closed");
        poller->sync([&]() { player = nullptr; });
    }
    {
        auto server = startServer<RtspSession>();
        auto player = std::make_shared<RtspPlayerImp>(poller);
        poller->sync([&]() { player->play("rtsp://127.0.0.1:" + to_string(server->getPort()) + "/live/origin"); });
        waitFor([&]() { return started(player); }, "the rtsp playing is not started");
        poller->sync([&]() { player->teardown(); });
        waitFor([&]() { return getSessions().empty(); }, "the rtsp player is not closed");
        poller->sync([&]() { player = nullptr; });
    }
    bool ok = false;
    poller->sync([&]() {
        MediaTuple tuple { DEFAULT_VHOST, "live", "push", "" };
        auto rtmp = std::make_shared<RtmpMediaSourceImp>(tuple);
        rtmp->setProtocolOption(ProtocolOption());
        rtmp->getMuxer()->flush();
        auto rtsp = std::make_shared<RtspMediaSourceImp>(tuple);
        rtsp->setProtocolOption(ProtocolOption());
        rtsp->getMuxer()->flush();
        ok = true;
    });
    if (!ok) {
        throw runtime_error("the source can not end before its tracks are ready");
    }
}

enum class PauseMode {
    // 源流被暂停后：停止发送、以相同ssrc重新发送、对端断开、归属线程变更后停止发送、销毁源流
    // After the source is paused: stop the sending, restart it with the same ssrc, the peer disconnects, stop it after the owning thread has changed, or
    // destroy the source
    kStop,
    kReplace,
    kPeerClosed,
    kOwnerChanged,
    kSourceDestroyed,
    // 对端恢复接收后，源流被其他对象暂停，再停止发送
    // After the peer receives again, the source is paused by others, and then the sending is stopped
    kPausedByOthers,
};

void testPause(PauseMode mode) {
    auto name = "pause mode=" + to_string((int)mode);
    // 对端不接收，使发送缓存一直是满的
    // The peer does not receive, so that the sending buffer is always full
    auto fd = SockUtil::listen(0, "127.0.0.1");
    if (fd == -1) {
        throw runtime_error("listen tcp port failed");
    }
    // 减小接收缓存，否则发送缓存满后系统仍会继续接收，使源流恢复
    // Reduce the receiving buffer, otherwise the system goes on receiving after the sending buffer is full, and the source is resumed
    SockUtil::setRecvBuf(fd, 4096);
    std::shared_ptr<void> fd_closer(nullptr, [&](void *) { close(fd); });
    auto source = std::make_shared<LiveSource>();
    source->start();
    SendRtpArgs args;
    args.con_type = SendRtpArgs::kTcpActive;
    args.ssrc = "1";
    args.dst_url = "127.0.0.1";
    args.dst_port = SockUtil::get_local_port(fd);
    args.enable_origin_recv_limit = true;
    source->startSend(args);
    for (int i = 0; i < 1000 && !source->pauseCount(); ++i) {
        source->input(1, 200 * 1024);
    }
    auto count = source->pauseCount();
    if (!count || !source->paused()) {
        throw runtime_error("the source is not paused when the peer does not receive, " + name);
    }

    switch (mode) {
        case PauseMode::kStop: {
            // 恢复源流的回调里可以再次停止发送
            // The sending can be stopped again in the callback of resuming the source
            source->setOnResume([&]() { source->stopSend(args.ssrc); });
            source->stopSend(args.ssrc);
            if (source->pauseCount() != count) {
                throw runtime_error("the source is paused when the sending stops, " + name);
            }
            break;
        }
        case PauseMode::kReplace: {
            args.con_type = SendRtpArgs::kUdpActive;
            source->startSend(args);
            break;
        }
        case PauseMode::kPeerClosed: {
            fd_closer = nullptr;
            break;
        }
        case PauseMode::kOwnerChanged: {
            // 旧线程正在暂停源流时，在新的归属线程停止发送
            // Stop the sending in the new owning thread while the old thread is pausing the source
            auto old_poller = source->poller();
            promise<void> pausing, unblock;
            auto unblocked = unblock.get_future().share();
            source->setOnPause([&pausing, unblocked]() {
                pausing.set_value();
                unblocked.wait();
            });
            source->setPoller(getOtherPoller(old_poller));
            source->input(1);
            if (pausing.get_future().wait_for(chrono::seconds(10)) != future_status::ready) {
                throw runtime_error("the source should be paused again by the old thread, " + name);
            }
            source->stopSend(args.ssrc);
            unblock.set_value();
            old_poller->sync([]() {});
            break;
        }
        case PauseMode::kSourceDestroyed: {
            // 源流销毁后，发送者才收到最后一帧，此时发送缓存仍是满的
            // The sender receives the last frame after the source is destroyed, and the sending buffer is still full then
            auto poller = source->poller();
            source->finish();
            source = nullptr;
            poller->sync([]() {});
            return;
        }
        case PauseMode::kPausedByOthers: {
            auto peer = accept(fd, nullptr, nullptr);
            SockUtil::setNoBlocked(peer);
            std::shared_ptr<void> peer_closer(nullptr, [&](void *) { close(peer); });
            vector<char> buf(64 * 1024);
            Ticker ticker;
            while (source->paused()) {
                if (recv(peer, buf.data(), buf.size(), 0) <= 0) {
                    this_thread::sleep_for(chrono::milliseconds(1));
                }
                if (ticker.elapsedTime() > 10 * 1000) {
                    throw runtime_error("timeout: the source is not resumed when the peer receives again, " + name);
                }
            }
            source->setPaused(true);
            source->stopSend(args.ssrc);
            source->poller()->sync([]() {});
            if (!source->paused()) {
                throw runtime_error("the source is resumed but it is paused by others, " + name);
            }
            return;
        }
    }
    waitFor([&]() { return !source->paused(); }, "the source is not resumed after the sending stops, " + name);
    if (!source->inOwnerThread()) {
        throw runtime_error("the source is not resumed in its owning thread, " + name);
    }
    if (source->reentered()) {
        throw runtime_error("the source is resumed while the sending is being stopped, " + name);
    }
}

// 停止时发送最后一帧不能暂停源流，对端恢复接收后也不能恢复被其他对象暂停的源流
// Sending the last frame when it is stopped must not pause the source, and the source paused by others must not be resumed when the peer receives again
void testFlush() {
    auto fd = SockUtil::listen(0, "127.0.0.1");
    if (fd == -1) {
        throw runtime_error("listen tcp port failed");
    }
    SockUtil::setRecvBuf(fd, 4096);
    std::shared_ptr<void> fd_closer(nullptr, [&](void *) { close(fd); });
    auto source = std::make_shared<LiveSource>();
    source->start();
    auto args = makeArgs(SockUtil::get_local_port(fd), SendRtpArgs::kRtpPS, SendRtpArgs::kTcpActive);
    args.enable_origin_recv_limit = true;
    source->startSend(args);
    source->setPaused(true);
    // 超过系统的收发缓存，使部分数据留在socket的发送队列
    // More than the buffers of the system, so that some data stays in the sending queue of the socket
    static constexpr size_t kSize = 20 * 1024 * 1024;
    source->input(1, kSize);
    source->poller()->sync([&]() { source->muxer()->flush(); });
    source->poller()->sync([]() {});
    if (source->pauseCount()) {
        throw runtime_error("the source is paused by sending the last frame");
    }
    auto peer = accept(fd, nullptr, nullptr);
    std::shared_ptr<void> peer_closer(nullptr, [&](void *) { close(peer); });
    vector<char> buf(256 * 1024);
    for (size_t size = 0; size < kSize;) {
        auto ret = recv(peer, buf.data(), buf.size(), 0);
        if (ret <= 0) {
            throw runtime_error("the last frame is not received by a slow peer");
        }
        size += ret;
    }
    this_thread::sleep_for(chrono::milliseconds(50));
    source->poller()->sync([]() {});
    if (!source->paused()) {
        throw runtime_error("the source paused by others is resumed when the peer receives again");
    }
}

// 模拟推流设备，并通过同一连接接收对讲
// A device that publishes a stream and receives the voice talk by the same connection
class Device {
public:
    Device(const EventPoller::Ptr &poller, RtpServer::TcpMode mode) {
        _poller = poller;
        _mode = mode;
        // 录制一段ps rtp，之后重复发送
        // Record some ps rtp packets, which are sent repeatedly
        auto source = std::make_shared<LiveSource>("record");
        source->start();
        auto sock = Socket::createSocket(poller);
        if (!sock->bindUdpSock(0, "127.0.0.1", false)) {
            throw runtime_error("bind udp port failed");
        }
        atomic<size_t> count { 0 };
        sock->setOnRead([&](Buffer::Ptr &buf, struct sockaddr *, int) {
            string packet(buf->data(), buf->size());
            if (_mode != RtpServer::NONE) {
                packet.insert(0, { (char)(packet.size() >> 8), (char)packet.size() });
            }
            _packets.emplace_back(std::move(packet));
            ++count;
        });
        SendRtpArgs args;
        args.ssrc = "2";
        args.dst_url = "127.0.0.1";
        args.dst_port = sock->get_local_port();
        source->startSend(args);
        source->input(kFrameCount);
        waitFor([&]() { return count >= (kFrameCount - 1) * 3u; }, "record the packets");
        poller->sync([&]() { sock = nullptr; });
    }

    ~Device() { disconnect(); }

    void connect(RtpServer &server) {
        auto connected = std::make_shared<promise<SockException>>();
        auto future = connected->get_future();
        if (_mode == RtpServer::ACTIVE) {
            auto listener = Socket::createSocket(_poller);
            if (!listener->listen(0, "127.0.0.1")) {
                throw runtime_error("listen tcp port failed");
            }
            listener->setOnAccept([this](Socket::Ptr &sock, shared_ptr<void> &) { setSock(sock); });
            server.connectToServer("127.0.0.1", listener->get_local_port(), [connected](const SockException &ex) { connected->set_value(ex); });
            wait(future);
            waitFor([&]() { return online(); }, "accept the connection");
            _poller->sync([&]() { listener = nullptr; });
            return;
        }
        auto sock = Socket::createSocket(_poller);
        if (_mode == RtpServer::PASSIVE) {
            sock->connect("127.0.0.1", server.getPort(), [connected](const SockException &ex) { connected->set_value(ex); });
            wait(future);
        } else {
            auto addr = SockUtil::make_sockaddr("127.0.0.1", server.getPort());
            if (!sock->bindUdpSock(0, "127.0.0.1", false) || !sock->bindPeerAddr((struct sockaddr *)&addr, 0, true)) {
                throw runtime_error("bind udp port failed");
            }
        }
        _poller->sync([&]() { setSock(sock); });
    }

    void disconnect() {
        _poller->sync([this]() {
            _sock = nullptr;
            _cache.clear();
        });
    }

    bool online() {
        bool ret = false;
        _poller->sync([&]() { ret = _sock != nullptr; });
        return ret;
    }

    void send() {
        _poller->async([this]() {
            for (size_t i = 0; _sock && i < _packets.size(); ++i) {
                _sock->send(_packets[i]);
            }
        });
    }

    void enableRecv(bool enabled) {
        _poller->sync([&]() { _sock->enableRecv(enabled); });
    }

    // 最后收到的对讲包是否属于该帧
    // Whether the last packet of the voice talk belongs to this frame
    bool received(int index) const { return _last_byte == index; }

private:
    void wait(future<SockException> &future) {
        if (future.wait_for(chrono::seconds(10)) != future_status::ready) {
            throw runtime_error("timeout: connect the device");
        }
        auto ex = future.get();
        if (ex) {
            throw runtime_error(string("connect the device failed: ") + ex.what());
        }
    }

    void setSock(const Socket::Ptr &sock) {
        _sock = sock;
        _sock->setOnErr([](const SockException &) {});
        _sock->setOnRead([this](Buffer::Ptr &buf, struct sockaddr *, int) {
            if (_mode == RtpServer::NONE) {
                _last_byte = (uint8_t)buf->data()[buf->size() - 1];
                return;
            }
            _cache.append(buf->data(), buf->size());
            size_t pos = 0;
            while (_cache.size() >= pos + 2) {
                size_t len = (uint8_t)_cache[pos] << 8 | (uint8_t)_cache[pos + 1];
                if (_cache.size() < pos + 2 + len) {
                    break;
                }
                pos += 2 + len;
                _last_byte = (uint8_t)_cache[pos - 1];
            }
            _cache.erase(0, pos);
        });
    }

private:
    RtpServer::TcpMode _mode;
    EventPoller::Ptr _poller;
    Socket::Ptr _sock;
    vector<string> _packets;
    string _cache;
    atomic<int> _last_byte { -1 };
};

void testTalk(RtpServer::TcpMode mode) {
    auto name = "talk, tcp mode=" + to_string((int)mode);
    // 收流、对讲源流、设备各使用一个线程
    // The receiving, the source of the voice talk and the device use one thread each
    vector<EventPoller::Ptr> pollers;
    EventPollerPool::Instance().for_each([&](const TaskExecutor::Ptr &executor) { pollers.emplace_back(static_pointer_cast<EventPoller>(executor)); });
    auto recv_poller = pollers[0];
    auto source = std::make_shared<LiveSource>();
    source->setPoller(pollers[1]);
    source->start();

    auto server = std::make_shared<RtpServer>();
    recv_poller->sync([&]() { server->start(0, "127.0.0.1", MediaTuple { DEFAULT_VHOST, "live", "device", "" }, mode); });
    Device device(pollers[2], mode);
    StoppedCounter stopped;

    // 返回设备当前连接的收流socket
    // Return the receiving socket of the current connection of the device
    Socket::Ptr sock;
    auto connect = [&]() {
        auto old = std::move(sock);
        device.connect(*server);
        waitFor([&]() {
            device.send();
            auto src = MediaSource::find(DEFAULT_VHOST, "live", "device");
            bool online = false;
            recv_poller->sync([&]() {
                auto process = src ? src->getRtpProcess() : nullptr;
                sock = process ? process->getSock() : nullptr;
                online = sock && sock->alive() && (mode != RtpServer::PASSIVE || sock != old);
            });
            return online;
        }, "the device is not online, " + name);
    };
    connect();

    SendRtpArgs args;
    args.con_type = SendRtpArgs::kVoiceTalk;
    args.data_type = SendRtpArgs::kRtpPS;
    args.ssrc = "3";
    args.recv_stream_vhost = DEFAULT_VHOST;
    args.recv_stream_app = "live";
    args.recv_stream_id = "device";
    // 对讲不支持，应打印警告并忽略
    // Not supported by the voice talk, it should be ignored with a warning
    args.enable_origin_recv_limit = true;

    // 对讲不能占用收流socket的回调；被替换后token会释放
    // The voice talk must not occupy the callback of the receiving socket; the token is released if it is replaced
    auto token = std::make_shared<int>(0);
    weak_ptr<int> weak_token = token;
    recv_poller->sync([&]() { sock->setOnFlush([token]() { return true; }); });
    token = nullptr;

    // 收流线程繁忙时，对讲等到该线程空闲后才开始
    // If the receiving thread is busy, the voice talk only starts after it is idle
    atomic<bool> busy { true };
    recv_poller->async([&]() {
        this_thread::sleep_for(chrono::milliseconds(100));
        busy = false;
    }, false);
    s_logs->clear();
    source->startSend(args);
    if (busy) {
        throw runtime_error("the receiving socket is accessed in another thread when the sending starts, " + name);
    }
    if (weak_token.expired()) {
        throw runtime_error("the callback of the receiving socket is occupied, " + name);
    }
    waitFor([&]() { return s_logs->find("enable_origin_recv_limit").size() == 1; }, "no warning for the unsupported option, " + name);

    atomic<bool> in_sock_thread { true };
    atomic<int> send_count { 0 };
    recv_poller->sync([&]() {
        sock->setOnSendResult([&](const Buffer::Ptr &, bool) {
            ++send_count;
            if (!recv_poller->isCurrentThread()) {
                in_sock_thread = false;
            }
        });
    });
    for (int i = 0; i < kFrameCount; ++i) {
        device.send();
        source->input(1);
    }
    // 停止发送时收流线程繁忙，最后一帧仍应发送
    // The last frame should still be sent if the receiving thread is busy when the sending stops
    recv_poller->async([]() { this_thread::sleep_for(chrono::milliseconds(100)); }, false);
    source->stopSend(args.ssrc);
    waitFor([&]() { return device.received(source->lastIndex()); }, "the last frame is not received, " + name);

    // 发送者在其他线程被销毁(例如webrtc对讲被接口关闭)时，不能在该线程发送
    // Nothing is sent in the current thread if the sender is destroyed in it, for example a webrtc talk is closed by the api
    auto sender = std::make_shared<RtpSender>(source->poller());
    source->poller()->sync([&]() {
        sender->startSend(*source->muxer(), args, [](uint16_t, const SockException &) {});
        sender->addTrack(source->track());
        sender->addTrackCompleted();
        // 收流线程可能还在处理连接，此时输入的帧会被忽略
        // The receiving thread may still be handling the connection, the frames input at this time are ignored
        inputFrames(*sender, source->track(), 0, kFrameCount);
    });
    recv_poller->sync([]() {});
    source->poller()->sync([&]() { inputFrames(*sender, source->track(), kFrameCount, 2 * kFrameCount); });
    recv_poller->sync([]() {});
    waitFor([&]() { return sender.use_count() == 1; }, "the sender is still used, " + name);
    int count = send_count;
    sender = nullptr;
    source->poller()->sync([]() {});
    recv_poller->sync([]() {});
    if (send_count != count) {
        throw runtime_error("the last frame is sent when the sender is destroyed, " + name);
    }
    recv_poller->sync([&]() { sock->setOnSendResult(nullptr); });
    if (!in_sock_thread) {
        throw runtime_error("the voice talk is not sent in the thread of the receiving socket, " + name);
    }
    if (stopped.count()) {
        throw runtime_error("the sending is reported as interrupted when it is stopped, " + name);
    }
    if (mode == RtpServer::NONE) {
        // 没有限制源流接收时不打印警告；日志按顺序输出
        // No warning is printed if the receiving of the source is not limited; the logs are written in order
        auto unlimited = args;
        unlimited.ssrc = "4";
        unlimited.enable_origin_recv_limit = false;
        s_logs->clear();
        source->startSend(unlimited);
        source->startSend(args);
        waitFor([&]() { return !s_logs->find("ignored, ssrc: " + args.ssrc).empty(); }, "no warning for the unsupported option, " + name);
        if (!s_logs->find("ignored, ssrc: " + unlimited.ssrc).empty()) {
            throw runtime_error("a warning is printed without the unsupported option, " + name);
        }
        return;
    }

    // 设备不接收时，不能暂停源流，否则可能无法恢复
    // The source must not be paused if the device does not receive, because it may not be resumed
    source->startSend(args);
    device.enableRecv(false);
    auto is_busy = [&]() {
        bool ret = false;
        recv_poller->sync([&]() { ret = sock->isSocketBusy(); });
        return ret;
    };
    for (int i = 0; i < 1000 && !is_busy(); ++i) {
        source->input(1, 200 * 1024);
    }
    source->input(2);
    if (!is_busy() || source->pauseCount()) {
        throw runtime_error("the source is paused by the voice talk, " + name);
    }
    device.enableRecv(true);
    source->stopSend(args.ssrc);
    waitFor([&]() { return device.received(source->lastIndex()); }, "the last frame is not received by a slow device, " + name);

    // 同时收流、对讲，并轮流由设备断开、停止对讲、两者同时进行，然后设备重连
    // Receive the stream and send the voice talk at the same time, and in turn the device disconnects, the voice talk is stopped, or both at the same time. Then
    // the device reconnects
    for (int i = 0; i < 12; ++i) {
        stopped.reset();
        source->startSend(args);
        for (int j = 0; j < 20; ++j) {
            device.send();
            source->input(1);
        }
        switch (i % 3) {
            case 0: {
                waitFor([&]() { return device.received(source->lastIndex(1)); }, "the voice talk is not received, " + name);
                s_logs->clear();
                device.disconnect();
                waitFor([&]() {
                    bool alive = true;
                    recv_poller->sync([&]() { alive = sock->alive(); });
                    return !alive;
                }, "the receiving is not disconnected, " + name);
                source->input(kFrameCount);
                waitFor([&]() { return stopped.count() > 0; }, "the sending is not interrupted after the receiving is disconnected, " + name);
                recv_poller->sync([]() {});
                source->poller()->sync([]() {});
                source->poller()->sync([]() {});
                if (stopped.count() != 1) {
                    throw runtime_error("the interrupted sending is reported " + to_string(stopped.count()) + " times, " + name);
                }
                // 断开在发送者的线程处理
                // The disconnection is handled in the thread of the sender
                vector<string> threads;
                waitFor([&]() { return !(threads = s_logs->find("send rtp connection lost")).empty(); }, "the disconnection is not handled, " + name);
                if (threads[0] != source->poller()->getThreadName()) {
                    throw runtime_error("the disconnection is not handled in the thread of the sender, " + name);
                }
                break;
            }
            case 1: {
                source->stopSend(args.ssrc);
                waitFor([&]() { return device.received(source->lastIndex()); }, "the last frame is not received, " + name);
                device.disconnect();
                break;
            }
            default: {
                device.disconnect();
                source->stopSend(args.ssrc);
                break;
            }
        }
        connect();
    }
}

} // namespace
#endif // defined(ENABLE_RTPPROXY)

int main() {
#if defined(ENABLE_RTPPROXY)
    // 日志统一由写线程输出，避免多线程同步写日志
    // The logs are written by a single thread, so that they are not written by several threads at the same time
    Logger::Instance().add(s_logs);
    Logger::Instance().setWriter(std::make_shared<AsyncLogWriter>());
    // 避开系统为对外连接分配的随机端口
    // Avoid the random ports that the system allocates for outgoing connections
    mINI::Instance()[RtpProxy::kPortRange] = "20000-30000";
    // 变更归属线程需要两个线程，对讲需要三个，默认的个数在单核机器上只有一个
    // Two threads are needed to change the owning thread, and three for the voice talk; by default there is only one on a machine with a single core
    EventPollerPool::setPoolSize(3);
    // 推流时不输出文件，且无需等待其他track
    // No file is written when it is published, and it is not necessary to wait for other tracks
    mINI::Instance()[Protocol::kEnableHls] = 0;
    mINI::Instance()[Protocol::kEnableMP4] = 0;
    mINI::Instance()[Protocol::kAddMuteAudio] = 0;
    mINI::Instance()[General::kWaitAddTrackMS] = 100;
    // 推流异常断线后延时注销
    // It is unregistered later after the publisher is disconnected abnormally
    mINI::Instance()[Protocol::kContinuePushMS] = 200;
    try {
        for (auto data_type : { SendRtpArgs::kRtpES, SendRtpArgs::kRtpPS, SendRtpArgs::kRtpTS }) {
            for (auto con_type : { SendRtpArgs::kUdpActive, SendRtpArgs::kTcpActive }) {
                testLastFrame(data_type, con_type);
            }
            for (auto mode : { RestartMode::kReplace, RestartMode::kClose, RestartMode::kDestroy, RestartMode::kStopSpecific, RestartMode::kStopAll,
                               RestartMode::kFinish }) {
                testRestart(data_type, mode);
            }
        }
        testRtcpTimeout();
        for (auto rtsp : { false, true }) {
            for (auto end : { PushEnd::kNormal, PushEnd::kKicked, PushEnd::kDisconnected }) {
                testPush(rtsp, end);
            }
        }
        testEndWithoutSending();
        for (auto mode : { PauseMode::kStop, PauseMode::kReplace, PauseMode::kPeerClosed, PauseMode::kOwnerChanged, PauseMode::kSourceDestroyed,
                           PauseMode::kPausedByOthers }) {
            testPause(mode);
        }
        testFlush();
        for (auto mode : { RtpServer::NONE, RtpServer::PASSIVE, RtpServer::ACTIVE }) {
            testTalk(mode);
        }
        testFlushException();
    } catch (const std::exception &ex) {
        cerr << "test_rtp_sender_last_frame failed: " << ex.what() << endl;
        return 1;
    }
#endif // defined(ENABLE_RTPPROXY)
    cout << "test_rtp_sender_last_frame passed" << endl;
    return 0;
}
