//! RTCP 收发统计（阶段 1）。
//!
//! 对应 ZLMediaKit `src/Rtcp/RtcpContext.h/.cpp`：
//! - `RtcpContextForRecv`：seq 追踪（含回绕）、期望包数/丢包统计、RFC 3550 抖动估计、生成 RR。
//! - `RtcpContextForSend`：记录已发 SR 的紧凑 NTP 与本地发送时刻，解析对端 RR 计算 RTT、生成 SR。
//!
//! 与 C++ 的差异：不读取系统时钟，时间一律由调用方传入（`now_ms`），保证可测与确定性。
//! SR/RR 的 NTP 紧凑表示（LSR 字段）：ntp 秒低 16 位 << 16 | 分数高 16 位。

use crate::error::Error;
use crate::rtcp::{RtcpPacket, RtcpType, REPORT_BLOCK, RR_BODY, SR_BODY};
use alloc::collections::VecDeque;
use alloc::vec::Vec;

/// 收发两端共享的吞吐统计（对应 C++ `RtcpContext` 基类字段）。
#[derive(Debug, Default, Clone)]
pub struct RtcpStats {
    pub packets: u64,
    pub bytes: u64,
    pub last_rtp_stamp: u32,
    pub last_ntp_ms: u64,
}

/// ntp 毫秒 → (秒, 32bit 分数)。
fn split_ntp_ms(ntp_ms: u64) -> (u32, u32) {
    let sec = (ntp_ms / 1000) as u32;
    let frac = ((ntp_ms % 1000) * (1u64 << 32) / 1000) as u32;
    (sec, frac)
}

pub fn compact_ntp(sec: u32, frac: u32) -> u32 {
    (sec << 16) | (frac >> 16)
}

/// RtcpSR::setNtpStamp takes Unix milliseconds, not milliseconds since 1900.
pub fn unix_to_ntp(unix_ms: u64) -> (u32, u32) {
    let (sec, frac) = split_ntp_ms(unix_ms);
    (sec.wrapping_add(0x83aa_7e80), frac)
}

/// The C++ clock is sampled in milliseconds and its wire delay uses float, not double.
pub fn report_delay(elapsed_ms: u64) -> u32 {
    (elapsed_ms as f32 / 1000.0 * 65536.0) as u32
}

/// The sender uses integer milliseconds for DLSR and ignores negative results.
pub fn sender_rtt(elapsed_ms: u64, dlsr: u32) -> Option<i32> {
    let delay_ms = u64::from(dlsr) * 1000 / 65536;
    let ms = elapsed_ms.wrapping_sub(delay_ms) as i32;
    (ms >= 0).then_some(ms)
}

pub fn loss_fraction(lost: i64, expected: i64) -> u8 {
    interval_fraction(lost.max(0) as u64, expected.max(0) as u64)
}

fn interval_fraction(lost: u64, expected: u64) -> u8 {
    (u128::from(lost) * 256)
        .checked_div(u128::from(expected))
        .unwrap_or(0)
        .min(255) as u8
}

/// C++ accepts a wrap only near both sequence boundaries and spaces successive
/// wraps by a packet window. Arrival time is independent of the RTP NTP stamp.
#[derive(Debug, Default)]
pub struct Reception {
    pub base: u16,
    pub max: u16,
    pub cycles: u16,
    pub last_cycle_packets: usize,
    pub jitter: f64,
}

impl Reception {
    pub fn observe_seq(&mut self, prev: u16, seq: u16, packets: usize) {
        if prev > 0xff00
            && seq < 0xff
            && (self.cycles == 0 || packets.wrapping_sub(self.last_cycle_packets) > 0x1fff)
        {
            self.cycles = self.cycles.wrapping_add(1);
            self.last_cycle_packets = packets;
            self.max = seq;
        } else {
            self.max = self.max.max(seq);
        }
        if self.base == 0 || (self.cycles == 0 && seq < self.base) {
            self.base = seq;
        }
    }

