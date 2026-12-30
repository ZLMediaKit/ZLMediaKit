/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

// rtp发送者缓存的最后一帧的回归用例
// 覆盖:
// 1. 重置track或停止发送时不发送缓存的最后一帧，否则会插入到以相同ssrc发送的其他源流中间；停止时也不抛出异常。
// 2. 在其他线程读完文件并销毁源流时，发送者仍须发送最后一帧。
// 3. 语音对讲停止发送、读完文件或销毁源流时，仍须发送最后一帧；以裸流发送时，只在读完文件时发送。
// 4. 读完文件后立即停止发送时，尚未发送的帧不能在停止后再发送。
// Regression test for the last frame cached by a rtp sender:
// 1. It is not sent when the tracks are reset or the sending is stopped, otherwise it is inserted into another source sent with the same ssrc; and no
//    exception is thrown when it is stopped.
// 2. It must still be sent if the file is read to the end and the source is destroyed in another thread than the one of the sender.
// 3. For the voice talk it must still be sent when the sending is stopped, a file is read to the end or the source is destroyed; for raw streams it is
//    only sent when a file is read to the end.
// 4. If the sending is stopped right after a file is read to the end, the frames that have not been sent yet must not be sent after it is stopped.

#include <atomic>
#include <chrono>
#include <cstdlib>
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
#include "Rtp/RtpProcess.h"
#include "Rtp/RtpSender.h"
#include "Rtp/RtpServer.h"
#include "Util/NoticeCenter.h"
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

// 记录警告日志
// Records the warnings in the log
class LogRecorder : public LogChannel {
public:
    LogRecorder() : LogChannel("LogRecorder", LWarn) {}

    void write(const Logger &, const LogContextPtr &ctx) override {
        if (ctx->_level >= LWarn) {
            lock_guard<mutex> lck(_mtx);
            _logs += ctx->str() + "\n";
        }
    }

    bool contains(const string &content) {
        lock_guard<mutex> lck(_mtx);
        return _logs.find(content) != string::npos;
    }

private:
    mutex _mtx;
    string _logs;
};

// 只有视频的直播源，每帧内容为帧序号
// A live source with only video, each frame is filled with its index
class LiveSource : public MediaSourceEvent, public std::enable_shared_from_this<LiveSource> {
public:
    LiveSource(const string &stream) {
        ProtocolOption option;
        option.enable_hls = option.enable_hls_fmp4 = option.enable_mp4 = option.enable_rtmp = option.enable_ts = option.enable_fmp4 = false;
        option.enable_rtsp = true;
        option.add_mute_audio = false;
        // 不修改时间戳
        // Do not modify the timestamps
        option.modify_stamp = 0;
        _muxer = std::make_shared<MultiMediaSourceMuxer>(MediaTuple { DEFAULT_VHOST, "live", stream, "" }, 0.0f, option);
        _poller = _muxer->getOwnerPoller(MediaSource::NullMediaSource());
    }

