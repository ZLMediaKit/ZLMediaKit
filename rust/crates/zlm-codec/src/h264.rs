//! H.264 RTP (RFC 6184), including the ZLMediaKit STAP-A and delayed-marker modes.

use crate::frame::{packetize, payload_capacity, rtp_timestamp, MAX_RTP_PAYLOAD, RTP_HEADER_SIZE};
use crate::h26x::{aggregate, NaluMode, VideoQueue};
use crate::{CodecId, Frame, RtpPacket};

pub type H264Decoder = crate::h26x::Decoder<false>;

#[derive(Debug)]
pub struct H264Encoder {
    mtu: usize,
    pub seq: u16,
    pub ssrc: u32,
    pub pt: u8,
    /// The C++ h264_stap_a setting, used by input_frame/flush only.
    pub stap_a: bool,
    queue: VideoQueue,
}

impl H264Encoder {
    pub fn new(ssrc: u32, pt: u8, mtu: usize) -> Self {
        Self {
            mtu,
            seq: 0,
            ssrc,
            pt,
            stap_a: true,
            queue: VideoQueue::new(CodecId::H264),
        }
    }

    fn payloads(nal: &[u8], cap: usize, stap: bool) -> Vec<Vec<u8>> {
        if nal.is_empty() {
            return Vec::new();
        }
        if stap && nal.len() <= cap - 3 {
            return vec![Self::encode_stap_a(&[nal])];
        }
        NaluMode::H264.payloads(nal, cap)
    }

    /// Payload-only FFI path. Preserve small MTUs, including the 16-byte FFI test.
    pub fn encode(&mut self, nal: &[u8], _pts: u32, _marker: bool) -> Vec<Vec<u8>> {
        let cap = self
            .mtu
            .saturating_sub(RTP_HEADER_SIZE)
            .clamp(3, MAX_RTP_PAYLOAD);
        let payloads = Self::payloads(nal, cap, false);
        self.seq = self.seq.wrapping_add(payloads.len() as u16);
        payloads
    }

    /// Packetize a raw NAL immediately. A marker can only occur on its last packet.
    pub fn encode_packets(&mut self, nal: &[u8], pts_ms: u64, marker: bool) -> Vec<RtpPacket> {
        let payloads = Self::payloads(nal, payload_capacity(self.mtu), false);
        packetize(
            &mut self.seq,
            self.ssrc,
            self.pt,
            rtp_timestamp(pts_ms, 90_000),
            marker,
            payloads,
        )
    }

    /// Aggregate raw NALs, using the greatest NRI in the group.
    pub fn encode_stap_a(nals: &[&[u8]]) -> Vec<u8> {
        let mut nri = 0;
        let mut forbidden = 0;
        for nal in nals {
            let Some(&first) = nal.first() else {
                return Vec::new();
            };
            if first & 0x1f >= 24 {
                return Vec::new();
            }
            nri = nri.max(first & 0x60);
            forbidden |= first & 0x80;
        }
        aggregate(&[forbidden | nri | 24], nals)
    }

    pub fn encode_stap_a_packet(
        &mut self,
        nals: &[&[u8]],
        pts_ms: u64,
        marker: bool,
    ) -> Vec<RtpPacket> {
        let payload = Self::encode_stap_a(nals);
        if payload.is_empty() || payload.len() > payload_capacity(self.mtu) {
            return Vec::new();
        }
        packetize(
            &mut self.seq,
            self.ssrc,
            self.pt,
            rtp_timestamp(pts_ms, 90_000),
            marker,
            [payload],
        )
    }

