//! RTCP FCI（Feedback Control Information）编解码。
//!
//! 对应 ZLMediaKit `src/Rtcp/RtcpFCI.h/.cpp`：PLI / SLI / FIR / NACK / REMB。

use crate::error::Error;
use crate::rtcp::RtcpType;
use alloc::vec::Vec;

pub const FCI_SLI_SIZE: usize = 4;
pub const FCI_FIR_SIZE: usize = 8;
pub const FCI_NACK_SIZE: usize = 4;
/// REMB FCI 最小长度：4 字节标识 + 1 字节 SSRC 数 + 3 字节码率 + 至少 1 个 SSRC。
pub const FCI_REMB_MIN_SIZE: usize = 12;
/// REMB 唯一标识符，ASCII "REMB"。
pub const FCI_REMB_ID: [u8; 4] = *b"REMB";

/// Picture Loss Indication（PSFB FMT=1）：FCI 为空，两个 SSRC 在反馈头中。
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct Pli;

impl Pli {
    pub fn encode() -> Self {
        Self
    }

    pub fn parse(fci: &[u8]) -> Result<Self, Error> {
        if !fci.is_empty() {
            return Err(Error::InvalidRtcpLength);
        }
        Ok(Self)
    }

    pub fn to_bytes(&self) -> [u8; 0] {
        []
    }

    pub fn to_packet(&self, sender_ssrc: u32, media_ssrc: u32) -> [u8; 12] {
        let mut packet = [0; 12];
        packet[..4].copy_from_slice(&[0x81, RtcpType::Psfb as u8, 0, 2]);
        packet[4..8].copy_from_slice(&sender_ssrc.to_be_bytes());
        packet[8..].copy_from_slice(&media_ssrc.to_be_bytes());
        packet
    }
}

/// FCI_SLI（RFC 4585 §6.3.2）：first(13) / number(13) / picture_id(6)，4 字节大端打包。
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct Sli {
    /// 出错宏块起始序号（前导零计数）。
    pub first: u16,
    /// 出错宏块数量。
    pub number: u16,
    /// 6 bit 图片标识。
    pub picture_id: u8,
}

impl Sli {
    pub fn encode(first: u16, number: u16, picture_id: u8) -> Self {
        let first = first & 0x1FFF;
        let number = number & 0x1FFF;
        let picture_id = picture_id & 0x3F;
        Sli {
            first,
            number,
            picture_id,
        }
    }

    /// 从 4 字节 FCI 解析（大端）。
    pub fn parse(fci: &[u8]) -> Result<Self, Error> {
        if fci.len() < FCI_SLI_SIZE {
            return Err(Error::TooShort {
                need: FCI_SLI_SIZE,
                got: fci.len(),
            });
        }
        let bits = u32::from_be_bytes(fci[0..4].try_into().unwrap());
        Ok(Sli {
            first: ((bits >> 19) & 0x1FFF) as u16,
            number: ((bits >> 6) & 0x1FFF) as u16,
            picture_id: (bits & 0x3F) as u8,
        })
    }

    pub fn to_bytes(&self) -> [u8; FCI_SLI_SIZE] {
        let bits = ((self.first as u32) << 19)
            | ((self.number as u32) << 6)
            | (self.picture_id as u32 & 0x3F);
        bits.to_be_bytes()
    }
}

/// FCI_FIR（RFC 5104 §4.3.1）：ssrc(4) + seq_number(1) + reserved(3)。
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct Fir {
    pub ssrc: u32,
    pub seq_number: u8,
    pub reserved: u32,
}

impl Fir {
    pub fn encode(ssrc: u32, seq_number: u8, reserved: u32) -> Self {
        Fir {
            ssrc,
            seq_number,
            reserved: reserved & 0x00FF_FFFF,
        }
    }