    pub fn observe_time(
        &mut self,
        prev_ms: u64,
        now_ms: u64,
        prev_stamp: u32,
        stamp: u32,
        rate: u32,
    ) {
        if prev_ms == 0 {
            self.jitter = 0.0;
            return;
        }
        let arrival_ticks =
            (now_ms.wrapping_sub(prev_ms) as i64) as f64 * (f64::from(rate) / 1000.0);
        let rtp_ticks = f64::from(stamp) - f64::from(prev_stamp);
        self.jitter += ((arrival_ticks - rtp_ticks).abs() - self.jitter) / 16.0;
    }
}

/// RR 包体（公共头 + 发送者 ssrc + 1 个 report block）。
const RR_LEN: usize = 4 + RR_BODY + REPORT_BLOCK;

/// 发送侧上下文：生成 SR，并从对端 RR 计算 RTT。
#[derive(Debug, Default)]
pub struct RtcpContextForSend {
    pub stats: RtcpStats,
    /// compact_ntp(我们发出的 SR 中 NTP) -> 发送时的本地毫秒时刻。
    sender_report_ntp: VecDeque<(u32, u64)>,
    /// 最近一次算出的 RTT（毫秒）。
    last_rtt_ms: Option<u64>,
}

impl RtcpContextForSend {
    pub fn on_rtp(
        &mut self,
        seq: u16,
        stamp: u32,
        ntp_stamp_ms: u64,
        sample_rate: u32,
        bytes: usize,
    ) {
        let _ = (seq, sample_rate);
        self.stats.on_rtp(stamp, ntp_stamp_ms, bytes);
    }

    /// 生成 Sender Report；`ntp_ms` 为本包 NTP 时间，`now_ms` 为本地发送时刻（用于 RTT 回算）。
    pub fn create_sr(&mut self, rtcp_ssrc: u32, ntp_ms: u64, now_ms: u64) -> Vec<u8> {
        let (sec, frac) = split_ntp_ms(ntp_ms);
        let compact = compact_ntp(sec, frac);
        // 只保留最近 512 条，防长直播内存增长
        if self.sender_report_ntp.len() == 512 {
            self.sender_report_ntp.pop_front();
        }
        self.sender_report_ntp.push_back((compact, now_ms));
        let mut out = Vec::with_capacity(4 + SR_BODY);
        out.extend_from_slice(&[0x80, RtcpType::Sr as u8, 0x00, 0x06]);
        out.extend_from_slice(&rtcp_ssrc.to_be_bytes());
        out.extend_from_slice(&sec.to_be_bytes());
        out.extend_from_slice(&frac.to_be_bytes());
        out.extend_from_slice(&self.stats.last_rtp_stamp.to_be_bytes());
        out.extend_from_slice(&(self.stats.packets as u32).to_be_bytes());
        out.extend_from_slice(&(self.stats.bytes as u32).to_be_bytes());
        out
    }

    /// 输入对端 RTCP（复合包）；从 SR/RR 的接收报告块计算 RTT。
    /// 返回最近一次成功算出的 RTT 毫秒数。
    pub fn on_rtcp(&mut self, data: &[u8], now_ms: u64) -> Result<Option<u64>, Error> {
        for pkt in RtcpPacket::parse_compound(data)? {
            let reports = match pkt.header.packet_type {
                RtcpType::Rr => &pkt.body[RR_BODY..],
                RtcpType::Sr => &pkt.body[SR_BODY..],
                _ => continue,
            };
            for block in reports
                .as_chunks::<REPORT_BLOCK>()
                .0
                .iter()
                .take(pkt.header.report_count as usize)
            {
                let lsr = u32::from_be_bytes(block[16..20].try_into().unwrap());
                let dlsr_units = u32::from_be_bytes(block[20..24].try_into().unwrap());
                if lsr == 0 {
                    continue;
                }
                let Some((_, sent_ms)) =
                    self.sender_report_ntp.iter().rev().find(|(c, _)| *c == lsr)
                else {
                    continue;
                };
                let Some(elapsed_ms) = now_ms.checked_sub(*sent_ms) else {
                    continue;
                };
                // DLSR 单位为 1/65536 秒。先排除负 RTT，最后只舍入一次。
                let delay = u64::from(dlsr_units) * 1000;
                if elapsed_ms < delay.div_ceil(65536) {
                    continue;
                }
                self.last_rtt_ms = Some(elapsed_ms - (delay + 32768) / 65536);
            }
        }
        Ok(self.last_rtt_ms)
    }