    ~LiveSource() override {
        _poller->sync([&]() { _muxer = nullptr; });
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

    void input(int count) {
        _poller->sync([&]() {
            for (int i = 0; i < count; ++i) {
                inputFrame();
            }
        });
        // 帧是异步分发给发送者的，等待其完成
        // The frames are dispatched to the senders asynchronously, wait for it
        _poller->sync([]() {});
    }

    void startSend(const SendRtpArgs &args) {
        // 超时后回调才执行时，本函数已返回
        // If the callback is only executed after the timeout, this function has returned
        auto result = std::make_shared<promise<SockException>>();
        _poller->sync([&]() { _muxer->startSendRtp(args, [result](uint16_t, const SockException &ex) { result->set_value(ex); }); });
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
        _poller->sync([&]() { ret = _muxer->stopSendRtp(ssrc); });
        return ret;
    }

    // 重置track，例如拉流重连后编码变化
    // Reset the tracks, for example the codec changes after the pulling is reconnected
    void resetTracks() {
        _poller->sync([&]() { _muxer->resetTracks(); });
    }

    // 文件读完：输入最后一帧后立即销毁
    // A file is read to the end: it is destroyed right after the last frame is input
    void finish() {
        _poller->sync([&]() {
            inputFrame();
            _muxer->flush();
            _muxer = nullptr;
        });
    }

    // 文件读完后立即停止发送
    // The sending is stopped right after a file is read to the end
    bool finishAndStop(const string &ssrc) {
        bool ret = false;
        _poller->sync([&]() {
            for (int i = 0; i < 4; ++i) {
                inputFrame();
            }
            _muxer->flush();
            ret = _muxer->stopSendRtp(ssrc);
        });
        return ret;
    }

    // 源流以其他方式结束
    // The source ends in another way
    void destroy() {
        _poller->sync([&]() { _muxer = nullptr; });
    }

    const EventPoller::Ptr &poller() const { return _poller; }
    // 变更归属线程，例如推流断开后在其他线程重连
    // Change the owning thread, for example the pusher reconnects in another thread
    void setPoller(const EventPoller::Ptr &poller) { _poller = poller; }

    // 最后一帧(或其之前若干帧)的内容
    // The content of the last frame (or some frames before it)
    int lastByte(int before = 0) const { return 0x80 + _index - 1 - before; }

private:
    EventPoller::Ptr getOwnerPoller(MediaSource &) override { return _poller; }

    void inputFrame() {
        // 仅首帧为关键帧
        // Only the first frame is a key frame
        string data(_index ? "\x00\x00\x00\x01\x41" : "\x00\x00\x00\x01\x65", 5);
        data.append(3000, (char)(0x80 + _index));
        auto frame = Factory::getFrameFromPtr(CodecH264, data.data(), data.size(), _index * 40, _index * 40);
        frame->setIndex(_track->getIndex());
        _muxer->inputFrame(frame);
        ++_index;
    }

private:
    int _index = 0;
    Track::Ptr _track;
    EventPoller::Ptr _poller;
    MultiMediaSourceMuxer::Ptr _muxer;
};

// 接收rtp，记录每个包与来源端口
// Receives rtp, and records each packet and its source port
class Receiver {
public:
    Receiver(const EventPoller::Ptr &poller) {
        _sock = Socket::createSocket(poller);
        // 端口不能共用，否则可能与其他进程分到同一个端口
        // The port must not be shared, otherwise the same one may be allocated to another process
        if (!_sock->bindUdpSock(0, "127.0.0.1", false)) {
            throw runtime_error("bind udp port failed");
        }
        _sock->setOnRead([this](Buffer::Ptr &buf, struct sockaddr *addr, int) {
            lock_guard<mutex> lck(_mtx);
            _packets.emplace_back(SockUtil::inet_port(addr), string(buf->data(), buf->size()));
        });
    }

    ~Receiver() {
        _sock->getPoller()->sync([this]() { _sock = nullptr; });
    }

    SendRtpArgs makeArgs() const {
        SendRtpArgs args;
        args.ssrc = "1";
        args.dst_url = "127.0.0.1";
        args.dst_port = _sock->get_local_port();
        return args;
    }

    vector<pair<uint16_t, string>> packets() {
        lock_guard<mutex> lck(_mtx);
        return _packets;
    }

    void waitForLastByte(int byte, const string &message) {
        waitFor([&]() {
            lock_guard<mutex> lck(_mtx);
            return !_packets.empty() && (uint8_t)_packets.back().second.back() == byte;
        }, message);
    }

