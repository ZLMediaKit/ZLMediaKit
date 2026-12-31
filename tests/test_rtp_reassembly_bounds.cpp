/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

// RTP 分片重组边界回归用例：覆盖 H264/H265/MP2A/MP2V/VP8/VP9/AV1 的时间戳一致性和容量上限。
// Regression tests for RTP reassembly: mismatched RTP timestamps must drop the
// incomplete frame, and reassembly must stop at the defensive size cap.

#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

#include "Rtsp/RtpCodec.h"
#include "ext-codec/AV1Rtp.h"
#include "ext-codec/H264Rtp.h"
#include "ext-codec/H265Rtp.h"
#include "ext-codec/MP2ARtp.h"
#include "ext-codec/MP2VRtp.h"
#include "ext-codec/VP8Rtp.h"
#include "ext-codec/VP9Rtp.h"

using namespace mediakit;

namespace {

void require(bool condition, const std::string &message) {
    if (!condition) {
        std::cerr << message << std::endl;
        std::exit(1);
    }
}

RtpInfo makeRtpInfo(uint8_t pt) {
    return RtpInfo(0x12345678, 1500, 90000, pt, 0, 0);
}

struct FrameSizes {
    std::vector<size_t> sizes;

    void watch(RtpCodec &decoder) {
        decoder.addDelegate([this](const Frame::Ptr &frame) {
            sizes.emplace_back(frame->size());
            return true;
        });
    }
};

void feed(RtpInfo &info,
          RtpCodec &decoder,
          uint64_t stamp_ms,
          const std::vector<unsigned char> &payload,
          bool mark = false,
          TrackType type = TrackVideo) {
    auto rtp = info.makeRtp(type, payload.data(), payload.size(), mark, stamp_ms);
    require(rtp != nullptr, "failed to create RTP packet");
    decoder.inputRtp(rtp, false);
}

// 一个完整 FU: S=1/E=0 起始包 + S=0/E=0 中间包 + S=0/E=1 结束包。
// payload_size 为含 FU 头的 RTP payload 长度；H265 需要 >= 4。
template<typename Decoder>
void feedCompleteFu(RtpInfo &info,
                    Decoder &decoder,
                    uint64_t stamp_ms,
                    unsigned char fu_header_start,
                    unsigned char fu_header_middle,
                    unsigned char fu_header_end,
                    unsigned char nal_header,
                    size_t payload_size,
                    size_t fu_header_offset) {
    auto make_payload = [&](unsigned char fu_header, unsigned char filler) {
        std::vector<unsigned char> payload(payload_size, filler);
        payload[0] = nal_header;
        payload[fu_header_offset] = fu_header;
        return payload;
    };
    feed(info, decoder, stamp_ms, make_payload(fu_header_start, 0xAA));
    feed(info, decoder, stamp_ms, make_payload(fu_header_middle, 0xBB));
    feed(info, decoder, stamp_ms, make_payload(fu_header_end, 0xCC));
}

void testH264TimestampMismatch() {
    auto info = makeRtpInfo(96);
    H264RtpDecoder decoder;
    FrameSizes frames;
    frames.watch(decoder);

    // 起始包(90000) + 同时间戳续包 + 不同时间戳续包 + 原时间戳续包。
    // 不同时间戳的续包必须丢弃整个 FU，后续原时间戳续包也不能让它输出。
    feed(info, decoder, 1000, {0x7C, 0x85, 0xAA}); // FU-A S=1,E=0,type=5(IDR)
    feed(info, decoder, 1000, {0x7C, 0x05, 0xBB});
    feed(info, decoder, 1001, {0x7C, 0x05, 0xCC}); // 时间戳变化
    feed(info, decoder, 1000, {0x7C, 0x05, 0xDD}); // 仍属于已丢弃的 FU

    require(frames.sizes.empty(), "H264 FU with timestamp mismatch emitted a partial frame");

    // 新的完整 FU 必须能正常恢复输出。
    feedCompleteFu(info, decoder, 1002, 0x85, 0x05, 0x45, 0x7C, 3, 1);
    require(frames.sizes.size() == 1, "H264 decoder did not recover after timestamp mismatch");
    require(frames.sizes[0] == 8, "H264 recovered frame has unexpected size");
}

void testH265TimestampMismatch() {
    auto info = makeRtpInfo(96);
    H265RtpDecoder decoder;
    FrameSizes frames;
    frames.watch(decoder);

    // PayloadHdr(2) + FU header + payload(1)，满足 CHECK_SIZE(size, 4)。
    feed(info, decoder, 1000, {0x62, 0x01, 0x93, 0xAA}); // S=1,E=0,type=19(IDR_W_RADL)
    feed(info, decoder, 1000, {0x62, 0x01, 0x13, 0xBB});
    feed(info, decoder, 1001, {0x62, 0x01, 0x13, 0xCC}); // 时间戳变化
    feed(info, decoder, 1000, {0x62, 0x01, 0x13, 0xDD});

    require(frames.sizes.empty(), "H265 FU with timestamp mismatch emitted a partial frame");

    feedCompleteFu(info, decoder, 1002, 0x93, 0x13, 0x53, 0x62, 4, 2);
    // 4(start code) + 2(NALU header) + 3 * (4 - 3) = 9
    require(frames.sizes.size() == 1, "H265 decoder did not recover after timestamp mismatch");
    require(frames.sizes[0] == 9, "H265 recovered frame has unexpected size");
}

void testH264ReassemblyCap() {
    auto info = makeRtpInfo(96);
    H264RtpDecoder decoder;
    FrameSizes frames;
    frames.watch(decoder);

    feed(info, decoder, 2000, {0x7C, 0x85, 0xAA});
    std::vector<unsigned char> middle(1402, 0x5A);
    middle[0] = 0x7C;
    middle[1] = 0x05;

    // 发超过 16MB 的续包；没有任何结束包，旧实现会一直 append。
    const size_t packet_count = kMaxRtpReassemblySize / 1400 + 10;
    for (size_t i = 0; i < packet_count; ++i) {
        feed(info, decoder, 2000, middle);
    }
    require(frames.sizes.empty(), "H264 unbounded FU emitted a frame before the cap");

    // 触顶后解码器仍应可用。
    feedCompleteFu(info, decoder, 2001, 0x85, 0x05, 0x45, 0x7C, 3, 1);
    require(frames.sizes.size() == 1, "H264 decoder stopped working after hitting reassembly cap");
}

void testH265ReassemblyCap() {
    auto info = makeRtpInfo(96);
    H265RtpDecoder decoder;
    FrameSizes frames;
    frames.watch(decoder);

    feed(info, decoder, 6000, {0x62, 0x01, 0x93, 0xAA});
    std::vector<unsigned char> middle(1404, 0x5A);
    middle[0] = 0x62;
    middle[1] = 0x01;
    middle[2] = 0x13; // S=0,E=0,type=19

    const size_t packet_count = kMaxRtpReassemblySize / 1400 + 10;
    for (size_t i = 0; i < packet_count; ++i) {
        feed(info, decoder, 6000, middle);
    }
    // 触顶后的结束包不能输出超大帧。
    feed(info, decoder, 6000, {0x62, 0x01, 0x53, 0xAA});
    require(frames.sizes.empty(), "H265 unbounded FU emitted an oversized frame");

    feedCompleteFu(info, decoder, 6001, 0x93, 0x13, 0x53, 0x62, 4, 2);
    require(frames.sizes.size() == 1, "H265 decoder stopped working after hitting reassembly cap");
    require(frames.sizes[0] == 9, "H265 recovered frame has unexpected size");
}

std::vector<unsigned char> makeMp2vPayload(size_t es_size, bool key_frame) {
    std::vector<unsigned char> payload(kMP2VHeaderSize + es_size, 0);
    payload[2] = 1; // picture_type = I-Picture
    if (key_frame) {
        require(es_size >= 6, "MP2V key frame payload too small");
        auto es = payload.data() + kMP2VHeaderSize;
        es[0] = 0x00;
        es[1] = 0x00;
        es[2] = 0x01;
        es[3] = 0x00;
        es[4] = 0x00;
        es[5] = 0x08; // picture_coding_type = 1
    }
    return payload;
}

void testMp2vReassemblyCap() {
    auto info = makeRtpInfo(32);
    MP2VRtpDecoder decoder;
    FrameSizes frames;
    frames.watch(decoder);

    auto start_and_middle = makeMp2vPayload(1400, true);
    feed(info, decoder, 3000, start_and_middle, false);
    const size_t packet_count = kMaxRtpReassemblySize / 1400 + 10;
    for (size_t i = 0; i < packet_count; ++i) {
        feed(info, decoder, 3000, start_and_middle, false);
    }
    // 如果未触顶，下面的 mark 包会把超大帧输出。
    feed(info, decoder, 3000, makeMp2vPayload(1, false), true);
    require(frames.sizes.empty(), "MP2V unbounded frame was emitted");

    feed(info, decoder, 3001, makeMp2vPayload(6, true), true);
    require(frames.sizes.size() == 1, "MP2V decoder did not recover after reassembly cap");
    require(frames.sizes[0] == 6, "MP2V recovered frame has unexpected size");
}

std::vector<unsigned char> makeMp2aPayload(uint16_t frag_offset, size_t es_size) {
    std::vector<unsigned char> payload(kMP2AHeaderSize + es_size, 0x5A);
    payload[0] = 0;
    payload[1] = 0;
    payload[2] = (unsigned char) (frag_offset >> 8);
    payload[3] = (unsigned char) (frag_offset & 0xFF);
    return payload;
}

void testMp2aTimestampMismatch() {
    auto info = makeRtpInfo(14);
    MP2ARtpDecoder decoder;
    FrameSizes frames;
    frames.watch(decoder);

    feed(info, decoder, 4000, makeMp2aPayload(0, 4), false, TrackAudio);
    feed(info, decoder, 4001, makeMp2aPayload(4, 4), false, TrackAudio); // 时间戳变化
    feed(info, decoder, 4000, makeMp2aPayload(4, 4), false, TrackAudio); // 已丢弃，不能拼接
    require(frames.sizes.empty(), "MP2A FU with timestamp mismatch emitted a partial frame");

    feed(info, decoder, 4000, makeMp2aPayload(0, 4), true, TrackAudio);
    require(frames.sizes.size() == 1, "MP2A decoder emitted unexpected frame count after timestamp mismatch");
    require(frames.sizes[0] == 4, "MP2A recovered frame has unexpected size");
}

void testMp2aReassemblyCap() {
    auto info = makeRtpInfo(14);
    MP2ARtpDecoder decoder;
    FrameSizes frames;
    frames.watch(decoder);

    feed(info, decoder, 5000, makeMp2aPayload(0, 1400), false, TrackAudio);
    auto middle = makeMp2aPayload(4, 1400);
    const size_t packet_count = kMaxRtpReassemblySize / 1400 + 10;
    for (size_t i = 0; i < packet_count; ++i) {
        feed(info, decoder, 5000, middle, false, TrackAudio);
    }
    // 触顶后的结束包不能输出超大帧。
    feed(info, decoder, 5000, makeMp2aPayload(4, 1), true, TrackAudio);
    require(frames.sizes.empty(), "MP2A unbounded frame was emitted");

    feed(info, decoder, 5001, makeMp2aPayload(0, 5), true, TrackAudio);
    require(frames.sizes.size() == 1, "MP2A decoder did not recover after reassembly cap");
    require(frames.sizes[0] == 5, "MP2A recovered frame has unexpected size");
}

std::vector<unsigned char> makeVp8KeyFramePayload() {
    // descriptor(0x10: S=1) + VP8 key frame signature
    return {0x10, 0x00, 0x00, 0x00, 0x9D, 0x01, 0x2A, 0x00, 0x00, 0x00, 0x00};
}

void testVp8TimestampMismatch() {
    auto info = makeRtpInfo(96);
    VP8RtpDecoder decoder;
    FrameSizes frames;
    frames.watch(decoder);

    feed(info, decoder, 7000, {0x10, 0xAA}); // S=1
    feed(info, decoder, 7000, {0x00, 0xBB});
    feed(info, decoder, 7001, {0x00, 0xCC}); // 时间戳变化
    feed(info, decoder, 7000, {0x00, 0xDD}, true);

    require(frames.sizes.empty(), "VP8 frame with timestamp mismatch emitted a partial frame");

    feed(info, decoder, 7002, makeVp8KeyFramePayload(), true);
    require(frames.sizes.size() == 1, "VP8 decoder did not recover after timestamp mismatch");
    require(frames.sizes[0] == 10, "VP8 recovered frame has unexpected size");
}

void testVp8ReassemblyCap() {
    auto info = makeRtpInfo(96);
    VP8RtpDecoder decoder;
    FrameSizes frames;
    frames.watch(decoder);

    feed(info, decoder, 7100, {0x10, 0xAA});
    std::vector<unsigned char> middle(1400, 0x5A);
    middle[0] = 0x00; // S=0

    const size_t packet_count = kMaxRtpReassemblySize / 1399 + 10;
    for (size_t i = 0; i < packet_count; ++i) {
        feed(info, decoder, 7100, middle);
    }
    feed(info, decoder, 7100, {0x00, 0xCC}, true);
    require(frames.sizes.empty(), "VP8 unbounded frame was emitted");

    feed(info, decoder, 7101, makeVp8KeyFramePayload(), true);
    require(frames.sizes.size() == 1, "VP8 decoder did not recover after reassembly cap");
    require(frames.sizes[0] == 10, "VP8 recovered frame has unexpected size");
}

std::vector<unsigned char> makeVp9KeyFramePayload() {
    // descriptor(0x0C: B=1,E=1,P=0) + VP9 key frame signature
    return {0x0C, 0x80, 0x49, 0x83, 0x42};
}

void testVp9TimestampMismatch() {
    auto info = makeRtpInfo(96);
    VP9RtpDecoder decoder;
    FrameSizes frames;
    frames.watch(decoder);

    feed(info, decoder, 8000, {0x08, 0xAA}); // B=1
    feed(info, decoder, 8000, {0x00, 0xBB});
    feed(info, decoder, 8001, {0x00, 0xCC}); // 时间戳变化
    feed(info, decoder, 8000, {0x04, 0xDD}, true); // E=1

    require(frames.sizes.empty(), "VP9 frame with timestamp mismatch emitted a partial frame");

    feed(info, decoder, 8002, makeVp9KeyFramePayload(), true);
    require(frames.sizes.size() == 1, "VP9 decoder did not recover after timestamp mismatch");
    require(frames.sizes[0] == 4, "VP9 recovered frame has unexpected size");
}

void testVp9ReassemblyCap() {
    auto info = makeRtpInfo(96);
    VP9RtpDecoder decoder;
    FrameSizes frames;
    frames.watch(decoder);

    feed(info, decoder, 8100, {0x08, 0xAA});
    std::vector<unsigned char> middle(1400, 0x5A);
    middle[0] = 0x00;

    const size_t packet_count = kMaxRtpReassemblySize / 1399 + 10;
    for (size_t i = 0; i < packet_count; ++i) {
        feed(info, decoder, 8100, middle);
    }
    feed(info, decoder, 8100, {0x04, 0xCC}, true);
    require(frames.sizes.empty(), "VP9 unbounded frame was emitted");

    feed(info, decoder, 8101, makeVp9KeyFramePayload(), true);
    require(frames.sizes.size() == 1, "VP9 decoder did not recover after reassembly cap");
    require(frames.sizes[0] == 4, "VP9 recovered frame has unexpected size");
}

std::vector<unsigned char> makeLeb128(size_t value) {
    std::vector<unsigned char> out;
    do {
        unsigned char byte = value & 0x7F;
        value >>= 7;
        if (value) {
            byte |= 0x80;
        }
        out.push_back(byte);
    } while (value);
    return out;
}

std::vector<unsigned char> makeAv1SequenceHeaderPacket() {
    // 聚合头(1) + 元素长度(1) + OBU头(0x0A: type=1, has_size) + OBU长度(1) + 负载(1)
    return {0x00, 0x03, 0x0A, 0x01, 0x00};
}

std::vector<unsigned char> makeAv1FillerPacket(size_t obu_payload_size) {
    auto obu_size = makeLeb128(obu_payload_size);
    size_t element_size = 1 + obu_size.size() + obu_payload_size;
    auto element_size_bytes = makeLeb128(element_size);

    std::vector<unsigned char> payload;
    payload.push_back(0x00); // Z=0,Y=0,W=0
    payload.insert(payload.end(), element_size_bytes.begin(), element_size_bytes.end());
    payload.push_back(0x0A); // OBU type=1 + has_size
    payload.insert(payload.end(), obu_size.begin(), obu_size.end());
    payload.insert(payload.end(), obu_payload_size, 0x5A);
    return payload;
}

void testAv1FrameReassemblyCap() {
    auto info = makeRtpInfo(45);
    AV1RtpDecoder decoder;
    FrameSizes frames;
    frames.watch(decoder);

    feed(info, decoder, 9000, makeAv1SequenceHeaderPacket(), false);
    auto filler = makeAv1FillerPacket(1390);
    const size_t packet_count = kMaxRtpReassemblySize / 1390 + 10;
    for (size_t i = 0; i < packet_count; ++i) {
        feed(info, decoder, 9000, filler, false);
    }
    // 如果未触顶，marker 会输出超大帧。
    feed(info, decoder, 9000, makeAv1SequenceHeaderPacket(), true);
    require(frames.sizes.empty(), "AV1 unbounded frame was emitted");

    feed(info, decoder, 9001, makeAv1SequenceHeaderPacket(), true);
    require(frames.sizes.size() == 1, "AV1 decoder did not recover after reassembly cap");
    require(frames.sizes[0] == 3, "AV1 recovered frame has unexpected size");
}

}//namespace

int main() {
    toolkit::Logger::Instance().setWriter(std::make_shared<toolkit::AsyncLogWriter>());
    try {
        testH264TimestampMismatch();
        testH265TimestampMismatch();
        testH264ReassemblyCap();
        testH265ReassemblyCap();
        testMp2vReassemblyCap();
        testMp2aTimestampMismatch();
        testMp2aReassemblyCap();
        testVp8TimestampMismatch();
        testVp8ReassemblyCap();
        testVp9TimestampMismatch();
        testVp9ReassemblyCap();
        testAv1FrameReassemblyCap();
        std::cout << "RTP reassembly bounds regression tests passed" << std::endl;
        return 0;
    } catch (const std::exception &ex) {
        std::cerr << "FAILED: " << ex.what() << std::endl;
        return 1;
    }
}