    pub fn rtt_ms(&self) -> Option<u64> {
        self.last_rtt_ms
    }
}

/// 接收侧上下文：统计期望/丢包/抖动，生成 RR。
#[derive(Debug, Default)]
pub struct RtcpContextForRecv {
    pub stats: RtcpStats,
    first_seq: Option<u16>,
    max_ext_seq: u64,
    // interval 快照（上次生成 RR 时的基线）
    snap_expected: u64,
    snap_received: u64,
    // SR 观测（对端），用于 RR 的 LSR/DLSR
    last_sr: Option<(u32, u64)>,
    jitter: f64,
}

impl RtcpStats {
    fn on_rtp(&mut self, stamp: u32, ntp_stamp_ms: u64, bytes: usize) {
        self.packets += 1;
        self.bytes += bytes as u64;
        self.last_rtp_stamp = stamp;
        self.last_ntp_ms = ntp_stamp_ms;
    }
}

impl RtcpContextForRecv {
    /// 接收侧以调用方提供的 `ntp_stamp_ms` 作为本包的到达时刻。
    pub fn on_rtp(
        &mut self,
        seq: u16,
        stamp: u32,
        ntp_stamp_ms: u64,
        sample_rate: u32,
        bytes: usize,
    ) {
        if self.first_seq.is_some() {
            // 模 2^16 的前半圈才推进最大序号，迟到包和重复包只增加接收数。
            let advance = seq.wrapping_sub(self.max_ext_seq as u16);
            if advance < 0x8000 {
                self.max_ext_seq += u64::from(advance);
            }

            // RFC 3550 A.8：先按有符号模差还原 RTP 时间间隔，再以采样数计算抖动。
            let elapsed_ms = i128::from(ntp_stamp_ms) - i128::from(self.stats.last_ntp_ms);
            let arrival_ticks = elapsed_ms as f64 * f64::from(sample_rate) / 1000.0;
            let rtp_ticks = stamp.wrapping_sub(self.stats.last_rtp_stamp) as i32;
            let d = (arrival_ticks - f64::from(rtp_ticks)).abs();
            self.jitter += (d - self.jitter) / 16.0;
        } else {
            self.first_seq = Some(seq);
            self.max_ext_seq = u64::from(seq);
        }
        self.stats.on_rtp(stamp, ntp_stamp_ms, bytes);
    }

    /// 期望收到的包数（含丢包）。
    pub fn expected_packets(&self) -> u64 {
        match self.first_seq {
            None => 0,
            Some(first) => self.max_ext_seq - u64::from(first) + 1,
        }
    }

    /// 累计丢包数。
    pub fn lost(&self) -> u64 {
        self.expected_packets().saturating_sub(self.stats.packets)
    }

    /// 输入对端 RTCP；SR 用于回填 RR 的 LSR/DLSR 字段。
    pub fn on_rtcp(&mut self, data: &[u8], recv_ms: u64) -> Result<(), Error> {
        for pkt in RtcpPacket::parse_compound(data)? {
            if pkt.header.packet_type != RtcpType::Sr {
                continue;
            }
            let lsr = u32::from_be_bytes(pkt.body[6..10].try_into().unwrap());
            self.last_sr = (lsr != 0).then_some((lsr, recv_ms));
        }
        Ok(())
    }

