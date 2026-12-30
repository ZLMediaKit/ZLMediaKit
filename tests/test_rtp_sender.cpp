/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

// rtp发送停止与语音对讲回归用例
// 覆盖:
// 1. 重置track或停止发送时不发送缓存的最后一帧，否则会插入到以相同ssrc发送的其他源流中间。
// 2. 限制源流接收时，停止发送后必须恢复被发送者暂停的源流；但不能恢复被其他对象暂停的源流。
// 3. 语音对讲借用收流的socket：只能在其所属线程访问，不能占用其回调，也不支持限制源流接收；停止发送、收流断开与重连均正常。
// 4. 在其他线程读完文件并销毁源流时，发送者仍须发送最后一帧。
// 5. 发送者断开时只移除它自己并触发一次事件：停止后才发现断开的，不影响以相同ssrc重新开始的发送；ssrc_multi_send的其他对端继续发送；
//    连接期间归属线程变更的也须移除。
// 6. 连接期间可以停止发送：此时不再发送，开始的回调报告错误且只执行一次；连接失败时不留下发送者。
// 7. 相同ssrc再次开始时，连接成功后才取代之前的；较早开始但较晚连接的不能取代较晚开始的。
// Regression test for stopping the rtp sending and for the voice talk:
// 1. The last frame in the cache is not sent when the tracks are reset or the sending is stopped, otherwise it is inserted into another source sent
//    with the same ssrc.
// 2. If the receiving of the source is limited, the source paused by the sender must be resumed after the sending stops; but it must not be
//    resumed if it is paused by others.
// 3. The voice talk borrows the receiving socket: it can only be accessed in its own thread, its callbacks must not be occupied, and limiting the
//    receiving of the source is not supported. Stopping, disconnecting and reconnecting the receiving all work.
// 4. The sender must still send the last frame if the file is read to the end and the source is destroyed in another thread.
// 5. A disconnected sender only removes itself, with one event: if the disconnection is only found after a stop, the sending restarted with the same ssrc is
//    not affected; with ssrc_multi_send the sending to the other peers goes on; it must also be removed if the owning thread changes while connecting.
// 6. The sending can be stopped while connecting: nothing is sent, and the callback of the start reports an error exactly once. If the connecting fails, no
//    sender is left.
// 7. If the sending is started again with the same ssrc, the previous one is only replaced after the new one is connected; one which was started earlier but
//    is connected later must not replace the one started later.

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <exception>
#include <functional>
#include <future>
#include <iostream>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "Common/MultiMediaSourceMuxer.h"
#include "Common/config.h"
#include "Extension/Factory.h"
#include "Network/Socket.h"
#include "Rtp/RtpProcess.h"
#include "Rtp/RtpSender.h"
#include "Rtp/RtpServer.h"
#include "Thread/WorkThreadPool.h"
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

// 统计发送中断事件，只计入在归属线程触发的
// Counts the events of the interrupted sending, only those emitted in the owning thread
class StoppedCounter {
public:
    StoppedCounter() {
        NoticeCenter::Instance().addListener(this, Broadcast::kBroadcastSendRtpStopped, [this](BroadcastSendRtpStoppedArgs) {
            _count += sender.getOwnerPoller(MediaSource::NullMediaSource())->isCurrentThread();
        });
    }
    ~StoppedCounter() { NoticeCenter::Instance().delListener(this); }

    int count() const { return _count; }
    void reset() { _count = 0; }

private:
    atomic<int> _count { 0 };
};

// 每帧内容为帧序号
// Each frame is filled with its index
void inputFrames(MediaSinkInterface &sink, const Track::Ptr &track, int begin, int end, size_t size = 3000, int key_interval = 0) {
    for (int i = begin; i < end; ++i) {
        // 默认仅首帧为关键帧
        // By default only the first frame is a key frame
        string data(i && (!key_interval || i % key_interval) ? "\x00\x00\x00\x01\x41" : "\x00\x00\x00\x01\x65", 5);
        data.append(size, (char)(0x80 + i % 100));
        auto frame = Factory::getFrameFromPtr(CodecH264, data.data(), data.size(), i * 40, i * 40);
        frame->setIndex(track->getIndex());
        sink.inputFrame(frame);
    }
}

// 开始发送的结果
// The result of starting the sending
struct StartResult {
    // 回调次数，在其他线程回调的按100次计
    // The number of the callbacks, one in another thread is counted as 100
    atomic<int> count { 0 };
    atomic<int> code { Err_success };
    atomic<uint16_t> port { 0 };

