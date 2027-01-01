//! Byte-oriented text adapters. All offsets are relative to the current input.

use super::{input_bytes, ERR_BAD_ARGS, ERR_BUF_SMALL, ERR_TOO_SHORT};
use std::ffi::{c_char, c_int};
use std::ops::Range;
use std::panic::{catch_unwind, UnwindSafe};
use zlm_parser::{http, sdp, url};

#[repr(C)]
pub struct ZlmTextSpan {
    pub offset: usize,
    pub len: usize,
}

impl From<Range<usize>> for ZlmTextSpan {
    fn from(range: Range<usize>) -> Self {
        Self {
            offset: range.start,
            len: range.len(),
        }
    }
}

// The public functions all borrow a byte slice and write a single result. Keep
// the pointer checks and unwind boundary independent of the protocol grammar.
unsafe fn parse<T>(
    data: *const c_char,
    len: usize,
    out: *mut T,
    parser: impl FnOnce(&[u8]) -> Result<T, c_int> + UnwindSafe,
) -> c_int {
    let Some(input) = (unsafe { input_bytes(data.cast(), len) }) else {
        return ERR_BAD_ARGS;
    };
    if out.is_null() {
        return ERR_BAD_ARGS;
    }
    match catch_unwind(|| parser(input)) {
        Ok(Ok(value)) => {
            unsafe { out.write(value) };
            0
        }
        Ok(Err(err)) => err,
        Err(_) => ERR_BAD_ARGS,
    }
}

/// Returns the offset after CRLF CRLF, or ERR_TOO_SHORT for a partial header.
///
/// # Safety
/// data is readable for len bytes; out is aligned, writable and disjoint.
#[no_mangle]
pub unsafe extern "C" fn zlm_http_header_end(
    data: *const c_char,
    len: usize,
    out: *mut usize,
) -> c_int {
    unsafe {
        parse(data, len, out, |input| {
            http::header_end(input).ok_or(ERR_TOO_SHORT)
        })
    }
}

/// Parse an HTTP chunk-size line. The caller supplies the maximum data length.
///
/// # Safety
/// data is readable for len bytes; out is aligned, writable and disjoint.
#[no_mangle]
pub unsafe extern "C" fn zlm_http_chunk_size(
    data: *const c_char,
    len: usize,
    limit: usize,
    out: *mut usize,
) -> c_int {
    unsafe {
        parse(data, len, out, |input| {
            let line = input.strip_suffix(b"\r\n").unwrap_or(input);
            let size = http::chunk_size(line).map_err(|_| ERR_BAD_ARGS)?;
            if size > limit {
                return Err(ERR_BUF_SMALL);
            }
            Ok(size)
        })
    }
}

#[repr(C)]
pub struct ZlmHttpStartLine {
    pub method: ZlmTextSpan,
    pub url: ZlmTextSpan,
    pub params: ZlmTextSpan,
    pub protocol: ZlmTextSpan,
    pub consumed: usize,
}

/// Parse an HTTP/RTSP request or status line without interpreting the body.
///
/// # Safety
/// data is readable for len bytes; out is aligned, writable and disjoint.
#[no_mangle]
pub unsafe extern "C" fn zlm_http_start_line(
    data: *const c_char,
    len: usize,
    out: *mut ZlmHttpStartLine,
) -> c_int {
    unsafe {
        parse(data, len, out, |input| {
            let line = http::start_line(input).ok_or(ERR_BAD_ARGS)?;
            Ok(ZlmHttpStartLine {
                method: line.method.into(),
                url: line.url.into(),
                params: line.params.into(),
                protocol: line.protocol.into(),
                consumed: line.consumed,
            })
        })
    }
}

#[repr(C)]
pub struct ZlmHttpField {
    pub key: ZlmTextSpan,
    pub value: ZlmTextSpan,
    pub consumed: usize,
}

/// A zero-length key denotes the empty CRLF ending the header.
///
/// # Safety
/// data is readable for len bytes; out is aligned, writable and disjoint.
#[no_mangle]
pub unsafe extern "C" fn zlm_http_field(
    data: *const c_char,
    len: usize,
    out: *mut ZlmHttpField,
) -> c_int {
    unsafe {
        parse(data, len, out, |input| {
            let field = http::header_field(input).ok_or(ERR_BAD_ARGS)?;
            Ok(ZlmHttpField {
                key: field.key.into(),
                value: field.value.into(),
                consumed: field.consumed,
            })
        })
    }
}

