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
// 1. 以es/ps/ts、udp/tcp发送视频时，停止发送或源流自然结束后，缓存的最后一帧应发送出去，且不能触发发送中断事件。
// 2. 以相同ssrc重新发送时，旧的最后一帧不能插入到新的流中间：不停止直接重新发送；源流的归属线程变更后，停止发送、关闭或销毁源流，再重新发送；
//    源流的关闭被延后，此时已用相同ssrc发送另一个源流；拉流代理被删除(在归属线程延后关闭)时，也不应发送最后一帧。
// 3. 限制源流接收时，停止发送后不能再暂停源流，且必须恢复已被暂停的源流；但不能恢复被其他对象暂停的源流。
// 4. 语音对讲时，发送者与借用的收流socket在不同线程：socket只能在其所属线程访问，回调与源流的暂停仍在发送者的线程；停止发送、收流断开与重连均正常。
// Regression test for the last frame when the rtp sending stops:
// 1. For es/ps/ts by udp/tcp, the last video frame in the cache should be sent after the sending is stopped or the source ends by itself, and the
//    event of the interrupted sending must not be triggered.
// 2. If the sending is restarted with the same ssrc, the last frame of the old one must not be inserted into the new stream: restarted
//    without being stopped, and restarted after the owning thread of the source has changed and the sending is stopped, or the source is closed or destroyed;
//    and another source is sent with the same ssrc before a delayed close of the first one is executed. The last frame should not be sent either if a
//    player proxy is deleted, which is closed later in its owning thread.
// 3. If the receiving of the source is limited, the source must not be paused any more when the sending stops, and it must be resumed if it
//    has been paused; but it must not be resumed if it is paused by others.
// 4. For the voice talk, the sender and the borrowed receiving socket are in different threads: the socket can only be accessed in its own thread, and
//    the callback and the pause of the source are still in the thread of the sender. Stopping, disconnecting and reconnecting the receiving all work.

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
#include "Network/Socket.h"
#include "Network/TcpServer.h"
#include "Player/PlayerProxy.h"
#include "Rtmp/RtmpSession.h"
#include "Rtp/RtpProcess.h"
#include "Rtp/RtpSender.h"
#include "Rtp/RtpServer.h"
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

// 直接测试RtpSender，没有对应的媒体源
// RtpSender is tested directly, without a media source
class NoMuxerEvent : public MediaSourceEvent {
public:
    std::shared_ptr<MultiMediaSourceMuxer> getMuxer(MediaSource &) const override { return nullptr; }
};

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

