/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

// mp4点播通过rtp发送回归用例
// 覆盖: 文件读完后，最后一批数据应发送完再通知关流并销毁，不能丢失文件末尾；视频的最后一帧应在读取后立即发送，而不是等到销毁时；其间停止发送
// 或主动关流时，不再发送文件末尾；循环读取时应从头开始。
// Regression test for sending an mp4 file by rtp: after the file is read to the end, the last batch of data should be sent before the source is reported
// as closed and destroyed, and the end of the file must not be lost; the last frame of the video should be sent as soon as it is read, rather than when
// the file is destroyed; if the sending is stopped or the source is closed meanwhile, the end of the file is no longer sent; a repeated file should
// start from the beginning again.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <future>
#include <iostream>
#include <list>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "Common/config.h"
#include "Extension/Factory.h"
#include "Network/Socket.h"
#include "Record/MP4Muxer.h"
#include "Record/MP4Reader.h"
#include "Util/File.h"
#include "Util/NoticeCenter.h"
#include "Util/logger.h"
#include "ext-codec/H264.h"

using namespace std;
using namespace toolkit;
using namespace mediakit;

#if defined(ENABLE_MP4) && defined(ENABLE_RTPPROXY)
namespace {

static constexpr int kVideoFrameCount = 10;
static constexpr int kInvalidFrameCount = 30;
// 刚好为4包，因此打包时没有缓存
// It is exactly 4 packets, so nothing is cached for packing
static constexpr int kEndFrameCount = 20;

// 生成G711 mp4文件，每帧20毫秒，内容为帧序号
// Generates a G711 mp4 file, each frame is 20ms long and filled with its index
void makeMP4(const string &path, int count) {
    auto track = Factory::getTrackByCodecId(CodecG711A, 8000, 1, 16);
    MP4Muxer muxer;
    muxer.openMP4(path);
    if (!muxer.addTrack(track)) {
        throw runtime_error("add track failed");
    }
    for (int i = 0; i < count; ++i) {
        string payload(160, (char)i);
        auto frame = std::make_shared<FrameFromPtr>(CodecG711A, (char *)payload.data(), payload.size(), i * 20);
        frame->setIndex(track->getIndex());
        muxer.inputFrame(frame);
    }
    muxer.closeMP4();
}

// 生成H264 mp4文件，每帧20毫秒，最后一帧晚200毫秒，其后还有一些无法解析的数据；最后一个字节为帧序号
// Generates a H264 mp4 file, each frame is 20ms long, and the last one is 200ms later, followed by some data that cannot be parsed; the last byte is the
// index of the frame
void makeVideoMP4(const string &path) {
    static const string sps("\x67\x42\xC0\x1F\xDA\x01\x40\x16\xE8\x40\x00\x00\x03\x00\x40\x00\x00\x0F\x23\xC6\x0C\xA8", 22);
    static const string pps("\x68\xCE\x3C\x80", 4);
    auto track = std::make_shared<H264Track>(sps, pps, 0, 0);
    MP4Muxer muxer;
    muxer.openMP4(path);
    if (!muxer.addTrack(track)) {
        throw runtime_error("add track failed");
    }
    for (int i = 0; i < kVideoFrameCount + kInvalidFrameCount; ++i) {
        auto frame = FrameImp::create<H264Frame>();
        frame->_prefix_size = 4;
        // slice的第一个宏块，因此各为一帧
        // The first macroblock of the slice, so each of them is a frame
        frame->_buffer.assign(i ? "\x00\x00\x00\x01\x41\x88" : "\x00\x00\x00\x01\x65\x88", 6);
        frame->_buffer.append(string(100, 'x'));
        frame->_buffer.push_back((char)i);
        frame->_dts = frame->_pts = i * 20 + (i + 1 >= kVideoFrameCount ? 200 : 0);
        frame->setIndex(track->getIndex());
        muxer.inputFrame(frame);
    }
    muxer.flush();
    muxer.closeMP4();

    // 把其后各帧的长度改为超出范围
    // Make the length of each frame after that exceed the range
    auto data = File::loadFile(path);
    for (int i = kVideoFrameCount; i < kVideoFrameCount + kInvalidFrameCount; ++i) {
        auto pos = data.find(string(100, 'x') + (char)i);
        if (pos == string::npos) {
            throw runtime_error("frame not found in the file");
        }
        data.replace(pos - 6, 4, 4, '\xff');
    }
    File::saveFile(data, path);
}

MediaSource::Ptr findSource(const MediaTuple &tuple) {
    return MediaSource::find(RTSP_SCHEMA, tuple.vhost, tuple.app, tuple.stream);
}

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

using SendRtpArgs = MediaSourceEvent::SendRtpArgs;

// 记录收到的负载与最后一帧的序号
// Records the payloads and the index of the last frame received
class Receiver {
public:
    Receiver() {
        _sock = Socket::createSocket();
        // 端口不能共用，否则可能与其他进程分到同一个端口
        // The port must not be shared, otherwise the same one may be allocated to another process
        if (!_sock->bindUdpSock(0, "127.0.0.1", false)) {
            throw runtime_error("bind udp port failed");
        }
        _sock->setOnRead([this](Buffer::Ptr &buf, struct sockaddr *, int) {
            if (buf->size() > RtpPacket::kRtpHeaderSize) {
                lock_guard<mutex> lck(_mtx);
                _payloads.emplace_back(buf->data() + RtpPacket::kRtpHeaderSize, buf->size() - RtpPacket::kRtpHeaderSize);
                last_frame = (uint8_t)_payloads.back().back();
            } else {
                _marked = true;
            }
        });
    }