    pub fn parse(fci: &[u8]) -> Result<Self, Error> {
        if fci.len() < FCI_FIR_SIZE {
            return Err(Error::TooShort {
                need: FCI_FIR_SIZE,
                got: fci.len(),
            });
        }
        Ok(Fir {
            ssrc: u32::from_be_bytes(fci[0..4].try_into().unwrap()),
            seq_number: fci[4],
            reserved: u32::from_be_bytes([0, fci[5], fci[6], fci[7]]),
        })
    }

    pub fn reserved_bytes(reserved: u32) -> [u8; 3] {
        let [_, high, middle, low] = reserved.to_be_bytes();
        [high, middle, low]
    }

    pub fn to_bytes(&self) -> [u8; FCI_FIR_SIZE] {
        let mut out = [0u8; FCI_FIR_SIZE];
        out[0..4].copy_from_slice(&self.ssrc.to_be_bytes());
        out[4] = self.seq_number;
        out[5..].copy_from_slice(&Self::reserved_bytes(self.reserved));
        out
    }
}

/// FCI_NACK（RFC 4585 §6.2.1）：pid(2) + blp(2)，均大端。
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct Nack {
    /// 第一个丢失 RTP 包的序号。
    pub pid: u16,
    /// 丢失位图：bit i 置位表示 pid+i+1 也丢失。
    pub blp: u16,
}

impl Nack {
    pub const SIZE: usize = FCI_NACK_SIZE;

    pub fn encode(pid: u16, blp: u16) -> Self {
        Nack { pid, blp }
    }

    /// The host keeps the implicit PID separate from the following 16 losses.
    pub fn pack_blp(flags: &[u8; 16]) -> u16 {
        flags
            .iter()
            .rev()
            .fold(0, |bits, &flag| (bits << 1) | u16::from(flag != 0))
    }

    pub fn loss_flags(blp: u16) -> [u8; 17] {
        let mask = (u32::from(blp) << 1) | 1;
        core::array::from_fn(|i| ((mask >> i) & 1) as u8)
    }

    pub fn parse(fci: &[u8]) -> Result<Self, Error> {
        if fci.len() < Self::SIZE {
            return Err(Error::TooShort {
                need: Self::SIZE,
                got: fci.len(),
            });
        }
        Ok(Nack {
            pid: u16::from_be_bytes(fci[0..2].try_into().unwrap()),
            blp: u16::from_be_bytes(fci[2..4].try_into().unwrap()),
        })
    }

    pub fn to_bytes(&self) -> [u8; Self::SIZE] {
        let mut out = [0u8; Self::SIZE];
        out[0..2].copy_from_slice(&self.pid.to_be_bytes());
        out[2..4].copy_from_slice(&self.blp.to_be_bytes());
        out
    }

    /// 展开为完整丢失序号列表：pid，以及 blp 置位位对应的 pid+i+1（i∈[0,16)）。
    /// 序列号回绕由 `wrapping_add` 处理。
    pub fn lost_seqs(&self) -> Vec<u16> {
        let mut out = vec![self.pid];
        for i in 0..16 {
            if self.blp >> i & 1 == 1 {
                out.push(self.pid.wrapping_add(i as u16 + 1));
            }
        }
        out
    }

    /// 由一组丢失序号构建尽可能少且尽量连续的 NACK 列表。
    /// 每个 NACK 覆盖 pid 与 pid+1..=pid+16 的窗口；无法覆盖的后续序号开新窗口。
    pub fn from_lost_seqs(lost: &[u16]) -> Vec<Nack> {
        let mut out = Vec::new();
        for &seq in lost {
            let covered = out.iter().any(|n: &Nack| {
                let rel = seq.wrapping_sub(n.pid);
                rel <= 16
            });
            if covered {
                continue;
            }
            // 以当前 seq 开新窗口，把窗口内后续丢失位收进 blp
            let mut blp = 0u16;
            for &other in lost {
                let rel = other.wrapping_sub(seq);
                if rel > 0 && rel <= 16 {
                    blp |= 1 << (rel - 1);
                }
            }
            out.push(Nack { pid: seq, blp });
        }
        out
    }
}

