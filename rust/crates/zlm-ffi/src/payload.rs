//! Stateless payload operations. Packet allocation, sequence numbers and frame
//! callbacks stay with the C++ stream, so no borrowed slice crosses a callback.

use super::{input_bytes, ERR_BAD_ARGS, ERR_BUF_SMALL, ERR_TOO_SHORT};
use std::ffi::c_int;
use zlm_codec::audio::{AacRtpDecoder, AacRtpEncoder, G711RtpEncoder};
use zlm_codec::legacy::{self, JpegDecoder, JpegEncoder, Mp2vDecoder, Mp2vEncoder};
use zlm_codec::video_misc::{self, Av1Encoder, Av1Obu, Vp8Encoder, Vp9Encoder};
use zlm_codec::CodecId;

fn video_error(error: video_misc::Error) -> c_int {
    match error {
        video_misc::Error::PayloadTooShort { .. } | video_misc::Error::EmptyPacket => ERR_TOO_SHORT,
        _ => ERR_BAD_ARGS,
    }
}

#[repr(C)]
#[derive(Default)]
pub struct ZlmPayloadFragment {
    pub size: usize,
    pub header: [u8; 4],
    pub header_size: u8,
    pub marker: u8,
    pub key_pos: u8,
}

/// Plan one fragment within the RTP payload budget. CodecInvalid denotes the
/// CommonRtp framing used by Opus, L16 and dynamic G711, without a descriptor.
///
/// # Safety
/// out must be aligned and writable for one fragment.
#[no_mangle]
pub unsafe extern "C" fn zlm_payload_fragment(
    codec: c_int,
    total: usize,
    offset: usize,
    budget: usize,
    key: u8,
    discardable: u8,
    picture_id: u16,
    out: *mut ZlmPayloadFragment,
) -> c_int {
    if out.is_null() || offset >= total {
        return ERR_BAD_ARGS;
    }
    let first = offset == 0;
    let mut fragment = ZlmPayloadFragment::default();
    let header_size = match codec {
        c if c == CodecId::Invalid as c_int => 0,
        c if c == CodecId::Aac as c_int => {
            fragment.header = AacRtpEncoder::au_header(total);
            4
        }
        c if c == CodecId::Mp3 as c_int || c == CodecId::Mp2a as c_int => {
            fragment.header = legacy::mpeg_audio_header(offset);
            4
        }
        c if c == CodecId::Vp8 as c_int => {
            fragment.header[0] = Vp8Encoder::descriptor(discardable != 0, first);
            1
        }
        c if c == CodecId::Vp9 as c_int => 3,
        _ => return ERR_BAD_ARGS,
    };
    if budget <= header_size {
        return ERR_BUF_SMALL;
    }
    fragment.size = (total - offset).min(budget - header_size);
    fragment.header_size = header_size as u8;
    let end = fragment.size == total - offset;
    fragment.marker = u8::from(end);
    fragment.key_pos = u8::from(first && key != 0);
    if codec == CodecId::Vp9 as c_int {
        fragment.header[..3].copy_from_slice(&Vp9Encoder::descriptor(
            picture_id,
            key != 0,
            first,
            end,
        ));
    }
    unsafe { out.write(fragment) };
    0
}

#[repr(C)]
pub struct ZlmAacSection {
    pub count: usize,
    pub base: u64,
    pub step: u64,
}

#[no_mangle]
pub extern "C" fn zlm_payload_aac_section(
    hi: u8,
    lo: u8,
    previous: u64,
    stamp: u64,
) -> ZlmAacSection {
    let (count, base, step) = AacRtpDecoder::au_section([hi, lo], previous, stamp);
    ZlmAacSection { count, base, step }
}

#[no_mangle]
pub extern "C" fn zlm_payload_aac_size(hi: u8, lo: u8) -> usize {
    AacRtpDecoder::au_size([hi, lo])
}

#[repr(C)]
pub struct ZlmCommonBoundary {
    pub reset: u8,
    pub lost: u8,
    pub append: u8,
    pub dropping: u8,
}

#[no_mangle]
pub extern "C" fn zlm_payload_common_boundary(
    changed: u8,
    buffered: usize,
    limit: usize,
    last_seq: u16,
    seq: u16,
    dropping: u8,
    marker: u8,
) -> ZlmCommonBoundary {
    let gap = last_seq != 0 && last_seq.wrapping_add(1) != seq;
    let (reset, lost) = legacy::common_boundary(changed != 0, buffered, limit, gap);
    let drop = lost || (!reset && dropping != 0);
    ZlmCommonBoundary {
        reset: reset.into(),
        lost: lost.into(),
        append: (!drop).into(),
        dropping: (drop && marker == 0).into(),
    }
}

