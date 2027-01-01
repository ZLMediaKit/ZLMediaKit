//! C ABI：-1 数据过短，-2 版本错误，-3 参数或格式错误，-4 缓冲区不足。
//! 输入只在调用期间借用；调用方不得释放 Rust 句柄持有的输出缓冲区。

#![deny(unsafe_op_in_unsafe_fn)]

pub mod feedback;
pub mod mpeg;
pub mod nalu;
pub mod payload;
pub mod playlist;
pub mod rtmp;
pub mod text;
pub mod timing;

use std::ffi::{c_char, c_int, c_void};
use std::panic::{catch_unwind, AssertUnwindSafe};
use zlm_codec::h264::{H264Decoder, H264Encoder};
use zlm_codec::{CodecId, Frame};
use zlm_parser::http::{HttpError, HttpSplitter};
use zlm_rtp::{Error, PacketSorter, RtcpPacket, RtpPacket};
use zlm_ts::{hls::HlsSegmenter, ts::TsMuxer};

pub const ERR_TOO_SHORT: c_int = -1;
pub const ERR_BAD_VERSION: c_int = -2;
pub const ERR_BAD_ARGS: c_int = -3;
pub const ERR_BUF_SMALL: c_int = -4;

fn map_err(e: Error) -> c_int {
    match e {
        Error::TooShort { .. } | Error::InvalidRtcpLength => ERR_TOO_SHORT,
        Error::InvalidVersion(_) => ERR_BAD_VERSION,
        Error::UnknownRtcpType(_) | Error::InvalidPadding { .. } => ERR_BAD_ARGS,
    }
}

fn output_count(n: usize, capacity: usize) -> Result<c_int, c_int> {
    if n > capacity {
        return Err(ERR_BUF_SMALL);
    }
    c_int::try_from(n).map_err(|_| ERR_BUF_SMALL)
}

// 调用方保证非空指针在借用期内指向同一分配中连续、已初始化、只读的 len 字节。
unsafe fn input_bytes<'a>(data: *const u8, len: usize) -> Option<&'a [u8]> {
    if data.is_null() || len > isize::MAX as usize {
        return None;
    }
    Some(unsafe { std::slice::from_raw_parts(data, len) })
}

/// 解析 RTP，成功返回 0。payload 借用输入，在原始数据失效时失效。
///
/// # Safety
/// data 可读 len 字节，所有输出指针须对齐、可写且与输入及彼此不重叠。
#[no_mangle]
pub unsafe extern "C" fn zlm_rtp_parse(
    data: *const u8,
    len: usize,
    out_version: *mut u8,
    out_pt: *mut u8,
    out_seq: *mut u16,
    out_ts: *mut u32,
    out_ssrc: *mut u32,
    out_payload: *mut *const u8,
    out_payload_len: *mut usize,
) -> c_int {
    let Some(data) = (unsafe { input_bytes(data, len) }) else {
        return ERR_BAD_ARGS;
    };
    if out_version.is_null()
        || out_pt.is_null()
        || out_seq.is_null()
        || out_ts.is_null()
        || out_ssrc.is_null()
        || out_payload.is_null()
        || out_payload_len.is_null()
    {
        return ERR_BAD_ARGS;
    }
    let pkt = match RtpPacket::parse(data) {
        Ok(pkt) => pkt,
        Err(e) => return map_err(e),
    };
    unsafe {
        out_version.write(pkt.header.version);
        out_pt.write(pkt.header.payload_type);
        out_seq.write(pkt.header.sequence);
        out_ts.write(pkt.header.timestamp);
        out_ssrc.write(pkt.header.ssrc);
        out_payload.write(pkt.payload.as_ptr());
        out_payload_len.write(pkt.payload.len());
    }
    0
}