/// FCI_REMB："REMB" + num_ssrc(8) + exp(6) + mantissa(18) + SSRC 列表。
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Remb {
    /// 最大建议比特率，单位 bps。
    pub bitrate_bps: u64,
    pub ssrcs: Vec<u32>,
}

impl Remb {
    /// RtcpFCI.cpp truncates rather than rounding the mantissa. Its u32 threshold
    /// can no longer represent a larger rate after exponent 14 (exp=0, shift=31).
    pub fn host_bitrate(bps: u32) -> [u8; 3] {
        let word = match (0..=u32::BITS - 18).find(|&exp| bps <= 0x3ffffu32 << exp) {
            Some(exp) => (exp << 18) | (bps >> exp),
            None => 1,
        };
        let [_, high, middle, low] = word.to_be_bytes();
        [high, middle, low]
    }

    pub fn bitrate_parts([high, middle, low]: [u8; 3]) -> (u32, u8) {
        let mantissa = u32::from_be_bytes([0, high & 3, middle, low]);
        (mantissa, high >> 2)
    }

    /// 编码 REMB FCI（不含 PSFB 公共头）。SSRC 数不在 1..=255 时不生成报文。
    pub fn encode(&self) -> Vec<u8> {
        if !(1..=255).contains(&self.ssrcs.len()) {
            return Vec::new();
        }
        // 取最近的 18 位尾数，避免高码率直接截断时损失超过 1 kbps；进位时重新归一化。
        let mut exp = (u64::BITS - self.bitrate_bps.leading_zeros()).saturating_sub(18);
        let mut mantissa = self.bitrate_bps.saturating_add((1u64 << exp) / 2) >> exp;
        if mantissa > 0x3ffff {
            mantissa >>= 1;
            exp += 1;
        }
        let bitrate = (exp << 18) | mantissa as u32;
        let mut out = Vec::with_capacity(8 + self.ssrcs.len() * 4);
        out.extend_from_slice(&FCI_REMB_ID);
        out.push(self.ssrcs.len() as u8);
        out.extend_from_slice(&bitrate.to_be_bytes()[1..]);
        for ssrc in &self.ssrcs {
            out.extend_from_slice(&ssrc.to_be_bytes());
        }
        out
    }

