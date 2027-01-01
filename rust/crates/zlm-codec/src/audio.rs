//! MPEG-4 Generic AAC, Opus and G.711 RTP packetization. Input timestamps are ms.

use crate::frame::{packetize, payload_capacity, rtp_timestamp, PacketKey, MAX_RTP_PAYLOAD};
use crate::{CodecId, Frame, RtpPacket};

const MAX_AU_SIZE: usize = 0x1fff;

pub struct AacRtpEncoder {
    pub seq: u16,
    pub ssrc: u32,
    pub pt: u8,
    pub sample_rate: u32,
}

impl AacRtpEncoder {
    pub fn new(ssrc: u32, pt: u8) -> Self {
        Self {
            seq: 0,
            ssrc,
            pt,
            sample_rate: 48_000,
        }
    }

    pub fn au_header(total: usize) -> [u8; 4] {
        let [hi, lo] = ((total as u16) << 3).to_be_bytes();
        [0, 16, hi, lo]
    }

    fn au_payload(data: &[u8], total: usize) -> Vec<u8> {
        let mut out = Vec::with_capacity(4 + data.len());
        out.extend_from_slice(&Self::au_header(total));
        out.extend_from_slice(data);
        out
    }

    /// One complete AU without the RTP header.
    pub fn encode(&mut self, frame: &[u8]) -> Vec<u8> {
        if frame.is_empty() || frame.len() > MAX_AU_SIZE {
            return Vec::new();
        }
        self.seq = self.seq.wrapping_add(1);
        Self::au_payload(frame, frame.len())
    }

    /// All fragments repeat the full 13-bit AU size, not the fragment length.
    pub fn encode_packets(&mut self, frame: &[u8], pts_ms: u64, mtu: usize) -> Vec<RtpPacket> {
        if frame.len() > MAX_AU_SIZE || self.sample_rate == 0 {
            return Vec::new();
        }
        let chunks = frame
            .chunks(payload_capacity(mtu) - 4)
            .map(|chunk| Self::au_payload(chunk, frame.len()));
        packetize(
            &mut self.seq,
            self.ssrc,
            self.pt,
            rtp_timestamp(pts_ms, self.sample_rate),
            true,
            chunks,
        )
    }

    pub fn input_frame(&mut self, frame: &Frame, mtu: usize) -> Vec<RtpPacket> {
        if frame.codec != CodecId::Aac {
            return Vec::new();
        }
        self.encode_packets(frame.payload(), frame.dts, mtu)
    }
}

/// A single stream of fragments. Once a hole is observed, discard the entire
/// timestamp through its marker, even if later fragments arrive in sequence.
#[derive(Default)]
struct AudioFragments {
    last: Option<PacketKey>,
    data: Vec<u8>,
    dropped: bool,
    au_header: Option<u16>,
}

impl AudioFragments {
    fn push(
        &mut self,
        key: PacketKey,
        marker: bool,
        header: Option<u16>,
        data: &[u8],
    ) -> Option<Vec<u8>> {
        if let Some(last) = self.last {
            if key.timestamp != last.timestamp || key.ssrc != last.ssrc || key.pt != last.pt {
                self.data.clear();
                self.dropped = false;
            } else if !key.continues(last) || self.au_header != header {
                self.dropped = true;
            }
        }
        self.au_header = header;
        self.last = Some(key);
        let limit = header.map_or(2048, |h| usize::from(h >> 3));
        if data.is_empty() || self.data.len() + data.len() > limit {
            self.dropped = true;
        }
        if !self.dropped {
            self.data.extend_from_slice(data);
        }
        if !marker {
            return None;
        }
        self.last = None;
        let valid = !self.dropped && (header.is_none() || self.data.len() == limit);
        self.dropped = false;
        if valid {
            Some(std::mem::take(&mut self.data))
        } else {
            self.data.clear();
            None
        }
    }
}