fn rtcp_types(
    data: &[u8],
    max_count: usize,
    mut emit: impl FnMut(usize, u8),
) -> Result<c_int, c_int> {
    let packets = RtcpPacket::parse_compound(data).map_err(map_err)?;
    let count = output_count(packets.len(), max_count)?;
    for (i, packet) in packets.iter().enumerate() {
        emit(i, packet.header.packet_type as u8);
    }
    Ok(count)
}

/// 按顺序写出复合 RTCP 的包类型，返回包数。失败时不写入。
///
/// # Safety
/// data 可读 len 字节，out_types 可写 max_count 字节且不与输入重叠。
#[no_mangle]
pub unsafe extern "C" fn zlm_rtcp_parse_compound(
    data: *const u8,
    len: usize,
    out_types: *mut u8,
    max_count: usize,
) -> c_int {
    let Some(data) = (unsafe { input_bytes(data, len) }) else {
        return ERR_BAD_ARGS;
    };
    if out_types.is_null() {
        return ERR_BAD_ARGS;
    }
    rtcp_types(data, max_count, |i, ty| unsafe {
        out_types.add(i).write(ty)
    })
    .unwrap_or_else(|code| code)
}

struct SorterEntry {
    sorter: PacketSorter<Vec<u8>>,
    ready: Vec<(u16, Vec<u8>)>,
    retry: Option<(u16, Vec<u8>)>,
}

impl SorterEntry {
    fn new(max_out_of_order: usize) -> Self {
        Self {
            sorter: PacketSorter::new(max_out_of_order),
            ready: Vec::new(),
            retry: None,
        }
    }

    fn push(&mut self, seq: u16, data: &[u8], max_out: usize) -> Result<c_int, c_int> {
        // 底层 push 已推进序号，扩容重试时只交付原批次，不能再次入队。
        if let Some((pending, input)) = &self.retry {
            if *pending != seq || input != data {
                return Err(ERR_BAD_ARGS);
            }
        } else {
            self.ready = self.sorter.push(seq, data.to_vec());
        }
        if self.ready.len() > max_out {
            // The packet that triggered a flush may still be in the reorder buffer.
            self.retry.get_or_insert_with(|| (seq, data.to_vec()));
            return Err(ERR_BUF_SMALL);
        }
        self.retry = None;
        c_int::try_from(self.ready.len()).map_err(|_| ERR_BUF_SMALL)
    }
}

/// 创建 RTP 排序器。调用方须使用 zlm_sorter_destroy 释放句柄。
#[no_mangle]
pub extern "C" fn zlm_sorter_create(max_out_of_order: usize) -> *mut c_void {
    Box::into_raw(Box::new(SorterEntry::new(max_out_of_order))).cast()
}

/// 销毁排序器并释放其缓存。
///
/// # Safety
/// sorter 须为空或独占的有效排序器句柄，只能销毁一次。
#[no_mangle]
pub unsafe extern "C" fn zlm_sorter_destroy(sorter: *mut c_void) {
    if !sorter.is_null() {
        drop(unsafe { Box::from_raw(sorter.cast::<SorterEntry>()) });
    }
}

/// 返回就绪包数。返回 -4 后须扩容并用相同序号和数据重试。
/// out_data 中的指针在下次 push 或 destroy 时失效，不得自行释放。
///
/// # Safety
/// sorter 须为独占的有效排序器句柄，data 可读 len 字节。
/// 三个输出数组各可写 max_out 个元素，须对齐且与输入及彼此不重叠。
#[no_mangle]
pub unsafe extern "C" fn zlm_sorter_push(
    sorter: *mut c_void,
    seq: u16,
    data: *const u8,
    len: usize,
    out_seqs: *mut u16,
    out_data: *mut *mut u8,
    out_lens: *mut usize,
    max_out: usize,
) -> c_int {
    if sorter.is_null() || out_seqs.is_null() || out_data.is_null() || out_lens.is_null() {
        return ERR_BAD_ARGS;
    }
    let Some(data) = (unsafe { input_bytes(data, len) }) else {
        return ERR_BAD_ARGS;
    };
    let entry = unsafe { &mut *sorter.cast::<SorterEntry>() };
    let count = match entry.push(seq, data, max_out) {
        Ok(count) => count,
        Err(code) => return code,
    };
    for (i, (seq, bytes)) in entry.ready.iter_mut().enumerate() {
        unsafe {
            out_seqs.add(i).write(*seq);
            out_data.add(i).write(bytes.as_mut_ptr());
            out_lens.add(i).write(bytes.len());
        }
    }
    count
}

