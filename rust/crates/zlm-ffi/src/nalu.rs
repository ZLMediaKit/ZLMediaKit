//! Stateless H.26x payload operations. No Rust allocation or callback on the packet path.

use super::{input_bytes, ERR_BAD_ARGS, ERR_TOO_SHORT};
use std::ffi::c_int;
use zlm_codec::{h264::H264Decoder, h265::H265Decoder, NaluMode};

#[repr(C)]
pub struct ZlmNaluPart {
    pub offset: usize,
    pub len: usize,
    pub header: [u8; 3],
    pub header_len: u8,
}

/// Build one payload from header[0..header_len] followed by len input bytes at offset.
/// Pass cursor=0 first, then offset+len until it equals the input length.
/// # Safety
/// data must be readable for len bytes. out must be aligned, writable and disjoint from data.
#[no_mangle]
pub unsafe extern "C" fn zlm_nalu_pack(
    data: *const u8,
    len: usize,
    cap: usize,
    cursor: usize,
    hevc: u8,
    stap_a: u8,
    out: *mut ZlmNaluPart,
) -> c_int {
    let mode = match (hevc, stap_a) {
        (0, 0) => NaluMode::H264,
        (0, 1) => NaluMode::StapA,
        (1, 0) => NaluMode::H265,
        _ => return ERR_BAD_ARGS,
    };
    let Some(nal) = (unsafe { input_bytes(data, len) }) else {
        return ERR_BAD_ARGS;
    };
    if out.is_null() {
        return ERR_BAD_ARGS;
    }
    let Some(mut part) = mode.packet(nal, cap, cursor) else {
        return ERR_BAD_ARGS;
    };
    // H265RtpEncoder emits a constant FU indicator byte; the Rust-native API preserves F/LayerId.
    if mode == NaluMode::H265 && part.header_len != 0 {
        part.header[0] = 49 << 1;
    }
    unsafe {
        out.write(ZlmNaluPart {
            offset: part.offset,
            len: part.len,
            header: part.header,
            header_len: part.header_len as u8,
        });
    }
    0
}

/// Return the size of one complete STAP-A/AP unit, excluding its two-byte length field.
/// # Safety
/// data starts at the length field and must be readable for len bytes.
#[no_mangle]
pub unsafe extern "C" fn zlm_nalu_aggregate_unit(data: *const u8, len: usize) -> c_int {
    let Some(data) = (unsafe { input_bytes(data, len) }) else {
        return ERR_BAD_ARGS;
    };
    match zlm_codec::aggregate_unit(data) {
        Some(unit) => unit.len() as c_int,
        None => ERR_TOO_SHORT,
    }
}

#[repr(C)]
pub struct ZlmNaluFu {
    pub nal: [u8; 2],
    pub start: u8,
    pub end: u8,
}

/// Restore the original NAL header and extract FU flags. H.264 uses only nal[0].
/// # Safety
/// data must be readable for len bytes. out must be aligned, writable and disjoint from data.
#[no_mangle]
pub unsafe extern "C" fn zlm_nalu_unpack_fu(
    data: *const u8,
    len: usize,
    hevc: u8,
    out: *mut ZlmNaluFu,
) -> c_int {
    let Some(data) = (unsafe { input_bytes(data, len) }) else {
        return ERR_BAD_ARGS;
    };
    if out.is_null() {
        return ERR_BAD_ARGS;
    }
    let header = match hevc {
        0 => H264Decoder::fu_header(data),
        1 if data.len() < 4 => return ERR_TOO_SHORT,
        1 => H265Decoder::fu_header(data),
        _ => return ERR_BAD_ARGS,
    };
    let Some(header) = header else {
        return ERR_TOO_SHORT;
    };
    unsafe {
        out.write(ZlmNaluFu {
            nal: header.nal,
            start: header.start.into(),
            end: header.end.into(),
        });
    }
    0
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::ptr;

    #[test]
    fn cpp_fu_preserves_receive_layer_but_not_transmit_layer() {
        let mut nal = [0xa7; 17];
        nal[1] = 9;
        let mut part = ZlmNaluPart {
            offset: 0,
            len: 0,
            header: [0; 3],
            header_len: 0,
        };
        let mut fu = ZlmNaluFu {
            nal: [0; 2],
            start: 0,
            end: 0,
        };
        unsafe {
            assert_eq!(
                zlm_nalu_pack(nal.as_ptr(), nal.len(), 16, 0, 1, 0, &mut part),
                0
            );
            assert_eq!(
                (part.header, part.offset, part.len),
                ([0x62, 9, 0x93], 2, 13)
            );
            assert_eq!(
                zlm_nalu_pack(nal.as_ptr(), nal.len(), 16, 15, 1, 0, &mut part),
                0
            );
            assert_eq!(
                (part.header, part.offset, part.len),
                ([0x62, 9, 0x53], 15, 2)
            );
            let data = [0xe3, 9, 0x93, 0x80];
            assert_eq!(zlm_nalu_unpack_fu(data.as_ptr(), data.len(), 1, &mut fu), 0);
            assert_eq!((fu.nal, fu.start, fu.end), ([0xa7, 9], 1, 0));
            assert_eq!(
                zlm_nalu_unpack_fu(data.as_ptr(), 3, 1, &mut fu),
                ERR_TOO_SHORT
            );
            let avc = [0x7c, 0xc5];
            assert_eq!(zlm_nalu_unpack_fu(avc.as_ptr(), avc.len(), 0, &mut fu), 0);
            assert_eq!((fu.nal[0], fu.start, fu.end), (0x65, 1, 1));
        }
    }

    #[test]
    fn lengths_and_ffi_errors() {
        let data = [0, 2, 0x67, 0x42];
        unsafe {
            assert_eq!(zlm_nalu_aggregate_unit(data.as_ptr(), data.len()), 2);
            assert_eq!(zlm_nalu_aggregate_unit(data.as_ptr(), 3), ERR_TOO_SHORT);
            assert_eq!(zlm_nalu_aggregate_unit(ptr::null(), 0), ERR_BAD_ARGS);
            assert_eq!(
                zlm_nalu_unpack_fu(data.as_ptr(), 4, 1, ptr::null_mut()),
                ERR_BAD_ARGS
            );
            assert_eq!(
                zlm_nalu_pack(data.as_ptr(), 4, 16, 0, 0, 0, ptr::null_mut()),
                ERR_BAD_ARGS
            );
        }
    }
}