pub const ZLM_URL_PATH: u8 = 0;
pub const ZLM_URL_COMPONENT: u8 = 1;
pub const ZLM_URL_USER_INFO: u8 = 2;

/// Encode or decode arbitrary bytes. Reserve len bytes for decoding, 3*len
/// for encoding. The result is length-delimited and may contain NUL.
///
/// # Safety
/// data is readable for len bytes; output points to capacity initialized,
/// writable bytes. written is aligned and writable. All buffers are disjoint.
#[no_mangle]
pub unsafe extern "C" fn zlm_url_codec(
    data: *const c_char,
    len: usize,
    part: u8,
    decode: bool,
    output: *mut c_char,
    capacity: usize,
    written: *mut usize,
) -> c_int {
    let part = match part {
        ZLM_URL_PATH => url::UrlPart::Path,
        ZLM_URL_COMPONENT => url::UrlPart::Component,
        ZLM_URL_USER_INFO => url::UrlPart::UserInfo,
        _ => return ERR_BAD_ARGS,
    };
    if output.is_null() || capacity > isize::MAX as usize {
        return ERR_BAD_ARGS;
    }
    if len > capacity / if decode { 1 } else { 3 } {
        return ERR_BUF_SMALL;
    }
    unsafe {
        parse(data, len, written, |input| {
            let out = std::slice::from_raw_parts_mut(output.cast::<u8>(), capacity);
            let mut n = 0;
            let put = |byte| {
                out[n] = byte;
                n += 1;
            };
            if decode {
                url::decode_bytes(input, part, put);
            } else {
                url::encode_bytes(input, part, put);
            }
            Ok(n)
        })
    }
}

#[repr(C)]
pub struct ZlmSdpLine {
    pub line: ZlmTextSpan,
    pub consumed: usize,
    pub is_media: bool,
}

/// Skip ignored lines. ERR_TOO_SHORT means no more fields.
///
/// # Safety
/// data is readable for len bytes; out is aligned, writable and disjoint.
#[no_mangle]
pub unsafe extern "C" fn zlm_sdp_next_line(
    data: *const c_char,
    len: usize,
    webrtc: bool,
    out: *mut ZlmSdpLine,
) -> c_int {
    unsafe {
        parse(data, len, out, |input| {
            let item = sdp::next_line(input, webrtc).ok_or(ERR_TOO_SHORT)?;
            Ok(ZlmSdpLine {
                line: item.line.into(),
                consumed: item.consumed,
                is_media: item.is_media,
            })
        })
    }
}

#[repr(C)]
pub struct ZlmSdpAttribute {
    pub key: ZlmTextSpan,
    pub value: ZlmTextSpan,
}

/// Split the bytes after a= into the attribute name and optional value.
///
/// # Safety
/// data is readable for len bytes; out is aligned, writable and disjoint.
#[no_mangle]
pub unsafe extern "C" fn zlm_sdp_attribute(
    data: *const c_char,
    len: usize,
    webrtc: bool,
    out: *mut ZlmSdpAttribute,
) -> c_int {
    unsafe {
        parse(data, len, out, |input| {
            let (key, value) = sdp::attribute(input, webrtc);
            Ok(ZlmSdpAttribute {
                key: key.into(),
                value: value.into(),
            })
        })
    }
}

#[repr(C)]
pub struct ZlmSdpMedia {
    pub media_type: ZlmTextSpan,
    pub port: u16,
    pub proto: ZlmTextSpan,
    pub formats: ZlmTextSpan,
    pub pt: i32,
}

/// RTSP consumes the first numeric pt; WebRTC consumes all formats.
///
/// # Safety
/// data is readable for len bytes; out is aligned, writable and disjoint.
#[no_mangle]
pub unsafe extern "C" fn zlm_sdp_media(
    data: *const c_char,
    len: usize,
    webrtc: bool,
    out: *mut ZlmSdpMedia,
) -> c_int {
    unsafe {
        parse(data, len, out, |input| {
            let fields = sdp::media_fields(input, webrtc).ok_or(ERR_BAD_ARGS)?;
            Ok(ZlmSdpMedia {
                media_type: fields.media_type.into(),
                port: fields.port,
                proto: fields.proto.into(),
                formats: fields.formats.into(),
                pt: fields.pt,
            })
        })
    }
}

