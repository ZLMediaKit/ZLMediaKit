/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#ifndef ZLMEDIAKIT_MP3_FRAME_H
#define ZLMEDIAKIT_MP3_FRAME_H

#include <cstddef>
#include <cstdint>

namespace mediakit {

// MP3 单帧最大长度约为 1441 字节，这里留出余量并防止恶意分片无限增长。
// The maximum size of an MP3 frame is about 1441 bytes; allow some headroom and
// prevent malicious fragments from growing the buffer without bound.
const size_t kMaxMP3FrameSize = 4096;

// free-format MP3 没有比特率索引，帧长由下一个同步字决定，可能远超常规单帧上限；
// 此上限只用于约束重组缓冲，实际上限还受 RTP 负载长度约束。
// A free-format MP3 frame has no bitrate index: its length is the distance to the
// next sync word and can exceed the regular frame cap. This value only bounds the
// reassembly buffer; the RTP payload length is the real limit.
const size_t kMaxMP3FreeFormatFrameSize = 64 * 1024;

struct MP3FrameInfo {
    size_t frame_size;
    uint32_t sample_rate;
    uint32_t channels;
    uint32_t samples;
    uint8_t version = 0;
    uint8_t layer = 0;
    bool free_format = false;
};

inline bool parseMP3FrameInfo(const uint8_t *data, size_t size, MP3FrameInfo &info) {
    if (size < 4 || data[0] != 0xFF || (data[1] & 0xE0) != 0xE0) {
        return false;
    }

    auto version = (data[1] >> 3) & 0x03;
    auto layer = (data[1] >> 1) & 0x03;
    auto bitrate_index = (data[2] >> 4) & 0x0F;
    auto sample_index = (data[2] >> 2) & 0x03;
    auto padding = (data[2] >> 1) & 0x01;
    auto channel_mode = (data[3] >> 6) & 0x03;
    if (version == 1 || layer == 0 || bitrate_index == 15 || sample_index == 3) {
        return false;
    }

    static const int s_bitrate_v1_l1[] = {0, 32, 64, 96, 128, 160, 192, 224, 256, 288, 320, 352, 384, 416, 448, 0};
    static const int s_bitrate_v1_l2[] = {0, 32, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 384, 0};
    static const int s_bitrate_v1_l3[] = {0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 0};
    static const int s_bitrate_v2_l1[] = {0, 32, 48, 56, 64, 80, 96, 112, 128, 144, 160, 176, 192, 224, 256, 0};
    static const int s_bitrate_v2_l23[] = {0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160, 0};
    static const int s_sample_rate_v1[] = {44100, 48000, 32000, 0};
    static const int s_sample_rate_v2[] = {22050, 24000, 16000, 0};
    static const int s_sample_rate_v25[] = {11025, 12000, 8000, 0};

    int sample_rate;
    if (version == 3) {
        sample_rate = s_sample_rate_v1[sample_index];
    } else if (version == 2) {
        sample_rate = s_sample_rate_v2[sample_index];
    } else {
        sample_rate = s_sample_rate_v25[sample_index];
    }

    int bitrate;
    if (version == 3) {
        bitrate = layer == 3 ? s_bitrate_v1_l1[bitrate_index] : (layer == 2 ? s_bitrate_v1_l2[bitrate_index] : s_bitrate_v1_l3[bitrate_index]);
    } else {
        bitrate = layer == 3 ? s_bitrate_v2_l1[bitrate_index] : s_bitrate_v2_l23[bitrate_index];
    }

    size_t frame_size = 0;
    if (bitrate_index != 0) {
        if (layer == 3) {
            frame_size = (12 * bitrate * 1000 / sample_rate + padding) * 4;
        } else if (layer == 2) {
            frame_size = 144 * bitrate * 1000 / sample_rate + padding;
        } else {
            frame_size = (version == 3 ? 144 : 72) * bitrate * 1000 / sample_rate + padding;
        }
        if (frame_size < 4 || frame_size > kMaxMP3FrameSize) {
            return false;
        }
    }

    uint32_t samples;
    if (layer == 3) {
        samples = 384;
    } else if (layer == 2) {
        samples = 1152;
    } else {
        samples = version == 3 ? 1152 : 576;
    }

    info.frame_size = frame_size;
    info.sample_rate = sample_rate;
    info.channels = channel_mode == 3 ? 1 : 2;
    info.samples = samples;
    info.version = (uint8_t)version;
    info.layer = (uint8_t)layer;
    info.free_format = (bitrate_index == 0);
    return true;
}

} // namespace mediakit

#endif // ZLMEDIAKIT_MP3_FRAME_H
