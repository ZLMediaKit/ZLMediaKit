/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#include <cstring>
#include <iostream>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "Extension/Factory.h"
#include "Common/MediaSink.h"
#include "Rtsp/RtpCodec.h"
#include "Rtsp/Rtsp.h"
#include "Rtsp/RtspMuxer.h"
#include "ext-codec/MP3.h"
#include "ext-codec/MP3Rtp.h"

#if defined(ENABLE_RTPPROXY)
#include "Rtp/GB28181Process.h"
#include "Rtp/RawEncoder.h"
#include "ext-codec/G711.h"
#endif

using namespace mediakit;

namespace {

const size_t kMP3FrameSize = 417;

bool check(bool ok, const char *msg) {
    if (!ok) {
        std::cerr << "[FAIL] " << msg << std::endl;
    }
    return ok;
}

uint16_t bswap16(uint16_t value) {
    return (uint16_t)((value >> 8) | (value << 8));
}

std::vector<unsigned char> makeMP3Frame() {
    // MPEG1 Layer III, 128kbps, 44100Hz, stereo, no padding: 144 * 128000 / 44100 = 417 bytes.
    std::vector<unsigned char> frame(kMP3FrameSize, 0x55);
    frame[0] = 0xFF;
    frame[1] = 0xFB;
    frame[2] = 0x90;
    frame[3] = 0x00;
    return frame;
}

std::vector<unsigned char> makeMP3FrameWithHeader(uint8_t byte2, uint8_t byte3, size_t size) {
    std::vector<unsigned char> frame(size, 0x55);
    frame[0] = 0xFF;
    frame[1] = 0xFB;
    frame[2] = byte2;
    frame[3] = byte3;
    return frame;
}

std::vector<unsigned char> makeFreeFormatFrame(size_t size) {
    // MPEG1 Layer III, free-format (bitrate index 0), 44100Hz, stereo.
    return makeMP3FrameWithHeader(0x00, 0x00, size);
}

RtpPacket::Ptr makeRtp(const unsigned char *data, size_t len, uint16_t frag_offset, bool mark, uint64_t stamp, uint16_t seq, size_t mtu = 1500) {
    std::vector<unsigned char> payload(4 + len);
    payload[0] = 0;
    payload[1] = 0;
    payload[2] = (unsigned char)(frag_offset >> 8);
    payload[3] = (unsigned char)(frag_offset & 0xFF);
    if (len) {
        memcpy(payload.data() + 4, data, len);
    }
    RtpInfo info(1, mtu, 90000, 14, 0, 0);
    auto rtp = info.makeRtp(TrackAudio, payload.data(), payload.size(), mark, stamp);
    rtp->getHeader()->seq = bswap16(seq);
    return rtp;
}

void attach(MP3RtpDecoder &decoder, std::vector<Frame::Ptr> &frames) {
    decoder.addDelegate([&](const Frame::Ptr &frame) {
        frames.push_back(frame);
        return true;
    });
}

class TestSink : public MediaSink {
public:
    bool onTrackReady(const Track::Ptr &track) override {
        _ready_track = track;
        return true;
    }

    Track::Ptr _ready_track;
};

class RtpCollector : public toolkit::RingDelegate<RtpPacket::Ptr> {
public:
    void onWrite(RtpPacket::Ptr in, bool is_key) override {
        packets.emplace_back(std::move(in));
    }