    ~Receiver() {
        _sock->getPoller()->sync([this]() { _sock = nullptr; });
    }

    void startSend(MediaSource &src, SendRtpArgs::DataType data_type, bool only_audio, uint8_t pt) {
        SendRtpArgs args;
        args.data_type = data_type;
        args.only_audio = only_audio;
        args.pt = pt;
        args.ssrc = to_string(_sock->get_local_port());
        args.dst_url = "127.0.0.1";
        args.dst_port = _sock->get_local_port();
        auto started = _started;
        src.startSendRtp(args, [started](uint16_t, const SockException &ex) { started->set_value(make_pair(ex, EventPoller::getCurrentPoller())); });
    }

    // 等待开始发送的结果，返回发送者的线程，在读取文件的后台线程时返回空；不能在发送者的线程等待
    // Wait for the result of starting the sending, and return the thread of the sender, or null if it is the background thread that reads the file; it must
    // not be waited for in the thread of the sender
    EventPoller::Ptr waitStarted() {
        auto result = _started->get_future();
        if (result.wait_for(chrono::seconds(10)) != future_status::ready) {
            throw runtime_error("timeout: start sending");
        }
        auto pr = result.get();
        if (pr.first) {
            throw runtime_error(string("start sending failed: ") + pr.first.what());
        }
        return pr.second;
    }

    vector<string> payloads() {
        lock_guard<mutex> lck(_mtx);
        return _payloads;
    }

    // 等待收到此前已发送的全部数据：向自己发送一个标记，本机的udp包按发送的顺序到达
    // Wait until all the data sent before is received: a mark is sent to itself, local udp packets arrive in the order in which they are sent
    void waitReceived() {
        auto addr = SockUtil::make_sockaddr("127.0.0.1", _sock->get_local_port());
        _marked = false;
        _sock->send("m", (struct sockaddr *)&addr, SockUtil::get_sock_len((struct sockaddr *)&addr));
        waitFor([&]() { return _marked.load(); }, "the mark is not received");
    }

