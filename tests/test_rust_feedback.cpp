#ifdef ENABLE_RUST_PARSER
#include "Rtcp/RtcpContext.h"
#include "Rtcp/RtcpFCI.h"
#include <cstring>
#include <stdexcept>
#include <vector>

using namespace mediakit;

namespace {

void require(bool ok, const char *message) {
    if (!ok) {
        throw std::runtime_error(message);
    }
}

void testCompound() {
    uint8_t wire[] = {
        0x83, 201, 0, 1, 0, 0, 0, 1,
        0x81, 202, 0, 2, 0x11, 0x22, 0x33, 0x44, 1, 255, 0, 0,
        0x82, 202, 0, 2, 0x55, 0x66, 0x77, 0x88, 1, 1, 'a', 0,
        0x80, 200, 0, 6, 0, 0, 0, 2,
    };
    const auto packets = RtcpHeader::loadFromBytes(reinterpret_cast<char *>(wire), sizeof(wire));
    require(packets.size() == 2, "skip invalid SDES and stop at incomplete SR");
    const auto rr = static_cast<RtcpRR *>(packets[0]);
    const auto sdes = static_cast<RtcpSdes *>(packets[1]);
    require(rr->report_count == 0 && rr->ssrc == 1, "RR count and host order");
    require(reinterpret_cast<uint8_t *>(sdes) == wire + 20 && sdes->report_count == 1, "SDES offset and count");
    require(sdes->chunks.ssrc == 0x55667788 && sdes->chunks.text[0] == 'a', "SDES in-place conversion");
}

void testFeedback() {
    std::vector<bool> lost(16, false);
    lost.front() = lost.back() = true;
    FCI_NACK nack(65534, lost);
    const uint8_t expected[] = { 0xff, 0xfe, 0x80, 1 };
    require(std::memcmp(&nack, expected, sizeof(expected)) == 0, "NACK wire order");
    lost.insert(lost.begin(), true);
    require(nack.getBitArray() == lost, "NACK implicit PID and BLP order");

    const auto remb = FCI_REMB::create({ 0x11223344, 0x55667788 }, 1500007);
    auto fb = RtcpFB::create(PSFBType::RTCP_PSFB_REMB, remb.data(), remb.size());
    const auto &rate = fb->getFci<FCI_REMB>();
    require(rate.getBitRate() == 1500000 && remb.size() == 16, "REMB mantissa truncation");
    FCI_SLI sli(0x2005, 0x4321, 0x41);
    require(sli.getFirst() == 5 && sli.getNumber() == 0x321 && sli.getPicID() == 1, "SLI bit widths");
    FCI_FIR fir(0x11223344, 255, 0xffaa5512);
    require(fir.getSSRC() == 0x11223344 && fir.getSeq() == 255 && fir.getReserved() == 0xaa5512, "FIR fields");
}

void testReports() {
    RtcpContextForSend sender;
    sender.onRtp(10, 1234, 10500, 90000, 120);
    auto sr_buf = sender.createRtcpSR(9);
    const auto sr_packets = RtcpHeader::loadFromBytes(sr_buf->data(), sr_buf->size());
    require(sr_packets.size() == 1, "SR framing");
    const auto sr = static_cast<RtcpSR *>(sr_packets.front());
    require(sr->ntpmsw == 0x83aa7e8a && sr->ntplsw == 0x80000000, "SR Unix to NTP");
    require(sr->packet_count == 1 && sr->octet_count == 120 && sr->rtpts == 1234, "SR counters");

    RtcpContextForRecv receiver;
    receiver.onRtcp(sr);
    receiver.onRtp(65534, 0, 0, 90000, 20);
    receiver.onRtp(1, 1000, 1, 90000, 30);
    require(receiver.getExpectedPacketsInterval() == 4 && receiver.getLostInterval() == 2, "wrapped RTP sequence");
    auto rr_buf = receiver.createRtcpRR(7, 9);
    const auto rr_packets = RtcpHeader::loadFromBytes(rr_buf->data(), rr_buf->size());
    require(rr_packets.size() == 1, "RR framing");
    const auto &item = static_cast<RtcpRR *>(rr_packets.front())->items;
    require(item.fraction == 128 && item.cumulative == 2, "queries must not reset the RR loss baseline");
    require(item.seq_cycles == 1 && item.seq_max == 1 && item.last_sr_stamp == 0x7e8a8000, "RR sequence and LSR");
    sender.onRtcp(rr_packets.front());
}

} // namespace

int main() {
    testCompound();
    testFeedback();
    testReports();
    return 0;
}
#endif
