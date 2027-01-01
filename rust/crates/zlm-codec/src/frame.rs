//! Codec identifiers, owned frames and RTP packet metadata shared by the packetizers.

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
#[repr(i32)]
pub enum TrackType {
    Invalid = -1,
    Video = 0,
    Audio = 1,
    Title = 2,
    Application = 3,
}

// Keep the numeric ABI, SDP names and track types together, like Frame.h's CODEC_MAP.
macro_rules! codecs {
    ($($codec:ident = $id:literal, $name:literal, $kind:ident;)*) => {
        #[derive(Debug, Clone, Copy, PartialEq, Eq)]
        #[repr(i32)]
        pub enum CodecId { Invalid = -1, $($codec = $id,)* }

        impl CodecId {
            pub fn name(self) -> &'static str {
                match self { Self::Invalid => "invalid", $(Self::$codec => $name,)* }
            }
            pub fn from_name(name: &str) -> Self {
                $(if name.eq_ignore_ascii_case($name) { return Self::$codec; })*
                Self::Invalid
            }
            pub fn track_type(self) -> TrackType {
                match self { Self::Invalid => TrackType::Invalid, $(Self::$codec => TrackType::$kind,)* }
            }
        }
    };
}

codecs! {
    H264 = 0, "H264", Video;
    H265 = 1, "H265", Video;
    Aac = 2, "mpeg4-generic", Audio;
    G711A = 3, "PCMA", Audio;
    G711U = 4, "PCMU", Audio;
    Opus = 5, "opus", Audio;
    L16 = 6, "L16", Audio;
    Vp8 = 7, "VP8", Video;
    Vp9 = 8, "VP9", Video;
    Av1 = 9, "AV1", Video;
    Jpeg = 10, "JPEG", Video;
    H266 = 11, "H266", Video;
    Ts = 12, "MP2T", Video;
    Ps = 13, "MPEG", Video;
    Mp3 = 14, "MP3", Audio;
    Adpcm = 15, "ADPCM", Audio;
    SvacV = 16, "SVACV", Video;
    SvacA = 17, "SVACA", Audio;
    G722 = 18, "G722", Audio;
    G723 = 19, "G723", Audio;
    G728 = 20, "G728", Audio;
    G729 = 21, "G729", Audio;
    Mp2v = 22, "MPV", Video;
    Mp2a = 23, "MPA", Audio;
}

pub(crate) const ANNEX_B: &[u8] = &[0, 0, 0, 1];

/// Frame timestamps are milliseconds. Data includes the prefix, unlike payload().
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Frame {
    pub codec: CodecId,
    pub data: Vec<u8>,
    pub pts: u64,
    pub dts: u64,
    pub prefix_size: usize,
    pub index: i32,
}

impl Frame {
    pub fn new(codec: CodecId, data: Vec<u8>, pts: u64) -> Self {
        let prefix_size = match codec {
            CodecId::H264 | CodecId::H265 | CodecId::H266 if data.starts_with(ANNEX_B) => 4,
            CodecId::H264 | CodecId::H265 | CodecId::H266 if data.starts_with(&[0, 0, 1]) => 3,
            CodecId::Aac if data.len() > 7 && data[0] == 0xff && data[1] & 0xf0 == 0xf0 => 7,
            _ => 0,
        };
        Self {
            codec,
            data,
            pts,
            dts: pts,
            prefix_size,
            index: codec.track_type() as i32,
        }
    }

    pub fn payload(&self) -> &[u8] {
        self.data.get(self.prefix_size..).unwrap_or_default()
    }

    pub(crate) fn nal_type(&self) -> Option<u8> {
        let header = self.payload().first()?;
        match self.codec {
            CodecId::H264 => Some(header & 0x1f),
            CodecId::H265 => Some((header >> 1) & 0x3f),
            _ => None,
        }
    }

    pub fn key_frame(&self) -> bool {
        matches!(
            (self.codec, self.nal_type()),
            (CodecId::H264, Some(5)) | (CodecId::H265, Some(16..=23))
        ) && self.decode_able()
    }

    pub fn config_frame(&self) -> bool {
        matches!(
            (self.codec, self.nal_type()),
            (CodecId::H264, Some(7 | 8)) | (CodecId::H265, Some(32..=34))
        )
    }

    pub fn drop_able(&self) -> bool {
        matches!(
            (self.codec, self.nal_type()),
            (CodecId::H264, Some(6 | 9)) | (CodecId::H265, Some(35 | 39 | 40))
        )
    }

    pub fn decode_able(&self) -> bool {
        match self.codec {
            CodecId::H264 => {
                matches!(self.nal_type(), Some(1..=5))
                    && self.payload().get(1).is_some_and(|v| v & 0x80 != 0)
            }
            CodecId::H265 => {
                matches!(self.nal_type(), Some(0..=23))
                    && self.payload().get(2).is_some_and(|v| v & 0x80 != 0)
            }
            _ => true,
        }
    }
}

pub const RTP_HEADER_SIZE: usize = 12;
pub const MAX_RTP_PAYLOAD: usize = u16::MAX as usize - RTP_HEADER_SIZE;
pub const MAX_REASSEMBLY_SIZE: usize = 16 * 1024 * 1024;

/// MTU includes the fixed RTP header, but not the RTSP interleaved prefix.
pub fn payload_capacity(mtu: usize) -> usize {
    mtu.saturating_sub(RTP_HEADER_SIZE)
        .clamp(16, MAX_RTP_PAYLOAD)
}