    std::vector<RtpPacket::Ptr> packets;
};

bool testSinglePacket() {
    MP3RtpDecoder decoder;
    std::vector<Frame::Ptr> frames;
    attach(decoder, frames);

    auto es = makeMP3Frame();
    decoder.inputRtp(makeRtp(es.data(), es.size(), 0, true, 100, 1));

    if (!check(frames.size() == 1, "single packet should produce one frame") ||
        !check(frames[0]->dts() == 100, "single packet dts should be 100") ||
        !check(frames[0]->pts() == 100, "single packet pts should be 100") ||
        !check(frames[0]->size() == kMP3FrameSize, "single packet frame size should be 417")) {
        return false;
    }
    return true;
}

bool testMultipleFramesPerPacket() {
    MP3RtpDecoder decoder;
    std::vector<Frame::Ptr> frames;
    attach(decoder, frames);

    auto es = makeMP3Frame();
    std::vector<unsigned char> payload = es;
    payload.insert(payload.end(), es.begin(), es.end());
    decoder.inputRtp(makeRtp(payload.data(), payload.size(), 0, true, 100, 1));

    if (!check(frames.size() == 2, "one RTP packet may contain multiple MP3 frames") ||
        !check(frames[0]->dts() == 100, "first frame dts should be 100") ||
        !check(frames[1]->dts() == 126, "second frame dts should be 100 + 26ms") ||
        !check(frames[0]->size() == kMP3FrameSize && frames[1]->size() == kMP3FrameSize,
               "both frames should keep their MP3 frame size")) {
        return false;
    }
    return true;
}

bool testAggregateFragmentOffsets() {
    MP3RtpDecoder decoder;
    std::vector<Frame::Ptr> frames;
    attach(decoder, frames);

    auto es = makeMP3Frame();
    std::vector<unsigned char> payload = es;
    payload.insert(payload.end(), es.begin(), es.end());

    // The second fragment offset is relative to the pending second frame:
    // first packet carries 417 + 167 bytes, the second carries the remaining 250.
    decoder.inputRtp(makeRtp(payload.data(), 584, 0, false, 100, 1));
    decoder.inputRtp(makeRtp(payload.data() + 584, 250, 167, true, 100, 2));

    return check(frames.size() == 2, "aggregate split across packets should emit both frames") &&
           check(frames[0]->dts() == 100, "first split aggregate frame dts should be 100") &&
           check(frames[1]->dts() == 126, "second split aggregate frame dts should be 126");
}

bool testEncoderFrameBoundaries() {
    auto es = makeMP3Frame();
    std::vector<unsigned char> payload = es;
    payload.insert(payload.end(), es.begin(), es.end());

    auto frame = FrameImp::create();
    frame->_codec_id = CodecMP3;
    frame->_dts = 100;
    frame->_buffer.assign((const char *)payload.data(), payload.size());

    auto ring = std::make_shared<toolkit::RingBuffer<RtpPacket::Ptr>>();
    auto collector = std::make_shared<RtpCollector>();
    ring->setDelegate(collector);

    MP3RtpEncoder encoder;
    encoder.setRtpInfo(1, 300, 90000, 14);
    encoder.setRtpRing(ring);
    encoder.inputFrame(frame);

    if (!check(collector->packets.size() == 4, "encoder should split each MP3 frame and fragment it") ||
        !check(collector->packets[0]->getPayload()[2] == 0 && collector->packets[0]->getPayload()[3] == 0,
               "first frame first fragment offset should be 0") ||
        !check(!collector->packets[0]->getHeader()->mark, "first fragment should not set marker") ||
        !check(collector->packets[0]->getStampMS() == 100, "first frame timestamp should be 100") ||
        !check(collector->packets[1]->getPayload()[2] == 1 && collector->packets[1]->getPayload()[3] == 28,
               "first frame second fragment offset should be 284") ||
        !check(collector->packets[1]->getHeader()->mark, "first frame last fragment should set marker") ||
        !check(collector->packets[2]->getPayload()[2] == 0 && collector->packets[2]->getPayload()[3] == 0,
               "second frame first fragment offset should reset to 0") ||
        !check(collector->packets[2]->getStampMS() == 126, "second frame timestamp should be 126") ||
        !check(collector->packets[3]->getPayload()[2] == 1 && collector->packets[3]->getPayload()[3] == 28,
               "second frame second fragment offset should be 284") ||
        !check(collector->packets[3]->getHeader()->mark, "second frame last fragment should set marker")) {
        return false;
    }

    MP3RtpDecoder decoder;
    std::vector<Frame::Ptr> frames;
    attach(decoder, frames);
    for (auto &packet : collector->packets) {
        decoder.inputRtp(packet);
    }
    return check(frames.size() == 2, "encoder output should decode back to two frames") &&
           check(frames[0]->dts() == 100 && frames[1]->dts() == 126, "encoded frame timestamps should round-trip") &&
           check(frames[0]->size() == kMP3FrameSize && frames[1]->size() == kMP3FrameSize,
                 "encoded frame sizes should round-trip");
}

bool testFreeFormatSinglePacket() {
    MP3RtpDecoder decoder;
    std::vector<Frame::Ptr> frames;
    attach(decoder, frames);

    auto es = makeFreeFormatFrame(300);
    decoder.inputRtp(makeRtp(es.data(), es.size(), 0, true, 100, 1));

    return check(frames.size() == 1, "free-format MP3 should produce one frame") &&
           check(frames[0]->dts() == 100, "free-format MP3 dts should be 100") &&
           check(frames[0]->size() == 300, "free-format MP3 frame size should follow the sync boundary");
}

bool testFreeFormatAggregate() {
    MP3RtpDecoder decoder;
    std::vector<Frame::Ptr> frames;
    attach(decoder, frames);

    auto es = makeFreeFormatFrame(300);
    std::vector<unsigned char> payload = es;
    payload.insert(payload.end(), es.begin(), es.end());
    decoder.inputRtp(makeRtp(payload.data(), payload.size(), 0, true, 100, 1));

    return check(frames.size() == 2, "free-format aggregate should emit two frames") &&
           check(frames[0]->dts() == 100 && frames[1]->dts() == 126,
                 "free-format aggregate dts should advance by samples");
}

bool testFreeFormatFalseSync() {
    MP3RtpDecoder decoder;
    std::vector<Frame::Ptr> frames;
    attach(decoder, frames);

    auto first = makeFreeFormatFrame(300);
    first[100] = 0xFF;
    first[101] = 0xFB;
    first[102] = 0x00;
    first[103] = 0x00;
    auto second = makeFreeFormatFrame(300);
    std::vector<unsigned char> payload = first;
    payload.insert(payload.end(), second.begin(), second.end());
    decoder.inputRtp(makeRtp(payload.data(), payload.size(), 0, true, 100, 1));

    return check(frames.size() == 2, "false sync in free-format payload should not split the frame") &&
           check(frames[0]->size() == 300 && frames[1]->size() == 300, "free-format false sync should keep frame sizes");
}

bool testFreeFormatFragmented() {
    MP3RtpDecoder decoder;
    std::vector<Frame::Ptr> frames;
    attach(decoder, frames);

    auto es = makeFreeFormatFrame(300);
    decoder.inputRtp(makeRtp(es.data(), 100, 0, false, 100, 1));
    decoder.inputRtp(makeRtp(es.data() + 100, 200, 100, true, 100, 2));

    return check(frames.size() == 1, "fragmented free-format MP3 should produce one frame") &&
           check(frames[0]->size() == 300, "fragmented free-format MP3 should keep the full frame");
}

bool testFreeFormatFalseSyncFragmented() {
    MP3RtpDecoder decoder;
    std::vector<Frame::Ptr> frames;
    attach(decoder, frames);

    auto first = makeFreeFormatFrame(300);
    first[100] = 0xFF;
    first[101] = 0xFB;
    first[102] = 0x00;
    first[103] = 0x00;
    auto second = makeFreeFormatFrame(300);
    std::vector<unsigned char> payload = first;
    payload.insert(payload.end(), second.begin(), second.end());

    decoder.inputRtp(makeRtp(payload.data(), 400, 0, false, 100, 1));
    if (!check(frames.empty(), "false sync in a non-final fragment must not emit a partial frame")) {
        return false;
    }
    decoder.inputRtp(makeRtp(payload.data() + 400, 200, 400, true, 100, 2));

    return check(frames.size() == 2, "fragmented free-format MP3 with false sync should produce two frames") &&
           check(frames[0]->size() == 300 && frames[1]->size() == 300,
                 "false sync should not shorten fragmented free-format frames");
}

bool testConsecutiveZeroOffsetPackets() {
    MP3RtpDecoder decoder;
    std::vector<Frame::Ptr> frames;
    attach(decoder, frames);

    auto es = makeMP3Frame();
    decoder.inputRtp(makeRtp(es.data(), es.size(), 0, true, 100, 1));
    decoder.inputRtp(makeRtp(es.data(), es.size(), 0, true, 200, 2));

    return check(frames.size() == 2, "two complete packets should produce two frames") &&
           check(frames[0]->dts() == 100, "first packet dts should be 100") &&
           check(frames[1]->dts() == 200, "second packet must not inherit previous sample offset");
}

bool testLargeTimestamp() {
    MP3RtpDecoder decoder;
    std::vector<Frame::Ptr> frames;
    attach(decoder, frames);

    const uint64_t stamp = 5000000000ULL;
    auto es = makeMP3Frame();
    decoder.inputRtp(makeRtp(es.data(), es.size(), 0, true, stamp, 1));

    return check(frames.size() == 1, "large timestamp packet should produce one frame") &&
           check(frames[0]->dts() == stamp, "MP3 dts must keep the full 64-bit RTP timestamp");
}

bool testZeroRateMp3Fallback() {
    auto track = Factory::getTrackByCodecId(CodecMP3);
    auto audio = std::dynamic_pointer_cast<AudioTrack>(track);
    return check(!!audio, "zero-rate MP3 should create an audio track") &&
           check(audio->getAudioSampleRate() == 44100, "zero-rate MP3 media sample rate should default to 44100");
}

bool testZeroRateMp2aFallback() {
    // MP2A is also MPA on PT 14, so its media sample rate must not fall back to the 90000 RTP clock.
    auto track = Factory::getTrackByCodecId(CodecMP2A);
    auto audio = std::dynamic_pointer_cast<AudioTrack>(track);
    return check(!!audio, "zero-rate MP2A should create an audio track") &&
           check(audio->getAudioSampleRate() == 44100, "zero-rate MP2A media sample rate should default to 44100");
}

bool testLargeFreeFormatFrame() {
    // A free-format frame can be far larger than a regular MP3 frame; it must survive the
    // encoder/decoder reassembly round trip instead of being dropped by the buffer cap.
    auto es = makeFreeFormatFrame(6000);

    auto frame = FrameImp::create();
    frame->_codec_id = CodecMP3;
    frame->_dts = 100;
    frame->_buffer.assign((const char *)es.data(), es.size());

    auto ring = std::make_shared<toolkit::RingBuffer<RtpPacket::Ptr>>();
    auto collector = std::make_shared<RtpCollector>();
    ring->setDelegate(collector);

    MP3RtpEncoder encoder;
    encoder.setRtpInfo(1, 300, 90000, 14);
    encoder.setRtpRing(ring);
    encoder.inputFrame(frame);

    MP3RtpDecoder decoder;
    std::vector<Frame::Ptr> frames;
    attach(decoder, frames);
    for (auto &packet : collector->packets) {
        decoder.inputRtp(packet);
    }

    return check(collector->packets.size() > 1, "large free-format frame should be fragmented") &&
           check(frames.size() == 1, "large free-format frame should round-trip as one frame") &&
           check(frames[0]->size() == es.size(), "large free-format frame size should be preserved") &&
           check(frames[0]->dts() == 100, "large free-format frame dts should be 100");
}

bool testTrackDerivesSampleRateFromFrame() {
    auto frame = FrameImp::create();
    frame->_codec_id = CodecMP3;

    auto es48 = makeMP3FrameWithHeader(0x94, 0x00, 384);
    frame->_buffer.assign((const char *)es48.data(), es48.size());
    auto track48 = std::make_shared<MP3Track>(44100, 2);
    track48->inputFrame(frame);
    if (!check(track48->getAudioSampleRate() == 48000, "MP3 track should derive 48000 Hz from the first frame")) {
        return false;
    }

    auto es32 = makeMP3FrameWithHeader(0x98, 0xC0, 576);
    frame->_buffer.assign((const char *)es32.data(), es32.size());
    auto track32 = std::make_shared<MP3Track>(44100, 2);
    track32->inputFrame(frame);
    return check(track32->getAudioSampleRate() == 32000, "MP3 track should derive 32000 Hz from the first frame") &&
           check(track32->getAudioChannel() == 1, "MP3 track should derive mono from the first frame header");
}

bool testMediaSinkDerivesSampleRateBeforeReady() {
    auto track = std::make_shared<MP3Track>(44100, 2);
    TestSink sink;
    if (!check(sink.addTrack(track), "MediaSink should add an MP3 track")) {
        return false;
    }

    auto frame = FrameImp::create();
    frame->_codec_id = CodecMP3;
    auto es48 = makeMP3FrameWithHeader(0x94, 0x00, 384);
    frame->_buffer.assign((const char *)es48.data(), es48.size());
    sink.inputFrame(frame);

    auto ready = std::dynamic_pointer_cast<AudioTrack>(sink._ready_track);
    return check(!!ready, "MediaSink should fire onTrackReady after the first MP3 frame") &&
           check(ready->getAudioSampleRate() == 48000, "onTrackReady track should already carry the derived sample rate");
}

bool testAggregatePacketLargerThanCap() {
    MP3RtpDecoder decoder;
    std::vector<Frame::Ptr> frames;
    attach(decoder, frames);

    auto es = makeMP3Frame();
    std::vector<unsigned char> payload;
    payload.reserve(es.size() * 10);
    for (int i = 0; i < 10; ++i) {
        payload.insert(payload.end(), es.begin(), es.end());
    }
    decoder.inputRtp(makeRtp(payload.data(), payload.size(), 0, true, 100, 1, 5000));

    return check(frames.size() == 10, "a 4170-byte aggregate packet should emit all ten complete frames") &&
           check(frames[0]->dts() == 100, "first aggregate frame dts should be 100") &&
           check(frames[9]->dts() == 335, "last aggregate frame dts should account for nine prior frames");
}

bool testFragmentedPacket() {
    MP3RtpDecoder decoder;
    std::vector<Frame::Ptr> frames;
    attach(decoder, frames);

    auto es = makeMP3Frame();
    decoder.inputRtp(makeRtp(es.data(), 100, 0, false, 100, 1));
    decoder.inputRtp(makeRtp(es.data() + 100, es.size() - 100, 100, true, 100, 2));

    if (!check(frames.size() == 1, "fragmented packet should produce one frame") ||
        !check(frames[0]->dts() == 100, "fragmented packet dts should be 100") ||
        !check(frames[0]->pts() == 100, "fragmented packet pts should be 100") ||
        !check(frames[0]->size() == kMP3FrameSize, "fragmented packet frame size should be 417")) {
        return false;
    }
    return true;
}

bool testMarkerOnFirstFragment() {
    MP3RtpDecoder decoder;
    std::vector<Frame::Ptr> frames;
    attach(decoder, frames);

    auto es = makeMP3Frame();
    // A marker on the first fragment must not flush a partial frame.
    decoder.inputRtp(makeRtp(es.data(), 100, 0, true, 100, 1));
    decoder.inputRtp(makeRtp(es.data() + 100, es.size() - 100, 100, true, 100, 2));

    if (!check(frames.size() == 1, "marker on first fragment should not split the frame") ||
        !check(frames[0]->size() == kMP3FrameSize, "marker on first fragment should still produce 417 bytes")) {
        return false;
    }
    return true;
}

bool testSequenceGapDropsPartialFrame() {
    MP3RtpDecoder decoder;
    std::vector<Frame::Ptr> frames;
    attach(decoder, frames);

    auto es = makeMP3Frame();
    decoder.inputRtp(makeRtp(es.data(), 100, 0, false, 100, 1));
    // seq 3 skips seq 2: the partial frame must be dropped, not flushed.
    decoder.inputRtp(makeRtp(es.data() + 100, es.size() - 100, 100, true, 100, 3));
    // A following complete frame must still be decoded.
    decoder.inputRtp(makeRtp(es.data(), es.size(), 0, true, 200, 4));

    if (!check(frames.size() == 1, "sequence gap should drop the partial frame") ||
        !check(frames[0]->dts() == 200, "sequence gap recovery frame dts should be 200") ||
        !check(frames[0]->size() == kMP3FrameSize, "sequence gap recovery frame size should be 417")) {
        return false;
    }
    return true;
}

std::vector<unsigned char> makeAggregateStream(int frames) {
    auto es = makeMP3Frame();
    std::vector<unsigned char> stream;
    stream.reserve(es.size() * frames);
    for (int i = 0; i < frames; ++i) {
        stream.insert(stream.end(), es.begin(), es.end());
    }
    return stream;
}

// 把一个连续的 MP3 ES 流切成固定大小的窗口，首包之后的窗口都不与帧边界对齐，
// 模拟聚合 RTP 包(帧尾 + 若干完整帧 + 下一帧前缀)且始终没有 offset==0 的续包。
// Slice a contiguous MP3 ES stream into fixed-size windows that are not aligned with frame
// boundaries after the first packet, like an aggregated RTP stream whose nonzero offsets never reset.
std::vector<RtpPacket::Ptr> makeAggregateStreamPackets(const std::vector<unsigned char> &stream, size_t packet_size) {
    std::vector<RtpPacket::Ptr> packets;
    uint16_t seq = 1;
    for (size_t start = 0; start < stream.size(); start += packet_size, ++seq) {
        auto remain = stream.size() - start;
        auto len = remain < packet_size ? remain : packet_size;
        auto frag_offset = (uint16_t)(start % kMP3FrameSize);
        // 按字节时间给每个包递增的 RTP 时间戳(128kbps: 16000 字节/秒)，模拟连续的 RTP 时间戳。
        // Assign increasing RTP timestamps per packet (16000 bytes/s at 128kbps), as a livestream would.
        packets.emplace_back(makeRtp(stream.data() + start, len, frag_offset, false, 100 + start / 16, seq));
    }
    return packets;
}

bool testAggregateStreamLossRecoversWithoutOffsetZero() {
    // 30 个 417 字节的帧，按 1000 字节切包：首包 offset 为 0，其余包的 offset 均非 0。
    // 30 frames of 417 bytes in 1000-byte packets: only the first packet has a zero offset.
    std::vector<unsigned char> stream = makeAggregateStream(30);
    auto packets = makeAggregateStreamPackets(stream, 1000);
    if (!check(packets.size() == 13, "the aggregate stream should produce 13 RTP packets") ||
        !check(packets[1]->getPayload()[2] != 0 || packets[1]->getPayload()[3] != 0,
               "packets after the first one should start in the middle of a frame")) {
        return false;
    }
    for (size_t i = 2; i < packets.size(); ++i) {
        if (!check(packets[i]->getPayload()[2] != 0 || packets[i]->getPayload()[3] != 0,
                   "no aggregate packet after the first one should use offset 0")) {
            return false;
        }
    }

    // 无丢包基线：30 帧全部解出。
    // Baseline without loss: all 30 frames are decoded.
    MP3RtpDecoder intact_decoder;
    std::vector<Frame::Ptr> intact_frames;
    attach(intact_decoder, intact_frames);
    for (auto &packet : packets) {
        intact_decoder.inputRtp(packet);
    }
    if (!check(intact_frames.size() == 30, "intact aggregate stream should decode all 30 frames")) {
        return false;
    }

    // 丢掉第 5 个包(seq 5，字节区间 [4000, 5000))：它包含第 9~11 帧的剩余部分，
    // 后续包 seq 6 的 offset 为 413，并不为 0。恢复后应从第 12 帧(字节 5004)继续输出。
    // Drop packet seq 5 (bytes [4000, 5000)): it holds the tail of frames 9~11. The next packet
    // seq 6 has offset 413 (never resets to zero). Decoding must resume at frame 12 (byte 5004).
    MP3RtpDecoder decoder;
    std::vector<Frame::Ptr> frames;
    attach(decoder, frames);
    for (size_t i = 0; i < packets.size(); ++i) {
        if (i == 4) {
            continue;
        }
        decoder.inputRtp(packets[i]);
    }

    if (!check(frames.size() == 27, "one lost aggregate packet should only lose the three damaged frames") ||
        !check(frames[8]->dts() == 308, "last frame before the loss should be frame 8 at 308ms") ||
        !check(frames[9]->dts() == 412, "first resumed frame should be frame 12 at 412ms") ||
        !check(frames[26]->dts() == 856, "last resumed frame should be frame 29 at 856ms")) {
        return false;
    }
    for (size_t i = 1; i < frames.size(); ++i) {
        if (!check(frames[i]->dts() > frames[i - 1]->dts(), "decoded timestamps after recovery should keep increasing")) {
            return false;
        }
    }
    return true;
}

bool testResumeSkipsFalseSyncWordAfterLoss() {
    MP3RtpDecoder decoder;
    std::vector<Frame::Ptr> frames;
    attach(decoder, frames);

    // 建立丢包前的未完成帧状态。
    // Establish a pending partial frame before the loss.
    auto es = makeMP3Frame();
    decoder.inputRtp(makeRtp(es.data(), 100, 0, false, 100, 1));

    // 丢包后收到的负载以残缺帧的尾部开头，其中恰好出现了一个"可解析"的伪同步字(offset 0)，
    // 但它的下一帧边界处并不是有效帧头；真正的帧从 offset 100 开始。
    // The payload after the loss begins with the damaged tail and contains a parseable false sync
    // word at offset 0 whose next boundary is invalid. The real frames start at offset 100.
    std::vector<unsigned char> payload(100, 0x55);
    payload[0] = 0xFF;
    payload[1] = 0xFB;
    payload[2] = 0x90;
    payload[3] = 0x00;
    payload.insert(payload.end(), es.begin(), es.end());
    payload.insert(payload.end(), es.begin(), es.end());
    // 以真实下一帧的前缀(含帧头)结尾，让恢复点之后的帧边界链能够被校验。
    // End with the prefix (including its header) of the real next frame so the boundary chain validates.
    payload.insert(payload.end(), es.begin(), es.begin() + 10);
    decoder.inputRtp(makeRtp(payload.data(), payload.size(), 50, false, 300, 3));

    if (!check(frames.size() == 2, "resync should skip the false sync word and emit the two complete frames") ||
        !check(frames[0]->size() == kMP3FrameSize && frames[1]->size() == kMP3FrameSize,
               "resumed frames should have the real MP3 frame size") ||
        !check(frames[0]->dts() == 300 && frames[1]->dts() == 326, "resumed frames should be anchored at the resync timestamp")) {
        return false;
    }
    return true;
}

bool testFragmentOffsetMismatch() {
    MP3RtpDecoder decoder;
    std::vector<Frame::Ptr> frames;
    attach(decoder, frames);

    auto es = makeMP3Frame();
    decoder.inputRtp(makeRtp(es.data(), 100, 0, false, 100, 1));
    decoder.inputRtp(makeRtp(es.data() + 50, es.size() - 50, 50, true, 100, 2));

    return check(frames.empty(), "fragment offset mismatch should not produce a frame");
}

bool testShortPayload() {
    MP3RtpDecoder decoder;
    std::vector<Frame::Ptr> frames;
    attach(decoder, frames);

    unsigned char payload[4] = { 0 };
    decoder.inputRtp(makeRtp(payload, 0, 0, true, 100, 1));

    return check(frames.empty(), "short payload should not produce a frame");
}

bool testInvalidFrameHeader() {
    MP3RtpDecoder decoder;
    std::vector<Frame::Ptr> frames;
    attach(decoder, frames);

    unsigned char payload[8] = { 0 };
    decoder.inputRtp(makeRtp(payload, sizeof(payload), 0, true, 100, 1));

    return check(frames.empty(), "invalid frame header should not produce a frame");
}

bool testSdpAndPayloadType() {
    Track::Ptr track = std::make_shared<MP3Track>(44100, 2);
    if (!check(RtpPayload::getPayloadType(*track) == 14, "stereo MP3 track should use PT 14") ||
        !check(RtpPayload::getClockRate(14) == 90000, "PT 14 clock rate should be 90000")) {
        return false;
    }

    auto sdp = track->getSdp(14);
    if (!check(!!sdp, "MP3 track should provide SDP") ||
        !check(sdp->getSampleRate() == 90000, "MP3 SDP clock rate should be 90000") ||
        !check(sdp->getPayloadType() == 14, "MP3 SDP payload type should be 14") ||
        !check(sdp->getSdp().find("m=audio 0 RTP/AVP 14") != std::string::npos, "MP3 SDP should use static PT 14")) {
        return false;
    }

    RtspMuxer muxer;
    if (!check(muxer.addTrack(track), "RtspMuxer should accept an MP3 track")) {
        return false;
    }
    auto full_sdp = muxer.getSdp();
    return check(full_sdp.find("m=audio 0 RTP/AVP 14") != std::string::npos, "RtspMuxer should keep static PT 14");
}

bool testDynamicPayloadType() {
    Track::Ptr track = std::make_shared<MP3Track>(44100, 1);
    if (!check(RtpPayload::getPayloadType(*track) == -1, "mono MP3 track should use a dynamic PT")) {
        return false;
    }
    auto sdp = track->getSdp(96);
    return check(!!sdp, "dynamic MP3 SDP should exist") &&
           check(sdp->getSampleRate() == 90000, "dynamic MP3 SDP clock rate should be 90000") &&
           check(sdp->getSdp().find("MP3/90000/1") != std::string::npos, "dynamic MP3 SDP should advertise 90000 Hz");
}

bool testGB28181Pt14() {
    // GB28181Process uses getClockRate() for the RTP receiver and
    // getAudioSampleRate() for the track; PT 14 must keep the RTP clock at 90000
    // while creating a 44100 Hz MP3 track.
    if (!check(RtpPayload::getClockRate(14) == 90000, "GB28181 PT 14 RTP clock should be 90000") ||
        !check(RtpPayload::getAudioSampleRate(14) == 44100, "GB28181 PT 14 media sample rate should be 44100")) {
        return false;
    }
    auto track = Factory::getTrackByCodecId(CodecMP3, RtpPayload::getAudioSampleRate(14), 2);
    auto audio = std::dynamic_pointer_cast<AudioTrack>(track);
    return check(!!audio, "GB28181 PT 14 should create an audio track") &&
           check(audio->getAudioSampleRate() == 44100, "GB28181 PT 14 track sample rate should be 44100");
}

#if defined(ENABLE_RTPPROXY)
class RawEncoderProbe : public RawEncoderImp {
public:
    explicit RawEncoderProbe(uint8_t payload_type) : RawEncoderImp(1, payload_type, true) {}