    /// 生成 Receiver Report（含 1 个 report block）。
    pub fn create_rr(&mut self, rtcp_ssrc: u32, rtp_ssrc: u32, now_ms: u64) -> Vec<u8> {
        let expected = self.expected_packets();
        let expected_interval = expected - self.snap_expected;
        let received_interval = self.stats.packets - self.snap_received;
        let lost_interval = expected_interval.saturating_sub(received_interval);
        let frac_lost = interval_fraction(lost_interval, expected_interval);
        self.snap_expected = expected;
        self.snap_received = self.stats.packets;

        let (lsr, dlsr) = match self.last_sr {
            Some((lsr, recv_ms)) => {
                let delay = now_ms.saturating_sub(recv_ms).saturating_mul(65536) / 1000;
                (lsr, delay.min(u64::from(u32::MAX)) as u32)
            }
            None => (0, 0),
        };
        // 累计丢包是有符号 24 位，收到重复包时可以为负。
        let total_lost = (i128::from(expected) - i128::from(self.stats.packets))
            .clamp(-0x80_0000, 0x7f_ffff) as i32;

        let mut out = Vec::with_capacity(RR_LEN);
        out.extend_from_slice(&[
            0x81,
            RtcpType::Rr as u8,
            0x00,
            (RR_LEN as u16 / 4 - 1) as u8,
        ]);
        out.extend_from_slice(&rtcp_ssrc.to_be_bytes());
        out.extend_from_slice(&rtp_ssrc.to_be_bytes());
        out.push(frac_lost);
        out.extend_from_slice(&total_lost.to_be_bytes()[1..4]);
        out.extend_from_slice(&(self.max_ext_seq as u32).to_be_bytes());
        out.extend_from_slice(&(self.jitter as u32).to_be_bytes());
        out.extend_from_slice(&lsr.to_be_bytes());
        out.extend_from_slice(&dlsr.to_be_bytes());
        out
    }
}

#[cfg(test)]
mod tests {
    use super::{RtcpContextForRecv, RtcpContextForSend, RR_LEN, SR_BODY};
    use crate::{RtcpHeader, RtcpType};
    use alloc::vec::Vec;

    fn rr_packet(rtcp_ssrc: u32, rtp_ssrc: u32, lsr: u32, dlsr_units: u32) -> Vec<u8> {
        let mut out = Vec::new();
        out.extend_from_slice(&[0x81, 201, 0x00, 0x07]);
        out.extend_from_slice(&rtcp_ssrc.to_be_bytes());
        out.extend_from_slice(&rtp_ssrc.to_be_bytes());
        out.extend_from_slice(&[0, 0, 0, 0]); // frac+lost
        out.extend_from_slice(&[0, 0, 0, 10]); // ext seq
        out.extend_from_slice(&0u32.to_be_bytes()); // jitter
        out.extend_from_slice(&lsr.to_be_bytes());
        out.extend_from_slice(&dlsr_units.to_be_bytes());
        out
    }

    #[test]
    fn reception_matches_host_wrap_window_and_local_arrival_clock() {
        let mut recv = super::Reception::default();
        recv.observe_seq(0, 0, 0);
        recv.observe_seq(0, 20, 1);
        recv.observe_seq(20, 17, 2);
        assert_eq!((recv.base, recv.max), (17, 20));
        recv.observe_seq(0xff00, 1, 3);
        assert_eq!(recv.cycles, 0);
        recv.observe_seq(0xffff, 0, 4);
        assert_eq!((recv.cycles, recv.max, recv.last_cycle_packets), (1, 0, 4));
        recv.observe_seq(0xffff, 2, 4 + 0x1fff);
        assert_eq!((recv.cycles, recv.max), (1, 2));
        recv.observe_seq(0xffff, 0, 4 + 0x2000);
        assert_eq!(recv.cycles, 2);
        recv.observe_time(100, 120, 1000, 2640, 90000);
        assert_eq!(recv.jitter, 10.0);
        recv.observe_time(120, 130, u32::MAX, 0, 0);
        assert_eq!(recv.jitter, 10.0 + (f64::from(u32::MAX) - 10.0) / 16.0);
    }

