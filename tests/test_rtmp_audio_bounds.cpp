/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

// RTMP 音频短包边界回归用例
// 覆盖 OpusRtmpDecoder 增强头 FourCC 长度下溢 (CWE-191/CWE-125)，
// 以及 CommonRtmpDecoder 零长包 size()-1 下溢导致的越界读。
// Regression tests for short RTMP audio packets: Enhanced-RTMP FourCC integer
// underflow in OpusRtmpDecoder and zero-length packet underflow in CommonRtmpDecoder.

#include <cstdint>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include "Extension/CommonRtmp.h"
#include "Extension/Factory.h"
#include "Extension/Track.h"
#include "Rtmp/Rtmp.h"
#include "Rtmp/RtmpDemuxer.h"
#include "ext-codec/Opus.h"
#include "ext-codec/OpusRtmp.h"

using namespace mediakit;

namespace {

int failures = 0;

void require(bool condition, const std::string &message) {
    if (!condition) {
        ++failures;
        std::cerr << "FAIL: " << message << std::endl;
    }
}

RtmpPacket::Ptr audioPacket(const std::string &body, uint32_t dts = 0) {
    auto pkt = RtmpPacket::create();
    pkt->buffer.assign(body.data(), body.size());
    pkt->body_size = body.size();
    pkt->type_id = MSG_AUDIO;
    pkt->time_stamp = dts;
    pkt->chunk_id = CHUNK_AUDIO;
    pkt->stream_index = STREAM_MEDIA;
    return pkt;
}

void testOpusShortPackets() {
    auto track = std::make_shared<OpusTrack>();
    OpusRtmpDecoder decoder(track);
    std::vector<size_t> frame_sizes;
    track->addDelegate([&](const Frame::Ptr &frame) {
        frame_sizes.push_back(frame->size());
        return true;
    });

    // 空包会让 data[0] 越界读；1~4 字节增强头包会把 size 下溢成 -4..-1，
    // 隐式转换为 size_t 后变成约 18 EB 的长度传给下游。
    decoder.inputRtmp(audioPacket(""));
    for (size_t len = 1; len <= 4; ++len) {
        decoder.inputRtmp(audioPacket(std::string(len, static_cast<char>(0x90))));
        decoder.inputRtmp(audioPacket(std::string(len, static_cast<char>(0x91))));
    }
    // AAC 单字节包会在 *data 处越界读，同样产生下溢长度。
    decoder.inputRtmp(audioPacket(std::string(1, static_cast<char>(0xA1))));
    require(frame_sizes.empty(), "malformed short audio packets must not produce frames");

    // 修复不能误伤正常包：增强型 CodedFrames 与经典 Opus 包都应正常输出。
    decoder.inputRtmp(audioPacket(std::string(1, static_cast<char>(0x91)) + "Opus" + "hello", 100));
    decoder.inputRtmp(audioPacket(std::string(1, static_cast<char>(0xD0)) + "world", 117));
    require(frame_sizes.size() == 2, "well-formed Opus packets are still delivered");
    if (frame_sizes.size() == 2) {
        require(frame_sizes[0] == 5 && frame_sizes[1] == 5, "decoded payload length is preserved");
    }
}

void testCommonShortPackets() {
    auto track = std::make_shared<AudioTrackImp>(CodecG711A, 8000, 1, 16);
    CommonRtmpDecoder decoder(track);
    std::vector<size_t> frame_sizes;
    track->addDelegate([&](const Frame::Ptr &frame) {
        frame_sizes.push_back(frame->size());
        return true;
    });

    // buffer.size() - 1 在零长包时下溢为 SIZE_MAX，assign() 会越界读/抛异常。
    decoder.inputRtmp(audioPacket(""));
    decoder.inputRtmp(audioPacket(std::string(1, static_cast<char>(0x70))));
    require(frame_sizes.empty(), "short packets must not produce frames in CommonRtmpDecoder");

    decoder.inputRtmp(audioPacket(std::string(1, static_cast<char>(0x70)) + "abc"));
    require(frame_sizes.size() == 1 && frame_sizes[0] == 3,
            "CommonRtmpDecoder still strips the audio header for valid packets");
}

void testRtmpPacketAccessors() {
    // 零长包在 demuxer 层会被 getRtmpCodecId()/getAudioSampleRate() 等访问，
    // 这些访问器必须对空 buffer 返回安全值而不是越界读。
    auto empty_audio = audioPacket("");
    require(empty_audio->getRtmpCodecId() == 0, "empty audio packet reports no codec");
    require(empty_audio->getAudioSampleRate() == 0, "empty audio packet reports no sample rate");
    require(empty_audio->getAudioSampleBit() == 0, "empty audio packet reports no sample bit");
    require(empty_audio->getAudioChannel() == 0, "empty audio packet reports no channel");
    require(!empty_audio->isConfigFrame(), "empty audio packet is not a config frame");

    auto empty_video = audioPacket("");
    empty_video->type_id = MSG_VIDEO;
    require(empty_video->getRtmpCodecId() == 0, "empty video packet reports no codec");
    require(!empty_video->isVideoKeyFrame(), "empty video packet is not a key frame");
    require(!empty_video->isConfigFrame(), "empty video packet is not a config frame");

    // 只有 1 字节时，配置帧判断不能越界读取第二个字节
    auto one_byte_aac = audioPacket(std::string(1, static_cast<char>(0xAF)));
    require(!one_byte_aac->isConfigFrame(), "1-byte AAC packet is not a config frame");
    auto one_byte_h264 = audioPacket(std::string(1, static_cast<char>(0x17)));
    one_byte_h264->type_id = MSG_VIDEO;
    require(one_byte_h264->isVideoKeyFrame(), "0x17 is a key frame header");
    require(!one_byte_h264->isConfigFrame(), "1-byte H264 packet is not a config frame");
}

void testOpusFourccReject() {
    auto track = std::make_shared<OpusTrack>();
    OpusRtmpDecoder decoder(track);
    std::vector<size_t> frame_sizes;
    track->addDelegate([&](const Frame::Ptr &frame) {
        frame_sizes.push_back(frame->size());
        return true;
    });

    // 增强头 FourCC 不是 'Opus'，即使长度合法也不能被当作 Opus 帧输出
    decoder.inputRtmp(audioPacket(std::string(1, static_cast<char>(0x91)) + "AV01" + "hello", 100));
    require(frame_sizes.empty(), "non-Opus FourCC must be rejected");

    // 匹配的 FourCC 仍然正常输出
    decoder.inputRtmp(audioPacket(std::string(1, static_cast<char>(0x91)) + "Opus" + "hello", 117));
    require(frame_sizes.size() == 1 && frame_sizes[0] == 5, "matching Opus FourCC is accepted");
}

void testDemuxerEmptyAudio() {
    RtmpDemuxer demuxer;
    // 零长音频包：旧代码会在 getRtmpCodecId()/getAudioSampleRate() 处越界读
    demuxer.inputRtmp(audioPacket(""));
    // 畸形包不应导致后续合法音频包被永久忽略
    demuxer.inputRtmp(audioPacket(std::string(1, static_cast<char>(0xD0)) + "abc", 10));
    auto tracks = demuxer.getTracks(false);
    require(tracks.size() == 1, "valid audio after a malformed packet still creates a track");
}

} // namespace

int main() {
    toolkit::Logger::Instance().setWriter(std::make_shared<toolkit::AsyncLogWriter>());
    try {
        testOpusShortPackets();
        testCommonShortPackets();
        testRtmpPacketAccessors();
        testOpusFourccReject();
        testDemuxerEmptyAudio();
    } catch (const std::exception &ex) {
        std::cerr << "FAIL: unexpected exception: " << ex.what() << std::endl;
        return 1;
    }
    if (failures) {
        std::cerr << failures << " check(s) failed" << std::endl;
        return 1;
    }
    std::cout << "RTMP audio bounds regression tests passed" << std::endl;
    return 0;
}