pub struct AacRtpDecoder {
    pub sample_rate: u32,
    fragments: AudioFragments,
    last_dts: Option<u64>,
}

impl Default for AacRtpDecoder {
    fn default() -> Self {
        Self {
            sample_rate: 48_000,
            fragments: AudioFragments::default(),
            last_dts: None,
        }
    }
}

impl AacRtpDecoder {
    pub fn new() -> Self {
        Self::default()
    }

    /// The streaming decoder tolerates leftover header bits and incomplete AUs.
    /// It advances the previous packet DTS only after all callbacks return.
    pub fn au_section(bits: [u8; 2], previous: u64, stamp: u64) -> (usize, u64, u64) {
        let count = usize::from(u16::from_be_bytes(bits) >> 4);
        let base = if previous == 0 { stamp } else { previous };
        let step = (stamp.wrapping_sub(base) as i64)
            .checked_div(count as i64)
            .unwrap_or(0);
        (
            count,
            base,
            if (0..=100).contains(&step) {
                step as u64
            } else {
                0
            },
        )
    }

    pub fn au_size(header: [u8; 2]) -> usize {
        usize::from(u16::from_be_bytes(header) >> 3)
    }

    fn sections(payload: &[u8]) -> Option<(&[u8], &[u8])> {
        let [hi, lo, rest @ ..] = payload else {
            return None;
        };
        let bits = usize::from(u16::from_be_bytes([*hi, *lo]));
        if bits == 0 || bits % 16 != 0 || bits / 8 >= rest.len() || payload.len() > MAX_RTP_PAYLOAD
        {
            return None;
        }
        Some(rest.split_at(bits / 8))
    }

    fn complete_aus(headers: &[u8], mut data: &[u8]) -> Vec<Vec<u8>> {
        let mut frames = Vec::with_capacity(headers.len() / 2);
        for &header in headers.as_chunks::<2>().0 {
            let size = Self::au_size(header);
            if size == 0 || size > data.len() {
                return Vec::new();
            }
            frames.push(data[..size].to_vec());
            data = &data[size..];
        }
        if !data.is_empty() {
            return Vec::new();
        }
        frames
    }

    /// Stateless API for complete AUs, not fragmented packets.
    pub fn decode(&self, payload: &[u8]) -> Vec<Vec<u8>> {
        let Some((headers, data)) = Self::sections(payload) else {
            return Vec::new();
        };
        Self::complete_aus(headers, data)
    }

    pub fn decode_packet<P: AsRef<[u8]>>(
        &mut self,
        packet: &RtpPacket<P>,
        mut emit: impl FnMut(Frame),
    ) {
        let Some((headers, data)) = Self::sections(packet.payload.as_ref()) else {
            self.fragments = AudioFragments::default();
            return;
        };
        if self.sample_rate == 0 {
            return;
        }
        let stamp = u64::from(packet.timestamp) * 1000 / u64::from(self.sample_rate);
        if headers.len() == 2 {
            let header = u16::from_be_bytes([headers[0], headers[1]]);
            let complete = Self::au_size([headers[0], headers[1]]) == data.len();
            if let Some(au) =
                self.fragments
                    .push(packet.key(), packet.marker || complete, Some(header), data)
            {
                self.last_dts = Some(stamp);
                emit(Frame::new(CodecId::Aac, au, stamp));
            }
            return;
        }
        self.fragments = AudioFragments::default();
        let frames = Self::complete_aus(headers, data);
        if frames.is_empty() {
            return;
        }
        let last = self.last_dts.replace(stamp).unwrap_or(stamp);
        let step = stamp.saturating_sub(last) / frames.len() as u64;
        let step = if step > 100 { 0 } else { step };
        for (i, au) in frames.into_iter().enumerate() {
            emit(Frame::new(CodecId::Aac, au, last + i as u64 * step));
        }
    }
}

pub struct OpusRtpEncoder {
    pub seq: u16,
    pub ssrc: u32,
    pub pt: u8,
}

