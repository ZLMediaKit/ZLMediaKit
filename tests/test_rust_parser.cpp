#include <cstdint>
#include <cstring>
#include <fstream>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#include "Common/config.h"
#include "Record/HlsMaker.h"
#include "Rtsp/RtpReceiver.h"
#include "Util/NoticeCenter.h"
#include "ext-codec/H264Rtp.h"
#include <zlm_ffi.h>

using namespace mediakit;

namespace {

void require(bool ok, const char *message) {
    if (!ok) {
        throw std::runtime_error(message);
    }
}

void testRtp() {
    std::vector<uint8_t> bytes { 0xb1, 0xe0, 0xff, 0xff, 0, 1, 0x5f, 0x90, 0x12, 0x34, 0x56, 0x78, 1, 2, 3, 4, 0xbe, 0xde, 0, 1, 5, 6, 7, 8, 0x65, 0x42, 0, 2 };
    uint8_t version, pt;
    uint16_t seq;
    uint32_t stamp, ssrc;
    const uint8_t *payload;
    size_t len;
    auto parse = [&](size_t size) { return zlm_rtp_parse(bytes.data(), size, &version, &pt, &seq, &stamp, &ssrc, &payload, &len); };
    require(parse(11) == ZLM_ERR_TOO_SHORT, "truncated header");
    require(parse(19) == ZLM_ERR_TOO_SHORT, "truncated extension");
    require(parse(bytes.size()) == 0, "RTP parse failed");
    auto header = reinterpret_cast<RtpHeader *>(bytes.data());
    require(version == header->version && pt == header->pt && seq == ntohs(header->seq), "RTP header mismatch");
    require(stamp == ntohl(header->stamp) && ssrc == ntohl(header->ssrc), "RTP field order mismatch");
    require(payload == header->getPayloadData() && len == size_t(header->getPayloadSize(bytes.size())), "payload mismatch");
    RtpTrack track;
    track.setNtpStamp(0, 0);
    auto rtp = track.inputRtp(TrackVideo, 90000, bytes.data(), bytes.size());
    require(rtp && rtp->getSeq() == seq && rtp->getStamp() == stamp && track.getSSRC() == ssrc, "RtpTrack mismatch");
    bytes[0] = 0x40;
    require(parse(bytes.size()) == ZLM_ERR_BAD_VERSION, "RTP version");
    require(!track.inputRtp(TrackVideo, 90000, bytes.data(), bytes.size()), "RtpTrack version");
    uint8_t compound[] = { 0x80, 201, 0, 1, 0, 0, 0, 1, 0x81, 203, 0, 1, 0, 0, 0, 2 };
    uint8_t types[2] = {};
    require(zlm_rtcp_parse_compound(compound, sizeof(compound), types, 1) == ZLM_ERR_BUF_SMALL && !types[0], "RTCP capacity");
    require(zlm_rtcp_parse_compound(compound, sizeof(compound), types, 2) == 2 && types[0] == 201 && types[1] == 203, "RTCP compound");
}

struct PacketSink : toolkit::RingDelegate<RtpPacket::Ptr> {
    std::vector<RtpPacket::Ptr> packets;
    void onWrite(RtpPacket::Ptr packet, bool) override { packets.emplace_back(std::move(packet)); }
};

struct DecoderComparison {
    H264RtpDecoder cpp;
    void *rust = zlm_h264dec_create();
    std::vector<std::string> expected;
    std::vector<std::string> actual;
    size_t frames = 0;

    DecoderComparison() {
        cpp.addDelegate([this](const Frame::Ptr &frame) {
            expected.emplace_back(frame->data(), frame->size());
            return true;
        });
    }
    ~DecoderComparison() { zlm_h264dec_destroy(rust); }

