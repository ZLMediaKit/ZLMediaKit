//! RTP packetization only. The packet APIs take millisecond PTS values; legacy
//! byte-oriented APIs keep their original timestamp and prefix conventions.
#![forbid(unsafe_code)]

pub mod audio;
pub mod frame;
pub mod h264;
pub mod h265;
pub mod legacy;
pub mod track;
pub mod video_misc;

pub use frame::{CodecId, Frame, RtpPacket, TrackType};
pub use h26x::{aggregate_unit, FuHeader, NaluMode, NaluPart};
pub use track::{CodecInfo, Track, TrackParams};

mod h26x {
    use super::{CodecId, Frame, RtpPacket, Track};
    use crate::frame::{PacketKey, ANNEX_B, MAX_REASSEMBLY_SIZE, MAX_RTP_PAYLOAD};
    use zlm_rtp::stamp::DtsGenerator;

    // H264RtpEncoder and H265RtpEncoder keep the previous NAL until the next
    // timestamp is known. Config NALs are replayed at the key picture's PTS.
    #[derive(Debug)]
    pub(crate) struct VideoQueue {
        track: Track,
        pending: Option<Frame>,
    }

    impl VideoQueue {
        pub fn new(codec: CodecId) -> Self {
            Self {
                track: Track::new(codec),
                pending: None,
            }
        }

        pub fn send(
            &mut self,
            next: Option<Frame>,
            mut pack: impl FnMut(&[u8], u64, bool) -> Vec<RtpPacket>,
        ) -> Vec<RtpPacket> {
            let next = if let Some(frame) = next {
                if frame.codec != self.track.codec
                    || frame.payload().is_empty()
                    || (frame.codec == CodecId::H265 && frame.payload().len() < 2)
                {
                    return Vec::new();
                }
                if frame.config_frame() {
                    self.track.update_config(frame);
                    return Vec::new();
                }
                Some(frame)
            } else {
                None
            };
            let Some(frame) = std::mem::replace(&mut self.pending, next) else {
                return Vec::new();
            };
            let marker = self.pending.as_ref().is_none_or(|f| f.pts != frame.pts);
            let mut out = Vec::new();
            if frame.key_frame() && self.track.ready() {
                for config in self.track.config_frames() {
                    out.extend(pack(config.payload(), frame.pts, false));
                }
            }
            out.extend(pack(frame.payload(), frame.pts, marker));
            out
        }
    }

    pub(crate) fn aggregate(header: &[u8], nals: &[&[u8]]) -> Vec<u8> {
        if nals.is_empty() {
            return Vec::new();
        }
        let mut out = header.to_vec();
        for nal in nals {
            if nal.len() < header.len() || nal.len() > MAX_RTP_PAYLOAD.saturating_sub(out.len() + 2)
            {
                return Vec::new();
            }
            out.extend_from_slice(&(nal.len() as u16).to_be_bytes());
            out.extend_from_slice(nal);
        }
        out
    }

    #[derive(Clone, Copy, PartialEq, Eq)]
    pub enum NaluMode {
        H264,
        StapA,
        H265,
    }

    /// One payload: the first header_len bytes of header, followed by a range of the raw NAL.
    pub struct NaluPart {
        pub header: [u8; 3],
        pub header_len: usize,
        pub offset: usize,
        pub len: usize,
    }