    #[test]
    fn host_report_units_and_integer_rtt_preserve_rounding() {
        for ms in 0..1000u64 {
            let (sec, frac) = super::unix_to_ntp(10_000 + ms);
            assert_eq!(sec, 0x83aa_7e8a);
            assert_eq!(frac, ((ms * 1000) as f64 * 4294967296.0 * 1e-6) as u32);
        }
        assert_eq!(super::compact_ntp(0x12345678, 0xabcdef12), 0x5678abcd);
        assert_eq!(super::report_delay(100), 6553);
        assert_eq!(super::sender_rtt(200, 6553), Some(101));
        assert_eq!(super::sender_rtt(100, 8192), None);
        assert_eq!(super::loss_fraction(-1, 2), 0);
        assert_eq!(super::loss_fraction(1, 3), 85);
        assert_eq!(super::loss_fraction(i64::MAX, i64::MAX), 255);
    }

    #[test]
    fn send_side_accumulates_packets_and_bytes() {
        let mut ctx = RtcpContextForSend::default();
        ctx.on_rtp(1, 90000, 1000, 90000, 100);
        ctx.on_rtp(2, 90360, 1040, 90000, 200);
        assert_eq!(ctx.stats.packets, 2);
        assert_eq!(ctx.stats.bytes, 300);
        assert_eq!(ctx.stats.last_rtp_stamp, 90360);
    }

    #[test]
    fn sr_layout_is_valid() {
        let mut ctx = RtcpContextForSend::default();
        ctx.on_rtp(1, 90000, 1000, 90000, 120);
        let sr = ctx.create_sr(0x1234_5678, 70_000, 1_000);
        assert_eq!(sr.len(), RtcpHeader::SIZE + SR_BODY);
        let hdr = RtcpHeader::parse(&sr).unwrap();
        assert_eq!(hdr.version, 2);
        assert_eq!(hdr.packet_type, RtcpType::Sr);
        assert_eq!(hdr.total_bytes, sr.len());
        assert_eq!(&sr[4..8], &0x1234_5678u32.to_be_bytes());
    }

    #[test]
    fn recv_side_expected_lost_and_rr_bytes() {
        let mut ctx = RtcpContextForRecv::default();
        // seq 0..=9 发出，4、5 两包丢失
        for seq in [0u16, 1, 2, 3, 6, 7, 8, 9] {
            ctx.on_rtp(
                seq,
                90000 + seq as u32 * 3600,
                1000 + seq as u64 * 40,
                90000,
                160,
            );
        }
        assert_eq!(ctx.expected_packets(), 10);
        assert_eq!(ctx.lost(), 2);
        let rr = ctx.create_rr(0xAABB_CCDD, 0x1111_2222, 100_000);
        assert_eq!(rr.len(), RR_LEN);
        let hdr = RtcpHeader::parse(&rr).unwrap();
        assert_eq!(hdr.packet_type, RtcpType::Rr);
        assert_eq!(hdr.report_count, 1);
        // 区间丢包 2/10 → frac = 2*256/10 = 51
        assert_eq!(rr[12], 51);
        // report block 内字段偏移：ext_max_seq 在 16..20，jitter 在 20..24
        assert_eq!(rr[16..20], 9u32.to_be_bytes());
        assert_eq!(rr[20..24], 0u32.to_be_bytes());
    }

    #[test]
    fn recv_side_no_loss_yields_zero_fraction() {
        let mut ctx = RtcpContextForRecv::default();
        for seq in [0u16, 1, 2] {
            ctx.on_rtp(seq, 1000 + seq as u32, 500 + seq as u64 * 20, 90000, 100);
        }
        let rr = ctx.create_rr(1, 2, 1000);
        assert_eq!(rr[12], 0);
    }