void test(SendRtpArgs::DataType data_type, SendRtpArgs::ConType con_type) {
    auto name = "data_type=" + to_string((int)data_type) + ", con_type=" + to_string((int)con_type);
    auto poller = EventPollerPool::Instance().getPoller();

    // 记录收到的最后一个字节，也就是最后一帧的序号
    // Records the last byte received, which is the index of the last frame
    atomic<int> last_byte { -1 };
    auto on_read = [&](Buffer::Ptr &buf, struct sockaddr *, int) { last_byte = (uint8_t)buf->data()[buf->size() - 1]; };
    auto receiver = Socket::createSocket(poller);
    Socket::Ptr peer;
    if (con_type == SendRtpArgs::kUdpActive) {
        // 不重用端口，否则系统可能分配其他进程正在使用的端口
        // Do not reuse the port, otherwise the system may assign one that is being used by another process
        if (!receiver->bindUdpSock(0, "127.0.0.1", false)) {
            throw runtime_error("bind udp port failed");
        }
        receiver->setOnRead(on_read);
    } else {
        receiver->setOnAccept([&](Socket::Ptr &sock, shared_ptr<void> &) {
            peer = sock;
            peer->setOnRead(on_read);
        });
        if (!receiver->listen(0, "127.0.0.1")) {
            throw runtime_error("listen tcp port failed");
        }
    }

    SendRtpArgs args;
    args.data_type = data_type;
    args.con_type = con_type;
    args.ssrc = "1";
    args.dst_url = "127.0.0.1";
    args.dst_port = receiver->get_local_port();
    // 停止发送时接收rtcp早已超时
    // The rtcp has already timed out when the sending stops
    args.udp_rtcp_timeout = true;
    args.rtcp_timeout_ms = 50;

    atomic<bool> closed { false };
    promise<SockException> connected;
    auto sender = std::make_shared<RtpSender>(poller);
    sender->setOnClose([&](const SockException &) { closed = true; });
    poller->async([&]() {
        sender->startSend(NoMuxerEvent(), args, [&](uint16_t, const SockException &ex) { connected.set_value(ex); });
    });
    auto future = connected.get_future();
    if (future.wait_for(chrono::seconds(10)) != future_status::ready) {
        throw runtime_error("timeout: connect, " + name);
    }
    auto ex = future.get();
    if (ex) {
        throw runtime_error("connect failed: " + string(ex.what()) + ", " + name);
    }

    poller->sync([&]() {
        auto track = Factory::getTrackByCodecId(CodecH264);
        sender->addTrack(track);
        sender->addTrackCompleted();
        inputFrames(*sender, track, 0, kFrameCount);
    });
    this_thread::sleep_for(chrono::milliseconds(100));
    poller->sync([&]() {
        closed = false;
        sender->stop(true);
        sender = nullptr;
    });
    waitFor([&]() { return last_byte == 0x80 + kFrameCount - 1; }, "the last frame is not received, " + name);

    // 等待发送中断事件(如果有)，并在所属线程释放对象
    // Wait for the event of the interrupted sending (if any) and release the objects in their own thread
    poller->async([]() {}, false);
    poller->sync([&]() {
        peer = nullptr;
        receiver = nullptr;
    });
    if (closed) {
        throw runtime_error("the sending is reported as interrupted when it is stopped, " + name);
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

    void stopSend(const string &ssrc) {
        _poller->sync([&]() { _muxer->stopSendRtp(ssrc); });
    }

    void closeSource() {
        _poller->sync([&]() { _muxer->close(MediaSource::NullMediaSource()); });
    }

    const EventPoller::Ptr &poller() const { return _poller; }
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
    EventPoller::Ptr getOwnerPoller(MediaSource &) override { return _poller; }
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
        _paused = pause;
        return true;
    }

private:
    int _index = 0;
    atomic<int> _pause_count { 0 };
    atomic<bool> _paused { false };
    atomic<bool> _in_owner_thread { false };
    function<void()> _on_pause;
    function<void()> _on_resume;
    Track::Ptr _track;
    EventPoller::Ptr _poller;
    MultiMediaSourceMuxer::Ptr _muxer;
};

// 记录每个包的来源端口与最后一个字节(帧序号)，每次发送的来源端口不同
// Records the source port and the last byte (the index of the frame) of each packet, each sending has a different source port
class UdpReceiver {
public:
    UdpReceiver(const EventPoller::Ptr &poller) {
        _poller = poller;
        _sock = Socket::createSocket(poller);
        if (!_sock->bindUdpSock(0, "127.0.0.1", false)) {
            throw runtime_error("bind udp port failed");
        }
        _sock->setOnRead([this](Buffer::Ptr &buf, struct sockaddr *addr, int) {
            lock_guard<mutex> lck(_mtx);
            _packets.emplace_back(SockUtil::inet_port(addr), (uint8_t)buf->data()[buf->size() - 1]);
        });
    }

    ~UdpReceiver() {
        _poller->sync([this]() { _sock = nullptr; });
    }

    uint16_t port() { return _sock->get_local_port(); }

    vector<pair<uint16_t, int>> packets() {
        lock_guard<mutex> lck(_mtx);
        return _packets;
    }

