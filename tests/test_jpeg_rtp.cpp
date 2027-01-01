/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

// JPEG over RTP (RFC 2435) 打包与解包用例：还原、分片、丢包、重复、量化表、不支持的jpeg与畸形输入。
// JPEG over RTP (RFC 2435) packetization and depacketization: restoration, fragmentation, loss,
// duplication, quantization tables, unsupported images and malformed input.

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <functional>
#include <iostream>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "Util/RingBuffer.h"
#include "ext-codec/JPEG.h"
#include "ext-codec/JPEGRtp.h"

using namespace mediakit;
using namespace toolkit;

namespace {

void require(bool condition, const std::string &message) {
    if (!condition) {
        std::cerr << message << std::endl;
        std::exit(1);
    }
}

// libjpeg以质量50生成的64x48 4:2:0图片的头(SOI到SOS)：量化表等于T.81 表K.1、K.2，霍夫曼表等于表K.3~K.6
// Headers (SOI to SOS) of a 64x48 4:2:0 image written by libjpeg at quality 50: the quantization tables
// are T.81 Tables K.1 and K.2, the Huffman tables are Tables K.3 to K.6
const uint8_t kReferenceHeader[] = {
    0xFF, 0xD8, 0xFF, 0xE0, 0x00, 0x10, 0x4A, 0x46, 0x49, 0x46, 0x00, 0x01, 0x01, 0x00, 0x00, 0x01, 0x00, 0x01, 0x00, 0x00,
    0xFF, 0xDB, 0x00, 0x43, 0x00, 0x10, 0x0B, 0x0C, 0x0E, 0x0C, 0x0A, 0x10, 0x0E, 0x0D, 0x0E, 0x12, 0x11, 0x10, 0x13, 0x18,
    0x28, 0x1A, 0x18, 0x16, 0x16, 0x18, 0x31, 0x23, 0x25, 0x1D, 0x28, 0x3A, 0x33, 0x3D, 0x3C, 0x39, 0x33, 0x38, 0x37, 0x40,
    0x48, 0x5C, 0x4E, 0x40, 0x44, 0x57, 0x45, 0x37, 0x38, 0x50, 0x6D, 0x51, 0x57, 0x5F, 0x62, 0x67, 0x68, 0x67, 0x3E, 0x4D,
    0x71, 0x79, 0x70, 0x64, 0x78, 0x5C, 0x65, 0x67, 0x63, 0xFF, 0xDB, 0x00, 0x43, 0x01, 0x11, 0x12, 0x12, 0x18, 0x15, 0x18,
    0x2F, 0x1A, 0x1A, 0x2F, 0x63, 0x42, 0x38, 0x42, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63,
    0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63,
    0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0x63, 0xFF, 0xC0,
    0x00, 0x11, 0x08, 0x00, 0x30, 0x00, 0x40, 0x03, 0x01, 0x22, 0x00, 0x02, 0x11, 0x01, 0x03, 0x11, 0x01, 0xFF, 0xC4, 0x00,
    0x1F, 0x00, 0x00, 0x01, 0x05, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01,
    0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0A, 0x0B, 0xFF, 0xC4, 0x00, 0xB5, 0x10, 0x00, 0x02, 0x01, 0x03, 0x03,
    0x02, 0x04, 0x03, 0x05, 0x05, 0x04, 0x04, 0x00, 0x00, 0x01, 0x7D, 0x01, 0x02, 0x03, 0x00, 0x04, 0x11, 0x05, 0x12, 0x21,
    0x31, 0x41, 0x06, 0x13, 0x51, 0x61, 0x07, 0x22, 0x71, 0x14, 0x32, 0x81, 0x91, 0xA1, 0x08, 0x23, 0x42, 0xB1, 0xC1, 0x15,
    0x52, 0xD1, 0xF0, 0x24, 0x33, 0x62, 0x72, 0x82, 0x09, 0x0A, 0x16, 0x17, 0x18, 0x19, 0x1A, 0x25, 0x26, 0x27, 0x28, 0x29,
    0x2A, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3A, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49, 0x4A, 0x53, 0x54, 0x55, 0x56,
    0x57, 0x58, 0x59, 0x5A, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6A, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7A,
    0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8A, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9A, 0xA2, 0xA3, 0xA4,
    0xA5, 0xA6, 0xA7, 0xA8, 0xA9, 0xAA, 0xB2, 0xB3, 0xB4, 0xB5, 0xB6, 0xB7, 0xB8, 0xB9, 0xBA, 0xC2, 0xC3, 0xC4, 0xC5, 0xC6,
    0xC7, 0xC8, 0xC9, 0xCA, 0xD2, 0xD3, 0xD4, 0xD5, 0xD6, 0xD7, 0xD8, 0xD9, 0xDA, 0xE1, 0xE2, 0xE3, 0xE4, 0xE5, 0xE6, 0xE7,
    0xE8, 0xE9, 0xEA, 0xF1, 0xF2, 0xF3, 0xF4, 0xF5, 0xF6, 0xF7, 0xF8, 0xF9, 0xFA, 0xFF, 0xC4, 0x00, 0x1F, 0x01, 0x00, 0x03,
    0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x02, 0x03, 0x04, 0x05,
    0x06, 0x07, 0x08, 0x09, 0x0A, 0x0B, 0xFF, 0xC4, 0x00, 0xB5, 0x11, 0x00, 0x02, 0x01, 0x02, 0x04, 0x04, 0x03, 0x04, 0x07,
    0x05, 0x04, 0x04, 0x00, 0x01, 0x02, 0x77, 0x00, 0x01, 0x02, 0x03, 0x11, 0x04, 0x05, 0x21, 0x31, 0x06, 0x12, 0x41, 0x51,
    0x07, 0x61, 0x71, 0x13, 0x22, 0x32, 0x81, 0x08, 0x14, 0x42, 0x91, 0xA1, 0xB1, 0xC1, 0x09, 0x23, 0x33, 0x52, 0xF0, 0x15,
    0x62, 0x72, 0xD1, 0x0A, 0x16, 0x24, 0x34, 0xE1, 0x25, 0xF1, 0x17, 0x18, 0x19, 0x1A, 0x26, 0x27, 0x28, 0x29, 0x2A, 0x35,
    0x36, 0x37, 0x38, 0x39, 0x3A, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49, 0x4A, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59,
    0x5A, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6A, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7A, 0x82, 0x83, 0x84,
    0x85, 0x86, 0x87, 0x88, 0x89, 0x8A, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9A, 0xA2, 0xA3, 0xA4, 0xA5, 0xA6,
    0xA7, 0xA8, 0xA9, 0xAA, 0xB2, 0xB3, 0xB4, 0xB5, 0xB6, 0xB7, 0xB8, 0xB9, 0xBA, 0xC2, 0xC3, 0xC4, 0xC5, 0xC6, 0xC7, 0xC8,
    0xC9, 0xCA, 0xD2, 0xD3, 0xD4, 0xD5, 0xD6, 0xD7, 0xD8, 0xD9, 0xDA, 0xE2, 0xE3, 0xE4, 0xE5, 0xE6, 0xE7, 0xE8, 0xE9, 0xEA,
    0xF2, 0xF3, 0xF4, 0xF5, 0xF6, 0xF7, 0xF8, 0xF9, 0xFA, 0xFF, 0xDA, 0x00, 0x0C, 0x03, 0x01, 0x00, 0x02, 0x11, 0x03, 0x11,
    0x00, 0x3F, 0x00,
};

using Segment = std::pair<uint8_t /*marker*/, std::string>;

struct Jpeg {
    std::vector<Segment> segments;
    std::string scan;