    // expected为Err_success、Err_shutdown(连接期间被停止)，或Err_other(其他任意错误)
    // expected is Err_success, Err_shutdown (stopped while connecting) or Err_other (any other error)
    void check(int expected, const string &message) const {
        waitFor([&]() { return count > 0; }, "no result of the start, " + message);
        int result = code == Err_success || code == Err_shutdown ? code.load() : Err_other;
        if (count != 1 || result != expected) {
            throw runtime_error("the start should end with one callback in the thread of the sender and the code " + to_string(expected) + ", but it is "
                                + to_string(code) + ", " + message);
        }
    }
};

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

    // 只能在归属线程执行，不等待结果
    // It can only be executed in the owning thread, it does not wait for the result
    std::shared_ptr<StartResult> startAsync(const SendRtpArgs &args, const function<void()> &cb = nullptr) {
        auto result = std::make_shared<StartResult>();
        auto poller = _poller;
        _muxer->startSendRtp(args, [result, poller, cb](uint16_t port, const SockException &ex) {
            result->code = ex.getErrCode();
            result->port = port;
            result->count += poller->isCurrentThread() ? 1 : 100;
            if (cb) {
                cb();
            }
        });
        return result;
    }

    // 开始后在同一任务内输入多个gop，例如在上线事件中开始发送
    // Several gops are input in the same task after the start, for example the sending is started in the event of the stream being online
    std::shared_ptr<StartResult> startAndInput(const SendRtpArgs &args, int count) {
        std::shared_ptr<StartResult> result;
        _poller->sync([&]() {
            result = startAsync(args);
            inputFrames(*_muxer, _track, _index, _index + count, 100, 2);
        });
        _index += count;
        return result;
    }

    // new_poller不为空时，开始连接后归属线程变更
    // If new_poller is not null, the owning thread changes after the connecting starts
    void startSend(const SendRtpArgs &args, const EventPoller::Ptr &new_poller = nullptr) {
        std::shared_ptr<StartResult> result;
        auto poller = _poller;
        poller->sync([&]() {
            result = startAsync(args);
            if (new_poller) {
                _poller = new_poller;
            }
        });
        result->check(Err_success, "ssrc=" + args.ssrc);
        // 回调之后才开始发送
        // The sending starts after the callback
        poller->sync([]() {});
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

    // 以该ssrc发送的发送者个数
    // The number of the senders with this ssrc
    int senderCount(const string &ssrc) {
        int count = 0;
        _poller->sync([&]() { _muxer->forEachRtpSender([&](const string &key, const RtpSender &) { count += key == ssrc; }); });
        return count;
    }

    void closeSource() {
        _poller->sync([&]() { _muxer->close(MediaSource::NullMediaSource()); });
    }

    // 重置track，例如拉流重连后编码变化
    // Reset the tracks, for example the codec changes after the pulling is reconnected
    void resetTracks() {
        _poller->sync([&]() { _muxer->resetTracks(); });
    }

    // 文件读完：发送最后一帧，随后移除发送者
    // A file is read to the end: the last frame is sent, and then the sender is removed
    void endSend(const string &ssrc) {
        _poller->sync([&]() {
            _muxer->flush();
            _muxer->stopSendRtp(ssrc);
        });
    }

    // 文件读完：输入最后一帧后立即销毁
    // A file is read to the end: it is destroyed right after the last frame is input
    void finish() {
        _poller->sync([&]() {
            inputFrames(*_muxer, _track, _index, _index + 1);
            ++_index;
            _muxer->flush();
            _muxer = nullptr;
        });
    }

    const EventPoller::Ptr &poller() const { return _poller; }
    const MultiMediaSourceMuxer &muxer() const { return *_muxer; }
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
        // 须先检查，回调里可能再次停止发送
        // It must be checked first, the sending may be stopped again in the callbacks
        _in_owner_thread = _poller->isCurrentThread();
        if (_in_owner_thread && _stopping) {
            _reentered = true;
        }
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

// 发送另一个源流后，以相同ssrc发送的旧源流重置，然后停止，例如切换源流
// The old source is reset and then stopped after another one is sent with the same ssrc, for example the source is switched
void testSwitch() {
    auto old_source = std::make_shared<LiveSource>("old");
    auto source = std::make_shared<LiveSource>();
    old_source->start();
    source->start();

    // 每个包的来源端口与最后一个字节(帧序号)，每次发送的来源端口不同
    // The source port and the last byte (the index of the frame) of each packet, each sending has a different source port
    mutex mtx;
    vector<pair<uint16_t, int>> packets;
    auto poller = source->poller();
    auto receiver = Socket::createSocket(poller);
    if (!receiver->bindUdpSock(0, "127.0.0.1", false)) {
        throw runtime_error("bind udp port failed");
    }
    receiver->setOnRead([&](Buffer::Ptr &buf, struct sockaddr *addr, int) {
        lock_guard<mutex> lck(mtx);
        packets.emplace_back(SockUtil::inet_port(addr), (uint8_t)buf->data()[buf->size() - 1]);
    });
    std::shared_ptr<void> closer(nullptr, [&](void *) { poller->sync([&]() { receiver = nullptr; }); });

    SendRtpArgs args;
    args.con_type = SendRtpArgs::kUdpActive;
    args.ssrc = "1";
    args.dst_url = "127.0.0.1";
    args.dst_port = receiver->get_local_port();
    old_source->startSend(args);
    old_source->input(kFrameCount);
    source->startSend(args);
    source->input(kFrameCount);
    old_source->resetTracks();
    source->input(kFrameCount);
    if (!old_source->stopSend(args.ssrc)) {
        throw runtime_error("the sending is not stopped");
    }
    source->input(kFrameCount);

    // 最后一帧仍在缓存中
    // The last frame is still in the cache
    waitFor([&]() {
        lock_guard<mutex> lck(mtx);
        return !packets.empty() && packets.back().second == source->lastIndex(1);
    }, "the new stream is not received");
    int changed = 0;
    lock_guard<mutex> lck(mtx);
    for (size_t i = 1; i < packets.size(); ++i) {
        changed += packets[i].first != packets[i - 1].first;
    }
    if (changed != 1) {
        throw runtime_error("the old stream is mixed with the new one");
    }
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

enum class PauseMode {
    // 源流被暂停后停止发送
    // The sending is stopped after the source is paused
    kStop,
    // 源流被暂停后，归属线程变更，再停止发送
    // The owning thread changes after the source is paused, and then the sending is stopped
    kOwnerChanged,
    // 源流被暂停后销毁
    // The source is destroyed after it is paused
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
    if (!source->paused()) {
        throw runtime_error("the source is not paused when the peer does not receive, " + name);
    }

    switch (mode) {
        case PauseMode::kStop: {
            // 恢复源流的回调里可以再次停止发送
            // The sending can be stopped again in the callback of resuming the source
            auto ptr = source.get();
            auto ssrc = args.ssrc;
            source->setOnResume([ptr, ssrc]() { ptr->stopSend(ssrc); });
            source->stopSend(args.ssrc);
            break;
        }
        case PauseMode::kOwnerChanged: {
            // 旧线程正在暂停源流时，在新的归属线程停止发送
            // Stop the sending in the new owning thread while the old thread is pausing the source
            auto old_poller = source->poller();
            auto pausing = std::make_shared<promise<void>>();
            promise<void> unblock;
            auto unblocked = unblock.get_future().share();
            source->setOnPause([pausing, unblocked]() {
                pausing->set_value();
                unblocked.wait();
            });
            source->setPoller(getOtherPoller(old_poller));
            source->input(1);
            if (pausing->get_future().wait_for(chrono::seconds(10)) != future_status::ready) {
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

// 归属线程变更后读完文件并立即销毁源流，此时发送者的线程繁忙，尚未收到最后一帧
// After the owning thread has changed, the file is read to the end and the source is destroyed at once, while the thread of the sender is busy and has not
// received the last frame yet
void testFinishInOtherThread() {
    auto source = std::make_shared<LiveSource>();
    source->start();
    auto sender_poller = source->poller();
    auto poller = getOtherPoller(sender_poller);

    atomic<int> last_byte { -1 };
    auto receiver = Socket::createSocket(poller);
    if (!receiver->bindUdpSock(0, "127.0.0.1", false)) {
        throw runtime_error("bind udp port failed");
    }
    receiver->setOnRead([&](Buffer::Ptr &buf, struct sockaddr *, int) { last_byte = (uint8_t)buf->data()[buf->size() - 1]; });
    std::shared_ptr<void> closer(nullptr, [&](void *) { poller->sync([&]() { receiver = nullptr; }); });

    SendRtpArgs args;
    args.con_type = SendRtpArgs::kUdpActive;
    args.ssrc = "1";
    args.dst_url = "127.0.0.1";
    args.dst_port = receiver->get_local_port();
    source->startSend(args);
    source->input(kFrameCount);

    promise<void> unblock;
    auto unblocked = unblock.get_future().share();
    sender_poller->async([unblocked]() { unblocked.wait(); });
    source->setPoller(poller);
    source->finish();
    auto last = source->lastIndex();
    source = nullptr;
    unblock.set_value();
    waitFor([&]() { return last_byte == last; }, "the last frame is not received after the source is destroyed in another thread");
}

// 以相同ssrc发送到两个对端，轮流断开
// Send to two peers with the same ssrc, which are disconnected in turn
void testMultiSend(int first) {
    auto name = "multi send, first=" + to_string(first);
    auto source = std::make_shared<LiveSource>();
    source->start();
    StoppedCounter stopped;
    SendRtpArgs args;
    args.con_type = SendRtpArgs::kTcpActive;
    args.ssrc = "1";
    args.ssrc_multi_send = true;
    args.dst_url = "127.0.0.1";
    int peers[2];
    for (auto &peer : peers) {
        auto fd = SockUtil::listen(0, "127.0.0.1");
        if (fd == -1) {
            throw runtime_error("listen tcp port failed");
        }
        args.dst_port = SockUtil::get_local_port(fd);
        source->startSend(args);
        waitFor([&]() { return (peer = accept(fd, nullptr, nullptr)) != -1; }, "accept the sending, " + name);
        close(fd);
        SockUtil::setNoBlocked(peer);
    }

    close(peers[first]);
    waitFor([&]() { return stopped.count() > 0; }, "the disconnection is not reported, " + name);
    source->input(kFrameCount);
    auto last_byte = -1;
    waitFor([&]() {
        char buf[64 * 1024];
        auto size = recv(peers[!first], buf, sizeof(buf), 0);
        if (size == 0) {
            throw runtime_error("the sending to the other peer is stopped too, " + name);
        }
        last_byte = size > 0 ? (uint8_t)buf[size - 1] : last_byte;
        // 最后一帧仍在缓存中
        // The last frame is still in the cache
        return last_byte == source->lastIndex(1);
    }, "the other peer does not receive the new frames, " + name);
    if (stopped.count() != 1 || source->senderCount(args.ssrc) != 1) {
        throw runtime_error("only the disconnected sender should be removed, " + name);
    }

    close(peers[!first]);
    waitFor([&]() { return stopped.count() > 1; }, "the second disconnection is not reported, " + name);
    if (source->senderCount(args.ssrc) || stopped.count() != 2) {
        throw runtime_error("each disconnection should be reported once, " + name);
    }
}

// 连接期间归属线程变更，新的归属线程繁忙，此时归属线程又变更且对端断开
// The owning thread changes while connecting. The new one is busy, and then the owning thread changes again and the peer disconnects
void testDisconnectAfterOwnerChanged() {
    vector<EventPoller::Ptr> pollers;
    EventPollerPool::Instance().for_each([&](const TaskExecutor::Ptr &executor) { pollers.emplace_back(static_pointer_cast<EventPoller>(executor)); });
    auto source = std::make_shared<LiveSource>();
    source->setPoller(pollers[0]);
    source->start();
    auto fd = SockUtil::listen(0, "127.0.0.1");
    if (fd == -1) {
        throw runtime_error("listen tcp port failed");
    }
    std::shared_ptr<void> fd_closer(nullptr, [&](void *) { close(fd); });
    StoppedCounter stopped;
    s_logs->clear();

    promise<void> unblock;
    auto unblocked = unblock.get_future().share();
    pollers[1]->async([unblocked]() { unblocked.wait(); });
    SendRtpArgs args;
    args.con_type = SendRtpArgs::kTcpActive;
    args.ssrc = "1";
    args.dst_url = "127.0.0.1";
    args.dst_port = SockUtil::get_local_port(fd);
    source->startSend(args, pollers[1]);
    source->setPoller(pollers[2]);
    pollers[0]->sync([]() {});
    int peer = -1;
    waitFor([&]() { return (peer = accept(fd, nullptr, nullptr)) != -1; }, "accept the sending while the owning thread changes");
    close(peer);
    waitFor([&]() { return !s_logs->find("send rtp connection lost").empty(); }, "the disconnection is not found while the owning thread is busy");
    // 断开的回调延后一次循环执行
    // The callback of the disconnection is deferred to the next loop
    pollers[0]->sync([]() {});
    pollers[0]->sync([]() {});
    unblock.set_value();
    pollers[1]->sync([]() {});
    if (source->senderCount(args.ssrc) || stopped.count() != 1) {
        throw runtime_error("the sender disconnected while the owning thread changes should be removed and reported once");
    }
}

// 接收端，被动模式时由它连接发送者
// The receiver, in the passive modes it connects to the sender
class Peer {
public:
    Peer(bool tcp) : _tcp(tcp), _fd(tcp ? SockUtil::listen(0, "127.0.0.1") : SockUtil::bindUdpSock(0, "127.0.0.1", false)) {
        if (_fd == -1) {
            throw runtime_error("open the port of the receiver failed");
        }
        SockUtil::setNoBlocked(_fd);
    }

    ~Peer() {
        for (auto fd : _peers) {
            close(fd);
        }
        close(_fd);
    }

    uint16_t port() const { return SockUtil::get_local_port(_fd); }

    void connect(uint16_t port) {
        if (_tcp) {
            addPeer(SockUtil::connect("127.0.0.1", port, false));
        } else {
            auto addr = SockUtil::make_sockaddr("127.0.0.1", port);
            sendto(_fd, "0", 1, 0, (struct sockaddr *)&addr, SockUtil::get_sock_len((struct sockaddr *)&addr));
        }
    }

    // 上次调用后收到的最后一个字节(帧序号)，没有则返回-1
    // The last byte (the index of the frame) received since the last call, -1 if there is none
    int receive() {
        int fd, ret = -1;
        while (_tcp && (fd = accept(_fd, nullptr, nullptr)) != -1) {
            addPeer(fd);
        }
        for (auto peer : _tcp ? _peers : vector<int> { _fd }) {
            char buf[64 * 1024];
            struct sockaddr_storage addr = {};
            socklen_t len = sizeof(addr);
            for (int size; (size = recvfrom(peer, buf, sizeof(buf), 0, (struct sockaddr *)&addr, &len)) > 0; len = sizeof(addr)) {
                ret = (uint8_t)buf[size - 1];
                _senders.emplace(_tcp ? peer : SockUtil::inet_port((struct sockaddr *)&addr));
            }
        }
        return ret;
    }

    // 收到过数据的发送者个数，每次发送的端口或连接不同
    // The number of the senders whose data is received, each sending has a different port or connection
    size_t senders() const { return _senders.size(); }

private:
    void addPeer(int fd) {
        SockUtil::setNoBlocked(fd);
        _peers.emplace_back(fd);
    }

private:
    bool _tcp;
    int _fd;
    vector<int> _peers;
    set<int> _senders;
};

// 占用域名解析的线程，使udp主动模式停在连接阶段，析构后才继续
// Occupy the threads of the DNS resolution, so that the active udp mode stays in the connecting until this is destroyed
class DnsBlocker {
public:
    DnsBlocker() {
        auto unblocked = _unblock.get_future().share();
        WorkThreadPool::Instance().for_each([&](const TaskExecutor::Ptr &executor) { executor->async([unblocked]() { unblocked.wait(); }); });
    }
    ~DnsBlocker() { _unblock.set_value(); }

private:
    promise<void> _unblock;
};

SendRtpArgs makeArgs(SendRtpArgs::ConType type, uint16_t port, const string &ssrc = "1") {
    SendRtpArgs args;
    args.con_type = type;
    args.ssrc = ssrc;
    args.dst_url = "127.0.0.1";
    args.dst_port = port;
    return args;
}

// 开始后立即停止，再以相同ssrc重新开始。主动模式和对讲此时尚未连接，被动模式的回调已同步执行
// connect用于在被动模式时连接发送者的端口；receive返回新收到的最后一个字节，没有则返回-1
// The sending is stopped at once after the start, and then it is restarted with the same ssrc. In the active modes and for the voice talk it is not connected
// yet by then, in the passive modes the callback has been executed synchronously
// connect is used to connect to the port of the sender in the passive modes; receive returns the last byte that is newly received, -1 if there is none
void checkStopAtOnce(LiveSource &source, const SendRtpArgs &args, const function<void(uint16_t)> &connect, const function<int()> &receive) {
    auto name = "stop at once, type=" + to_string((int)args.con_type);
    auto passive = args.con_type == SendRtpArgs::kUdpPassive || args.con_type == SendRtpArgs::kTcpPassive;
    // 已有关键帧，连接后会立即发送
    // There is a key frame already, it would be sent at once after the connecting
    source.input(kFrameCount);
    bool stopped = false;
    std::shared_ptr<StartResult> first, second;
    source.poller()->sync([&]() {
        first = source.startAsync(args);
        stopped = source.stopSend(args.ssrc);
    });
    first->check(passive ? Err_success : Err_shutdown, name);
    source.input(kFrameCount);
    if (!stopped || source.senderCount(args.ssrc) || receive() != -1) {
        throw runtime_error("the sending is not stopped, " + name);
    }

    source.poller()->sync([&]() {
        first = source.startAsync(args);
        stopped = source.stopSend(args.ssrc);
        second = source.startAsync(args);
    });
    second->check(Err_success, name);
    connect(second->port);
    // 被动模式时尚未连接，连接后才能收到
    // In the passive modes it is not connected yet, frames are only received after that
    waitFor([&]() {
        source.input(1);
        return receive() != -1;
    }, "the restarted sending is not received, " + name);
    source.input(kFrameCount);
    // 最后一帧仍在缓存中
    // The last frame is still in the cache
    waitFor([&]() { return receive() == source.lastIndex(1); }, "the new frames are not received, " + name);
    first->check(passive ? Err_success : Err_shutdown, name);
    if (!stopped || source.senderCount(args.ssrc) != 1 || !source.stopSend(args.ssrc)) {
        throw runtime_error("only the restarted sending should be left, " + name);
    }
}

void testStopAtOnce(SendRtpArgs::ConType type) {
    auto source = std::make_shared<LiveSource>();
    source->start();
    Peer peer(type == SendRtpArgs::kTcpActive || type == SendRtpArgs::kTcpPassive);
    checkStopAtOnce(*source, makeArgs(type, peer.port()), [&](uint16_t port) {
        if (type == SendRtpArgs::kUdpPassive || type == SendRtpArgs::kTcpPassive) {
            peer.connect(port);
        }
    }, [&]() { return peer.receive(); });
    if (peer.senders() != 1) {
        throw runtime_error("the stopped sending is received too, type=" + to_string((int)type));
    }
}

// 连接期间停止发送、归属线程变更后停止发送、关闭或销毁源流，以及在开始的回调里停止发送
// While connecting, the sending is stopped, or it is stopped after the owning thread changes, or the source is closed or destroyed; and the sending is stopped in
// the callback of the start
void testStopWhileConnecting() {
    enum Mode { kStop, kOwnerChanged, kClose, kDestroy, kCallback, kModeCount };
    for (int mode = 0; mode < kModeCount; ++mode) {
        auto name = "stop while connecting, mode=" + to_string(mode);
        auto source = std::make_shared<LiveSource>();
        source->start();
        source->input(kFrameCount);
        Peer peer(false);
        auto args = makeArgs(SendRtpArgs::kUdpActive, peer.port());
        auto poller = source->poller();
        std::shared_ptr<StartResult> result;
        bool stopped = true;
        if (mode == kCallback) {
            poller->sync([&]() { result = source->startAsync(args, [&]() { stopped = source->stopSend(args.ssrc); }); });
        } else {
            DnsBlocker blocker;
            poller->sync([&]() { result = source->startAsync(args); });
            // 连接期间不算有人观看
            // It does not count as a viewer while connecting
            if (source->muxer().totalReaderCount()) {
                throw runtime_error("the sending is counted as a viewer before it is connected, " + name);
            }
            switch (mode) {
                case kOwnerChanged: source->setPoller(getOtherPoller(poller));
                case kStop: stopped = source->stopSend(args.ssrc); break;
                case kClose: source->closeSource(); break;
                default: source = nullptr; break;
            }
        }
        result->check(mode == kCallback ? Err_success : Err_shutdown, name);
        poller->sync([]() {});
        if (source) {
            source->input(kFrameCount);
            poller->sync([]() {});
        }
        if (!stopped || (source && source->senderCount(args.ssrc)) || peer.receive() != -1) {
            throw runtime_error("the sending is not stopped, " + name);
        }
    }
}

// 以相同ssrc开始两次，udp主动模式的较晚连接
// The sending is started twice with the same ssrc, the one in the active udp mode is connected later
void testReplace() {
    for (auto slow_first : { false, true }) {
        auto name = "replace, slow_first=" + to_string(slow_first);
        auto source = std::make_shared<LiveSource>();
        source->start();
        source->input(kFrameCount);
        StoppedCounter stopped;
        Peer slow(false), fast(true);
        auto args = makeArgs(SendRtpArgs::kTcpActive, fast.port());
        auto check_received = [&](Peer &peer, const string &message) {
            source->input(kFrameCount);
            waitFor([&]() { return peer.receive() == source->lastIndex(1); }, message + ", " + name);
        };
        std::shared_ptr<StartResult> slow_result, fast_result;
        {
            DnsBlocker blocker;
            source->poller()->sync([&]() {
                auto start_slow = [&]() { slow_result = source->startAsync(makeArgs(SendRtpArgs::kUdpActive, slow.port())); };
                if (slow_first) {
                    start_slow();
                }
                fast_result = source->startAsync(args);
                if (!slow_first) {
                    start_slow();
                }
            });
            fast_result->check(Err_success, name);
            check_received(fast, "the sending connected first is not received");
        }
        slow_result->check(slow_first ? Err_shutdown : Err_success, name);
        auto &current = slow_first ? fast : slow;
        auto &other = slow_first ? slow : fast;
        check_received(current, "the sending started last is not received");
        other.receive();
        source->input(kFrameCount);
        if (other.receive() != -1 || slow.senders() != !slow_first || source->senderCount(args.ssrc) != 1) {
            throw runtime_error("only the sending started last should be left, " + name);
        }

        // 新的连接失败时，原来的继续发送
        // If the new one can not be connected, the previous one goes on
        args.dst_port = Peer(true).port();
        source->poller()->sync([&]() { fast_result = source->startAsync(args); });
        fast_result->check(Err_other, name);
        check_received(current, "the sending is stopped by a new one which is not connected");
        if (stopped.count() || source->senderCount(args.ssrc) != 1) {
            throw runtime_error("only the previous sending should be left, " + name);
        }
    }
}

// 归属线程变更后，已被取代并销毁的发送者才处理断开，此时另一个连接失败的发送者也已销毁但尚未移除，不能误认为是它
// After the owning thread has changed, the disconnection of a sender is only handled after it has been replaced and destroyed. By then another one which failed to
// connect has been destroyed too, but it is not removed yet, and must not be mistaken for the disconnected one
void testDisconnectAfterDestroyed() {
    auto source = std::make_shared<LiveSource>();
    source->start();
    StoppedCounter stopped;
    auto poller = source->poller();
    auto owner = getOtherPoller(poller);
    auto old_peer = std::make_shared<Peer>(true);
    Peer peer(true);
    source->startSend(makeArgs(SendRtpArgs::kTcpActive, old_peer->port()));
    waitFor([&]() {
        source->input(1);
        return old_peer->receive() != -1;
    }, "the first sending is not received");

    // 新的归属线程依次执行: 取代旧的发送者、处理旧的断开、移除连接失败的；前两步之前各等待一次
    // The new owning thread replaces the old sender, handles its disconnection and removes the one which failed, in this order; it waits before each of the
    // first two steps
    promise<void> replace, handle;
    auto wait_for = [&](promise<void> &event) {
        auto future = event.get_future().share();
        owner->async([future]() { future.wait(); }, false);
    };
    wait_for(replace);
    std::shared_ptr<StartResult> result, failed;
    {
        DnsBlocker blocker;
        poller->sync([&]() {
            result = source->startAsync(makeArgs(SendRtpArgs::kTcpActive, peer.port()));
            auto args = makeArgs(SendRtpArgs::kUdpActive, 9);
            args.dst_url = string(300, 'a');
            failed = source->startAsync(args);
            source->setPoller(owner);
        });
        result->check(Err_success, "replace the old sender");
        poller->sync([]() {});
        wait_for(handle);
        s_logs->clear();
        old_peer = nullptr;
        waitFor([&]() { return !s_logs->find("send rtp connection lost").empty(); }, "the disconnection is not found");
        // 断开的回调延后一次循环执行
        // The callback of the disconnection is deferred to the next loop
        poller->sync([]() {});
        poller->sync([]() {});
    }
    failed->check(Err_other, "the domain name is too long");
    replace.set_value();
    // 等待两个发送者销毁：持有它们的任务在下一次循环之前释放
    // Wait until both senders are destroyed: the tasks holding them are released before the next loop
    waitFor([&]() { return source->muxer().totalReaderCount() == 1; }, "the old sender is not replaced");
    for (int i = 0; i < 2; ++i) {
        WorkThreadPool::Instance().for_each([](const TaskExecutor::Ptr &executor) { executor->sync([]() {}); });
        poller->sync([]() {});
    }
    handle.set_value();
    if (source->senderCount("1") != 1 || stopped.count()) {
        throw runtime_error("the disconnection of a replaced sender should be ignored");
    }
}

// 开始失败，或被动模式等待连接超时，都不留下发送者
// No sender is left if the start fails, or if the waiting for the connection in the passive modes times out
void testStartFailed() {
    auto source = std::make_shared<LiveSource>();
    source->start();
    StoppedCounter stopped;
    std::shared_ptr<StartResult> result;
    auto check_left = [&](const string &name) {
        if (source->stopSend("")) {
            throw runtime_error("a sender is left, " + name);
        }
    };

    bool thrown = false;
    source->poller()->sync([&]() {
        try {
            source->startAsync(makeArgs(SendRtpArgs::kUdpActive, 9, "invalid"));
        } catch (const std::exception &) {
            thrown = true;
        }
    });
    if (!thrown) {
        throw runtime_error("no exception for an invalid ssrc");
    }
    check_left("exception");

    for (auto type : { SendRtpArgs::kUdpActive, SendRtpArgs::kTcpActive, SendRtpArgs::kVoiceTalk }) {
        auto args = makeArgs(type, Peer(true).port());
        if (type == SendRtpArgs::kUdpActive) {
            // 超过域名的长度限制，解析会立即失败
            // It exceeds the length limit of a domain name, so the resolution fails at once
            args.dst_url = string(300, 'a');
        }
        source->poller()->sync([&]() { result = source->startAsync(args); });
        result->check(Err_other, "type=" + to_string((int)type));
        check_left("type=" + to_string((int)type));
    }

    for (auto type : { SendRtpArgs::kUdpPassive, SendRtpArgs::kTcpPassive }) {
        stopped.reset();
        auto args = makeArgs(type, 0);
        args.close_delay_ms = 10;
        source->startSend(args);
        waitFor([&]() { return stopped.count() > 0; }, "the timeout is not reported, type=" + to_string((int)type));
        check_left("timeout, type=" + to_string((int)type));
    }
    if (stopped.count() != 1) {
        throw runtime_error("the timeout should be reported once");
    }

    // 连接期间归属线程变更，新的归属线程繁忙，因此失败后稍晚才移除，期间不算有人观看
    // The owning thread changes while connecting, and the new one is busy, so the sender is removed some time after the failure. It does not count as a viewer
    // until then
    promise<void> unblock;
    auto unblocked = unblock.get_future().share();
    auto poller = source->poller();
    auto other = getOtherPoller(poller);
    other->async([unblocked]() { unblocked.wait(); });
    poller->sync([&]() {
        result = source->startAsync(makeArgs(SendRtpArgs::kTcpActive, Peer(true).port()));
        source->setPoller(other);
    });
    result->check(Err_other, "the owning thread changes");
    auto readers = source->muxer().totalReaderCount();
    unblock.set_value();
    check_left("the owning thread changes");
    if (readers) {
        throw runtime_error("the failed sending is counted as a viewer");
    }
}

// 模拟推流设备，并通过同一连接接收对讲
// A device that publishes a stream and receives the voice talk by the same connection
class Device {
public:
    Device(const EventPoller::Ptr &poller, bool tcp) {
        _poller = poller;
        _tcp = tcp;
        // 录制一段ps rtp，之后重复发送
        // Record some ps rtp packets, which are sent repeatedly
        auto source = std::make_shared<LiveSource>("record");
        source->start();
        auto sock = Socket::createSocket(poller);
        if (!sock->bindUdpSock(0, "127.0.0.1", false)) {
            throw runtime_error("bind udp port failed");
        }
        atomic<size_t> count { 0 };
        std::shared_ptr<void> closer(nullptr, [&](void *) { poller->sync([&]() { sock = nullptr; }); });
        sock->setOnRead([&](Buffer::Ptr &buf, struct sockaddr *, int) {
            string packet(buf->data(), buf->size());
            if (_tcp) {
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
    }

    ~Device() { disconnect(); }

    void connect(uint16_t port) {
        auto sock = Socket::createSocket(_poller);
        if (_tcp) {
            promise<SockException> connected;
            sock->connect("127.0.0.1", port, [&](const SockException &ex) { connected.set_value(ex); });
            auto ex = connected.get_future().get();
            if (ex) {
                throw runtime_error(string("connect the device failed: ") + ex.what());
            }
        } else {
            auto addr = SockUtil::make_sockaddr("127.0.0.1", port);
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

    // 已收到的对讲包
    // The received packets of the voice talk
    vector<string> receivedPackets() {
        vector<string> ret;
        _poller->sync([&]() { ret = _received; });
        return ret;
    }

    // 新收到的对讲包的最后一个字节，没有则返回-1
    // The last byte of the newly received packets of the voice talk, -1 if there is none
    int receive() {
        int ret = -1;
        _poller->sync([&]() {
            ret = _last_byte.exchange(-1);
            _received.clear();
        });
        return ret;
    }

private:
    void onPacket(const char *data, size_t len) {
        _received.emplace_back(data, len);
        _last_byte = (uint8_t)data[len - 1];
    }

    void setSock(const Socket::Ptr &sock) {
        _sock = sock;
        _sock->setOnErr([](const SockException &) {});
        _sock->setOnRead([this](Buffer::Ptr &buf, struct sockaddr *, int) {
            if (!_tcp) {
                onPacket(buf->data(), buf->size());
                return;
            }
            _cache.append(buf->data(), buf->size());
            size_t pos = 0;
            while (_cache.size() >= pos + 2) {
                size_t len = (uint8_t)_cache[pos] << 8 | (uint8_t)_cache[pos + 1];
                if (_cache.size() < pos + 2 + len) {
                    break;
                }
                onPacket(_cache.data() + pos + 2, len);
                pos += 2 + len;
            }
            _cache.erase(0, pos);
        });
    }

private:
    bool _tcp;
    EventPoller::Ptr _poller;
    Socket::Ptr _sock;
    vector<string> _packets;
    vector<string> _received;
    string _cache;
    atomic<int> _last_byte { -1 };
};

// 先生成3个包再抛出异常的rtp打包器，代替VP8的打包器(其他测试不使用VP8)
// An rtp encoder which creates 3 packets and then throws, it replaces the one of VP8, which is not used by the other tests
class ThrowingEncoder : public RtpCodec {
public:
    // 替换不是线程安全的，因此在其他线程启动前调用
    // Replacing it is not thread-safe, so this is called before other threads are started
    static void install() {
        // 首次查找时才注册内置的打包器，因此先查找一次，否则会被其覆盖
        // The built-in encoders are only registered when one is looked up for the first time, so do this first, otherwise they would replace this one
        Factory::getTrackByCodecId(CodecVP8);
        static const CodecPlugin plugin = { []() { return CodecVP8; }, nullptr, nullptr,
                                            [](uint8_t) -> RtpCodec::Ptr { return std::make_shared<ThrowingEncoder>(); }, nullptr, nullptr, nullptr, nullptr };
        Factory::registerPlugin(plugin);
    }

    // 在flush()还是inputFrame()中抛出，以及抛出的类型
    // Whether to throw in flush() or in inputFrame(), and the type
    static bool s_in_flush;
    static bool s_length_error;

    bool inputFrame(const Frame::Ptr &frame) override {
        _data.assign(frame->data(), frame->size());
        if (!s_in_flush) {
            output();
        }
        return true;
    }

    void flush() override { output(); }

private:
    void output() {
        for (int i = 0; i < 3; ++i) {
            auto data = _data + to_string(i);
            inputRtp(getRtpInfo().makeRtp(TrackVideo, data.data(), data.size(), i == 2, 0), false);
        }
        if (s_length_error) {
            throw std::length_error("test");
        }
        throw runtime_error("test");
    }

private:
    string _data;
};

bool ThrowingEncoder::s_in_flush = false;
bool ThrowingEncoder::s_length_error = false;

void testTalk(bool tcp) {
    string name = tcp ? "talk, tcp" : "talk, udp";
    // 收流、对讲源流、设备各使用一个线程
    // The receiving, the source of the voice talk and the device use one thread each
    vector<EventPoller::Ptr> pollers;
    EventPollerPool::Instance().for_each([&](const TaskExecutor::Ptr &executor) { pollers.emplace_back(static_pointer_cast<EventPoller>(executor)); });
    auto recv_poller = pollers[0];
    auto source = std::make_shared<LiveSource>();
    source->setPoller(pollers[1]);
    source->start();

    auto server = std::make_shared<RtpServer>();
    std::exception_ptr start_ex;
    recv_poller->sync([&]() {
        try {
            // 端口不能共用，否则设备的包可能被其他进程收走
            // The port must not be shared, otherwise the packets of the device may be received by another process
            server->start(0, "127.0.0.1", MediaTuple { DEFAULT_VHOST, "live", "device", "" }, tcp ? RtpServer::PASSIVE : RtpServer::NONE, false);
        } catch (...) {
            start_ex = std::current_exception();
        }
    });
    if (start_ex) {
        std::rethrow_exception(start_ex);
    }
    Device device(pollers[2], tcp);
    StoppedCounter stopped;

    // 返回设备当前连接的收流socket
    // Return the receiving socket of the current connection of the device
    Socket::Ptr sock;
    auto connect = [&]() {
        auto old = std::move(sock);
        device.connect(server->getPort());
        waitFor([&]() {
            device.send();
            auto src = MediaSource::find(DEFAULT_VHOST, "live", "device");
            bool online = false;
            recv_poller->sync([&]() {
                auto process = src ? src->getRtpProcess() : nullptr;
                sock = process ? process->getSock() : nullptr;
                online = sock && sock->alive() && (!tcp || sock != old);
            });
            return online;
        }, "the device is not online, " + name);
    };
    connect();

    SendRtpArgs args;
    args.con_type = SendRtpArgs::kVoiceTalk;
    args.ssrc = "3";
    args.recv_stream_vhost = DEFAULT_VHOST;
    args.recv_stream_app = "live";
    args.recv_stream_id = "device";
    // 对讲不支持，应打印警告并忽略
    // Not supported by the voice talk, it should be ignored with a warning
    args.enable_origin_recv_limit = true;

    {
        auto other = std::make_shared<LiveSource>("other");
        other->setPoller(pollers[1]);
        other->start();
        checkStopAtOnce(*other, args, [](uint16_t) {}, [&]() { return device.receive(); });

        // 与收流在同一线程时立即开始对讲，之后输入的帧都应发送，虽然缓存里只有最后一个gop
        // The voice talk starts at once if it is in the same thread as the receiving. All frames input after that should be sent, although only the last
        // gop is in the cache
        other = std::make_shared<LiveSource>("other");
        other->setPoller(recv_poller);
        other->start();
        other->startAndInput(args, kFrameCount)->check(Err_success, name);
        waitFor([&]() { return device.received(other->lastIndex(1)); }, "the voice talk in the same thread is not received, " + name);
        if (device.receivedPackets().size() != kFrameCount - 1) {
            throw runtime_error("the first frames after the start are not sent, " + name);
        }
        other->stopSend(args.ssrc);
        device.receive();
    }

    // 对讲不能占用收流socket的回调；被替换后token会释放
    // The voice talk must not occupy the callback of the receiving socket; the token is released if it is replaced
    auto token = std::make_shared<int>(0);
    weak_ptr<int> weak_token = token;
    recv_poller->sync([&]() { sock->setOnFlush([token]() { return true; }); });
    token = nullptr;

    // 收流线程繁忙时，对讲等到该线程空闲后才开始
    // If the receiving thread is busy, the voice talk only starts after it is idle
    auto busy = std::make_shared<atomic<bool>>(true);
    recv_poller->async([busy]() {
        this_thread::sleep_for(chrono::milliseconds(100));
        *busy = false;
    }, false);
    s_logs->clear();
    source->startSend(args);
    if (*busy) {
        throw runtime_error("the receiving socket is accessed in another thread when the sending starts, " + name);
    }
    if (weak_token.expired()) {
        throw runtime_error("the callback of the receiving socket is occupied, " + name);
    }
    waitFor([&]() { return s_logs->find("enable_origin_recv_limit").size() == 1; }, "no warning for the unsupported option, " + name);

    // 一起发送的包使用同一个回调，每次都更换它，以统计发送的次数
    // The packets which are sent together use the same callback, it is replaced each time to count how often data is sent
    atomic<bool> in_sock_thread { true };
    atomic<size_t> packet_count { 0 };
    atomic<int> send_count { 0 };
    function<void()> count_send = [&]() {
        auto counted = std::make_shared<bool>(false);
        sock->setOnSendResult([&, counted](const Buffer::Ptr &, bool) {
            ++packet_count;
            if (!*counted) {
                *counted = true;
                ++send_count;
                count_send();
            }
            if (!recv_poller->isCurrentThread()) {
                in_sock_thread = false;
            }
        });
    };
    std::shared_ptr<void> counting(nullptr, [&](void *) { recv_poller->sync([&]() { sock->setOnSendResult(nullptr); }); });
    recv_poller->sync(count_send);
    for (int i = 0; i < kFrameCount; ++i) {
        device.send();
        source->input(1);
    }
    // 文件读完时收流线程繁忙，最后一帧仍应发送
    // The last frame should still be sent if the receiving thread is busy when a file is read to the end
    recv_poller->async([]() { this_thread::sleep_for(chrono::milliseconds(100)); }, false);
    source->endSend(args.ssrc);
    waitFor([&]() { return device.received(source->lastIndex()); }, "the last frame is not received, " + name);

    counting = nullptr;
    if (!in_sock_thread) {
        throw runtime_error("the voice talk is not sent in the thread of the receiving socket, " + name);
    }
    // 一帧有多个包时，只切换一次线程；内容与顺序不变
    // If a frame has several packets, the thread is only switched once; the content and the order do not change
    if (send_count != kFrameCount || packet_count < 2 * kFrameCount) {
        throw runtime_error(to_string(kFrameCount) + " frames are sent in " + to_string(send_count) + " parts, " + name);
    }
    vector<string> packets;
    waitFor([&]() { return (packets = device.receivedPackets()).size() >= packet_count; }, "some packets are not received, " + name);
    string content;
    for (size_t i = 0; i < packets.size(); ++i) {
        auto seq = [&](size_t index) { return (uint16_t)((uint8_t)packets[index][2] << 8 | (uint8_t)packets[index][3]); };
        if (i && seq(i) != (uint16_t)(seq(i - 1) + 1)) {
            throw runtime_error("the packets are not in order, " + name);
        }
        content.append(packets[i], RtpPacket::kRtpHeaderSize, string::npos);
    }
    size_t pos = 0;
    for (int i = kFrameCount; i > 0; --i) {
        string frame(3000, (char)source->lastIndex(i - 1));
        pos = content.find(frame, pos);
        if (pos == string::npos) {
            throw runtime_error("a frame is incomplete, " + name);
        }
        pos += frame.size();
    }
    if (stopped.count()) {
        throw runtime_error("the sending is reported as interrupted when it is stopped, " + name);
    }
    if (!tcp) {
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

        // webrtc对讲在连接前就输入帧，因此连接状态只能在发送者的线程变更
        // The WebRTC voice talk inputs frames before the connection, so the state of the connection can only be changed in the thread of the sender
        auto sender = std::make_shared<RtpSender>(source->poller());
        bool connected = false;
        source->poller()->sync([&]() {
            args.data_type = SendRtpArgs::kRtpES;
            sender->startSend(source->muxer(), args, [](uint16_t, const SockException &) {});
            recv_poller->sync([]() {});
            connected = sender->inputFrame(Factory::getFrameFromPtr(CodecH264, "\x00\x00\x00\x01\x65\x88", 6, 0, 0));
        });
        if (connected) {
            throw runtime_error("the state of the connection is changed in another thread, " + name);
        }

        // 打包时抛出异常，已生成的包应立即发送，不能等到下一帧；std::length_error只丢弃该帧，其他异常应继续抛出
        // If an exception is thrown while packing, the packets which are already created should be sent at once, not with the next frame. For
        // std::length_error only this frame is skipped, any other exception should be passed on
        source->poller()->sync([&]() { sender->addTrack(std::make_shared<VideoTrackImp>(CodecVP8, 1280, 720, 25)); });
        for (int i = 0; i < 4; ++i) {
            auto in_flush = ThrowingEncoder::s_in_flush = i & 1;
            auto length_error = ThrowingEncoder::s_length_error = i & 2;
            auto data = string(length_error ? "length_error" : "exception") + (in_flush ? " in flush" : " in inputFrame");
            bool thrown = false;
            source->poller()->sync([&]() {
                try {
                    sender->inputFrame(std::make_shared<FrameFromPtr>(CodecVP8, (char *)data.data(), data.size(), 0));
                    if (in_flush) {
                        sender->flush();
                    }
                } catch (const std::exception &) {
                    thrown = true;
                }
            });
            if (thrown == length_error) {
                throw runtime_error(data + (thrown ? " should not be passed on, " : " should be passed on, ") + name);
            }
            waitFor([&]() {
                // 之前的包可能较晚收到，因此按内容查找
                // Earlier packets may be received late, so look for the content
                vector<string> received;
                for (auto &packet : device.receivedPackets()) {
                    if (packet.compare(RtpPacket::kRtpHeaderSize, data.size(), data) == 0) {
                        received.emplace_back(packet.substr(RtpPacket::kRtpHeaderSize));
                    }
                }
                return received == vector<string> { data + "0", data + "1", data + "2" };
            }, "the packets created before the exception are not received, " + data + ", " + name);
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
    source->endSend(args.ssrc);
    waitFor([&]() { return device.received(source->lastIndex()); }, "the last frame is not received by a slow device, " + name);

    // 同时收流、对讲，并轮流由设备断开、停止对讲、两者同时进行，然后设备重连
    // Receive the stream and send the voice talk at the same time, and in turn the device disconnects, the voice talk is stopped, or both at the same time. Then
    // the device reconnects
    for (int i = 0; i < 6; ++i) {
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
                waitFor([&]() { return device.received(source->lastIndex(1)); }, "the frames before the stop are not received, " + name);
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

    // 停止对讲时仍有包在排队，收流断开后才轮到它们，此时已用相同ssrc重新开始发送，或源流已销毁
    // Some packets are still queued when the voice talk is stopped. It is only their turn after the receiving is disconnected, and by then the sending has been
    // restarted with the same ssrc, or the source has been destroyed
    atomic<int> last_byte { -1 };
    auto receiver = Socket::createSocket(source->poller());
    if (!receiver->bindUdpSock(0, "127.0.0.1", false)) {
        throw runtime_error("bind udp port failed");
    }
    receiver->setOnRead([&](Buffer::Ptr &buf, struct sockaddr *, int) { last_byte = (uint8_t)buf->data()[buf->size() - 1]; });
    std::shared_ptr<void> closer(nullptr, [&](void *) { source->poller()->sync([&]() { receiver = nullptr; }); });
    auto restarted = args;
    restarted.con_type = SendRtpArgs::kUdpActive;
    restarted.dst_url = "127.0.0.1";
    restarted.dst_port = receiver->get_local_port();
    for (auto destroyed : { false, true }) {
        stopped.reset();
        s_logs->clear();
        source->startSend(args);
        promise<void> unblock;
        auto unblocked = unblock.get_future().share();
        recv_poller->async([sock, unblocked]() {
            unblocked.wait();
            sock->emitErr(SockException(Err_eof, "end of file"));
        }, false);
        source->input(kFrameCount);
        if (destroyed) {
            source->finish();
        } else {
            source->stopSend(args.ssrc);
            source->startSend(restarted);
        }
        unblock.set_value();
        waitFor([&]() { return !s_logs->find("send rtp connection lost").empty(); }, "the queued packets do not find the disconnection, " + name);
        source->poller()->sync([]() {});
        source->poller()->sync([]() {});
        if (stopped.count()) {
            throw runtime_error("the disconnection is reported after the sending has been stopped or destroyed, " + name);
        }
        if (!destroyed) {
            source->input(kFrameCount);
            waitFor([&]() { return last_byte == source->lastIndex(1); }, "the restarted sending is stopped by the previous one, " + name);
            connect();
        }
    }

    // 等待连接释放，否则可能在程序退出时才析构，此时其使用的静态变量已释放
    // Wait until the connection is released, otherwise it may only be destroyed while the program exits, when the static variables used by it have been
    // released
    weak_ptr<Socket> weak_sock = sock;
    sock = nullptr;
    server = nullptr;
    device.disconnect();
    waitFor([&]() { return weak_sock.expired(); }, "the connection is not released, " + name);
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
    // 对讲需要三个线程，默认的个数在单核机器上只有一个
    // Three threads are needed for the voice talk, by default there is only one on a machine with a single core
    EventPollerPool::setPoolSize(3);
    mINI::Instance()[Protocol::kEnableHls] = 0;
    mINI::Instance()[Protocol::kEnableMP4] = 0;
    // 无需等待音频
    // It is not necessary to wait for the audio
    mINI::Instance()[General::kWaitAddTrackMS] = 100;
    ThrowingEncoder::install();
    try {
        testSwitch();
        for (auto mode : { PauseMode::kStop, PauseMode::kOwnerChanged, PauseMode::kSourceDestroyed, PauseMode::kPausedByOthers }) {
            testPause(mode);
        }
        testFinishInOtherThread();
        testMultiSend(0);
        testMultiSend(1);
        testDisconnectAfterOwnerChanged();
        for (auto type : { SendRtpArgs::kUdpActive, SendRtpArgs::kTcpActive, SendRtpArgs::kUdpPassive, SendRtpArgs::kTcpPassive }) {
            testStopAtOnce(type);
        }
        testStopWhileConnecting();
        testReplace();
        testDisconnectAfterDestroyed();
        testStartFailed();
        testTalk(false);
        testTalk(true);
    } catch (const std::exception &ex) {
        cerr << "test_rtp_sender failed: " << ex.what() << endl;
        // 其他线程可能仍在运行并使用静态变量，因此直接退出，不析构它们
        // Other threads may still be running and use the static variables, so exit directly without destroying them
        std::_Exit(1);
    }
#endif // defined(ENABLE_RTPPROXY)
    cout << "test_rtp_sender passed" << endl;
    return 0;
}
