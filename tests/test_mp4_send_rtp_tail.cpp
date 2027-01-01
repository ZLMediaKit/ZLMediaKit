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
// 覆盖: 文件读完后，最后一批数据应发送完再销毁，不能丢失文件末尾，开启平滑发送时也一样，且应在读取文件的线程平滑发送；同名的流已存在时应抛出异常。
// Regression test for sending an mp4 file by rtp: after the file is read to the end, the last batch of data should be sent before the destruction, and
// the end of the file must not be lost, the same applies to the paced sending, which should be done in the thread that reads the file; an exception
// should be thrown if a stream with the same name exists.

#include <atomic>
#include <chrono>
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

using namespace std;
using namespace toolkit;
using namespace mediakit;

#if defined(ENABLE_MP4) && defined(ENABLE_RTPPROXY)
namespace {

static constexpr int kFrameCount = 145;

// 生成G711 mp4文件，每帧20毫秒，内容为帧序号
// Generates a G711 mp4 file, each frame is 20ms long and filled with its index
void makeMP4(const string &path, int frame_count) {
    auto track = Factory::getTrackByCodecId(CodecG711A, 8000, 1, 16);
    MP4Muxer muxer;
    muxer.openMP4(path);
    if (!muxer.addTrack(track)) {
        throw runtime_error("add track failed");
    }
    for (int i = 0; i < frame_count; ++i) {
        string payload(160, (char)i);
        auto frame = std::make_shared<FrameFromPtr>(CodecG711A, (char *)payload.data(), payload.size(), i * 20);
        frame->setIndex(track->getIndex());
        muxer.inputFrame(frame);
    }
    muxer.closeMP4();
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

ProtocolOption makeOption(uint32_t paced_sender_ms) {
    ProtocolOption option;
    option.enable_hls = option.enable_hls_fmp4 = option.enable_mp4 = option.enable_rtmp = option.enable_ts = option.enable_fmp4 = false;
    option.enable_rtsp = true;
    option.paced_sender_ms = paced_sender_ms;
    return option;
}

void test(const string &path, uint32_t paced_sender_ms) {
    // 记录收到的最后一帧的序号
    // Records the index of the last frame received
    atomic<int> last_frame { -1 };
    auto receiver = Socket::createSocket();
    if (!receiver->bindUdpSock(0, "127.0.0.1", false)) {
        throw runtime_error("bind udp port failed");
    }
    receiver->setOnRead([&](Buffer::Ptr &buf, struct sockaddr *, int) {
        if (buf->size() > RtpPacket::kRtpHeaderSize) {
            last_frame = (uint8_t)buf->data()[buf->size() - 1];
        }
    });

    MediaTuple tuple { DEFAULT_VHOST, "live", "test", "" };
    auto reader = std::make_shared<MP4Reader>(tuple, path, makeOption(paced_sender_ms));
    reader->startReadMP4(500);
    reader = nullptr;

    auto src = findSource(tuple);
    if (!src) {
        throw runtime_error("media source not found");
    }
    MediaSourceEvent::SendRtpArgs args;
    args.data_type = MediaSourceEvent::SendRtpArgs::kRtpES;
    args.only_audio = true;
    args.pt = 8;
    args.ssrc = "1";
    args.dst_url = "127.0.0.1";
    args.dst_port = receiver->get_local_port();
    src->getOwnerPoller()->async([src, args]() { src->startSendRtp(args, [](uint16_t, const SockException &) {}); });
    src = nullptr;

    waitFor([&]() { return last_frame >= 0; }, "no rtp received");
    waitFor([&]() { return !findSource(tuple); }, "the file is not finished");
    this_thread::sleep_for(chrono::milliseconds(200));
    receiver = nullptr;

    // 打包时最多缓存100毫秒，允许缺少，但不能缺少最后一次读取的全部数据(约400毫秒)
    // At most 100ms is cached for packing and may be missing, but the whole data of the last reading (about 400ms) must not be missing
    if (last_frame < kFrameCount - 10) {
        throw runtime_error("the end of the file is lost, last frame: " + to_string(last_frame) + ", total: " + to_string(kFrameCount)
                            + ", paced sender: " + to_string(paced_sender_ms) + "ms");
    }
}

// 统计开始读取后，在各线程输出的帧数
// Counts the frames output in each thread after the reading is started
struct ThreadCounter : public MediaSinkInterface {
    std::thread::id caller;
    atomic<bool> started { false };
    atomic<int> in_caller { 0 };
    atomic<int> in_others { 0 };

    bool addTrack(const Track::Ptr &) override { return true; }
    bool inputFrame(const Frame::Ptr &) override {
        if (started) {
            ++(this_thread::get_id() == caller ? in_caller : in_others);
        }
        return true;
    }
};

// 没有观看者时，也不应占用调用者的线程来平滑发送
// The thread of the caller should not be used for the paced sending even if there is no viewer
void testPacedThread(const string &path) {
    auto counter = std::make_shared<ThreadCounter>();
    NoticeCenter::Instance().addListener(counter.get(), Broadcast::kBroadcastCreateMuxer, [&](BroadcastCreateMuxerArgs) { delegate = counter; });
    MP4Reader::Ptr reader;
    EventPollerPool::Instance().getPoller()->sync([&]() {
        ProtocolOption option;
        option.enable_hls = option.enable_hls_fmp4 = option.enable_mp4 = false;
        option.paced_sender_ms = 20;
        counter->caller = this_thread::get_id();
        reader = std::make_shared<MP4Reader>(MediaTuple { DEFAULT_VHOST, "live", "test_thread", "" }, path, option);
        reader->startReadMP4(100, false);
        counter->started = true;
    });
    NoticeCenter::Instance().delListener(counter.get());
    waitFor([&]() { return counter->in_caller + counter->in_others >= 50; }, "no frames output");
    reader->stopReadMP4();
    reader = nullptr;
    if (counter->in_caller) {
        throw runtime_error(to_string(counter->in_caller) + " frames are output in the thread of the caller");
    }
}

// 同名的流已存在时应抛出异常，否则调用者会误以为已成功
// An exception should be thrown if a stream with the same name exists, otherwise the caller would think that it has succeeded
void testExisted(const string &path, uint32_t paced_sender_ms) {
    MediaTuple tuple { DEFAULT_VHOST, "live", "test_existed", "" };
    auto reader = std::make_shared<MP4Reader>(tuple, path, makeOption(paced_sender_ms));
    reader->startReadMP4(100, false);
    bool failed = false;
    try {
        std::make_shared<MP4Reader>(tuple, path, makeOption(paced_sender_ms))->startReadMP4(100, false);
    } catch (const std::exception &) {
        failed = true;
    }
    reader->stopReadMP4();
    reader = nullptr;
    if (!failed) {
        throw runtime_error("no exception when the stream exists, paced sender: " + to_string(paced_sender_ms) + "ms");
    }
    waitFor([&]() { return !findSource(tuple); }, "the stream is not closed");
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
    auto path = exeDir() + "test_mp4_send_rtp_tail.mp4";
    int ret = 0;
    try {
        makeMP4(path, kFrameCount);
        test(path, 0);
        test(path, 20);
        testPacedThread(path);
        testExisted(path, 0);
        testExisted(path, 20);
        makeMP4(path, 5);
        testWithoutStream(path);
    } catch (const std::exception &ex) {
        cerr << "test_mp4_send_rtp_tail failed: " << ex.what() << endl;
        ret = 1;
    }
    File::delete_file(path);
    if (ret) {
        return ret;
    }
#endif // defined(ENABLE_MP4) && defined(ENABLE_RTPPROXY)
    cout << "test_mp4_send_rtp_tail passed" << endl;
    return 0;
}