    // 推流设备：从接收对讲的同一端口发送rtp
    // A device that publishes: it sends rtp by the same port on which it receives the voice talk
    void send(const vector<pair<uint16_t, string>> &packets, uint16_t port) {
        auto addr = SockUtil::make_sockaddr("127.0.0.1", port);
        for (auto &packet : packets) {
            _sock->send(packet.second, (struct sockaddr *)&addr, SockUtil::get_sock_len((struct sockaddr *)&addr));
        }
    }

private:
    mutex _mtx;
    vector<pair<uint16_t, string>> _packets;
    Socket::Ptr _sock;
};

// 发送另一个源流后，以相同ssrc发送的旧源流重置，然后停止，例如切换源流
// The old source is reset and then stopped after another one is sent with the same ssrc, for example the source is switched
void testSwitch() {
    auto old_source = std::make_shared<LiveSource>("old");
    auto source = std::make_shared<LiveSource>("test");
    old_source->start();
    source->start();
    Receiver receiver(source->poller());
    auto args = receiver.makeArgs();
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
    receiver.waitForLastByte(source->lastByte(1), "the new stream is not received");

    // 每次发送的来源端口不同
    // Each sending has a different source port
    int changed = 0;
    auto packets = receiver.packets();
    for (size_t i = 1; i < packets.size(); ++i) {
        changed += packets[i].first != packets[i - 1].first;
    }
    if (changed != 1) {
        throw runtime_error("the old stream is mixed with the new one");
    }
}

// 获取另一个线程
// Get another thread
EventPoller::Ptr getOtherPoller(const EventPoller::Ptr &poller) {
    EventPoller::Ptr ret;
    EventPollerPool::Instance().for_each([&](const TaskExecutor::Ptr &executor) {
        if (executor != poller) {
            ret = static_pointer_cast<EventPoller>(executor);
        }
    });
    return ret;
}

// 归属线程变更后读完文件并立即销毁源流，此时发送者的线程繁忙，尚未收到最后一帧
// After the owning thread has changed, the file is read to the end and the source is destroyed at once, while the thread of the sender is busy and has not
// received the last frame yet
void testFinishInOtherThread() {
    auto source = std::make_shared<LiveSource>("test");
    source->start();
    auto sender_poller = source->poller();
    auto poller = getOtherPoller(sender_poller);
    Receiver receiver(poller);
    source->startSend(receiver.makeArgs());
    source->input(kFrameCount);

    promise<void> unblock;
    auto unblocked = unblock.get_future().share();
    sender_poller->async([unblocked]() { unblocked.wait(); });
    source->setPoller(poller);
    source->finish();
    unblock.set_value();
    receiver.waitForLastByte(source->lastByte(), "the last frame is not received after the source is destroyed in another thread");
}

// 读完文件后立即停止发送，此时最后几帧尚未发送；发送者在同一线程，或在其他线程且繁忙
// The sending is stopped right after the file is read to the end, and the last frames have not been sent yet; the sender is in the same thread, or in
// another one which is busy
void testStopAfterFinish(bool other_thread) {
    auto source = std::make_shared<LiveSource>("test");
    source->start();
    auto sender_poller = source->poller();
    auto poller = getOtherPoller(sender_poller);
    Receiver receiver(poller);
    auto args = receiver.makeArgs();
    source->startSend(args);
    source->input(kFrameCount);
    receiver.waitForLastByte(source->lastByte(1), "the frames are not received before the sending is stopped");
    auto count = receiver.packets().size();

    promise<void> unblock;
    auto unblocked = unblock.get_future().share();
    if (other_thread) {
        sender_poller->async([unblocked]() { unblocked.wait(); });
        source->setPoller(poller);
    }
    auto stopped = source->finishAndStop(args.ssrc);
    unblock.set_value();
    if (!stopped) {
        throw runtime_error("the sending is not stopped after the file is read to the end");
    }
    // 等待发送者的线程执行完已有的任务，然后向自己发送一个标记，本机的udp包按发送的顺序到达
    // Wait until the thread of the sender has finished its pending tasks, and then send a mark to itself, local udp packets arrive in the order in which
    // they are sent
    sender_poller->sync([]() {});
    sender_poller->sync([]() {});
    receiver.send({ { 0, "m" } }, args.dst_port);
    receiver.waitForLastByte('m', "the mark is not received");
    if (receiver.packets().size() != count + 1) {
        throw runtime_error(string("frames are still sent after the sending is stopped, ") + (other_thread ? "in another thread" : "in the same thread"));
    }
}

// 语音对讲以各种方式结束，设备均须收到最后一帧
// The voice talk ends in each way, and the device must always receive the last frame
void testTalk() {
    // 录制一段ps rtp，由设备重复发送，直到上线
    // Record some ps rtp packets, which the device sends repeatedly until it is online
    auto source = std::make_shared<LiveSource>("record");
    source->start();
    auto poller = source->poller();
    Receiver recorder(poller);
    source->startSend(recorder.makeArgs());
    source->input(kFrameCount);
    recorder.waitForLastByte(source->lastByte(1), "record the packets");
    auto packets = recorder.packets();

    // 端口不能共用，否则设备的包可能被其他进程收走
    // The port must not be shared, otherwise the packets of the device may be received by another process
    auto server = std::make_shared<RtpServer>();
    server->start(0, "127.0.0.1", MediaTuple { DEFAULT_VHOST, "live", "device", "" }, RtpServer::NONE, false);
    Receiver device(poller);
    waitFor([&]() {
        device.send(packets, server->getPort());
        return MediaSource::find(DEFAULT_VHOST, "live", "device") != nullptr;
    }, "the device is not online");

    auto args = device.makeArgs();
    args.con_type = SendRtpArgs::kVoiceTalk;
    args.recv_stream_vhost = DEFAULT_VHOST;
    args.recv_stream_app = "live";
    args.recv_stream_id = "device";
    enum { kStop, kFinish, kDestroy };
    for (auto end : { kStop, kFinish, kDestroy }) {
        source = std::make_shared<LiveSource>("test");
        source->start();
        source->startSend(args);
        source->input(kFrameCount);
        switch (end) {
            case kStop: source->stopSend(args.ssrc); break;
            case kFinish: source->finish(); break;
            default: source->destroy(); break;
        }
        device.waitForLastByte(source->lastByte(), "the last frame of the voice talk is not received, end=" + to_string(end));
    }

    // 以裸流对讲时，发送另一个源流后再停止旧源流，旧源流的最后一帧不能插入其中
    // If the voice talk is sent as raw streams, and the old source is stopped after another one is sent, its last frame must not be inserted
    auto old_source = std::make_shared<LiveSource>("old");
    source = std::make_shared<LiveSource>("test");
    old_source->start();
    source->start();
    args.data_type = SendRtpArgs::kRtpES;
    old_source->startSend(args);
    old_source->input(kFrameCount);
    device.waitForLastByte(old_source->lastByte(1), "the old voice talk is not received");
    auto count = device.packets().size();
    source->startSend(args);
    source->input(2);
    old_source->stopSend(args.ssrc);
    source->input(2);
    device.waitForLastByte(source->lastByte(1), "the new voice talk is not received");
    packets = device.packets();
    for (auto i = count; i < packets.size(); ++i) {
        if ((uint8_t)packets[i].second.back() == old_source->lastByte()) {
            throw runtime_error("the old voice talk is mixed with the new one");
        }
    }

    // 开启合并写时，停止后仍须发送已打包的数据
    // If merging is enabled, the data which is already packed must still be sent when it is stopped
    mINI::Instance()[General::kMergeWriteMS] = 10000;
    NOTICE_EMIT(BroadcastReloadConfigArgs, Broadcast::kBroadcastReloadConfig);
    source = std::make_shared<LiveSource>("test");
    source->start();
    source->startSend(args);
    source->input(kFrameCount);
    source->stopSend(args.ssrc);
    device.waitForLastByte(source->lastByte(1), "the merged packets of the voice talk are not received after it is stopped");
}

} // namespace
#endif // defined(ENABLE_RTPPROXY)

