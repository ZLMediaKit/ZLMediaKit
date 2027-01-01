//! Stateless wire operations. Chunk stream context and AMFValue ownership stay in C++.

use super::{input_bytes, ERR_BAD_ARGS, ERR_BUF_SMALL, ERR_TOO_SHORT};
use std::ffi::c_int;
use std::panic::catch_unwind;
use zlm_parser::{amf, rtmp};

#[repr(C)]
pub struct ZlmRtmpHeader {
    pub header_len: usize,
    pub chunk_id: u32,
    pub ts_field: u32,
    pub body_size: u32,
    pub stream_index: u32,
    pub type_id: u8,
    pub fmt: u8,
}

/// Read the basic and message headers. Absent fields are zero; inherit them according to fmt.
///
/// # Safety
/// data is readable for len bytes. out is aligned, writable and disjoint from data.
#[no_mangle]
pub unsafe extern "C" fn zlm_rtmp_parse_header(
    data: *const u8,
    len: usize,
    out: *mut ZlmRtmpHeader,
) -> c_int {
    let Some(input) = (unsafe { input_bytes(data, len) }) else {
        return ERR_BAD_ARGS;
    };
    if out.is_null() {
        return ERR_BAD_ARGS;
    }
    catch_unwind(|| {
        let Ok(h) = rtmp::parse_wire_header(input) else {
            return ERR_TOO_SHORT;
        };
        unsafe {
            out.write(ZlmRtmpHeader {
                header_len: h.header_len,
                chunk_id: h.chunk_id,
                ts_field: h.ts_field,
                body_size: h.body_size,
                stream_index: h.stream_index,
                type_id: h.type_id,
                fmt: h.fmt,
            });
        }
        0
    })
    .unwrap_or(ERR_BAD_ARGS)
}

/// Read the extension after resolving the inherited timestamp field for fmt 3.
///
/// # Safety
/// data is readable for len bytes. out is aligned, writable and disjoint from data.
#[no_mangle]
pub unsafe extern "C" fn zlm_rtmp_extended_timestamp(
    data: *const u8,
    len: usize,
    out: *mut u32,
) -> c_int {
    let Some(input) = (unsafe { input_bytes(data, len) }) else {
        return ERR_BAD_ARGS;
    };
    if out.is_null() {
        return ERR_BAD_ARGS;
    }
    let Ok(timestamp) = rtmp::extended_timestamp(input) else {
        return ERR_TOO_SHORT;
    };
    unsafe {
        out.write(timestamp);
    }
    0
}

#[repr(C)]
#[derive(Default)]
pub struct ZlmAmfField {
    pub consumed: usize,
    pub number: f64,
    pub value: u32,
    pub timezone: i16,
}

/// Read a body without its marker. consumed also reports progress on a short body.
/// For U29, value is the unsigned header and number the signed AMF3 integer.
///
/// # Safety
/// data is readable for len bytes. out is aligned, writable and disjoint from data.
#[no_mangle]
pub unsafe extern "C" fn zlm_amf_read_field(
    data: *const u8,
    len: usize,
    version: u8,
    marker: u8,
    out: *mut ZlmAmfField,
) -> c_int {
    let Some(input) = (unsafe { input_bytes(data, len) }) else {
        return ERR_BAD_ARGS;
    };
    if out.is_null() {
        return ERR_BAD_ARGS;
    }
    catch_unwind(|| {
        let mut rest = input;
        let result = amf::read_field(&mut rest, version, marker);
        let consumed = len - rest.len();
        let (field, status) = match result {
            Ok(f) => (
                ZlmAmfField {
                    consumed,
                    number: f.number,
                    value: f.value,
                    timezone: f.timezone,
                },
                0,
            ),
            Err(amf::AmfError::TooShort) => (
                ZlmAmfField {
                    consumed,
                    ..Default::default()
                },
                ERR_TOO_SHORT,
            ),
            Err(_) => return ERR_BAD_ARGS,
        };
        unsafe {
            out.write(field);
        }
        status
    })
    .unwrap_or(ERR_BAD_ARGS)
}