/// Create a decoder for one ordered H.264 RTP stream.
#[no_mangle]
pub extern "C" fn zlm_h264dec_create() -> *mut c_void {
    Box::into_raw(Box::new(H264Decoder::new())).cast()
}

/// # Safety
/// Pass a live exclusive decoder once, or NULL.
#[no_mangle]
pub unsafe extern "C" fn zlm_h264dec_destroy(handle: *mut c_void) {
    if !handle.is_null() {
        drop(unsafe { Box::from_raw(handle.cast::<H264Decoder>()) });
    }
}

/// Feed a complete RTP packet without the RTSP interleaved header. Returns
/// the number of Annex B NALs. The callback borrows each NAL for that call only.
/// # Safety
/// Use a live exclusive decoder and len readable bytes. The callback must not
/// reenter or destroy the decoder, retain frame pointers or unwind into Rust.
#[no_mangle]
pub unsafe extern "C" fn zlm_h264dec_input(
    handle: *mut c_void,
    data: *const u8,
    len: usize,
    callback: Option<unsafe extern "C" fn(*const u8, usize, *mut c_void)>,
    userdata: *mut c_void,
) -> c_int {
    let (Some(decoder), Some(data), Some(emit)) = (
        unsafe { handle.cast::<H264Decoder>().as_mut() },
        unsafe { input_bytes(data, len) },
        callback,
    ) else {
        return ERR_BAD_ARGS;
    };
    let packet = match RtpPacket::parse(data) {
        Ok(packet) => packet,
        Err(error) => return map_err(error),
    };
    let h = packet.header;
    let packet = zlm_codec::RtpPacket {
        ssrc: h.ssrc,
        pt: h.payload_type,
        seq: h.sequence,
        timestamp: h.timestamp,
        marker: h.marker,
        payload: packet.payload,
    };
    let mut count = 0;
    decoder.decode_packet(&packet, |frame| {
        unsafe { emit(frame.data.as_ptr(), frame.data.len(), userdata) };
        count += 1;
    });
    count
}

struct H264EncoderHandle {
    enc: H264Encoder,
    pkts: Vec<Vec<u8>>,
}

impl H264EncoderHandle {
    fn new(ssrc: u32, pt: u8, mtu: usize) -> Self {
        Self {
            enc: H264Encoder::new(ssrc, pt, mtu),
            pkts: Vec::new(),
        }
    }

    fn encode(
        &mut self,
        nal: &[u8],
        pts: u32,
        marker: bool,
        max_pkts: usize,
    ) -> Result<c_int, c_int> {
        self.pkts = self.enc.encode(nal, pts, marker);
        output_count(self.pkts.len(), max_pkts)
    }
}

/// 创建 H.264 RTP 编码器。调用方须使用 zlm_h264enc_destroy 释放句柄。
#[no_mangle]
pub extern "C" fn zlm_h264enc_create(ssrc: u32, pt: u8, mtu: usize) -> *mut c_void {
    Box::into_raw(Box::new(H264EncoderHandle::new(ssrc, pt, mtu))).cast()
}

/// 销毁 H.264 编码器并释放其临时缓冲。
///
/// # Safety
/// enc 须为空或独占的有效编码器句柄，只能销毁一次。
#[no_mangle]
pub unsafe extern "C" fn zlm_h264enc_destroy(enc: *mut c_void) {
    if !enc.is_null() {
        drop(unsafe { Box::from_raw(enc.cast::<H264EncoderHandle>()) });
    }
}

