/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

// 依据 RFC 2435 (RTP Payload Format for JPEG-compressed Video) 与 ITU-T T.81 实现
// Implemented according to RFC 2435 (RTP Payload Format for JPEG-compressed Video) and ITU-T T.81

#include "JPEGRtp.h"
#include <algorithm>
#include <cstring>
#include <numeric>
#include "JPEG.h"

using namespace toolkit;

namespace mediakit {

// jpeg标记，T.81 表B.1
// JPEG markers, T.81 Table B.1
enum : uint8_t {
    kTEM = 0x01,
    kSOF0 = 0xC0,
    kDHT = 0xC4,
    kJPG = 0xC8,
    kSOF15 = 0xCF,
    kRST0 = 0xD0,
    kSOI = 0xD8,
    kEOI = 0xD9,
    kSOS = 0xDA,
    kDQT = 0xDB,
    kDRI = 0xDD,
};

// rtp负载中的各个头，RFC 2435 3.1节、3.1.7节、3.1.8节
// Headers in the RTP payload, RFC 2435 sections 3.1, 3.1.7 and 3.1.8
static constexpr size_t kMainHeaderSize = 8;
static constexpr size_t kRestartHeaderSize = 4;
static constexpr size_t kQuantHeaderSize = 4;

// Type字段，RFC 2435 4.1节
// Type field, RFC 2435 section 4.1
static constexpr uint8_t kType422 = 0;
static constexpr uint8_t kType420 = 1;
static constexpr uint8_t kTypeRestart = 64;

static constexpr uint8_t kDynamicQ = 255;
static constexpr size_t kQuantTableSize = 64;
static constexpr size_t kEOISize = 2;

// 基准量化表，T.81 表K.1(亮度)与表K.2(色度)，已按zig-zag顺序排列
// Base quantization tables, T.81 Table K.1 (luminance) and Table K.2 (chrominance), in zig-zag order
static const uint8_t kBaseQuantTables[2 * kQuantTableSize] = {
    16, 11, 12, 14, 12, 10, 16, 14, 13, 14, 18, 17, 16, 19, 24, 40,
    26, 24, 22, 22, 24, 49, 35, 37, 29, 40, 58, 51, 61, 60, 57, 51,
    56, 55, 64, 72, 92, 78, 64, 68, 87, 69, 55, 56, 80, 109, 81, 87,
    95, 98, 103, 104, 103, 62, 77, 113, 121, 112, 100, 120, 92, 101, 103, 99,

    17, 18, 18, 24, 21, 24, 47, 26, 26, 47, 99, 66, 56, 66, 99, 99,
    99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99,
    99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99,
    99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99,
};

// 包含4张标准霍夫曼表的DHT段，每张表依次为：类别与编号、各码长的码字个数(16字节)、码字对应的值
// DHT segment holding the 4 standard Huffman tables, each one is: class and id, number of codes of each length (16 bytes), values
static const uint8_t kHuffmanSegment[] = {
    0xFF, kDHT, 0x01, 0xA2,
    // 亮度DC，T.81 表K.3
    // Luminance DC, T.81 Table K.3
    0x00,
    0x00, 0x01, 0x05, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0A, 0x0B,
    // 亮度AC，T.81 表K.5
    // Luminance AC, T.81 Table K.5
    0x10,
    0x00, 0x02, 0x01, 0x03, 0x03, 0x02, 0x04, 0x03, 0x05, 0x05, 0x04, 0x04, 0x00, 0x00, 0x01, 0x7D,
    0x01, 0x02, 0x03, 0x00, 0x04, 0x11, 0x05, 0x12, 0x21, 0x31, 0x41, 0x06, 0x13, 0x51, 0x61, 0x07,
    0x22, 0x71, 0x14, 0x32, 0x81, 0x91, 0xA1, 0x08, 0x23, 0x42, 0xB1, 0xC1, 0x15, 0x52, 0xD1, 0xF0,
    0x24, 0x33, 0x62, 0x72, 0x82, 0x09, 0x0A, 0x16, 0x17, 0x18, 0x19, 0x1A, 0x25, 0x26, 0x27, 0x28,
    0x29, 0x2A, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3A, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49,
    0x4A, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5A, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69,
    0x6A, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7A, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89,
    0x8A, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9A, 0xA2, 0xA3, 0xA4, 0xA5, 0xA6, 0xA7,
    0xA8, 0xA9, 0xAA, 0xB2, 0xB3, 0xB4, 0xB5, 0xB6, 0xB7, 0xB8, 0xB9, 0xBA, 0xC2, 0xC3, 0xC4, 0xC5,
    0xC6, 0xC7, 0xC8, 0xC9, 0xCA, 0xD2, 0xD3, 0xD4, 0xD5, 0xD6, 0xD7, 0xD8, 0xD9, 0xDA, 0xE1, 0xE2,
    0xE3, 0xE4, 0xE5, 0xE6, 0xE7, 0xE8, 0xE9, 0xEA, 0xF1, 0xF2, 0xF3, 0xF4, 0xF5, 0xF6, 0xF7, 0xF8,
    0xF9, 0xFA,
    // 色度DC，T.81 表K.4
    // Chrominance DC, T.81 Table K.4
    0x01,
    0x00, 0x03, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0A, 0x0B,
    // 色度AC，T.81 表K.6
    // Chrominance AC, T.81 Table K.6
    0x11,
    0x00, 0x02, 0x01, 0x02, 0x04, 0x04, 0x03, 0x04, 0x07, 0x05, 0x04, 0x04, 0x00, 0x01, 0x02, 0x77,
    0x00, 0x01, 0x02, 0x03, 0x11, 0x04, 0x05, 0x21, 0x31, 0x06, 0x12, 0x41, 0x51, 0x07, 0x61, 0x71,
    0x13, 0x22, 0x32, 0x81, 0x08, 0x14, 0x42, 0x91, 0xA1, 0xB1, 0xC1, 0x09, 0x23, 0x33, 0x52, 0xF0,
    0x15, 0x62, 0x72, 0xD1, 0x0A, 0x16, 0x24, 0x34, 0xE1, 0x25, 0xF1, 0x17, 0x18, 0x19, 0x1A, 0x26,
    0x27, 0x28, 0x29, 0x2A, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3A, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48,
    0x49, 0x4A, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5A, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68,
    0x69, 0x6A, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7A, 0x82, 0x83, 0x84, 0x85, 0x86, 0x87,
    0x88, 0x89, 0x8A, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9A, 0xA2, 0xA3, 0xA4, 0xA5,
    0xA6, 0xA7, 0xA8, 0xA9, 0xAA, 0xB2, 0xB3, 0xB4, 0xB5, 0xB6, 0xB7, 0xB8, 0xB9, 0xBA, 0xC2, 0xC3,
    0xC4, 0xC5, 0xC6, 0xC7, 0xC8, 0xC9, 0xCA, 0xD2, 0xD3, 0xD4, 0xD5, 0xD6, 0xD7, 0xD8, 0xD9, 0xDA,
    0xE2, 0xE3, 0xE4, 0xE5, 0xE6, 0xE7, 0xE8, 0xE9, 0xEA, 0xF2, 0xF3, 0xF4, 0xF5, 0xF6, 0xF7, 0xF8,
    0xF9, 0xFA,
};
static_assert(sizeof(kHuffmanSegment) == 2 + 0x01A2, "DHT segment length mismatch");

// kHuffmanSegment中各张表的位置(从码字个数开始)，下标为[0:DC 1:AC][0:亮度 1:色度]
// Position of each table in kHuffmanSegment (starting at the code counts), indexed by [0:DC 1:AC][0:luminance 1:chrominance]
static const uint8_t *const kHuffmanTables[2][2] = {
    { kHuffmanSegment + 5, kHuffmanSegment + 213 },
    { kHuffmanSegment + 34, kHuffmanSegment + 242 },
};

static uint16_t readBE16(const uint8_t *ptr) {
    return (uint16_t)((ptr[0] << 8) | ptr[1]);
}

////////////////////////////////////////////////////////////////////////////////////

// 依据Q值(1~99)计算亮度与色度量化表，RFC 2435 4.2节
// Compute the luminance and chrominance quantization tables from the Q value (1 to 99), RFC 2435 section 4.2
static std::string makeQuantTables(uint8_t q) {
    int scale = q <= 50 ? 5000 / q : 200 - 2 * q;
    std::string tables;
    tables.reserve(sizeof(kBaseQuantTables));
    for (int base : kBaseQuantTables) {
        int value = (base * scale + 50) / 100;
        tables.push_back((char)(std::max)(1, (std::min)(255, value)));
    }
    return tables;
}

// 生成SOI到SOS的jpeg头；tables为1张或2张量化表，width与height以8像素为单位
// Generate the JPEG headers from SOI to SOS; tables holds 1 or 2 quantization tables, width and height are in units of 8 pixels
static void appendJpegHeader(BufferLikeString &out, uint8_t type, uint8_t width, uint8_t height, uint16_t restart_interval, const std::string &tables) {
    auto append = [&](const uint8_t *data, size_t size) { out.append((const char *)data, size); };
    size_t table_count = tables.size() / kQuantTableSize;
    // 只有一张量化表时，色度与亮度共用
    // Chrominance shares the luminance table when there is only one
    uint8_t chroma_table = table_count > 1 ? 1 : 0;
    uint16_t pixel_width = width * 8;
    uint16_t pixel_height = height * 8;

    // SOI与JFIF APP0固定为20字节，参考JPEGFrame::kJFIFSize；
    // SOF0放在量化表之前，因为JPEGTrack靠搜索SOF0标记获取宽高，而量化表的内容可能恰好与该标记相同
    // SOI and the JFIF APP0 always take 20 bytes, see JPEGFrame::kJFIFSize;
    // SOF0 goes before the quantization tables, since JPEGTrack searches for the SOF0 marker to get the resolution
    // and the content of a quantization table may happen to be the same as that marker
    const uint8_t head[] = {
        0xFF, kSOI,
        0xFF, 0xE0, 0x00, 0x10, 'J', 'F', 'I', 'F', 0x00, 0x01, 0x01, 0x00, 0x00, 0x01, 0x00, 0x01, 0x00, 0x00,
        0xFF, kSOF0, 0x00, 0x11, 0x08,
        (uint8_t)(pixel_height >> 8), (uint8_t)pixel_height, (uint8_t)(pixel_width >> 8), (uint8_t)pixel_width, 0x03,
        0x01, (uint8_t)(type == kType420 ? 0x22 : 0x21), 0x00,
        0x02, 0x11, chroma_table,
        0x03, 0x11, chroma_table,
        0xFF, kDQT, 0x00, (uint8_t)(2 + table_count * (1 + kQuantTableSize)),
    };
    append(head, sizeof(head));
    for (size_t i = 0; i < table_count; ++i) {
        out.push_back((char)i);
        out.append(tables.data() + i * kQuantTableSize, kQuantTableSize);
    }
    if (restart_interval) {
        const uint8_t dri[] = { 0xFF, kDRI, 0x00, 0x04, (uint8_t)(restart_interval >> 8), (uint8_t)restart_interval };
        append(dri, sizeof(dri));
    }
    append(kHuffmanSegment, sizeof(kHuffmanSegment));
    static const uint8_t sos[] = { 0xFF, kSOS, 0x00, 0x0C, 0x03, 0x01, 0x00, 0x02, 0x11, 0x03, 0x11, 0x00, 0x3F, 0x00 };
    append(sos, sizeof(sos));
}

// 帧缓存的容量，取2的整数次幂，因此不会超过kMaxRtpReassemblySize
// Capacity of the frame buffer, always a power of two, therefore it does not exceed kMaxRtpReassemblySize
static size_t getBufferCapacity(size_t frame_size) {
    size_t capacity = 16 * 1024;
    while (capacity < frame_size) {
        capacity *= 2;
    }
    return capacity;
}

// 获取首包对应的量化表，并把ptr移动到扫描数据；返回空代表该包不合法
// Get the quantization tables of the first packet and move ptr to the scan data; an empty result means the packet is invalid
std::string JPEGRtpDecoder::parseQuantTables(uint8_t q, const uint8_t *&ptr, const uint8_t *end) {
    if (q < 128) {
        // 0与100~127为保留值
        // 0 and 100 to 127 are reserved
        return q >= 1 && q <= 99 ? makeQuantTables(q) : std::string();
    }
    if (end - ptr < (ptrdiff_t)kQuantHeaderSize) {
        return std::string();
    }
    size_t length = readBE16(ptr + 2);
    ptr += kQuantHeaderSize;
    if (length > (size_t)(end - ptr)) {
        return std::string();
    }
    if (!length) {
        // 沿用之前收到的量化表；Q为255时每帧都必须携带，不会有记录
        // Reuse the tables received before; they are mandatory in every frame when Q is 255, so there is no record of it
        auto it = _quant_tables.find(q);
        return it == _quant_tables.end() ? std::string() : it->second;
    }
    if (length != kQuantTableSize && length != 2 * kQuantTableSize) {
        // 只支持1张或2张8位精度的量化表；不检查精度字段，这样填错该字段的发送端仍可播放
        // Only 1 or 2 quantization tables of 8-bit precision are supported; the precision field is not checked, so senders that fill it wrongly still work
        return std::string();
    }
    std::string tables((const char *)ptr, length);
    ptr += length;
    if (q != kDynamicQ) {
        _quant_tables[q] = tables;
    }
    return tables;
}

bool JPEGRtpDecoder::inputRtp(const RtpPacket::Ptr &rtp, bool key_pos) {
    auto size = rtp->getPayloadSize();
    // 填充长度不合法时，负载长度会下溢成极大的值
    // The payload size underflows to a huge value when the padding length is invalid
    if (size < kMainHeaderSize || size > rtp->size()) {
        return false;
    }
    const uint8_t *ptr = rtp->getPayload();
    auto end = ptr + size;
    size_t offset = (ptr[1] << 16) | (ptr[2] << 8) | ptr[3];
    uint8_t type = ptr[4];
    uint8_t q = ptr[5];
    uint8_t width = ptr[6];
    uint8_t height = ptr[7];
    ptr += kMainHeaderSize;

    uint16_t restart_interval = 0;
    if (type & kTypeRestart) {
        if (end - ptr < (ptrdiff_t)kRestartHeaderSize) {
            return false;
        }
        restart_interval = readBE16(ptr);
        ptr += kRestartHeaderSize;
        type &= ~kTypeRestart;
    }
    if (type != kType422 && type != kType420) {
        DebugL << "Unsupported jpeg rtp type:" << (int)type;
        return false;
    }

    if (offset == 0) {
        std::string tables;
        if (width && height) {
            tables = parseQuantTables(q, ptr, end);
        }
        if (tables.empty()) {
            DebugL << "Invalid jpeg rtp header, q:" << (int)q << ", width:" << width * 8 << ", height:" << height * 8;
            return false;
        }
        // 新的一帧开始，未收完的旧帧直接丢弃；按上一帧的长度预留内存，避免追加时反复扩容拷贝
        // A new frame starts, an unfinished one is discarded; reserve memory according to the previous frame to avoid copying again while appending
        _buffer = std::make_shared<BufferLikeString>();
        _buffer->reserve(getBufferCapacity(_last_frame_size));
        appendJpegHeader(*_buffer, type, width, height, restart_interval, tables);
        _header_size = _buffer->size();
        _stamp = rtp->getStamp();
        _type = type;
    } else if (!_buffer) {
        return false;
    } else if (_stamp != rtp->getStamp()) {
        _buffer = nullptr;
        return false;
    } else if (offset != _buffer->size() - _header_size) {
        // 重复或提前到达的包，保留当前帧，等待缺少的包
        // Duplicated or early packet, keep the current frame and wait for the missing one
        return false;
    }

    size_t len = end - ptr;
    size_t frame_size = _buffer->size() + len + kEOISize;
    if (frame_size > kMaxRtpReassemblySize) {
        DebugL << "Jpeg frame is too large, dropped";
        _buffer = nullptr;
        return false;
    }
    if (frame_size > _buffer->capacity()) {
        _buffer->reserve(getBufferCapacity(frame_size));
    }
    _buffer->append((const char *)ptr, len);
    if (rtp->getHeader()->mark) {
        outputFrame();
    }
    return false;
}

void JPEGRtpDecoder::outputFrame() {
    auto buffer = std::move(_buffer);
    _buffer = nullptr;

    auto tail = (const uint8_t *)buffer->data() + buffer->size() - kEOISize;
    // 发送端可能没有去掉EOI
    // The sender may not have removed the EOI
    bool have_eoi = tail[0] == 0xFF && tail[1] == kEOI;
    if (buffer->size() == _header_size + (have_eoi ? kEOISize : 0)) {
        // 没有扫描数据
        // No scan data
        return;
    }
    if (!have_eoi) {
        buffer->push_back((char)0xFF);
        buffer->push_back((char)kEOI);
    }
    _last_frame_size = buffer->size();
    // RFC 2435规定时间戳单位为90000Hz
    // RFC 2435 defines the timestamp unit as 90000Hz
    uint64_t stamp = _stamp / 90;
    RtpCodec::inputFrame(std::make_shared<JPEGFrame<FrameFromBuffer<FrameFromPtr>>>(_type, CodecJPEG, std::move(buffer), stamp, stamp));
}

////////////////////////////////////////////////////////////////////////////////////

// 打包所需的jpeg信息，指针均指向输入数据
// JPEG information needed for packetization, all pointers refer to the input data
struct JpegInfo {
    uint8_t type;
    uint16_t width;
    uint16_t height;
    uint16_t restart_interval = 0;
    // 亮度与色度量化表
    // Luminance and chrominance quantization tables
    const uint8_t *quant_tables[2];
    // SOS段之后、EOI之前的数据
    // Data after the SOS segment and before the EOI
    const uint8_t *scan;
    size_t scan_size;
};

// 从SOI开始逐段解析jpeg，成功返回nullptr，否则返回该jpeg不能用RFC 2435打包的原因
// Parse the JPEG segment by segment from SOI, return nullptr on success, otherwise the reason why RFC 2435 can not carry it
static const char *parseJpeg(const uint8_t *ptr, size_t size, JpegInfo &info) {
    auto end = ptr + size;
    if (size < 2 || ptr[0] != 0xFF || ptr[1] != kSOI) {
        return "SOI not found";
    }
    ptr += 2;

    const uint8_t *sof = nullptr;
    const uint8_t *quant_tables[4] = { nullptr };
    // 每个编号对应的标准霍夫曼表，为空代表没有定义或不是标准表；完全没有霍夫曼表的jpeg(MJPEG常见)使用标准表
    // The standard Huffman table each id refers to, null when it is not defined or not a standard one;
    // a JPEG without any Huffman table (common for MJPEG) uses the standard ones
    const uint8_t *huffman_tables[2][4] = {
        { kHuffmanTables[0][0], kHuffmanTables[0][1] },
        { kHuffmanTables[1][0], kHuffmanTables[1][1] },
    };
    bool have_huffman = false;

    while (true) {
        if (ptr == end || *ptr != 0xFF) {
            return "marker not found";
        }
        // 标记之前允许有任意个0xFF填充
        // Any number of 0xFF fill bytes may precede a marker
        while (ptr != end && *ptr == 0xFF) {
            ++ptr;
        }
        if (end - ptr < 3) {
            return "header is truncated";
        }
        uint8_t marker = *ptr++;
        if (marker <= kTEM || (marker >= kRST0 && marker <= kEOI)) {
            // 这些标记没有长度字段，不应出现在SOS之前
            // These markers have no length field and are not expected before SOS
            return "unexpected marker";
        }
        size_t segment_size = readBE16(ptr);
        if (segment_size < 2 || segment_size > (size_t)(end - ptr)) {
            return "segment is truncated";
        }
        auto segment = ptr + 2;
        ptr += segment_size;
        size_t len = ptr - segment;

        if (marker == kDQT) {
            for (; segment != ptr; segment += 1 + kQuantTableSize) {
                // 高4位为精度，基线jpeg必须为0；低4位为编号0~3
                // The high 4 bits are the precision, must be 0 for baseline JPEG; the low 4 bits are the id, 0 to 3
                if (segment[0] > 3 || (size_t)(ptr - segment) < 1 + kQuantTableSize) {
                    return "invalid quantization table";
                }
                quant_tables[segment[0]] = segment + 1;
            }
        } else if (marker == kDHT) {
            while (segment != ptr) {
                // 高4位为类别0(DC)或1(AC)，低4位为编号0~3
                // The high 4 bits are the class, 0 (DC) or 1 (AC); the low 4 bits are the id, 0 to 3
                uint8_t table_class = segment[0] >> 4;
                uint8_t table_id = segment[0] & 0x0F;
                auto table = segment + 1;
                if (table_class > 1 || table_id > 3 || ptr - table < 16) {
                    return "invalid Huffman table";
                }
                // 先与标准表比较，标准DC表都有12个值，标准AC表都有162个值
                // Compare with the standard tables first, standard DC tables have 12 values and standard AC tables have 162
                size_t max_value_count = ptr - table - 16;
                size_t value_count = table_class ? 162 : 12;
                const uint8_t *same_table = nullptr;
                for (auto standard : kHuffmanTables[table_class]) {
                    if (value_count <= max_value_count && !memcmp(table, standard, 16 + value_count)) {
                        same_table = standard;
                        break;
                    }
                }
                if (!same_table) {
                    // 非标准表，值的个数为16个码长的码字个数之和
                    // Not a standard table, the number of values is the sum of the code counts of the 16 lengths
                    value_count = std::accumulate(table, table + 16, 0);
                    if (value_count > max_value_count) {
                        return "invalid Huffman table";
                    }
                }
                if (!have_huffman) {
                    have_huffman = true;
                    memset(huffman_tables, 0, sizeof(huffman_tables));
                }
                huffman_tables[table_class][table_id] = same_table;
                segment = table + 16 + value_count;
            }
        } else if (marker == kDRI) {
            if (len != 2) {
                return "invalid restart interval";
            }
            info.restart_interval = readBE16(segment);
        } else if (marker == kSOF0) {
            if (sof || len != 6 + 3 * 3 || segment[0] != 8 || segment[5] != 3) {
                return "not an 8-bit image with 3 components";
            }
            sof = segment;
        } else if (marker > kSOF0 && marker <= kSOF15 && marker != kJPG) {
            return "not a baseline jpeg";
        } else if (marker == kSOS) {
            if (!sof) {
                return "SOF0 not found";
            }
            if (len != 1 + 3 * 2 + 3 || segment[0] != 3) {
                return "not a single interleaved scan";
            }
            for (int i = 0; i < 3; ++i) {
                // SOF0的分量为：编号、取样系数、量化表编号；SOS的分量为：编号、霍夫曼表编号。
                // rtp不传输分量编号，接收端固定按Y、Cb、Cr的顺序处理，所以不检查编号
                // A component in SOF0 is: id, sampling factors, quantization table id; in SOS it is: id, Huffman table ids.
                // Component ids are not carried over RTP and receivers always assume the order Y, Cb, Cr, so ids are not checked
                uint8_t quant_id = sof[6 + 3 * i + 2];
                uint8_t dc_id = segment[1 + 2 * i + 1] >> 4;
                uint8_t ac_id = segment[1 + 2 * i + 1] & 0x0F;
                int is_chroma = i > 0;
                if (dc_id > 3 || ac_id > 3 || huffman_tables[0][dc_id] != kHuffmanTables[0][is_chroma]
                    || huffman_tables[1][ac_id] != kHuffmanTables[1][is_chroma]) {
                    return "Huffman tables are not the standard ones";
                }
                if (quant_id > 3 || !quant_tables[quant_id]) {
                    return "quantization table not found";
                }
            }
            break;
        }
        // 其他段(APPn、COM等)按长度跳过
        // Other segments (APPn, COM, etc.) are skipped according to their length
    }

    info.height = readBE16(sof + 1);
    info.width = readBE16(sof + 3);
    if (!info.width || !info.height) {
        return "invalid resolution";
    }
    // 三个分量的取样系数
    // Sampling factors of the 3 components
    if ((sof[7] != 0x21 && sof[7] != 0x22) || sof[10] != 0x11 || sof[13] != 0x11) {
        return "sampling is neither 4:2:0 nor 4:2:2";
    }
    info.type = sof[7] == 0x22 ? kType420 : kType422;
    if (sof[11] != sof[14]) {
        return "Cb and Cr use different quantization tables";
    }
    info.quant_tables[0] = quant_tables[sof[8]];
    info.quant_tables[1] = quant_tables[sof[11]];

    // 从尾部查找EOI，去掉EOI以及其后的多余数据；没有EOI时保留到结尾
    // Search the EOI from the tail, remove it and the extra data after it; keep everything if there is no EOI
    info.scan = ptr;
    info.scan_size = end - ptr;
    for (auto tail = end - 1; tail > ptr; --tail) {
        if (tail[0] == kEOI && tail[-1] == 0xFF) {
            info.scan_size = tail - 1 - ptr;
            break;
        }
    }
    if (!info.scan_size) {
        return "no scan data";
    }
    if (info.scan_size > kMaxRtpReassemblySize) {
        // 分片偏移只有24位
        // The fragment offset has only 24 bits
        return "scan data is too large";
    }
    return nullptr;
}

// 像素转换为以8像素为单位，超过2040像素时RFC 2435无法表示，填0
// Convert pixels to units of 8 pixels, RFC 2435 can not express more than 2040 pixels, use 0 in that case
static uint8_t toBlocks(uint16_t pixels) {
    int blocks = (pixels + 7) / 8;
    return blocks > 255 ? 0 : (uint8_t)blocks;
}

bool JPEGRtpEncoder::inputFrame(const Frame::Ptr &frame) {
    if (frame->size() <= frame->prefixSize()) {
        return false;
    }
    JpegInfo info;
    auto error = parseJpeg((const uint8_t *)frame->data() + frame->prefixSize(), frame->size() - frame->prefixSize(), info);
    if (error) {
        DebugL << "Jpeg can not be packed as rtp: " << error;
        return true;
    }

    uint8_t width = toBlocks(info.width);
    uint8_t height = toBlocks(info.height);
    if ((!width || !height) && !_resolution_warned) {
        _resolution_warned = true;
        WarnL << "Jpeg resolution exceeds the limit of rtp(2040x2040): " << info.width << "x" << info.height;
    }

    // 同一帧各个包的头只有分片偏移(第1~3字节)不同
    // Headers of all packets of a frame are the same except for the fragment offset (bytes 1 to 3)
    uint8_t header[kMainHeaderSize + kRestartHeaderSize + kQuantHeaderSize + 2 * kQuantTableSize] = { 0 };
    header[4] = info.type | (info.restart_interval ? kTypeRestart : 0);
    header[5] = kDynamicQ;
    header[6] = width;
    header[7] = height;
    auto ptr = header + kMainHeaderSize;
    if (info.restart_interval) {
        // 重启间隔未与rtp包对齐，F、L置1且计数为0x3FFF，代表需要收齐整帧再解码
        // Restart intervals are not aligned with packets, F and L are 1 and the count is 0x3FFF: decode after receiving the whole frame
        *ptr++ = (uint8_t)(info.restart_interval >> 8);
        *ptr++ = (uint8_t)info.restart_interval;
        *ptr++ = 0xFF;
        *ptr++ = 0xFF;
    }
    // 之后的量化表只在首包携带：MBZ、精度(均为8位)、长度、亮度表、色度表
    // The quantization tables below are only in the first packet: MBZ, precision (all 8-bit), length, luminance table, chrominance table
    size_t common_size = ptr - header;
    ptr[3] = 2 * kQuantTableSize;
    ptr += kQuantHeaderSize;
    memcpy(ptr, info.quant_tables[0], kQuantTableSize);
    memcpy(ptr + kQuantTableSize, info.quant_tables[1], kQuantTableSize);
    size_t header_size = common_size + kQuantHeaderSize + 2 * kQuantTableSize;

    auto max_size = getRtpInfo().getMaxSize();
    if (header_size >= max_size) {
        DebugL << "Mtu is too small for jpeg rtp header, max payload size:" << max_size;
        return true;
    }

    auto pts = frame->pts();
    for (size_t offset = 0; offset < info.scan_size;) {
        auto len = (std::min)(max_size - header_size, info.scan_size - offset);
        auto rtp = getRtpInfo().makeRtp(TrackVideo, nullptr, header_size + len, offset + len == info.scan_size, pts);
        auto payload = rtp->getPayload();
        memcpy(payload, header, kMainHeaderSize);
        payload[1] = (uint8_t)(offset >> 16);
        payload[2] = (uint8_t)(offset >> 8);
        payload[3] = (uint8_t)offset;
        if (header_size > kMainHeaderSize) {
            memcpy(payload + kMainHeaderSize, header + kMainHeaderSize, header_size - kMainHeaderSize);
        }
        memcpy(payload + header_size, info.scan + offset, len);
        offset += len;
        header_size = common_size;
        RtpCodec::inputRtp(rtp, false);
    }
    return true;
}

} // namespace mediakit
