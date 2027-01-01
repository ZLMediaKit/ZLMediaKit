/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

// RTP 打包器异常安全与长度/MTU 边界回归用例：
// 1. RtpInfo::makeRtp 严格拒绝超过 16 位 RTSP 交错长度上限的负载；
// 2. RtpInfo 钳制异常 MTU，避免 getMaxSize 下溢或超过 65535；
// 3. 非低延迟模式下 H264/H265 打包器遇到异常时不会卡死在旧 _last_frame 上；
// 4. RtspMuxer::flush 输出 G711 打包器缓存的不足一包的数据。
// Regression tests for RTP encoder exception safety and length/MTU bounds, and for the output of the cached G711 data by RtspMuxer::flush.

#include <cstdint>
#include <cstdlib>
#include <functional>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>

#include "Common/config.h"
#include "Extension/Factory.h"
#include "Rtp/PSEncoder.h"
#include "Rtsp/RtpCodec.h"
#include "Rtsp/RtspMuxer.h"
#include "Util/NoticeCenter.h"
#include "Util/RingBuffer.h"
#include "ext-codec/H264.h"
#include "ext-codec/H264Rtp.h"
#include "ext-codec/H265.h"
#include "ext-codec/H265Rtp.h"
#include "ext-codec/JPEGRtp.h"

using namespace mediakit;
using namespace toolkit;

