#ifdef ENABLE_RUST_PARSER

#include "Extension/CommonRtp.h"
#include "ext-codec/AACRtp.h"
#include "ext-codec/AV1Rtp.h"
#include "ext-codec/G711Rtp.h"
#include "ext-codec/VP8Rtp.h"
#include "ext-codec/VP9Rtp.h"
#include <algorithm>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

using namespace mediakit;

namespace {

void require(bool condition, const char *message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

struct Capture : toolkit::RingDelegate<RtpPacket::Ptr> {
    std::vector<RtpPacket::Ptr> packets;
    std::vector<bool> keys;
    void onWrite(RtpPacket::Ptr packet, bool key) override {
        packets.emplace_back(std::move(packet));
        keys.push_back(key);
    }
};

std::shared_ptr<Capture> capture(RtpCodec &encoder, uint32_t rate) {
    auto ring = std::make_shared<RtpRing::RingType>();
    auto sink = std::make_shared<Capture>();
    ring->setDelegate(sink);
    encoder.setRtpRing(ring);
    encoder.setRtpInfo(0x11223344, 28, rate, 97, 2, 3);
    return sink;
}

void checkAudio(CodecId codec, size_t size, RtpCodec &encoder, RtpCodec &decoder) {
    auto sink = capture(encoder, 48000);
    std::vector<Frame::Ptr> frames;
    decoder.addDelegate([&](const Frame::Ptr &frame) {
        frames.push_back(frame);
        return true;
    });
    std::string input(7, 'P');
    for (size_t i = 0; i < size; ++i) {
        input.push_back(static_cast<char>(i));
    }
    auto source = std::make_shared<FrameFromPtr>(codec, &input[0], input.size(), 1000, 1100, 7, true);
    require(encoder.inputFrame(source), "audio frame rejected");

    const bool aac = codec == CodecAAC;
    const size_t capacity = aac ? 12 : 16;
    const uint64_t stamp = aac ? 1000 : 1100;
    RtpInfo reference(0x11223344, 28, 48000, 97, 2, 3);
    require(sink->packets.size() == (size + capacity - 1) / capacity, "audio fragment count");
    for (size_t i = 0; i < sink->packets.size(); ++i) {
        const size_t offset = i * capacity;
        const size_t length = std::min(capacity, size - offset);
        std::string payload;
        if (aac) {
            payload.assign("\x00\x10", 2);
            payload.push_back(static_cast<char>(size >> 5));
            payload.push_back(static_cast<char>((size & 31) << 3));
        }
        payload.append(input, 7 + offset, length);
        auto expected = reference.makeRtp(TrackAudio, payload.data(), payload.size(), offset + length == size, stamp);
        const auto &packet = sink->packets[i];
        require(packet->size() == expected->size() && !std::memcmp(packet->data(), expected->data(), expected->size()),
                "audio RTP bytes differ from the C++ layout");
        require(packet->getStampMS() == stamp && sink->keys[i] == (!aac && i == 0), "audio timestamp or key position");
        require(!decoder.inputRtp(packet, false), "unexpected audio GOP");
    }
    if (!aac) {
        require(frames.empty(), "Opus marker must not flush the frame");
        decoder.inputRtp(reference.makeRtp(TrackAudio, "x", 1, true, stamp + 20), false);
    }
    require(frames.size() == 1 && frames[0]->dts() == stamp && frames[0]->getCodecId() == codec, "audio frame callback");
    require(std::string(frames[0]->data(), frames[0]->size()) == input.substr(7), "audio reassembly");
}

void checkAacTiming() {
    AACRtpDecoder decoder;
    RtpInfo info(1, 1400, 48000, 97, 0, 0);
    std::vector<Frame::Ptr> frames;
    decoder.addDelegate([&](const Frame::Ptr &frame) {
        frames.push_back(frame);
        return true;
    });
    auto send = [&](std::initializer_list<uint8_t> bytes, uint64_t stamp) {
        decoder.inputRtp(info.makeRtp(TrackAudio, bytes.begin(), bytes.size(), true, stamp), false);
    };
    send({0, 16, 0, 8, 1}, 100);
    send({0, 32, 0, 8}, 120);
    send({0, 32, 0, 9, 0, 16, 2, 3, 4}, 140);
    send({0, 16, 0, 64, 0xff, 0xf1, 0, 0, 0, 0, 0, 5}, 200);
    require(frames.size() == 4 && frames[0]->dts() == 100 && frames[1]->dts() == 100 &&
            frames[2]->dts() == 120 && frames[3]->dts() == 140, "AAC interpolation and truncated section");
    require(frames[2]->size() == 2 && frames[2]->data()[0] == 3 && frames[3]->prefixSize() == 7, "AAC AU boundaries");
}

void checkG711() {
    G711RtpEncoder encoder;
    auto sink = capture(encoder, 8000);
    toolkit::Any duration;
    duration.set<uint32_t>(21);
    encoder.setOpt(RtpCodec::RTP_ENCODER_PKT_DUR_MS, duration);
    std::string first(80, 'a'), second(560, 'b');
    encoder.inputFrame(std::make_shared<FrameFromPtr>(CodecG711A, &first[0], first.size(), 101));
    require(sink->packets.empty(), "G711 partial packet");
    encoder.inputFrame(std::make_shared<FrameFromPtr>(CodecG711A, &second[0], second.size(), 111));
    require(sink->packets.size() == 2 && sink->packets[0]->getPayloadSize() == 320 &&
            sink->packets[0]->getStampMS() == 120 && sink->packets[1]->getStampMS() == 160, "G711 duration and alignment");
    require(!sink->packets[0]->getHeader()->mark && sink->packets[0]->getPayload()[79] == 'a' &&
            sink->packets[0]->getPayload()[80] == 'b', "G711 buffered bytes");
}

void checkVideo(CodecId codec, RtpCodec &encoder, RtpCodec &decoder, std::string input) {
    auto sink = capture(encoder, 90000);
    std::vector<Frame::Ptr> frames;
    decoder.addDelegate([&](const Frame::Ptr &frame) {
        frames.push_back(frame);
        return true;
    });
    input.resize(1500, 'v');
    auto source = std::make_shared<FrameFromPtr>(codec, &input[0], input.size(), 1000, 1100, 0, true);
    require(encoder.inputFrame(source) && sink->packets.size() > 1, "video fragmentation");
    for (size_t i = 0; i < sink->packets.size(); ++i) {
        auto &packet = sink->packets[i];
        require(sink->keys[i] == (i == 0) && packet->getHeader()->mark == (i + 1 == sink->packets.size()), "video markers");
        require(packet->getStampMS() == 1100 && packet->getPayloadSize() <= 16, "video timestamp or budget");
        decoder.inputRtp(packet, false);
    }
    require(frames.size() == 1 && std::string(frames[0]->data(), frames[0]->size()) == input, "video reassembly");
}

} // namespace

int main() {
    for (size_t size : {1, 12, 13, 16, 17, 1500}) {
        AACRtpEncoder aac;
        AACRtpDecoder aac_decoder;
        checkAudio(CodecAAC, size, aac, aac_decoder);
        CommonRtpEncoder opus;
        CommonRtpDecoder opus_decoder(CodecOpus);
        checkAudio(CodecOpus, size, opus, opus_decoder);
    }
    checkAacTiming();
    checkG711();
    VP8RtpEncoder vp8;
    VP8RtpDecoder vp8_decoder;
    checkVideo(CodecVP8, vp8, vp8_decoder, std::string("\x00\x00\x00\x9d\x01\x2a", 6));
    VP9RtpEncoder vp9;
    VP9RtpDecoder vp9_decoder;
    checkVideo(CodecVP9, vp9, vp9_decoder, std::string("\x80\x49\x83\x42", 4));
    AV1RtpEncoder av1;
    AV1RtpDecoder av1_decoder;
    checkVideo(CodecAV1, av1, av1_decoder, std::string("\x0a\x01\xaa\x32\xd6\x0b", 6));
    return 0;
}

#endif