/// 打包单个 NAL，返回 RTP payload 数量，不含 RTP 头。
/// 输出内容由编码器持有，须在下次 encode 或 destroy 前复制。
///
/// # Safety
/// enc 须为独占的有效编码器句柄，nal 可读 nal_len 字节。
/// 两个输出数组各可写 max_pkts 个元素，须对齐且与输入及彼此不重叠。
#[no_mangle]
pub unsafe extern "C" fn zlm_h264enc_encode(
    enc: *mut c_void,
    nal: *const u8,
    nal_len: usize,
    pts: u32,
    marker: c_int,
    out_payloads: *mut *const u8,
    out_lens: *mut usize,
    max_pkts: usize,
) -> c_int {
    if enc.is_null() || out_payloads.is_null() || out_lens.is_null() {
        return ERR_BAD_ARGS;
    }
    let Some(nal) = (unsafe { input_bytes(nal, nal_len) }) else {
        return ERR_BAD_ARGS;
    };
    let handle = unsafe { &mut *enc.cast::<H264EncoderHandle>() };
    let count = match handle.encode(nal, pts, marker != 0, max_pkts) {
        Ok(count) => count,
        Err(code) => return code,
    };
    for (i, packet) in handle.pkts.iter().enumerate() {
        unsafe {
            out_payloads.add(i).write(packet.as_ptr());
            out_lens.add(i).write(packet.len());
        }
    }
    count
}

/// Feed one H.264 NAL (raw or Annex B) in milliseconds; NULL with zero length
/// flushes the last frame. The callback receives full RTP packets including the
/// header, unlike zlm_h264enc_encode. Use a separate handle for each API.
/// # Safety
/// Use an exclusive live encoder. Input must be readable for len bytes. The
/// callback must not retain the data, reenter the encoder or unwind into Rust.
#[no_mangle]
pub unsafe extern "C" fn zlm_h264enc_input_frame(
    enc: *mut c_void,
    data: *const u8,
    len: usize,
    pts_ms: u64,
    callback: Option<unsafe extern "C" fn(*const u8, usize, *mut c_void)>,
    userdata: *mut c_void,
) -> c_int {
    let (Some(handle), Some(emit)) = (
        unsafe { enc.cast::<H264EncoderHandle>().as_mut() },
        callback,
    ) else {
        return ERR_BAD_ARGS;
    };
    let packets = if data.is_null() && len == 0 {
        handle.enc.flush()
    } else {
        let Some(nal) = (unsafe { input_bytes(data, len) }) else {
            return ERR_BAD_ARGS;
        };
        let frame = Frame::new(CodecId::H264, nal.to_vec(), pts_ms);
        if frame.payload().is_empty() {
            return ERR_BAD_ARGS;
        }
        handle.enc.input_frame(frame)
    };
    let Ok(count) = c_int::try_from(packets.len()) else {
        return ERR_BUF_SMALL;
    };
    for packet in packets {
        let bytes = packet.to_bytes();
        unsafe { emit(bytes.as_ptr(), bytes.len(), userdata) };
    }
    count
}

/// C 回调类型 zlm_http_msg_cb。header 和 body 只在回调期间有效，按长度读取。
#[allow(non_camel_case_types)]
pub type http_msg_cb =
    Option<unsafe extern "C" fn(*const c_char, usize, *const u8, usize, *mut c_void)>;

fn http_input(
    splitter: &mut HttpSplitter,
    data: &[u8],
    mut emit: impl FnMut(&[u8], &[u8]),
) -> Result<c_int, c_int> {
    // 极大 chunk 长度可能使解析器在计算边界时 panic，不允许跨 C ABI 展开。
    let messages = match catch_unwind(AssertUnwindSafe(|| splitter.input(data))) {
        Ok(Ok(messages)) => messages,
        Ok(Err(HttpError::CacheOverflow)) => {
            splitter.reset();
            return Err(ERR_BUF_SMALL);
        }
        Ok(Err(HttpError::BadChunk)) | Err(_) => {
            splitter.reset();
            return Err(ERR_BAD_ARGS);
        }
    };
    let count = output_count(messages.len(), usize::MAX)?;
    for msg in messages {
        emit(msg.header.as_bytes(), &msg.body);
    }
    Ok(count)
}