    // 最后收到的包是否属于该帧
    // Whether the last packet received belongs to this frame
    bool received(int index) {
        lock_guard<mutex> lck(_mtx);
        return !_packets.empty() && _packets.back().second == index;
    }

private:
    EventPoller::Ptr _poller;
    Socket::Ptr _sock;
    mutex _mtx;
    vector<pair<uint16_t, int>> _packets;
};

EventPoller::Ptr getOtherPoller(const EventPoller::Ptr &poller) {
    EventPoller::Ptr ret;
    EventPollerPool::Instance().for_each([&](const TaskExecutor::Ptr &executor) {
        if (executor != poller) {
            ret = static_pointer_cast<EventPoller>(executor);
        }
    });
    return ret;
}

enum class RestartMode {
    // 不停止直接重新发送
    // Restart without stopping
    kReplace,
    // 归属线程变更后，停止特定的、停止全部、关闭源流并重建、直接销毁源流并重建，再重新发送
    // After the owning thread has changed, stop the specific one, stop all, close and rebuild the source, or destroy and rebuild it, and
    // then restart
    kStopSpecific,
    kStopAll,
    kClose,
    kDestroy,
    // 归属线程不变，关闭源流排队等待执行时，以相同ssrc发送另一个源流，例如close_streams先回复再关闭
    // The owning thread is not changed, another source is sent with the same ssrc while the closing of the first one is still queued, for example
    // close_streams responds before closing
    kCloseLater,
};

void testRestart(SendRtpArgs::DataType data_type, RestartMode mode) {
    auto name = "restart mode=" + to_string((int)mode) + ", data_type=" + to_string((int)data_type);

    auto source = std::make_shared<LiveSource>();
    source->start();
    auto old_poller = source->poller();
    // 旧线程会被阻塞，因此新的归属线程与接收都使用另一个线程
    // The old thread will be blocked, so another one is used for the new owning thread and the receiver
    auto new_poller = getOtherPoller(old_poller);

    UdpReceiver receiver(new_poller);

    SendRtpArgs args;
    args.data_type = data_type;
    args.ssrc = "1";
    args.dst_url = "127.0.0.1";
    args.dst_port = receiver.port();
    auto stop_ssrc = mode == RestartMode::kStopAll ? string() : args.ssrc;
    source->startSend(args);
    source->input(kFrameCount);

    if (mode == RestartMode::kReplace) {
        source->startSend(args);
        source->input(kFrameCount);
    } else {
        // 旧线程在新的流开始之后才能释放旧的发送者
        // The old thread can only release the old sender after the new stream has started
        promise<void> unblock;
        auto unblocked = unblock.get_future().share();
        old_poller->async([unblocked]() { unblocked.wait(); }, false);
        if (mode != RestartMode::kCloseLater) {
            source->setPoller(new_poller);
        }
        try {
            if (mode == RestartMode::kCloseLater) {
                auto old_source = std::move(source);
                old_poller->async([old_source]() { old_source->closeSource(); }, false);
                source = std::make_shared<LiveSource>("test2");
                source->setPoller(new_poller);
                source->start();
            } else if (mode == RestartMode::kStopSpecific || mode == RestartMode::kStopAll) {
                source->stopSend(stop_ssrc);
            } else {
                if (mode == RestartMode::kClose) {
                    source->closeSource();
                }
                source = nullptr;
                source = std::make_shared<LiveSource>();
                source->setPoller(new_poller);
                source->start();
            }
            source->startSend(args);
            source->input(kFrameCount * 2);
            // 最后一帧仍在缓存中
            // The last frame is still in the cache
            waitFor([&]() { return receiver.received(source->lastIndex(1)); }, "the new stream is not received, " + name);
        } catch (...) {
            unblock.set_value();
            throw;
        }
        unblock.set_value();
        old_poller->sync([]() {});
        source->input(kFrameCount);
    }
    source->stopSend(stop_ssrc);
    waitFor([&]() { return receiver.received(source->lastIndex()); }, "the last frame is not received, " + name);

    auto packets = receiver.packets();
    int changed = 0;
    for (size_t i = 1; i < packets.size(); ++i) {
        changed += packets[i].first != packets[i - 1].first;
    }
    if (changed != 1) {
        throw runtime_error("the old stream is mixed with the new one, " + name);
    }

    // 源流自然结束时，只会在其归属线程被销毁，也应发送最后一帧
    // A source that ends by itself is only destroyed in its owning thread, the last frame should be sent as well
    source->startSend(args);
    source->input(kFrameCount);
    auto last_index = source->lastIndex();
    source = nullptr;
    waitFor([&]() { return receiver.received(last_index); }, "the last frame is not received when the source ends, " + name);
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
            source = nullptr;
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
}

