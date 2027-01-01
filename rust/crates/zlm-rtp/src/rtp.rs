//! RTP 包解析。
//!
//! 对应 ZLMediaKit `src/Rtsp/Rtsp.h` 中的 `RtpHeader`（`#pragma pack(push, 1)`），
//! 以及 `src/Rtsp/RtpReceiver.h` 中 `RtpPacket` 的 payload 访问逻辑。
//!
//! # 二进制布局（RFC 3550 §5.1）
//! ```text
//!  0                   1                   2                   3
//!  0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
//! +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
//! |V=2|P|X|  CC   |M|     PT      |       sequence number         |
//! +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
//! |                           timestamp                           |
//! +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
//! |           synchronization source (SSRC) identifier           |
//! +=+=+=+=+=+=+=+=+=+=+=+=+=+=+=+=+=+=+=+=+=+=+=+=+=+=+=+=+=+=+=+=+
//! |            contributing source (CSRC) identifiers            |
//! |                             ....                              |
//! +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
//! ```

use crate::error::Error;

/// 固定头最小字节数（无 CSRC、无扩展）。
pub const RTP_HEADER_MIN: usize = 12;

/// RTP 固定头字段。
///
/// 仅保留字段值，不持有原始字节；通过 [`RtpPacket`] 访问 payload。
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct RtpHeader {
    /// 版本号，始终为 2。
    pub version: u8,
    /// 末尾存在填充字节。
    pub padding: bool,
    /// 存在扩展头。
    pub extension: bool,
    /// CSRC 数量（0–15）。
    pub csrc_count: u8,
    /// 标记位，含义由 profile 决定（如视频帧结束）。
    pub marker: bool,
    /// 负载类型（0–127）。
    pub payload_type: u8,
    /// 包序列号，循环于 0–65535。
    pub sequence: u16,
    /// 采样时钟时间戳，网络字节序解码后为主机序。
    pub timestamp: u32,
    /// 同步源标识符。
    pub ssrc: u32,
}

impl RtpHeader {
    /// 从字节切片解析固定头。不校验 payload 长度。
    pub fn parse(data: &[u8]) -> Result<Self, Error> {
        if data.len() < RTP_HEADER_MIN {
            return Err(Error::TooShort {
                need: RTP_HEADER_MIN,
                got: data.len(),
            });
        }
        let b0 = data[0];
        let version = (b0 >> 6) & 0x03;
        if version != 2 {
            return Err(Error::InvalidVersion(version));
        }
        Ok(RtpHeader {
            version,
            padding: (b0 >> 5) & 1 != 0,
            extension: (b0 >> 4) & 1 != 0,
            csrc_count: b0 & 0x0F,
            marker: (data[1] >> 7) & 1 != 0,
            payload_type: data[1] & 0x7F,
            sequence: u16::from_be_bytes([data[2], data[3]]),
            timestamp: u32::from_be_bytes([data[4], data[5], data[6], data[7]]),
            ssrc: u32::from_be_bytes([data[8], data[9], data[10], data[11]]),
        })
    }

    /// 固定头 + CSRC 列表的总字节数（即 payload 前的偏移起点）。
    #[inline]
    pub fn base_size(&self) -> usize {
        RTP_HEADER_MIN + self.csrc_count as usize * 4
    }
}

/// 一个完整的 RTP 包，携带对原始缓冲区的借用切片。
///
/// 与 ZLMediaKit `RtpPacket` 对齐：`payload()` 返回跳过 CSRC + 扩展头并去掉
/// 填充后的有效负载范围；对外暴露的是引用，不做额外拷贝。
#[derive(Debug, Clone)]
pub struct RtpPacket<'a> {
    pub header: RtpHeader,
    /// CSRC 原始网络序字节，按主机序读取使用 csrc()。
    pub csrcs: &'a [u8],
    /// 扩展头原始字节（4 字节 profile+length 之后的数据部分）。空切片表示无扩展。
    pub ext_data: &'a [u8],
    /// 有效负载（已去掉末尾 padding）。
    pub payload: &'a [u8],
}