/// 创建 HTTP 增量拆分器，max_cache 为缓存字节上限。
#[no_mangle]
pub extern "C" fn zlm_http_splitter_create(max_cache: usize) -> *mut c_void {
    Box::into_raw(Box::new(HttpSplitter::new(max_cache))).cast()
}

/// 销毁拆分器及未完成的消息。
///
/// # Safety
/// s 须为空或独占的有效拆分器句柄，只能销毁一次。
#[no_mangle]
pub unsafe extern "C" fn zlm_http_splitter_destroy(s: *mut c_void) {
    if !s.is_null() {
        drop(unsafe { Box::from_raw(s.cast::<HttpSplitter>()) });
    }
}

/// 依次回调完整消息，返回消息数。缓存超限或解析错误后清空拆分状态。
///
/// # Safety
/// s 须为独占的有效拆分器句柄，data 可读 len 字节。cb 必须可调用，
/// 不可重入或销毁同一句柄，也不可向 Rust 抛出异常。userdata 原样传递。
#[no_mangle]
pub unsafe extern "C" fn zlm_http_splitter_input(
    s: *mut c_void,
    data: *const u8,
    len: usize,
    cb: http_msg_cb,
    userdata: *mut c_void,
) -> c_int {
    let Some(cb) = cb else {
        return ERR_BAD_ARGS;
    };
    let Some(data) = (unsafe { input_bytes(data, len) }) else {
        return ERR_BAD_ARGS;
    };
    let Some(splitter) = (unsafe { s.cast::<HttpSplitter>().as_mut() }) else {
        return ERR_BAD_ARGS;
    };
    http_input(splitter, data, |header, body| unsafe {
        cb(
            header.as_ptr().cast(),
            header.len(),
            body.as_ptr(),
            body.len(),
            userdata,
        )
    })
    .unwrap_or_else(|code| code)
}

struct TsHandle {
    muxer: TsMuxer,
    packets: Vec<u8>,
}

/// Start an H.264/ADTS-AAC transport stream. At least one track is required.
#[no_mangle]
pub extern "C" fn zlm_ts_create(video: c_int, audio: c_int) -> *mut c_void {
    if video == 0 && audio == 0 {
        return std::ptr::null_mut();
    }
    let mut muxer = TsMuxer::new();
    muxer.set_tracks(video != 0, audio != 0);
    Box::into_raw(Box::new(TsHandle {
        muxer,
        packets: Vec::new(),
    }))
    .cast()
}

/// # Safety
/// Pass a live exclusive TS handle once, or NULL.
#[no_mangle]
pub unsafe extern "C" fn zlm_ts_destroy(handle: *mut c_void) {
    if !handle.is_null() {
        drop(unsafe { Box::from_raw(handle.cast::<TsHandle>()) });
    }
}

/// PTS and DTS use 90 kHz ticks. Video is Annex B, audio is ADTS AAC.
/// The returned TS bytes are read-only until the next write or destroy.
/// # Safety
/// Use an exclusive TS handle, len readable bytes and disjoint writable outputs.
#[no_mangle]
pub unsafe extern "C" fn zlm_ts_write(
    handle: *mut c_void,
    data: *const u8,
    len: usize,
    pts: u64,
    dts: u64,
    video: c_int,
    key: c_int,
    out: *mut *const u8,
    out_len: *mut usize,
) -> c_int {
    if handle.is_null() || len == 0 || out.is_null() || out_len.is_null() {
        return ERR_BAD_ARGS;
    }
    let Some(data) = (unsafe { input_bytes(data, len) }) else {
        return ERR_BAD_ARGS;
    };
    let ts = unsafe { &mut *handle.cast::<TsHandle>() };
    ts.packets = if video != 0 {
        ts.muxer.write_video(data, pts, dts, key != 0)
    } else {
        ts.muxer.write_audio(data, pts)
    };
    unsafe {
        out.write(ts.packets.as_ptr());
        out_len.write(ts.packets.len());
    }
    0
}