int main() {
#if defined(ENABLE_RTPPROXY)
    auto logs = std::make_shared<LogRecorder>();
    // 日志统一由写线程输出，避免多线程同步写日志
    // The logs are written by a single thread, so that they are not written by several threads at the same time
    Logger::Instance().add(logs);
    Logger::Instance().setWriter(std::make_shared<AsyncLogWriter>());
    // 避开系统为对外连接分配的随机端口
    // Avoid the random ports that the system allocates for outgoing connections
    mINI::Instance()[RtpProxy::kPortRange] = "20000-30000";
    // 单核机器上默认只有一个线程
    // By default there is only one thread on a machine with a single core
    EventPollerPool::setPoolSize(2);
    mINI::Instance()[Protocol::kEnableHls] = 0;
    mINI::Instance()[Protocol::kEnableMP4] = 0;
    // 无需等待音频
    // It is not necessary to wait for the audio
    mINI::Instance()[General::kWaitAddTrackMS] = 100;
    try {
        testSwitch();
        testFinishInOtherThread();
        testStopAfterFinish(false);
        testStopAfterFinish(true);
        testTalk();
        // 日志按顺序写入，因此收到这一句时，之前的都已写入
        // The logs are written in order, so all the previous ones have been written when this one is received
        WarnL << "end of the test";
        waitFor([&]() { return logs->contains("end of the test"); }, "the log is not written");
        if (logs->contains("Exception occurred")) {
            throw runtime_error("an exception is thrown when the sending ends");
        }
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