/// 跨线程或跨回调保存已解析的数据，不保留输入缓冲区的借用。
#[derive(Debug, Clone)]
pub struct RtpPacketOwned {
    header: RtpHeader,
    csrcs: alloc::boxed::Box<[u8]>,
    ext_data: alloc::boxed::Box<[u8]>,
    payload: alloc::boxed::Box<[u8]>,
}

impl From<RtpPacket<'_>> for RtpPacketOwned {
    fn from(packet: RtpPacket<'_>) -> Self {
        Self {
            header: packet.header,
            csrcs: packet.csrcs.into(),
            ext_data: packet.ext_data.into(),
            payload: packet.payload.into(),
        }
    }
}

impl RtpPacketOwned {
    pub fn as_packet(&self) -> RtpPacket<'_> {
        RtpPacket {
            header: self.header.clone(),
            csrcs: &self.csrcs,
            ext_data: &self.ext_data,
            payload: &self.payload,
        }
    }
}

impl<'a> RtpPacket<'a> {
    /// 解析完整 RTP 包字节切片。
    ///
    /// RTP-over-TCP 的 4 字节帧头由调用方在解析前剥离。
    pub fn parse(raw: &'a [u8]) -> Result<Self, Error> {
        let header = RtpHeader::parse(raw)?;
        let base = header.base_size();

        if raw.len() < base {
            return Err(Error::TooShort {
                need: base,
                got: raw.len(),
            });
        }
        let csrcs = &raw[RTP_HEADER_MIN..base];

        // 扩展头
        let (ext_data, payload_start) = if header.extension {
            if raw.len() < base + 4 {
                return Err(Error::TooShort {
                    need: base + 4,
                    got: raw.len(),
                });
            }
            // 扩展头长度字段：32-bit word 数（不含 4 字节 profile+length 本身）
            let ext_words = u16::from_be_bytes([raw[base + 2], raw[base + 3]]) as usize;
            let ext_body_len = ext_words * 4;
            let ext_end = base + 4 + ext_body_len;
            if raw.len() < ext_end {
                return Err(Error::TooShort {
                    need: ext_end,
                    got: raw.len(),
                });
            }
            (&raw[base + 4..ext_end], ext_end)
        } else {
            (&raw[0..0], base)
        };

        // 末尾 padding
        let payload_end = if header.padding {
            if raw.len() <= payload_start {
                return Err(Error::TooShort {
                    need: payload_start + 1,
                    got: raw.len(),
                });
            }
            let pad = raw[raw.len() - 1] as usize;
            if pad == 0 || pad > raw.len() - payload_start {
                return Err(Error::InvalidPadding {
                    pad,
                    len: raw.len(),
                });
            }
            raw.len() - pad
        } else {
            raw.len()
        };

        Ok(RtpPacket {
            header,
            csrcs,
            ext_data,
            payload: &raw[payload_start..payload_end],
        })
    }

