//! RTP payloads for MPEG audio/video, L16 and baseline JPEG. Each encoder and
//! decoder belongs to one SSRC. MTU includes the 12-byte RTP header, not RTSP.

use std::collections::BTreeSet;
use std::mem;

const MAX_FRAME: usize = 16 * 1024 * 1024;

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct RtpPacket {
    pub seq: u16,
    /// Raw RTP clock ticks, used for fragment continuity even within one ms.
    pub timestamp: u32,
    pub stamp_ms: u64,
    pub marker: bool,
    pub key_pos: bool,
    /// Codec-specific header and data, without the common RTP header.
    pub payload: Vec<u8>,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Codec {
    Mp2a,
    Mp2v,
    Mp3,
    L16,
    /// RTP/JPEG sampling type, excluding the restart bit.
    Jpeg(u8),
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Frame {
    pub codec: Codec,
    pub data: Vec<u8>,
    pub pts: u64,
    pub dts: u64,
    pub key_frame: bool,
}

impl Frame {
    fn audio(codec: Codec, data: Vec<u8>, stamp: u64) -> Self {
        Self {
            codec,
            data,
            pts: stamp,
            dts: stamp,
            key_frame: false,
        }
    }
}

fn payload_budget(mtu: usize) -> usize {
    // RtpInfo clamps the entire RTP packet before removing the fixed header.
    mtu.clamp(28, u16::MAX as usize) - 12
}

struct Sender {
    seq: u16,
    rate: u32,
}

impl Default for Sender {
    fn default() -> Self {
        Self {
            seq: 0,
            rate: 90_000,
        }
    }
}

pub fn mpeg_audio_header(offset: usize) -> [u8; 4] {
    let [hi, lo] = (offset as u16).to_be_bytes();
    [0, 0, hi, lo]
}

pub fn mpeg_audio_payload(payload: &[u8]) -> Option<(u16, &[u8])> {
    let (header, data) = payload.split_at_checked(4)?;
    (!data.is_empty()).then(|| (u16::from_be_bytes([header[2], header[3]]), data))
}

impl Sender {
    fn packet(
        &mut self,
        payload: Vec<u8>,
        stamp_ms: u64,
        marker: bool,
        key_pos: bool,
    ) -> RtpPacket {
        let seq = self.seq;
        self.seq = seq.wrapping_add(1);
        let timestamp = (stamp_ms.wrapping_mul(u64::from(self.rate)) / 1000) as u32;
        RtpPacket {
            seq,
            timestamp,
            stamp_ms,
            marker,
            key_pos,
            payload,
        }
    }

    fn mpeg_audio(&mut self, frame: &[u8], stamp: u64, mtu: usize, out: &mut Vec<RtpPacket>) {
        let chunk_size = payload_budget(mtu) - 4;
        for (i, part) in frame.chunks(chunk_size).enumerate() {
            let offset = i * chunk_size;
            let mut payload = Vec::with_capacity(4 + part.len());
            payload.extend_from_slice(&mpeg_audio_header(offset));
            payload.extend_from_slice(part);
            out.push(self.packet(payload, stamp, offset + part.len() == frame.len(), false));
        }
    }
}

#[derive(Default)]
pub struct Mp3Encoder(Sender);

impl Mp3Encoder {
    pub fn new(clock_rate: u32) -> Self {
        Self(Sender {
            seq: 0,
            rate: clock_rate,
        })
    }

    pub fn encode(&mut self, frame: &[u8], dts: u64, mtu: usize) -> Vec<RtpPacket> {
        let mut packets = Vec::new();
        self.0.mpeg_audio(frame, dts, mtu, &mut packets);
        packets
    }
}

#[derive(Default)]
pub struct Mp3Decoder;

impl Mp3Decoder {
    /// MP3RtpDecoder flushes every packet, including non-marker fragments.
    pub fn decode(&self, packet: &RtpPacket, mut emit: impl FnMut(Frame)) {
        if let Some((_, data)) = mpeg_audio_payload(&packet.payload) {
            emit(Frame::audio(Codec::Mp3, data.to_vec(), packet.stamp_ms));
        }
    }
}

#[derive(Default)]
pub struct Mp2aEncoder(Sender);

// MP2A.cpp: MPEG-1 layers I/II/III and MPEG-2/2.5 layers I and II/III, in kbps.
const BITRATES: [[usize; 16]; 5] = [
    [
        0, 32, 64, 96, 128, 160, 192, 224, 256, 288, 320, 352, 384, 416, 448, 0,
    ],
    [
        0, 32, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 384, 0,
    ],
    [
        0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 0,
    ],
    [
        0, 32, 48, 56, 64, 80, 96, 112, 128, 144, 160, 176, 192, 224, 256, 0,
    ],
    [
        0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160, 0,
    ],
];

struct MpegAudioHeader {
    len: usize,
    rate: u64,
    samples: u64,
}

impl MpegAudioHeader {
    fn parse(data: &[u8]) -> Option<Self> {
        let &[0xff, flags, indices, _, ..] = data else {
            return None;
        };
        let version = (flags >> 3) & 3;
        let layer = 4 - ((flags >> 1) & 3);
        let sample_index = (indices >> 2) & 3;
        if flags & 0xe0 != 0xe0 || version == 1 || layer == 4 || sample_index == 3 {
            return None;
        }
        let table = if version == 3 {
            layer - 1
        } else if layer == 1 {
            3
        } else {
            4
        };
        let bitrate = BITRATES[table as usize][(indices >> 4) as usize] * 1000;
        if bitrate == 0 {
            return None;
        }
        let rate =
            [44100usize, 48000, 32000][sample_index as usize] >> [2, 0, 1, 0][version as usize];
        let padding = usize::from((indices >> 1) & 1);
        let (len, samples) = match layer {
            1 => ((12 * bitrate / rate + padding) * 4, 384),
            3 if version != 3 => (72 * bitrate / rate + padding, 576),
            _ => (144 * bitrate / rate + padding, 1152),
        };
        Some(Self {
            len,
            rate: rate as u64,
            samples,
        })
    }
}

impl Mp2aEncoder {
    /// Skip bytes before sync and packetize each audio frame at its own DTS.
    pub fn encode(&mut self, mut data: &[u8], dts: u64, mtu: usize) -> Vec<RtpPacket> {
        let mut out = Vec::new();
        let mut index = 0u64;
        while data.len() >= 4 {
            let Some(header) = MpegAudioHeader::parse(data) else {
                data = &data[1..];
                continue;
            };
            let (frame, rest) = data.split_at(header.len.min(data.len()));
            let stamp = dts.wrapping_add(index * header.samples * 1000 / header.rate);
            self.0.mpeg_audio(frame, stamp, mtu, &mut out);
            index += 1;
            data = rest;
        }
        out
    }
}

#[derive(Default)]
struct AudioBuffer {
    data: Vec<u8>,
    stamp_ms: u64,
    timestamp: u32,
    last_seq: Option<u16>,
}

impl AudioBuffer {
    fn flush(&mut self, codec: Codec, emit: &mut impl FnMut(Frame)) {
        if !self.data.is_empty() {
            emit(Frame::audio(
                codec,
                mem::take(&mut self.data),
                self.stamp_ms,
            ));
        }
    }

    fn begin(&mut self, packet: &RtpPacket) {
        self.timestamp = packet.timestamp;
        self.stamp_ms = packet.stamp_ms;
    }

    fn advance(&mut self, seq: u16) -> bool {
        self.last_seq
            .replace(seq)
            .is_some_and(|last| last.wrapping_add(1) != seq)
    }
}

#[derive(Default)]
pub struct Mp2aDecoder(AudioBuffer);

impl Mp2aDecoder {
    pub fn decode(&mut self, packet: &RtpPacket, mut emit: impl FnMut(Frame)) {
        let Some((offset, data)) = mpeg_audio_payload(&packet.payload) else {
            return;
        };
        let gap = self.0.advance(packet.seq);
        // MP2ARtp uses nonzero offsets as continuation flags, not byte counts.
        if offset == 0 {
            self.0.flush(Codec::Mp2a, &mut emit);
            self.0.begin(packet);
        } else if gap || self.0.data.is_empty() || self.0.timestamp != packet.timestamp {
            self.0.data.clear();
            return;
        }
        if data.len() > MAX_FRAME - self.0.data.len() {
            self.0.data.clear();
            return;
        }
        self.0.data.extend_from_slice(data);
        if packet.marker {
            self.0.flush(Codec::Mp2a, &mut emit);
        }
    }
}

pub struct L16Encoder(Sender);

impl L16Encoder {
    pub fn new(sample_rate: u32) -> Self {
        Self(Sender {
            seq: 0,
            rate: sample_rate,
        })
    }

    pub fn encode(&mut self, frame: &[u8], pts: u64, mtu: usize) -> Vec<RtpPacket> {
        let mut chunks = frame.chunks(payload_budget(mtu));
        let mut out = Vec::with_capacity(chunks.len());
        while let Some(chunk) = chunks.next() {
            out.push(self.0.packet(chunk.to_vec(), pts, chunks.len() == 0, false));
        }
        out
    }
}

/// The timestamp / soft limit boundary takes precedence over packet loss.
pub fn common_boundary(
    stamp_changed: bool,
    buffered: usize,
    limit: usize,
    gap: bool,
) -> (bool, bool) {
    let reset = stamp_changed || buffered > limit;
    (reset, !reset && gap)
}

pub struct L16Decoder {
    current: AudioBuffer,
    max_frame_size: usize,
    dropping: bool,
}

impl Default for L16Decoder {
    fn default() -> Self {
        Self::new(2048)
    }
}

impl L16Decoder {
    pub fn new(max_frame_size: usize) -> Self {
        Self {
            current: AudioBuffer::default(),
            max_frame_size,
            dropping: false,
        }
    }

    /// CommonRtp uses a timestamp change or the soft size limit to emit a
    /// frame. A marker only ends loss recovery; flush at end of stream.
    pub fn decode(&mut self, packet: &RtpPacket, mut emit: impl FnMut(Frame)) {
        let gap = self.current.advance(packet.seq);
        if packet.payload.is_empty() {
            return;
        }
        let (reset, lost) = common_boundary(
            self.current.timestamp != packet.timestamp,
            self.current.data.len(),
            self.max_frame_size,
            gap,
        );
        if reset {
            self.current.flush(Codec::L16, &mut emit);
            self.dropping = false;
        } else if lost {
            self.current.data.clear();
            self.dropping = true;
        }
        if self.dropping {
            self.dropping = !packet.marker;
            return;
        }
        if self.current.data.is_empty() {
            self.current.begin(packet);
        }
        self.current.data.extend_from_slice(&packet.payload);
    }

    pub fn flush(&mut self, mut emit: impl FnMut(Frame)) {
        self.current.flush(Codec::L16, &mut emit);
    }
}

fn picture_header(frame: &[u8]) -> Option<&[u8]> {
    let pos = frame.windows(6).position(|w| w[..4] == [0, 0, 1, 0])?;
    Some(&frame[pos + 4..])
}

#[derive(Default)]
pub struct Mp2vEncoder(Sender);

impl Mp2vEncoder {
    pub fn picture_descriptor(frame: &[u8]) -> [u8; 4] {
        let mut header = [0u8; 4];
        if let Some(picture) = picture_header(frame) {
            let temporal = u16::from_be_bytes([picture[0], picture[1]]) >> 6;
            header[..2].copy_from_slice(&temporal.to_be_bytes());
            let kind = (picture[1] >> 3) & 7;
            header[2] = kind;
            // RFC 2250: FBV/BFC occupy the high nibble and FFV/FFC the low one.
            if matches!(kind, 2 | 3) && picture.len() > 4 {
                let next = picture.get(5).copied().unwrap_or(0);
                header[3] = (picture[4] & 7) << 1 | (next >> 7);
                if kind == 3 {
                    header[3] |= (next & 0x78) << 1;
                }
            }
        }
        if frame.windows(4).any(|w| w == [0, 0, 1, 0xb3]) {
            header[2] |= 0x20;
        }
        header
    }

    pub fn encode(&mut self, frame: &[u8], pts: u64, mtu: usize) -> Vec<RtpPacket> {
        let header = Self::picture_descriptor(frame);
        let key = header[2] & 7 == 1;
        let size = payload_budget(mtu) - 4;
        let chunks = frame.chunks(size);
        let count = chunks.len();
        chunks
            .enumerate()
            .map(|(i, part)| {
                let last = i + 1 == count;
                let mut payload = Vec::with_capacity(4 + part.len());
                payload.extend_from_slice(&header);
                if i == 0 {
                    payload[2] |= 0x10;
                }
                if last {
                    payload[2] |= 0x08;
                }
                payload.extend_from_slice(part);
                self.0.packet(payload, pts, last, key && i == 0)
            })
            .collect()
    }
}

// Stamp.cpp: infer B-frame depth from the interval between successive maxima.
#[derive(Default)]
struct PictureTimes {
    last: (u64, u64),
    previous_max: u64,
    max: u64,
    since_max: usize,
    observed_interval: bool,
    depth: usize,
    offset: u64,
    pending: BTreeSet<u64>,
}

impl PictureTimes {
    fn dts(&mut self, pts: u64) -> u64 {
        if pts == self.last.0 {
            return self.last.1;
        }
        if self.depth == 1 && pts > self.max {
            self.previous_max = self.max;
            self.max = pts;
            self.last = (pts, pts);
            return pts;
        }
        if (self.depth == 1 && pts < self.max)
            || (self.depth > 1 && self.pending.first().is_some_and(|&v| pts < v))
        {
            self.pending.clear();
            self.depth = 0;
            self.observed_interval = false;
        }
        if self.depth == 0 && (pts < self.previous_max || (pts <= self.max && self.since_max > 16))
        {
            *self = Self::default();
        }
        if pts > self.max {
            if self.depth == 0 && self.since_max != 0 {
                if self.observed_interval {
                    self.depth = self.since_max;
                    self.offset = (pts - self.max) / 2;
                    while self.pending.len() > self.depth + 1 {
                        self.pending.pop_first();
                    }
                }
                self.observed_interval = true;
            }
            self.previous_max = self.max;
            self.max = pts;
            self.since_max = 0;
        }
        self.since_max += 1;
        self.pending.insert(pts);
        let mut dts = pts;
        if self.depth > 1 && self.pending.len() > self.depth {
            let earliest = self.pending.pop_first().unwrap();
            self.offset = self.offset.min(pts - earliest);
            dts = earliest + self.offset;
        }
        self.last = (pts, dts);
        dts
    }
}

#[derive(Default)]
pub struct Mp2vDecoder {
    last_seq: Option<u16>,
    timestamp: u32,
    pts: u64,
    picture_type: u8,
    data: Vec<u8>,
    dropping: bool,
    synced: bool,
    times: PictureTimes,
}

impl Mp2vDecoder {
    fn output(&mut self, emit: &mut impl FnMut(Frame)) {
        let data = mem::take(&mut self.data);
        let dts = self.times.dts(self.pts);
        let key_frame = picture_header(&data).is_some_and(|p| (p[1] >> 3) & 7 == 1);
        self.synced |= key_frame;
        if self.synced {
            emit(Frame {
                codec: Codec::Mp2v,
                pts: self.pts,
                dts,
                key_frame,
                data,
            });
        }
    }

    pub fn payload_header(payload: &[u8]) -> Option<(usize, u8)> {
        let size = if payload.first()? & 4 != 0 { 8 } else { 4 };
        (payload.len() > size).then(|| (size, payload[2] & 7))
    }

    /// Returns the C++ GOP notification (distinct from a delivered key frame).
    pub fn decode(&mut self, packet: &RtpPacket, mut emit: impl FnMut(Frame)) -> bool {
        let gap = self
            .last_seq
            .replace(packet.seq)
            .is_some_and(|s| s.wrapping_add(1) != packet.seq);
        let was_synced = self.synced;
        let Some((header_size, picture_type)) = Self::payload_header(&packet.payload) else {
            return false;
        };
        let es = &packet.payload[header_size..];
        if self.timestamp != packet.timestamp {
            if !self.data.is_empty() {
                self.output(&mut emit);
            }
            self.dropping = false;
        }
        if self.dropping {
            return false;
        }
        if gap {
            self.synced = false;
        }
        if self.data.is_empty() {
            self.timestamp = packet.timestamp;
            self.pts = packet.stamp_ms;
            self.picture_type = picture_type;
        } else if gap {
            self.data.clear();
            self.dropping = true;
            return false;
        }
        if es.len() > MAX_FRAME - self.data.len() {
            self.data.clear();
            self.dropping = true;
            self.synced = false;
            return false;
        }
        self.data.extend_from_slice(es);
        if !packet.marker {
            return false;
        }
        self.output(&mut emit);
        was_synced && self.picture_type == 1
    }
}

// Zigzag quantizers and JPEG K.3 Huffman tables in JPEGRtp.cpp order.
const DEFAULT_QUANTIZERS: [u8; 128] = [
    16, 11, 12, 14, 12, 10, 16, 14, 13, 14, 18, 17, 16, 19, 24, 40, 26, 24, 22, 22, 24, 49, 35, 37,
    29, 40, 58, 51, 61, 60, 57, 51, 56, 55, 64, 72, 92, 78, 64, 68, 87, 69, 55, 56, 80, 109, 81,
    87, 95, 98, 103, 104, 103, 62, 77, 113, 121, 112, 100, 120, 92, 101, 103, 99, 17, 18, 18, 24,
    21, 24, 47, 26, 26, 47, 99, 66, 56, 66, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99,
    99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99,
    99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99,
];

const HUFFMAN: [&[u8]; 4] = [
    &[
        0x00, 0x00, 0x01, 0x05, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b,
    ],
    &[
        0x01, 0x00, 0x03, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b,
    ],
    &[
        0x10, 0x00, 0x02, 0x01, 0x03, 0x03, 0x02, 0x04, 0x03, 0x05, 0x05, 0x04, 0x04, 0x00, 0x00,
        0x01, 0x7d, 0x01, 0x02, 0x03, 0x00, 0x04, 0x11, 0x05, 0x12, 0x21, 0x31, 0x41, 0x06, 0x13,
        0x51, 0x61, 0x07, 0x22, 0x71, 0x14, 0x32, 0x81, 0x91, 0xa1, 0x08, 0x23, 0x42, 0xb1, 0xc1,
        0x15, 0x52, 0xd1, 0xf0, 0x24, 0x33, 0x62, 0x72, 0x82, 0x09, 0x0a, 0x16, 0x17, 0x18, 0x19,
        0x1a, 0x25, 0x26, 0x27, 0x28, 0x29, 0x2a, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43,
        0x44, 0x45, 0x46, 0x47, 0x48, 0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a,
        0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79,
        0x7a, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97,
        0x98, 0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4,
        0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3, 0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca,
        0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda, 0xe1, 0xe2, 0xe3, 0xe4, 0xe5, 0xe6,
        0xe7, 0xe8, 0xe9, 0xea, 0xf1, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9, 0xfa,
    ],
    &[
        0x11, 0x00, 0x02, 0x01, 0x02, 0x04, 0x04, 0x03, 0x04, 0x07, 0x05, 0x04, 0x04, 0x00, 0x01,
        0x02, 0x77, 0x00, 0x01, 0x02, 0x03, 0x11, 0x04, 0x05, 0x21, 0x31, 0x06, 0x12, 0x41, 0x51,
        0x07, 0x61, 0x71, 0x13, 0x22, 0x32, 0x81, 0x08, 0x14, 0x42, 0x91, 0xa1, 0xb1, 0xc1, 0x09,
        0x23, 0x33, 0x52, 0xf0, 0x15, 0x62, 0x72, 0xd1, 0x0a, 0x16, 0x24, 0x34, 0xe1, 0x25, 0xf1,
        0x17, 0x18, 0x19, 0x1a, 0x26, 0x27, 0x28, 0x29, 0x2a, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a,
        0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59,
        0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78,
        0x79, 0x7a, 0x82, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95,
        0x96, 0x97, 0x98, 0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xb2,
        0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3, 0xc4, 0xc5, 0xc6, 0xc7, 0xc8,
        0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda, 0xe2, 0xe3, 0xe4, 0xe5,
        0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9, 0xfa,
    ],
];

struct JpegScan<'a> {
    width: u8,
    height: u8,
    kind: u8,
    restart: Option<u16>,
    tables: Vec<u8>,
    data: &'a [u8],
}

impl<'a> JpegScan<'a> {
    fn parse(frame: &'a [u8]) -> Option<Self> {
        // FrameFromPtr also accepts a fixed 20-byte prefix without SOI.
        let mut input = if let Some(rest) = frame.strip_prefix(&[0xff, 0xd8]) {
            rest
        } else {
            frame.get(20..)?
        };
        let mut dimensions = None;
        let mut tables = Vec::new();
        let mut restart = None;
        let mut huffman = 0u8;
        loop {
            input = input.strip_prefix(&[0xff])?;
            while input.first() == Some(&0xff) {
                input = &input[1..];
            }
            let &[marker, hi, lo, ..] = input else {
                return None;
            };
            let len = usize::from(u16::from_be_bytes([hi, lo])).checked_sub(2)?;
            let (segment, rest) = input[3..].split_at_checked(len)?;
            input = rest;
            match marker {
                0xdb => {
                    let (quantizers, tail) = segment.as_chunks::<65>();
                    if quantizers.is_empty() || !tail.is_empty() {
                        return None;
                    }
                    for table in quantizers {
                        if table[0] & 0xf0 != 0 || tables.len() == 4 * 64 {
                            return None;
                        }
                        tables.extend_from_slice(&table[1..]);
                    }
                }
                0xc0 => {
                    let &[8, hh, hl, wh, wl, 3, _, sampling, _, _, 0x11, _, _, 0x11, _] = segment
                    else {
                        return None;
                    };
                    let kind = match sampling {
                        0x21 => 0,
                        0x22 => 1,
                        _ => return None,
                    };
                    let w = u8::try_from(u16::from_be_bytes([wh, wl]) / 8).ok()?;
                    let h = u8::try_from(u16::from_be_bytes([hh, hl]) / 8).ok()?;
                    dimensions = Some((w, h, kind));
                }
                0xc4 => {
                    let mut remaining = segment;
                    if remaining.is_empty() {
                        return None;
                    }
                    while !remaining.is_empty() {
                        let (i, table) = HUFFMAN
                            .iter()
                            .enumerate()
                            .find(|(_, t)| remaining.starts_with(t))?;
                        huffman |= 1 << i;
                        remaining = &remaining[table.len()..];
                    }
                }
                0xdd => restart = Some(u16::from_be_bytes(segment.try_into().ok()?)),
                0xda => {
                    if segment.is_empty() || (huffman != 0 && huffman != 15) {
                        return None;
                    }
                    let (width, height, kind) = dimensions?;
                    let end = input
                        .windows(2)
                        .rposition(|m| m == [0xff, 0xd9])
                        .unwrap_or(input.len());
                    // Every fragment start must fit in the 24-bit scan offset.
                    if end > 1 << 24 {
                        return None;
                    }
                    return Some(Self {
                        width,
                        height,
                        kind,
                        restart,
                        tables,
                        data: &input[..end],
                    });
                }
                0xe0..=0xef | 0xfe => (),
                _ => return None,
            }
        }
    }
}

#[derive(Default)]
pub struct JpegEncoder {
    sender: Sender,
    pixel_type: Option<u8>,
}

impl JpegEncoder {
    pub fn main_header(offset: u32, kind: u8, width: u8, height: u8) -> [u8; 8] {
        let [_, a, b, c] = offset.to_be_bytes();
        [0, a, b, c, kind, 255, width, height]
    }

    /// Override the SOF0 sampling type when the source supplies JPEGFrameType.
    pub fn new(pixel_type: u8) -> Self {
        Self {
            sender: Sender::default(),
            pixel_type: Some(pixel_type),
        }
    }

    pub fn encode(&mut self, frame: &[u8], pts: u64, mtu: usize) -> Vec<RtpPacket> {
        let Some(scan) = JpegScan::parse(frame) else {
            return Vec::new();
        };
        let mut kind = self.pixel_type.unwrap_or(scan.kind);
        if kind > 1 {
            return Vec::new();
        }
        let mut header = 8;
        if scan.restart.is_some() {
            kind |= 0x40;
            header += 4;
        }
        let mut first_header = header;
        if !scan.tables.is_empty() {
            first_header += 4 + scan.tables.len();
        }
        let budget = payload_budget(mtu);
        if first_header >= budget {
            return Vec::new();
        }
        let mut packets = Vec::new();
        let mut offset = 0;
        while offset < scan.data.len() {
            let size = if offset == 0 { first_header } else { header };
            let end = (offset + budget - size).min(scan.data.len());
            let mut payload = Vec::with_capacity(size + end - offset);
            payload.extend_from_slice(&Self::main_header(
                offset as u32,
                kind,
                scan.width,
                scan.height,
            ));
            if let Some(interval) = scan.restart {
                payload.extend_from_slice(&interval.to_be_bytes());
                payload.extend_from_slice(&[0xff, 0xff]);
            }
            if offset == 0 && !scan.tables.is_empty() {
                payload.extend_from_slice(&[0, 0]);
                payload.extend_from_slice(&(scan.tables.len() as u16).to_be_bytes());
                payload.extend_from_slice(&scan.tables);
            }
            payload.extend_from_slice(&scan.data[offset..end]);
            packets.push(
                self.sender
                    .packet(payload, pts, end == scan.data.len(), false),
            );
            offset = end;
        }
        packets
    }
}

fn jpeg_header(out: &mut Vec<u8>, kind: u8, width: u8, height: u8, restart: u16, tables: &[u8]) {
    out.extend_from_slice(b"\xff\xd8\xff\xe0\0\x10JFIF\0\x02\x01\0\0\x01\0\x01\0\0");
    if restart != 0 {
        out.extend_from_slice(&[0xff, 0xdd, 0, 4]);
        out.extend_from_slice(&restart.to_be_bytes());
    }
    let count = tables.len() / 64;
    out.extend_from_slice(&[0xff, 0xdb, 0, (2 + 65 * count) as u8]);
    for (i, table) in tables.as_chunks::<64>().0.iter().enumerate() {
        out.push(i as u8);
        out.extend_from_slice(table);
    }
    out.extend_from_slice(&[0xff, 0xc4, 1, 0xa2]);
    for table in HUFFMAN {
        out.extend_from_slice(table);
    }
    out.extend_from_slice(&[0xff, 0xc0, 0, 17, 8]);
    out.extend_from_slice(&(u16::from(height) * 8).to_be_bytes());
    out.extend_from_slice(&(u16::from(width) * 8).to_be_bytes());
    let chroma = u8::from(count == 2);
    out.extend_from_slice(&[3, 1, 0x21 + kind, 0, 2, 0x11, chroma, 3, 0x11, chroma]);
    out.extend_from_slice(&[0xff, 0xda, 0, 12, 3, 1, 0, 2, 17, 3, 17, 0, 63, 0]);
}

#[derive(Default)]
pub struct JpegDecoder {
    // Q=128..254: remember the first definition, never cache Q=255.
    cached: std::collections::BTreeMap<u8, Vec<u8>>,
    timestamp: u32,
    header_len: usize,
    image: Vec<u8>,
}

impl JpegDecoder {
    pub fn main_header(payload: &[u8]) -> Option<(u32, u8, u8, u8, u8)> {
        let &[_, a, b, c, kind, quality, width, height, ..] = payload else {
            return None;
        };
        Some((
            u32::from_be_bytes([0, a, b, c]),
            kind,
            quality,
            width,
            height,
        ))
    }

    /// RTP/JPEG uses byte offsets rather than sequence numbers for recovery.
    pub fn decode(&mut self, packet: &RtpPacket, mut emit: impl FnMut(Frame)) {
        let Some((offset, flags, quality, width, height)) = Self::main_header(&packet.payload)
        else {
            return;
        };
        let offset = offset as usize;
        let mut data = &packet.payload[8..];
        let kind = flags & !0x40;
        if kind > 1 {
            return;
        }
        let mut restart = 0;
        if flags & 0x40 != 0 {
            let Some((dri, rest)) = data.split_at_checked(4) else {
                return;
            };
            restart = u16::from_be_bytes([dri[0], dri[1]]);
            data = rest;
        }
        if offset == 0 {
            let scaled;
            let tables: &[u8] = match quality {
                1..=99 => {
                    let q = u32::from(quality);
                    let scale = if q < 50 { 5000 / q } else { 200 - 2 * q };
                    scaled = DEFAULT_QUANTIZERS
                        .map(|v| ((u32::from(v) * scale + 50) / 100).clamp(1, 255) as u8);
                    &scaled
                }
                128..=255 => {
                    let Some((qt, rest)) = data.split_at_checked(4) else {
                        return;
                    };
                    let len = usize::from(u16::from_be_bytes([qt[2], qt[3]]));
                    if qt[1] != 0 || !matches!(len, 0 | 64 | 128) {
                        return;
                    }
                    let Some((tables, rest)) = rest.split_at_checked(len) else {
                        return;
                    };
                    data = rest;
                    if tables.is_empty() {
                        let Some(cached) = self.cached.get(&quality) else {
                            return;
                        };
                        cached
                    } else {
                        if quality != 255 {
                            self.cached
                                .entry(quality)
                                .or_insert_with(|| tables.to_vec());
                        }
                        tables
                    }
                }
                _ => return,
            };
            self.image.clear();
            self.image.reserve(1024);
            jpeg_header(&mut self.image, kind, width, height, restart, tables);
            self.header_len = self.image.len();
            self.timestamp = packet.timestamp;
        }
        if self.timestamp != packet.timestamp {
            self.image.clear();
            return;
        }
        if self.image.is_empty() || self.image.len() - self.header_len != offset {
            return;
        }
        if data.len() > MAX_FRAME - self.image.len() - 2 {
            self.image.clear();
            return;
        }
        self.image.extend_from_slice(data);
        if packet.marker {
            self.image.extend_from_slice(&[0xff, 0xd9]);
            let stamp = u64::from(packet.timestamp / 90);
            emit(Frame {
                codec: Codec::Jpeg(kind),
                data: mem::take(&mut self.image),
                dts: stamp,
                pts: stamp,
                key_frame: true,
            });
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn packet(seq: u16, stamp_ms: u64, marker: bool, payload: &[u8]) -> RtpPacket {
        RtpPacket {
            seq,
            timestamp: (stamp_ms * 90) as u32,
            stamp_ms,
            marker,
            key_pos: false,
            payload: payload.to_vec(),
        }
    }

    // tests/test_rtp_encoder_safety.cpp: testJpegMinMtuSafety.
    fn jpeg(tables: u8, scan: &[u8]) -> Vec<u8> {
        let mut image = vec![0; 20];
        image.extend_from_slice(&[0xff, 0xdb]);
        image.extend_from_slice(&(2 + u16::from(tables) * 65).to_be_bytes());
        for t in 0..tables {
            image.push(t);
            image.extend_from_slice(&[0x10 + t; 64]);
        }
        image.extend_from_slice(&[
            0xff, 0xdd, 0, 4, 0, 16, 0xff, 0xc0, 0, 17, 8, 0, 16, 0, 16, 3, 1, 0x22, 0, 2, 0x11, 1,
            3, 0x11, 1,
        ]);
        image.extend_from_slice(&[0xff, 0xda, 0, 12, 3, 1, 0, 2, 0x11, 3, 0x11, 0, 63, 0]);
        image.extend_from_slice(scan);
        image.extend_from_slice(&[0xff, 0xd9]);
        image
    }

    #[test]
    fn jpeg_min_mtu_cpp_vector() {
        let image = jpeg(4, &[0x55; 64]);
        let mut encoder = JpegEncoder::default();
        for mtu in [0, 8, 200, 284] {
            assert!(encoder.encode(&image, 1000, mtu).is_empty());
        }
        let p = encoder.encode(&image, 1000, 300);
        assert_eq!(p.len(), 2);
        assert_eq!(
            (p[0].seq, p[0].timestamp, p[0].marker, p[0].payload.len()),
            (0, 90_000, false, 288)
        );
        assert_eq!(
            &p[0].payload[..16],
            &[0, 0, 0, 0, 65, 255, 2, 2, 0, 16, 255, 255, 0, 0, 1, 0]
        );
        assert_eq!(&p[0].payload[208..272], &[0x13; 64]);
        assert_eq!(
            &p[1].payload[..12],
            &[0, 0, 0, 16, 65, 255, 2, 2, 0, 16, 255, 255]
        );
        assert_eq!(&p[1].payload[12..], &[0x55; 48]);
        assert!(p[1].marker);
        let mut d = JpegDecoder::default();
        for part in &p {
            d.decode(part, |_| panic!("four inbound tables"));
        }
    }

    #[test]
    fn jpeg_default_q50_cpp_header_and_eoi() {
        let mut frames = Vec::new();
        let mut d = JpegDecoder::default();
        d.decode(
            &packet(1, 42, true, &[0, 0, 0, 0, 1, 50, 3, 2, 0xab]),
            |f| frames.push(f),
        );
        assert_eq!(frames.len(), 1);
        let f = &frames[0];
        assert_eq!(
            (f.codec, f.pts, f.dts, f.key_frame),
            (Codec::Jpeg(1), 42, 42, true)
        );
        assert_eq!(f.data.len(), 610);
        assert_eq!(
            &f.data[..20],
            b"\xff\xd8\xff\xe0\0\x10JFIF\0\x02\x01\0\0\x01\0\x01\0\0"
        );
        assert_eq!(
            &f.data[20..32],
            &[255, 219, 0, 132, 0, 16, 11, 12, 14, 12, 10, 16]
        );
        assert_eq!(&f.data[154..158], &[255, 196, 1, 162]);
        assert_eq!(
            &f.data[574..586],
            &[255, 192, 0, 17, 8, 0, 16, 0, 24, 3, 1, 34]
        );
        assert_eq!(&f.data[607..], &[0xab, 255, 217]);
        // Position-weighted bytes of jpeg_create_header using the C++ K.3 tables.
        assert_eq!(
            f.data[..607]
                .iter()
                .enumerate()
                .map(|(i, b)| (i + 1) * usize::from(*b))
                .sum::<usize>(),
            19_290_718
        );
    }

    #[test]
    fn jpeg_restart_round_trip_with_24_bit_offsets() {
        let scan = [vec![0x55; 70_000], vec![0xff, 0xd1, 0xff, 0, 0x42]].concat();
        for (count, pixel, mtu) in [(1, 0, 1500), (2, 1, 157), (2, 1, 65535)] {
            let source = jpeg(count, &scan);
            let packets = JpegEncoder::new(pixel).encode(&source, 5678, mtu);
            assert!(packets.len() > 1);
            let mut d = JpegDecoder::default();
            let mut decoded = Vec::new();
            let mut offset = 0usize;
            for (i, p) in packets.iter().enumerate() {
                assert!(p.payload.len() + 12 <= mtu);
                assert_eq!(p.marker, i + 1 == packets.len());
                assert_eq!(&p.payload[..4], &(offset as u32).to_be_bytes());
                assert_eq!(&p.payload[4..12], &[64 | pixel, 255, 2, 2, 0, 16, 255, 255]);
                offset += p.payload.len() - if i == 0 { 16 + 64 * count as usize } else { 12 };
                d.decode(p, |f| decoded.push(f));
            }
            assert_eq!(offset, scan.len());
            assert_eq!(decoded.len(), 1);
            let f = &decoded[0];
            assert_eq!(f.codec, Codec::Jpeg(pixel));
            assert_eq!(&f.data[20..26], &[0xff, 0xdd, 0, 4, 0, 16]);
            assert!(f.data[..f.data.len() - 2].ends_with(&scan));
            assert_eq!(JpegEncoder::default().encode(&f.data, f.pts, mtu), packets);
        }
    }

    #[test]
    fn jpeg_q_cache_is_per_id_and_does_not_replace_first_definition() {
        let mut decoder = JpegDecoder::default();
        let mut frames = Vec::new();
        for (id, len, value) in [
            (128, 0, 0),
            (128, 64, 17),
            (128, 64, 29),
            (129, 0, 0),
            (128, 0, 0),
            (255, 64, 41),
            (255, 0, 0),
        ] {
            let mut p = packet(0, 0, true, &[0, 0, 0, 0, 0, id, 1, 1, 0, 0, 0, len]);
            p.payload.resize(12 + len as usize, value);
            p.payload.push(0x35);
            decoder.decode(&p, |f| frames.push(f));
        }
        assert_eq!(
            frames.iter().map(|f| f.data[25]).collect::<Vec<_>>(),
            [17, 29, 17, 41]
        );
        for f in frames {
            assert_eq!(f.data.len(), 545);
            assert_eq!(
                &f.data[509 + 10..509 + 19],
                &[1, 0x21, 0, 2, 0x11, 0, 3, 0x11, 0]
            );
        }
    }

    #[test]
    fn jpeg_quality_scaling_and_malformed_inputs() {
        let mut decoder = JpegDecoder::default();
        let mut values = Vec::new();
        for q in [0, 1, 25, 50, 75, 99, 100, 127] {
            decoder.decode(&packet(0, 0, true, &[0, 0, 0, 0, 0, q, 1, 1, 0x44]), |f| {
                values.push(f.data[25])
            });
        }
        assert_eq!(values, [255, 32, 16, 8, 1]);
        let invalid: &[&[u8]] = &[
            &[],
            &[0; 7],
            &[0, 0, 0, 0, 2, 50, 1, 1],
            &[0, 0, 0, 0, 65, 50, 1, 1, 0, 0, 0],
            &[0, 0, 0, 0, 1, 255, 1, 1, 0, 0, 0, 64, 1],
            &[0, 0, 0, 0, 1, 255, 1, 1, 0, 0, 0, 1, 1],
            &[0, 0, 0, 0, 1, 255, 1, 1, 0, 0, 0],
            &[0, 0, 0, 0, 1, 255, 1, 1, 0, 0, 0, 0],
        ];
        for payload in invalid {
            decoder.decode(&packet(0, 0, true, payload), |_| {
                panic!("invalid JPEG payload")
            });
        }
        let mut e = JpegEncoder::default();
        let image = jpeg(2, &[0x54]);
        for end in 0..image.len() - 3 {
            assert!(e.encode(&image[..end], 0, 1500).is_empty());
        }
        assert!(e.encode(&jpeg(5, &[0x54]), 0, 1500).is_empty());
        let mut malformed = image.clone();
        malformed[22..24].copy_from_slice(&1u16.to_be_bytes());
        assert!(e.encode(&malformed, 0, 1500).is_empty());
        decoder.decode(
            &packet(0, 0, true, &[0, 0, 0, 0, 1, 50, 1, 1, 42]),
            |mut f| {
                f.data[159] ^= 1; // non-standard DC code lengths
                assert!(e.encode(&f.data, 0, 1500).is_empty());
            },
        );
    }

    #[test]
    fn jpeg_requires_matching_offset_and_timestamp_until_marker() {
        let mut d = JpegDecoder::default();
        let first = packet(1, 100, false, &[0, 0, 0, 0, 1, 50, 1, 1, 1, 2]);
        let last = packet(2, 100, true, &[0, 0, 0, 2, 1, 50, 1, 1, 3]);
        let mut wrong_stamp = last.clone();
        wrong_stamp.timestamp += 1;
        let mut wrong_offset = last.clone();
        wrong_offset.payload[3] = 3;
        let mut out = Vec::new();
        for p in [&last, &first, &wrong_stamp, &last, &first, &wrong_offset] {
            d.decode(p, |f| out.push(f));
        }
        assert!(out.is_empty());
        d.decode(&last, |f| out.push(f));
        assert_eq!(out.len(), 1);
        assert!(out[0].data.ends_with(&[1, 2, 3, 0xff, 0xd9]));
    }

    #[test]
    fn mpeg_audio_cpp_offsets_and_timestamps() {
        // MPEG-1, layer II, 128 kbit/s, 48 kHz: 384 bytes per 24 ms.
        let mut frame = vec![0x5a; 384];
        frame[..4].copy_from_slice(&[0xff, 0xfd, 0x84, 0]);
        let input = [&[0, 0xff, 0xe0][..], &frame, &frame, &frame[..4]].concat();
        let packets = Mp2aEncoder::default().encode(&input, 100, 300);
        assert_eq!(packets.len(), 5);
        assert_eq!(&packets[1].payload[..4], &[0, 0, 1, 28]);
        assert_eq!(
            packets
                .iter()
                .map(|p| (p.stamp_ms, p.marker))
                .collect::<Vec<_>>(),
            [
                (100, false),
                (100, true),
                (124, false),
                (124, true),
                (148, true)
            ]
        );
        let mut d = Mp2aDecoder::default();
        let mut out = Vec::new();
        for p in &packets {
            d.decode(p, |f| out.push(f.data));
        }
        assert_eq!(out, [frame.clone(), frame.clone(), frame[..4].to_vec()]);
    }

    #[test]
    fn mp2v_cpp_header_and_gop() {
        let i = [0, 0, 1, 0xb3, 0, 0, 1, 0, 0xaa, 0xc8, 0, 0, 0];
        let b = [0, 0, 1, 0, 0xaa, 0xd8, 0, 0, 0x06, 0xe8];
        let mut e = Mp2vEncoder::default();
        let mut d = Mp2vDecoder::default();
        let mut out = Vec::new();
        let before = e.encode(&b, 0, 28);
        assert_eq!(&before[0].payload[..4], &[2, 0xab, 0x1b, 0xdd]);
        d.decode(&before[0], |f| out.push(f));
        assert!(out.is_empty());
        let p = e.encode(&i, 40, 28);
        assert_eq!(&p[0].payload[..4], &[2, 0xab, 0x31, 0]);
        assert_eq!(&p[1].payload[..4], &[2, 0xab, 0x29, 0]);
        assert!(p[0].key_pos && !p[1].key_pos && !p[0].marker && p[1].marker);
        for part in &p {
            d.decode(part, |f| out.push(f));
        }
        assert_eq!(out.len(), 1);
        assert_eq!(out[0].data, i);
        assert!(out[0].key_frame);
    }

    #[test]
    fn mpeg_audio_versions_and_invalid_headers() {
        for (flags, index, len, rate, samples) in [
            (0xff, 0x42, 140, 44100, 384), // layer I with padding
            (0xfb, 0x90, 417, 44100, 1152),
            (0xf5, 0x84, 384, 24000, 1152),
            (0xf3, 0x84, 192, 24000, 576),
            (0xe3, 0x88, 576, 8000, 576),
        ] {
            let header = MpegAudioHeader::parse(&[0xff, flags, index, 0]).unwrap();
            assert_eq!(
                (header.len, header.rate, header.samples),
                (len, rate, samples)
            );
        }
        for (flags, index) in [
            (0xe9, 0x24),
            (0xf9, 0x24),
            (0xfd, 0x2c),
            (0xfd, 0),
            (0xfd, 0xf0),
        ] {
            assert!(Mp2aEncoder::default()
                .encode(&[0xff, flags, index, 0], 0, 1500)
                .is_empty());
        }
    }

    // tests/test_rtp_reassembly_bounds.cpp: testMp2aTimestampMismatch.
    #[test]
    fn mp2a_drops_orphans_timestamp_changes_and_gaps() {
        let mut d = Mp2aDecoder::default();
        let mut frames = Vec::new();
        for (seq, stamp, off, marker) in [
            (1, 4000, 0, false),
            (2, 4001, 4, false),
            (3, 4000, 4, false),
            (4, 4000, 0, true),
            (5, 4000, 0, false),
            (7, 4000, 4, true),
            (65535, 5000, 0, false),
            (0, 5000, 4, true),
            (1, 6000, 0, false),
            (2, 7000, 0, true),
        ] {
            let p = packet(seq, stamp, marker, &[0, 0, 0, off, 90, 90, 90, 90]);
            d.decode(&p, |f| frames.push((f.pts, f.data.len())));
        }
        assert_eq!(frames, [(4000, 4), (5000, 8), (6000, 4), (7000, 4)]);
    }

    #[test]
    fn mp2v_extension_missing_marker_loss_and_recovery() {
        let mut d = Mp2vDecoder::default();
        let mut output = Vec::new();
        let i = [4, 0, 1, 0, 0xaa, 0xbb, 0xcc, 0xdd, 0, 0, 1, 0, 0, 8];
        let p = [0, 0, 2, 0, 0, 0, 1, 0, 0, 16];
        for part in [
            packet(65534, 0, true, &i[..8]),
            packet(65535, 1, false, &i),
            packet(0, 2, true, &p),
            packet(1, 3, false, &p),
            packet(3, 3, true, &p),
            packet(4, 3, true, &i),
            packet(5, 4, true, &p),
            packet(6, 5, true, &i),
        ] {
            d.decode(&part, |f| output.push(f));
        }
        assert_eq!(
            output
                .iter()
                .map(|f| (f.pts, f.key_frame))
                .collect::<Vec<_>>(),
            [(1, true), (2, false), (5, true)]
        );
        assert_eq!(output[0].data, &i[8..]);
    }

    #[test]
    fn mp2v_b_frame_timestamps() {
        let mut d = Mp2vDecoder::default();
        let mut out = Vec::new();
        let mut e = Mp2vEncoder::default();
        for (pts, kind) in [
            (100, 1),
            (220, 2),
            (140, 3),
            (180, 3),
            (340, 2),
            (260, 3),
            (300, 3),
        ] {
            let packets = e.encode(&[0, 0, 1, 0, 0, kind << 3], pts, 1500);
            d.decode(&packets[0], |f| out.push(f.dts));
        }
        assert_eq!(out, [100, 220, 140, 180, 160, 200, 240]);
    }

    // testMp2aReassemblyCap/testMp2vReassemblyCap: an oversized frame and its
    // last packet must be discarded, then a new timestamp can recover.
    #[test]
    fn oversized_mpeg_frames_recover() {
        let mut audio = Mp2aDecoder::default();
        let mut video = Mp2vDecoder::default();
        let mut a = packet(0, 5000, false, &[0, 0, 0, 0]);
        let mut v = packet(0, 3000, false, &[0, 0, 1, 0, 0, 0, 1, 0, 0, 8]);
        a.payload.resize(1404, 0x5a);
        v.payload.resize(1404, 0);
        let mut sizes = Vec::new();
        for seq in 0..(MAX_FRAME / 1400 + 10) as u16 {
            a.seq = seq;
            v.seq = seq;
            audio.decode(&a, |f| sizes.push(f.data.len()));
            video.decode(&v, |f| sizes.push(f.data.len()));
            a.payload[3] = 4;
        }
        audio.decode(&packet(a.seq + 1, 5000, true, &[0, 0, 0, 4, 0]), |f| {
            sizes.push(f.data.len())
        });
        video.decode(&packet(v.seq + 1, 3000, true, &[0, 0, 1, 0, 0]), |f| {
            sizes.push(f.data.len())
        });
        assert!(sizes.is_empty());
        audio.decode(
            &packet(a.seq + 2, 5001, true, &[0, 0, 0, 0, 1, 2, 3, 4, 5]),
            |f| sizes.push(f.data.len()),
        );
        video.decode(&packet(v.seq + 2, 3001, true, &v.payload[..10]), |f| {
            sizes.push(f.data.len())
        });
        assert_eq!(sizes, [5, 6]);
    }

    #[test]
    fn jpeg_cap_includes_header_and_eoi() {
        let mut d = JpegDecoder::default();
        let mut part = packet(0, 42, false, &[0, 0, 0, 0, 1, 50, 3, 2]);
        let max_scan = MAX_FRAME - 607 - 2;
        let mut offset = 0usize;
        let mut sizes = Vec::new();
        while offset < max_scan {
            let n = (max_scan - offset).min(60_000);
            part.payload[..4].copy_from_slice(&(offset as u32).to_be_bytes());
            part.payload.resize(8 + n, 0x55);
            d.decode(&part, |f| sizes.push(f.data.len()));
            offset += n;
            part.seq += 1;
        }
        assert_eq!(d.image.len(), MAX_FRAME - 2);
        part.payload[..4].copy_from_slice(&(offset as u32).to_be_bytes());
        part.payload.truncate(9);
        part.marker = true;
        d.decode(&part, |f| sizes.push(f.data.len()));
        assert!(sizes.is_empty());
        part.payload[..4].fill(0);
        d.decode(&part, |f| sizes.push(f.data.len()));
        assert_eq!(sizes, [610]);
    }

    #[test]
    fn common_rtp_loss_marker_and_soft_limit() {
        let mut d = L16Decoder::new(3);
        let mut frames = Vec::new();
        for p in [
            packet(1, 10, false, &[1]),
            packet(3, 10, false, &[2]),
            packet(4, 10, true, &[3]),
            packet(5, 10, false, &[4, 5]),
            packet(6, 10, false, &[]),
            packet(7, 10, true, &[6, 7]),
            packet(8, 10, false, &[8]),
            packet(9, 11, true, &[9]),
        ] {
            d.decode(&p, |f| frames.push(f.data));
        }
        d.flush(|f| frames.push(f.data));
        assert_eq!(frames, [vec![4, 5, 6, 7], vec![8], vec![9]]);
    }

    #[test]
    fn mpeg_and_l16_mtu_boundaries_round_trip() {
        let mut data = vec![0x5a; 1500];
        data[..6].copy_from_slice(&[0, 0, 1, 0, 0, 8]);
        for mtu in [0, 8, 28, 300, 1500, 1512, 1516, usize::MAX] {
            let mut v = Mp2vDecoder::default();
            let mut frames = Vec::new();
            let video = Mp2vEncoder::default().encode(&data, 42, mtu);
            for part in &video {
                v.decode(part, |f| frames.push(f.data));
            }
            assert_eq!(frames.len(), 1);
            assert_eq!(frames[0], data);
            let audio = Mp3Encoder::new(44_100).encode(&data, 1000, mtu);
            assert_eq!(audio[0].timestamp, 44_100);
            let mut mp3 = Vec::new();
            for p in &audio {
                Mp3Decoder.decode(p, |f| mp3.extend(f.data));
            }
            assert_eq!(mp3, data);
            let pcm = L16Encoder::new(44_100).encode(&data, 0, mtu);
            let mut l16 = L16Decoder::default();
            for part in &pcm {
                l16.decode(part, |f| frames.push(f.data));
            }
            l16.flush(|f| frames.push(f.data));
            assert_eq!(frames.len(), 2);
            assert_eq!(frames[1], data);
            for parts in [video, audio, pcm] {
                for (i, p) in parts.iter().enumerate() {
                    assert!(p.payload.len() + 12 <= mtu.clamp(28, 65535));
                    assert_eq!(p.marker, i + 1 == parts.len());
                }
            }
        }
    }

    #[test]
    fn mp3_delivers_each_payload_but_l16_waits_for_next_timestamp() {
        let input = vec![0x81; 1500];
        let p = Mp3Encoder::default().encode(&input, 1000, 300);
        assert_eq!(&p[1].payload[..4], &[0, 0, 1, 28]);
        let mut parts = Vec::new();
        let d = Mp3Decoder;
        for part in &p {
            d.decode(part, |f| parts.push(f.data));
        }
        assert_eq!(parts.len(), p.len());
        assert_eq!(parts.concat(), input);
        let mut e = L16Encoder::new(48000);
        let mut d = L16Decoder::default();
        let mut out = Vec::new();
        let p = e.encode(&input, 1000, 300);
        assert_eq!(p[0].timestamp, 48_000);
        for part in &p {
            d.decode(part, |f| out.push(f));
        }
        assert!(out.is_empty());
        d.decode(&e.encode(&[1, 2], 1001, 300)[0], |f| out.push(f));
        assert_eq!(out[0].data, input);
        d.flush(|f| out.push(f));
        assert_eq!(out[1].data, [1, 2]);
    }
}
