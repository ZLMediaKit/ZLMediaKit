//! RTCP 包解析。
//!
//! 对应 ZLMediaKit `src/Rtcp/Rtcp.h`（`#pragma pack(push, 1)`），覆盖：
//! - `RtcpHeader`：4 字节公共头
//! - `RtcpType`：所有 `RTCP_PT_MAP` 枚举值
//! - `RtcpPacket`：单包（header + raw body）
//! - `parse_compound`：复合 RTCP 包拆分（RFC 3550 §6.1）
//!
//! # 公共头布局
//! ```text
//!  0                   1                   2                   3
//!  0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
//! +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
//! |V=2|P|    RC   |   PT          |             length            |
//! +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
//! ```
//! length 字段为包总长度（含公共头）的 32-bit word 数减 1。

use crate::error::Error;
use alloc::vec::Vec;

pub(crate) const SR_BODY: usize = 24;
pub(crate) const RR_BODY: usize = 4;
pub(crate) const REPORT_BLOCK: usize = 24;

/// RTCP 包类型（`RTCP_PT_MAP` 对应值）。
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
#[repr(u8)]
pub enum RtcpType {
    /// Full INTRA-frame Request (FIR), RFC 2032
    Fir = 192,
    /// Negative ACK (NACK), RFC 2032
    Nack = 193,
    SmpteTc = 194,
    Ij = 195,
    /// Sender Report
    Sr = 200,
    /// Receiver Report
    Rr = 201,
    /// Source Description
    Sdes = 202,
    /// Goodbye
    Bye = 203,
    /// Application-defined
    App = 204,
    /// Generic RTP Feedback, RFC 4585
    Rtpfb = 205,
    /// Payload-specific Feedback, RFC 4585
    Psfb = 206,
    /// Extended Reports, RFC 3611
    Xr = 207,
    Avb = 208,
    Rsi = 209,
    Token = 210,
}

impl TryFrom<u8> for RtcpType {
    type Error = Error;
    fn try_from(v: u8) -> Result<Self, Error> {
        match v {
            192 => Ok(Self::Fir),
            193 => Ok(Self::Nack),
            194 => Ok(Self::SmpteTc),
            195 => Ok(Self::Ij),
            200 => Ok(Self::Sr),
            201 => Ok(Self::Rr),
            202 => Ok(Self::Sdes),
            203 => Ok(Self::Bye),
            204 => Ok(Self::App),
            205 => Ok(Self::Rtpfb),
            206 => Ok(Self::Psfb),
            207 => Ok(Self::Xr),
            208 => Ok(Self::Avb),
            209 => Ok(Self::Rsi),
            210 => Ok(Self::Token),
            other => Err(Error::UnknownRtcpType(other)),
        }
    }
}

/// RTCP 公共头（4 字节）。
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct RtcpHeader {
    pub version: u8,
    pub padding: bool,
    /// Reception Report Count，或 Feedback Message Type（FMT）。
    pub report_count: u8,
    pub packet_type: RtcpType,
    /// 包的完整字节长度（含本 4 字节头），由 length 字段换算：`(length + 1) * 4`。
    pub total_bytes: usize,
}

impl RtcpHeader {
    pub const SIZE: usize = 4;

    fn wire_size(data: &[u8]) -> Result<usize, Error> {
        if data.len() < Self::SIZE {
            return Err(Error::TooShort {
                need: Self::SIZE,
                got: data.len(),
            });
        }
        Ok((usize::from(u16::from_be_bytes([data[2], data[3]])) + 1) * 4)
    }

    pub fn parse(data: &[u8]) -> Result<Self, Error> {
        let total_bytes = Self::wire_size(data)?;
        let b0 = data[0];
        let version = (b0 >> 6) & 0x03;
        if version != 2 {
            return Err(Error::InvalidVersion(version));
        }
        Ok(RtcpHeader {
            version,
            padding: (b0 >> 5) & 1 != 0,
            report_count: b0 & 0x1F,
            packet_type: RtcpType::try_from(data[1])?,
            total_bytes,
        })
    }

