/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

// RTMP 视频短包头与同源视频编解码帧边界回归用例
// Regression tests for short RTMP video headers and sibling codec frame bounds

#include <cstdint>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include "Extension/Factory.h"
#include "Rtmp/Rtmp.h"
#include "Rtmp/RtmpDemuxer.h"
#include "ext-codec/AV1.h"
#include "ext-codec/H264.h"
#include "ext-codec/H264Rtmp.h"
#include "ext-codec/H264Rtp.h"
#include "ext-codec/H265.h"
#include "ext-codec/H265Rtmp.h"
#include "ext-codec/H265Rtp.h"
#include "ext-codec/MP2V.h"
#include "ext-codec/VP8.h"
#include "ext-codec/VP9.h"

using namespace std;
using namespace mediakit;

namespace {

int failures = 0;

void require(bool condition, const string &message) {
    if (!condition) {
        ++failures;
        cerr << "FAIL: " << message << endl;
    }
}

RtmpPacket::Ptr makeVideoPacket(const string &body, uint32_t dts = 0) {
    auto pkt = RtmpPacket::create();
    pkt->buffer.assign(body.data(), body.size());
    pkt->body_size = body.size();
    pkt->type_id = MSG_VIDEO;
    pkt->time_stamp = dts;
    pkt->chunk_id = CHUNK_VIDEO;
    pkt->stream_index = STREAM_MEDIA;
    return pkt;
}

bool parseThrows(const vector<uint8_t> &bytes, RtmpPacketInfo *info = nullptr) {
    try {
        parseVideoRtmpPacket(bytes.data(), bytes.size(), info);
        return false;
    } catch (const std::exception &) {
        return true;
    }
}

void testParseVideoRtmpPacketBounds() {
    RtmpPacketInfo default_info;
    require(default_info.codec == CodecInvalid && !default_info.is_enhanced,
            "RtmpPacketInfo must default-initialize codec and is_enhanced");

    // 0 字节包必须被拒绝
    require(parseThrows({}), "empty video RTMP packet must be rejected");

    // 1 字节经典 H264/H265 包缺少 h264_pkt_type 字段，不能越界读取第 2 字节
    // 1-byte classic H264/H265 packets lack h264_pkt_type and must not over-read byte 1
    for (uint8_t flags : { (uint8_t)0x17, (uint8_t)0x27, (uint8_t)0x1c, (uint8_t)0x2c }) {
        vector<uint8_t> one_byte = { flags };
        RtmpPacketInfo info;
        require(parseThrows(one_byte, &info),
                "1-byte classic H264/H265 RTMP header must be rejected");
    }

    // 2 字节经典 H264/H265 包应正常解析
    // 2-byte classic H264/H265 packets must parse cleanly
    {
        vector<uint8_t> h264_cfg = { 0x17, 0x00 };
        RtmpPacketInfo info;
        auto codec = parseVideoRtmpPacket(h264_cfg.data(), h264_cfg.size(), &info);
        require(codec == CodecH264 && !info.is_enhanced &&
                info.video.h264_pkt_type == RtmpH264PacketType::h264_config_header,
                "2-byte classic H264 config header must parse");
    }
    {
        vector<uint8_t> h265_nalu = { 0x2c, 0x01 };
        RtmpPacketInfo info;
        auto codec = parseVideoRtmpPacket(h265_nalu.data(), h265_nalu.size(), &info);
        require(codec == CodecH265 && !info.is_enhanced &&
                info.video.h264_pkt_type == RtmpH264PacketType::h264_nalu,
                "2-byte classic H265 nalu header must parse");
    }

    // 经典 VP8/VP9/AV1 仅需 1 字节头
    // Classic VP8/VP9/AV1 headers only inspect the first byte
    {
        vector<uint8_t> vp8 = { 0x1e };
        vector<uint8_t> vp9 = { 0x1f };
        vector<uint8_t> av1 = { 0x1d };
        require(parseVideoRtmpPacket(vp8.data(), vp8.size()) == CodecVP8, "1-byte classic VP8 header parses");
        require(parseVideoRtmpPacket(vp9.data(), vp9.size()) == CodecVP9, "1-byte classic VP9 header parses");
        require(parseVideoRtmpPacket(av1.data(), av1.size()) == CodecAV1, "1-byte classic AV1 header parses");
    }

    // 增强型 RTMP 长度 <= 5 必须拒绝，>= 6 正常解析
    // Enhanced RTMP headers with length <= 5 must be rejected; >= 6 must parse
    vector<uint8_t> enh = { 0x91, 'h', 'v', 'c', '1', 0x00 };
    for (size_t n = 1; n <= RtmpPacketInfo::kEnhancedRtmpHeaderSize; ++n) {
        vector<uint8_t> truncated(enh.begin(), enh.begin() + n);
        require(parseThrows(truncated), "truncated enhanced RTMP header must be rejected");
    }
    RtmpPacketInfo enh_info;
    require(parseVideoRtmpPacket(enh.data(), enh.size(), &enh_info) == CodecH265 && enh_info.is_enhanced,
            "6-byte enhanced HEVC header must parse");
}

void testRtmpDemuxerShortVideoPacket() {
    RtmpDemuxer demuxer;
    for (char flags : { '\x17', '\x1c' }) {
        bool rejected = false;
        try {
            demuxer.inputRtmp(makeVideoPacket(string(1, flags)));
        } catch (const std::exception &) {
            rejected = true;
        }
        require(rejected, "RtmpDemuxer must reject 1-byte H264/H265 video packet");
        require(demuxer.getTracks(false).empty(), "rejected short video packet must not create a track");
    }

    // 后续合法包仍应能正常识别 Track
    // Subsequent well-formed packets must still create the video track
    demuxer.inputRtmp(makeVideoPacket(string("\x17\x01\x00\x00\x00", 5)));
    auto tracks = demuxer.getTracks(false);
    require(tracks.size() == 1 && tracks[0]->getCodecId() == CodecH264,
            "RtmpDemuxer recovers on valid H264 packet after malformed 1-byte packet");
}

void testSiblingFrameHelperShortAndUnderflow() {
    // 紧贴堆分配尾部的短缓冲区，便于 ASan 捕获任意 1 字节越界读
    // Exact-sized heap buffers so ASan catches any 1-byte over-read
    vector<char> buf_empty;
    vector<char> buf_one = { '\x08' };
    vector<char> buf_three = { '\x80', '\x49', '\x83' };
    vector<char> buf_nine = { '\x00', '\x00', '\x00', '\x9d', '\x01', '\x2a', '\x00', '\x00', '\x00' };

    // AV1: 空帧与 prefixSize >= size 均不得越界读
    auto av1_empty = make_shared<AV1FrameNoCacheAble>(buf_empty.data(), 0, 0, 0, 0);
    auto av1_underflow = make_shared<AV1FrameNoCacheAble>(buf_one.data(), 1, 0, 0, 4);
    auto av1_valid_key = make_shared<AV1FrameNoCacheAble>(buf_one.data(), 1, 0, 0, 0);
    require(!av1_empty->keyFrame(), "empty AV1 frame is not a keyframe");
    require(!av1_underflow->keyFrame(), "AV1 frame with prefixSize > size is not a keyframe");
    require(av1_valid_key->keyFrame(), "1-byte AV1 sequence header OBU is recognized as keyframe");

    // VP8: 不足 10 字节或 prefixSize > size 时返回 false
    auto vp8_short = make_shared<VP8FrameNoCacheAble>(buf_nine.data(), buf_nine.size(), 0, 0, 0);
    auto vp8_underflow = make_shared<VP8FrameNoCacheAble>(buf_one.data(), 1, 0, 0, 8);
    vector<char> vp8_key_bytes = { '\x00', '\x00', '\x00', '\x9d', '\x01', '\x2a', '\x40', '\x01', '\xf0', '\x00' };
    auto vp8_valid_key = make_shared<VP8FrameNoCacheAble>(vp8_key_bytes.data(), vp8_key_bytes.size(), 0, 0, 0);
    require(!vp8_short->keyFrame(), "9-byte VP8 frame is not a keyframe");
    require(!vp8_underflow->keyFrame(), "VP8 frame with prefixSize > size is not a keyframe");
    require(vp8_valid_key->keyFrame(), "10-byte VP8 keyframe is recognized");

    // VP9: 不足 4 字节或 prefixSize > size 时返回 false
    auto vp9_short = make_shared<VP9FrameNoCacheAble>(buf_three.data(), buf_three.size(), 0, 0, 0);
    auto vp9_underflow = make_shared<VP9FrameNoCacheAble>(buf_one.data(), 1, 0, 0, 8);
    vector<char> vp9_key_bytes = { '\x80', '\x49', '\x83', '\x42' };
    auto vp9_valid_key = make_shared<VP9FrameNoCacheAble>(vp9_key_bytes.data(), vp9_key_bytes.size(), 0, 0, 0);
    require(!vp9_short->keyFrame(), "3-byte VP9 frame is not a keyframe");
    require(!vp9_underflow->keyFrame(), "VP9 frame with prefixSize > size is not a keyframe");
    require(vp9_valid_key->keyFrame(), "4-byte VP9 keyframe is recognized");

    // MP2V: prefixSize > size 不能导致 size_t 下溢越界扫描
    auto mp2v_underflow = make_shared<MP2VFrameNoCacheAble>(buf_one.data(), 1, 0, 0, 8);
    vector<char> mp2v_key_bytes = { '\x00', '\x00', '\x01', '\x00', '\x00', '\x08' };
    auto mp2v_valid_key = make_shared<MP2VFrameNoCacheAble>(mp2v_key_bytes.data(), mp2v_key_bytes.size(), 0, 0, 0);
    require(!mp2v_underflow->keyFrame(), "MP2V frame with prefixSize > size must not underflow");
    require(mp2v_valid_key->keyFrame(), "valid MP2V I-picture is recognized");

    // H264/H265: prefixSize > size（含超大 prefixSize）不能溢出或越界
    auto h264_underflow = make_shared<H264FrameNoCacheAble>(buf_one.data(), 1, 0, 0, (size_t)-1);
    auto h265_underflow = make_shared<H265FrameNoCacheAble>(buf_one.data(), 1, 0, 0, (size_t)-1);
    require(!h264_underflow->decodeAble() && !h264_underflow->keyFrame() &&
            !h264_underflow->configFrame() && !h264_underflow->dropAble(),
            "H264FrameHelper guards against huge prefixSize wraparound");
    require(!h265_underflow->decodeAble() && !h265_underflow->keyFrame() &&
            !h265_underflow->configFrame() && !h265_underflow->dropAble(),
            "H265FrameHelper guards against huge prefixSize wraparound");

    // Track::inputFrame 对异常帧不得下溢越界
    AV1Track av1_track;
    VP8Track vp8_track;
    VP9Track vp9_track;
    MP2VTrack mp2v_track;
    require(!av1_track.inputFrame(av1_empty) && !av1_track.inputFrame(av1_underflow),
            "AV1Track rejects empty/underflow frames");
    require(!vp8_track.inputFrame(vp8_underflow), "VP8Track rejects underflow frames");
    require(!vp9_track.inputFrame(vp9_underflow), "VP9Track rejects underflow frames");
    mp2v_track.inputFrame(mp2v_underflow);
}

void testH26xRtmpSplitFrameEdgeCases() {
    // H264: frame_len == 0 跳过后仍可解码后续有效 NALU；0xFFFFFFFF 截断不越界
    {
        auto track = make_shared<H264Track>();
        H264RtmpDecoder decoder(track);
        vector<string> received;
        track->addDelegate([&](const Frame::Ptr &frame) {
            received.emplace_back(frame->data() + frame->prefixSize(), frame->size() - frame->prefixSize());
            return true;
        });

        // 5-byte RTMP AVC header + [len=0] + [len=2, 0x65 0x80]
        string pkt_zero_then_valid("\x17\x01\x00\x00\x00"
                                   "\x00\x00\x00\x00"
                                   "\x00\x00\x00\x02\x65\x80",
                                   15);
        decoder.inputRtmp(makeVideoPacket(pkt_zero_then_valid, 100));
        require(received.size() == 1 && received[0] == string("\x65\x80", 2),
                "H264RtmpDecoder skips zero-length NALU and delivers following valid NALU");

        // 5-byte header + [len=0xFFFFFFFF] + 1 byte
        received.clear();
        string pkt_huge_len("\x17\x01\x00\x00\x00"
                            "\xff\xff\xff\xff\x65",
                            10);
        decoder.inputRtmp(makeVideoPacket(pkt_huge_len, 120));
        require(received.empty(), "H264RtmpDecoder ignores truncated 0xFFFFFFFF NALU length");
    }

    // H265: 同理覆盖经典 RTMP 路径中的 frame_len == 0 与 0xFFFFFFFF
    {
        auto track = make_shared<H265Track>();
        H265RtmpDecoder decoder(track);
        vector<string> received;
        track->addDelegate([&](const Frame::Ptr &frame) {
            received.emplace_back(frame->data() + frame->prefixSize(), frame->size() - frame->prefixSize());
            return true;
        });

        // 5-byte classic HEVC header + [len=0] + [len=3, 0x26 0x01 0x80]
        string pkt_zero_then_valid("\x1c\x01\x00\x00\x00"
                                   "\x00\x00\x00\x00"
                                   "\x00\x00\x00\x03\x26\x01\x80",
                                   16);
        decoder.inputRtmp(makeVideoPacket(pkt_zero_then_valid, 100));
        require(received.size() == 1 && received[0] == string("\x26\x01\x80", 3),
                "H265RtmpDecoder skips zero-length NALU and delivers following valid NALU");

        received.clear();
        string pkt_huge_len("\x1c\x01\x00\x00\x00"
                            "\xff\xff\xff\xff\x26",
                            10);
        decoder.inputRtmp(makeVideoPacket(pkt_huge_len, 120));
        require(received.empty(), "H265RtmpDecoder ignores truncated 0xFFFFFFFF NALU length");
    }
}

void testSplitH264AndRtpEncoderEmptyPayload() {
    vector<char> two_bytes = { '\x00', '\x00' };
    size_t callbacks = 0;
    splitH264(two_bytes.data(), two_bytes.size(), 4, [&](const char *, size_t, size_t) { ++callbacks; });
    require(callbacks == 0, "splitH264 with len < prefix must not invoke callback");

    vector<char> start_code = { '\x00', '\x00', '\x00', '\x01' };
    auto empty_h264 = make_shared<H264FrameNoCacheAble>(start_code.data(), start_code.size(), 0, 0, 4);
    auto underflow_h264 = make_shared<H264FrameNoCacheAble>(two_bytes.data(), two_bytes.size(), 0, 0, 4);
    H264RtpEncoder h264_enc;
    require(!h264_enc.inputFrame(empty_h264) && !h264_enc.inputFrame(underflow_h264),
            "H264RtpEncoder rejects empty/underflow frames");

    auto empty_h265 = make_shared<H265FrameNoCacheAble>(start_code.data(), start_code.size(), 0, 0, 4);
    auto underflow_h265 = make_shared<H265FrameNoCacheAble>(two_bytes.data(), two_bytes.size(), 0, 0, 4);
    H265RtpEncoder h265_enc;
    require(!h265_enc.inputFrame(empty_h265) && !h265_enc.inputFrame(underflow_h265),
            "H265RtpEncoder rejects empty/underflow frames");
}

} // namespace

int main() {
    try {
        testParseVideoRtmpPacketBounds();
        testRtmpDemuxerShortVideoPacket();
        testSiblingFrameHelperShortAndUnderflow();
        testH26xRtmpSplitFrameEdgeCases();
        testSplitH264AndRtpEncoderEmptyPayload();
    } catch (const std::exception &ex) {
        cerr << "FAIL: unexpected exception: " << ex.what() << endl;
        return 1;
    }
    if (failures) {
        cerr << failures << " check(s) failed" << endl;
        return 1;
    }
    cout << "Codec and RTMP bounds regression tests passed" << endl;
    return 0;
}