    /// 返回第 `i` 个 CSRC（主机字节序）。越界 panic，仅供调试；正常路径直接索引 `csrcs`。
    pub fn csrc(&self, i: usize) -> u32 {
        let off = i * 4;
        u32::from_be_bytes(self.csrcs[off..off + 4].try_into().unwrap())
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use alloc::vec::Vec;

    fn make_rtp(seq: u16, ts: u32, ssrc: u32, payload: &[u8]) -> Vec<u8> {
        let mut pkt = vec![
            0x80, // V=2 P=0 X=0 CC=0
            0x60, // M=0 PT=96
            (seq >> 8) as u8,
            seq as u8,
            (ts >> 24) as u8,
            (ts >> 16) as u8,
            (ts >> 8) as u8,
            ts as u8,
            (ssrc >> 24) as u8,
            (ssrc >> 16) as u8,
            (ssrc >> 8) as u8,
            ssrc as u8,
        ];
        pkt.extend_from_slice(payload);
        pkt
    }

    #[test]
    fn csrc_extension_and_padding_share_the_input() {
        let mut raw = make_rtp(65535, 123, 456, &[]);
        raw[0] = 0xb1;
        raw[1] = 0xe0;
        raw.extend_from_slice(&[1, 2, 3, 4, 0xbe, 0xde, 0, 1, 5, 6, 7, 8, 9, 0, 2]);
        let packet = RtpPacket::parse(&raw).unwrap();
        assert_eq!(packet.csrc(0), 0x01020304);
        assert_eq!(packet.ext_data, [5, 6, 7, 8]);
        assert_eq!(packet.payload, [9]);
        assert_eq!(packet.payload.as_ptr(), raw[24..].as_ptr());
        assert!(packet.header.marker);
        for end in 0..=24 {
            assert!(RtpPacket::parse(&raw[..end]).is_err());
        }
        for pad in [0, 4, 255] {
            raw[26] = pad;
            assert!(matches!(
                RtpPacket::parse(&raw),
                Err(Error::InvalidPadding { .. })
            ));
        }
    }

    #[test]
    fn owned_packet_outlives_the_receive_buffer() {
        let mut bytes = make_rtp(65535, 123, 456, &[]);
        bytes[0] = 0xb1;
        bytes.extend_from_slice(&[1, 2, 3, 4, 0xbe, 0xde, 0, 1, 5, 6, 7, 8, 9, 0, 2]);
        let owned = RtpPacketOwned::from(RtpPacket::parse(&bytes).unwrap());
        drop(bytes);
        std::thread::spawn(move || {
            let packet = owned.as_packet();
            assert_eq!(packet.header.sequence, 65535);
            assert_eq!(packet.csrc(0), 0x01020304);
            assert_eq!(packet.ext_data, [5, 6, 7, 8]);
            assert_eq!(packet.payload, [9]);
        })
        .join()
        .unwrap();
    }

    #[test]
    fn parses_basic_packet() {
        let raw = make_rtp(1, 90000, 0xDEADBEEF, b"hello");
        let pkt = RtpPacket::parse(&raw).unwrap();
        assert_eq!(pkt.header.version, 2);
        assert_eq!(pkt.header.payload_type, 96);
        assert_eq!(pkt.header.sequence, 1);
        assert_eq!(pkt.header.timestamp, 90000);
        assert_eq!(pkt.header.ssrc, 0xDEADBEEF);
        assert_eq!(pkt.payload, b"hello");
    }

    #[test]
    fn rejects_bad_version() {
        let mut raw = make_rtp(1, 0, 1, b"x");
        raw[0] = (raw[0] & 0x3F) | (1 << 6); // V=1
        assert!(matches!(
            RtpPacket::parse(&raw),
            Err(Error::InvalidVersion(1))
        ));
    }

    #[test]
    fn rejects_too_short() {
        let raw = [0x80u8; 11]; // one byte short
        assert!(matches!(
            RtpPacket::parse(&raw),
            Err(Error::TooShort { need: 12, got: 11 })
        ));
    }

    #[test]
    fn parses_padding() {
        // payload="AB" + padding=[0x00, 0x03] → pad=3, payload="AB"[0..0]? No:
        // RFC: last octet = number of pad bytes INCLUDING itself.
        // 所以 payload="AB" + [0x00, 0x00, 0x03] → pad=3, payload_end = len-3
        let mut raw = make_rtp(2, 0, 1, b"AB\x00\x00\x03");
        raw[0] |= 0x20; // P=1（bit5 在 byte0，不是 byte1）
        let pkt = RtpPacket::parse(&raw).unwrap();
        assert_eq!(pkt.payload, b"AB");
    }
}
