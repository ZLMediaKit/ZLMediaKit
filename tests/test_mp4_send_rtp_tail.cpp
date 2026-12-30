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
#include "ext-codec/H264.h"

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

// 生成H264 mp4文件，每帧20毫秒，最后一个字节为帧序号
// Generates a H264 mp4 file, each frame is 20ms long, and its last byte is its index
void makeVideoMP4(const string &path) {
    static const string sps("\x67\x42\xC0\x1F\xDA\x01\x40\x16\xE8\x40\x00\x00\x03\x00\x40\x00\x00\x0F\x23\xC6\x0C\xA8", 22);
    static const string pps("\x68\xCE\x3C\x80", 4);
    auto track = std::make_shared<H264Track>(sps, pps, 0, 0);
    MP4Muxer muxer;
    muxer.openMP4(path);
    if (!muxer.addTrack(track)) {
        throw runtime_error("add track failed");
    }
    for (int i = 0; i < kFrameCount; ++i) {
        auto frame = FrameImp::create<H264Frame>();
        frame->_prefix_size = 4;
        // slice的第一个宏块，因此各为一帧
        // The first macroblock of the slice, so each of them is a frame
        frame->_buffer.assign(i ? "\x00\x00\x00\x01\x41\x88" : "\x00\x00\x00\x01\x65\x88", 6);
        frame->_buffer.append(string(100, 'x'));
        frame->_buffer.push_back((char)i);
        frame->_dts = frame->_pts = i * 20;
        frame->setIndex(track->getIndex());
        muxer.inputFrame(frame);
    }
    muxer.flush();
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

void test(const string &path, bool video) {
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

    // 视频在下一帧输入后才会注册
    // The video is only registered after the next frame is input
    MediaSource::Ptr src;
    waitFor([&]() { return (src = findSource(tuple)) != nullptr; }, "media source not found");
    MediaSourceEvent::SendRtpArgs args;
    args.data_type = video ? MediaSourceEvent::SendRtpArgs::kRtpPS : MediaSourceEvent::SendRtpArgs::kRtpES;
    args.only_audio = !video;
    args.pt = video ? 96 : 8;
    args.ssrc = "1";
    args.dst_url = "127.0.0.1";
    args.dst_port = receiver->get_local_port();
    src->getOwnerPoller()->async([src, args]() { src->startSendRtp(args, [](uint16_t, const SockException &) {}); });
    src = nullptr;

    waitFor([&]() { return last_frame >= 0; }, "no rtp received");
    waitFor([&]() { return !findSource(tuple); }, "the file is not finished");
    this_thread::sleep_for(chrono::milliseconds(200));
    receiver = nullptr;

    // G711的ES将多帧合并为一个rtp，不足100毫秒的部分允许缺少，但不能缺少最后一次读取的全部数据(约400毫秒)；视频必须收到最后一帧
    // Several frames are packed into one rtp packet for the ES of G711, and the rest of less than 100ms may be missing, but the whole data of the last
    // reading (about 400ms) must not be missing; the last frame of the video must be received
    auto missing = kFrameCount - 1 - last_frame;
    if (missing >= (video ? 1 : 10)) {
        throw runtime_error("the end of the file is lost, last frame: " + to_string(last_frame) + ", total: " + to_string(kFrameCount)
                            + (video ? ", video" : ", audio"));
    }
}

// 流名为空时只解复用，读完后也应正常销毁
// It only demuxes if the stream name is empty, and it should also be destroyed normally after reading to the end
void testWithoutStream(const string &path) {
    auto reader = std::make_shared<MP4Reader>(MediaTuple { DEFAULT_VHOST, "live", "", "" }, path);
    reader->startReadMP4(500);
    std::weak_ptr<MP4Reader> weak_reader = reader;
    reader = nullptr;
    waitFor([&]() { return weak_reader.expired(); }, "the reader without a stream is not destroyed");
}

} // namespace
#endif // defined(ENABLE_MP4) && defined(ENABLE_RTPPROXY)

int main() {
#if defined(ENABLE_MP4) && defined(ENABLE_RTPPROXY)
    auto path = exeDir() + "test_mp4_send_rtp_tail.mp4";
    int ret = 0;
    try {
        makeMP4(path);
        test(path, false);
        testWithoutStream(path);
        makeVideoMP4(path);
        test(path, true);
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