namespace {

struct CallbackRingDelegate : public RingDelegate<RtpPacket::Ptr> {
    std::function<void(RtpPacket::Ptr, bool)> cb;
    explicit CallbackRingDelegate(std::function<void(RtpPacket::Ptr, bool)> fn) : cb(std::move(fn)) {}
    void onWrite(RtpPacket::Ptr in, bool is_key) override { cb(std::move(in), is_key); }
};

void require(bool condition, const std::string &message) {
    if (!condition) {
        std::cerr << message << std::endl;
        std::exit(1);
    }
}

void testMakeRtpBounds() {
    RtpInfo info(0x11223344, 1400, 90000, 96, 0, 0);
    constexpr size_t kMaxPayload = (std::numeric_limits<uint16_t>::max)() - RtpPacket::kRtpHeaderSize;
    static_assert(kMaxPayload == 65523, "expected 65523-byte max RTP payload");

    std::vector<uint8_t> max_buf(kMaxPayload, 0x5A);
    auto ok_pkt = info.makeRtp(TrackVideo, max_buf.data(), max_buf.size(), true, 100);
    require(ok_pkt != nullptr, "65523-byte payload should succeed");
    require(ok_pkt->size() == kMaxPayload + RtpPacket::kRtpHeaderSize + RtpPacket::kRtpTcpHeaderSize,
            "65523-byte packet size mismatch");
    const uint16_t first_seq = ok_pkt->getSeq();

    for (size_t bad_len : {kMaxPayload + 1, size_t(65536)}) {
        bool threw_data = false;
        std::vector<uint8_t> bad_buf(bad_len, 0xA5);
        try {
            (void)info.makeRtp(TrackVideo, bad_buf.data(), bad_buf.size(), false, 200);
        } catch (const std::length_error &) {
            threw_data = true;
        }
        require(threw_data, "oversized payload with data must throw std::length_error");

        bool threw_null = false;
        try {
            (void)info.makeRtp(TrackVideo, nullptr, bad_len, false, 200);
        } catch (const std::length_error &) {
            threw_null = true;
        }
        require(threw_null, "oversized payload with nullptr data must throw std::length_error");
    }

    // 失败调用不应推进序列号。
    auto next_pkt = info.makeRtp(TrackVideo, max_buf.data(), 4, false, 300);
    require(next_pkt != nullptr, "valid payload after failed makeRtp should succeed");
    require(next_pkt->getSeq() == static_cast<uint16_t>(first_seq + 1),
            "failed makeRtp must not advance sequence number");
}

void testMtuClamping() {
    RtpInfo tiny_zero(0x1234, 0, 90000, 96, 0, 0);
    RtpInfo tiny_small(0x1234, 8, 90000, 96, 0, 0);
    require(tiny_zero.getMaxSize() >= 16, "mtu=0 must not underflow getMaxSize");
    require(tiny_small.getMaxSize() >= 16, "mtu=8 must not underflow getMaxSize");

    RtpInfo huge(0x1234, 100000, 90000, 96, 0, 0);
    constexpr size_t kMaxPayload = (std::numeric_limits<uint16_t>::max)() - RtpPacket::kRtpHeaderSize;
    require(huge.getMaxSize() == kMaxPayload, "oversized mtu must clamp to UINT16_MAX");

    // 即使配置超大 MTU，H264 打包器仍能安全分片 70KB 帧且不抛异常。
    std::string big_h264(70000, '\x11');
    big_h264[0] = 0x00;
    big_h264[1] = 0x00;
    big_h264[2] = 0x00;
    big_h264[3] = 0x01;
    big_h264[4] = 0x65; // IDR
    auto h264_frame = std::make_shared<H264FrameNoCacheAble>(&big_h264[0], big_h264.size(), 1000, 1000, 4);

    H264RtpEncoder h264_enc;
    h264_enc.setRtpInfo(0x1234, 100000, 90000, 96);
    size_t h264_packets = 0;
    auto h264_ring = std::make_shared<RtpRing::RingType>();
    h264_ring->setDelegate(std::make_shared<CallbackRingDelegate>([&](RtpPacket::Ptr rtp, bool) {
        require(rtp != nullptr, "null H264 RTP packet");
        require(rtp->size() <= (std::numeric_limits<uint16_t>::max)() + RtpPacket::kRtpTcpHeaderSize,
                "H264 RTP packet exceeds 16-bit interleaved limit");
        ++h264_packets;
    }));
    h264_enc.setRtpRing(h264_ring);
    require(h264_enc.inputFrame(h264_frame), "H264 encoder should accept oversized frame under clamped MTU");
    h264_enc.flush();
    require(h264_packets >= 2, "70KB H264 frame must fragment into >= 2 RTP packets");
}

void testJpegMinMtuSafety() {
    // 构造含 4 张量化表 + DRI 的最坏情况 JPEG 帧（首包 RTP/JPEG 头 272 字节），
    // 验证 mtu=0 / mtu=8 时不会出现负长度 memcpy 或越界写。
    std::string jpeg(20, '\x00'); // 20 字节 JFIF 占位头
    // DQT: 4 张 64 字节量化表，段长 = 2 + 4 * 65 = 262 (0x0106)
    jpeg.append("\xFF\xDB\x01\x06", 4);
    for (int t = 0; t < 4; ++t) {
        jpeg.push_back(static_cast<char>(t));
        jpeg.append(64, static_cast<char>(0x10 + t));
    }
    // DRI: 启用 restart marker (+4 字节 RTP/JPEG 头)
    jpeg.append("\xFF\xDD\x00\x04\x00\x10", 6);
    // SOF0: 16x16, 1x1 chroma blocks
    jpeg.append("\xFF\xC0\x00\x11\x08\x00\x10\x00\x10\x03\x01\x22\x00\x02\x11\x01\x03\x11\x01", 19);
    // SOS + 64 字节扫描数据 + EOI
    jpeg.append("\xFF\xDA\x00\x0C\x03\x01\x00\x02\x11\x03\x11\x00\x3F\x00", 14);
    jpeg.append(64, '\x55');
    jpeg.append("\xFF\xD9", 2);

    auto frame = std::make_shared<FrameFromPtr>(CodecJPEG, &jpeg[0], jpeg.size(), 1000, 1000, 0);

    for (size_t mtu : {size_t(0), size_t(8), size_t(200)}) {
        JPEGRtpEncoder encoder;
        encoder.setRtpInfo(0x2233, mtu, 90000, 26);
        size_t pkt_count = 0;
        auto ring = std::make_shared<RtpRing::RingType>();
        ring->setDelegate(std::make_shared<CallbackRingDelegate>([&](RtpPacket::Ptr rtp, bool) {
            require(rtp != nullptr, "null JPEG RTP packet");
            ++pkt_count;
        }));
        encoder.setRtpRing(ring);
        encoder.inputFrame(frame);
        require(pkt_count == 0, "JPEG encoder must reject MTU smaller than JPEG RTP header");
    }

    {
        JPEGRtpEncoder encoder;
        encoder.setRtpInfo(0x2233, 300, 90000, 26);
        size_t pkt_count = 0;
        auto ring = std::make_shared<RtpRing::RingType>();
        ring->setDelegate(std::make_shared<CallbackRingDelegate>([&](RtpPacket::Ptr rtp, bool) {
            require(rtp != nullptr, "null JPEG RTP packet");
            ++pkt_count;
        }));
        encoder.setRtpRing(ring);
        encoder.inputFrame(frame);
        require(pkt_count >= 1, "JPEG encoder should emit packets when MTU fits JPEG RTP header");
    }
}

#if defined(ENABLE_RTPPROXY)
class TestTsRtpEncoder : public PSEncoderImp {
public:
    using PSEncoderImp::onWrite;
    TestTsRtpEncoder() : PSEncoderImp(0x3344, 33, false) {}

