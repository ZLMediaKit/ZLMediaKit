#ifdef ENABLE_RUST_PARSER

#include <stdexcept>
#include <string>
#include "Common/config.h"
#include "Record/HlsMaker.h"

using namespace mediakit;
using namespace toolkit;
using namespace std;

namespace {

void require(bool condition, const char *message) {
    if (!condition) {
        throw runtime_error(message);
    }
}

class Recorder : public HlsMaker {
public:
    using HlsMaker::HlsMaker;
    using HlsMaker::flushLastSegment;
    string primary, delayed, dash;
    uint64_t last_duration = 0;
    size_t writes = 0, closed = 0, removed = 0;

    void feed(uint64_t stamp, bool key) { inputData("x", 1, stamp, key); }

private:
    string onOpenSegment(uint64_t index) override {
        return to_string(index) + (isFmp4() ? ".m4s?x=1&y=2" : ".ts");
    }
    void onDelSegment(uint64_t index) override {
        require(index == removed, "deletion order");
        ++removed;
    }
    void onWriteInitSegment(const char *, size_t) override {}
    void onWriteSegment(const char *, size_t) override { ++writes; }
    void onFlushLastSegment(uint64_t duration) override {
        last_duration = duration;
        ++closed;
    }
    void onWriteHls(const string &data, bool delay) override {
        (delay ? delayed : primary) = data;
    }
    void onWriteDash(const string &data, bool) override { dash = data; }
};

void testLive() {
    Recorder live(true, 1.0f, 2, false);
    live.feed(50, false);
    live.feed(100, true);
    live.feed(140, true);
    require(live.writes == 2 && live.last_duration == 100, "fast registration and ignored preroll");
    live.feed(1060, false);
    live.feed(1100, true);
    live.feed(2294, false);
    live.feed(2300, true);
    live.feed(3294, false);
    live.flushLastSegment(true);
    const string start = "#EXTM3U\n#EXT-X-VERSION:7\n#EXT-X-ALLOW-CACHE:NO\n#EXT-X-TARGETDURATION:2\n#EXT-X-MEDIA-SEQUENCE:";
    const string map = "\n#EXT-X-MAP:URI=\"init.mp4\"\n";
    const string end = "#EXTINF:1.23,\n2.m4s?x=1&y=2\n#EXTINF:1,\n3.m4s?x=1&y=2\n#EXT-X-ENDLIST\n";
    require(live.primary == start + "2" + map + end, "primary fMP4 playlist");
    require(live.delayed == start + "1" + map + "#EXTINF:0.96,\n1.m4s?x=1&y=2\n" + end, "delayed fMP4 playlist");
    require(live.removed == 1 && live.closed == 4 && !live.dash.empty(), "retention and DASH publication");
}

void testEvent() {
    Recorder event(false, 1.0005f, 0, true);
    event.feed(5000, true);
    event.feed(5900, false);
    event.feed(10, false);
    event.feed(1010, true);
    require(event.closed == 0, "fractional duration after rollback");
    event.feed(1011, true);
    event.inputData(nullptr, 0, 0, false);
    require(event.last_duration == 1 && event.primary.find("ENDLIST") == string::npos, "reset is not EOF");
    event.feed(1020, true);
    event.feed(2011, true);
    event.flushLastSegment(true);
    event.flushLastSegment(true);
    require(event.closed == 3 && event.writes == 6 && event.removed == 0, "event reopen and idempotent EOF");
    require(event.primary == "#EXTM3U\n#EXT-X-VERSION:4\n#EXT-X-PLAYLIST-TYPE:EVENT\n#EXT-X-TARGETDURATION:1\n"
                             "#EXT-X-MEDIA-SEQUENCE:0\n#EXTINF:1,\n0.ts\n#EXTINF:0.001,\n1.ts\n#EXTINF:1,\n2.ts\n#EXT-X-ENDLIST\n",
            "EVENT playlist");
}

void testLongLive() {
    Recorder live(false, 1.0f, 3, false);
    for (uint64_t i = 0; i < 10001; ++i) {
        live.feed(i * 1000, true);
        live.feed(i * 1000 + 960, false);
    }
    live.flushLastSegment(true);
    require(live.closed == 10001 && live.removed == 9998, "bounded live window");
    require(live.primary.find("#EXT-X-MEDIA-SEQUENCE:9998\n#EXTINF:1,\n9998.ts\n#EXTINF:1,\n9999.ts\n#EXTINF:1,\n10000.ts\n#EXT-X-ENDLIST\n") != string::npos,
            "long live sequence");
}

} // namespace

int main() {
    mINI::Instance()[Hls::kFastRegister] = true;
    mINI::Instance()[Hls::kSegmentDelay] = 1;
    mINI::Instance()[Hls::kSegmentRetain] = 0;
    mINI::Instance()[Hls::kProgramDateTime] = false;
    NOTICE_EMIT(BroadcastReloadConfigArgs, Broadcast::kBroadcastReloadConfig);
    testLive();
    mINI::Instance()[Hls::kFastRegister] = false;
    mINI::Instance()[Hls::kSegmentDelay] = 0;
    NOTICE_EMIT(BroadcastReloadConfigArgs, Broadcast::kBroadcastReloadConfig);
    testEvent();
    testLongLive();
    return 0;
}

#endif
