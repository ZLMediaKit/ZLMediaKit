#ifdef ENABLE_RUST_PARSER
#include <cstdint>
#include <stdexcept>
#include <string>
#include <vector>

#include "Common/config.h"
#include "Util/NoticeCenter.h"
#include "ext-codec/H264Rtp.h"
#include "ext-codec/H265Rtp.h"

using namespace mediakit;

namespace {

void require(bool ok, const char *message) {
    if (!ok) {
        throw std::runtime_error(message);
    }
}

void configure(int low_latency, int stap) {
    using toolkit::NoticeHelper;
    toolkit::mINI::Instance()[Rtp::kLowLatency] = low_latency;
    toolkit::mINI::Instance()[Rtp::kH264StapA] = stap;
    NOTICE_EMIT(BroadcastReloadConfigArgs, Broadcast::kBroadcastReloadConfig);
}

struct Sink : toolkit::RingDelegate<RtpPacket::Ptr> {
    std::vector<RtpPacket::Ptr> packets;
    std::vector<bool> keys;

    void onWrite(RtpPacket::Ptr packet, bool key) override {
        packets.emplace_back(std::move(packet));
        keys.push_back(key);
    }
};

std::shared_ptr<Sink> attach(RtpCodec &encoder) {
    encoder.setRtpInfo(0x12345678, 28, 90000, 96);
    auto sink = std::make_shared<Sink>();
    auto ring = std::make_shared<RtpRing::RingType>();
    ring->setDelegate(sink);
    encoder.setRtpRing(ring);
    return sink;
}

template <typename FrameType>
void send(RtpCodec &encoder, std::string nal, uint64_t pts) {
    require(encoder.inputFrame(std::make_shared<FrameType>(&nal[0], nal.size(), pts, pts, 0)), "NAL rejected");
}

std::string payload(const RtpPacket::Ptr &packet) {
    return std::string(reinterpret_cast<const char *>(packet->getPayload()), packet->getPayloadSize());
}

void testH265AccessUnit() {
    configure(0, 0);
    H265RtpEncoder encoder;
    auto sink = attach(encoder);
    const std::vector<std::string> nals = { "\x40\x01\x80", "\x42\x01\x42", "\x44\x01\x80", "\x26\x01\xaf\x09", "\x02\x01\x10", "\x02\x01\xd0" };
    for (size_t i = 0; i < nals.size(); ++i) {
        send<H265FrameNoCacheAble>(encoder, nals[i], i < 3 ? 10 : (i == 5 ? 2000 : 1000));
        require(sink->packets.size() == (i < 4 ? 0 : i), "H265 delayed emission");
    }
    encoder.flush();
    encoder.flush();
    require(sink->packets.size() == nals.size(), "H265 flush count");
    for (size_t i = 0; i < nals.size(); ++i) {
        std::string wire("\x80\x60\x00\x00\x00\x01\x5f\x90\x12\x34\x56\x78", 12);
        wire[3] = static_cast<char>(i);
        if (i >= 4) {
            wire[1] = '\xe0';
        }
        if (i == 5) {
            wire.replace(4, 4, "\x00\x02\xbf\x20", 4);
        }
        auto &packet = sink->packets[i];
        require(std::string(packet->data() + 4, packet->size() - 4) == wire + nals[i], "H265 RTP bytes");
        require(sink->keys[i] == (i == 0), "H265 GOP must begin at VPS");
    }
}

void testH265Fragments() {
    configure(1, 0);
    for (size_t size : { 3, 15, 16, 17, 28, 29, 30, 1500 }) {
        H265RtpEncoder encoder;
        auto sink = attach(encoder);
        std::string nal("\x02\x09\x90");
        while (nal.size() < size) {
            nal.push_back(static_cast<char>(nal.size()));
        }
        send<H265FrameNoCacheAble>(encoder, nal, 1234);
        auto count = size <= 16 ? 1 : (size - 2 + 12) / 13;
        require(sink->packets.size() == count, "H265 fragment count or low latency");
        H265RtpDecoder decoder;
        std::vector<std::string> frames;
        decoder.addDelegate([&](const Frame::Ptr &frame) {
            require(frame->pts() == 1234 && frame->prefixSize() == 4, "H265 output metadata");
            frames.emplace_back(frame->data(), frame->size());
            return true;
        });
        for (size_t i = 0; i < count; ++i) {
            auto &packet = sink->packets[i];
            std::string expected = nal;
            if (count > 1) {
                expected = "\x62\x09";
                expected.push_back(i == 0 ? '\x81' : (i + 1 == count ? '\x41' : '\x01'));
                expected.append(nal, 2 + i * 13, 13);
            }
            require(payload(packet) == expected, "H265 FU payload");
            require(packet->getHeader()->mark == (i + 1 == count), "H265 FU marker");
            decoder.inputRtp(packet);
        }
        require(frames.size() == 1 && frames.front() == std::string("\0\0\0\1", 4) + nal, "H265 reassembly");
    }
}

void testH265LossAndAp() {
    H265RtpDecoder decoder;
    RtpInfo info(1, 1400, 90000, 96, 0, 0);
    std::vector<std::string> frames;
    decoder.addDelegate([&](const Frame::Ptr &frame) {
        frames.emplace_back(frame->data() + 4, frame->size() - 4);
        return true;
    });
    auto feed = [&](uint16_t seq, uint32_t stamp, const std::string &bytes) {
        auto packet = info.makeRtp(TrackVideo, bytes.data(), bytes.size(), false, 1000);
        packet->getHeader()->seq = htons(seq);
        packet->getHeader()->stamp = htonl(stamp);
        return decoder.inputRtp(packet);
    };
    require(feed(65534, 90000, std::string("\x60\x01\0\3\x40\x01\x80\0\3\x42\x01\x42", 12)), "H265 AP GOP");
    require(frames == std::vector<std::string> { "\x40\x01\x80", "\x42\x01\x42" }, "H265 AP split");
    feed(65535, 90000, "\xe3\x09\x93\x90");
    feed(0, 90000, "\xe3\x09\x53\xcc");
    require(frames.size() == 3 && frames.back() == "\xa7\x09\x90\xcc", "H265 FU wrap or layer");
    feed(1, 90000, "\x62\x01\x93\x90");
    feed(3, 90000, "\x62\x01\x53\xcc");
    feed(4, 90000, "\x02\x01\x90");
    require(frames.size() == 3, "H265 lost fragment");
    feed(5, 90000, "\x26\x01\x90");
    feed(6, 90000, "\x62\x01\x93\x90");
    feed(7, 90001, "\x62\x01\x53\xcc");
    require(frames.size() == 4, "H265 timestamp mismatch");
    feed(8, 90000, "\x26\x01\x90");
    require(frames.size() == 5 && frames.back() == "\x26\x01\x90", "H265 keyframe recovery");
}

void testH264StapBoundary() {
    H264RtpEncoder encoder;
    auto sink = attach(encoder);
    for (int stap : { 1, 0 }) {
        configure(1, stap);
        for (size_t len : { 13, 14, 15 }) {
            auto nal = std::string(len, '\x41');
            send<H264FrameNoCacheAble>(encoder, nal, 1000);
            std::string expected;
            if (stap) {
                expected.assign("\x58\x00", 2);
                expected.push_back(static_cast<char>(len));
            }
            require(!sink->packets.empty() && payload(sink->packets.back()) == expected + nal, "H264 STAP-A boundary");
        }
    }
}

} // namespace

int main() {
    testH265AccessUnit();
    testH265Fragments();
    testH265LossAndAp();
    testH264StapBoundary();
    return 0;
}
#endif
