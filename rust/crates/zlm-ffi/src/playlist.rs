//! HLS recording: no media buffers or retained references cross this boundary.

use super::{output_count, ERR_BAD_ARGS, ERR_BUF_SMALL};
use std::ffi::{c_char, c_int};
use std::panic::catch_unwind;
use std::time::Duration;
use zlm_ts::hls::{self, m3u8};

/// Called on IDR after timestamp rollback handling. Returns 1 to open a segment, 0 to wait.
///
/// # Safety
/// start_ms must be aligned and writable for one uint64_t.
#[no_mangle]
pub unsafe extern "C" fn zlm_hls_next_segment(
    file_index: u64,
    current_start: u64,
    previous: u64,
    stamp: u64,
    duration_seconds: f32,
    fast_register: u8,
    start_ms: *mut u64,
) -> c_int {
    if start_ms.is_null() {
        return ERR_BAD_ARGS;
    }
    let Some(start) = hls::next_segment_start(
        file_index,
        current_start,
        previous,
        stamp,
        duration_seconds,
        fast_register != 0,
    ) else {
        return 0;
    };
    unsafe { start_ms.write(start) };
    1
}

#[no_mangle]
pub extern "C" fn zlm_hls_duration_ms(start: u64, end: u64) -> u64 {
    hls::segment_duration_ms(start, end)
}

/// Returns the number of bytes written, without a NUL terminator.
///
/// # Safety
/// out must be writable for capacity bytes.
#[no_mangle]
pub unsafe extern "C" fn zlm_hls_program_date_time(
    unix_ms: u64,
    out: *mut c_char,
    capacity: usize,
) -> c_int {
    if out.is_null() {
        return ERR_BAD_ARGS;
    }
    let Ok(text) = catch_unwind(|| hls::program_date_time(Duration::from_millis(unix_ms))) else {
        return ERR_BAD_ARGS;
    };
    let Ok(count) = output_count(text.len(), capacity) else {
        return ERR_BUF_SMALL;
    };
    unsafe { out.copy_from_nonoverlapping(text.as_ptr().cast(), text.len()) };
    count
}

#[repr(C)]
pub struct ZlmHlsEntry {
    pub duration_ms: i32,
    pub uri: *const c_char,
    pub uri_len: usize,
    pub date: *const c_char,
    pub date_len: usize,
}

/// Render the caller's selected entries. On success, return 0 and set out_len.
///
/// # Safety
/// For nonzero count, entries must point to count aligned, initialized entries. Each URI and date must
/// be readable for its declared length (use a non-null pointer for empty strings).
/// out must be writable for capacity bytes; out_len must be aligned and writable.
/// Neither output may overlap the other or any input.
#[no_mangle]
pub unsafe extern "C" fn zlm_hls_write_playlist(
    entries: *const ZlmHlsEntry,
    count: usize,
    file_index: u64,
    window: u32,
    delay: u32,
    directory: u8,
    fmp4: u8,
    eof: u8,
    out: *mut c_char,
    capacity: usize,
    out_len: *mut usize,
) -> c_int {
    if (count != 0 && entries.is_null())
        || count > isize::MAX as usize / size_of::<ZlmHlsEntry>()
        || out.is_null()
        || out_len.is_null()
        || capacity > isize::MAX as usize
    {
        return ERR_BAD_ARGS;
    }
    let entries = if count == 0 {
        &[]
    } else {
        unsafe { std::slice::from_raw_parts(entries, count) }
    };
    if entries.iter().any(|e| {
        e.uri.is_null()
            || e.uri_len > isize::MAX as usize
            || e.date.is_null()
            || e.date_len > isize::MAX as usize
    }) {
        return ERR_BAD_ARGS;
    }
    let mode = if directory != 0 {
        m3u8::PlaylistMode::Directory
    } else if window == 0 {
        m3u8::PlaylistMode::Event
    } else {
        m3u8::PlaylistMode::Live {
            file_index,
            window,
            delay,
        }
    };
    catch_unwind(|| {
        let entries = entries.iter().map(|e| m3u8::Entry {
            duration_ms: e.duration_ms,
            uri: unsafe { std::slice::from_raw_parts(e.uri.cast(), e.uri_len) },
            program_date_time: unsafe { std::slice::from_raw_parts(e.date.cast(), e.date_len) },
        });
        let mut remaining = unsafe { std::slice::from_raw_parts_mut(out.cast(), capacity) };
        if m3u8::write_playlist(&mut remaining, entries, mode, fmp4 != 0, eof != 0).is_err() {
            return ERR_BUF_SMALL;
        }
        unsafe { out_len.write(capacity - remaining.len()) };
        0
    })
    .unwrap_or(ERR_BAD_ARGS)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn event_output_checks_bounds_and_does_not_require_utf8() {
        let mut date = [0; 24];
        let mut out = [0u8; 256];
        unsafe {
            assert_eq!(
                zlm_hls_program_date_time(1, date.as_mut_ptr(), 23),
                ERR_BUF_SMALL
            );
            assert_eq!(
                zlm_hls_program_date_time(1, date.as_mut_ptr(), date.len()),
                24
            );
            let entry = ZlmHlsEntry {
                duration_ms: 50,
                uri: b"\xff.ts".as_ptr().cast(),
                uri_len: 4,
                date: date.as_ptr(),
                date_len: date.len(),
            };
            let mut n = 0;
            let mut write = |out: &mut [u8]| {
                zlm_hls_write_playlist(
                    &entry,
                    1,
                    1,
                    0,
                    0,
                    0,
                    0,
                    1,
                    out.as_mut_ptr().cast(),
                    out.len(),
                    &mut n,
                )
            };
            assert_eq!(write(&mut out[..4]), ERR_BUF_SMALL);
            assert_eq!(write(&mut out), 0);
            assert_eq!(&out[..n], b"#EXTM3U\n#EXT-X-VERSION:4\n#EXT-X-PLAYLIST-TYPE:EVENT\n\
                #EXT-X-TARGETDURATION:1\n#EXT-X-MEDIA-SEQUENCE:0\n\
                #EXT-X-PROGRAM-DATE-TIME:1970-01-01T00:00:00.001Z\n#EXTINF:0.05,\n\xff.ts\n#EXT-X-ENDLIST\n");
        }
    }
}