    atomic<int> last_frame { -1 };

private:
    mutex _mtx;
    vector<string> _payloads;
    atomic<bool> _marked { false };
    Socket::Ptr _sock;
    using StartResult = std::pair<SockException, EventPoller::Ptr>;
    std::shared_ptr<promise<StartResult>> _started = std::make_shared<promise<StartResult>>();
};

ProtocolOption makeOption() {
    ProtocolOption option;
    option.enable_hls = option.enable_hls_fmp4 = option.enable_mp4 = option.enable_rtmp = option.enable_ts = option.enable_fmp4 = false;
    option.enable_rtsp = true;
    // 视频文件不添加静音音频
    // Do not add a mute audio to the video file
    option.add_mute_audio = false;
    return option;
}

// 离开时(包括失败时)停止读取文件，并等待读取线程执行完已有的任务，因此其访问的对象须在此之前创建。没有其他对象持有reader时，文件在该线程关闭
// When leaving, also after a failure, stop reading the file and wait until the reading thread has finished its pending tasks, so the objects accessed by it
// have to be created before this. The file is closed in that thread if the reader is not held by others
std::shared_ptr<void> stopOnExit(const MP4Reader::Ptr &reader) {
    MediaSourceEvent &event = *reader;
    auto poller = event.getOwnerPoller(MediaSource::NullMediaSource());
    std::weak_ptr<MP4Reader> weak_reader = reader;
    return std::shared_ptr<void>(nullptr, [poller, weak_reader](void *) {
        auto stopped = std::make_shared<promise<void>>();
        poller->async([weak_reader, stopped]() {
            if (auto strong_reader = weak_reader.lock()) {
                strong_reader->stopReadMP4();
            }
            stopped->set_value();
        });
        // 该线程出错时可能一直繁忙，因此最多等待10秒，否则不会报告失败的原因
        // That thread may be busy forever because of an error, so wait for up to 10 seconds, otherwise the reason of the failure is not reported
        stopped->get_future().wait_for(chrono::seconds(10));
    });
}

void testAudio(const string &path, int count) {
    makeMP4(path, count);
    // 在上线事件中或之后开始发送；前者的发送者与读取文件不在同一线程
    // The sending is started in the event of being online or after it; in the former case the sender and the reading of the file are in different threads
    // 源流可能在其他线程延后销毁，此时也会触发事件，因此由监听者持有接收者
    // The source may be destroyed later in another thread, which also triggers the event, so the receiver is held by the listener
    auto in_event = std::make_shared<Receiver>();
    Receiver after_event;
    NoticeCenter::Instance().addListener(in_event.get(), Broadcast::kBroadcastMediaChanged, [in_event](BroadcastMediaChangedArgs) {
        if (bRegist && sender.getSchema() == RTSP_SCHEMA) {
            in_event->startSend(sender, SendRtpArgs::kRtpES, true, 8);
        }
    });
    MediaTuple tuple { DEFAULT_VHOST, "live", "test", "" };
    auto reader = std::make_shared<MP4Reader>(tuple, path, makeOption());
    auto stopper = stopOnExit(reader);
    reader->startReadMP4(500);
    reader = nullptr;
    NoticeCenter::Instance().delListener(in_event.get());

    auto src = findSource(tuple);
    if (!src) {
        throw runtime_error("media source not found");
    }
    src->getOwnerPoller()->async([src, &after_event]() { after_event.startSend(*src, SendRtpArgs::kRtpES, true, 8); });
    src = nullptr;

    in_event->waitStarted();
    after_event.waitStarted();
    waitFor([&]() { return in_event->last_frame >= 0 && after_event.last_frame >= 0; }, "no rtp received");
    waitFor([&]() { return !findSource(tuple); }, "the file is not finished");

    // 最后一次读取的数据，以及打包时缓存的不足一包(100毫秒)的数据，均须收到，且中间不能缺少或重复
    // The data of the last reading, and the data cached for packing that does not fill a packet (100ms), must be received, and nothing may be missing or
    // repeated before it
    for (auto receiver : { in_event.get(), &after_event }) {
        // 接收线程可能未及时调度，因此等待
        // The receiving thread may not be scheduled in time, so wait for it
        for (int i = 0; i < 1000 && receiver->last_frame != count - 1; ++i) {
            this_thread::sleep_for(chrono::milliseconds(10));
        }
        string data;
        for (auto &payload : receiver->payloads()) {
            data += payload;
        }
        for (size_t i = 0; i < data.size(); ++i) {
            if ((uint8_t)data[i] != (uint8_t)data[0] + i / 160) {
                throw runtime_error("the received audio is not continuous");
            }
        }
        if (data.size() % 160 || (uint8_t)data.back() != count - 1) {
            throw runtime_error("the end of the file is lost, last frame: " + to_string((uint8_t)data.back()) + ", total: " + to_string(count)
                                + (receiver == in_event.get() ? ", sent in the event" : ""));
        }
    }
}

void testVideo(const string &path) {
    // 以各种格式发送；没有音频时只发送音频，结束时不能崩溃
    // Send in each format; only audio is sent but there is no audio, and it must not crash at the end
    auto es = std::make_shared<Receiver>(), ps = std::make_shared<Receiver>(), ts = std::make_shared<Receiver>(), no_audio = std::make_shared<Receiver>();
    NoticeCenter::Instance().addListener(es.get(), Broadcast::kBroadcastMediaChanged, [es, ps, ts, no_audio](BroadcastMediaChangedArgs) {
        if (bRegist && sender.getSchema() == RTSP_SCHEMA) {
            es->startSend(sender, SendRtpArgs::kRtpES, false, 96);
            ps->startSend(sender, SendRtpArgs::kRtpPS, false, 96);
            ts->startSend(sender, SendRtpArgs::kRtpTS, false, 96);
            no_audio->startSend(sender, SendRtpArgs::kRtpES, true, 8);
        }
    });
    MediaTuple tuple { DEFAULT_VHOST, "live", "test", "" };
    auto reader = std::make_shared<MP4Reader>(tuple, path, makeOption());
    // 放慢10倍，因此约1.5秒时读取最后一帧，约3.6秒时才结束
    // It is 10 times slower, so the last frame is read after about 1.5 seconds, and the file only ends after about 3.6 seconds
    MediaSourceEvent &event = *reader;
    event.speed(MediaSource::NullMediaSource(), 0.1f);
    // 在文件中间暂停，记录已读取的最后一帧的序号
    // Pause in the middle of the file, and record the index of the last frame read
    atomic<int> read_frame { -1 };
    atomic<bool> paused { false };
    reader->getDemuxer()->getTracks(false)[0]->addDelegate([&](const Frame::Ptr &frame) {
        read_frame = (uint8_t)frame->data()[frame->size() - 1];
        if (read_frame >= 5 && !paused) {
            event.pause(MediaSource::NullMediaSource(), true);
            paused = true;
        }
        return true;
    });
    auto stopper = stopOnExit(reader);
    reader->startReadMP4(100);
    reader = nullptr;
    for (auto &receiver : { es, ps, ts, no_audio }) {
        receiver->waitStarted();
    }

    // 文件中间只预读一帧，且不提前发送缓存的帧
    // In the middle of the file only one frame is read ahead, and the cached frame is not sent in advance
    waitFor([&]() { return paused.load(); }, "the file is not read");
    auto poller = findSource(tuple)->getOwnerPoller();
    poller->sync([]() {});
    waitFor([&]() { return es->last_frame == read_frame - 2; }, "wrong frames are read or sent in the middle of the file");
    // 提前发送的帧可能稍后才收到，因此再检查一次
    // A frame sent in advance may only be received a little later, so check it again
    this_thread::sleep_for(chrono::milliseconds(100));
    if (es->last_frame != read_frame - 2) {
        throw runtime_error("the cached frame is sent in advance in the middle of the file");
    }
    poller->sync([&]() { event.pause(MediaSource::NullMediaSource(), false); });

    for (auto &receiver : { es, ps, ts }) {
        waitFor([&]() { return receiver->last_frame == kVideoFrameCount - 1; },
                string("the last frame is not received, ") + (receiver == es ? "es" : receiver == ps ? "ps" : "ts"));
    }
    NoticeCenter::Instance().delListener(es.get());
    if (!findSource(tuple)) {
        throw runtime_error("the last frame is only sent at the end of the file");
    }
    waitFor([&]() { return !findSource(tuple); }, "the file is not finished");
}

// 文件已读完，但发送者的线程繁忙，尚未发送文件末尾时，以各种方式结束
// The file has been read to the end, but the thread of the sender is busy and has not sent the end of the file yet, and it ends in each way
enum class End {
    // 发送者的线程恢复后，发送完再通知关流；另一个发送者与读取文件在同一线程
    // The thread of the sender recovers, and the source is reported as closed after everything is sent; another sender is in the thread that reads the file
    kSent,
    // 只有与读取文件在同一线程的发送者
    // There is only the sender in the thread that reads the file
    kSentInSameThread,
    // 停止发送或主动关流，之后不再发送
    // The sending is stopped or the source is closed, nothing is sent after that
    kStopped,
    kClosed,
};

// 以相同名称点播，返回是否成功，返回前停止；发送者的线程可能繁忙，因此在其他线程执行
// Play the file by the same name, return whether it succeeded, and stop it before returning; the thread of the sender may be busy, so it is executed in
// another one
bool playAgain(const MediaTuple &tuple, const string &path, const EventPoller::Ptr &sender_poller) {
    TaskExecutor::Ptr poller;
    EventPollerPool::Instance().for_each([&](const TaskExecutor::Ptr &executor) {
        if (executor != sender_poller) {
            poller = executor;
        }
    });
    auto ret = false;
    poller->sync([&]() {
        try {
            auto reader = std::make_shared<MP4Reader>(tuple, path, makeOption());
            auto stopper = stopOnExit(reader);
            reader->startReadMP4(100);
            ret = findSource(tuple) != nullptr;
        } catch (const std::exception &) {
            // 已存在相同名称的源流
            // A source with the same name already exists
        }
    });
    // 等待其排入的任务执行完
    // Wait for the tasks queued by it
    poller->sync([]() {});
    return ret;
}

void testEnd(const string &path, End end) {
    auto same_thread = end == End::kSentInSameThread;
    auto wait_sent = end != End::kStopped && end != End::kClosed;
    auto name = ", end=" + to_string((int)end);
    MediaTuple tuple { DEFAULT_VHOST, "live", "test", "" };
    // 前者在上线事件中开始发送，因此与读取文件不在同一线程
    // The sending of the former is started in the event of being online, so it is not in the thread that reads the file
    auto in_event = std::make_shared<Receiver>(), after_event = std::make_shared<Receiver>();
    std::list<std::shared_ptr<Receiver>> receivers;
    if (!same_thread) {
        receivers.emplace_back(in_event);
    }
    if (wait_sent) {
        receivers.emplace_back(after_event);
    }
    auto closed = std::make_shared<atomic<int>>(0);
    auto all_sent = std::make_shared<atomic<bool>>(false);
    auto close_thread = std::make_shared<std::thread::id>();
    NoticeCenter::Instance().addListener(in_event.get(), Broadcast::kBroadcastMediaChanged, [=](BroadcastMediaChangedArgs) {
        if (sender.getSchema() != RTSP_SCHEMA) {
            return;
        }
        if (bRegist) {
            if (!same_thread) {
                in_event->startSend(sender, SendRtpArgs::kRtpES, true, 8);
            }
            return;
        }
        // 通知关流时，文件末尾须已发送。在此等待其到达，读取线程因此不能再发送；接收在其他线程
        // The end of the file must already be sent when the source is reported as closed. Wait here for its arrival, so the reading thread cannot send it
        // anymore; it is received in another thread
        for (int i = 0; wait_sent && !*all_sent && i < 1000; ++i) {
            *all_sent = std::all_of(receivers.begin(), receivers.end(), [](const std::shared_ptr<Receiver> &receiver) {
                return receiver->last_frame == kEndFrameCount - 1;
            });
            this_thread::sleep_for(chrono::milliseconds(10));
        }
        *close_thread = this_thread::get_id();
        ++*closed;
    });
    auto del_listener = std::shared_ptr<void>(nullptr, [in_event](void *) { NoticeCenter::Instance().delListener(in_event.get()); });

    auto reader = std::make_shared<MP4Reader>(tuple, path, makeOption());
    MediaSourceEvent &event = *reader;
    auto poller = event.getOwnerPoller(MediaSource::NullMediaSource());
    auto stopper = stopOnExit(reader);
    // 音频文件无需读取即可上线，开始发送后才读取
    // An audio file is online without reading it, and it is only read after the sending is started
    event.pause(MediaSource::NullMediaSource(), true);
    reader->startReadMP4(100);
    auto src = findSource(tuple);
    if (!src) {
        throw runtime_error("media source not found" + name);
    }
    std::weak_ptr<MultiMediaSourceMuxer> muxer = src->getMuxer();
    src = nullptr;
    if (wait_sent) {
        poller->sync([&]() { after_event->startSend(*findSource(tuple), SendRtpArgs::kRtpES, true, 8); });
    }
    auto sender_poller = poller;
    for (auto &receiver : receivers) {
        auto started_poller = receiver->waitStarted();
        if (!started_poller != (receiver == after_event)) {
            throw runtime_error("the sender is in a wrong thread" + name);
        }
        if (started_poller) {
            sender_poller = started_poller;
        }
        // 回调之后才登记发送者
        // The sender is registered after the callback
        sender_poller->sync([]() {});
        poller->sync([]() {});
    }

    auto unblock = std::make_shared<promise<void>>();
    auto unblocker = std::shared_ptr<void>(nullptr, [unblock](void *) { unblock->set_value(); });
    if (!same_thread) {
        sender_poller->async([unblock]() { unblock->get_future().wait(); });
    }
    // 10倍速，因此一次读完
    // It is 10 times faster, so it is read to the end at once
    poller->sync([&]() { event.speed(MediaSource::NullMediaSource(), 10.0f); });
    // 读完后reader释放自身，然后等待其排入的任务执行完
    // The reader releases itself after the file is read, and then wait for the tasks queued by it
    std::weak_ptr<MP4Reader> weak_reader = reader;
    reader = nullptr;
    waitFor([&]() { return weak_reader.expired(); }, "the file is not read" + name);
    poller->sync([]() {});
    poller->sync([]() {});

    if (!same_thread) {
        if (*closed) {
            throw runtime_error("the source is closed before the end of the file is sent" + name);
        }
        // 已不再读取文件，因此不能再控制播放；关流前不能以相同名称点播
        // The file is not read any more, so the playing can no longer be controlled; it cannot be played by the same name before the source is closed
        auto controlled = false;
        poller->sync([&]() {
            auto src = findSource(tuple);
            controlled = src->seekTo(0) || src->pause(true) || src->speed(1.0f);
        });
        if (controlled) {
            throw runtime_error("the playing is controlled after the file is read to the end" + name);
        }
        if (playAgain(tuple, path, sender_poller)) {
            throw runtime_error("the file is played by the same name before the source is closed" + name);
        }
    }
    poller->sync([&]() {
        switch (end) {
            case End::kStopped: findSource(tuple)->stopSendRtp(""); break;
            case End::kClosed: findSource(tuple)->close(true); break;
            default: break;
        }
    });
    if (end == End::kClosed && !*closed) {
        throw runtime_error("the source is not closed at once" + name);
    }
    auto closed_in_time = std::make_shared<atomic<bool>>(true);
    if (end == End::kStopped) {
        // 发送者的线程之后仍然繁忙时，关流也不能再延后
        // The source must not be closed later because the thread of the sender is still busy with something else after that
        sender_poller->async([closed, closed_in_time]() {
            for (int i = 0; !*closed && i < 1000; ++i) {
                this_thread::sleep_for(chrono::milliseconds(10));
            }
            *closed_in_time = *closed != 0;
        });
    }
    unblocker = nullptr;

    waitFor([&]() { return muxer.expired(); }, "the source is not destroyed" + name);
    sender_poller->sync([]() {});
    poller->sync([]() {});
    if (*closed != 1) {
        throw runtime_error("the source is reported as closed " + to_string(*closed) + " times" + name);
    }
    if (!*closed_in_time) {
        throw runtime_error("the source is only closed after other tasks of the sender's thread" + name);
    }
    if (*close_thread != poller->getThreadId()) {
        throw runtime_error("the source is closed in a wrong thread" + name);
    }
    if (wait_sent && !*all_sent) {
        throw runtime_error("the source is reported as closed before the end of the file is sent" + name);
    }
    if (!wait_sent) {
        in_event->waitReceived();
        if (!in_event->payloads().empty()) {
            throw runtime_error("the end of the file is still sent after it is stopped" + name);
        }
    }

    // 关流后能以相同名称点播
    // It can be played by the same name after the source is closed
    del_listener = nullptr;
    if (!playAgain(tuple, path, sender_poller)) {
        throw runtime_error("the file cannot be played by the same name after the source is closed" + name);
    }
}

// 没有rtp发送者时，直接读取帧的对象(例如事件录制)也须收到文件末尾
// Without a rtp sender, those who read the frames directly, for example the event recording, must also receive the end of the file
void testFrameReader(const string &path) {
    MediaTuple tuple { DEFAULT_VHOST, "live", "test", "" };
    auto last_frame = std::make_shared<atomic<int>>(-1);
    auto reader = std::make_shared<MP4Reader>(tuple, path, makeOption());
    MediaSourceEvent &event = *reader;
    auto poller = event.getOwnerPoller(MediaSource::NullMediaSource());
    auto stopper = stopOnExit(reader);
    event.pause(MediaSource::NullMediaSource(), true);
    reader->startReadMP4(100);
    MultiMediaSourceMuxer::RingType::RingReader::Ptr frame_reader;
    poller->sync([&]() {
        frame_reader = findSource(tuple)->getMuxer()->getFrameReader();
        frame_reader->setReadCB([last_frame](const Frame::Ptr &frame) { *last_frame = (uint8_t)frame->data()[frame->size() - 1]; });
        event.speed(MediaSource::NullMediaSource(), 10.0f);
    });
    reader = nullptr;
    waitFor([&]() { return !findSource(tuple); }, "the file is not finished");
    poller->sync([&]() { frame_reader = nullptr; });
    if (*last_frame != kEndFrameCount - 1) {
        throw runtime_error("the end of the file is not received by the frame reader, last frame: " + to_string(*last_frame));
    }
}

// 循环读取时，读完后应从头开始，而不是关闭
// If the file is repeated, it should start from the beginning after it is read to the end, instead of being closed
void testRepeat(const string &path) {
    Receiver receiver;
    MediaTuple tuple { DEFAULT_VHOST, "live", "test", "" };
    auto reader = std::make_shared<MP4Reader>(tuple, path, makeOption());
    auto stopper = stopOnExit(reader);
    reader->startReadMP4(10, true, true);
    reader = nullptr;
    MediaSource::Ptr src;
    waitFor([&]() { return (src = findSource(tuple)) != nullptr; }, "media source not found");
    src->getOwnerPoller()->sync([&]() { receiver.startSend(*src, SendRtpArgs::kRtpPS, false, 96); });
    src = nullptr;
    receiver.waitStarted();

    waitFor([&]() { return receiver.last_frame == kVideoFrameCount - 1; }, "the last frame is not received");
    waitFor([&]() { return receiver.last_frame < kVideoFrameCount - 1; }, "the file is not repeated");
    waitFor([&]() { return receiver.last_frame == kVideoFrameCount - 1; }, "the last frame is not received after the file is repeated");
}

// 循环读取音频时，读完后不能单独发送不足一包的数据
// If an audio file is repeated, the data that does not fill a packet must not be sent separately after it is read to the end
void testRepeatAudio(const string &path) {
    static constexpr int kCount = 23;
    makeMP4(path, kCount);
    Receiver receiver;
    MediaTuple tuple { DEFAULT_VHOST, "live", "test", "" };
    auto reader = std::make_shared<MP4Reader>(tuple, path, makeOption());
    auto stopper = stopOnExit(reader);
    reader->startReadMP4(10, true, true);
    reader = nullptr;
    auto src = findSource(tuple);
    if (!src) {
        throw runtime_error("media source not found");
    }
    src->getOwnerPoller()->sync([&]() { receiver.startSend(*src, SendRtpArgs::kRtpES, true, 8); });
    src = nullptr;
    receiver.waitStarted();

    waitFor([&]() { return receiver.payloads().size() > 3 * kCount / 5; }, "the audio file is not repeated");
    for (auto &payload : receiver.payloads()) {
        if (payload.size() != 800) {
            throw runtime_error("a packet that is not full is sent when the audio file is repeated");
        }
    }
}

// 流名为空时只解复用，读完后也应正常销毁
// It only demuxes if the stream name is empty, and it should also be destroyed normally after reading to the end
void testWithoutStream(const string &path) {
    auto reader = std::make_shared<MP4Reader>(MediaTuple { DEFAULT_VHOST, "live", "", "" }, path);
    reader->startReadMP4(10);
    std::weak_ptr<MP4Reader> weak_reader = reader;
    reader = nullptr;
    waitFor([&]() { return weak_reader.expired(); }, "the reader without a stream is not destroyed");
}

} // namespace
#endif // defined(ENABLE_MP4) && defined(ENABLE_RTPPROXY)