    /// Frame a single in-place C++ packet. The host dispatches unsupported types,
    /// interprets padding per packet and can skip a bad body without losing the suffix.
    pub fn frame(data: &[u8], available: usize) -> Result<(usize, u8), Error> {
        let size = Self::wire_size(data)?;
        if size > available {
            return Err(Error::InvalidRtcpLength);
        }
        let count = data[0] & 0x1f;
        let count = match RtcpType::try_from(data[1]) {
            Ok(ty @ (RtcpType::Sr | RtcpType::Rr)) => {
                // An incomplete fixed header is rejected by the host's net2Host.
                report_count(ty, size - Self::SIZE, count).unwrap_or(count)
            }
            _ => count,
        };
        Ok((size, count))
    }
}

fn report_count(ty: RtcpType, body_len: usize, declared: u8) -> Option<u8> {
    let fixed = if ty == RtcpType::Sr { SR_BODY } else { RR_BODY };
    let available = body_len.checked_sub(fixed)? / REPORT_BLOCK;
    Some(usize::from(declared).min(available) as u8)
}

/// ZLMediaKit SdesChunk：每个 SSRC 后跟一个类型、长度和字节串。
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct SdesChunk<'a> {
    pub ssrc: u32,
    pub item_type: u8,
    pub text: &'a [u8],
}

impl<'a> SdesChunk<'a> {
    // 固定部分包括文本之后的 SDES_END，整个 chunk 按 32 位对齐。
    const MIN_SIZE: usize = 7;

    /// Report complete chunk offsets relative to the body. A partial fixed header
    /// shortens the list; a partial text invalidates it and returns its declared size.
    pub fn layout(body: &'a [u8], declared: u8, mut emit: impl FnMut(usize)) -> Result<u8, u8> {
        let mut remaining = body;
        for index in 0..declared {
            if remaining.len() < Self::MIN_SIZE {
                return Ok(index);
            }
            let offset = body.len() - remaining.len();
            let text_len = remaining[5];
            Self::read(&mut remaining).ok_or(text_len)?;
            emit(offset);
        }
        Ok(declared)
    }

    fn read(body: &mut &'a [u8]) -> Option<Self> {
        let text_len = *body.get(5)? as usize;
        let rest = body.get((Self::MIN_SIZE + text_len).next_multiple_of(4)..)?;
        let chunk = Self {
            ssrc: u32::from_be_bytes(body[..4].try_into().unwrap()),
            item_type: body[4],
            text: &body[6..6 + text_len],
        };
        *body = rest;
        Some(chunk)
    }
}

/// 一个 RTCP 包的解析结果：公共头 + 对原始缓冲区 body 部分的借用。
#[derive(Debug, Clone)]
pub struct RtcpPacket<'a> {
    pub header: RtcpHeader,
    /// 公共头之后的原始字节，不含 RTCP 填充。
    pub body: &'a [u8],
}