#[repr(C)]
pub struct ZlmG711Layout {
    pub bytes: u32,
    pub pts: u64,
}

#[no_mangle]
pub extern "C" fn zlm_payload_g711_layout(
    bytes: u32,
    duration: u32,
    channels: i32,
    bits: i32,
    rate: i32,
    pending: usize,
    pts: u64,
) -> ZlmG711Layout {
    let (bytes, pts) =
        G711RtpEncoder::packet_layout(bytes, duration, channels, bits, rate, pending, pts);
    ZlmG711Layout { bytes, pts }
}

#[repr(C)]
#[derive(Default)]
pub struct ZlmPayloadDescriptor {
    pub size: usize,
    pub offset: u16,
    pub start: u8,
    pub end: u8,
    pub key_pos: u8,
    pub picture_type: u8,
}

/// Parse a VPx or RFC 2250 descriptor without taking ownership of the payload.
///
/// # Safety
/// data must be readable for len bytes. out must be aligned, writable and disjoint.
#[no_mangle]
pub unsafe extern "C" fn zlm_payload_descriptor(
    codec: c_int,
    data: *const u8,
    len: usize,
    marker: u8,
    out: *mut ZlmPayloadDescriptor,
) -> c_int {
    let Some(payload) = (unsafe { input_bytes(data, len) }) else {
        return ERR_BAD_ARGS;
    };
    if out.is_null() {
        return ERR_BAD_ARGS;
    }
    let mut desc = ZlmPayloadDescriptor::default();
    if codec == CodecId::Mp3 as c_int || codec == CodecId::Mp2a as c_int {
        let Some((offset, body)) = legacy::mpeg_audio_payload(payload) else {
            return ERR_TOO_SHORT;
        };
        desc.size = len - body.len();
        desc.offset = offset;
    } else if codec == CodecId::Mp2v as c_int {
        let Some((size, kind)) = Mp2vDecoder::payload_header(payload) else {
            return ERR_TOO_SHORT;
        };
        desc.size = size;
        desc.picture_type = kind;
    } else {
        let parsed = if codec == CodecId::Vp8 as c_int {
            video_misc::vp8_fragment(payload, marker != 0)
        } else if codec == CodecId::Vp9 as c_int {
            video_misc::vp9_fragment(payload)
        } else {
            return ERR_BAD_ARGS;
        };
        let fragment = match parsed {
            Ok(fragment) => fragment,
            Err(err) => return video_error(err),
        };
        if codec == CodecId::Vp9 as c_int && fragment.data.is_empty() {
            return ERR_TOO_SHORT;
        }
        desc.size = len - fragment.data.len();
        desc.start = fragment.start.into();
        desc.end = fragment.end.into();
        desc.key_pos = fragment.key_pos().into();
    }
    unsafe { out.write(desc) };
    0
}

/// # Safety
/// data must be readable for len bytes. header must be writable for four non-overlapping bytes.
#[no_mangle]
pub unsafe extern "C" fn zlm_payload_mp2v_picture(
    data: *const u8,
    len: usize,
    header: *mut u8,
) -> c_int {
    let Some(frame) = (unsafe { input_bytes(data, len) }) else {
        return ERR_BAD_ARGS;
    };
    if header.is_null() {
        return ERR_BAD_ARGS;
    }
    unsafe {
        header
            .cast::<[u8; 4]>()
            .write(Mp2vEncoder::picture_descriptor(frame))
    };
    0
}

#[repr(C)]
pub struct ZlmJpegHeader {
    pub offset: u32,
    pub kind: u8,
    pub quality: u8,
    pub width: u8,
    pub height: u8,
}

/// # Safety
/// data must be readable for len bytes. out must be aligned, writable and disjoint.
#[no_mangle]
pub unsafe extern "C" fn zlm_payload_jpeg_parse(
    data: *const u8,
    len: usize,
    out: *mut ZlmJpegHeader,
) -> c_int {
    let Some(payload) = (unsafe { input_bytes(data, len) }) else {
        return ERR_BAD_ARGS;
    };
    if out.is_null() {
        return ERR_BAD_ARGS;
    }
    let Some((offset, kind, quality, width, height)) = JpegDecoder::main_header(payload) else {
        return ERR_TOO_SHORT;
    };
    unsafe {
        out.write(ZlmJpegHeader {
            offset,
            kind,
            quality,
            width,
            height,
        })
    };
    0
}