    #[test]
    fn seq_wraparound_raises_cycles() {
        let mut ctx = RtcpContextForRecv::default();
        ctx.on_rtp(0xFFFE, 1, 10, 90000, 50);
        ctx.on_rtp(0xFFFF, 2, 20, 90000, 50);
        ctx.on_rtp(0x0000, 3, 30, 90000, 50);
        assert_eq!(ctx.create_rr(1, 2, 30)[16..20], [0, 1, 0, 0]);
        assert_eq!(ctx.expected_packets(), 3);
    }

    #[test]
    fn timestamp_wrap_and_reordering_preserve_jitter_and_max_seq() {
        let mut ctx = RtcpContextForRecv::default();
        ctx.on_rtp(65534, 0xffff_ff00, 0, 8000, 50);
        ctx.on_rtp(0, 64, 40, 8000, 50); // 320 ticks across wrap
        let rr = ctx.create_rr(1, 2, 40);
        assert_eq!(rr[12..16], [85, 0, 0, 1]);
        assert_eq!(rr[16..20], [0, 1, 0, 0]);
        assert_eq!(rr[20..24], [0; 4]);
        // 迟到 2 ms，RTP 时间戳倒退 160 ticks，J = |16 - (-160)| / 16。
        ctx.on_rtp(65535, 0xffff_ffa0, 42, 8000, 50);
        let rr = ctx.create_rr(1, 2, 42);
        assert_eq!(rr[12..16], [0; 4]);
        assert_eq!(rr[16..20], [0, 1, 0, 0]);
        assert_eq!(rr[20..24], 11u32.to_be_bytes());
        assert_eq!(ctx.expected_packets(), 3);
        assert_eq!(ctx.stats.packets, 3);
    }

    #[test]
    fn duplicate_packet_produces_signed_cumulative_loss_but_no_interval_loss() {
        let mut ctx = RtcpContextForRecv::default();
        ctx.on_rtp(10, 0, 0, 8000, 50);
        ctx.on_rtp(10, 0, 0, 8000, 50);
        assert_eq!(ctx.lost(), 0);
        assert_eq!(ctx.create_rr(1, 2, 0)[12..16], [0, 255, 255, 255]);
        ctx.on_rtp(12, 320, 40, 8000, 50);
        assert_eq!(ctx.create_rr(1, 2, 40)[12..16], [128, 0, 0, 0]);
        assert_eq!(ctx.create_rr(1, 2, 50)[12..16], [0; 4]);
    }

    #[test]
    fn ignores_undeclared_report_blocks_and_uses_sr_reports() {
        let mut ctx = RtcpContextForSend::default();
        let mut sr = ctx.create_sr(1, 70_000, 1_000);
        let lsr = u32::from_be_bytes(sr[10..14].try_into().unwrap());
        let mut rr = rr_packet(9, 1, lsr, 0);
        rr[0] = 0x80;
        assert_eq!(ctx.on_rtcp(&rr, 1_200), Ok(None));
        sr[0] = 0x81;
        sr[3] = 12;
        sr.extend_from_slice(&rr[8..]);
        assert_eq!(ctx.on_rtcp(&sr, 1_245), Ok(Some(245)));
    }

    #[test]
    fn sender_receiver_roundtrip_preserves_ntp_fields_and_rtt() {
        let mut sender = RtcpContextForSend::default();
        sender.on_rtp(1, 90_000, 70_500, 90_000, 120);
        let sr = sender.create_sr(2, 70_500, 1_000);
        assert_eq!(
            sr,
            [
                0x80, 200, 0, 6, 0, 0, 0, 2, 0, 0, 0, 70, 0x80, 0, 0, 0, 0, 1, 0x5f, 0x90, 0, 0, 0,
                1, 0, 0, 0, 120,
            ]
        );
        let mut receiver = RtcpContextForRecv::default();
        receiver.on_rtcp(&sr, 5_040).unwrap();
        let rr = receiver.create_rr(9, 1, 5_140);
        assert_eq!(&rr[24..], &[0, 70, 0x80, 0, 0, 0, 0x19, 0x99]);
        assert_eq!(sender.on_rtcp(&rr, 1_200), Ok(Some(100)));
        assert_eq!(sender.rtt_ms(), Some(100));
    }