/// Write a complete AMF0 scalar or a container/string prefix. Returns the byte count.
///
/// # Safety
/// out is writable for capacity bytes.
#[no_mangle]
pub unsafe extern "C" fn zlm_amf0_encode_prefix(
    marker: u8,
    value: usize,
    number: f64,
    timezone: i16,
    out: *mut u8,
    capacity: usize,
) -> c_int {
    if out.is_null() {
        return ERR_BAD_ARGS;
    }
    catch_unwind(|| {
        let mut storage = [0; 11];
        let Ok(prefix) = amf::encode_prefix(&mut storage, marker, value, number, timezone) else {
            return ERR_BAD_ARGS;
        };
        if prefix.len() > capacity {
            return ERR_BUF_SMALL;
        }
        unsafe {
            std::ptr::copy_nonoverlapping(prefix.as_ptr(), out, prefix.len());
        }
        prefix.len() as c_int
    })
    .unwrap_or(ERR_BAD_ARGS)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn chunk_wire_prefixes_and_extended_timestamp() {
        let wire = b"\x01\x01\x02\xff\xff\xff\0\x01\x02\x09\x04\x03\x02\x01\x01\x23\x45\x67";
        let mut out = std::mem::MaybeUninit::uninit();
        for len in 0..14 {
            assert_eq!(
                unsafe { zlm_rtmp_parse_header(wire.as_ptr(), len, out.as_mut_ptr()) },
                ERR_TOO_SHORT
            );
        }
        assert_eq!(
            unsafe { zlm_rtmp_parse_header(wire.as_ptr(), wire.len(), out.as_mut_ptr()) },
            0
        );
        let h = unsafe { out.assume_init() };
        assert_eq!(
            (
                h.header_len,
                h.chunk_id,
                h.ts_field,
                h.body_size,
                h.stream_index,
                h.type_id,
                h.fmt
            ),
            (14, 577, 0xff_ffff, 258, 0x01020304, 9, 0)
        );
        let extension = &wire[h.header_len..];
        let mut value = 0;
        for len in 0..4 {
            assert_eq!(
                unsafe { zlm_rtmp_extended_timestamp(extension.as_ptr(), len, &mut value) },
                ERR_TOO_SHORT
            );
        }
        assert_eq!(
            unsafe { zlm_rtmp_extended_timestamp(extension.as_ptr(), 4, &mut value) },
            0
        );
        assert_eq!(value, 0x01234567);
    }

    #[test]
    fn scalar_prefixes_and_short_buffers() {
        for (marker, value, number, timezone) in [
            (0, 0, -12.5, 0),
            (1, 1, 0., 0),
            (7, 65535, 0., 0),
            (8, 123456, 0., 0),
            (10, 7, 0., 0),
            (11, 1, 1234.5, -60),
        ] {
            let mut buf = [0; 11];
            assert_eq!(
                unsafe {
                    zlm_amf0_encode_prefix(marker, value, number, timezone, buf.as_mut_ptr(), 0)
                },
                ERR_BUF_SMALL
            );
            let n = unsafe {
                zlm_amf0_encode_prefix(marker, value, number, timezone, buf.as_mut_ptr(), buf.len())
            };
            assert!(n > 0);
            let mut field = ZlmAmfField::default();
            assert_eq!(
                unsafe {
                    zlm_amf_read_field(buf[1..].as_ptr(), n as usize - 1, 0, marker, &mut field)
                },
                0
            );
            assert_eq!(field.consumed, n as usize - 1);
            assert_eq!((field.number, field.timezone), (number, timezone));
            if marker != 11 {
                assert_eq!(field.value as usize, value);
            }
        }
    }

    #[test]
    fn typed_offsets_and_raw_strings() {
        let mut field = ZlmAmfField::default();
        let bytes = [0, 2, 255, 0];
        for (len, consumed) in [(0, 0), (1, 0), (2, 2), (3, 2)] {
            assert_eq!(
                unsafe { zlm_amf_read_field(bytes.as_ptr(), len, 0, 2, &mut field) },
                ERR_TOO_SHORT
            );
            assert_eq!(field.consumed, consumed);
        }
        assert_eq!(
            unsafe { zlm_amf_read_field(bytes.as_ptr(), 4, 0, 2, &mut field) },
            0
        );
        assert_eq!((field.consumed, field.value), (4, 2));
        let u29 = [0xff; 4];
        assert_eq!(
            unsafe { zlm_amf_read_field(u29.as_ptr(), 3, 3, 4, &mut field) },
            ERR_TOO_SHORT
        );
        assert_eq!(field.consumed, 3);
        assert_eq!(
            unsafe { zlm_amf_read_field(u29.as_ptr(), 4, 3, 4, &mut field) },
            0
        );
        assert_eq!((field.value, field.number), (0x1fff_ffff, -1.));
    }
}
