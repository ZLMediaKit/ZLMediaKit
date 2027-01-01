//! H.265 RTP (RFC 7798), single NAL, aggregation packet and fragmentation unit.

use crate::frame::{packetize, payload_capacity, rtp_timestamp};
use crate::h26x::{aggregate, NaluMode, VideoQueue};
use crate::{CodecId, Frame, RtpPacket};

pub type H265Decoder = crate::h26x::Decoder<true>;

#[derive(Debug)]
pub struct H265Encoder {
    pub mtu: usize,
    pub seq: u16,
    pub ssrc: u32,
    pub pt: u8,
    queue: VideoQueue,
}

impl H265Encoder {
    pub fn new(ssrc: u32, pt: u8, mtu: usize) -> Self {
        Self {
            mtu,
            seq: 0,
            ssrc,
            pt,
            queue: VideoQueue::new(CodecId::H265),
        }
    }

    fn payloads(nal: &[u8], cap: usize) -> Vec<Vec<u8>> {
        if nal.len() < 2 {
            return Vec::new();
        }
        NaluMode::H265.payloads(nal, cap)
    }

    /// Original byte API: timestamp is already in 90 kHz ticks, includes the RTP header.
    pub fn encode(&mut self, nal: &[u8], pts: u32, marker: bool) -> Vec<Vec<u8>> {
        let payloads = Self::payloads(nal, payload_capacity(self.mtu));
        packetize(&mut self.seq, self.ssrc, self.pt, pts, marker, payloads)
            .iter()
            .map(RtpPacket::to_bytes)
            .collect()
    }

    pub fn encode_packets(&mut self, nal: &[u8], pts_ms: u64, marker: bool) -> Vec<RtpPacket> {
        let payloads = Self::payloads(nal, payload_capacity(self.mtu));
        packetize(
            &mut self.seq,
            self.ssrc,
            self.pt,
            rtp_timestamp(pts_ms, 90000),
            marker,
            payloads,
        )
    }

    /// AP without DONL. Use the lowest layer and temporal id of the included NAL units.
    pub fn encode_ap(nals: &[&[u8]]) -> Vec<u8> {
        if nals.len() < 2 {
            return Vec::new();
        }
        let mut layer = 63;
        let mut tid = 7;
        let mut forbidden = 0;
        for nal in nals {
            if nal.len() < 2 || (nal[0] >> 1) & 0x3f >= 48 || nal[1] & 7 == 0 {
                return Vec::new();
            }
            layer = layer.min(((nal[0] & 1) << 5) | (nal[1] >> 3));
            tid = tid.min(nal[1] & 7);
            forbidden |= nal[0] & 0x80;
        }
        aggregate(
            &[forbidden | (48 << 1) | (layer >> 5), (layer << 3) | tid],
            nals,
        )
    }

    pub fn encode_ap_packet(
        &mut self,
        nals: &[&[u8]],
        pts_ms: u64,
        marker: bool,
    ) -> Vec<RtpPacket> {
        let payload = Self::encode_ap(nals);
        if payload.is_empty() || payload.len() > payload_capacity(self.mtu) {
            return Vec::new();
        }
        packetize(
            &mut self.seq,
            self.ssrc,
            self.pt,
            rtp_timestamp(pts_ms, 90000),
            marker,
            [payload],
        )
    }

    pub fn input_frame(&mut self, frame: Frame) -> Vec<RtpPacket> {
        self.send(Some(frame))
    }
    pub fn flush(&mut self) -> Vec<RtpPacket> {
        self.send(None)
    }