    void feed(const RtpPacket::Ptr &packet) {
        expected.clear();
        actual.clear();
        cpp.inputRtp(packet, false);
        auto emit = [](const uint8_t *data, size_t size, void *ctx) {
            static_cast<DecoderComparison *>(ctx)->actual.emplace_back(reinterpret_cast<const char *>(data), size);
        };
        auto data = reinterpret_cast<const uint8_t *>(packet->data()) + RtpPacket::kRtpTcpHeaderSize;
        auto n = zlm_h264dec_input(rust, data, packet->size() - RtpPacket::kRtpTcpHeaderSize, emit, this);
        require(n >= 0 && size_t(n) == expected.size() && actual == expected, "H264 decoded frame mismatch");
        frames += actual.size();
    }
};

// Optional replay input: a sequence of 16-bit network lengths and captured RTP packets.
void replay(const char *path) {
    std::ifstream in(path, std::ios::binary);
    require(in.good(), "cannot open RTP replay");
    RtpTrack track;
    track.setNtpStamp(0, 0);
    DecoderComparison decoders;
    size_t packets = 0;
    while (in.peek() != EOF) {
        uint16_t size;
        require(bool(in.read(reinterpret_cast<char *>(&size), sizeof(size))), "truncated record length");
        std::vector<uint8_t> data(ntohs(size));
        require(data.size() >= 12 && bool(in.read(reinterpret_cast<char *>(data.data()), data.size())), "truncated packet");
        auto packet = track.inputRtp(TrackVideo, 90000, data.data(), data.size());
        require(bool(packet), "RTP replay rejected");
        decoders.feed(packet);
        ++packets;
    }
    require(decoders.frames > 0, "empty replay");
    std::cout << "Compared " << packets << " packets, " << decoders.frames << " Annex B frames" << std::endl;
}

void testH264Frames() {
    H264RtpEncoder cpp;
    cpp.setRtpInfo(0x12345678, 1400, 90000, 96);
    auto ring = std::make_shared<RtpRing::RingType>();
    auto sink = std::make_shared<PacketSink>();
    ring->setDelegate(sink);
    cpp.setRtpRing(ring);
    auto rust = zlm_h264enc_create(0x12345678, 96, 1400);
    std::vector<std::string> actual;
    auto emit = [](const uint8_t *data, size_t size, void *ctx) {
        static_cast<std::vector<std::string> *>(ctx)->emplace_back(reinterpret_cast<const char *>(data), size);
    };
    std::vector<std::pair<uint64_t, std::string>> frames = { { 10, std::string("\x67\x42\x00\x1e", 4) },
                                                             { 20, "\x68\xce\x38\x80" },
                                                             { 1000, "\x65\x88\x84" },
                                                             { 1000, std::string("\x06\x05\x01\x00\x80", 5) },
                                                             { 2000, "\x41\x9a\x02" } };
    for (auto &item : frames) {
        auto pts = item.first;
        auto &nal = item.second;
        auto input = std::make_shared<H264FrameNoCacheAble>(&nal[0], nal.size(), pts, pts, 0);
        require(cpp.inputFrame(input), "H264 frame input rejected");
        require(zlm_h264enc_input_frame(rust, reinterpret_cast<const uint8_t *>(nal.data()), nal.size(), pts, emit, &actual) >= 0, "H264 input callback");
        require(actual.size() == sink->packets.size(), "H264 frame emission timing");
    }
    cpp.flush();
    require(zlm_h264enc_input_frame(rust, nullptr, 0, 0, emit, &actual) == 1, "H264 flush");
    zlm_h264enc_destroy(rust);
    require(actual.size() == 5 && actual.size() == sink->packets.size(), "H264 parameter set count");
    for (size_t i = 0; i < actual.size(); ++i) {
        auto packet = sink->packets[i];
        require(actual[i] == std::string(packet->data() + 4, packet->size() - 4), "H264 RTP header or payload mismatch");
    }
}

void testH264() {
    using toolkit::NoticeHelper;
    toolkit::mINI::Instance()[Rtp::kH264StapA] = 0;
    NOTICE_EMIT(BroadcastReloadConfigArgs, Broadcast::kBroadcastReloadConfig);
    const size_t mtu = 1200;
    H264RtpEncoder cpp;
    cpp.setRtpInfo(0x1234, mtu, 90000, 96);
    auto ring = std::make_shared<RtpRing::RingType>();
    auto sink = std::make_shared<PacketSink>();
    ring->setDelegate(sink);
    cpp.setRtpRing(ring);
    auto rust = zlm_h264enc_create(0x1234, 96, mtu);
    DecoderComparison decoders;
    for (auto size : { 50, 1184, 1187, 1188, 1189, 1500, 70000 }) {
        sink->packets.clear();
        std::string frame("\x00\x00\x00\x01\x65", 5);
        frame.append(size - 1, '\x11');
        auto input = std::make_shared<H264FrameNoCacheAble>(&frame[0], frame.size(), 1000, 1000, 4);
        require(cpp.inputFrame(input), "C++ rejected IDR");
        cpp.flush();
        const uint8_t *parts[64];
        size_t sizes[64];
        auto n = zlm_h264enc_encode(rust, reinterpret_cast<const uint8_t *>(frame.data() + 4), size, 90000, 1, parts, sizes, 64);
        require(n > 0 && size_t(n) == sink->packets.size(), "H264 partition count");
        for (int i = 0; i < n; ++i) {
            auto &packet = sink->packets[i];
            require(packet->getPayloadSize() == sizes[i] && !std::memcmp(packet->getPayload(), parts[i], sizes[i]), "H264 payload");
            require(packet->getHeader()->mark == (i + 1 == n), "H264 marker");
            decoders.feed(packet);
        }
    }
    zlm_h264enc_destroy(rust);
    require(decoders.frames == 7, "missing decoded IDR");
}

void testSorter() {
    auto sorter = zlm_sorter_create(4);
    uint8_t *data[2];
    size_t lengths[2];
    uint16_t seqs[2];
    auto push = [&](uint16_t seq, uint8_t byte, size_t capacity) { return zlm_sorter_push(sorter, seq, &byte, 1, seqs, data, lengths, capacity); };
    require(push(65534, 1, 2) == 1 && *data[0] == 1, "sorter first");
    require(push(0, 3, 2) == 0, "sorter buffering");
    require(push(65535, 2, 1) == ZLM_ERR_BUF_SMALL, "sorter capacity");
    require(push(65535, 2, 2) == 2 && seqs[0] == 65535 && !seqs[1], "sorter retry");
    require(lengths[0] == 1 && lengths[1] == 1 && *data[0] == 2 && *data[1] == 3, "sorter data lifetime");
    zlm_sorter_destroy(sorter);
}

class ReferenceHls : public HlsMaker {
public:
    ReferenceHls()
        : HlsMaker(false, 1.0f, 5, false) {}
    std::string playlist;
    void finish() { flushLastSegment(true); }

private:
    std::string onOpenSegment(uint64_t seq) override { return "seg_" + std::to_string(seq) + ".ts"; }
    void onDelSegment(uint64_t) override {}
    void onWriteInitSegment(const char *, size_t) override {}
    void onWriteSegment(const char *, size_t) override {}
    void onWriteHls(const std::string &data, bool delayed) override {
        if (!delayed) {
            playlist = data;
        }
    }
};

std::vector<unsigned> durations(const std::string &playlist) {
    std::vector<unsigned> out;
    std::istringstream input(playlist);
    std::string line;
    while (std::getline(input, line)) {
        if (line.find("#EXTINF:") == 0) {
            out.emplace_back(static_cast<unsigned>(std::stod(line.substr(8)) * 1000 + 0.5));
        }
    }
    return out;
}

void testHlsTiming() {
    ReferenceHls cpp;
    auto rust = zlm_hls_create(1000, 5);
    uint8_t packet[188] = { 0x47 };
    for (auto time : { 0, 960, 1000, 1960, 2000, 2960 }) {
        bool key = time % 1000 == 0;
        cpp.inputData(reinterpret_cast<const char *>(packet), sizeof(packet), time, key);
        require(zlm_hls_push(rust, packet, sizeof(packet), time, key) >= 0, "HLS input");
    }
    cpp.finish();
    require(zlm_hls_finish(rust) == 1, "HLS tail");
    const uint8_t *data;
    size_t len;
    require(zlm_hls_playlist(rust, &data, &len) == 0, "HLS timing playlist");
    std::string actual(reinterpret_cast<const char *>(data), len);
    zlm_hls_destroy(rust);
    auto expected = durations(cpp.playlist);
    require(expected.size() == 3 && expected == durations(actual), "HlsMaker EXTINF mismatch");
}

void testTsAndHls() {
    auto muxer = zlm_ts_create(1, 0);
    auto hls = zlm_hls_create(1000, 2);
    const uint8_t idr[] = { 0, 0, 0, 1, 0x65, 1, 2, 3 };
    const uint8_t *ts;
    size_t len;
    for (unsigned i = 0; i <= 2; ++i) {
        auto pts = i * 90000;
        require(zlm_ts_write(muxer, idr, sizeof(idr), pts, pts, 1, 1, &ts, &len) == 0, "TS video");
        require(len >= 3 * 188 && len % 188 == 0, "TS length");
        for (size_t n = 0; n < len; n += 188) {
            require(ts[n] == 0x47, "TS sync");
        }
        require(zlm_hls_push(hls, ts, len, i * 1000, 1) == int(i != 0), "HLS boundary");
    }
    zlm_ts_destroy(muxer);
    require(zlm_hls_finish(hls) == 1 && zlm_hls_finish(hls) == 0, "HLS final segment");
    const uint8_t *data;
    require(zlm_hls_segment(hls, 0, &data, &len) == ZLM_ERR_BAD_ARGS, "evicted HLS segment");
    require(zlm_hls_segment(hls, 1, &data, &len) == 0 && len && data[0] == 0x47, "HLS segment");
    require(zlm_hls_playlist(hls, &data, &len) == 0, "HLS playlist");
    std::string playlist(reinterpret_cast<const char *>(data), len);
    require(
        playlist.find("#EXT-X-MEDIA-SEQUENCE:1") != std::string::npos && playlist.find("#EXT-X-ENDLIST") != std::string::npos, "HLS media sequence and EOS");
    zlm_hls_destroy(hls);
}

void testHttp() {
    auto splitter = zlm_http_splitter_create(512);
    std::string body;
    auto callback = [](const char *, size_t, const uint8_t *p, size_t len, void *ctx) {
        static_cast<std::string *>(ctx)->append(reinterpret_cast<const char *>(p), len);
    };
    const char input[] = "POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n2\r\na\0\r\n1\r\nb\r\n0\r\n\r\n";
    int messages = 0;
    for (size_t i = 0; i < sizeof(input) - 1; ++i) {
        messages += zlm_http_splitter_input(splitter, reinterpret_cast<const uint8_t *>(input + i), 1, callback, &body);
    }
    zlm_http_splitter_destroy(splitter);
    require(messages == 1 && body == std::string("a\0b", 3), "HTTP chunked binary body");
}

} // namespace

int main(int argc, char **argv) {
    try {
        testRtp();
        testH264Frames();
        testH264();
        testSorter();
        testHttp();
        testTsAndHls();
        testHlsTiming();
        if (argc == 2) {
            replay(argv[1]);
        }
        return 0;
    } catch (const std::exception &ex) {
        std::cerr << ex.what() << std::endl;
        return 1;
    }
}
