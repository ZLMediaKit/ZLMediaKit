//! RTP sequence and timestamp calculations. C++ owns the clock, tracks and packets.

use super::ERR_BAD_ARGS;
use std::ffi::{c_int, c_void};
use std::panic::{catch_unwind, AssertUnwindSafe};
use zlm_rtp::sorter::SequenceWindow;
use zlm_rtp::stamp::{DeltaStamp, DtsGenerator, Stamp};

#[repr(C)]
pub struct ZlmSequenceWindow {
    pub ready: bool,
    pub rollback: bool,
    pub may_loop: bool,
    pub too_far: bool,
}

#[no_mangle]
pub extern "C" fn zlm_rtp_sequence_window(
    next: u16,
    seq: u16,
    max_distance: usize,
) -> ZlmSequenceWindow {
    let window = SequenceWindow::new(next, seq, max_distance);
    ZlmSequenceWindow {
        ready: window.ready,
        rollback: window.rollback,
        may_loop: window.may_loop,
        too_far: window.too_far,
    }
}

#[repr(C)]
pub struct ZlmStampDelta {
    pub delta: i64,
    pub last_delta: i32,
    pub need_sync: bool,
}

#[no_mangle]
pub extern "C" fn zlm_stamp_delta(
    previous: i64,
    stamp: i64,
    last_delta: i32,
    max_delta: i32,
    enable_rollback: bool,
) -> ZlmStampDelta {
    let mut last_delta = i64::from(last_delta);
    let (delta, need_sync) = DeltaStamp::next_delta(
        previous,
        stamp,
        &mut last_delta,
        i64::from(max_delta),
        enable_rollback,
    );
    ZlmStampDelta {
        delta,
        // A new nonnegative increment is bounded by max_delta.
        last_delta: last_delta as i32,
        need_sync,
    }
}

#[repr(C)]
pub struct ZlmStampFrame {
    pub dts: i64,
    pub pts: i64,
}

#[no_mangle]
pub extern "C" fn zlm_stamp_revise_frame(
    dts: i64,
    pts: i64,
    relative: i64,
    delta: i64,
) -> ZlmStampFrame {
    let (dts, pts) = Stamp::revise_frame(dts, pts, relative, delta);
    ZlmStampFrame { dts, pts }
}

/// New DTS window, or a deep copy of source. Returns null on failure.
///
/// # Safety
/// source must be null or a live DTS handle not being modified during this call.
#[no_mangle]
pub unsafe extern "C" fn zlm_dts_create(source: *const c_void) -> *mut c_void {
    let source = unsafe { source.cast::<DtsGenerator>().as_ref() };
    catch_unwind(|| Box::into_raw(Box::new(source.cloned().unwrap_or_default())).cast())
        .unwrap_or(std::ptr::null_mut())
}

/// # Safety
/// handle must be null or an exclusively owned DTS handle released exactly once.
#[no_mangle]
pub unsafe extern "C" fn zlm_dts_destroy(handle: *mut c_void) {
    if !handle.is_null() {
        drop(unsafe { Box::from_raw(handle.cast::<DtsGenerator>()) });
    }
}

/// Writes the DTS; returns 1 for a computed DTS, 0 for the PTS fallback, or a negative error.
///
/// # Safety
/// handle must be a live, exclusive DTS handle. out must be aligned, writable and disjoint.
#[no_mangle]
pub unsafe extern "C" fn zlm_dts_get(handle: *mut c_void, pts: u64, out: *mut u64) -> c_int {
    if handle.is_null() || out.is_null() {
        return ERR_BAD_ARGS;
    }
    let generator = unsafe { &mut *handle.cast::<DtsGenerator>() };
    let Ok((dts, computed)) = catch_unwind(AssertUnwindSafe(|| generator.get_dts(pts))) else {
        return ERR_BAD_ARGS;
    };
    unsafe { out.write(dts) };
    c_int::from(computed)
}

/// Predicts the DTS without changing the window. Returns 0 or a negative error.
///
/// # Safety
/// handle must be a live DTS handle not being modified during this call.
/// out must be aligned, writable and disjoint from the handle.
#[no_mangle]
pub unsafe extern "C" fn zlm_dts_peek(handle: *const c_void, pts: u64, out: *mut u64) -> c_int {
    if handle.is_null() || out.is_null() {
        return ERR_BAD_ARGS;
    }
    let generator = unsafe { &*handle.cast::<DtsGenerator>() };
    let Ok(dts) = catch_unwind(|| generator.peek_dts(pts)) else {
        return ERR_BAD_ARGS;
    };
    unsafe { out.write(dts) };
    0
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::ptr::{null, null_mut};

    #[test]
    fn dts_window_is_independent_and_rejects_invalid_arguments() {
        unsafe {
            let mut dts = 0;
            assert_eq!(zlm_dts_get(null_mut(), 100, &mut dts), ERR_BAD_ARGS);
            assert_eq!(zlm_dts_peek(null(), 100, &mut dts), ERR_BAD_ARGS);
            let original = zlm_dts_create(null());
            assert!(!original.is_null());
            assert_eq!(zlm_dts_get(original, 300, null_mut()), ERR_BAD_ARGS);
            assert_eq!(zlm_dts_peek(original, 300, null_mut()), ERR_BAD_ARGS);
            for pts in [300, 100, 200, 600, 400, 500] {
                assert_eq!(zlm_dts_get(original, pts, &mut dts), 0);
                assert_eq!(dts, pts);
            }
            assert_eq!(zlm_dts_get(original, 900, &mut dts), 1);
            assert_eq!(dts, 450);
            let copy = zlm_dts_create(original);
            assert!(!copy.is_null());
            assert_eq!(zlm_dts_get(original, 401, &mut dts), 1);
            zlm_dts_destroy(original);
            assert_eq!(zlm_dts_peek(copy, 700, &mut dts), 0);
            assert_eq!(dts, 550);
            assert_eq!(zlm_dts_get(copy, 700, &mut dts), 1);
            assert_eq!(dts, 550);
            zlm_dts_destroy(copy);
            zlm_dts_destroy(null_mut());
        }
    }

    #[test]
    fn delta_rollback_preserves_last_increment_and_signals_jump() {
        let result = zlm_stamp_delta(100, 60, 20, 40, true);
        assert_eq!(
            (result.delta, result.last_delta, result.need_sync),
            (-40, 20, false)
        );
        for (previous, current) in [(100, 59), (i64::MAX, i64::MIN), (i64::MIN, i64::MAX)] {
            let result = zlm_stamp_delta(previous, current, 20, 40, true);
            assert_eq!(
                (result.delta, result.last_delta, result.need_sync),
                (20, 20, true)
            );
        }
        let frame = zlm_stamp_revise_frame(i64::MIN, i64::MAX, 40, 20);
        assert_eq!((frame.dts, frame.pts), (60, 60));
    }

    #[test]
    fn sequence_window_obeys_strict_distance_and_wrap_thresholds() {
        assert!(zlm_rtp_sequence_window(0, 0, 0).ready);
        assert!(zlm_rtp_sequence_window(1000, 999, 256).rollback);
        let boundary = zlm_rtp_sequence_window(65531, 0, 4);
        assert!(boundary.may_loop && !boundary.rollback && !boundary.too_far);
        assert!(zlm_rtp_sequence_window(65530, 0, 4).too_far);
        assert!(!zlm_rtp_sequence_window(65531, 65531, 4).may_loop);
    }
}