// 未限制源流接收时没有暂停过源流，对端恢复接收后也不能恢复它
// The source is not paused if its receiving is not limited, so it must not be resumed when the peer receives again
void testFlush() {
    auto fd = SockUtil::listen(0, "127.0.0.1");
    if (fd == -1) {
        throw runtime_error("listen tcp port failed");
    }
    std::shared_ptr<void> fd_closer(nullptr, [&](void *) { close(fd); });
    auto source = std::make_shared<LiveSource>();
    source->start();
    SendRtpArgs args;
    args.con_type = SendRtpArgs::kTcpActive;
    args.ssrc = "1";
    args.dst_url = "127.0.0.1";
    args.dst_port = SockUtil::get_local_port(fd);
    source->startSend(args);
    source->setPaused(true);
    // 超过系统的收发缓存，使部分数据留在socket的发送队列
    // More than the buffers of the system, so that some data stays in the sending queue of the socket
    source->input(100, 200 * 1024);
    auto peer = accept(fd, nullptr, nullptr);
    SockUtil::setNoBlocked(peer);
    std::shared_ptr<void> peer_closer(nullptr, [&](void *) { close(peer); });
    vector<char> buf(64 * 1024);
    for (int idle = 0; idle < 100;) {
        if (recv(peer, buf.data(), buf.size(), 0) > 0) {
            idle = 0;
            continue;
        }
        ++idle;
        this_thread::sleep_for(chrono::milliseconds(2));
    }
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

    atomic<int> stopped { 0 };
    NoticeCenter::Instance().addListener(&stopped, Broadcast::kBroadcastSendRtpStopped, [&](BroadcastSendRtpStoppedArgs) { ++stopped; });
    std::shared_ptr<void> listener(nullptr, [&](void *) { NoticeCenter::Instance().delListener(&stopped); });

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
    args.enable_origin_recv_limit = true;

    // 收流线程繁忙时，对讲等到该线程空闲后才开始
    // If the receiving thread is busy, the voice talk only starts after it is idle
    atomic<bool> busy { true };
    recv_poller->async([&]() {
        this_thread::sleep_for(chrono::milliseconds(100));
        busy = false;
    }, false);
    source->startSend(args);
    if (busy) {
        throw runtime_error("the receiving socket is accessed in another thread when the sending starts, " + name);
    }

    atomic<bool> in_sock_thread { true };
    recv_poller->sync([&]() {
        sock->setOnSendResult([&](const Buffer::Ptr &, bool) {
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
    recv_poller->sync([&]() { sock->setOnSendResult(nullptr); });
    if (!in_sock_thread) {
        throw runtime_error("the voice talk is not sent in the thread of the receiving socket, " + name);
    }
    if (stopped) {
        throw runtime_error("the sending is reported as interrupted when it is stopped, " + name);
    }
    if (mode == RtpServer::NONE) {
        return;
    }

    // 设备不接收时，在源流的线程暂停源流，恢复接收后恢复源流
    // The source is paused in its thread if the device does not receive, and resumed after the device receives again
    source->startSend(args);
    device.enableRecv(false);
    for (int i = 0; i < 1000 && !source->paused(); ++i) {
        source->input(1, 200 * 1024);
    }
    if (!source->paused() || !source->inOwnerThread()) {
        throw runtime_error("the source is not paused in its thread, " + name);
    }
    device.enableRecv(true);
    waitFor([&]() { return !source->paused(); }, "the source is not resumed, " + name);
    if (!source->inOwnerThread()) {
        throw runtime_error("the source is not resumed in its thread, " + name);
    }
    source->stopSend(args.ssrc);

    // 同时收流、对讲，并轮流由设备断开、停止对讲、两者同时进行，然后设备重连
    // Receive the stream and send the voice talk at the same time, and in turn the device disconnects, the voice talk is stopped, or both at the same time. Then
    // the device reconnects
    for (int i = 0; i < 12; ++i) {
        stopped = 0;
        source->startSend(args);
        for (int j = 0; j < 20; ++j) {
            device.send();
            source->input(1);
        }
        switch (i % 3) {
            case 0: {
                waitFor([&]() { return device.received(source->lastIndex(1)); }, "the voice talk is not received, " + name);
                device.disconnect();
                waitFor([&]() {
                    bool alive = true;
                    recv_poller->sync([&]() { alive = sock->alive(); });
                    return !alive;
                }, "the receiving is not disconnected, " + name);
                source->input(kFrameCount);
                waitFor([&]() { return stopped > 0; }, "the sending is not interrupted after the receiving is disconnected, " + name);
                recv_poller->sync([]() {});
                source->poller()->sync([]() {});
                source->poller()->sync([]() {});
                if (stopped != 1) {
                    throw runtime_error("the interrupted sending is reported " + to_string(stopped) + " times, " + name);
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

// 发送拉流代理的流时，代理被删除则不发送最后一帧(与主动关闭源流相同)，拉流自行结束则应发送
// When the stream of a player proxy is sent, the last frame is not sent if the proxy is deleted (the same as closing a source actively), but it
// should be sent if the pulling ends by itself
void testProxy(bool deleted) {
    string name = deleted ? "the proxy is deleted" : "the pulling ends";
    auto source = std::make_shared<LiveSource>("origin");
    source->start();
    source->input(kFrameCount);
    auto server = std::make_shared<TcpServer>();
    server->start<RtmpSession>(0, "127.0.0.1");

    ProtocolOption option;
    option.enable_hls = option.enable_hls_fmp4 = option.enable_mp4 = option.enable_ts = option.enable_fmp4 = false;
    option.add_mute_audio = false;
    auto proxy = std::make_shared<PlayerProxy>(MediaTuple { DEFAULT_VHOST, "live", "proxy", "" }, option, 0);
    auto poller = proxy->getPoller();
    atomic<bool> closed { false };
    proxy->setOnClose([&](const SockException &) { closed = true; });
    poller->sync([&]() { proxy->play("rtmp://127.0.0.1:" + to_string(server->getPort()) + "/live/origin"); });
    MediaSource::Ptr src;
    waitFor([&]() { return (src = MediaSource::find(DEFAULT_VHOST, "live", "proxy")) != nullptr; }, "the proxy is not online, " + name);

    UdpReceiver receiver(poller);
    SendRtpArgs args;
    args.ssrc = "1";
    args.dst_url = "127.0.0.1";
    args.dst_port = receiver.port();
    poller->sync([&]() { src->getMuxer()->startSendRtp(args, [](uint16_t, const SockException &) {}); });
    src = nullptr;
    source->input(kFrameCount);
    // 源流的rtmp缓存了最后一帧，因此代理收到的最后一帧是倒数第二帧，它仍在发送者的缓存中
    // The last frame is cached by the rtmp of the source, so the last one that the proxy receives is the second to last one, which is still in the
    // cache of the sender
    auto last_index = source->lastIndex(1);
    waitFor([&]() { return receiver.received(last_index - 1); }, "the stream is not received, " + name);

    if (!deleted) {
        source = nullptr;
        waitFor([&]() { return closed.load(); }, "the proxy is not closed, " + name);
        waitFor([&]() { return receiver.packets().back().second >= last_index; }, "the last frame is not received, " + name);
        return;
    }
    // 代理在当前线程被删除，但其流必须在归属线程关闭
    // The proxy is deleted in the current thread, but its stream must be closed in the owning thread
    atomic<bool> in_owner_thread { true };
    NoticeCenter::Instance().addListener(&in_owner_thread, Broadcast::kBroadcastMediaChanged, [&](BroadcastMediaChangedArgs) {
        if (!poller->isCurrentThread()) {
            in_owner_thread = false;
        }
    });
    proxy = nullptr;
    waitFor([&]() { return !MediaSource::find(DEFAULT_VHOST, "live", "proxy"); }, "the stream is not closed, " + name);
    poller->sync([]() {});
    NoticeCenter::Instance().delListener(&in_owner_thread);
    if (!in_owner_thread) {
        throw runtime_error("the stream is not closed in its owning thread, " + name);
    }
    // 代理的流关闭后再发送其他流，收到后检查之前的发送
    // Send another stream after the one of the proxy is closed, and check the previous sending after receiving it
    source->startSend(args);
    source->input(kFrameCount);
    waitFor([&]() { return receiver.received(source->lastIndex(1)); }, "the new stream is not received, " + name);
    auto packets = receiver.packets();
    for (auto &packet : packets) {
        if (packet.first == packets.front().first && packet.second >= last_index) {
            throw runtime_error("the last frame is sent, " + name);
        }
    }
}

} // namespace
#endif // defined(ENABLE_RTPPROXY)

int main() {
#if defined(ENABLE_RTPPROXY)
    // 日志统一由写线程输出，避免多线程同步写日志
    // The logs are written by a single thread, so that they are not written by several threads at the same time
    Logger::Instance().setWriter(std::make_shared<AsyncLogWriter>());
    // 避开系统为对外连接分配的随机端口
    // Avoid the random ports that the system allocates for outgoing connections
    mINI::Instance()[RtpProxy::kPortRange] = "20000-30000";
    // 变更归属线程需要两个线程，对讲需要三个，默认的个数在单核机器上只有一个
    // Two threads are needed to change the owning thread, and three for the voice talk; by default there is only one on a machine with a single core
    EventPollerPool::setPoolSize(3);
    // 设备推流时不输出文件，且无需等待其他track
    // No file is written when the device publishes, and it is not necessary to wait for other tracks
    mINI::Instance()[Protocol::kEnableHls] = 0;
    mINI::Instance()[Protocol::kEnableMP4] = 0;
    mINI::Instance()[General::kWaitAddTrackMS] = 100;
    try {
        for (auto data_type : { SendRtpArgs::kRtpES, SendRtpArgs::kRtpPS, SendRtpArgs::kRtpTS }) {
            for (auto con_type : { SendRtpArgs::kUdpActive, SendRtpArgs::kTcpActive }) {
                test(data_type, con_type);
            }
            for (auto mode : { RestartMode::kReplace, RestartMode::kStopSpecific, RestartMode::kStopAll, RestartMode::kClose, RestartMode::kDestroy,
                               RestartMode::kCloseLater }) {
                testRestart(data_type, mode);
            }
        }
        testProxy(true);
        testProxy(false);
        for (auto mode : { PauseMode::kStop, PauseMode::kReplace, PauseMode::kPeerClosed, PauseMode::kOwnerChanged, PauseMode::kSourceDestroyed,
                           PauseMode::kPausedByOthers }) {
            testPause(mode);
        }
        testFlush();
        for (auto mode : { RtpServer::NONE, RtpServer::PASSIVE, RtpServer::ACTIVE }) {
            testTalk(mode);
        }
    } catch (const std::exception &ex) {
        cerr << "test_rtp_sender_last_frame failed: " << ex.what() << endl;
        return 1;
    }
#endif // defined(ENABLE_RTPPROXY)
    cout << "test_rtp_sender_last_frame passed" << endl;
    return 0;
}