    std::string *find(uint8_t marker) {
        for (auto &segment : segments) {
            if (segment.first == marker) {
                return &segment.second;
            }
        }
        return nullptr;
    }

    void erase(uint8_t marker) {
        for (auto it = segments.begin(); it != segments.end();) {
            it = it->first == marker ? segments.erase(it) : it + 1;
        }
    }

    // 拼接同类段的内容，例如多个DQT段
    // Concatenate the content of segments of the same kind, such as several DQT segments
    std::string join(uint8_t marker) const {
        std::string ret;
        for (auto &segment : segments) {
            if (segment.first == marker) {
                ret += segment.second;
            }
        }
        return ret;
    }

    std::string header() const {
        std::string ret("\xFF\xD8", 2);
        for (auto &segment : segments) {
            auto len = segment.second.size() + 2;
            ret += '\xFF';
            ret += (char)segment.first;
            ret += (char)(len >> 8);
            ret += (char)len;
            ret += segment.second;
        }
        return ret;
    }

    std::string str() const { return header() + scan + std::string("\xFF\xD9", 2); }
};

Jpeg parseJpeg(const std::string &data) {
    Jpeg ret;
    auto at = [&](size_t i) { return (uint8_t)data.at(i); };
    require(at(0) == 0xFF && at(1) == 0xD8, "SOI expected");
    for (size_t i = 2;;) {
        require(at(i) == 0xFF, "marker expected");
        size_t len = at(i + 2) * 256 + at(i + 3);
        ret.segments.emplace_back(at(i + 1), data.substr(i + 4, len - 2));
        i += 2 + len;
        if (ret.segments.back().first == 0xDA) {
            ret.scan = data.substr(i);
            return ret;
        }
    }
}

// 含RST标记与填充字节、长度为size的扫描数据
// Scan data of the given size with RST markers and stuffed bytes in it
std::string makeScan(size_t size) {
    std::string scan;
    for (size_t i = 0; scan.size() < size; ++i) {
        scan += (char)(i * 7 % 251);
        if (i % 50 == 49) {
            scan += std::string("\xFF\x00\xFF\xD3", 4);
        }
    }
    return scan.substr(0, size);
}

Jpeg makeJpeg(size_t scan_size = 3001) {
    auto jpeg = parseJpeg(std::string((const char *)kReferenceHeader, sizeof(kReferenceHeader)));
    jpeg.scan = makeScan(scan_size);
    return jpeg;
}

struct RingSink : public RingDelegate<RtpPacket::Ptr> {
    std::vector<RtpPacket::Ptr> packets;
    void onWrite(RtpPacket::Ptr in, bool is_key) override {
        require(!is_key, "jpeg rtp must not be marked as key");
        packets.emplace_back(std::move(in));
    }
};

constexpr uint64_t kStamp = 1000;

// pix_type小于0时使用没有pixType()的普通帧
// A plain frame without pixType() is used when pix_type is less than 0
std::vector<RtpPacket::Ptr> encode(const std::string &data, size_t mtu = 1400, int pix_type = -1, uint64_t stamp = kStamp) {
    // 缓存长度与数据完全一致，便于内存检查工具发现越界读
    // The buffer is exactly as large as the data, so that memory checkers can find out-of-bounds reads
    std::unique_ptr<char[]> buffer(new char[data.size()]);
    memcpy(buffer.get(), data.data(), data.size());
    Frame::Ptr frame;
    if (pix_type < 0) {
        frame = std::make_shared<FrameFromPtr>(CodecJPEG, buffer.get(), data.size(), stamp, stamp);
    } else {
        frame = std::make_shared<JPEGFrame<FrameFromPtr>>((uint8_t)pix_type, CodecJPEG, buffer.get(), data.size(), stamp, stamp);
    }
    JPEGRtpEncoder encoder;
    encoder.setRtpInfo(0x2233, mtu, 90000, 26);
    auto ring = std::make_shared<RtpRing::RingType>();
    auto sink = std::make_shared<RingSink>();
    ring->setDelegate(sink);
    encoder.setRtpRing(ring);
    require(encoder.inputFrame(frame) == !data.empty(), "unexpected return value of the encoder");
    return sink->packets;
}

std::string payloadOf(const RtpPacket::Ptr &rtp) {
    return std::string((const char *)rtp->getPayload(), rtp->getPayloadSize());
}

struct Decoder {
    JPEGRtpDecoder decoder;
    std::vector<Frame::Ptr> frames;