    void onRTP(toolkit::Buffer::Ptr rtp, bool) override {
        packets.emplace_back(std::static_pointer_cast<RtpPacket>(rtp));
    }

    std::vector<RtpPacket::Ptr> packets;
};

bool testRawEncoderMp3UsesRtpClock() {
    // PT 14 的 RTP 时钟固定为 90000，裸流发送端不能再用 MP3 的媒体采样率（44100/48000）打时间戳。
    auto track = std::make_shared<MP3Track>(44100, 2);
    RawEncoderProbe encoder(Rtsp::PT_MP3);
    if (!check(encoder.addTrack(track), "RawEncoder should add an MP3 track")) {
        return false;
    }

    auto es = makeMP3Frame();
    for (int i = 0; i < 2; ++i) {
        auto frame = FrameImp::create();
        frame->_codec_id = CodecMP3;
        frame->_dts = 1000 + i * 1000;
        frame->_buffer.assign((const char *)es.data(), es.size());
        encoder.inputFrame(frame);
    }

    return check(encoder.packets.size() >= 2, "raw MP3 encoder should emit RTP packets for both frames") &&
           check(encoder.packets.front()->sample_rate == 90000,
                 "raw MP3 RTP clock should be 90000 instead of the 44100 media sample rate") &&
           check(encoder.packets.front()->getStamp() == 90000,
                 "raw MP3 frame at 1000ms should have RTP timestamp 90000") &&
           check(encoder.packets.back()->getStamp() == 180000,
                 "raw MP3 frame at 2000ms should have RTP timestamp 180000") &&
           check(encoder.packets.back()->getStampMS() == 2000,
                 "raw MP3 RTP timestamp should still convert back to milliseconds");
}

bool testRawEncoderG711KeepsSampleRateClock() {
    // 其他音频编码的 RTP 时钟仍沿用原采样率行为，不能被 MP3 的 90000 时钟改动影响。
    auto track = std::make_shared<G711Track>(CodecG711A, 8000, 1, 16);
    RawEncoderProbe encoder(Rtsp::PT_PCMA);
    if (!check(encoder.addTrack(track), "RawEncoder should add a G711A track")) {
        return false;
    }

    // 默认 100ms 一个 RTP 包：8000Hz、单声道、16bit 下每包 800 字节。两包共 100ms。
    std::vector<char> pcm(1600, 0);
    auto frame = FrameImp::create();
    frame->_codec_id = CodecG711A;
    frame->_dts = frame->_pts = 0;
    frame->_buffer.assign(pcm.data(), pcm.size());
    encoder.inputFrame(frame);

    return check(encoder.packets.size() == 2, "G711A raw encoder should emit two 100ms RTP packets") &&
           check(encoder.packets.front()->sample_rate == 8000,
                 "G711A raw RTP clock should stay at the 8000 sample rate") &&
           check(encoder.packets.back()->getStamp() == 800,
                 "G711A frame at 100ms should keep RTP timestamp 800");
}

class FakeMediaSink : public MediaSinkInterface {
public:
    bool addTrack(const Track::Ptr &track) override {
        _track = track;
        return true;
    }

