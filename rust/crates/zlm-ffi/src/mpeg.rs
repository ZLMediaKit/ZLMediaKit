//! Single-program MPEG-TS. Input and output memory belong to the caller.

use super::{input_bytes, ERR_BAD_ARGS, ERR_BUF_SMALL};
use std::ffi::{c_int, c_void};
use std::panic::{catch_unwind, AssertUnwindSafe};
use zlm_ts::ts::MpegTsMuxer;

#[no_mangle]
pub extern "C" fn zlm_mpeg_ts_create() -> *mut c_void {
    Box::into_raw(Box::<MpegTsMuxer>::default()).cast()
}

/// # Safety
/// Release a live exclusive zlm_mpeg_ts_create handle exactly once, or pass NULL.
#[no_mangle]
pub unsafe extern "C" fn zlm_mpeg_ts_destroy(handle: *mut c_void) {
    if !handle.is_null() {
        drop(unsafe { Box::from_raw(handle.cast::<MpegTsMuxer>()) });
    }
}

/// Register a libmpeg PID and PSI stream type. Unsupported types return -3.
/// # Safety
/// The handle must be live and exclusively borrowed for this call.
#[no_mangle]
pub unsafe extern "C" fn zlm_mpeg_ts_add(handle: *mut c_void, pid: c_int, codec: c_int) -> c_int {
    let (Some(mux), Ok(pid), Ok(codec)) = (
        unsafe { handle.cast::<MpegTsMuxer>().as_mut() },
        u16::try_from(pid),
        u8::try_from(codec),
    ) else {
        return ERR_BAD_ARGS;
    };
    if mux.add_stream(pid, codec) {
        0
    } else {
        ERR_BAD_ARGS
    }
}

/// Maximum bytes needed for one access unit, or zero for an unrepresentable size.
#[no_mangle]
pub extern "C" fn zlm_mpeg_ts_bound(len: usize) -> usize {
    MpegTsMuxer::output_bound(len)
        .filter(|&n| n <= isize::MAX as usize)
        .unwrap_or(0)
}

/// Write one frame with 90 kHz timestamps. On -4, out_len holds the bound and
/// the muxer has not consumed the frame. On success, out_len is the byte count.
/// # Safety
/// Use a live exclusive handle, len readable bytes (NULL allowed for zero len),
/// capacity writable bytes and a valid out_len. All ranges must be disjoint.
#[no_mangle]
pub unsafe extern "C" fn zlm_mpeg_ts_write(
    handle: *mut c_void,
    pid: c_int,
    data: *const u8,
    len: usize,
    pts: u64,
    dts: u64,
    key: c_int,
    out: *mut u8,
    capacity: usize,
    out_len: *mut usize,
) -> c_int {
    let (Some(mux), Ok(pid), Some(written)) = (
        unsafe { handle.cast::<MpegTsMuxer>().as_mut() },
        u16::try_from(pid),
        unsafe { out_len.as_mut() },
    ) else {
        return ERR_BAD_ARGS;
    };
    let bound = zlm_mpeg_ts_bound(len);
    if bound == 0 || (len != 0 && data.is_null()) || out.is_null() {
        return ERR_BAD_ARGS;
    }
    if capacity < bound {
        *written = bound;
        return ERR_BUF_SMALL;
    }
    let data = if len == 0 {
        &[]
    } else {
        let Some(input) = (unsafe { input_bytes(data, len) }) else {
            return ERR_BAD_ARGS;
        };
        input
    };
    *written = 0;
    // C++ BufferRaw storage is initially uninitialized. Only expose bytes we wrote.
    let result = catch_unwind(AssertUnwindSafe(|| {
        mux.write(pid, data, pts, dts, key != 0, |packet| {
            assert!(*written <= bound - packet.len());
            unsafe {
                out.add(*written)
                    .copy_from_nonoverlapping(packet.as_ptr(), packet.len())
            };
            *written += packet.len();
        })
    }));
    if matches!(result, Ok(true)) {
        0
    } else {
        ERR_BAD_ARGS
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn insufficient_space_does_not_consume_the_first_packet() {
        let handle = zlm_mpeg_ts_create();
        let data = [0, 0, 1, 0x65, 0x88];
        let mut buf = vec![0; zlm_mpeg_ts_bound(data.len()) + 1];
        let mut written = 0;
        unsafe {
            assert_eq!(zlm_mpeg_ts_add(handle, 0x101, 0x1b), 0);
            assert_eq!(zlm_mpeg_ts_add(handle, 0x102, 256), ERR_BAD_ARGS);
            for (capacity, expected) in [(0, ERR_BUF_SMALL), (buf.len() - 1, 0)] {
                assert_eq!(
                    zlm_mpeg_ts_write(
                        handle,
                        0x101,
                        data.as_ptr(),
                        data.len(),
                        5400,
                        3600,
                        1,
                        buf.as_mut_ptr(),
                        capacity,
                        &mut written
                    ),
                    expected
                );
                assert_eq!(written, 4 * 188);
            }
            assert_eq!(&buf[..4], &[0x47, 0x40, 0x11, 0x10]);
            assert_eq!(buf[written], 0);
            zlm_mpeg_ts_destroy(handle);
        }
        assert_eq!(zlm_mpeg_ts_bound(usize::MAX), 0);
    }
}