    Decoder() {
        decoder.addDelegate([this](const Frame::Ptr &frame) {
            require(frame->cacheAble() && frame->keyFrame() && frame->getCodecId() == CodecJPEG, "unexpected frame attributes");
            frames.emplace_back(frame);
            return true;
        });
    }

    void input(const RtpPacket::Ptr &rtp) { require(!decoder.inputRtp(rtp, true), "jpeg rtp decoder must return false"); }

    void input(const std::vector<RtpPacket::Ptr> &packets) {
        for (auto &rtp : packets) {
            input(rtp);
        }
    }

    void input(const std::string &payload, bool mark, uint64_t stamp = kStamp) {
        RtpInfo info(0x2233, 65535, 90000, 26, 0, 0);
        input(info.makeRtp(TrackVideo, payload.data(), payload.size(), mark, stamp));
    }

    std::string data(size_t index = 0) const {
        require(index < frames.size(), "a jpeg frame is expected");
        return std::string(frames[index]->data(), frames[index]->size());
    }

    int pixType(size_t index = 0) const {
        auto jpeg = std::dynamic_pointer_cast<JPEGFrameType>(frames.at(index));
        return jpeg ? jpeg->pixType() : -1;
    }
};

// 构造一个分片的负载，dri小于0代表没有重启头
// Make the payload of a fragment, dri less than 0 means there is no restart header
std::string fragment(size_t offset, int type, int q, const std::string &body, int width = 8, int height = 6, int dri = -1) {
    std::string ret;
    for (int v : { 0, (int)(offset >> 16), (int)(offset >> 8), (int)offset, dri < 0 ? type : type | 64, q, width, height }) {
        ret += (char)v;
    }
    if (dri >= 0) {
        ret += (char)(dri >> 8);
        ret += (char)dri;
        ret += "\xFF\xFF";
    }
    return ret + body;
}

std::string quantHeader(size_t length, int precision = 0) {
    std::string ret(1, '\0');
    ret += (char)precision;
    ret += (char)(length >> 8);
    ret += (char)length;
    return ret;
}

// 带量化表的内容
// Content with quantization tables
std::string withTables(const std::string &tables, const std::string &scan) {
    return quantHeader(tables.size()) + tables + scan;
}

std::string repeat(char c, size_t count) {
    return std::string(count, c);
}

void checkRestored(const Decoder &decoder, size_t index, const Jpeg &expected) {
    static const std::string s_jfif("\xFF\xD8\xFF\xE0\x00\x10JFIF\x00\x01\x01\x00\x00\x01\x00\x01\x00\x00", 20);
    auto data = decoder.data(index);
    require(data.substr(0, 20) == s_jfif, "output must start with SOI and a 20-byte JFIF header");
    require((uint8_t)data[21] == 0xC0, "SOF0 must precede the quantization tables");
    auto jpeg = parseJpeg(data);
    for (uint8_t marker : { 0xC0, 0xDB, 0xDD, 0xC4, 0xDA }) {
        require(jpeg.join(marker) == expected.join(marker), "restored segment mismatch, marker:" + std::to_string(marker));
    }
    require(jpeg.scan == expected.scan + std::string("\xFF\xD9", 2), "restored scan data mismatch");
}

void testRoundTrip() {
    for (size_t mtu : { size_t(153), size_t(200), size_t(1400), size_t(65535) }) {
        for (bool is_420 : { true, false }) {
            for (int dri : { 0, 4 }) {
                if (dri && mtu < 157) {
                    continue;
                }
                auto jpeg = makeJpeg();
                (*jpeg.find(0xC0))[7] = is_420 ? 0x22 : 0x21;
                if (dri) {
                    jpeg.segments.insert(jpeg.segments.begin() + 1, Segment(0xDD, std::string("\x00\x04", 2)));
                }
                // pixType()与图片内容不一致时，以图片内容为准
                // The image content prevails when pixType() does not agree with it
                auto packets = encode(jpeg.str(), mtu, is_420 ? 0 : 1);
                require(!packets.empty(), "jpeg should be packed");

                std::string scan;
                for (size_t i = 0; i < packets.size(); ++i) {
                    auto &rtp = packets[i];
                    bool last = i + 1 == packets.size();
                    auto payload = payloadOf(rtp);
                    require(payload.size() == mtu - 12 || (last && payload.size() < mtu - 12), "packets must be filled up");
                    require((bool)rtp->getHeader()->mark == last, "only the last packet has the marker bit");
                    require(rtp->getStamp() == kStamp * 90 && rtp->getSeq() == i, "unexpected stamp or seq");
                    auto header = fragment(scan.size(), is_420 ? 1 : 0, 255, "", 8, 6, dri ? dri : -1);
                    if (i == 0) {
                        auto tables = jpeg.join(0xDB);
                        header += withTables(tables.substr(1, 64) + tables.substr(66), "");
                    }
                    require(payload.size() > header.size() && payload.compare(0, header.size(), header) == 0, "rtp payload header mismatch");
                    scan += payload.substr(header.size());
                }
                require(scan == jpeg.scan, "packed scan data mismatch");

                // 连续解两帧，前一帧的内容不受影响
                // Decode two frames in a row, the former one must not be affected
                Decoder decoder;
                decoder.input(packets);
                auto next = jpeg;
                next.scan = makeScan(20000);
                decoder.input(encode(next.str(), mtu, -1, kStamp + 40));
                require(decoder.frames.size() == 2, "two jpeg frames are expected");
                checkRestored(decoder, 0, jpeg);
                checkRestored(decoder, 1, next);
                require(decoder.pixType() == (is_420 ? 1 : 0), "unexpected pixType");
                require(decoder.frames[0]->dts() == kStamp && decoder.frames[0]->pts() == kStamp, "unexpected frame stamp");
                require(decoder.frames[1]->dts() == kStamp + 40, "unexpected stamp of the second frame");
            }
        }
    }
    // 首包头为140字节，加上重启头为144字节，放不下时不输出
    // The first header takes 140 bytes, or 144 with the restart header, nothing is output if it does not fit
    require(encode(makeJpeg().str(), 152).empty(), "no room for scan data");
    auto jpeg = makeJpeg();
    jpeg.segments.emplace(jpeg.segments.begin(), 0xDD, std::string("\x00\x04", 2));
    require(encode(jpeg.str(), 156).empty() && !encode(jpeg.str(), 157).empty(), "restart header must be counted");
}

void testEncoderResolution() {
    struct {
        int pixels;
        int blocks;
    } cases[] = { { 1, 1 }, { 8, 1 }, { 9, 2 }, { 322, 41 }, { 1080, 135 }, { 2033, 255 }, { 2040, 255 }, { 2041, 0 }, { 2560, 0 }, { 65535, 0 } };
    for (auto &item : cases) {
        for (bool is_width : { true, false }) {
            auto jpeg = makeJpeg();
            auto &sof = *jpeg.find(0xC0);
            sof[is_width ? 3 : 1] = (char)(item.pixels >> 8);
            sof[is_width ? 4 : 2] = (char)item.pixels;
            auto packets = encode(jpeg.str());
            require(!packets.empty(), "jpeg of any resolution should be packed");
            auto payload = payloadOf(packets[0]);
            require((uint8_t)payload[6] == (is_width ? item.blocks : 8) && (uint8_t)payload[7] == (is_width ? 6 : item.blocks),
                    "unexpected resolution for pixels:" + std::to_string(item.pixels));
        }
    }
}

void testEncoderQuantTables() {
    auto tablesOf = [](const Jpeg &jpeg) {
        auto packets = encode(jpeg.str());
        return packets.empty() ? std::string() : payloadOf(packets[0]).substr(8, 4 + 128);
    };
    auto luma = repeat(3, 64);
    auto chroma = repeat(5, 64);
    auto expected = withTables(luma + chroma, "");

    // 单张量化表由三个分量共用，发送两张相同的表
    // A single table shared by all components is sent twice
    auto jpeg = makeJpeg();
    jpeg.erase(0xDB);
    jpeg.segments.emplace(jpeg.segments.begin(), 0xDB, '\x00' + luma);
    (*jpeg.find(0xC0))[11] = (*jpeg.find(0xC0))[14] = 0;
    auto single = jpeg;
    require(tablesOf(jpeg) == withTables(luma + luma, ""), "a shared table must be sent twice");

    // 按SOF0的引用选择，而不是出现的顺序；重复定义时以后者为准
    // Tables are selected by the references in SOF0 instead of the order of appearance; the latter definition prevails
    jpeg = makeJpeg();
    jpeg.erase(0xDB);
    std::string tables = '\x03' + chroma + '\x01' + repeat(9, 64) + '\x02' + repeat(8, 64) + '\x02' + luma;
    jpeg.segments.emplace(jpeg.segments.begin(), 0xDB, tables);
    auto &sof = *jpeg.find(0xC0);
    sof[8] = 2;
    sof[11] = sof[14] = 3;
    require(tablesOf(jpeg) == expected, "tables must follow the references in SOF0");

    // 引用不存在的表、Cb与Cr引用不同的表、16位精度的表
    // Missing table, different tables for Cb and Cr, 16-bit table
    sof[8] = 0;
    require(tablesOf(jpeg).empty(), "missing table must be rejected");
    sof[8] = 2;
    sof[14] = 1;
    require(tablesOf(jpeg).empty(), "different tables for Cb and Cr must be rejected");
    single.segments.insert(single.segments.begin(), Segment(0xDB, '\x11' + repeat(1, 128)));
    require(tablesOf(single).empty(), "16-bit table must be rejected");
}

void testEncoderHeaders() {
    auto packed = [](const std::string &data) { return !encode(data).empty(); };
    auto scanOf = [](const std::string &data) {
        auto packets = encode(data, 65535);
        return packets.size() == 1 ? payloadOf(packets[0]).substr(8 + 4 + 128) : std::string();
    };
    const auto jpeg = makeJpeg();
    const std::string eoi("\xFF\xD9", 2);

    // EOI及其后的数据不发送，没有EOI时发送到结尾
    // The EOI and the data after it are not sent, everything is sent if there is no EOI
    require(scanOf(jpeg.header() + jpeg.scan) == jpeg.scan, "jpeg without EOI");
    require(scanOf(jpeg.str() + repeat(0, 100)) == jpeg.scan, "padding after EOI must be removed");
    require(!packed(jpeg.header()) && !packed(jpeg.header() + eoi), "jpeg without scan data must be rejected");

    // 各段按长度跳过，内容不会被当作标记；标记前允许有0xFF填充
    // Segments are skipped by their length and their content is not taken as markers; fill bytes may precede a marker
    auto copy = jpeg;
    copy.segments.front() = Segment(0xE1, "Exif" + jpeg.header() + eoi);
    copy.segments.insert(copy.segments.begin() + 2, Segment(0xFE, std::string("\xFF\xDA\xFF\xC0\xFF\xD9", 6)));
    require(scanOf(copy.str()) == jpeg.scan, "content of APPn and COM must be skipped");
    require(scanOf(std::string("\xFF\xD8\xFF\xFF\xFF", 5) + jpeg.header().substr(3) + jpeg.scan + eoi) == jpeg.scan, "fill bytes are legal");

    // 完全没有霍夫曼表时视为标准表，缺少其中一张或内容不同都不支持
    // Standard Huffman tables are assumed when there is none at all, a missing or different one is not supported
    copy = jpeg;
    copy.erase(0xC4);
    require(scanOf(copy.str()) == jpeg.scan, "jpeg without Huffman tables uses the standard ones");
    for (size_t i = 0; i < jpeg.segments.size(); ++i) {
        if (jpeg.segments[i].first != 0xC4) {
            continue;
        }
        copy = jpeg;
        std::swap(copy.segments[i].second[20], copy.segments[i].second[21]);
        require(!packed(copy.str()), "non-standard Huffman table must be rejected");
        copy = jpeg;
        copy.segments.erase(copy.segments.begin() + i);
        require(!packed(copy.str()), "missing Huffman table must be rejected");
    }

    // 任意一段作为输入的结尾且内容不足(段长与内容一致，或者小于2)，用内存检查工具运行时可发现越界读
    // Any segment at the end of the input with insufficient content (its length agrees with the content, or is less than 2),
    // out-of-bounds reads can be found by memory checkers
    for (size_t i = 0; i < jpeg.segments.size(); ++i) {
        auto message = "incomplete segment must be rejected, marker:" + std::to_string(jpeg.segments[i].first);
        copy = jpeg;
        copy.segments.erase(copy.segments.begin() + i, copy.segments.end());
        for (char len : { 0, 1 }) {
            require(!packed(copy.header() + '\xFF' + (char)jpeg.segments[i].first + '\x00' + len), message);
        }
        copy.segments.emplace_back(jpeg.segments[i]);
        auto &content = copy.segments.back().second;
        while (!content.empty()) {
            content.pop_back();
            require(!packed(copy.header()), message);
            require(!packed(copy.header() + jpeg.scan + eoi), message);
        }
    }

    // 重启间隔为0代表没有重启间隔
    // A restart interval of 0 means there is none
    copy = jpeg;
    copy.segments.insert(copy.segments.begin(), Segment(0xDD, repeat(0, 2)));
    require(scanOf(copy.str()) == jpeg.scan, "restart interval 0 must be ignored");

    using Edit = std::function<void(Jpeg &)>;
    const std::pair<const char *, Edit> rejected[] = {
        { "no SOF0", [](Jpeg &j) { j.erase(0xC0); } },
        { "two SOF0", [](Jpeg &j) { j.segments.insert(j.segments.begin(), Segment(0xC0, *j.find(0xC0))); } },
        { "progressive", [](Jpeg &j) { for (auto &s : j.segments) { if (s.first == 0xC0) { s.first = 0xC2; } } } },
        { "SOF0 along with another SOF", [](Jpeg &j) { j.segments.insert(j.segments.begin(), Segment(0xC1, *j.find(0xC0))); } },
        { "SOF0 with extra data", [](Jpeg &j) { j.find(0xC0)->push_back(0); } },
        // SOF0缺少的内容恰好可以由下一段的开头补足：FF、取样系数0x11、量化表编号1
        // The missing content of SOF0 happens to be supplied by the beginning of the next segment: FF, sampling factors 0x11, table id 1
        { "SOF0 without the last component", [](Jpeg &j) {
             j.find(0xC0)->resize(12);
             for (auto it = j.segments.begin();; ++it) {
                 if (it->first == 0xC0) {
                     j.segments.insert(it + 1, Segment(0x11, repeat(0, 254)));
                     return;
                 }
             }
         } },
        { "12-bit", [](Jpeg &j) { (*j.find(0xC0))[0] = 12; } },
        { "height 0", [](Jpeg &j) { (*j.find(0xC0))[2] = 0; } },
        { "width 0", [](Jpeg &j) { (*j.find(0xC0))[4] = 0; } },
        { "gray", [](Jpeg &j) { (*j.find(0xC0))[5] = 1; j.find(0xC0)->resize(9); } },
        { "4:4:4", [](Jpeg &j) { (*j.find(0xC0))[7] = 0x11; } },
        { "4:4:0", [](Jpeg &j) { (*j.find(0xC0))[7] = 0x12; } },
        { "4:1:1", [](Jpeg &j) { (*j.find(0xC0))[7] = 0x41; } },
        { "chroma sampling", [](Jpeg &j) { (*j.find(0xC0))[10] = 0x12; } },
        { "non-interleaved", [](Jpeg &j) { *j.find(0xDA) = std::string("\x01\x01\x00\x00\x3F\x00", 6); } },
        { "scan of one component", [](Jpeg &j) { (*j.find(0xDA))[0] = 1; } },
        { "SOS with extra data", [](Jpeg &j) { j.find(0xDA)->push_back(0); } },
        { "invalid DRI", [](Jpeg &j) { j.segments.insert(j.segments.begin(), Segment(0xDD, repeat(1, 3))); } },
        { "16-bit quantization table", [](Jpeg &j) { (*j.find(0xDB))[0] = 0x10; } },
        { "partial quantization table", [](Jpeg &j) { j.find(0xDB)->pop_back(); } },
        { "partial Huffman table", [](Jpeg &j) { j.find(0xC4)->pop_back(); } },
    };
    for (auto &item : rejected) {
        copy = jpeg;
        item.second(copy);
        require(!packed(copy.str()), std::string(item.first) + " must be rejected");
    }
    auto data = jpeg.str();
    require(!packed(repeat(0, 2) + data.substr(2)), "jpeg must start with SOI");
    require(!packed(data.substr(0, 20) + "junk" + data.substr(20)), "junk between segments must be rejected");
    require(!packed(data.substr(0, 20) + eoi + std::string("\x00\x02", 2) + data.substr(20)), "EOI before SOS must be rejected");

    // 头部在任意位置截断
    // Headers truncated at any position
    for (size_t i = 0; i <= jpeg.header().size(); ++i) {
        require(!packed(data.substr(0, i)), "truncated jpeg must be rejected");
    }
}

void testDecoderReassembly() {
    const auto first = makeJpeg();
    const auto second = makeJpeg(2500);
    const auto packets = encode(first.str(), 700);
    const auto next = encode(second.str(), 700, -1, kStamp + 40);
    require(packets.size() == 5, "unexpected packet count");

    for (size_t lost = 0; lost < packets.size(); ++lost) {
        // 丢失任意一包都不输出该帧，且不影响下一帧
        // The frame is not output if any packet is lost, and the next one is not affected
        Decoder decoder;
        auto input = packets;
        input.erase(input.begin() + lost);
        decoder.input(input);
        decoder.input(next);
        require(decoder.frames.size() == 1, "only the complete frame is expected");
        checkRestored(decoder, 0, second);

        // 重复任意一包都不影响结果
        // The result is not affected by a duplicated packet
        Decoder duplicated;
        input = packets;
        input.insert(input.begin() + lost, packets[lost]);
        duplicated.input(input);
        require(duplicated.frames.size() == 1, "duplicated packet must be ignored");
        checkRestored(duplicated, 0, first);
    }

    // 提前到达的包被丢弃，补上缺口后可以继续
    // An early packet is discarded, reassembly goes on once the gap is filled
    Decoder decoder;
    decoder.input({ packets[0], packets[2], packets[1], packets[2], packets[3], packets[4] });
    require(decoder.frames.size() == 1, "reassembly must go on after the gap is filled");
    checkRestored(decoder, 0, first);

    // 时间戳不同的分片不能拼接
    // Fragments with different timestamps must not be joined
    decoder.frames.clear();
    decoder.input(packets[0]);
    auto payload = payloadOf(packets[1]);
    decoder.input(payload, false, kStamp + 40);
    decoder.input({ packets[1], packets[2], packets[3], packets[4] });
    require(decoder.frames.empty(), "frame must be dropped when the timestamp changes");

    // 首包不合法时只丢弃该包，不影响未收完的帧
    // An invalid first packet is discarded alone, the unfinished frame is not affected
    decoder.input({ packets[0], packets[1] });
    decoder.input(fragment(0, 1, 255, withTables(repeat(1, 128), "x"), 0, 6), true);
    decoder.input(fragment(0, 1, 255, withTables(repeat(1, 128), "x"), 8, 0), true);
    decoder.input({ packets[2], packets[3], packets[4] });
    require(decoder.frames.size() == 1, "invalid first packet must not affect the unfinished frame");
    checkRestored(decoder, 0, first);

    // 分片的Type、Q、宽高与首包不同时，以首包为准
    // The first packet prevails when type, Q or resolution of later fragments differ
    decoder.frames.clear();
    decoder.input(fragment(0, 1, 50, "abc"), false);
    decoder.input(fragment(3, 0, 0, "def", 1, 1), true);
    require(decoder.pixType() == 1 && parseJpeg(decoder.data()).scan == "abcdef\xFF\xD9", "the first packet must prevail");

    // 发送端保留了EOI(包括被切在两包之间)时不重复添加；没有扫描数据时不输出
    // EOI is not added again if the sender kept it (even split between two packets); nothing is output without scan data
    decoder.frames.clear();
    decoder.input(fragment(0, 1, 50, "abc\xFF"), false);
    decoder.input(fragment(4, 1, 50, "\xD9"), true);
    require(parseJpeg(decoder.data()).scan == "abc\xFF\xD9", "EOI must not be duplicated");
    decoder.input(fragment(0, 1, 50, ""), true);
    decoder.input(fragment(0, 1, 50, "\xFF\xD9"), true);
    require(decoder.frames.size() == 1, "frame without scan data must not be output");
}

void testDecoderQuantTables() {
    auto tablesOf = [](const Decoder &decoder) { return parseJpeg(decoder.data(decoder.frames.size() - 1)).join(0xDB); };
    auto dqt = [](const std::string &luma, const std::string &chroma) { return '\x00' + luma + '\x01' + chroma; };

    // Q为50时等于T.81的基准表，其他值按RFC 2435 4.2节缩放并限制在1~255
    // The base tables of T.81 are used when Q is 50, others are scaled by RFC 2435 section 4.2 and limited to 1 to 255
    const auto base = makeJpeg().join(0xDB);
    for (int q = 1; q <= 99; ++q) {
        Decoder decoder;
        decoder.input(fragment(0, 1, q, "abc"), true);
        auto expected = base;
        for (size_t i = 0; i < base.size(); ++i) {
            if (i % 65) {
                int value = ((uint8_t)base[i] * (q < 50 ? 5000 / q : 200 - q * 2) + 50) / 100;
                expected[i] = (char)(value < 1 ? 1 : value > 255 ? 255 : value);
            }
        }
        require(tablesOf(decoder) == expected, "unexpected quantization tables for Q:" + std::to_string(q));
    }

    Decoder decoder;
    auto a = repeat(3, 64), b = repeat(5, 64), c = repeat(7, 64);
    decoder.input(fragment(0, 0, 200, ""), true);
    decoder.input(fragment(0, 0, 200, quantHeader(0) + "abc"), true);
    require(decoder.frames.empty(), "tables of Q 200 are unknown yet");

    // 记住Q值对应的量化表，即使该帧没有收完；再次携带时更新
    // Tables are remembered for the Q value even if the frame is not finished; they are updated when carried again
    decoder.input(fragment(0, 0, 200, withTables(a + b, "abc")), false);
    decoder.input(fragment(0, 0, 200, quantHeader(0) + "abc"), true);
    require(decoder.pixType() == 0 && tablesOf(decoder) == dqt(a, b), "remembered tables must be used");
    decoder.input(fragment(0, 0, 200, withTables(b + c, "abc")), true);
    decoder.input(fragment(0, 0, 200, quantHeader(0) + "abc"), true);
    require(decoder.frames.size() == 3 && tablesOf(decoder) == dqt(b, c), "updated tables must be used");
    decoder.input(fragment(0, 0, 201, quantHeader(0) + "abc"), true);
    require(decoder.frames.size() == 3, "tables of another Q must not be used");

    // 只有一张表时三个分量共用
    // A single table is shared by all components
    decoder.input(fragment(0, 1, 255, withTables(a, "abc")), true);
    auto jpeg = parseJpeg(decoder.data(3));
    auto &sof = *jpeg.find(0xC0);
    require(jpeg.join(0xDB) == '\x00' + a && sof[8] == 0 && sof[11] == 0 && sof[14] == 0, "a single table must be shared");
    decoder.input(fragment(0, 1, 255, quantHeader(0) + "abc"), true);
    require(decoder.frames.size() == 4, "tables are mandatory for Q 255");

    // 精度字段填错不影响8位精度的量化表
    // A wrong precision field does not affect 8-bit quantization tables
    for (int precision : { 0x01, 0x02, 0x03, 0xFC, 0xFF }) {
        for (auto &tables : { a, a + b }) {
            Decoder other;
            other.input(fragment(0, 1, 255, quantHeader(tables.size(), precision) + tables + "abc"), true);
            auto message = "precision field must be ignored:" + std::to_string(precision);
            require(other.frames.size() == 1 && parseJpeg(other.data()).scan == "abc\xFF\xD9", message);
            require(tablesOf(other) == (tables.size() == 64 ? '\x00' + a : dqt(a, b)), message);
        }
    }
}

void testDecoderMalformed() {
    Decoder decoder;
    auto tables = repeat(1, 128);
    for (int type = 0; type < 256; ++type) {
        if ((type & ~64) > 1) {
            decoder.input(fragment(0, type, 50, repeat(1, 100)), true);
        }
    }
    for (int q : { 0, 100, 127 }) {
        decoder.input(fragment(0, 1, q, withTables(tables, "abc")), true);
    }
    for (int length : { 1, 63, 65, 127, 129, 192, 256 }) {
        // 192与256为包含16位精度量化表时的长度
        // 192 and 256 are the lengths when there are 16-bit quantization tables
        for (int precision : { 0, 1, 3 }) {
            decoder.input(fragment(0, 1, 255, quantHeader(length, precision) + repeat(1, length) + "abc"), true);
        }
    }
    decoder.input(fragment(0, 1, 255, quantHeader(65535) + tables + "abc"), true);
    // 在任意位置截断的首包
    // First packet truncated at any position
    auto payload = fragment(0, 1, 255, withTables(tables, ""), 8, 6, 4);
    for (size_t i = 0; i <= payload.size(); ++i) {
        decoder.input(payload.substr(0, i), true);
    }
    // 填充长度超过负载长度
    // Padding longer than the payload
    RtpInfo info(0x2233, 1400, 90000, 26, 0, 0);
    payload = fragment(0, 1, 50, "abc\xFF");
    auto rtp = info.makeRtp(TrackVideo, payload.data(), payload.size(), true, kStamp);
    rtp->getHeader()->padding = 1;
    decoder.input(rtp);
    require(decoder.frames.empty(), "malformed packets must be discarded");

    // 整帧不能超过kMaxRtpReassemblySize，超过后丢弃，且不影响下一帧
    // A frame must not exceed kMaxRtpReassemblySize, it is dropped in that case and the next one is not affected
    auto chunk = repeat(1, 65000);
    for (size_t limit : { kMaxRtpReassemblySize - 100000, kMaxRtpReassemblySize }) {
        for (size_t offset = 0; offset < limit; offset += chunk.size()) {
            decoder.input(fragment(offset, 1, 50, chunk), offset + chunk.size() >= limit);
        }
        require(decoder.frames.size() == 1 && decoder.frames[0]->size() <= kMaxRtpReassemblySize, "oversized frame must be dropped");
    }
    decoder.input(fragment(0, 1, 50, "abc"), true);
    require(decoder.frames.size() == 2, "decoder must recover from an oversized frame");
}

} // namespace

int main() {
    try {
        testRoundTrip();
        testEncoderResolution();
        testEncoderQuantTables();
        testEncoderHeaders();
        testDecoderReassembly();
        testDecoderQuantTables();
        testDecoderMalformed();
    } catch (std::exception &ex) {
        std::cerr << "unexpected exception: " << ex.what() << std::endl;
        return 1;
    }
    return 0;
}