    bool inputFrame(const Frame::Ptr &) override {
        return true;
    }

    Track::Ptr _track;
};

bool testGB28181ProcessPt14() {
    FakeMediaSink sink;
    GB28181Process process(MediaInfo(), &sink);

    auto es = makeMP3Frame();
    auto rtp = makeRtp(es.data(), es.size(), 0, true, 0, 1);
    process.inputRtp(false, rtp->data() + RtpPacket::kRtpTcpHeaderSize, rtp->size() - RtpPacket::kRtpTcpHeaderSize);

    auto audio = std::dynamic_pointer_cast<AudioTrack>(sink._track);
    return check(!!audio, "GB28181Process should add an audio track for PT 14") &&
           check(audio->getAudioSampleRate() == 44100, "GB28181Process PT 14 track sample rate should be 44100");
}
#else
bool testRawEncoderMp3UsesRtpClock() {
    return true;
}

bool testRawEncoderG711KeepsSampleRateClock() {
    return true;
}

bool testGB28181ProcessPt14() {
    return true;
}
#endif

} // namespace

int main() {
    if (!testSinglePacket() || !testMultipleFramesPerPacket() || !testAggregateFragmentOffsets() ||
        !testEncoderFrameBoundaries() || !testFreeFormatSinglePacket() || !testFreeFormatAggregate() ||
        !testFreeFormatFalseSync() || !testFreeFormatFragmented() || !testFreeFormatFalseSyncFragmented() ||
        !testConsecutiveZeroOffsetPackets() ||
        !testLargeTimestamp() || !testZeroRateMp3Fallback() || !testZeroRateMp2aFallback() ||
        !testLargeFreeFormatFrame() || !testTrackDerivesSampleRateFromFrame() ||
        !testMediaSinkDerivesSampleRateBeforeReady() || !testAggregatePacketLargerThanCap() ||
        !testFragmentedPacket() || !testMarkerOnFirstFragment() || !testSequenceGapDropsPartialFrame() ||
        !testAggregateStreamLossRecoversWithoutOffsetZero() || !testResumeSkipsFalseSyncWordAfterLoss() ||
        !testFragmentOffsetMismatch() || !testShortPayload() || !testInvalidFrameHeader() ||
        !testSdpAndPayloadType() || !testDynamicPayloadType() || !testGB28181Pt14() ||
        !testRawEncoderMp3UsesRtpClock() || !testRawEncoderG711KeepsSampleRateClock() ||
        !testGB28181ProcessPt14()) {
        return 1;
    }
    std::cout << "[PASS] MP3 RTP timestamp, fragmentation and clock rate" << std::endl;
    return 0;
}
