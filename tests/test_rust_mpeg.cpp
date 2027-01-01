#ifdef ENABLE_RUST_PARSER

#if defined(ENABLE_HLS) || defined(ENABLE_RTPPROXY)
#include "Extension/Factory.h"
#include "Record/MPEG.h"
#include "mpeg-ts.h"
#include <stdexcept>
#include <vector>

using namespace mediakit;
using namespace toolkit;

namespace {

void require(bool condition, const char *message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

struct Capture : MpegMuxer {
    struct Write {
        Buffer::Ptr buffer;
        uint64_t stamp;
        bool key;
    };
    std::vector<Write> writes;

    void onWrite(Buffer::Ptr buffer, uint64_t stamp, bool key) override {
        writes.push_back({ std::move(buffer), stamp, key });
    }
};

void checkProgram(CodecId codec, const std::string &idr) {
    Capture mux;
    std::string expected;
    mpeg_ts_func_t ops = {
        [](void *, size_t size) -> void * { return new char[size]; },
        [](void *, void *data) { delete[] static_cast<char *>(data); },
        [](void *ctx, const void *data, size_t size) {
            static_cast<std::string *>(ctx)->append(static_cast<const char *>(data), size);
            return 0;
        }
    };
    std::unique_ptr<void, decltype(&mpeg_ts_destroy)> reference(mpeg_ts_create(&ops, &expected), mpeg_ts_destroy);
    auto add = [&](CodecId type, int index) {
        auto track = Factory::getTrackByCodecId(type);
        track->setIndex(index);
        require(mux.addTrack(track) && !mux.addTrack(track), "duplicate track");
        return mpeg_ts_add_stream(reference.get(), getMpegIdByCodec(type), nullptr, 0);
    };
    auto video = add(codec, 7);
    auto audio = add(CodecAAC, 2);
    auto other = add(CodecAAC, 9);
    auto frame = Factory::getFrameFromBuffer(codec, std::make_shared<BufferString>(idr), 1000, 1040);
    frame->setIndex(7);
    require(mux.inputFrame(frame) && mux.writes.empty(), "video merger should buffer the IDR");
    mux.flush();
    mux.flush();
    require(mux.writes.size() == 2 && mux.writes[0].key && !mux.writes[1].key, "split IDR callbacks");
    require(mpeg_ts_write(reference.get(), video, 1, 93600, 90000, idr.data(), idr.size()) == 0, "video reference");
    const std::string adts("\xff\xf1\x50\x80\x01\x7f\xfc\x21\x10\x04\x60", 11);
    for (auto index : { 9, 2, 9 }) {
        auto aac = Factory::getFrameFromBuffer(CodecAAC, std::make_shared<BufferString>(adts), 1020, 1020);
        aac->setIndex(index);
        require(mux.inputFrame(aac), "audio input");
        require(mpeg_ts_write(reference.get(), index == 9 ? other : audio, 0, 91800, 91800, adts.data(), adts.size()) == 0, "audio reference");
    }
    mux.resetTracks();
    require(!mux.inputFrame(frame) && mux.writes.size() == 6, "reset tracks");
    auto &end = mux.writes.back();
    require(!end.buffer && !end.key && end.stamp == 1000, "reset notification");
    mux.writes.pop_back();
    std::string actual;
    for (const auto &write : mux.writes) {
        require(write.buffer && write.buffer->size() % 188 == 0 && write.stamp == 1000, "invalid callback");
        require(write.key == actual.empty(), "key position");
        actual.append(write.buffer->data(), write.buffer->size());
    }
    require(actual == expected, "TS differs from libmpeg");
}

} // namespace
#endif

int main() {
#if defined(ENABLE_HLS) || defined(ENABLE_RTPPROXY)
    checkProgram(CodecH264, std::string("\0\0\0\1\x65\x88\x84", 7));
    checkProgram(CodecH265, std::string("\0\0\0\1\x26\x01\x80", 7));
#endif
    return 0;
}
#endif