    #[test]
    fn rtt_rounds_to_nearest_ms_and_ignores_invalid_intervals() {
        let mut ctx = RtcpContextForSend::default();
        ctx.create_sr(1, 70_000, 1_000);
        let lsr = 70 << 16;
        for units in [0, 1, 6553, 6554, 6586, 6587, 8192] {
            let rr = rr_packet(9, 1, lsr, units);
            let rtt = ctx.on_rtcp(&rr, 1_200).unwrap().unwrap();
            let expected_ms = 200.0 - units as f64 * 1000.0 / 65536.0;
            assert!((rtt as f64 - expected_ms).abs() <= 0.5);
        }
        for (stamp, units, now) in [
            (0, 0, 1200),
            (lsr + 1, 0, 1200),
            (lsr, 65536, 1200),
            (lsr, 0, 999),
        ] {
            let rr = rr_packet(9, 1, stamp, units);
            assert_eq!(ctx.on_rtcp(&rr, now), Ok(Some(75)));
        }
    }

    #[test]
    fn rr_delay_is_zero_without_lsr_or_if_receive_clock_reverses() {
        let mut receiver = RtcpContextForRecv::default();
        let mut sender = RtcpContextForSend::default();
        receiver
            .on_rtcp(&sender.create_sr(2, 0, 100), 1_000)
            .unwrap();
        assert_eq!(&receiver.create_rr(9, 1, 1_100)[24..], &[0; 8]);
        receiver
            .on_rtcp(&sender.create_sr(2, 1_000, 200), 2_000)
            .unwrap();
        assert_eq!(&receiver.create_rr(9, 1, 1_999)[28..], &[0; 4]);
    }

    #[test]
    fn rtt_matches_expected_value_exactly() {
        let mut ctx = RtcpContextForSend::default();
        // 1) 发出 SR：ntp_ms=70_000, 本地时刻 1000
        let sr = ctx.create_sr(1, 70_000, 1_000);
        // 取 SR 的 compact NTP，模拟对端在 RR 中原样回填
        let sec = u32::from_be_bytes(sr[8..12].try_into().unwrap());
        let frac = u32::from_be_bytes(sr[12..16].try_into().unwrap());
        let lsr = (sec << 16) & 0xFFFF_0000 | frac >> 16;
        // 2) 对端 100ms 后回 RR（dlsr = 100ms * 65536/1000），我们在本地 1200ms 收到
        let dlsr = (100u64 * 65536 / 1000) as u32;
        let rr = rr_packet(9, 1, lsr, dlsr);
        let rtt = ctx.on_rtcp(&rr, 1_200).unwrap().unwrap();
        assert_eq!(rtt, 100);
    }

    #[test]
    fn recv_records_sr_for_rr_lsr_field() {
        let mut ctx = RtcpContextForRecv::default();
        ctx.on_rtp(0, 10, 100, 90000, 50);
        // 构造一个 SR：ntp sec=70, frac=0x8000_0000（0.5s）
        let mut sr = Vec::new();
        sr.extend_from_slice(&[0x80, 200, 0x00, 0x06]);
        sr.extend_from_slice(&1u32.to_be_bytes());
        sr.extend_from_slice(&70u32.to_be_bytes());
        sr.extend_from_slice(&0x8000_0000u32.to_be_bytes());
        sr.extend_from_slice(&0u32.to_be_bytes());
        sr.extend_from_slice(&0u32.to_be_bytes());
        sr.extend_from_slice(&0u32.to_be_bytes());
        ctx.on_rtcp(&sr, 5_000).unwrap();
        let rr = ctx.create_rr(1, 2, 5_250);
        let lsr = u32::from_be_bytes(rr[24..28].try_into().unwrap());
        assert_eq!(lsr, 70u32 << 16 | 0x8000);
        let dlsr = u32::from_be_bytes(rr[28..32].try_into().unwrap());
        assert_eq!(dlsr as u64, 250 * 65536 / 1000);
    }
}