    std::vector<size_t> payload_sizes;

protected:
    void onRTP(Buffer::Ptr buf, bool) override {
        auto rtp = std::static_pointer_cast<RtpPacket>(buf);
        require(rtp != nullptr, "null TS RTP packet");
        payload_sizes.push_back(rtp->getPayloadSize());
    }
};

void testTsMtuAlignment() {
    auto set_mtu = [](uint32_t mtu) {
        mINI::Instance()[Rtp::kVideoMtuSize] = mtu;
        NOTICE_EMIT(BroadcastReloadConfigArgs, Broadcast::kBroadcastReloadConfig);
    };

    for (uint32_t mtu : {uint32_t(8), uint32_t(200), uint32_t(300)}) {
        set_mtu(mtu);
        TestTsRtpEncoder enc;
        auto ts_buf = std::make_shared<BufferString>(std::string(188 * 2, '\x47'));
        enc.onWrite(ts_buf, 1000, true);
        require(enc.payload_sizes.size() == 2 && enc.payload_sizes[0] == 188 && enc.payload_sizes[1] == 188,
                "TS RTP payload must stay 188-byte aligned for small/200/300 MTUs");
    }

    {
        set_mtu(70000);
        TestTsRtpEncoder enc;
        constexpr size_t kMaxTsPayload = 65424; // 348 * 188
        auto ts_buf = std::make_shared<BufferString>(std::string(kMaxTsPayload + 188, '\x47'));
        enc.onWrite(ts_buf, 2000, true);
        require(enc.payload_sizes.size() == 2 && enc.payload_sizes[0] == kMaxTsPayload && enc.payload_sizes[1] == 188,
                "TS RTP payload must clamp to max 188-byte multiple under oversized MTU");
    }

    set_mtu(1400);
}
#endif

template <typename Encoder, typename FrameType>
void testEncoderExceptionSafety(const char *name, const std::string &nal_header) {
    mINI::Instance()[Rtp::kLowLatency] = 0;

    auto make_frame = [&](uint64_t pts, char fill) {
        std::string buf("\x00\x00\x00\x01", 4);
        buf += nal_header;
        buf.append(32, fill);
        return Frame::getCacheAbleFrame(
            std::make_shared<FrameType>(&buf[0], buf.size(), pts, pts, 4));
    };

    // 场景 1：inputFrame 打包旧 _last_frame 时抛异常，后续帧和 flush 不得重试失败帧。
    {
        Encoder encoder;
        encoder.setRtpInfo(0x5678, 1400, 90000, 96);
        bool throw_once = true;
        std::vector<uint64_t> emitted_stamps;
        auto ring = std::make_shared<RtpRing::RingType>();
        ring->setDelegate(std::make_shared<CallbackRingDelegate>([&](RtpPacket::Ptr rtp, bool) {
            if (throw_once) {
                throw_once = false;
                throw std::length_error("injected packing failure");
            }
            emitted_stamps.push_back(rtp->ntp_stamp);
        }));
        encoder.setRtpRing(ring);

        // 帧 1 进入缓存
        encoder.inputFrame(make_frame(1000, 'A'));
        require(emitted_stamps.empty(), std::string(name) + ": frame 1 should be cached");

        // 帧 2 到来触发打包帧 1（抛出异常），此时 _last_frame 必须已切换为帧 2
        bool threw = false;
        try {
            encoder.inputFrame(make_frame(2000, 'B'));
        } catch (const std::length_error &) {
            threw = true;
        }
        require(threw, std::string(name) + ": expected injected exception on frame 1");

        // 帧 3 到来应打包帧 2，而不是重试帧 1
        encoder.inputFrame(make_frame(3000, 'C'));
        require(emitted_stamps.size() == 1 && emitted_stamps[0] == 2000,
                std::string(name) + ": frame 3 should emit frame 2, not retry failed frame 1");

        // flush 应打包帧 3，再次 flush 应为空操作
        encoder.flush();
        require(emitted_stamps.size() == 2 && emitted_stamps[1] == 3000,
                std::string(name) + ": flush should emit frame 3");
        encoder.flush();
        require(emitted_stamps.size() == 2,
                std::string(name) + ": second flush should be a no-op");
    }

    // 场景 2：flush 抛异常后，_last_frame 必须已清空，再次 flush 不得重试同一帧。
    {
        Encoder encoder;
        encoder.setRtpInfo(0x5678, 1400, 90000, 96);
        int callback_count = 0;
        auto ring = std::make_shared<RtpRing::RingType>();
        ring->setDelegate(std::make_shared<CallbackRingDelegate>([&](RtpPacket::Ptr, bool) {
            ++callback_count;
            throw std::length_error("injected flush failure");
        }));
        encoder.setRtpRing(ring);

        encoder.inputFrame(make_frame(4000, 'D'));
        bool threw = false;
        try {
            encoder.flush();
        } catch (const std::length_error &) {
            threw = true;
        }
        require(threw && callback_count == 1, std::string(name) + ": flush should throw once");

        // 第二次 flush 不应再次触发回调或抛异常
        encoder.flush();
        require(callback_count == 1, std::string(name) + ": second flush must not retry failed frame");
    }
}

void testG711Flush() {
    auto track = Factory::getTrackByCodecId(CodecG711A, 8000, 1, 16);
    RtspMuxer muxer;
    require(muxer.addTrack(track), "add G711 track failed");
    std::vector<RtpPacket::Ptr> packets;
    muxer.getRtpRing()->setDelegate(std::make_shared<CallbackRingDelegate>([&](RtpPacket::Ptr rtp, bool) { packets.emplace_back(std::move(rtp)); }));
    // 每帧30毫秒，每包20毫秒，因此最后缓存10毫秒；时间戳不是20毫秒的整数倍，打包时向上取整
    // Each frame is 30ms long and each packet is 20ms long, so 10ms is cached at the end; the timestamps are not multiples of 20ms, and are rounded up when
    // packing
    std::string data;
    for (int i = 0; i < 3; ++i) {
        std::string payload(240, (char)i);
        data += payload;
        auto frame = std::make_shared<FrameFromPtr>(CodecG711A, &payload[0], payload.size(), i * 30 + 5);
        frame->setIndex(track->getIndex());
        require(muxer.inputFrame(frame), "input G711 frame failed");
    }
    require(packets.size() == 4, "G711 data that does not fill a packet should be cached");
    muxer.flush();
    require(packets.size() == 5, "flush should emit the cached G711 data");
    std::string received;
    for (size_t i = 0; i < packets.size(); ++i) {
        received.append((char *)packets[i]->getPayload(), packets[i]->getPayloadSize());
        require(packets[i]->getStamp() == packets[0]->getStamp() + i * 160, "the timestamps of G711 packets are not continuous");
        require(packets[i]->getSeq() == (uint16_t)(packets[0]->getSeq() + i), "the sequence numbers of G711 packets are not continuous");
    }
    require(received == data, "the G711 data is changed");
    muxer.flush();
    require(packets.size() == 5, "second flush of G711 should be a no-op");
}

} // namespace

int main() {
    Logger::Instance().setWriter(std::make_shared<AsyncLogWriter>());
    testMakeRtpBounds();
    testMtuClamping();
    testJpegMinMtuSafety();
#if defined(ENABLE_RTPPROXY)
    testTsMtuAlignment();
#endif
    testEncoderExceptionSafety<H264RtpEncoder, H264FrameNoCacheAble>("H264", std::string(1, '\x41'));
    testEncoderExceptionSafety<H265RtpEncoder, H265FrameNoCacheAble>("H265", std::string("\x02\x01", 2));
    testG711Flush();
    return 0;
}