    /// Cache SPS/PPS and insert them ahead of each IDR at the IDR's PTS.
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
                Self::payloads(nal, cap, self.stap_a),
            )
        })
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn cpp_parameter_sets_and_delay() {
        let mut encoder = H264Encoder::new(0x12345678, 96, 1400);
        for (nal, pts) in [
            (vec![0, 0, 1, 0x67, 0x42, 0, 0x1e], 10),
            (vec![0x68, 0xce, 0x38, 0x80], 20),
            (vec![0x65, 0x88, 0x84], 1000),
        ] {
            assert!(encoder
                .input_frame(Frame::new(CodecId::H264, nal, pts))
                .is_empty());
        }
        let mut packets =
            encoder.input_frame(Frame::new(CodecId::H264, vec![0x06, 5, 1, 0, 0x80], 1000));
        packets.extend(encoder.input_frame(Frame::new(CodecId::H264, vec![0x41, 0x9a, 2], 2000)));
        packets.extend(encoder.flush());
        assert!(encoder.flush().is_empty());
        let payloads = [
            vec![0x78, 0, 4, 0x67, 0x42, 0, 0x1e],
            vec![0x78, 0, 4, 0x68, 0xce, 0x38, 0x80],
            vec![0x78, 0, 3, 0x65, 0x88, 0x84],
            vec![0x18, 0, 5, 6, 5, 1, 0, 0x80],
            vec![0x58, 0, 3, 0x41, 0x9a, 2],
        ];
        assert_eq!(packets.len(), payloads.len());
        for (i, (packet, payload)) in packets.iter().zip(payloads).enumerate() {
            let mut expected = vec![0x80, if i < 3 { 0x60 } else { 0xe0 }, 0, i as u8];
            expected.extend_from_slice(if i < 4 {
                &[0, 1, 0x5f, 0x90]
            } else {
                &[0, 2, 0xbf, 0x20]
            });
            expected.extend_from_slice(&[0x12, 0x34, 0x56, 0x78]);
            expected.extend(payload);
            assert_eq!(packet.to_bytes(), expected);
        }
    }

    #[test]
    fn stap_a_bounds_and_nri() {
        let mut enc = H264Encoder::new(1, 96, 28);
        for nals in [
            &[][..],
            &[&[][..]],
            &[&[0x67][..], &[]],
            &[&[0x78][..]],
            &[&[0x67; 14][..]],
        ] {
            assert!(enc.encode_stap_a_packet(nals, 0, false).is_empty());
        }
        let packets = enc.encode_stap_a_packet(&[&[6, 0x80], &[0x67, 0x42]], 1, true);
        assert_eq!(packets[0].seq, 0);
        assert_eq!(packets[0].payload, [0x78, 0, 2, 6, 0x80, 0, 2, 0x67, 0x42]);
        for malformed in [
            &[0x78, 0, 0][..],
            &[0x78, 0, 1, 0x67, 0],
            &[0x78, 0, 2, 0x68],
            &[0x78, 0, 1, 0x7c],
        ] {
            assert!(H264Decoder::new().decode(malformed).is_empty());
        }
    }

    #[test]
    fn cpp_fua_bytes_and_reassembly_cap() {
        let mut encoder = H264Encoder::new(1, 96, 28);
        let mut nal = vec![0x65];
        nal.extend(0..30);
        let packets = encoder.encode_packets(&nal, 1000, true);
        assert_eq!(packets.len(), 3);
        for (i, expected) in [
            (&[0x7c, 0x85], 0..14),
            (&[0x7c, 5], 14..28),
            (&[0x7c, 0x45], 28..30),
        ]
        .into_iter()
        .enumerate()
        {
            let mut bytes = expected.0.to_vec();
            bytes.extend(expected.1);
            assert_eq!(packets[i].payload, bytes);
            assert_eq!(packets[i].marker, i == 2);
        }
        let mut decoder = H264Decoder::new();
        decoder.decode(&[0x7c, 0x85, 0xaa]);
        let mut middle = vec![0x5a; 1402];
        middle[..2].copy_from_slice(&[0x7c, 5]);
        for _ in 0..(16 * 1024 * 1024 / 1400 + 10) {
            assert!(decoder.decode(&middle).is_empty());
        }
        assert!(decoder.decode(&[0x7c, 0x45, 0xcc]).is_empty());
        assert!(decoder.decode(&[0x7c, 0x85, 0xaa]).is_empty());
        assert_eq!(
            decoder.decode(&[0x7c, 0x45, 0xcc]),
            [vec![0, 0, 0, 1, 0x65, 0xaa, 0xcc]]
        );
    }

    #[test]
    fn cpp_oversized_mtu_and_ffi_minimal_mtu() {
        let mut nal = vec![0x11; 70_000 - 4];
        nal[0] = 0x65;
        let mut enc = H264Encoder::new(0x1234, 96, 100_000);
        let packets = enc.encode(&nal, 1000, true);
        assert_eq!(packets.len(), 2);
        assert_eq!(packets[0].len(), 65_523);
        assert_eq!(&packets[0][..2], &[0x7c, 0x85]);
        assert_eq!(&packets[1][..2], &[0x7c, 0x45]);
        let mut enc = H264Encoder::new(1, 96, 16);
        assert_eq!(
            enc.encode(&[0x65, 1, 2, 3, 4, 5], 90000, true),
            [
                vec![0x7c, 0x85, 1, 2],
                vec![0x7c, 5, 3, 4],
                vec![0x7c, 0x45, 5]
            ]
        );
    }

    #[test]
    fn small_nal_passthrough() {
        let mut enc = H264Encoder::new(1, 96, 1500);
        let nal = vec![0x65u8, 1, 2, 3];
        let pkts = enc.encode(&nal, 0, true);
        assert_eq!(pkts.len(), 1);
        assert_eq!(pkts[0], nal);
    }

    #[test]
    fn large_nal_fu_a_roundtrip() {
        let mut enc = H264Encoder::new(1, 96, 100); // 小 MTU 强制分片
        let nal: Vec<u8> = (0..200).map(|i| i as u8).collect();
        let pkts = enc.encode(&nal, 0, true);
        assert!(pkts.len() > 1);
        let mut dec = H264Decoder::new();
        let mut nals: Vec<Vec<u8>> = vec![];
        for pkt in &pkts {
            nals.extend(dec.decode(pkt));
        }
        assert_eq!(nals.len(), 1);
        let assembled = &nals[0][4..]; // 去掉 start code
        assert_eq!(assembled, &nal[..]);
    }

    #[test]
    fn stap_a_roundtrip() {
        let sps = vec![0x67u8, 0x42, 0x00, 0x1E];
        let pps = vec![0x68u8, 0xCE, 0x38, 0x80];
        let stap = H264Encoder::encode_stap_a(&[&sps, &pps]);
        let nals = H264Decoder::new().decode(&stap);
        assert_eq!(nals.len(), 2);
        assert_eq!(&nals[0][4..], &sps[..]);
        assert_eq!(&nals[1][4..], &pps[..]);
    }

    #[test]
    fn encode_decode_1024_roundtrip() {
        let mut enc = H264Encoder::new(1, 96, 500);
        let nal: Vec<u8> = (0u16..1024).map(|i| (i & 0xFF) as u8).collect();
        // NAL header byte must be valid (non-zero), set type to IDR (0x65)
        let mut nal_full = vec![0x65u8];
        nal_full.extend_from_slice(&nal[1..]);
        let pkts = enc.encode(&nal_full, 0, true);
        let mut dec = H264Decoder::new();
        let mut out = vec![];
        for pkt in &pkts {
            out.extend(dec.decode(pkt));
        }
        assert_eq!(out.len(), 1);
        assert_eq!(&out[0][4..], &nal_full[..]);
    }
}