/// # Safety
/// header must be writable for eight bytes.
#[no_mangle]
pub unsafe extern "C" fn zlm_payload_jpeg_write(
    header: *mut u8,
    offset: u32,
    kind: u8,
    width: u8,
    height: u8,
) -> c_int {
    if header.is_null() {
        return ERR_BAD_ARGS;
    }
    unsafe {
        header
            .cast::<[u8; 8]>()
            .write(JpegEncoder::main_header(offset, kind, width, height))
    };
    0
}

#[repr(C)]
pub struct ZlmAv1Obu {
    pub consumed: usize,
    pub payload_size: usize,
    pub header: u8,
    pub extension: u8,
    pub has_extension: u8,
    pub has_size: u8,
    pub keep: u8,
}

/// # Safety
/// data must be readable for len bytes. out must be aligned, writable and disjoint.
#[no_mangle]
pub unsafe extern "C" fn zlm_payload_av1_obu(
    data: *const u8,
    len: usize,
    out: *mut ZlmAv1Obu,
) -> c_int {
    let Some(mut remaining) = (unsafe { input_bytes(data, len) }) else {
        return ERR_BAD_ARGS;
    };
    if out.is_null() {
        return ERR_BAD_ARGS;
    }
    let obu = match Av1Obu::read(&mut remaining) {
        Ok(obu) => obu,
        Err(err) => return video_error(err),
    };
    unsafe {
        out.write(ZlmAv1Obu {
            consumed: len - remaining.len(),
            payload_size: obu.payload.len(),
            header: obu.header,
            extension: obu.extension.unwrap_or(0),
            has_extension: obu.extension.is_some().into(),
            has_size: (obu.header & 2 != 0).into(),
            keep: (!matches!(obu.kind(), 2 | 8 | 15)).into(),
        })
    };
    0
}

#[no_mangle]
pub extern "C" fn zlm_payload_av1_aggregation(z: u8, y: u8, count: u8, new_sequence: u8) -> u8 {
    Av1Encoder::aggregation_header(z != 0, y != 0, count, new_sequence != 0)
}

/// Return the prefix length, or write the prefix when dst is non-null.
///
/// # Safety
/// A non-null dst must be writable for capacity bytes.
#[no_mangle]
pub unsafe extern "C" fn zlm_payload_av1_leb_write(
    value: u64,
    dst: *mut u8,
    capacity: usize,
) -> c_int {
    if dst.is_null() {
        return video_misc::leb128_size(value) as c_int;
    }
    let (bytes, used) = video_misc::leb128_bytes(value);
    if used > capacity {
        return ERR_BUF_SMALL;
    }
    unsafe { dst.copy_from_nonoverlapping(bytes.as_ptr(), used) };
    used as c_int
}