struct HlsHandle {
    segmenter: HlsSegmenter,
    playlist: String,
}

/// Start a live segment window. Both arguments must be positive.
#[no_mangle]
pub extern "C" fn zlm_hls_create(duration_ms: u64, window: usize) -> *mut c_void {
    if duration_ms == 0 || window == 0 {
        return std::ptr::null_mut();
    }
    Box::into_raw(Box::new(HlsHandle {
        segmenter: HlsSegmenter::for_zlm(duration_ms, window),
        playlist: String::new(),
    }))
    .cast()
}

/// # Safety
/// Pass a live exclusive HLS handle once, or NULL.
#[no_mangle]
pub unsafe extern "C" fn zlm_hls_destroy(handle: *mut c_void) {
    if !handle.is_null() {
        drop(unsafe { Box::from_raw(handle.cast::<HlsHandle>()) });
    }
}

/// Add one muxed frame. Returns the number of completed segments or a negative error.
/// # Safety
/// Use an exclusive HLS handle and len readable TS bytes outside its storage.
#[no_mangle]
pub unsafe extern "C" fn zlm_hls_push(
    handle: *mut c_void,
    data: *const u8,
    len: usize,
    timestamp_ms: u64,
    key: c_int,
) -> c_int {
    if handle.is_null() || len == 0 || !len.is_multiple_of(188) {
        return ERR_BAD_ARGS;
    }
    let Some(data) = (unsafe { input_bytes(data, len) }) else {
        return ERR_BAD_ARGS;
    };
    let hls = unsafe { &mut *handle.cast::<HlsHandle>() };
    hls.segmenter.push(data, timestamp_ms, key != 0).len() as c_int
}

/// Seal the last segment, returning 1 if a segment was emitted, 0 otherwise.
/// # Safety
/// The handle must be an exclusive HLS handle.
#[no_mangle]
pub unsafe extern "C" fn zlm_hls_finish(handle: *mut c_void) -> c_int {
    let Some(hls) = (unsafe { handle.cast::<HlsHandle>().as_mut() }) else {
        return ERR_BAD_ARGS;
    };
    c_int::from(hls.segmenter.finish().is_some())
}

/// Borrow a segment by media sequence until the next push, finish or destroy.
/// # Safety
/// Use a live HLS handle and disjoint writable outputs; do not free the bytes.
#[no_mangle]
pub unsafe extern "C" fn zlm_hls_segment(
    handle: *const c_void,
    sequence: u64,
    out: *mut *const u8,
    out_len: *mut usize,
) -> c_int {
    if handle.is_null() || out.is_null() || out_len.is_null() {
        return ERR_BAD_ARGS;
    }
    let hls = unsafe { &*handle.cast::<HlsHandle>() };
    let segments = hls.segmenter.segments();
    let Some(segment) = segments
        .front()
        .and_then(|first| sequence.checked_sub(first.sequence))
        .and_then(|n| usize::try_from(n).ok())
        .and_then(|n| segments.get(n))
    else {
        return ERR_BAD_ARGS;
    };
    unsafe {
        out.write(segment.data.as_ptr());
        out_len.write(segment.data.len());
    }
    0
}