    /// 从 FCI 字节解析 REMB。
    pub fn parse(fci: &[u8]) -> Result<Self, Error> {
        if fci.len() < FCI_REMB_MIN_SIZE || fci[0..4] != FCI_REMB_ID || fci[4] == 0 {
            return Err(Error::InvalidRtcpLength);
        }
        let num = fci[4] as usize;
        let (mantissa, exp) = Self::bitrate_parts([fci[5], fci[6], fci[7]]);
        let bitrate_bps = (mantissa as u64)
            .checked_mul(1u64 << exp)
            .ok_or(Error::InvalidRtcpLength)?;
        let end = 8 + num * 4;
        if fci.len() < end {
            return Err(Error::TooShort {
                need: end,
                got: fci.len(),
            });
        }
        let ssrcs = fci[8..end]
            .as_chunks::<4>()
            .0
            .iter()
            .copied()
            .map(u32::from_be_bytes)
            .collect();
        Ok(Remb { bitrate_bps, ssrcs })
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn sli_roundtrip() {
        for (first, number, pid) in [
            (0u16, 0u16, 0u8),
            (1, 2, 3),
            (0x1FFF, 0x1FFF, 0x3F),
            (0x0ABC, 0x1234, 0x2A),
        ] {
            let sli = Sli::encode(first, number, pid);
            let bytes = sli.to_bytes();
            let back = Sli::parse(&bytes).unwrap();
            assert_eq!(back.first, first & 0x1FFF);
            assert_eq!(back.number, number & 0x1FFF);
            assert_eq!(back.picture_id, pid & 0x3F);
        }
    }

    #[test]
    fn pli_has_empty_fci_and_fir_carries_a_fixed_entry() {
        use crate::RtcpPacket;
        let wire = [0x81, 206, 0, 2, 0, 0, 0, 1, 0x11, 0x22, 0x33, 0x44];
        let packets = RtcpPacket::parse_compound(&wire).unwrap();
        assert_eq!(packets[0].header.packet_type, RtcpType::Psfb);
        assert_eq!(packets[0].header.report_count, 1);
        let pli = Pli::parse(&packets[0].body[8..]).unwrap();
        assert!(pli.to_bytes().is_empty());
        assert_eq!(Pli::encode().to_packet(1, 0x1122_3344), wire);
        assert!(Pli::parse(&[0]).is_err());

        let entry = [0xde, 0xad, 0xbe, 0xef, 7, 0x12, 0x34, 0x56];
        let fir = Fir::encode(0xdead_beef, 7, 0xff12_3456);
        assert_eq!(fir.to_bytes(), entry);
        assert_eq!(Fir::parse(&entry), Ok(fir));
        assert!(Fir::parse(&entry[..7]).is_err());
    }

    #[test]
    fn fir_roundtrip() {
        for (ssrc, seq, res) in [(0xDEADBEEFu32, 7u8, 0u32), (1, 255, 0xFF_FFFF)] {
            let fir = Fir::encode(ssrc, seq, res);
            let back = Fir::parse(&fir.to_bytes()).unwrap();
            assert_eq!(back.ssrc, ssrc);
            assert_eq!(back.seq_number, seq);
            assert_eq!(back.reserved, res & 0xFF_FFFF);
        }
    }

    #[test]
    fn host_feedback_wire_values_preserve_blp_order_and_rate_truncation() {
        for bits in 0..=u16::MAX {
            let [pid, flags @ ..] = Nack::loss_flags(bits);
            assert_eq!(pid, 1);
            assert_eq!(Nack::pack_blp(&flags), bits);
        }
        for (bps, decoded) in [
            (0, 0),
            (0x3ffff, 0x3ffff),
            (0x7ffff, 0x7fffc),
            (1_500_007, 1_500_000),
            (0xffff_c000, 0xffff_c000),
            (u32::MAX, 1),
        ] {
            let (mantissa, exponent) = Remb::bitrate_parts(Remb::host_bitrate(bps));
            assert_eq!(mantissa << exponent, decoded);
        }
    }

    #[test]
    fn nack_roundtrip_and_lost_seqs() {
        let nack = Nack::encode(1000, 0b1011);
        let bytes = nack.to_bytes();
        assert_eq!(Nack::parse(&bytes).unwrap(), nack);
        assert_eq!(nack.lost_seqs(), vec![1000, 1001, 1002, 1004]);
    }

    #[test]
    fn nack_cpp_drop_windows_and_wraparound() {
        // test_rtcp_nack.cpp 的随机段固定为 offset+100 起丢 20 包，最多 17 包一组。
        let lost: Vec<u16> = (65385..=65404).collect();
        let windows = Nack::from_lost_seqs(&lost);
        assert_eq!(windows.len(), 2);
        assert_eq!(windows[0].to_bytes(), [0xff, 0x69, 0xff, 0xff]);
        assert_eq!(windows[1].to_bytes(), [0xff, 0x7a, 0, 3]);
        assert_eq!(
            windows.iter().flat_map(Nack::lost_seqs).collect::<Vec<_>>(),
            lost
        );

        // NackContext::received 在回绕前先 flush(65535)，下个窗口的 PID 为 0。
        for (wire, pid, blp, seqs) in [
            ([0xff, 0xff, 0, 0], 65535, 0, vec![65535]),
            ([0, 0, 0, 1], 0, 1, vec![0, 1]),
            ([0xff, 0xff, 0, 3], 65535, 3, vec![65535, 0, 1]),
            ([0xff, 0xfe, 0x80, 1], 65534, 0x8001, vec![65534, 65535, 14]),
        ] {
            let nack = Nack::parse(&wire).unwrap();
            assert_eq!((nack.pid, nack.blp), (pid, blp));
            assert_eq!(nack.lost_seqs(), seqs);
            assert_eq!(Nack::encode(pid, blp).to_bytes(), wire);
        }
        assert!(Nack::parse(&[0; 3]).is_err());
    }

    #[test]
    fn nack_from_lost_seqs_covers_window() {
        let lost = vec![10u16, 11, 12, 40, 65535u16, 0, 1];
        let nacks = Nack::from_lost_seqs(&lost);
        // 窗口 10..=12 合并；40 独立；65535/0/1 跨回绕各成窗口或被并入
        let mut rebuilt: Vec<u16> = nacks.iter().flat_map(Nack::lost_seqs).collect();
        rebuilt.sort_unstable();
        let mut expect = lost.clone();
        expect.sort_unstable();
        expect.dedup();
        rebuilt.dedup();
        assert_eq!(rebuilt, expect);
        assert!(nacks.len() < lost.len());
    }

    #[test]
    fn remb_cpp_wire_format() {
        // RtcpFCI.cpp: 1_500_000 = 0x2dc6c << 3，两个 SSRC 均按网络字节序写入。
        let wire = [
            b'R', b'E', b'M', b'B', 2, 0x0e, 0xdc, 0x6c, 0x12, 0x34, 0x56, 0x78, 0xa0, 0xb0, 0xc0,
            0xd0,
        ];
        let remb = Remb {
            bitrate_bps: 1_500_000,
            ssrcs: vec![0x1234_5678, 0xa0b0_c0d0],
        };
        assert_eq!(remb.encode(), wire);
        assert_eq!(Remb::parse(&wire).unwrap(), remb);
    }

    #[test]
    fn remb_roundtrip_accuracy() {
        for bitrate in [
            0u64,
            1,
            0x3ffff,
            0x40000,
            300_000,
            1_500_000,
            2_500_000,
            41_943_040,
            41_943_167,
            200_000_511,
            0x0FFF_FFFF,
        ] {
            let remb = Remb {
                bitrate_bps: bitrate,
                ssrcs: vec![0x1234_5678, 0xA0B0_C0D0],
            };
            let bytes = remb.encode();
            let back = Remb::parse(&bytes).unwrap();
            let err = back.bitrate_bps.abs_diff(bitrate);
            assert!(
                err < 1000,
                "bitrate={bitrate} decoded={} err={err}",
                back.bitrate_bps
            );
            assert_eq!(back.ssrcs, remb.ssrcs);
        }
    }

    #[test]
    fn remb_count_and_exponent_use_all_wire_bits() {
        let mut remb = Remb {
            bitrate_bps: 1u64 << 56,
            ssrcs: (1..=255).collect(),
        };
        let bytes = remb.encode();
        assert_eq!(&bytes[4..8], &[255, 0x9e, 0, 0]);
        assert_eq!(Remb::parse(&bytes).unwrap(), remb);
        assert!(Remb::parse(&bytes[..bytes.len() - 4]).is_err());
        remb.ssrcs.push(256);
        assert!(remb.encode().is_empty());
        remb.ssrcs.clear();
        assert!(remb.encode().is_empty());

        let mut wire = [b'R', b'E', b'M', b'B', 1, 0xfc, 0, 1, 0, 0, 0, 1];
        assert_eq!(Remb::parse(&wire).unwrap().bitrate_bps, 1u64 << 63);
        wire[7] = 2;
        assert!(Remb::parse(&wire).is_err());
    }

    #[test]
    fn remb_rejects_bad_magic_and_short() {
        assert!(Remb::parse(&[0u8; 8]).is_err());
        let mut bytes = Remb {
            bitrate_bps: 1,
            ssrcs: vec![1],
        }
        .encode();
        assert!(Remb::parse(&bytes[..bytes.len() - 1]).is_err());
        bytes[4] = 0;
        assert!(Remb::parse(&bytes).is_err());
        bytes[4] = 1;
        bytes[0] = b'X';
        assert!(Remb::parse(&bytes).is_err());
    }
}