/// Return the number of bytes consumed, at most eight for AV1.
///
/// # Safety
/// data must be readable for len bytes. value must be aligned, writable and disjoint.
#[no_mangle]
pub unsafe extern "C" fn zlm_payload_av1_leb_read(
    data: *const u8,
    len: usize,
    value: *mut u64,
) -> c_int {
    let Some(payload) = (unsafe { input_bytes(data, len) }) else {
        return ERR_BAD_ARGS;
    };
    if value.is_null() {
        return ERR_BAD_ARGS;
    }
    let Some((number, used)) = video_misc::decode_leb128(payload) else {
        return ERR_TOO_SHORT;
    };
    unsafe { value.write(number) };
    used as c_int
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn audio_fragments_match_packetizers() {
        use zlm_codec::audio::OpusRtpEncoder;
        for len in [1, 12, 13, 16, 17, 1500, 8191] {
            let frame: Vec<_> = (0..len).map(|i| i as u8).collect();
            for (codec, packets) in [
                (
                    CodecId::Aac,
                    AacRtpEncoder::new(1, 97).encode_packets(&frame, 100, 28),
                ),
                (
                    CodecId::Invalid,
                    OpusRtpEncoder::new(1, 97).encode_packets(&frame, 100, 28),
                ),
            ] {
                let mut offset = 0;
                for packet in packets {
                    let mut fragment = ZlmPayloadFragment::default();
                    let rc = unsafe {
                        zlm_payload_fragment(
                            codec as c_int,
                            len,
                            offset,
                            16,
                            1,
                            0,
                            0,
                            &mut fragment,
                        )
                    };
                    assert_eq!(rc, 0);
                    let (header, bytes) = packet.payload.split_at(fragment.header_size as usize);
                    assert_eq!(header, &fragment.header[..header.len()]);
                    assert_eq!(bytes, &frame[offset..offset + fragment.size]);
                    assert_eq!(fragment.marker != 0, packet.marker);
                    assert_eq!(fragment.key_pos != 0, offset == 0);
                    offset += fragment.size;
                }
                assert_eq!(offset, len);
            }
        }
        let mut part = ZlmPayloadFragment::default();
        assert_eq!(
            unsafe { zlm_payload_fragment(CodecId::Aac as c_int, 8, 0, 4, 0, 0, 0, &mut part) },
            ERR_BUF_SMALL
        );
    }

    #[test]
    fn streaming_audio_timing_and_loss() {
        let section = zlm_payload_aac_section(0, 33, 100, 140);
        assert_eq!((section.count, section.base, section.step), (2, 100, 20));
        assert_eq!(zlm_payload_aac_section(0, 16, 100, 99).step, 0);
        assert_eq!(zlm_payload_aac_section(0, 16, 100, 201).step, 0);
        assert_eq!(zlm_payload_aac_size(0xff, 0xff), 8191);
        let first = zlm_payload_g711_layout(0, 40, 2, 16, 8000, 0, 101);
        assert_eq!((first.bytes, first.pts), (640, 101));
        let second = zlm_payload_g711_layout(first.bytes, 60, 2, 16, 8000, 320, 111);
        assert_eq!((second.bytes, second.pts), (640, 81));
        let lost = zlm_payload_common_boundary(0, 2048, 2048, 11, 13, 0, 1);
        assert_eq!((lost.lost, lost.append, lost.dropping), (1, 0, 0));
        let reset = zlm_payload_common_boundary(0, 2049, 2048, 11, 13, 1, 0);
        assert_eq!((reset.reset, reset.lost, reset.append), (1, 0, 1));
        for (last, seq) in [(u16::MAX, 0), (0, 42)] {
            assert_eq!(
                zlm_payload_common_boundary(0, 1, 2048, last, seq, 0, 0).append,
                1
            );
        }
    }

    #[test]
    fn payload_descriptor_boundaries() {
        let mut desc = ZlmPayloadDescriptor::default();
        for (codec, bytes, size, key, end) in [
            (CodecId::Vp8, &[0x90, 0xf0, 0x80, 7, 1, 4, 2][..], 6, 1, 1),
            (CodecId::Vp8, &[0x10], 1, 0, 1),
            (CodecId::Vp9, &[0x88, 0x80, 0x03, 1], 3, 1, 0),
            (CodecId::Vp9, &[0x4c, 1], 1, 0, 1),
            (CodecId::Mp2v, &[4, 0, 3, 0, 0, 0, 0, 0, 1], 8, 0, 0),
        ] {
            let rc = unsafe {
                zlm_payload_descriptor(codec as c_int, bytes.as_ptr(), bytes.len(), 1, &mut desc)
            };
            assert_eq!(rc, 0);
            assert_eq!((desc.size, desc.key_pos, desc.end), (size, key, end));
        }
        for (codec, bytes) in [
            (CodecId::Vp9, &[0x0c][..]),
            (CodecId::Vp8, &[0x80, 0x80, 0x80]),
            (CodecId::Mp2v, &[4, 0, 0, 0, 1]),
            (CodecId::Mp2a, &[0, 0, 0, 0]),
        ] {
            let rc = unsafe {
                zlm_payload_descriptor(codec as c_int, bytes.as_ptr(), bytes.len(), 0, &mut desc)
            };
            assert_eq!(rc, ERR_TOO_SHORT);
        }
    }

    #[test]
    fn av1_leb_and_obu_boundaries() {
        let mut buf = [0u8; 8];
        let mut value = 0;
        for n in [0, 127, 128, 16_384, (1_u64 << 56) - 1] {
            let count = unsafe { zlm_payload_av1_leb_write(n, buf.as_mut_ptr(), buf.len()) };
            assert_eq!(
                unsafe { zlm_payload_av1_leb_read(buf.as_ptr(), count as usize, &mut value) },
                count
            );
            assert_eq!(value, n);
            assert_eq!(
                unsafe { zlm_payload_av1_leb_read(buf.as_ptr(), count as usize - 1, &mut value) },
                ERR_TOO_SHORT
            );
        }
        let mut out = std::mem::MaybeUninit::uninit();
        let bytes = [0x0e, 0x20, 1, 0xaa, 0x30];
        assert_eq!(
            unsafe { zlm_payload_av1_obu(bytes.as_ptr(), 3, out.as_mut_ptr()) },
            ERR_TOO_SHORT
        );
        assert_eq!(
            unsafe { zlm_payload_av1_obu(bytes.as_ptr(), bytes.len(), out.as_mut_ptr()) },
            0
        );
        let obu = unsafe { out.assume_init() };
        assert_eq!(
            (obu.consumed, obu.payload_size, obu.extension, obu.keep),
            (4, 1, 0x20, 1)
        );
    }
}