impl OpusRtpEncoder {
    pub fn new(ssrc: u32, pt: u8) -> Self {
        Self { seq: 0, ssrc, pt }
    }

    pub fn encode(&mut self, frame: &[u8]) -> Vec<u8> {
        if frame.is_empty() || frame.len() > MAX_RTP_PAYLOAD {
            return Vec::new();
        }
        self.seq = self.seq.wrapping_add(1);
        frame.to_vec()
    }

    /// ZLMediaKit CommonRtpEncoder splits at the MTU and marks the last packet.
    pub fn encode_packets(&mut self, frame: &[u8], pts_ms: u64, mtu: usize) -> Vec<RtpPacket> {
        let payloads = frame.chunks(payload_capacity(mtu)).map(<[u8]>::to_vec);
        packetize(
            &mut self.seq,
            self.ssrc,
            self.pt,
            rtp_timestamp(pts_ms, 48_000),
            true,
            payloads,
        )
    }
}

#[derive(Default)]
pub struct OpusRtpDecoder {
    fragments: AudioFragments,
}

impl OpusRtpDecoder {
    pub fn new() -> Self {
        Self::default()
    }
    pub fn decode(&self, payload: &[u8]) -> Vec<u8> {
        payload.to_vec()
    }
    pub fn decode_packet<P: AsRef<[u8]>>(
        &mut self,
        packet: &RtpPacket<P>,
        mut emit: impl FnMut(Frame),
    ) {
        if let Some(data) =
            self.fragments
                .push(packet.key(), packet.marker, None, packet.payload.as_ref())
        {
            emit(Frame::new(
                CodecId::Opus,
                data,
                u64::from(packet.timestamp) / 48,
            ));
        }
    }
}

pub struct G711Codec {
    pub alaw: bool,
}

impl G711Codec {
    pub fn new(alaw: bool) -> Self {
        Self { alaw }
    }
    pub fn payload_type(&self) -> u8 {
        if self.alaw {
            8
        } else {
            0
        }
    }
    pub fn encode_rtp(&self, pcm: &[u8]) -> Vec<u8> {
        pcm.to_vec()
    }
    pub fn decode_rtp(payload: &[u8]) -> Vec<u8> {
        payload.to_vec()
    }
    pub fn decode_packet<P: AsRef<[u8]>>(
        &self,
        packet: &RtpPacket<P>,
        mut emit: impl FnMut(Frame),
    ) {
        let data = packet.payload.as_ref();
        if packet.pt != self.payload_type() || data.is_empty() || data.len() > MAX_RTP_PAYLOAD {
            return;
        }
        let codec = if self.alaw {
            CodecId::G711A
        } else {
            CodecId::G711U
        };
        emit(Frame::new(
            codec,
            data.to_vec(),
            u64::from(packet.timestamp) / 8,
        ));
    }
}

pub type G711RtpDecoder = G711Codec;

/// Static PCMA/PCMU: 8 kHz, one encoded byte per mono sample.
pub struct G711RtpEncoder {
    pub ssrc: u32,
    pub seq: u16,
    codec: G711Codec,
    duration_ms: u64,
    pending: Vec<u8>,
}

impl G711RtpEncoder {
    /// Static RTP keeps the initially negotiated byte count even when the
    /// duration is changed in flight. Timestamps use unsigned C++ arithmetic.
    pub fn packet_layout(
        packet_bytes: u32,
        duration: u32,
        channels: i32,
        bits: i32,
        rate: i32,
        pending: usize,
        pts: u64,
    ) -> (u32, u64) {
        if packet_bytes == 0 {
            let bytes = duration
                .wrapping_mul(channels as u32)
                .wrapping_mul((bits / 8) as u32)
                .wrapping_mul(rate as u32)
                / 1000
                / 2;
            return (bytes, pts);
        }
        let back = pending.wrapping_mul(duration as usize) / packet_bytes as usize;
        (packet_bytes, pts.wrapping_sub(back as u64))
    }

