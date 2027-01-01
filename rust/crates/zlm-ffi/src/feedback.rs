//! Allocation-free RTCP operations on caller-owned packets and host-order statistics.

use super::{input_bytes, map_err, ERR_BAD_ARGS, ERR_TOO_SHORT};
use std::ffi::c_int;
use zlm_rtp::rtcp::{RtcpHeader, SdesChunk};
use zlm_rtp::rtcp_context::{self, Reception};
use zlm_rtp::rtcp_fci::{Fir, Nack, Remb, Sli};

/// Return the next packet size, or a negative error if the datagram ends early.
///
/// # Safety
/// data must point to min(len, 4) readable bytes; count must be writable and disjoint.
#[no_mangle]
pub unsafe extern "C" fn zlm_rtcp_frame(data: *const u8, len: usize, count: *mut u8) -> c_int {
    let Some(header) = (unsafe { input_bytes(data, len.min(RtcpHeader::SIZE)) }) else {
        return ERR_BAD_ARGS;
    };
    if count.is_null() {
        return ERR_BAD_ARGS;
    }
    match RtcpHeader::frame(header, len) {
        Ok((size, corrected)) => {
            unsafe { count.write(corrected) };
            size as c_int
        }
        Err(e) => map_err(e),
    }
}

#[repr(C)]
#[derive(Default)]
pub struct ZlmRtcpSdes {
    pub offsets: [u16; 31],
    pub count: u8,
    pub invalid_text_len: u8,
}

/// Offsets are relative to the SDES body. On text overflow the valid prefix
/// and offending length are still returned for in-place conversion and logging.
///
/// # Safety
/// body must be readable for len bytes; out must be aligned, writable and disjoint.
#[no_mangle]
pub unsafe extern "C" fn zlm_rtcp_sdes_layout(
    body: *const u8,
    len: usize,
    declared: u8,
    out: *mut ZlmRtcpSdes,
) -> c_int {
    let Some(body) = (unsafe { input_bytes(body, len) }) else {
        return ERR_BAD_ARGS;
    };
    let mut layout = ZlmRtcpSdes::default();
    if out.is_null() || usize::from(declared) > layout.offsets.len() {
        return ERR_BAD_ARGS;
    }
    let status = SdesChunk::layout(body, declared, |offset| {
        // At most 31 chunks of at most 264 bytes each.
        layout.offsets[usize::from(layout.count)] = offset as u16;
        layout.count += 1;
    });
    let code = match status {
        Ok(_) => 0,
        Err(len) => {
            layout.invalid_text_len = len;
            ERR_TOO_SHORT
        }
    };
    unsafe { out.write(layout) };
    code
}

/// # Safety
/// flags points to 16 readable bytes, one per PID+1 through PID+16.
#[no_mangle]
pub unsafe extern "C" fn zlm_rtcp_nack_blp(flags: *const u8) -> c_int {
    let Some(flags) = (unsafe { flags.cast::<[u8; 16]>().as_ref() }) else {
        return ERR_BAD_ARGS;
    };
    c_int::from(Nack::pack_blp(flags))
}

/// # Safety
/// flags points to 17 writable bytes, including the implicit PID flag.
#[no_mangle]
pub unsafe extern "C" fn zlm_rtcp_nack_flags(blp: u16, flags: *mut u8) -> c_int {
    if flags.is_null() {
        return ERR_BAD_ARGS;
    }
    unsafe { flags.cast::<[u8; 17]>().write(Nack::loss_flags(blp)) };
    0
}

#[no_mangle]
pub extern "C" fn zlm_rtcp_remb_word(count: u8, bps: u32) -> u32 {
    let [high, mid, low] = Remb::host_bitrate(bps);
    u32::from_be_bytes([count, high, mid, low])
}

#[no_mangle]
pub extern "C" fn zlm_rtcp_remb_bps(high: u8, mid: u8, low: u8) -> u32 {
    let (mantissa, exponent) = Remb::bitrate_parts([high, mid, low]);
    mantissa.wrapping_shl(u32::from(exponent))
}

#[no_mangle]
pub extern "C" fn zlm_rtcp_sli_word(first: u16, number: u16, picture_id: u8) -> u32 {
    u32::from_be_bytes(Sli::encode(first, number, picture_id).to_bytes())
}

/// # Safety
/// reserved_out points to the three writable reserved bytes of a FIR entry.
#[no_mangle]
pub unsafe extern "C" fn zlm_rtcp_fir_reserved(reserved: u32, reserved_out: *mut u8) -> c_int {
    if reserved_out.is_null() {
        return ERR_BAD_ARGS;
    }
    unsafe {
        reserved_out
            .cast::<[u8; 3]>()
            .write(Fir::reserved_bytes(reserved))
    };
    0
}