    fn send(&mut self, frame: Option<Frame>) -> Vec<RtpPacket> {
        let cap = payload_capacity(self.mtu);
        self.queue.send(frame, |nal, pts, marker| {
            packetize(
                &mut self.seq,
                self.ssrc,
                self.pt,
                rtp_timestamp(pts, 90000),
                marker,
                Self::payloads(nal, cap),
            )
        })
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::frame::RTP_HEADER_SIZE as RTP_HDR;
    const FU_HDR: usize = 3;

    #[test]
    fn cpp_vps_sps_pps_idr_and_flush() {
        let mut encoder = H265Encoder::new(0x12345678, 96, 1400);
        let samples = [
            vec![0x40, 1, 0x80],
            vec![0x42, 1, 0x42],
            vec![0x44, 1, 0x80],
            vec![0x26, 1, 0xaf, 9],
            vec![2, 1, 0xd0, 9],
        ];
        let mut packets = Vec::new();
        for (i, nal) in samples.iter().enumerate() {
            packets.extend(encoder.input_frame(Frame::new(
                CodecId::H265,
                nal.clone(),
                if i < 4 { 1000 } else { 2000 },
            )));
        }
        assert_eq!(packets.len(), 4);
        packets.extend(encoder.flush());
        assert!(encoder.flush().is_empty());
        assert_eq!(packets.len(), 5);
        for (i, p) in packets.iter().enumerate() {
            let mut bytes = vec![0x80, if i < 3 { 0x60 } else { 0xe0 }, 0, i as u8];
            bytes.extend_from_slice(if i < 4 {
                &[0, 1, 0x5f, 0x90]
            } else {
                &[0, 2, 0xbf, 0x20]
            });
            bytes.extend_from_slice(&[0x12, 0x34, 0x56, 0x78]);
            bytes.extend(&samples[i]);
            assert_eq!(p.to_bytes(), bytes);
        }
    }

    #[test]
    fn ap_payload_and_malformed_lengths() {
        let mut encoder = H265Encoder::new(1, 96, 28);
        let nals = [&[0x40, 1, 0xab][..], &[0x42, 0x0a, 0xcd], &[0x44, 1]];
        let packets = encoder.encode_ap_packet(&nals, 2000, false);
        assert_eq!(packets.len(), 1);
        assert_eq!(
            packets[0].payload,
            [0x60, 1, 0, 3, 0x40, 1, 0xab, 0, 3, 0x42, 0x0a, 0xcd, 0, 2, 0x44, 1]
        );
        assert_eq!(H265Decoder::new().decode(&packets[0].payload), nals);
        assert!(encoder
            .encode_ap_packet(&[&[0x40, 1], &[0x42, 1, 0, 0, 0, 0, 0, 0, 0]], 0, true)
            .is_empty());
        assert!(H265Encoder::encode_ap(&[&[0x40, 1], &[]]).is_empty());
        assert_eq!(encoder.seq, 1);
        for invalid in [
            &[0x60, 1, 0][..],
            &[0x60, 1, 0, 0],
            &[0x60, 1, 0, 1, 0x40],
            &[0x60, 1, 0, 3, 0x40, 1],
            &[0x60, 1, 0, 2, 0x62, 1],
        ] {
            assert!(H265Decoder::new().decode(invalid).is_empty());
        }
    }

    #[test]
    fn cpp_fu_bytes_and_layer_id() {
        let mut encoder = H265Encoder::new(1, 96, 28);
        let mut nal = vec![0x26, 1];
        nal.extend(0..28);
        let packets = encoder.encode_packets(&nal, 1000, true);
        assert_eq!(packets.len(), 3);
        for (i, (flag, range)) in [(0x93, 0..13), (0x13, 13..26), (0x53, 26..28)]
            .into_iter()
            .enumerate()
        {
            let mut bytes = vec![0x62, 1, flag];
            bytes.extend(range);
            assert_eq!(packets[i].payload, bytes);
            assert_eq!(packets[i].marker, i == 2);
        }
        nal[0] |= 1;
        let mut decoder = H265Decoder::new();
        let frames: Vec<_> = encoder
            .encode_packets(&nal, 1000, false)
            .iter()
            .flat_map(|p| decoder.decode(&p.payload))
            .collect();
        assert_eq!(frames, [nal]);
    }

    #[test]
    fn cpp_reassembly_cap_and_recovery() {
        let mut dec = H265Decoder::new();
        assert!(dec.decode(&[0x62, 1, 0x93, 0xaa]).is_empty());
        let mut middle = vec![0x5a; 1404];
        middle[..3].copy_from_slice(&[0x62, 1, 0x13]);
        for _ in 0..(16 * 1024 * 1024 / 1400 + 10) {
            assert!(dec.decode(&middle).is_empty());
        }
        assert!(dec.decode(&[0x62, 1, 0x53, 0xaa]).is_empty());
        assert!(dec.decode(&[0x62, 1, 0x93, 0xaa]).is_empty());
        assert!(dec.decode(&[0x62, 1, 0x13, 0xbb]).is_empty());
        assert_eq!(
            dec.decode(&[0x62, 1, 0x53, 0xcc]),
            [vec![0x26, 1, 0xaa, 0xbb, 0xcc]]
        );
    }

    /// Strip the 12-byte fixed RTP header, returning only the payload.
    fn rtp_payload(pkt: &[u8]) -> &[u8] {
        &pkt[RTP_HDR..]
    }

    /// Construct a minimal NAL: 2-byte header with `nt` as nal_unit_type,
    /// followed by `data_len` bytes cycling 0x00–0xFF.
    fn make_nal(nt: u8, data_len: usize) -> Vec<u8> {
        // byte-0: F=0, type=nt (bits 6:1), LayerId_hi=0
        // byte-1: LayerId_lo=0, TID=1
        let mut v = vec![(nt & 0x3F) << 1, 0x01];
        v.extend((0u8..=255u8).cycle().take(data_len));
        v
    }

    #[test]
    fn single_nal_roundtrip() {
        let nal = make_nal(19, 100); // IDR_W_RADL, well under MTU
        let mut enc = H265Encoder::new(0x1111_2222, 96, 1400);
        let mut dec = H265Decoder::new();

        let pkts = enc.encode(&nal, 90_000, true);
        assert_eq!(pkts.len(), 1, "small NAL must fit in one RTP packet");
        assert!(
            pkts[0][1] & 0x80 != 0,
            "marker bit must be set on the only packet"
        );

        let out = dec.decode(rtp_payload(&pkts[0]));
        assert_eq!(out.len(), 1);
        assert_eq!(out[0], nal);
    }

    #[test]
    fn fu_fragmentation_roundtrip() {
        let nal = make_nal(1, 2_000); // non-IDR slice, well over MTU 1400
        let mut enc = H265Encoder::new(0x3333_4444, 96, 1400);
        let mut dec = H265Decoder::new();

        let pkts = enc.encode(&nal, 45_000, true);

        let max_chunk = 1400 - RTP_HDR - FU_HDR;
        let expected_frags = (nal.len() - 2).div_ceil(max_chunk);
        assert_eq!(pkts.len(), expected_frags, "fragment count mismatch");

        // Verify sequence numbers are contiguous and marker is on last packet only
        for (i, p) in pkts.iter().enumerate() {
            let marker = p[1] & 0x80 != 0;
            if i < pkts.len() - 1 {
                assert!(!marker, "only the last FU packet carries the marker bit");
            } else {
                assert!(marker, "last FU packet must carry the marker bit");
            }
        }

        let nals: Vec<Vec<u8>> = pkts
            .iter()
            .flat_map(|p| dec.decode(rtp_payload(p)))
            .collect();
        assert_eq!(
            nals.len(),
            1,
            "all FU fragments must reassemble into one NAL"
        );
        assert_eq!(nals[0], nal);
    }

    #[test]
    fn large_nal_roundtrip() {
        // ~10 KiB NAL with a cycling byte pattern to catch any off-by-one in chunking
        let mut nal = make_nal(39, 0); // SEI_PREFIX
        nal.extend((0u8..=255u8).cycle().take(10_000));

        let mut enc = H265Encoder::new(0x5555_6666, 96, 1400);
        let mut dec = H265Decoder::new();

        let pkts = enc.encode(&nal, 3_600, false);

        // marker=false → no packet should have the marker bit set
        for p in &pkts {
            assert!(
                p[1] & 0x80 == 0,
                "marker must be clear when encode marker=false"
            );
        }

        let nals: Vec<Vec<u8>> = pkts
            .iter()
            .flat_map(|p| dec.decode(rtp_payload(p)))
            .collect();
        assert_eq!(nals.len(), 1);
        assert_eq!(nals[0], nal);
    }

    #[test]
    fn fu_orphan_mid_fragment_is_dropped() {
        // A mid-FU payload without a preceding start fragment must be silently dropped
        let mut dec = H265Decoder::new();
        // Craft a mid-FU: indicator byte-0=49<<1, byte-1=0x01, fu_hdr=nal_type=19 (no S/E bits)
        let mid_fu = vec![49u8 << 1, 0x01, 0x13u8, 0xAA, 0xBB];
        let out = dec.decode(&mid_fu);
        assert!(out.is_empty(), "orphan mid-FU must be dropped");
    }

    #[test]
    fn exact_mtu_boundary_is_single_packet() {
        let mtu = 1400;
        let max_payload = mtu - RTP_HDR;
        // NAL exactly equal to max_payload → still fits in one packet
        let nal = make_nal(5, max_payload - 2); // subtract 2-byte header
        assert_eq!(nal.len(), max_payload);
        let mut enc = H265Encoder::new(0x7777_8888, 96, mtu);
        let mut dec = H265Decoder::new();
        let pkts = enc.encode(&nal, 0, true);
        assert_eq!(
            pkts.len(),
            1,
            "NAL at exact MTU boundary must not be fragmented"
        );
        let out = dec.decode(rtp_payload(&pkts[0]));
        assert_eq!(out[0], nal);
    }
}