    pub fn new(ssrc: u32, alaw: bool) -> Self {
        Self {
            ssrc,
            seq: 0,
            codec: G711Codec::new(alaw),
            duration_ms: 20,
            pending: Vec::new(),
        }
    }

    pub fn set_packet_duration(&mut self, ms: u64) -> bool {
        if !(20..=180).contains(&ms) {
            return false;
        }
        self.duration_ms = ms.div_ceil(20) * 20;
        true
    }

    pub fn encode_packets(&mut self, pcm: &[u8], pts_ms: u64, mtu: usize) -> Vec<RtpPacket> {
        let duration = self.duration_ms.min((payload_capacity(mtu) / 8) as u64);
        let bytes = duration as usize * 8;
        let start = pts_ms.saturating_sub(self.pending.len() as u64 / 8);
        let mut stamp = start.div_ceil(duration).saturating_mul(duration);
        self.pending.extend_from_slice(pcm);
        let mut chunks = self.pending.chunks_exact(bytes);
        let mut out = Vec::with_capacity(chunks.len());
        for chunk in &mut chunks {
            out.push(RtpPacket {
                ssrc: self.ssrc,
                pt: self.codec.payload_type(),
                seq: self.seq,
                timestamp: rtp_timestamp(stamp, 8000),
                marker: false,
                payload: chunk.to_vec(),
            });
            self.seq = self.seq.wrapping_add(1);
            stamp = stamp.wrapping_add(duration);
        }
        self.pending = chunks.remainder().to_vec();
        out
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn cpp_aac_fragment_vectors() {
        for (size, high, low) in [
            (1, 0, 8),
            (12, 0, 96),
            (13, 0, 104),
            (31, 0, 0xf8),
            (32, 1, 0),
            (1500, 0x2e, 0xe0),
            (8191, 0xff, 0xf8),
        ] {
            let mut enc = AacRtpEncoder::new(0x12345678, 97);
            enc.seq = u16::MAX;
            let frame = (0..size).map(|i| i as u8).collect::<Vec<_>>();
            let packets = enc.encode_packets(&frame, 1000, 28);
            let mut decoder = AacRtpDecoder::new();
            let mut frames = Vec::new();
            assert_eq!(packets.len(), frame.len().div_ceil(12));
            for (i, (packet, data)) in packets.iter().zip(frame.chunks(12)).enumerate() {
                let mut bytes = vec![0x80, if i + 1 == packets.len() { 0xe1 } else { 0x61 }];
                bytes.extend_from_slice(&u16::MAX.wrapping_add(i as u16).to_be_bytes());
                bytes.extend_from_slice(&[
                    0, 0, 0xbb, 0x80, 0x12, 0x34, 0x56, 0x78, 0, 16, high, low,
                ]);
                bytes.extend_from_slice(data);
                assert_eq!(packet.to_bytes(), bytes);
                decoder.decode_packet(packet, |frame| frames.push(frame));
            }
            assert_eq!(frames, [Frame::new(CodecId::Aac, frame, 1000)]);
        }
    }

    #[test]
    fn aac_multiple_aus_adts_and_truncation() {
        let mut decoder = AacRtpDecoder::new();
        let mut frames = Vec::new();
        for invalid in [
            &[0, 0, 1][..],
            &[0, 15, 0, 8, 1],
            &[0, 17, 0, 8, 1],
            &[0, 32, 0, 8, 0, 16, 1, 2],
            &[0, 16, 0, 0, 1],
            &[0, 16, 0, 8, 1, 2],
        ] {
            assert!(decoder.decode(invalid).is_empty());
        }
        let mut enc = AacRtpEncoder::new(1, 97);
        let mut source = Frame::new(
            CodecId::Aac,
            vec![0xff, 0xf1, 0, 0, 0, 0, 0, 0xab, 0xcd],
            1100,
        );
        source.dts = 1000;
        let packets = enc.input_frame(&source, 600);
        assert_eq!(packets[0].payload, [0, 16, 0, 16, 0xab, 0xcd]);
        decoder.decode_packet(&packets[0], |f| frames.push(f));
        let packet = RtpPacket::new(
            1,
            97,
            1,
            49920,
            true,
            &[0, 32, 0, 8, 0, 16, 0xaa, 0xbb, 0xcc],
        )
        .unwrap();
        decoder.decode_packet(&packet, |f| frames.push(f));
        assert_eq!(
            frames,
            [
                Frame::new(CodecId::Aac, vec![0xab, 0xcd], 1000),
                Frame::new(CodecId::Aac, vec![0xaa], 1000),
                Frame::new(CodecId::Aac, vec![0xbb, 0xcc], 1020)
            ]
        );
    }

    #[test]
    fn aac_bad_fragment_chain_never_crosses_access_units() {
        for broken in 0..6 {
            let mut enc = AacRtpEncoder::new(1, 97);
            let mut packets = enc.encode_packets(&[0x7a; 30], 1000, 28);
            match broken {
                0 => packets[1].seq += 1,
                1 => packets[1].timestamp += 1,
                2 => packets[1].ssrc += 1,
                3 => packets[1].pt += 1,
                4 => packets[1].payload[3] += 8,
                _ => packets[1].marker = true,
            }
            let mut dec = AacRtpDecoder::new();
            let mut frames = Vec::new();
            for packet in packets.iter().chain(&enc.encode_packets(&[1, 2], 1100, 28)) {
                dec.decode_packet(packet, |f| frames.push(f));
            }
            assert_eq!(frames, [Frame::new(CodecId::Aac, vec![1, 2], 1100)]);
        }
    }

    #[test]
    fn cpp_common_opus_vectors() {
        for size in [1, 16, 17, 32, 33, 192, 1500] {
            let mut enc = OpusRtpEncoder::new(0x12345678, 111);
            let mut dec = OpusRtpDecoder::new();
            let mut out = Vec::new();
            let frame = (0..size).map(|i| i as u8).collect::<Vec<_>>();
            let packets = enc.encode_packets(&frame, 20, 28);
            assert_eq!(packets.len(), frame.len().div_ceil(16));
            for (i, (p, chunk)) in packets.iter().zip(frame.chunks(16)).enumerate() {
                let mut expected = vec![
                    0x80,
                    if i + 1 == packets.len() { 0xef } else { 0x6f },
                    0,
                    i as u8,
                    0,
                    0,
                    3,
                    0xc0,
                    0x12,
                    0x34,
                    0x56,
                    0x78,
                ];
                expected.extend_from_slice(chunk);
                assert_eq!(p.to_bytes(), expected);
                dec.decode_packet(p, |f| out.push(f));
            }
            assert_eq!(out, [Frame::new(CodecId::Opus, frame, 20)]);
        }
        let mut enc = OpusRtpEncoder::new(1, 111);
        let mut dec = OpusRtpDecoder::new();
        let packets = enc.encode_packets(&[0xff; 48], 7, 28);
        let mut out = Vec::new();
        for p in [&packets[0], &packets[2]] {
            dec.decode_packet(p, |f| out.push(f));
        }
        assert!(out.is_empty());
    }

    #[test]
    fn cpp_g711_buffering_duration_and_marker() {
        for (ms, duration) in [
            (20, 20),
            (21, 40),
            (49, 60),
            (80, 80),
            (179, 180),
            (180, 180),
        ] {
            for (alaw, pt, codec) in [(true, 8, CodecId::G711A), (false, 0, CodecId::G711U)] {
                let mut enc = G711RtpEncoder::new(0x12345678, alaw);
                assert!(enc.set_packet_duration(ms));
                assert!(!enc.set_packet_duration(19));
                assert!(!enc.set_packet_duration(181));
                let samples = (0..duration * 16).map(|i| i as u8).collect::<Vec<_>>();
                assert!(enc.encode_packets(&samples[..80], 1, 1500).is_empty());
                let packets = enc.encode_packets(&samples[80..], 11, 1500);
                assert_eq!(packets.len(), 2);
                let mut out = Vec::new();
                for (i, packet) in packets.iter().enumerate() {
                    let mut expected = vec![0x80, pt, 0, i as u8];
                    expected.extend_from_slice(&((i as u32 + 1) * duration * 8).to_be_bytes());
                    expected.extend_from_slice(&[0x12, 0x34, 0x56, 0x78]);
                    let size = duration as usize * 8;
                    let data = &samples[i * size..(i + 1) * size];
                    expected.extend_from_slice(data);
                    assert_eq!(packet.to_bytes(), expected);
                    G711RtpDecoder::new(alaw).decode_packet(packet, |f| out.push(f));
                    assert_eq!(
                        out[i],
                        Frame::new(codec, data.to_vec(), u64::from(duration) * (i as u64 + 1))
                    );
                }
            }
        }
    }

    #[test]
    fn cpp_aac_au_size_must_fit_thirteen_bits() {
        let mut enc = AacRtpEncoder::new(1, 96);
        assert!(enc.encode(&[0xaa; 8192]).is_empty());
        assert_eq!(enc.seq, 0);
        assert_eq!(&enc.encode(&[0xaa; 8191])[..4], &[0, 16, 0xff, 0xf8]);
    }

    // AAC

    #[test]
    fn aac_single_frame_roundtrip() {
        let frame: Vec<u8> = (0u8..32).collect();
        let mut enc = AacRtpEncoder::new(0xDEAD_BEEF, 96);
        let payload = enc.encode(&frame);

        // AU-Header-Section: 2 B length field + 2 B header = 4 B prefix.
        assert_eq!(payload.len(), 4 + frame.len());
        let hlen = u16::from_be_bytes([payload[0], payload[1]]);
        assert_eq!(hlen, 16);

        let dec = AacRtpDecoder::new();
        let frames = dec.decode(&payload);
        assert_eq!(frames.len(), 1);
        assert_eq!(frames[0], frame);
    }

    #[test]
    fn aac_seq_increments() {
        let mut enc = AacRtpEncoder::new(1, 96);
        enc.encode(&[0xAA; 10]);
        enc.encode(&[0xBB; 10]);
        assert_eq!(enc.seq, 2);
    }

    #[test]
    fn aac_decode_truncated_returns_empty() {
        let dec = AacRtpDecoder::new();
        assert!(dec.decode(&[]).is_empty());
        assert!(dec.decode(&[0x00]).is_empty());
    }

    // Opus

    #[test]
    fn opus_roundtrip() {
        let frame: Vec<u8> = (0u8..60).collect();
        let mut enc = OpusRtpEncoder::new(0x1234_5678, 111);
        let payload = enc.encode(&frame);
        let dec = OpusRtpDecoder::new();
        assert_eq!(dec.decode(&payload), frame);
    }

    #[test]
    fn opus_seq_increments() {
        let mut enc = OpusRtpEncoder::new(0, 111);
        enc.encode(&[1, 2, 3]);
        enc.encode(&[4, 5, 6]);
        assert_eq!(enc.seq, 2);
    }

    // G.711

    #[test]
    fn g711_pcma_roundtrip() {
        let codec = G711Codec::new(true);
        assert_eq!(codec.payload_type(), 8);
        let pcm: Vec<u8> = (0u8..80).collect();
        let payload = codec.encode_rtp(&pcm);
        assert_eq!(G711Codec::decode_rtp(&payload), pcm);
    }

    #[test]
    fn g711_pcmu_roundtrip() {
        let codec = G711Codec::new(false);
        assert_eq!(codec.payload_type(), 0);
        let pcm: Vec<u8> = (128u8..=255).collect();
        let payload = codec.encode_rtp(&pcm);
        assert_eq!(G711Codec::decode_rtp(&payload), pcm);
    }
}
