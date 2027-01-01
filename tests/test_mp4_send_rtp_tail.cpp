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
// 覆盖: 文件读完后，最后一批数据应发送完再销毁，不能丢失文件末尾。
// Regression test for sending an mp4 file by rtp: after the file is read to the end, the last batch of data should be sent before the destruction, and
// the end of the file must not be lost.

#include <atomic>
#include <chrono>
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

using namespace std;
using namespace toolkit;
using namespace mediakit;

#if defined(ENABLE_MP4) && defined(ENABLE_RTPPROXY)
namespace {

static constexpr int kFrameCount = 145;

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

void test(const string &path) {
    makeMP4(path);

    // 记录收到的最后一帧的序号
    // Records the index of the last frame received
    atomic<int> last_frame { -1 };
    auto receiver = Socket::createSocket();
    if (!receiver->bindUdpSock(0, "127.0.0.1")) {
        throw runtime_error("bind udp port failed");
    }
    receiver->setOnRead([&](Buffer::Ptr &buf, struct sockaddr *, int) {
        if (buf->size() > RtpPacket::kRtpHeaderSize) {
            last_frame = (uint8_t)buf->data()[buf->size() - 1];
        }
    });

    ProtocolOption option;
    option.enable_hls = option.enable_hls_fmp4 = option.enable_mp4 = option.enable_rtmp = option.enable_ts = option.enable_fmp4 = false;
    option.enable_rtsp = true;
    MediaTuple tuple { DEFAULT_VHOST, "live", "test", "" };
    auto reader = std::make_shared<MP4Reader>(tuple, path, option);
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
    auto result = std::make_shared<promise<SockException>>();
    src->getOwnerPoller()->async([src, args, result]() {
        src->startSendRtp(args, [result](uint16_t, const SockException &ex) { result->set_value(ex); });
    });
    src = nullptr;

    auto started = result->get_future();
    if (started.wait_for(chrono::seconds(10)) != future_status::ready) {
        throw runtime_error("timeout: start sending rtp");
    }
    auto ex = started.get();
    if (ex) {
        throw runtime_error(string("start sending rtp failed: ") + ex.what());
    }
    waitFor([&]() { return last_frame >= 0; }, "no rtp received");
    waitFor([&]() { return !findSource(tuple); }, "the file is not finished");
    // 等待最后一帧，防止接收线程未及时调度；它可能缓存在打包器中而收不到，所以超时后也继续，由下面检查
    // Wait for the last frame, in case the receiving thread is not scheduled in time. It may be cached for packing and never arrive, so go on after the
    // timeout and leave it to the check below
    for (int i = 0; i < 1000 && last_frame < kFrameCount - 1; ++i) {
        this_thread::sleep_for(chrono::milliseconds(10));
    }
    receiver = nullptr;

    // 打包时最多缓存100毫秒，允许缺少，但不能缺少最后一次读取的全部数据(约400毫秒)
    // At most 100ms is cached for packing and may be missing, but the whole data of the last reading (about 400ms) must not be missing
    if (last_frame < kFrameCount - 10) {
        throw runtime_error("the end of the file is lost, last frame: " + to_string(last_frame) + ", total: " + to_string(kFrameCount));
    }
}

} // namespace
#endif // defined(ENABLE_MP4) && defined(ENABLE_RTPPROXY)

int main() {
    Logger::Instance().setWriter(std::make_shared<AsyncLogWriter>());
#if defined(ENABLE_MP4) && defined(ENABLE_RTPPROXY)
    // 避开系统为对外连接分配的随机端口
    // Avoid the random ports that the system allocates for outgoing connections
    mINI::Instance()[RtpProxy::kPortRange] = "20000-30000";
    auto path = exeDir() + "test_mp4_send_rtp_tail.mp4";
    int ret = 0;
    try {
        test(path);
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