#[repr(C)]
pub struct ZlmSdpFmtp {
    pub pt: i32,
    pub params: ZlmTextSpan,
    pub has_params: bool,
}

/// Split the payload prefix without normalizing the parameter list.
///
/// # Safety
/// data is readable for len bytes; out is aligned, writable and disjoint.
#[no_mangle]
pub unsafe extern "C" fn zlm_sdp_fmtp(
    data: *const c_char,
    len: usize,
    webrtc: bool,
    out: *mut ZlmSdpFmtp,
) -> c_int {
    unsafe {
        parse(data, len, out, |input| {
            let fields = sdp::fmtp_fields(input, webrtc).ok_or(ERR_BAD_ARGS)?;
            Ok(ZlmSdpFmtp {
                pt: fields.pt,
                has_params: fields.params.is_some(),
                params: fields.params.unwrap_or_default().into(),
            })
        })
    }
}

#[repr(C)]
pub struct ZlmSdpRtpMap {
    pub pt: i32,
    pub codec: ZlmTextSpan,
    pub clock_rate: i32,
    pub channels: i32,
    pub has_channels: bool,
}

/// An empty codec denotes a payload type without a usable mapping.
///
/// # Safety
/// data is readable for len bytes; out is aligned, writable and disjoint.
#[no_mangle]
pub unsafe extern "C" fn zlm_sdp_rtpmap(
    data: *const c_char,
    len: usize,
    webrtc: bool,
    out: *mut ZlmSdpRtpMap,
) -> c_int {
    unsafe {
        parse(data, len, out, |input| {
            let map = sdp::rtpmap_fields(input, webrtc).ok_or(ERR_BAD_ARGS)?;
            Ok(ZlmSdpRtpMap {
                pt: map.pt,
                codec: map.codec.into(),
                clock_rate: map.clock_rate,
                channels: map.channels.unwrap_or_default(),
                has_channels: map.channels.is_some(),
            })
        })
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::ptr;

    #[test]
    fn rejected_text_calls_leave_output_untouched() {
        let mut count = 42;
        let mut out = [99u8; 2];
        let raw = b"/";
        unsafe {
            assert_eq!(
                zlm_http_header_end(ptr::null(), 1, &mut count),
                ERR_BAD_ARGS
            );
            assert_eq!(
                zlm_http_header_end(raw.as_ptr().cast(), 1, &mut count),
                ERR_TOO_SHORT
            );
            assert_eq!(
                zlm_http_start_line(raw.as_ptr().cast(), 1, ptr::null_mut()),
                ERR_BAD_ARGS
            );
            assert_eq!(
                zlm_url_codec(
                    raw.as_ptr().cast(),
                    1,
                    ZLM_URL_COMPONENT,
                    false,
                    out.as_mut_ptr().cast(),
                    out.len(),
                    &mut count
                ),
                ERR_BUF_SMALL
            );
            assert_eq!(
                zlm_url_codec(
                    raw.as_ptr().cast(),
                    1,
                    99,
                    true,
                    out.as_mut_ptr().cast(),
                    out.len(),
                    &mut count
                ),
                ERR_BAD_ARGS
            );
        }
        assert_eq!(count, 42);
        assert_eq!(out, [99; 2]);
    }

    #[test]
    fn url_output_is_binary_and_bounded() {
        let raw = b"+%00%FE";
        let mut out = [99u8; 7];
        let mut count = 0;
        let status = unsafe {
            zlm_url_codec(
                raw.as_ptr().cast(),
                raw.len(),
                ZLM_URL_COMPONENT,
                true,
                out.as_mut_ptr().cast(),
                out.len(),
                &mut count,
            )
        };
        assert_eq!(status, 0);
        assert_eq!(&out[..count], b" \0\xfe");
        assert_eq!(out[count], 99);
    }
}