#[repr(C)]
pub struct ZlmRtcpReception {
    pub jitter: f64,
    pub last_cycle_packets: usize,
    pub seq_base: u16,
    pub seq_max: u16,
    pub cycles: u16,
}

/// packets and previous timestamps refer to the state before accounting for this RTP.
#[no_mangle]
pub extern "C" fn zlm_rtcp_receive(
    state: ZlmRtcpReception,
    prev_seq: u16,
    seq: u16,
    packets: usize,
    prev_ms: u64,
    now_ms: u64,
    prev_stamp: u32,
    stamp: u32,
    rate: u32,
) -> ZlmRtcpReception {
    let mut reception = Reception {
        jitter: state.jitter,
        last_cycle_packets: state.last_cycle_packets,
        base: state.seq_base,
        max: state.seq_max,
        cycles: state.cycles,
    };
    reception.observe_seq(prev_seq, seq, packets);
    reception.observe_time(prev_ms, now_ms, prev_stamp, stamp, rate);
    ZlmRtcpReception {
        jitter: reception.jitter,
        last_cycle_packets: reception.last_cycle_packets,
        seq_base: reception.base,
        seq_max: reception.max,
        cycles: reception.cycles,
    }
}

#[no_mangle]
pub extern "C" fn zlm_rtcp_loss_fraction(lost: i64, expected: i64) -> u8 {
    rtcp_context::loss_fraction(lost, expected)
}

#[no_mangle]
pub extern "C" fn zlm_rtcp_ntp(unix_ms: u64) -> u64 {
    let (sec, frac) = rtcp_context::unix_to_ntp(unix_ms);
    (u64::from(sec) << 32) | u64::from(frac)
}

#[no_mangle]
pub extern "C" fn zlm_rtcp_compact_ntp(sec: u32, frac: u32) -> u32 {
    rtcp_context::compact_ntp(sec, frac)
}

#[no_mangle]
pub extern "C" fn zlm_rtcp_delay(elapsed_ms: u64) -> u32 {
    rtcp_context::report_delay(elapsed_ms)
}

/// Negative RTT samples do not update the caller's per-SSRC map.
#[no_mangle]
pub extern "C" fn zlm_rtcp_sender_rtt(elapsed_ms: u64, dlsr: u32) -> c_int {
    rtcp_context::sender_rtt(elapsed_ms, dlsr).unwrap_or(ERR_BAD_ARGS)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn frame_checks_the_prefix_and_sdes_retains_offsets_before_error() {
        let mut count = 4;
        let mut layout = ZlmRtcpSdes::default();
        let wire = [
            0x82, 202, 0, 4, 0x11, 0x22, 0x33, 0x44, 1, 0, 0, 0, 0x55, 0x66, 0x77, 0x88, 1, 255, 0,
            0,
        ];
        let body = &wire[4..];
        unsafe {
            assert_eq!(zlm_rtcp_frame(wire.as_ptr(), 19, &mut count), ERR_TOO_SHORT);
            assert_eq!(count, 4);
            assert_eq!(zlm_rtcp_frame(wire.as_ptr(), 20, &mut count), 20);
            assert_eq!(count, 2);
            assert_eq!(
                zlm_rtcp_sdes_layout(body.as_ptr(), body.len(), count, &mut layout),
                ERR_TOO_SHORT
            );
            assert_eq!(
                (layout.count, layout.offsets[0], layout.invalid_text_len),
                (1, 0, 255)
            );
            assert_eq!(
                zlm_rtcp_sdes_layout(body.as_ptr(), body.len(), 32, &mut layout),
                ERR_BAD_ARGS
            );
            assert_eq!(
                zlm_rtcp_frame(wire.as_ptr(), 20, std::ptr::null_mut()),
                ERR_BAD_ARGS
            );
        }
    }

    #[test]
    fn feedback_and_rtt_preserve_host_order() {
        let mut flags = [0; 17];
        unsafe {
            assert_eq!(zlm_rtcp_nack_flags(0x8001, flags.as_mut_ptr()), 0);
            assert_eq!(zlm_rtcp_nack_blp(flags[1..].as_ptr()), 0x8001);
        }
        assert_eq!((flags[0], flags[1], flags[16]), (1, 1, 1));
        assert_eq!(zlm_rtcp_remb_word(2, 1_500_007), 0x020e_dc6c);
        assert_eq!(zlm_rtcp_remb_bps(0x0e, 0xdc, 0x6c), 1_500_000);
        assert_eq!(zlm_rtcp_sender_rtt(200, zlm_rtcp_delay(100)), 101);
        assert_eq!(zlm_rtcp_sender_rtt(30, zlm_rtcp_delay(100)), ERR_BAD_ARGS);
    }
}