impl<'a> RtcpPacket<'a> {
    /// 按报文顺序读取 SDES，其他类型返回空迭代器。
    pub fn sdes_chunks(&self) -> impl Iterator<Item = SdesChunk<'a>> {
        let mut body = if self.header.packet_type == RtcpType::Sdes {
            self.body
        } else {
            &[]
        };
        (0..self.header.report_count).map_while(move |_| SdesChunk::read(&mut body))
    }

    /// 拆分复合 RTCP（RFC 3550 §6.1：多个 RTCP 包连续串联在同一 UDP 报文中）。
    ///
    /// 返回的每个 `RtcpPacket` 借用 `data` 中对应的子切片，零拷贝。
    pub fn parse_compound(mut data: &'a [u8]) -> Result<Vec<Self>, Error> {
        let mut packets = Vec::new();
        while !data.is_empty() {
            let mut header = RtcpHeader::parse(data)?;
            if data.len() < header.total_bytes {
                return Err(Error::InvalidRtcpLength);
            }
            let mut body = &data[RtcpHeader::SIZE..header.total_bytes];
            data = &data[header.total_bytes..];
            if header.padding {
                let pad = body.last().copied().unwrap_or(0) as usize;
                if !data.is_empty() || pad == 0 || pad > body.len() {
                    return Err(Error::InvalidPadding {
                        pad,
                        len: header.total_bytes,
                    });
                }
                body = &body[..body.len() - pad];
            }
            match header.packet_type {
                RtcpType::Rr | RtcpType::Sr => {
                    header.report_count =
                        report_count(header.packet_type, body.len(), header.report_count)
                            .ok_or(Error::InvalidRtcpLength)?;
                }
                RtcpType::Rtpfb | RtcpType::Psfb if body.len() < 8 => {
                    return Err(Error::InvalidRtcpLength)
                }
                RtcpType::Sdes => {
                    let Ok(count) = SdesChunk::layout(body, header.report_count, |_| {}) else {
                        continue;
                    };
                    header.report_count = count;
                }
                _ => {}
            }
            packets.push(RtcpPacket { body, header });
        }
        Ok(packets)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn make_rr(ssrc: u32) -> Vec<u8> {
        // RR with zero report blocks: length = (8/4 - 1) = 1
        vec![
            0x80, // V=2 P=0 RC=0
            201,  // PT=RR
            0x00,
            0x01, // length=1 → total=8 bytes
            (ssrc >> 24) as u8,
            (ssrc >> 16) as u8,
            (ssrc >> 8) as u8,
            ssrc as u8,
        ]
    }

    #[test]
    fn host_framing_keeps_prefix_and_uses_declared_size_even_with_padding() {
        let mut rr = make_rr(0x1234_5601);
        rr[0] = 0x63;
        rr.extend_from_slice(&[0x80, 0xff, 0, 0, 0x80, 200, 0, 6, 1]);
        assert_eq!(RtcpHeader::frame(&rr[..4], rr.len()), Ok((8, 0)));
        assert_eq!(RtcpHeader::frame(&rr[8..12], rr.len() - 8), Ok((4, 0)));
        assert_eq!(
            RtcpHeader::frame(&rr[12..16], rr.len() - 12),
            Err(Error::InvalidRtcpLength)
        );
        let mut sr = [0u8; 52];
        sr[..4].copy_from_slice(&[0x82, 200, 0, 12]);
        assert_eq!(RtcpHeader::frame(&sr[..4], sr.len()), Ok((52, 1)));
    }

    #[test]
    fn parses_rr_header() {
        let raw = make_rr(0xCAFEBABE);
        let pkts = RtcpPacket::parse_compound(&raw).unwrap();
        assert_eq!(pkts.len(), 1);
        assert_eq!(pkts[0].header.packet_type, RtcpType::Rr);
        assert_eq!(pkts[0].header.total_bytes, 8);
        assert_eq!(pkts[0].header.report_count, 0);
    }

    #[test]
    fn parses_compound_two_packets() {
        let mut raw = make_rr(1);
        raw.extend(make_rr(2));
        let pkts = RtcpPacket::parse_compound(&raw).unwrap();
        assert_eq!(pkts.len(), 2);
    }

    #[test]
    fn sdes_cpp_oversized_chunks_are_discarded() {
        // tests/test_rtcp_sdes_bounds.cpp：有固定头但文本越界时丢弃整个 SDES。
        let first = [0x81, 202, 0, 2, 0x11, 0x22, 0x33, 0x44, 1, 0xff, 0, 0];
        let second = [
            0x82, 202, 0, 4, 0x11, 0x22, 0x33, 0x44, 1, 0, 0, 0, 0x55, 0x66, 0x77, 0x88, 1, 0xff,
            0, 0,
        ];
        for invalid in [&first[..], &second[..]] {
            assert!(RtcpPacket::parse_compound(invalid).unwrap().is_empty());
            let mut compound = make_rr(1);
            compound.extend_from_slice(invalid);
            compound.extend(make_rr(2));
            let packets = RtcpPacket::parse_compound(&compound).unwrap();
            assert_eq!(packets.len(), 2);
            assert_eq!(packets[1].body, 2u32.to_be_bytes());
        }
    }

    #[test]
    fn sdes_cpp_truncated_chunk_header_corrects_count() {
        let wire = [0x81, 202, 0, 1, 0x11, 0x22, 0x33, 0x44];
        let packets = RtcpPacket::parse_compound(&wire).unwrap();
        assert_eq!(packets.len(), 1);
        assert_eq!(packets[0].header.packet_type, RtcpType::Sdes);
        assert_eq!(packets[0].header.report_count, 0);
        assert_eq!(packets[0].sdes_chunks().count(), 0);
    }

    #[test]
    fn sdes_cpp_valid_chunk_and_multiple_chunks() {
        let single = [0x81, 202, 0, 2, 0x11, 0x22, 0x33, 0x44, 1, 1, b'a', 0];
        let packets = RtcpPacket::parse_compound(&single).unwrap();
        assert_eq!(packets.len(), 1);
        assert_eq!(packets[0].header.report_count, 1);
        assert!(packets[0].sdes_chunks().eq([SdesChunk {
            ssrc: 0x1122_3344,
            item_type: 1,
            text: b"a",
        }]));
        let multiple = [
            0x82, 202, 0, 4, 0x11, 0x22, 0x33, 0x44, 1, 0, 0, 0, 0x55, 0x66, 0x77, 0x88, 1, 1,
            b'b', 0,
        ];
        let packets = RtcpPacket::parse_compound(&multiple).unwrap();
        assert_eq!(packets.len(), 1);
        assert_eq!(packets[0].header.report_count, 2);
        assert!(packets[0].sdes_chunks().eq([
            SdesChunk {
                ssrc: 0x1122_3344,
                item_type: 1,
                text: b""
            },
            SdesChunk {
                ssrc: 0x5566_7788,
                item_type: 1,
                text: b"b"
            },
        ]));
    }

    #[test]
    fn corrects_report_count_only_for_complete_declared_blocks() {
        for (ty, fixed_words) in [(200, 6), (201, 1)] {
            let mut wire = vec![0x82, ty, 0, fixed_words + 7];
            wire.resize((fixed_words as usize + 8) * 4, 0);
            let packets = RtcpPacket::parse_compound(&wire).unwrap();
            assert_eq!(packets[0].header.report_count, 1);
            wire[0] = 0x80;
            let packets = RtcpPacket::parse_compound(&wire).unwrap();
            assert_eq!(packets[0].header.report_count, 0);
            wire[3] = fixed_words - 1;
            assert!(matches!(
                RtcpPacket::parse_compound(&wire[..fixed_words as usize * 4]),
                Err(Error::InvalidRtcpLength)
            ));
        }
    }

    #[test]
    fn padding_is_only_allowed_on_the_last_packet_and_excluded_from_body() {
        let mut padded = [
            0xa1, 201, 0, 7, 0, 0, 0, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
            0, 0, 0, 0, 24,
        ];
        let mut wire = make_rr(1);
        wire.extend(padded);
        let packets = RtcpPacket::parse_compound(&wire).unwrap();
        assert_eq!(packets[1].header.total_bytes, 32);
        assert!(packets[1].header.padding);
        assert_eq!(packets[1].header.report_count, 0);
        assert_eq!(packets[1].body, 2u32.to_be_bytes());
        wire.extend(make_rr(3));
        assert!(matches!(
            RtcpPacket::parse_compound(&wire),
            Err(Error::InvalidPadding { .. })
        ));
        for pad in [0, 29] {
            padded[31] = pad;
            assert!(matches!(
                RtcpPacket::parse_compound(&padded),
                Err(Error::InvalidPadding { .. })
            ));
        }
        assert!(RtcpPacket::parse_compound(&[0xa0, 201, 0, 0]).is_err());
    }

    #[test]
    fn rejects_length_overflow() {
        let mut raw = make_rr(1);
        raw[3] = 0xFF; // length → 255 → total_bytes = 1024, far exceeds raw.len()
        assert!(matches!(
            RtcpPacket::parse_compound(&raw),
            Err(Error::InvalidRtcpLength)
        ));
    }

    #[test]
    fn rejects_unknown_pt() {
        let mut raw = make_rr(1);
        raw[1] = 100; // 未定义的 PT
        assert!(matches!(
            RtcpPacket::parse_compound(&raw),
            Err(Error::UnknownRtcpType(100))
        ));
    }
}