pub fn rtp_timestamp(pts_ms: u64, clock_rate: u32) -> u32 {
    (u128::from(pts_ms) * u128::from(clock_rate) / 1000) as u32
}

/// RTP v2 header fields and either owned or borrowed payload. Timestamp is in RTP ticks.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct RtpPacket<P = Vec<u8>> {
    pub ssrc: u32,
    pub pt: u8,
    pub seq: u16,
    pub timestamp: u32,
    pub marker: bool,
    pub payload: P,
}

impl<P: AsRef<[u8]>> RtpPacket<P> {
    /// Reject packets that cannot be represented in the 16-bit RTSP interleaved length.
    pub fn new(
        ssrc: u32,
        pt: u8,
        seq: u16,
        timestamp: u32,
        marker: bool,
        payload: P,
    ) -> Option<Self> {
        if payload.as_ref().len() > MAX_RTP_PAYLOAD || pt > 127 {
            return None;
        }
        Some(Self {
            ssrc,
            pt,
            seq,
            timestamp,
            marker,
            payload,
        })
    }

    /// Serialize the fixed header and payload, without an RTSP interleaved prefix.
    pub fn to_bytes(&self) -> Vec<u8> {
        let payload = self.payload.as_ref();
        let mut out = Vec::with_capacity(RTP_HEADER_SIZE + payload.len());
        out.extend_from_slice(&[0x80, self.pt | (u8::from(self.marker) << 7)]);
        out.extend_from_slice(&self.seq.to_be_bytes());
        out.extend_from_slice(&self.timestamp.to_be_bytes());
        out.extend_from_slice(&self.ssrc.to_be_bytes());
        out.extend_from_slice(payload);
        out
    }

    pub(crate) fn key(&self) -> PacketKey {
        PacketKey {
            seq: self.seq,
            ssrc: self.ssrc,
            pt: self.pt,
            timestamp: self.timestamp,
        }
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) struct PacketKey {
    pub(crate) ssrc: u32,
    pub(crate) pt: u8,
    pub(crate) seq: u16,
    pub(crate) timestamp: u32,
}

impl PacketKey {
    pub(crate) fn follows(self, last: Self) -> bool {
        self.ssrc == last.ssrc && self.pt == last.pt && self.seq == last.seq.wrapping_add(1)
    }
    pub(crate) fn continues(self, last: Self) -> bool {
        self.follows(last) && self.timestamp == last.timestamp
    }
}

pub(crate) fn packetize(
    seq: &mut u16,
    ssrc: u32,
    pt: u8,
    timestamp: u32,
    marker: bool,
    payloads: impl IntoIterator<Item = Vec<u8>>,
) -> Vec<RtpPacket> {
    let mut packets = Vec::new();
    for payload in payloads {
        let Some(packet) = RtpPacket::new(
            ssrc,
            pt,
            seq.wrapping_add(packets.len() as u16),
            timestamp,
            false,
            payload,
        ) else {
            return Vec::new();
        };
        packets.push(packet);
    }
    if let Some(last) = packets.last_mut() {
        last.marker = marker;
        *seq = last.seq.wrapping_add(1);
    }
    packets
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn cpp_make_rtp_bounds_and_sequence() {
        let mut seq = u16::MAX;
        let packets = packetize(
            &mut seq,
            0x11223344,
            96,
            rtp_timestamp(100, 90_000),
            true,
            [vec![0x5a; 65523]],
        );
        let bytes = packets[0].to_bytes();
        assert_eq!(bytes.len(), 65535);
        assert_eq!(
            &bytes[..12],
            &[0x80, 0xe0, 0xff, 0xff, 0, 0, 0x23, 0x28, 0x11, 0x22, 0x33, 0x44]
        );
        for size in [65524, 65536] {
            assert!(packetize(&mut seq, 1, 96, 0, false, [vec![1], vec![0; size]]).is_empty());
        }
        assert_eq!(seq, 0);
        assert_eq!(payload_capacity(0), 16);
        assert_eq!(payload_capacity(8), 16);
        assert_eq!(payload_capacity(100000), 65523);
        assert_eq!(rtp_timestamp(u64::MAX, 90000), u32::MAX - 89);
    }

    #[test]
    fn cpp_frame_classification_and_prefixes() {
        for (codec, bytes, prefix, flags) in [
            (
                CodecId::H264,
                vec![0, 0, 1, 0x65, 0x88],
                3,
                [true, false, false, true],
            ),
            (
                CodecId::H264,
                vec![0x65, 1],
                0,
                [false, false, false, false],
            ),
            (CodecId::H264, vec![0x67], 0, [false, true, false, false]),
            (
                CodecId::H265,
                vec![0, 0, 0, 1, 0x26, 1, 0xaf],
                4,
                [true, false, false, true],
            ),
            (CodecId::H265, vec![0x50, 1], 0, [false, false, true, false]),
            (CodecId::H265, vec![0x40, 1], 0, [false, true, false, false]),
            (
                CodecId::Aac,
                vec![0xff, 0xf1, 1, 2, 3, 4, 5, 6],
                7,
                [false, false, false, true],
            ),
        ] {
            let frame = Frame::new(codec, bytes, 42);
            assert_eq!(frame.prefix_size, prefix);
            assert_eq!(
                [
                    frame.key_frame(),
                    frame.config_frame(),
                    frame.drop_able(),
                    frame.decode_able()
                ],
                flags
            );
            assert_eq!(frame.dts, 42);
        }
    }
}