    impl NaluMode {
        /// Start at cursor zero and advance by setting cursor to offset + len.
        /// cap excludes the RTP header, just like RtpInfo::getMaxSize().
        pub fn packet(self, nal: &[u8], cap: usize, cursor: usize) -> Option<NaluPart> {
            let hevc = self == Self::H265;
            let header_len = if hevc { 3 } else { 2 };
            if cursor >= nal.len() || cap <= header_len || cap > MAX_RTP_PAYLOAD {
                return None;
            }
            // H.264 switches to FU at equality; HEVC allows a full-sized single NAL.
            if nal.len() < cap || (hevc && nal.len() == cap) {
                if cursor != 0 {
                    return None;
                }
                // The C++ small-frame path also uses STAP-A for cap-1 and cap-2.
                let stap = self == Self::StapA;
                let [hi, lo] = (nal.len() as u16).to_be_bytes();
                return Some(NaluPart {
                    header: [(nal[0] & 0xe0) | 24, hi, lo],
                    header_len: if stap { 3 } else { 0 },
                    offset: 0,
                    len: nal.len(),
                });
            }
            let offset = if cursor == 0 { header_len - 1 } else { cursor };
            let len = (nal.len() - offset).min(cap - header_len);
            let flags = if cursor == 0 {
                0x80
            } else if offset + len == nal.len() {
                0x40
            } else {
                0
            };
            let header = if hevc {
                [
                    (nal[0] & 0x81) | (49 << 1),
                    nal[1],
                    flags | ((nal[0] >> 1) & 0x3f),
                ]
            } else {
                [(nal[0] & 0xe0) | 28, flags | (nal[0] & 0x1f), 0]
            };
            Some(NaluPart {
                header,
                header_len,
                offset,
                len,
            })
        }

        pub(crate) fn payloads(self, nal: &[u8], cap: usize) -> Vec<Vec<u8>> {
            let mut cursor = 0;
            std::iter::from_fn(|| {
                let part = self.packet(nal, cap, cursor)?;
                cursor = part.offset + part.len;
                Some([&part.header[..part.header_len], &nal[part.offset..cursor]].concat())
            })
            .collect()
        }
    }

    /// Read one STAP-A/AP length and body. The caller decides which NAL types to accept.
    pub fn aggregate_unit(rest: &[u8]) -> Option<&[u8]> {
        let [hi, lo, body @ ..] = rest else {
            return None;
        };
        let len = usize::from(u16::from_be_bytes([*hi, *lo]));
        body.get(..len)
    }

    pub struct FuHeader {
        pub nal: [u8; 2],
        pub start: bool,
        pub end: bool,
    }

    /// H.264 and H.265 share sequence tracking, AU loss recovery and DTS ordering.
    #[derive(Debug, Default)]
    pub struct Decoder<const HEVC: bool> {
        pub buf: Vec<u8>,
        pub fu_started: bool,
        last: Option<PacketKey>,
        dropped: bool,
        dts: DtsGenerator,
    }

    impl<const HEVC: bool> Decoder<HEVC> {
        const HEADER: usize = if HEVC { 2 } else { 1 };
        const AGG: u8 = if HEVC { 48 } else { 24 };
        const FU: u8 = if HEVC { 49 } else { 28 };

        pub fn new() -> Self {
            Self::default()
        }

        fn reset_fu(&mut self) {
            self.fu_started = false;
            self.buf.clear();
        }

        fn invalid(&mut self) -> Vec<Vec<u8>> {
            self.reset_fu();
            self.dropped = true;
            Vec::new()
        }

        fn nal_type(header: u8) -> u8 {
            if HEVC {
                (header >> 1) & 0x3f
            } else {
                header & 0x1f
            }
        }

        /// Recover the original NAL header without imposing a stream's loss policy.
        pub fn fu_header(payload: &[u8]) -> Option<FuHeader> {
            let flags = *payload.get(Self::HEADER)?;
            let nal = if HEVC {
                [(payload[0] & 0x81) | ((flags & 0x3f) << 1), payload[1]]
            } else {
                [(payload[0] & 0xe0) | (flags & 0x1f), 0]
            };
            Some(FuHeader {
                nal,
                start: flags & 0x80 != 0,
                end: flags & 0x40 != 0,
            })
        }

        fn unpack(&mut self, payload: &[u8], prefix: &[u8]) -> Vec<Vec<u8>> {
            if payload.len() < Self::HEADER || payload.len() > MAX_RTP_PAYLOAD {
                return self.invalid();
            }
            let ty = Self::nal_type(payload[0]);
            if ty == Self::FU {
                return self.merge(payload, prefix);
            }
            if self.fu_started {
                self.dropped = true;
                self.reset_fu();
            }
            if ty < Self::AGG {
                return vec![[prefix, payload].concat()];
            }
            if ty != Self::AGG {
                return self.invalid();
            }
            let mut rest = &payload[Self::HEADER..];
            let mut out = Vec::new();
            while !rest.is_empty() {
                let Some(unit) = aggregate_unit(rest) else {
                    return self.invalid();
                };
                if unit.len() < Self::HEADER || Self::nal_type(unit[0]) >= Self::AGG {
                    return self.invalid();
                }
                out.push([prefix, unit].concat());
                rest = &rest[2 + unit.len()..];
            }
            out
        }