/// Borrow a length-delimited M3U8 until the next playlist call or destroy.
/// # Safety
/// Use an exclusive HLS handle and disjoint writable outputs; do not free the bytes.
#[no_mangle]
pub unsafe extern "C" fn zlm_hls_playlist(
    handle: *mut c_void,
    out: *mut *const u8,
    out_len: *mut usize,
) -> c_int {
    if handle.is_null() || out.is_null() || out_len.is_null() {
        return ERR_BAD_ARGS;
    }
    let hls = unsafe { &mut *handle.cast::<HlsHandle>() };
    hls.playlist = hls.segmenter.m3u8("");
    unsafe {
        out.write(hls.playlist.as_ptr());
        out_len.write(hls.playlist.len());
    }
    0
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn rtp_roundtrip_via_internal_api() {
        let raw: Vec<u8> = vec![
            0x80, 0x60, 0x00, 0x01, 0x00, 0x01, 0x5F, 0x90, 0xDE, 0xAD, 0xBE, 0xEF, 1, 2, 3, 4, 5,
        ];
        let pkt = RtpPacket::parse(&raw).unwrap();
        assert_eq!(pkt.header.sequence, 1);
        assert_eq!(pkt.payload, &[1u8, 2, 3, 4, 5]);
        assert_eq!(pkt.payload.as_ptr(), raw[12..].as_ptr());
        assert_eq!(
            RtpPacket::parse(&raw[..11]).map_err(map_err).unwrap_err(),
            ERR_TOO_SHORT
        );
        assert_eq!(
            RtpPacket::parse(&[0; 12]).map_err(map_err).unwrap_err(),
            ERR_BAD_VERSION
        );
    }

    #[test]
    fn rtcp_compound_via_internal_api() {
        fn make_rr(ssrc: u32) -> Vec<u8> {
            let mut v = vec![0x80, 201, 0x00, 0x01];
            v.extend_from_slice(&ssrc.to_be_bytes());
            v
        }
        let mut data = make_rr(1);
        data.extend(make_rr(2));
        data[9] = 203;
        let mut types = Vec::new();
        assert_eq!(
            rtcp_types(&data, 1, |_, ty| types.push(ty)),
            Err(ERR_BUF_SMALL)
        );
        assert!(types.is_empty());
        assert_eq!(rtcp_types(&data, 2, |_, ty| types.push(ty)), Ok(2));
        assert_eq!(types, [201, 203]);
        assert_eq!(
            rtcp_types(&data[..15], 2, |_, _| unreachable!()),
            Err(ERR_TOO_SHORT)
        );
    }

    #[test]
    fn sorter_owns_data_and_retries_a_full_batch_once() {
        let mut entry = SorterEntry::new(8);
        assert_eq!(entry.push(10, b"a", 1), Ok(1));
        let mut input = [42];
        assert_eq!(entry.push(12, &input, 1), Ok(0));
        input[0] = 0;
        assert_eq!(entry.push(11, b"b", 1), Err(ERR_BUF_SMALL));
        assert_eq!(entry.push(13, &input, 2), Err(ERR_BAD_ARGS));
        assert_eq!(entry.push(11, b"b", 2), Ok(2));
        assert_eq!(entry.ready, [(11, vec![b'b']), (12, vec![42])]);
        assert_eq!(entry.push(13, &input, 1), Ok(1));
        assert_eq!(entry.ready, [(13, vec![0])]);
    }

    #[test]
    fn retry_when_the_trigger_is_not_in_the_ready_batch() {
        let mut entry = SorterEntry::new(2);
        assert_eq!(entry.push(10, b"a", 1), Ok(1));
        assert_eq!(entry.push(12, b"b", 1), Ok(0));
        assert_eq!(entry.push(13, b"c", 1), Ok(0));
        assert_eq!(entry.push(15, b"e", 1), Err(ERR_BUF_SMALL));
        assert_eq!(entry.push(15, b"x", 2), Err(ERR_BAD_ARGS));
        assert_eq!(entry.push(15, b"e", 2), Ok(2));
        assert_eq!(entry.ready, [(12, b"b".to_vec()), (13, b"c".to_vec())]);
        assert_eq!(entry.push(14, b"d", 2), Ok(2));
        assert_eq!(entry.ready, [(14, b"d".to_vec()), (15, b"e".to_vec())]);
    }

    #[test]
    fn h264_pcap_stap_a_matches_cpp_annex_b() {
        // FFmpeg UDP packet, sequence 65532. Expected frames: OFF test_rtp_pcap --h264-frames.
        let packet = b"\x80\x60\xff\xfc\x3f\x31\xf3\x82\x00\x06\x79\x32\x18\x00\x18\x67\x64\x00\x09\xac\xb4\x10\x5f\xcb\x80\x88\x00\x00\x03\x00\x08\x00\x00\x03\x00\xa4\x78\x91\x35\x00\x04\x68\xef\x3c\xb0";
        let sps = b"\x00\x00\x00\x01\x67\x64\x00\x09\xac\xb4\x10\x5f\xcb\x80\x88\x00\x00\x03\x00\x08\x00\x00\x03\x00\xa4\x78\x91\x35";
        let pps = b"\x00\x00\x00\x01\x68\xef\x3c\xb0";
        unsafe extern "C" fn capture(data: *const u8, len: usize, ctx: *mut c_void) {
            let frames = unsafe { &mut *ctx.cast::<Vec<Vec<u8>>>() };
            frames.push(unsafe { std::slice::from_raw_parts(data, len) }.to_vec());
        }
        let mut frames = Vec::<Vec<u8>>::new();
        let handle = zlm_h264dec_create();
        let count = unsafe {
            zlm_h264dec_input(
                handle,
                packet.as_ptr(),
                packet.len(),
                Some(capture),
                (&mut frames as *mut Vec<Vec<u8>>).cast(),
            )
        };
        unsafe { zlm_h264dec_destroy(handle) };
        assert_eq!(count, 2);
        assert_eq!(frames, [sps.as_slice(), pps.as_slice()]);
    }

    #[test]
    fn h264_encode_decode_via_internal_api() {
        let mut enc = H264EncoderHandle::new(1, 96, 16);
        let nal = [0x65, 1, 2, 3, 4, 5];
        assert_eq!(enc.encode(&nal, 90000, true, 2), Err(ERR_BUF_SMALL));
        assert_eq!(enc.encode(&nal, 90000, true, 3), Ok(3));
        let mut dec = H264Decoder::new();
        let frames: Vec<_> = enc.pkts.iter().flat_map(|p| dec.decode(p)).collect();
        assert_eq!(frames.len(), 1);
        assert_eq!(&frames[0][4..], &nal[..]);
    }

    #[test]
    fn http_splitter_via_internal_api() {
        let mut s = HttpSplitter::new(64 * 1024);
        let mut msgs = Vec::new();
        let mut collect = |h: &[u8], b: &[u8]| msgs.push((h.to_vec(), b.to_vec()));
        let first = b"POST /a HTTP/1.1\r\nContent-Length: 3\r\n\r\na";
        assert_eq!(http_input(&mut s, first, &mut collect), Ok(0));
        assert_eq!(
            http_input(&mut s, b"\0bGET /b HTTP/1.1\r\n\r\n", collect),
            Ok(2)
        );
        assert_eq!(msgs[0].1, b"a\0b");
        assert_eq!(msgs[1], (b"GET /b HTTP/1.1".to_vec(), vec![]));
    }

    #[test]
    fn http_errors_reset_the_splitter() {
        let mut s = HttpSplitter::new(128);
        assert_eq!(
            http_input(&mut s, &[0; 129], |_, _| unreachable!()),
            Err(ERR_BUF_SMALL)
        );
        let bad = b"POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\nzz\r\n";
        assert_eq!(
            http_input(&mut s, bad, |_, _| unreachable!()),
            Err(ERR_BAD_ARGS)
        );
        assert_eq!(
            http_input(&mut s, b"GET / HTTP/1.1\r\n\r\n", |_, _| {}),
            Ok(1)
        );
    }
}
