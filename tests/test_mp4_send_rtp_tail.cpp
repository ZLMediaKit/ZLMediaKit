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
// 覆盖: 文件读完后，最后一批数据应发送完再销毁，不能丢失文件末尾；视频的最后一帧应在读取后立即发送，而不是等到销毁时；循环读取时应从头开始。
// Regression test for sending an mp4 file by rtp: after the file is read to the end, the last batch of data should be sent before the destruction, and
// the end of the file must not be lost; the last frame of the video should be sent as soon as it is read, rather than when the file is destroyed; a
// repeated file should start from the beginning again.

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <future>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>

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

static constexpr int kFrameCount = 145;
static constexpr int kVideoFrameCount = 10;
static constexpr int kInvalidFrameCount = 30;

// 生成G711 mp4文件，每帧20毫秒，内容为帧序号
// Generates a G711 mp4 file, each frame is 20ms long and filled with its index
void makeMP4(const string &path) {
    auto track = Factory::getTrackByCodecId(CodecG711A, 8000, 1, 16);
    MP4Muxer muxer;
    muxer.openMP4(path);
    if (!muxer.addTrack(track)) {
        throw runtime_error("add track failed");
    }
    for (int i = 0; i < kFrameCount; ++i) {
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

// 记录收到的最后一帧的序号
// Records the index of the last frame received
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
                last_frame = (uint8_t)buf->data()[buf->size() - 1];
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
        src.startSendRtp(args, [started](uint16_t, const SockException &ex) { started->set_value(ex); });
    }

    // 等待开始发送的结果；不能在开始发送的线程等待
    // Wait for the result of starting the sending; it must not be waited for in the thread that starts it
    void waitStarted() {
        auto result = _started->get_future();
        if (result.wait_for(chrono::seconds(10)) != future_status::ready) {
            throw runtime_error("timeout: start sending");
        }
        auto ex = result.get();
        if (ex) {
            throw runtime_error(string("start sending failed: ") + ex.what());
        }
    }

    atomic<int> last_frame { -1 };

private:
    Socket::Ptr _sock;
    std::shared_ptr<promise<SockException>> _started = std::make_shared<promise<SockException>>();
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

void testAudio(const string &path) {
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

    // 打包时最多缓存100毫秒，允许缺少，但不能缺少最后一次读取的全部数据(约400毫秒)
    // At most 100ms is cached for packing and may be missing, but the whole data of the last reading (about 400ms) must not be missing
    for (auto receiver : { in_event.get(), &after_event }) {
        // 接收线程可能未及时调度，因此等待
        // The receiving thread may not be scheduled in time, so wait for it
        for (int i = 0; i < 1000 && receiver->last_frame < kFrameCount - 10; ++i) {
            this_thread::sleep_for(chrono::milliseconds(10));
        }
        if (receiver->last_frame < kFrameCount - 10) {
            throw runtime_error("the end of the file is lost, last frame: " + to_string(receiver->last_frame) + ", total: " + to_string(kFrameCount)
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
#if defined(ENABLE_MP4) && defined(ENABLE_RTPPROXY)
    // 日志统一由写线程输出，避免多线程同步写日志
    // The logs are written by a single thread, so that they are not written by several threads at the same time
    Logger::Instance().setWriter(std::make_shared<AsyncLogWriter>());
    // 避开系统为对外连接分配的随机端口
    // Avoid the random ports that the system allocates for outgoing connections
    mINI::Instance()[RtpProxy::kPortRange] = "20000-30000";
    auto path = exeDir() + "test_mp4_send_rtp_tail.mp4";
    int ret = 0;
    try {
        makeMP4(path);
        testAudio(path);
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