        fn merge(&mut self, payload: &[u8], prefix: &[u8]) -> Vec<Vec<u8>> {
            let Some(fu) = Self::fu_header(payload) else {
                return self.invalid();
            };
            let flags = payload[Self::HEADER];
            let ty = Self::nal_type(fu.nal[0]);
            if payload.len() == Self::HEADER + 1
                || (fu.start && fu.end)
                || ty >= Self::AGG
                || (!HEVC && flags & 0x20 != 0)
            {
                return self.invalid();
            }
            if fu.start {
                self.dropped |= self.fu_started;
                self.buf.clear();
                self.buf.extend_from_slice(prefix);
                self.buf.extend_from_slice(&fu.nal[..Self::HEADER]);
                self.fu_started = true;
            } else if !self.fu_started
                || self.buf.get(prefix.len()).map(|&b| Self::nal_type(b)) != Some(ty)
            {
                return self.invalid();
            }
            let data = &payload[Self::HEADER + 1..];
            if self.buf.len() + data.len() + ANNEX_B.len() - prefix.len() > MAX_REASSEMBLY_SIZE {
                return self.invalid();
            }
            self.buf.extend_from_slice(data);
            if !fu.end {
                return Vec::new();
            }
            self.fu_started = false;
            vec![std::mem::take(&mut self.buf)]
        }

        /// Legacy ordered payloads: H.264 returns Annex B, H.265 raw NALs.
        pub fn decode(&mut self, payload: &[u8]) -> Vec<Vec<u8>> {
            if self.last.take().is_some() {
                self.reset_fu();
            }
            self.unpack(payload, if HEVC { &[] } else { ANNEX_B })
        }

