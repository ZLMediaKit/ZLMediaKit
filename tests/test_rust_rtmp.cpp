#ifdef ENABLE_RUST_PARSER

#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>
#include "Rtmp/RtmpProtocol.h"

using namespace mediakit;
using namespace std;
using toolkit::BufferLikeString;

namespace {

void require(bool ok, const char *message) {
    if (!ok) {
        throw runtime_error(message);
    }
}

template<size_t N>
string wire(const char (&data)[N]) {
    return string(data, N - 1);
}

class Receiver : public RtmpProtocol {
public:
    vector<RtmpPacket::Ptr> packets;

    Receiver() {
        startClientSession([] {}, false);
        string reply(1 + 2 * sizeof(RtmpHandshake), 0);
        reply[0] = HANDSHAKE_PLAINTEXT;
        onParseRtmp(&reply[0], reply.size());
    }

    void feed(const string &data) {
        for (char byte : data) {
            char input[] = {byte, 0};
            onParseRtmp(input, 1);
        }
    }

    void onSendRawData(toolkit::Buffer::Ptr) override {}
    void onRtmpChunk(RtmpPacket::Ptr packet) override { packets.emplace_back(std::move(packet)); }
};

void test_chunks() {
    Receiver receiver;
    receiver.feed(wire("\x06\0\0\x64\0\0\x0a\x08\x04\x03\x02\x01\x91Opushello"));
    receiver.feed(wire("\x46\0\0\x11\0\0\x06\x08\xd0world"));
    receiver.feed(wire("\x86\0\0\x14" "123456"));
    receiver.feed(wire("\xc6" "abcdef"));
    const uint32_t stamps[] = {100, 117, 137, 157};
    require(receiver.packets.size() == 4, "RTMP fmt 0-3 delivery");
    for (size_t i = 0; i < receiver.packets.size(); ++i) {
        auto &pkt = receiver.packets[i];
        require(pkt->chunk_id == 6 && pkt->stream_index == 0x01020304 && pkt->type_id == MSG_AUDIO, "RTMP inherited fields");
        require(pkt->time_stamp == stamps[i] && pkt->body_size == (i ? 6 : 10), "RTMP delta or length");
    }
    receiver.feed(wire("\x02\0\0\0\0\0\x04\x01\0\0\0\0\0\0\0\x02"));
    receiver.feed(wire("\x01\x01\x02\xff\xff\xff\0\0\x03\x09\x01\0\0\0\x01\x23\x45\x67" "ab"));
    receiver.feed(wire("\0\xff\0\0\x12\0\0\x01\x08\x02\0\0\0x"));
    receiver.feed(wire("\xc1\x01\x02\x01\x23\x45\x67"));
    require(receiver.packets.size() == 5 && receiver.packets.back()->chunk_id == 319, "RTMP incomplete continuation or interleaving");
    receiver.feed("c");
    require(receiver.packets.size() == 6, "RTMP split continuation");
    auto &last = receiver.packets.back();
    require(last->chunk_id == 577 && last->time_stamp == 0x01234567 && last->ts_field == 0xffffff, "RTMP extended timestamp");
    require(last->buffer.substr(0, 3) == "abc", "RTMP reassembled payload");
}

void roundtrip(const string &data) {
    BufferLikeString input(data);
    AMFDecoder decoder(input, 0);
    AMFEncoder encoder;
    while (decoder.remain()) {
        encoder << decoder.load<AMFValue>();
    }
    require(encoder.data() == data, "AMF0 byte roundtrip");
}

void test_amf0() {
    for (auto &prefix : {wire("\x03\0\x01x"), wire("\x08\0\0\0\x01\0\x01x"), wire("\x0a\0\0\0\x01")}) {
        string nested(1, '\x05');
        for (int i = 0; i < 64; ++i) {
            nested = prefix + nested;
            if (prefix[0] != 10) {
                nested += wire("\0\0\x09");
            }
        }
        roundtrip(nested);
    }
    roundtrip(string(18, 0) + wire("\x02\0\x0aonMetaData"));
    const auto fields = wire("\0\x01z\x03\0\0\x09\0\x01" "a\x07\0\x01\0\0\x09");
    roundtrip(wire("\x03") + fields);
    roundtrip(wire("\x08\0\0\0\x02") + fields);
    roundtrip(wire("\x0b\x3f\xf0\0\0\0\0\0\0\xff\xc4\x07\0\0\x01\x01\x05\x06"));
    roundtrip(wire("\x02\0\0\x0c\0\0\0\x01x\x02\0\x02\xff\0"));
    AMFEncoder encoder;
    encoder << string() << "" << nullptr << 42 << true;
    require(encoder.data() == wire("\x05\x02\0\0\x05\0\x40\x45\0\0\0\0\0\0\x01\x01"), "AMF0 typed writes");
    BufferLikeString truncated(wire("\x02\0\x03xy"));
    AMFDecoder decoder(truncated, 0);
    try {
        decoder.load<string>();
        throw runtime_error("truncated AMF string accepted");
    } catch (const runtime_error &ex) {
        require(string(ex.what()) == "Not enough data" && decoder.remain() == 2, "AMF string error offset");
    }
}

void test_amf3() {
    BufferLikeString input(wire("\x06\x03k\x06\0\x04\xff\xff\xff\xff\x05\x3f\xf0\0\0\0\0\0\0"
                                "\x09\x03\0\x03\x01\x04\x2a\x09\x05\x01\x01\x02"));
    AMFDecoder decoder(input, 0, 3);
    require(decoder.load<string>() == "k" && decoder.load<string>() == "k", "AMF3 string reference");
    require(decoder.load<int>() == -1 && decoder.load<double>() == 1., "AMF3 typed numbers");
    auto mixed = decoder.load<AMFValue>();
    require(mixed["k"].as_boolean() && mixed["0"].as_integer() == 42, "AMF3 associative and dense entries");
    auto dense = decoder.load<AMFValue>();
    require(dense.type() == AMF_STRICT_ARRAY && !decoder.remain(), "AMF3 dense array");
    BufferLikeString switched(wire("\x11\x04\x2a\x05"));
    AMFDecoder amf0(switched, 0);
    require(amf0.load<AMFValue>().as_integer() == 42 && amf0.load<AMFValue>().type() == AMF_NULL, "AMF0 embedded AMF3 value");

    // AMF0 [AMF3 [[], ref(1)], {}, ref(1)] uses two independent source tables.
    BufferLikeString nested(wire("\x0a\0\0\0\x03\x11\x09\x05\x01\x09\x01\x01\x09\x02\x03\0\0\x09\x07\0\x01"));
    auto array = AMFDecoder(nested, 0).load<AMFValue>();
    AMFEncoder encoder;
    encoder << AMFValue(AMF_OBJECT) << array;
    const auto arrays = wire("\x0a\0\0\0\x03\x0a\0\0\0\x02\x0a\0\0\0\0");
    require(encoder.data() == wire("\x03\0\0\x09") + arrays + wire("\x07\0\x03\x03\0\0\x09\x07\0\x04"), "AMF0 target reference indices");
    encoder.clear();
    encoder << array;
    require(encoder.data() == arrays + wire("\x07\0\x02\x03\0\0\x09\x07\0\x03"), "AMF0 reference reset");
}

} // namespace

int main() {
    try {
        test_chunks();
        test_amf0();
        test_amf3();
    } catch (const exception &ex) {
        cerr << ex.what() << endl;
        return 1;
    }
    return 0;
}

#endif