int main() {
    Logger::Instance().setWriter(std::make_shared<AsyncLogWriter>());
#if defined(ENABLE_MP4) && defined(ENABLE_RTPPROXY)
    // 日志统一由写线程输出，避免多线程同步写日志
    // The logs are written by a single thread, so that they are not written by several threads at the same time
    Logger::Instance().setWriter(std::make_shared<AsyncLogWriter>());
    // 避开系统为对外连接分配的随机端口
    // Avoid the random ports that the system allocates for outgoing connections
    mINI::Instance()[RtpProxy::kPortRange] = "20000-30000";
    // 单核机器上默认只有一个线程
    // By default there is only one thread on a machine with a single core
    EventPollerPool::setPoolSize(2);
    auto path = exeDir() + "test_mp4_send_rtp_tail.mp4";
    int ret = 0;
    try {
        // 每包100毫秒，读完时缓存60毫秒与20毫秒
        // Each packet is 100ms long, and 60ms and 20ms are cached at the end
        testAudio(path, 143);
        testAudio(path, 126);
        testRepeatAudio(path);
        makeMP4(path, kEndFrameCount);
        for (auto end : { End::kSent, End::kSentInSameThread, End::kStopped, End::kClosed }) {
            testEnd(path, end);
        }
        testFrameReader(path);
        makeVideoMP4(path);
        testVideo(path);
        testRepeat(path);
        testWithoutStream(path);
    } catch (const std::exception &ex) {
        cerr << "test_mp4_send_rtp_tail failed: " << ex.what() << endl;
        ret = 1;
    }
    File::delete_file(path);
    if (ret) {
        // 其他线程可能仍在运行并使用静态变量，因此直接退出，不析构它们
        // Other threads may still be running and use the static variables, so exit directly without destroying them
        std::_Exit(ret);
    }
#endif // defined(ENABLE_MP4) && defined(ENABLE_RTPPROXY)
    cout << "test_mp4_send_rtp_tail passed" << endl;
    return 0;
}