        /// Reassemble one RTP packet. The callback receives complete Annex B NALs.
        pub fn decode_packet<P: AsRef<[u8]>>(
            &mut self,
            packet: &RtpPacket<P>,
            mut emit: impl FnMut(Frame),
        ) {
            let key = packet.key();
            if let Some(last) = self.last.replace(key) {
                if key.ssrc != last.ssrc || key.pt != last.pt {
                    self.reset_fu();
                    self.dropped = false;
                    self.dts = DtsGenerator::default();
                } else if !key.follows(last) || (self.fu_started && key.timestamp != last.timestamp)
                {
                    self.reset_fu();
                    self.dropped = true;
                }
            } else {
                self.reset_fu();
                self.dropped = false;
            }
            let codec = if HEVC { CodecId::H265 } else { CodecId::H264 };
            let pts = u64::from(packet.timestamp) / 90;
            for data in self.unpack(packet.payload.as_ref(), ANNEX_B) {
                let mut frame = Frame::new(codec, data, pts);
                frame.dts = if frame.drop_able() {
                    self.dts.peek_dts(pts)
                } else {
                    self.dts.get_dts(pts).0
                };
                if frame.key_frame() {
                    self.dropped = false;
                }
                if !self.dropped || frame.config_frame() {
                    emit(frame);
                }
            }
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::h264::H264Encoder;
    use crate::h265::H265Encoder;
    use crate::h26x::Decoder;

    #[test]
    fn nalu_wire_limits_and_headers() {
        for len in [13, 14, 15] {
            let nal = vec![0x65; len];
            let part = NaluMode::StapA.packet(&nal, 16, 0).unwrap();
            assert_eq!(part.header, [0x78, 0, len as u8]);
            assert_eq!((part.header_len, part.offset, part.len), (3, 0, len));
        }
        let avc = [0x65; 16];
        let first = NaluMode::StapA.packet(&avc, 16, 0).unwrap();
        assert_eq!(
            (&first.header[..2], first.offset, first.len),
            (&[0x7c, 0x85][..], 1, 14)
        );
        let end = NaluMode::StapA.packet(&avc, 16, 15).unwrap();
        assert_eq!((&end.header[..2], end.len), (&[0x7c, 0x45][..], 1));
        assert!(NaluMode::H264.packet(&avc, 16, 16).is_none());
        assert!(NaluMode::H265.packet(&avc, 3, 0).is_none());
        assert_eq!(NaluMode::H265.packet(&avc, 16, 0).unwrap().header_len, 0);
        let mut nal = [0xa7; 17];
        nal[1] = 9;
        let part = NaluMode::H265.packet(&nal, 16, 0).unwrap();
        assert_eq!(part.header, [0xe3, 9, 0x93]);
        assert_eq!((part.offset, part.len), (2, 13));
    }

    #[test]
    fn repeated_pts_after_zero_dts_uses_the_cpp_fallback() {
        let mut decoder = Decoder::<false>::new();
        let mut decoded = Vec::new();
        for (seq, pts) in [1, 0, 2, 1, 3, 3].into_iter().enumerate() {
            let packet =
                RtpPacket::new(1, 96, seq as u16, pts * 90, true, [0x65, 0x88, 0x84]).unwrap();
            decoder.decode_packet(&packet, |frame| decoded.push(frame.dts));
        }
        assert_eq!(decoded.len(), 6);
        assert_eq!(decoded[5], 3);
    }

    fn discontinuity<const HEVC: bool>(start: &[u8], middle: &[u8], end: &[u8], expected: &[u8]) {
        for broken in 0..5 {
            let mut decoder = Decoder::<HEVC>::new();
            let mut frames = Vec::new();
            for (i, bytes) in [start, middle, middle, end, start, middle, end]
                .into_iter()
                .enumerate()
            {
                let stamp = if i < 4 { 90000 } else { 90180 };
                let mut packet = RtpPacket::new(
                    0x12345678,
                    96,
                    (i as u16).wrapping_sub(5),
                    stamp,
                    false,
                    bytes,
                )
                .unwrap();
                if i == 2 {
                    match broken {
                        0 => packet.timestamp += 90,
                        1 => packet.timestamp += 1,
                        2 => packet.seq += 1,
                        3 => packet.ssrc += 1,
                        _ => packet.pt += 1,
                    }
                }
                decoder.decode_packet(&packet, |frame| frames.push(frame));
            }
            assert_eq!(frames.len(), 1);
            assert_eq!(frames[0].data, expected);
            assert_eq!(frames[0].pts, 1002);
        }
    }

    #[test]
    fn cpp_timestamp_mismatch_recovery_and_sequence_wrap() {
        discontinuity::<false>(
            &[0x7c, 0x85, 0xaa],
            &[0x7c, 5, 0xbb],
            &[0x7c, 0x45, 0xcc],
            &[0, 0, 0, 1, 0x65, 0xaa, 0xbb, 0xcc],
        );
        discontinuity::<true>(
            &[0x62, 1, 0x93, 0xaa],
            &[0x62, 1, 0x13, 0xbb],
            &[0x62, 1, 0x53, 0xcc],
            &[0, 0, 0, 1, 0x26, 1, 0xaa, 0xbb, 0xcc],
        );
    }

    #[test]
    fn video_mtu_roundtrips() {
        for mtu in [0, 8, 28, 39, 100, 1200, 1400, 1500, 65535, usize::MAX] {
            let cap = frame::payload_capacity(mtu);
            for size in [2, cap - 1, cap, cap + 1, 1500, 3000, 65536] {
                let mut avc = vec![0x65, 0x88];
                let mut hevc = vec![0x26, 1, 0xaf];
                avc.extend((2..size).map(|i| i as u8));
                hevc.extend((3..size).map(|i| i as u8));
                for (nal, packets) in [
                    (
                        &avc,
                        H264Encoder::new(1, 96, mtu).encode_packets(&avc, 1234, true),
                    ),
                    (
                        &hevc,
                        H265Encoder::new(1, 96, mtu).encode_packets(&hevc, 1234, true),
                    ),
                ] {
                    let mut decoded = Vec::new();
                    let mut avc_dec = Decoder::<false>::new();
                    let mut hevc_dec = Decoder::<true>::new();
                    // C++ fragments H.264 at equality but accepts a full H.265 NAL.
                    let count = if nal[0] == 0x65 && nal.len() >= cap {
                        (nal.len() - 1).div_ceil(cap - 2)
                    } else if nal.len() > cap {
                        (nal.len() - 2).div_ceil(cap - 3)
                    } else {
                        1
                    };
                    assert_eq!(packets.len(), count, "mtu={mtu}, size={size}");
                    for (i, p) in packets.iter().enumerate() {
                        assert_eq!(p.seq, i as u16);
                        assert_eq!(p.timestamp, 111060);
                        assert_eq!(p.marker, i + 1 == packets.len());
                        assert!(p.payload.len() <= cap);
                        if nal[0] == 0x65 {
                            avc_dec.decode_packet(p, |f| decoded.push(f));
                        } else {
                            hevc_dec.decode_packet(p, |f| decoded.push(f));
                        }
                    }
                    assert_eq!(decoded.len(), 1);
                    assert_eq!(decoded[0].payload(), nal);
                    assert_eq!(decoded[0].pts, 1234);
                }
            }
        }
    }

    // tests/test_rtp_sei_dts.cpp: 10 fps for one minute, with 0..3 B frames.
    fn sei_dts<const HEVC: bool>(sei: &[u8], key: &[u8], slice: &[u8]) {
        for b_frames in 0..=3 {
            let mut reference = Vec::new();
            for mode in 0..4 {
                let mut decoder = Decoder::<HEVC>::new();
                let mut frames = Vec::new();
                let mut seq = 0;
                let mut input = |nal: &[u8], pts: u64, marker| {
                    let p = RtpPacket::new(0x12345678, 96, seq, (pts * 90) as u32, marker, nal)
                        .unwrap();
                    decoder.decode_packet(&p, |frame| {
                        frames.push((frame.drop_able(), frame.dts, frame.pts))
                    });
                    seq += 1;
                };
                for i in 0..600 {
                    let index = if i % (b_frames + 1) == 0 {
                        i + b_frames
                    } else {
                        i - 1
                    };
                    let pts = 10000 + index * 100;
                    if mode == 1 {
                        input(sei, pts, false);
                    }
                    if mode == 3 {
                        let offset = 7 + i % 5 * 90;
                        input(
                            sei,
                            if i % 2 == 1 {
                                pts + offset
                            } else {
                                pts - offset
                            },
                            false,
                        );
                    }
                    input(if i == 0 { key } else { slice }, pts, mode != 2);
                    if mode == 2 {
                        input(sei, pts, true);
                    }
                }
                if mode == 0 {
                    assert_eq!(frames.len(), 600);
                    if b_frames != 0 {
                        assert!(frames.iter().any(|f| f.1 < f.2));
                    }
                    reference = frames;
                    continue;
                }
                assert_eq!(frames.len(), 1200);
                for (i, pair) in frames.as_chunks::<2>().0.iter().enumerate() {
                    assert_ne!(pair[0].0, pair[1].0);
                    assert!(pair.iter().all(|f| f.1 <= f.2));
                    assert_eq!(pair[usize::from(mode != 2)], reference[i]);
                    if i >= 10 && mode != 3 {
                        assert_eq!(pair[0].1, pair[1].1);
                    }
                }
            }
        }
    }

    #[test]
    fn cpp_sei_does_not_change_picture_dts() {
        let data = [0xff; 100];
        sei_dts::<false>(
            &[6, 5, 1, 0, 0x80],
            &[&[0x65, 0x88, 0x84][..], &data].concat(),
            &[&[0x41, 0x9a, 2][..], &data].concat(),
        );
        sei_dts::<true>(
            &[0x4e, 1, 5, 1, 0, 0x80],
            &[&[0x26, 1, 0xaf, 9][..], &data].concat(),
            &[&[2, 1, 0xd0, 9][..], &data].concat(),
        );
    }
}
