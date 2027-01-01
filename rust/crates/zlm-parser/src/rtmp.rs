//! Stateful RTMP chunk headers (RtmpProtocol::handle_rtmpChunk). No handshake or message buffering.

use alloc::collections::BTreeMap;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum RtmpError {
    TooShort,
    MissingPreviousHeader,
    MessageInProgress,
    InvalidChunkSize,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct RtmpHeader {
    pub fmt: u8,
    pub chunk_id: u32,
    /// Absolute timestamp after applying the delta, modulo 2^32.
    pub time_stamp: u32,
    /// Original 24-bit field, inherited on fmt 3.
    pub ts_field: u32,
    pub extended_timestamp: Option<u32>,
    pub body_size: u32,
    pub type_id: u8,
    pub stream_index: u32,
    pub is_continuation: bool,
    pub header_len: usize,
    pub payload_len: usize,
}

/// Fields present on the wire, before inheriting the previous chunk stream context.
/// The extended timestamp follows these fields, including on a fmt 3 continuation.
#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
pub struct WireHeader {
    pub fmt: u8,
    pub chunk_id: u32,
    pub header_len: usize,
    pub ts_field: u32,
    pub body_size: u32,
    pub type_id: u8,
    pub stream_index: u32,
}

pub fn parse_wire_header(input: &[u8]) -> Result<WireHeader, RtmpError> {
    let first = *input.first().ok_or(RtmpError::TooShort)?;
    let fmt = first >> 6;
    let (chunk_id, basic_len) = match first & 0x3f {
        0 => (64 + u32::from(*input.get(1).ok_or(RtmpError::TooShort)?), 2),
        1 => {
            let id = input[1..].first_chunk().ok_or(RtmpError::TooShort)?;
            (64 + u32::from(u16::from_le_bytes(*id)), 3)
        }
        id => (u32::from(id), 1),
    };
    let header_len = basic_len + [11, 7, 3, 0][fmt as usize];
    let fields = input
        .get(basic_len..header_len)
        .ok_or(RtmpError::TooShort)?;
    let mut header = WireHeader {
        fmt,
        chunk_id,
        header_len,
        ..WireHeader::default()
    };
    if fmt <= 2 {
        header.ts_field = u32::from_be_bytes([0, fields[0], fields[1], fields[2]]);
    }
    if fmt <= 1 {
        header.body_size = u32::from_be_bytes([0, fields[3], fields[4], fields[5]]);
        header.type_id = fields[6];
    }
    if fmt == 0 {
        header.stream_index = u32::from_le_bytes([fields[7], fields[8], fields[9], fields[10]]);
    }
    Ok(header)
}

pub fn extended_timestamp(input: &[u8]) -> Result<u32, RtmpError> {
    Ok(u32::from_be_bytes(
        *input.first_chunk().ok_or(RtmpError::TooShort)?,
    ))
}

#[derive(Clone, Copy, Default)]
struct Stream {
    time_stamp: u32,
    ts_field: u32,
    body_size: u32,
    type_id: u8,
    stream_index: u32,
    remaining: usize,
}

pub struct RtmpChunkParser {
    streams: BTreeMap<u32, Stream>,
    chunk_size: usize,
}

impl Default for RtmpChunkParser {
    fn default() -> Self {
        Self {
            streams: BTreeMap::new(),
            chunk_size: 128,
        }
    }
}

impl RtmpChunkParser {
    pub fn new() -> Self {
        Self::default()
    }

    /// Apply a reassembled Set Chunk Size message before parsing the next chunk.
    pub fn set_chunk_size(&mut self, size: u32) -> Result<(), RtmpError> {
        if size == 0 || size > 0x7fff_ffff {
            return Err(RtmpError::InvalidChunkSize);
        }
        self.chunk_size = size as usize;
        Ok(())
    }

    /// Advance by one header. The caller must then consume payload_len bytes separately.
    pub fn parse_header(&mut self, input: &[u8]) -> Result<RtmpHeader, RtmpError> {
        self.parse(input, false)
    }

    /// Borrow one payload; a partial header or payload leaves all stream state untouched.
    pub fn parse_chunk<'a>(
        &mut self,
        input: &'a [u8],
    ) -> Result<(RtmpHeader, &'a [u8]), RtmpError> {
        let header = self.parse(input, true)?;
        let start = header.header_len;
        Ok((header, &input[start..start + header.payload_len]))
    }

    fn parse(&mut self, input: &[u8], require_payload: bool) -> Result<RtmpHeader, RtmpError> {
        let wire = parse_wire_header(input)?;
        let WireHeader {
            fmt,
            chunk_id,
            mut header_len,
            ..
        } = wire;
        let mut stream = match self.streams.get(&chunk_id) {
            Some(previous) => *previous,
            None if fmt == 0 => Stream::default(),
            None => return Err(RtmpError::MissingPreviousHeader),
        };
        let is_continuation = stream.remaining != 0;
        if is_continuation && fmt != 3 {
            return Err(RtmpError::MessageInProgress);
        }
        if fmt <= 2 {
            stream.ts_field = wire.ts_field;
        }
        if fmt <= 1 {
            stream.body_size = wire.body_size;
            stream.type_id = wire.type_id;
        }
        if fmt == 0 {
            stream.stream_index = wire.stream_index;
        }
        // A fmt 3 chunk repeats the extension whenever the inherited field was the sentinel.
        let extended_timestamp = if stream.ts_field == 0xff_ffff {
            let timestamp = extended_timestamp(&input[header_len..])?;
            header_len += 4;
            Some(timestamp)
        } else {
            None
        };
        if !is_continuation {
            let stamp = extended_timestamp.unwrap_or(stream.ts_field);
            stream.time_stamp = if fmt == 0 {
                stamp
            } else {
                stream.time_stamp.wrapping_add(stamp)
            };
            stream.remaining = stream.body_size as usize;
        }
        let payload_len = stream.remaining.min(self.chunk_size);
        if require_payload && input.len() < header_len + payload_len {
            return Err(RtmpError::TooShort);
        }
        stream.remaining -= payload_len;
        self.streams.insert(chunk_id, stream);
        Ok(RtmpHeader {
            fmt,
            chunk_id,
            time_stamp: stream.time_stamp,
            ts_field: stream.ts_field,
            extended_timestamp,
            body_size: stream.body_size,
            type_id: stream.type_id,
            stream_index: stream.stream_index,
            is_continuation,
            header_len,
            payload_len,
        })
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn cpp_audio_packets_and_all_header_formats() {
        // Opus payloads/timestamps from tests/test_rtmp_audio_bounds.cpp; CHUNK_AUDIO,
        // MSG_AUDIO and STREAM_MEDIA follow FlvSplitter::onRecvContent and Rtmp.h.
        let mut parser = RtmpChunkParser::new();
        let (a, audio) = parser
            .parse_chunk(b"\x06\0\0\x64\0\0\x0a\x08\x01\0\0\0\x91Opushello")
            .unwrap();
        assert_eq!(audio, b"\x91Opushello");
        assert_eq!(
            a,
            RtmpHeader {
                fmt: 0,
                chunk_id: 6,
                time_stamp: 100,
                ts_field: 100,
                extended_timestamp: None,
                body_size: 10,
                type_id: 8,
                stream_index: 1,
                is_continuation: false,
                header_len: 12,
                payload_len: 10,
            }
        );
        let (b, audio) = parser
            .parse_chunk(b"\x46\0\0\x11\0\0\x06\x08\xd0world")
            .unwrap();
        assert_eq!(audio, b"\xd0world");
        assert_eq!(
            b,
            RtmpHeader {
                fmt: 1,
                time_stamp: 117,
                ts_field: 17,
                body_size: 6,
                header_len: 8,
                payload_len: 6,
                ..a
            }
        );
        let c = parser.parse_header(&[0x86, 0, 0, 20]).unwrap();
        assert_eq!(
            c,
            RtmpHeader {
                fmt: 2,
                time_stamp: 137,
                ts_field: 20,
                header_len: 4,
                ..b
            }
        );
        let d = parser.parse_header(&[0xc6]).unwrap();
        assert_eq!(
            d,
            RtmpHeader {
                fmt: 3,
                time_stamp: 157,
                header_len: 1,
                ..c
            }
        );
    }

    #[test]
    fn extended_basic_header_and_little_endian_stream_id() {
        for (basic, id) in [
            (&[0, 0][..], 64),
            (&[0, 255], 319),
            (&[1, 1, 2], 577),
            (&[1, 255, 255], 65599),
        ] {
            let mut parser = RtmpChunkParser::new();
            let raw = [basic, &[1, 2, 3, 0x01, 2, 3, 9, 4, 3, 2, 1]].concat();
            for n in 0..raw.len() {
                assert_eq!(parser.parse_header(&raw[..n]), Err(RtmpError::TooShort));
            }
            let h = parser.parse_header(&raw).unwrap();
            assert_eq!((h.chunk_id, h.header_len), (id, raw.len()));
            assert_eq!(
                (h.time_stamp, h.body_size, h.type_id, h.stream_index),
                (0x010203, 0x010203, 9, 0x01020304)
            );
            assert_eq!(h.payload_len, 128);
        }
    }

    #[test]
    fn interleaved_continuations_and_retries() {
        let mut parser = RtmpChunkParser::new();
        parser.set_chunk_size(2).unwrap();
        let start = b"\x07\xff\xff\xff\0\0\x05\x09\x01\0\0\0\x01\x23\x45\x67ab";
        for n in 0..start.len() {
            assert_eq!(parser.parse_chunk(&start[..n]), Err(RtmpError::TooShort));
        }
        let (a, data) = parser.parse_chunk(start).unwrap();
        assert_eq!(data, b"ab");
        assert_eq!(
            (a.time_stamp, a.header_len, a.extended_timestamp),
            (0x01234567, 16, Some(0x01234567))
        );
        parser
            .parse_chunk(b"\x06\0\0\x64\0\0\x01\x08\x02\0\0\0x")
            .unwrap();
        let middle = b"\xc7\x01\x23\x45\x67cd";
        for n in 0..middle.len() {
            assert_eq!(parser.parse_chunk(&middle[..n]), Err(RtmpError::TooShort));
        }
        let (b, data) = parser.parse_chunk(middle).unwrap();
        assert_eq!(
            (b.is_continuation, b.header_len, b.time_stamp),
            (true, 5, a.time_stamp)
        );
        assert_eq!(data, b"cd");
        let (c, data) = parser.parse_chunk(b"\xc7\x01\x23\x45\x67eextra").unwrap();
        assert_eq!(data, b"e");
        assert_eq!(
            (c.is_continuation, c.payload_len, c.time_stamp),
            (true, 1, a.time_stamp)
        );
        let (d, _) = parser.parse_chunk(b"\xc7\x01\x23\x45\x67fg").unwrap();
        assert!(!d.is_continuation);
        assert_eq!(d.time_stamp, 2 * a.time_stamp);
        let audio = parser.parse_header(&[0x86, 0, 0, 17]).unwrap();
        assert_eq!(
            (audio.stream_index, audio.time_stamp, audio.type_id),
            (2, 117, 8)
        );
    }

    #[test]
    fn extended_delta_wrap_and_new_message() {
        let mut parser = RtmpChunkParser::new();
        parser
            .parse_header(&[6, 255, 255, 255, 0, 0, 1, 8, 1, 0, 0, 0, 255, 255, 255, 255])
            .unwrap();
        let one = [0x46, 255, 255, 255, 0, 0, 1, 8, 1, 0, 0, 0];
        for n in 0..one.len() {
            assert_eq!(parser.parse_header(&one[..n]), Err(RtmpError::TooShort));
        }
        let b = parser.parse_header(&one).unwrap();
        assert_eq!((b.time_stamp, b.header_len), (0x00ff_ffff, 12));
        let c = parser
            .parse_header(&[0x86, 255, 255, 255, 1, 0, 0, 1])
            .unwrap();
        assert_eq!((c.time_stamp, c.header_len), (0x0200_0000, 8));
        let d = parser.parse_header(&[0xc6, 1, 0, 0, 1]).unwrap();
        assert_eq!((d.time_stamp, d.header_len), (0x0300_0001, 5));
        let e = parser.parse_header(&[0x86, 0, 0, 1]).unwrap();
        assert_eq!(e.extended_timestamp, None);
        assert_eq!(
            parser.parse_header(&[0xc6]).unwrap().time_stamp,
            0x0300_0003
        );
    }

    #[test]
    fn missing_context_and_incomplete_message() {
        let mut parser = RtmpChunkParser::new();
        for raw in [&[0x46, 0, 0, 1, 0, 0, 0, 8][..], &[0x86, 0, 0, 1], &[0xc6]] {
            assert_eq!(
                parser.parse_header(raw),
                Err(RtmpError::MissingPreviousHeader)
            );
        }
        for size in [0, 0x8000_0000] {
            assert_eq!(
                parser.set_chunk_size(size),
                Err(RtmpError::InvalidChunkSize)
            );
        }
        parser
            .parse_header(&[6, 0, 0, 1, 0, 0, 129, 8, 1, 0, 0, 0])
            .unwrap();
        assert_eq!(
            parser.parse_header(&[0x86, 0, 0, 1]),
            Err(RtmpError::MessageInProgress)
        );
        let h = parser.parse_header(&[0xc6]).unwrap();
        assert!(h.is_continuation);
        assert_eq!(h.payload_len, 1);
    }
}
