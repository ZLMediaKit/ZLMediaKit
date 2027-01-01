#ifdef ENABLE_RUST_PARSER

#include <limits>
#include <memory>
#include <stdexcept>
#include <vector>
#include "Common/Stamp.h"
#include "Rtsp/RtpReceiver.h"

using namespace mediakit;

namespace {

void check(bool ok, const char *message) {
    if (!ok) {
        throw std::runtime_error(message);
    }
}

void testDts() {
    DtsGenerator generator;
    uint64_t dts = 99;
    check(generator.peekDts(300) == 300 && !generator.getDts(0, dts) && dts == 0, "empty DTS window");
    for (uint64_t pts : {300, 100, 200, 600, 400, 500}) {
        check(!generator.getDts(pts, dts) && dts == pts, "DTS warmup");
        check(generator.getDts(pts, dts) && dts == pts, "repeated slice");
    }
    check(generator.getDts(900, dts) && dts == 450, "B-frame window");
    DtsGenerator copy(generator), assigned;
    assigned = generator;
    check(generator.getDts(401, dts) && dts == 401 && generator.peekDts(550) == 402, "short CTS");
    check(copy.peekDts(700) == 550 && assigned.getDts(700, dts) && dts == 550, "independent windows");
    DtsGenerator moved(std::move(copy));
    check(moved.getDts(700, dts) && dts == 550 && !copy.getDts(700, dts), "DTS handle ownership");
}

void testStamps() {
    DeltaStamp delta;
    delta.setMaxDelta(40);
    check(delta.relativeStamp(100) == 0 && delta.relativeStamp(140) == 40, "delta threshold");
    check(delta.relativeStamp(130) == 30 && delta.relativeStamp(171) == 70, "rollback and jump");
    delta.reset();
    check(delta.deltaStamp(0) == 0 && delta.deltaStamp(100) == 0 && delta.deltaStamp(141) == 1, "delta reset");

    Stamp stamp, master;
    int64_t dts, pts;
    stamp.revise(1000, 1500, dts, pts);
    check(dts == 0 && pts == 500, "CTS threshold");
    stamp.revise(1040, 499, dts, pts);
    check(dts == 40 && pts == 40, "invalid CTS");
    stamp.revise(1040, 1060, dts, dts);
    check(dts == 60 && stamp.getRelativeStamp() == 40, "aliased output");
    stamp.enableRollback(true);
    stamp.revise(1030, 0, dts, pts);
    check(dts == 60 && pts == 60 && stamp.getRelativeStamp() == 30, "monotonic output");
    stamp.setPlayBack();
    stamp.revise(20, 0, dts, pts);
    check(dts == 20 && pts == 20, "playback");

    stamp.setPlayBack(false);
    stamp.reset();
    master.setRelativeStamp(500);
    master.revise(1000, 0, dts, pts);
    stamp.follow(master);
    stamp.revise(1010, 0, dts, pts);
    check(dts == 0 && stamp.getRelativeStamp() == 510, "follow after output");
    master.revise(2000, 0, dts, pts);
    stamp.revise(2000, 0, dts, pts);
    check(dts == 511 && stamp.getRelativeStamp() == 511, "jump waits for next master frame");
    stamp.reset();
    stamp.syncTo(master);
    stamp.revise(2000, 0, dts, pts);
    check(dts == 0 && stamp.getRelativeStamp() == 501, "sync after reset");
}

void testPackets() {
    using Packet = std::unique_ptr<int>;
    PacketSortor<Packet> sorter;
    std::vector<int> output;
    sorter.setOnSort([&](uint16_t seq, Packet packet) {
        check(seq == *packet, "duplicate replaced original packet");
        output.push_back(*packet);
    });
    const auto no_timeout = (std::numeric_limits<size_t>::max)();
    sorter.setParams(10, no_timeout, 4);
    for (int seq : {65533, 2, 1, 65534, 4}) {
        sorter.sortPacket(seq, Packet(new int(seq)));
    }
    sorter.sortPacket(2, Packet(new int(99)));
    check(output == std::vector<int>({65533, 65534}) && sorter.getJitterSize() == 3, "wrap and distance threshold");
    sorter.sortPacket(5, Packet(new int(5)));
    sorter.sortPacket(3, Packet(new int(3)));
    check(output == std::vector<int>({65533, 65534, 1, 2, 3, 4, 5}), "forced flush across wrap");

    sorter.clear();
    output.clear();
    sorter.setParams(10, no_timeout, 2);
    for (int seq : {1000, 700, 701, 702}) {
        sorter.sortPacket(seq, Packet(new int(seq)));
    }
    check(output == std::vector<int>({1000, 700}) && sorter.getJitterSize() == 2, "sender sequence reset");
    sorter.flush();
    check(output == std::vector<int>({1000, 700, 701, 702}), "flush consecutive packets");

    sorter.setOnSort([&](uint16_t seq, Packet) {
        if (seq == 705) {
            throw std::runtime_error("callback");
        }
    });
    sorter.sortPacket(705, Packet());
    bool threw = false;
    try {
        sorter.sortPacket(704, Packet());
        sorter.sortPacket(703, Packet());
    } catch (const std::runtime_error &) {
        threw = true;
    }
    check(threw && !sorter.getJitterSize(), "callback exception must release cached packet");
}

} // namespace

int main() {
    testDts();
    testStamps();
    testPackets();
    return 0;
}

#endif
