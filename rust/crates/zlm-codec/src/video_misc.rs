//! VP8 (RFC 7741)、VP9 (RFC 9628) 和 AV1 的 RTP payload 打包与重组。
//! MTU 包含 payload 描述符，不含 RTP 公共头。每个 SSRC 使用独立的解包器；
//! 有 RTP 头时使用 push_rtp 检查序号和时间戳，push 只适用于已保证连续的输入。

use std::fmt;
use std::sync::atomic::{AtomicU16, Ordering};

const MAX_FRAME: usize = 16 * 1024 * 1024;

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum Error {
    EmptyPacket,
    PayloadTooShort { need: usize, got: usize },
    InvalidDescriptor,
    FrameTooLarge,
}

impl fmt::Display for Error {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            Error::EmptyPacket => write!(f, "RTP payload is empty"),
            Error::PayloadTooShort { need, got } => {
                write!(f, "payload too short: need {need} B, got {got} B")
            }
            Error::InvalidDescriptor => write!(f, "invalid RTP descriptor or OBU"),
            Error::FrameTooLarge => write!(f, "RTP reassembly exceeds 16 MiB"),
        }
    }
}

impl std::error::Error for Error {}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Packet {
    pub payload: Vec<u8>,
    pub marker: bool,
}

fn take<'a>(data: &mut &'a [u8], count: usize) -> Result<&'a [u8], Error> {
    let (value, rest) = data.split_at_checked(count).ok_or(Error::PayloadTooShort {
        need: count,
        got: data.len(),
    })?;
    *data = rest;
    Ok(value)
}

fn byte(data: &mut &[u8]) -> Result<u8, Error> {
    Ok(take(data, 1)?[0])
}

fn picture_id(data: &mut &[u8]) -> Result<u16, Error> {
    let high = byte(data)?;
    if high & 0x80 == 0 {
        return Ok(u16::from(high));
    }
    Ok(u16::from_be_bytes([high & 0x7f, byte(data)?]))
}

fn packetize_vpx(frame: &[u8], mtu: usize, descriptor: &[u8], start: u8, end: u8) -> Vec<Packet> {
    if mtu <= descriptor.len() {
        return Vec::new();
    }
    let chunks = frame.chunks(mtu - descriptor.len());
    let count = chunks.len();
    chunks
        .enumerate()
        .map(|(i, chunk)| {
            let marker = i + 1 == count;
            let mut payload = Vec::with_capacity(descriptor.len() + chunk.len());
            payload.extend_from_slice(descriptor);
            if i == 0 {
                payload[0] |= start;
            }
            if marker {
                payload[0] |= end;
            }
            payload.extend_from_slice(chunk);
            Packet { payload, marker }
        })
        .collect()
}

pub struct VpxFragment<'a> {
    pub start: bool,
    pub end: bool,
    id: Option<u16>,
    vp9_predicted: Option<bool>,
    pub data: &'a [u8],
}

impl VpxFragment<'_> {
    pub fn key_pos(&self) -> bool {
        self.start
            && !self
                .vp9_predicted
                .unwrap_or_else(|| self.data.first().is_none_or(|b| b & 1 != 0))
    }
}

#[derive(Default)]
struct VpxAssembler {
    buf: Vec<u8>,
    last: Option<(u16, u32)>,
    id: Option<u16>,
    vp9_predicted: Option<bool>,
    damaged: bool,
}

impl VpxAssembler {
    fn discard(&mut self) {
        self.buf.clear();
        self.damaged = true;
    }

    fn push(
        &mut self,
        parsed: Result<VpxFragment<'_>, Error>,
        rtp: Option<(u16, u32)>,
    ) -> Result<Option<Vec<u8>>, Error> {
        let previous = self.last.zip(rtp);
        self.last = rtp;
        let fragment = match parsed {
            Ok(fragment) if !fragment.data.is_empty() => fragment,
            result => {
                self.discard();
                return Err(result
                    .err()
                    .unwrap_or(Error::PayloadTooShort { need: 1, got: 0 }));
            }
        };
        if previous.is_some_and(|((last, _), (seq, _))| last.wrapping_add(1) != seq) {
            self.discard();
        }
        if fragment.start {
            if !self.buf.is_empty() {
                self.discard();
            }
            self.id = fragment.id;
            self.vp9_predicted = fragment.vp9_predicted;
        } else if self.buf.is_empty()
            || previous.is_some_and(|((_, old), (_, ts))| old != ts)
            || self
                .id
                .zip(fragment.id)
                .is_some_and(|(first, id)| first != id)
            || self.vp9_predicted != fragment.vp9_predicted
        {
            self.discard();
            return Ok(None);
        }
        if fragment.data.len() > MAX_FRAME - self.buf.len() {
            self.discard();
            return Err(Error::FrameTooLarge);
        }
        self.buf.extend_from_slice(fragment.data);
        if !fragment.end {
            return Ok(None);
        }
        if self.damaged {
            // VP8 同步码可跨包；VP9 的 B/P 已在帧首给出独立性。
            let independent = match self.vp9_predicted {
                Some(predicted) => !predicted,
                None => {
                    self.buf.len() >= 10
                        && self.buf[0] & 1 == 0
                        && self.buf[3..6] == [0x9d, 1, 0x2a]
                }
            };
            if !independent {
                self.buf.clear();
                return Ok(None);
            }
            self.damaged = false;
        }
        Ok(Some(std::mem::take(&mut self.buf)))
    }
}

// VP8
const VP8_S_BIT: u8 = 0x10;

pub struct Vp8Encoder {
    mtu: usize,
}

impl Vp8Encoder {
    pub fn descriptor(discardable: bool, start: bool) -> u8 {
        (if discardable { 0 } else { 0x20 }) | if start { VP8_S_BIT } else { 0 }
    }

    pub fn new(mtu: usize) -> Self {
        Self { mtu }
    }

    pub fn packetize(&self, frame: &[u8]) -> Vec<Packet> {
        // 对应 VP8RtpEncoder 的 nonReference = !frame->dropAble()。
        packetize_vpx(
            frame,
            self.mtu,
            &[Self::descriptor(false, false)],
            VP8_S_BIT,
            0,
        )
    }
}

pub fn vp8_fragment(payload: &[u8], marker: bool) -> Result<VpxFragment<'_>, Error> {
    let (&flags, mut data) = payload.split_first().ok_or(Error::EmptyPacket)?;
    let mut id = None;
    if flags & 0x80 != 0 {
        let ext = byte(&mut data)?;
        if ext & 0x80 != 0 {
            id = Some(picture_id(&mut data)?);
        }
        if ext & 0x40 != 0 {
            byte(&mut data)?;
        }
        // T 和 K 同时存在也只占一个字节。
        if ext & 0x30 != 0 {
            byte(&mut data)?;
        }
    }
    Ok(VpxFragment {
        start: flags & (VP8_S_BIT | 7) == VP8_S_BIT,
        end: marker,
        id,
        vp9_predicted: None,
        data,
    })
}

#[derive(Default)]
pub struct Vp8Decoder(VpxAssembler);

impl Vp8Decoder {
    pub fn new() -> Self {
        Self::default()
    }

    pub fn push(&mut self, payload: &[u8], marker: bool) -> Result<Option<Vec<u8>>, Error> {
        self.0.push(vp8_fragment(payload, marker), None)
    }

    pub fn push_rtp(
        &mut self,
        payload: &[u8],
        marker: bool,
        seq: u16,
        timestamp: u32,
    ) -> Result<Option<Vec<u8>>, Error> {
        self.0
            .push(vp8_fragment(payload, marker), Some((seq, timestamp)))
    }
}

// VP9
const VP9_B_BIT: u8 = 0x08;
const VP9_E_BIT: u8 = 0x04;

pub struct Vp9Encoder {
    mtu: usize,
    picture_id: AtomicU16,
}

impl Vp9Encoder {
    pub fn descriptor(id: u16, key: bool, start: bool, end: bool) -> [u8; 3] {
        let [hi, lo] = id.to_be_bytes();
        let flags = 0x80 | (u8::from(!key) << 6) | (u8::from(start) << 3) | (u8::from(end) << 2);
        [flags, 0x80 | hi, lo]
    }

    pub fn new(mtu: usize) -> Self {
        Self {
            mtu,
            picture_id: AtomicU16::new(0),
        }
    }

    pub fn packetize(&self, frame: &[u8]) -> Vec<Packet> {
        if frame.is_empty() {
            return Vec::new();
        }
        let key = frame.len() >= 4 && frame[0] & 0xcc == 0x80 && frame[1..4] == [0x49, 0x83, 0x42];
        let p = if key { 0 } else { 0x40 };
        // 极小 MTU 下省略可选的 PictureID，始终给媒体数据留出空间。
        if self.mtu <= 3 {
            return packetize_vpx(frame, self.mtu, &[p], VP9_B_BIT, VP9_E_BIT);
        }
        let id = self
            .picture_id
            .fetch_add(1, Ordering::Relaxed)
            .wrapping_add(1)
            & 0x7fff;
        packetize_vpx(
            frame,
            self.mtu,
            &Self::descriptor(id, key, false, false),
            VP9_B_BIT,
            VP9_E_BIT,
        )
    }
}

pub fn vp9_fragment(payload: &[u8]) -> Result<VpxFragment<'_>, Error> {
    let (&flags, mut data) = payload.split_first().ok_or(Error::EmptyPacket)?;
    let predicted = flags & 0x40 != 0;
    let flexible = flags & 0x10 != 0;
    let id = if flags & 0x80 != 0 {
        Some(picture_id(&mut data)?)
    } else {
        None
    };
    if flags & 0x20 != 0 {
        // 非灵活模式的层索引后还有 TL0PICIDX。
        take(&mut data, if flexible { 1 } else { 2 })?;
    }
    if flexible && predicted {
        for reference in 1..=3 {
            if byte(&mut data)? & 1 == 0 {
                break;
            }
            if reference == 3 {
                return Err(Error::InvalidDescriptor);
            }
        }
    }
    if flags & 2 != 0 {
        let ss = byte(&mut data)?;
        if ss & 0x10 != 0 {
            take(&mut data, 4 * (usize::from(ss >> 5) + 1))?;
        }
        if ss & 8 != 0 {
            for _ in 0..byte(&mut data)? {
                let references = (byte(&mut data)? >> 2) & 3;
                take(&mut data, usize::from(references))?;
            }
        }
    }
    // E 结束当前空间层；M 只标记时间单元，二者语义不同，M 缺 E 时由上层丢弃。
    let end = flags & VP9_E_BIT != 0;
    Ok(VpxFragment {
        start: flags & VP9_B_BIT != 0,
        end,
        id,
        vp9_predicted: Some(predicted),
        data,
    })
}

#[derive(Default)]
pub struct Vp9Decoder(VpxAssembler);

impl Vp9Decoder {
    pub fn new() -> Self {
        Self::default()
    }

    pub fn push(&mut self, payload: &[u8], _marker: bool) -> Result<Option<Vec<u8>>, Error> {
        self.0.push(vp9_fragment(payload), None)
    }

    pub fn push_rtp(
        &mut self,
        payload: &[u8],
        _marker: bool,
        seq: u16,
        timestamp: u32,
    ) -> Result<Option<Vec<u8>>, Error> {
        self.0.push(vp9_fragment(payload), Some((seq, timestamp)))
    }
}

// AV1  RTP Payload Format for AV1
// ══════════════════════════════════════════════════════════════════
//
// Aggregation header（1 字节，与 ext-codec/AV1Rtp.cpp 一致）：
//  7   6   5   4   3   2   1   0
// +---+---+---+---+---+---+---+---+
// | Z | Y |  W  | N |    reserved |
// +---+---+---+---+---+---+---+---+
//
// Z：本包首个元素是上一包末尾未完成 OBU 的延续片段。
// Y：本包最后一个元素延续到下一包。
// W：本包元素个数；0 表示个数未知，所有元素都带 LEB128 长度前缀，
//    W > 0 时最后一个元素占用剩余全部字节且不写长度前缀。
// N：新编码视频序列（关键帧）标志。
// 单个 OBU 超出包内剩余空间时按字节分片，用 Z/Y 标记片段边界。

const OBU_HAS_SIZE: u8 = 0x02;
const OBU_EXTENSION: u8 = 0x04;
const OBU_SEQUENCE_HEADER: u8 = 1;

fn read_leb128(data: &mut &[u8]) -> Result<usize, Error> {
    let (size, used) = decode_leb128(data).ok_or(Error::InvalidDescriptor)?;
    *data = &data[used..];
    usize::try_from(size).map_err(|_| Error::InvalidDescriptor)
}

pub struct Av1Obu<'a> {
    pub header: u8,
    pub extension: Option<u8>,
    pub payload: &'a [u8],
}

impl<'a> Av1Obu<'a> {
    pub fn read(data: &mut &'a [u8]) -> Result<Self, Error> {
        let header = byte(data)?;
        let extension = (header & OBU_EXTENSION != 0)
            .then(|| byte(data))
            .transpose()?;
        let size = if header & OBU_HAS_SIZE != 0 {
            read_leb128(data)?
        } else {
            data.len()
        };
        Ok(Self {
            header,
            extension,
            payload: take(data, size)?,
        })
    }

    pub fn kind(&self) -> u8 {
        (self.header >> 3) & 0x0f
    }
}

/// AV1 RTP 打包器：聚合 OBU，超出 MTU 时分片到多个包。
pub struct Av1Encoder {
    mtu: usize,
    got_sequence: bool,
}

impl Av1Encoder {
    pub fn aggregation_header(z: bool, y: bool, count: u8, new_sequence: bool) -> u8 {
        let w = if count <= 3 { count } else { 0 };
        (u8::from(z) << 7) | (u8::from(y) << 6) | (w << 4) | (u8::from(new_sequence) << 3)
    }

    pub fn new(mtu: usize) -> Self {
        assert!(mtu > 1, "MTU must be > 1");
        Self {
            mtu,
            got_sequence: false,
        }
    }

    /// 输入去掉容器前缀的 AV1 帧。首个序列头之前及仅含过滤元素的帧不发包。
    /// 不带 size 字段的 OBU 消耗剩余帧，因而只能位于末尾。
    pub fn packetize_frame(&mut self, mut frame: &[u8]) -> Result<Vec<Packet>, Error> {
        if frame.is_empty() {
            return Err(Error::EmptyPacket);
        }
        if frame.len() > MAX_FRAME {
            return Err(Error::FrameTooLarge);
        }
        let mut obus = Vec::new();
        let mut has_sequence = false;
        while !frame.is_empty() {
            let obu = Av1Obu::read(&mut frame)?;
            match obu.kind() {
                2 | 8 | 15 => continue, // temporal delimiter、tile list、padding
                OBU_SEQUENCE_HEADER => has_sequence = true,
                _ => {}
            }
            let mut element =
                Vec::with_capacity(1 + usize::from(obu.extension.is_some()) + obu.payload.len());
            element.push(obu.header & !OBU_HAS_SIZE);
            element.extend(obu.extension);
            element.extend_from_slice(obu.payload);
            obus.push(element);
        }
        self.got_sequence |= has_sequence;
        if !self.got_sequence {
            return Ok(Vec::new());
        }
        Ok(self.packetize_elements(&obus, has_sequence, true))
    }

    /// `obus`：同一 temporal unit 内已经准备好的 RTP 元素，逐字节保留。
    /// `is_keyframe`：关键帧时在首个包设置 N 位。
    pub fn packetize(&self, obus: &[&[u8]], is_keyframe: bool) -> Vec<Packet> {
        self.packetize_elements(obus, is_keyframe, false)
    }

    fn packetize_elements(
        &self,
        obus: &[impl AsRef<[u8]>],
        is_keyframe: bool,
        layered: bool,
    ) -> Vec<Packet> {
        if obus.is_empty() {
            return Vec::new();
        }
        let max_payload = self.mtu - 1;
        let mut packets = Vec::new();
        let mut obu_idx = 0;
        let mut obu_off = 0;
        let mut first_packet = true;

        while obu_idx < obus.len() {
            // elements：(OBU 序号, OBU 内偏移, 本包字节数)。
            let mut elements: Vec<(usize, usize, usize)> = Vec::new();
            let mut bytes_used = 0;
            let z = obu_off > 0;
            let mut layer = None;

            while obu_idx < obus.len() && elements.len() < 3 {
                let obu = obus[obu_idx].as_ref();
                let remaining = obu.len() - obu_off;
                if remaining == 0 {
                    obu_idx += 1;
                    obu_off = 0;
                    continue;
                }
                if layered && obu[0] & OBU_EXTENSION != 0 {
                    let id = obu[1] & 0xf8;
                    if layer.is_some_and(|prev| prev != id) {
                        break;
                    }
                    layer = Some(id);
                }
                // 新元素加入后，原末尾元素需要补一个 LEB128 前缀。
                let prev_leb = elements.last().map_or(0, |e| leb128_size(e.2 as u64));
                let available = max_payload.saturating_sub(bytes_used + prev_leb);
                if available == 0 {
                    break;
                }
                let take = remaining.min(available);
                elements.push((obu_idx, obu_off, take));
                bytes_used += prev_leb + take;
                obu_off += take;
                if obu_off < obu.len() {
                    break;
                }
                obu_idx += 1;
                obu_off = 0;
            }

            if elements.is_empty() {
                break;
            }

            let y = obu_off > 0;
            let done = obu_idx >= obus.len() && !y;
            let header =
                Self::aggregation_header(z, y, elements.len() as u8, first_packet && is_keyframe);

            let mut payload = Vec::with_capacity(1 + bytes_used);
            payload.push(header);
            for (i, &(oi, off, size)) in elements.iter().enumerate() {
                if i + 1 < elements.len() {
                    encode_leb128(&mut payload, size as u64);
                }
                payload.extend_from_slice(&obus[oi].as_ref()[off..off + size]);
            }
            packets.push(Packet {
                payload,
                marker: done,
            });
            first_packet = false;
        }
        packets
    }
}

/// AV1 RTP 解包器。默认保留原始元素；`for_frames` 恢复 AV1 流媒体帧。
pub struct Av1Decoder {
    frame: Vec<u8>,
    fragment: Vec<u8>,
    last: Option<(u16, u32)>,
    pending: Option<(u32, Vec<u8>)>,
    restore_sizes: bool,
    key_received: bool,
    unit_has_sequence: bool,
    damaged: bool,
}

impl Av1Decoder {
    pub fn new() -> Self {
        Self {
            frame: Vec::new(),
            fragment: Vec::new(),
            last: None,
            pending: None,
            restore_sizes: false,
            key_received: true,
            unit_has_sequence: false,
            damaged: false,
        }
    }

    /// 与 AV1RtpDecoder 一致：恢复每个 OBU 的 size，并等待实际的序列头而非仅凭 N 位。
    pub fn for_frames() -> Self {
        Self {
            restore_sizes: true,
            key_received: false,
            ..Self::new()
        }
    }

    /// 无 RTP 元数据时按 Y=0 交付已闭合元素；按 temporal unit 输出请使用 push_rtp。
    pub fn push(&mut self, payload: &[u8]) -> Result<Option<Vec<u8>>, Error> {
        let continued = self
            .ingest(payload, false)
            .inspect_err(|_| self.drop_unit())?;
        if continued {
            return Ok(None);
        }
        Ok(self.finish())
    }

    /// 每次都消费当前包，按时间顺序返回最早的完整 unit。换时间戳和 marker 同时
    /// 产生两帧时，第二帧可立即用 take_pending 取出，否则留待下次成功调用返回。
    /// 原始模式下，序号断裂后直到 N 位才恢复输出。
    pub fn push_rtp(
        &mut self,
        payload: &[u8],
        marker: bool,
        seq: u16,
        timestamp: u32,
    ) -> Result<Option<Vec<u8>>, Error> {
        Ok(self
            .push_rtp_timed(payload, marker, seq, timestamp)?
            .map(|(_, frame)| frame))
    }

    /// 同 push_rtp，保留帧所属的 RTP 时间戳。若新包解析失败，已完成的旧帧仍可取出。
    pub fn push_rtp_timed(
        &mut self,
        payload: &[u8],
        marker: bool,
        seq: u16,
        timestamp: u32,
    ) -> Result<Option<(u32, Vec<u8>)>, Error> {
        let previous = self.last.replace((seq, timestamp));
        let gap = previous.is_some_and(|(s, _)| s.wrapping_add(1) != seq);
        if let Some((_, old)) = previous.filter(|&(_, t)| t != timestamp) {
            if gap {
                self.drop_unit();
            } else if let Some(frame) = self.finish() {
                // 有待取帧时上一包已收尾，不会同时存在另一帧待刷新。
                self.pending = Some((old, frame));
            }
        }
        self.ingest(payload, gap).inspect_err(|_| {
            self.drop_unit();
            self.damaged = !marker;
        })?;
        let older = self.take_pending();
        if marker {
            self.pending = self.finish().map(|frame| (timestamp, frame));
        }
        Ok(older.or_else(|| self.take_pending()))
    }

    /// 取出已完成、尚未返回的帧，不提前结束正在组装的 unit。
    pub fn take_pending(&mut self) -> Option<(u32, Vec<u8>)> {
        self.pending.take()
    }

    fn ingest(&mut self, payload: &[u8], gap: bool) -> Result<bool, Error> {
        if gap && !self.restore_sizes {
            self.key_received = false;
        }
        let (&header, mut data) = payload.split_first().ok_or(Error::EmptyPacket)?;
        let z = header & 0x80 != 0;
        let y = header & 0x40 != 0;
        let w = ((header >> 4) & 3) as usize;
        if header & 0x08 != 0 {
            self.drop_unit();
            // 原始元素由调用者指定 N；流媒体模式必须等序列头完整重组。
            self.key_received = !self.restore_sizes;
        } else if gap {
            self.damaged = true;
        }
        let expects_continuation = !self.fragment.is_empty();
        if self.damaged || z != expects_continuation {
            // 无首片的续片、缺失续片或序号断裂，均不能把该 unit 的尾部当成新帧。
            self.damaged = true;
            return Ok(false);
        }

        let mut count = 0;
        while !data.is_empty() {
            let size = if w == 0 || count + 1 < w {
                read_leb128(&mut data)?
            } else {
                data.len()
            };
            if size == 0 {
                return Err(Error::InvalidDescriptor);
            }
            let elem = take(&mut data, size)?;
            if size > MAX_FRAME - self.frame.len() - self.fragment.len() {
                return Err(Error::FrameTooLarge);
            }
            let continues = data.is_empty() && y;
            let obu = if continues || (count == 0 && z) {
                self.fragment.extend_from_slice(elem);
                self.fragment.as_slice()
            } else {
                elem
            };
            if !continues {
                if self.restore_sizes {
                    self.unit_has_sequence |= append_sized_obu(&mut self.frame, obu)?;
                } else {
                    self.frame.extend_from_slice(obu);
                }
                self.fragment.clear();
            }
            count += 1;
        }
        if count == 0 || (w > 0 && count != w) {
            return Err(Error::InvalidDescriptor);
        }
        Ok(y)
    }

    fn finish(&mut self) -> Option<Vec<u8>> {
        let complete = !self.damaged && self.fragment.is_empty() && !self.frame.is_empty();
        self.key_received |= complete && self.unit_has_sequence;
        let frame = (complete && self.key_received).then(|| std::mem::take(&mut self.frame));
        self.drop_unit();
        frame
    }

    fn drop_unit(&mut self) {
        self.frame.clear();
        self.fragment.clear();
        self.unit_has_sequence = false;
        self.damaged = false;
    }
}

impl Default for Av1Decoder {
    fn default() -> Self {
        Self::new()
    }
}

// 仅在整个元素重组完毕后解析：扩展头或已有的 size 字段也可能跨包。
fn append_sized_obu(frame: &mut Vec<u8>, element: &[u8]) -> Result<bool, Error> {
    let mut remaining = element;
    let obu = Av1Obu::read(&mut remaining)?;
    if !remaining.is_empty() {
        return Err(Error::InvalidDescriptor);
    }
    if obu.header & OBU_HAS_SIZE != 0 {
        frame.extend_from_slice(element);
    } else {
        let size = obu.payload.len() as u64;
        if leb128_size(size) > MAX_FRAME - frame.len() - element.len() {
            return Err(Error::FrameTooLarge);
        }
        frame.push(obu.header | OBU_HAS_SIZE);
        frame.extend(obu.extension);
        encode_leb128(frame, size);
        frame.extend_from_slice(obu.payload);
    }
    Ok(obu.kind() == OBU_SEQUENCE_HEADER)
}

// ───────────────────────── LEB128 helpers ─────────────────────────

/// 返回 `value` 的 LEB128 编码字节数。
pub fn leb128_size(mut value: u64) -> usize {
    let mut size = 0;
    loop {
        value >>= 7;
        size += 1;
        if value == 0 {
            return size;
        }
    }
}

pub fn leb128_bytes(mut value: u64) -> ([u8; 10], usize) {
    let mut bytes = [0; 10];
    let mut used = 0;
    loop {
        let byte = (value & 0x7F) as u8;
        value >>= 7;
        bytes[used] = if value == 0 { byte } else { byte | 0x80 };
        used += 1;
        if value == 0 {
            return (bytes, used);
        }
    }
}

fn encode_leb128(out: &mut Vec<u8>, value: u64) {
    let (bytes, used) = leb128_bytes(value);
    out.extend_from_slice(&bytes[..used]);
}

/// 返回 `(value, bytes_consumed)`；输入为空或截断时返回 `None`。
pub fn decode_leb128(input: &[u8]) -> Option<(u64, usize)> {
    let mut result: u64 = 0;
    for (i, &byte) in input.iter().take(8).enumerate() {
        let bits = (byte & 0x7F) as u64;
        result |= bits << (i * 7);
        if (byte & 0x80) == 0 {
            return Some((result, i + 1));
        }
    }
    None // unterminated sequence
}

// ══════════════════════════════════════════════════════════════════
// Tests
// ══════════════════════════════════════════════════════════════════

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn vp8_extended_descriptor_and_partitions() {
        let mut decoder = Vp8Decoder::new();
        let first = [0x90, 0xf0, 0x81, 0x23, 0xff, 0x66, 1, 2];
        assert_eq!(decoder.push(&first, false), Ok(None));
        assert_eq!(decoder.push(&[0x11, 3], true), Ok(Some(vec![1, 2, 3])));
        assert_eq!(
            decoder.push(&[0x90, 0x80, 0x23, 4], true),
            Ok(Some(vec![4]))
        );
    }

    #[test]
    fn vp9_cpp_valid_descriptors() {
        // tests/test_vp9_rtp.cpp: B/E 置位后，每个描述符后仅有一个媒体字节。
        let cases: &[&[u8]] = &[
            &[0x00],
            &[0x40],
            &[0x10],
            &[0x50, 2],
            &[0x20, 0, 0x33],
            &[0x60, 0, 0x33],
            &[0x30, 0],
            &[0x70, 0, 2],
            &[0x50, 3, 5, 6],
            &[0x80, 0x12],
            &[0x80, 0x81, 0x23],
            &[0x02, 0x10, 0x07, 0x80, 0x04, 0x38],
            &[0x02, 0x08, 2, 4, 0x11, 8, 0x22, 0x33],
        ];
        for descriptor in cases {
            let mut payload = descriptor.to_vec();
            payload[0] |= 0x0c;
            payload.push(0xaa);
            assert_eq!(
                Vp9Decoder::new().push(&payload, true),
                Ok(Some(vec![0xaa])),
                "{payload:x?}"
            );
        }
    }

    #[test]
    fn vp9_cpp_invalid_descriptors() {
        let cases: &[&[u8]] = &[
            &[0x50, 3],
            &[0x50, 3, 5, 7, 8, 0xaa],
            &[0x80, 0x81],
            &[0x02, 0x10, 0x07, 0x80, 0x04],
            &[0x02, 8, 1, 8, 0x22],
            &[0],
            &[0x30, 0],
        ];
        for descriptor in cases {
            let mut payload = descriptor.to_vec();
            payload[0] |= 0x0c;
            assert!(
                Vp9Decoder::new().push(&payload, true).is_err(),
                "{payload:x?}"
            );
        }
    }

    #[test]
    fn vp9_cpp_corruption_drops_partial_frame_and_gop() {
        for bad in [&[0x50, 3][..], &[0]] {
            let mut dec = Vp9Decoder::new();
            assert_eq!(dec.push(&[8, 0x80, 0x11], false), Ok(None));
            assert!(dec.push(bad, false).is_err());
            assert_eq!(dec.push(&[4, 0x22], true), Ok(None));
            assert_eq!(dec.push(&[0x4c, 0, 0x44], true), Ok(None));
            assert_eq!(
                dec.push(&[0x0c, 0x80, 0x55], true),
                Ok(Some(vec![0x80, 0x55]))
            );
            assert_eq!(dec.push(&[0x4c, 0, 0x66], true), Ok(Some(vec![0, 0x66])));
        }
    }

    #[test]
    fn av1_cpp_aggregation_and_fragment_headers() {
        let packets = Av1Encoder::new(6).packetize(&[&[8, 1], &[0x30, 2, 3, 4, 5]], true);
        assert_eq!(
            packets,
            [
                Packet {
                    payload: vec![0x68, 2, 8, 1, 0x30, 2],
                    marker: false
                },
                Packet {
                    payload: vec![0x90, 3, 4, 5],
                    marker: true
                },
            ]
        );
    }

    #[test]
    fn av1_cpp_w_zero_sequence_header() {
        assert_eq!(
            Av1Decoder::new().push(&[0, 3, 0x0a, 1, 0]),
            Ok(Some(vec![0x0a, 1, 0]))
        );
    }

    // ── VP8 ─────────────────────────────────────────────────────────

    #[test]
    fn vp8_roundtrip_small() {
        let frame = b"VP8_test_frame_data";
        let enc = Vp8Encoder::new(1500);
        let packets = enc.packetize(frame);
        assert_eq!(packets.len(), 1);
        assert!(packets[0].marker);
        assert!(packets[0].payload[0] & VP8_S_BIT != 0);

        let mut dec = Vp8Decoder::new();
        let p = &packets[0];
        let result = dec.push(&p.payload, p.marker).unwrap().unwrap();
        assert_eq!(result, frame);
    }

    #[test]
    fn vp8_roundtrip_fragmented() {
        let frame: Vec<u8> = (0u8..=199).collect();
        let enc = Vp8Encoder::new(50); // chunk_size = 49 bytes
        let packets = enc.packetize(&frame);
        assert!(packets.len() > 1);
        assert!(packets[0].payload[0] & VP8_S_BIT != 0, "first packet S=1");
        for p in &packets[1..] {
            assert_eq!(p.payload[0] & VP8_S_BIT, 0, "non-first packets S=0");
        }
        assert!(packets.last().unwrap().marker);

        let mut dec = Vp8Decoder::new();
        let mut result = None;
        for p in &packets {
            result = dec.push(&p.payload, p.marker).unwrap();
        }
        assert_eq!(result.unwrap(), frame);
    }

    // ── VP9 ─────────────────────────────────────────────────────────

    #[test]
    fn vp9_roundtrip_small() {
        let frame = b"VP9_test_frame_data";
        let enc = Vp9Encoder::new(1500);
        let packets = enc.packetize(frame);
        assert_eq!(packets.len(), 1);
        let desc = packets[0].payload[0];
        assert!(desc & VP9_B_BIT != 0, "B must be set");
        assert!(desc & VP9_E_BIT != 0, "E must be set");
        assert!(packets[0].marker);

        let mut dec = Vp9Decoder::new();
        let p = &packets[0];
        let result = dec.push(&p.payload, p.marker).unwrap().unwrap();
        assert_eq!(result, frame);
    }

    #[test]
    fn vp9_roundtrip_fragmented() {
        let frame: Vec<u8> = (0u8..=199).collect();
        let enc = Vp9Encoder::new(50);
        let packets = enc.packetize(&frame);
        assert!(packets.len() > 1);

        let first = packets[0].payload[0];
        assert!(first & VP9_B_BIT != 0, "first packet B=1");
        assert_eq!(first & VP9_E_BIT, 0, "first packet E=0");

        let last = packets.last().unwrap().payload[0];
        assert_eq!(last & VP9_B_BIT, 0, "last packet B=0");
        assert!(last & VP9_E_BIT != 0, "last packet E=1");
        assert!(packets.last().unwrap().marker);

        let mut dec = Vp9Decoder::new();
        let mut result = None;
        for p in &packets {
            result = dec.push(&p.payload, p.marker).unwrap();
        }
        assert_eq!(result.unwrap(), frame);
    }

    // ── AV1 ─────────────────────────────────────────────────────────

    #[test]
    fn av1_roundtrip_single_obu() {
        let obu: &[u8] = b"AV1_test_obu_data";
        let enc = Av1Encoder::new(1500);
        let packets = enc.packetize(&[obu], false);
        assert_eq!(packets.len(), 1);
        assert!(packets[0].marker);

        // W=1, N=0 → header = 1 << 4
        assert_eq!(packets[0].payload[0], 0x10);

        let mut dec = Av1Decoder::new();
        let result = dec.push(&packets[0].payload).unwrap().unwrap();
        assert_eq!(result, obu);
    }

    #[test]
    fn av1_roundtrip_multi_obu() {
        let obu1: &[u8] = b"obu_one";
        let obu2: &[u8] = b"obu_two_data";
        let enc = Av1Encoder::new(1500);
        let packets = enc.packetize(&[obu1, obu2], true);
        assert_eq!(packets.len(), 1);

        let header = packets[0].payload[0];
        assert_eq!((header >> 4) & 3, 2, "W=2");
        assert_eq!((header >> 3) & 1, 1, "N=1 for keyframe");

        let mut dec = Av1Decoder::new();
        let result = dec.push(&packets[0].payload).unwrap().unwrap();
        let expected: Vec<u8> = obu1.iter().chain(obu2.iter()).copied().collect();
        assert_eq!(result, expected);
    }

    #[test]
    fn leb128_encode_decode_roundtrip() {
        for &val in &[0u64, 1, 127, 128, 255, 300, 16383, 16384, u32::MAX as u64] {
            let mut buf = Vec::new();
            encode_leb128(&mut buf, val);
            let (decoded, _) = decode_leb128(&buf).expect("decode failed");
            assert_eq!(decoded, val, "leb128 roundtrip failed for {val}");
            assert_eq!(buf.len(), leb128_size(val));
        }
    }

    // ── AV1 分片与 push_rtp ─────────────────────────────────────────

    #[test]
    fn av1_roundtrip_fragmented_obu() {
        let obu1: &[u8] = &[8, 1];
        let obu2: &[u8] = &[0x30, 2, 3, 4, 5];
        let packets = Av1Encoder::new(6).packetize(&[obu1, obu2], true);
        let mut dec = Av1Decoder::new();
        assert_eq!(dec.push(&packets[0].payload), Ok(None));
        let expected: Vec<u8> = obu1.iter().chain(obu2.iter()).copied().collect();
        assert_eq!(dec.push(&packets[1].payload), Ok(Some(expected)));
    }

    #[test]
    fn av1_decoder_rejects_malformed_elements() {
        assert!(Av1Decoder::new().push(&[0x10]).is_err(), "W=1 但没有元素");
        assert!(
            Av1Decoder::new().push(&[0x00, 0x80]).is_err(),
            "LEB128 未终止"
        );
        let mut dec = Av1Decoder::new();
        assert!(dec.push(&[0x20, 0x02, 0xAA]).is_err(), "元素长度越界");
        assert!(dec.push(&[0x28, 0x02, 0xAA]).is_err());
        // 解析失败后状态被清理，后续包可正常恢复。
        assert_eq!(dec.push(&[0x10, 0x0a, 1, 0]), Ok(Some(vec![0x0a, 1, 0])));
    }

    #[test]
    fn av1_push_rtp_marker_gap_and_keyframe_recovery() {
        let enc = Av1Encoder::new(1500);
        let key: [&[u8]; 2] = [&[0x0a, 1, 2, 3], &[0x30, 4, 5]];
        let unit = enc.packetize(&key, true);
        let mut dec = Av1Decoder::new();
        let expected: Vec<u8> = key.iter().flat_map(|o| o.iter()).copied().collect();
        assert_eq!(
            dec.push_rtp(&unit[0].payload, true, 100, 7),
            Ok(Some(expected.clone()))
        );

        // 序号断裂：非 N 包被丢弃。
        let stray = Av1Encoder::new(1500).packetize(&[&[0x40, 8, 9]], false);
        assert_eq!(dec.push_rtp(&stray[0].payload, true, 300, 9), Ok(None));
        // 关闭 key 门禁后，普通 marker 包也不再输出。
        let plain = Av1Encoder::new(1500).packetize(&[&[0x50, 10, 11]], false);
        assert_eq!(dec.push_rtp(&plain[0].payload, true, 301, 10), Ok(None));
        // N 位重新开启输出。
        let recovered = enc.packetize(&key, true);
        assert_eq!(
            dec.push_rtp(&recovered[0].payload, true, 302, 11),
            Ok(Some(expected))
        );
    }

    #[test]
    fn av1_push_rtp_timestamp_change_flushes_unit() {
        let enc = Av1Encoder::new(1500);
        let first = enc.packetize(&[&[1, 2, 3]], false);
        let second = enc.packetize(&[&[4, 5]], false);
        let mut dec = Av1Decoder::new();
        assert_eq!(dec.push_rtp(&first[0].payload, false, 10, 5), Ok(None));
        assert_eq!(
            dec.push_rtp(&second[0].payload, false, 11, 6),
            Ok(Some(vec![1, 2, 3]))
        );
        // 序号 11 和 12 的内容相同，但二者都是时间戳 6 的有效元素。
        assert_eq!(
            dec.push_rtp(&second[0].payload, true, 12, 6),
            Ok(Some(vec![4, 5, 4, 5]))
        );
    }

    #[test]
    fn av1_push_rtp_timestamp_change_keeps_first_fragment() {
        let mut dec = Av1Decoder::new();
        assert_eq!(dec.push_rtp(&[0x10, 1], false, 65534, 5), Ok(None));
        assert_eq!(dec.push_rtp(&[0x50, 2], false, 65535, 6), Ok(Some(vec![1])));
        assert_eq!(dec.push_rtp(&[0x90, 3], true, 0, 6), Ok(Some(vec![2, 3])));
    }

    #[test]
    fn av1_push_rtp_gap_at_timestamp_change_drops_both_incomplete_units() {
        let mut dec = Av1Decoder::new();
        assert_eq!(dec.push_rtp(&[0x10, 1], false, 1, 5), Ok(None));
        assert_eq!(dec.push_rtp(&[0x10, 2], true, 3, 6), Ok(None));
        assert_eq!(dec.push_rtp(&[0x10, 3], false, 4, 7), Ok(None));
        assert_eq!(dec.push_rtp(&[0x18, 4], true, 5, 8), Ok(Some(vec![4])));
    }

    #[test]
    fn av1_frame_layers_filter_and_restore_sizes() {
        let mut enc = Av1Encoder::new(100);
        assert_eq!(enc.packetize_frame(&[0x32, 1, 1]), Ok(vec![]));
        let frame = [
            0x12, 0, // temporal delimiter
            0x0a, 1, 7, // sequence header
            0x42, 1, 9, // tile list
            0x36, 0x28, 1, 2, // temporal_id=1, spatial_id=1
            0x7a, 2, 3, 4, // padding
            0x36, 0x20, 1, 5, // temporal_id=1, spatial_id=0
            0x34, 0x40, 6, // temporal_id=2，末尾不带 size
        ];
        let packets = enc.packetize_frame(&frame).unwrap();
        assert_eq!(packets.len(), 3);
        assert_eq!(packets[0].payload, [0x28, 2, 8, 7, 0x34, 0x28, 2]);
        assert_eq!(packets[1].payload, [0x10, 0x34, 0x20, 5]);
        assert_eq!(packets[2].payload, [0x10, 0x34, 0x40, 6]);
        let mut dec = Av1Decoder::for_frames();
        for (i, packet) in packets.iter().enumerate() {
            assert_eq!(packet.marker, i == 2);
            let out = dec
                .push_rtp(&packet.payload, packet.marker, i as u16, 7)
                .unwrap();
            if packet.marker {
                assert_eq!(
                    out.unwrap(),
                    [0x0a, 1, 7, 0x36, 0x28, 1, 2, 0x36, 0x20, 1, 5, 0x36, 0x40, 1, 6]
                );
            } else {
                assert_eq!(out, None);
            }
        }
        assert_eq!(enc.packetize_frame(&[0x12, 0, 0x7a, 0]), Ok(vec![]));
        assert_eq!(
            enc.packetize_frame(&[0x32, 1, 1]).unwrap()[0].payload,
            [0x10, 0x30, 1]
        );
    }

    #[test]
    fn av1_frame_fragmentation_splits_extension_and_leb128() {
        let mut frame = vec![0x0e, 0x28, 0x80, 1];
        frame.extend(0..128);
        frame.extend_from_slice(&[0x32, 1, 5]);
        for mtu in [2, 3, 6, 131, 133, 135, 1500] {
            let packets = Av1Encoder::new(mtu).packetize_frame(&frame).unwrap();
            let mut dec = Av1Decoder::for_frames();
            for (i, packet) in packets.iter().enumerate() {
                assert!(packet.payload.len() <= mtu);
                assert_eq!(packet.payload[0] & 8 != 0, i == 0);
                assert_eq!(packet.marker, i + 1 == packets.len());
                let out = dec
                    .push_rtp(&packet.payload, packet.marker, i as u16, 7)
                    .unwrap();
                assert_eq!(out.as_ref(), packet.marker.then_some(&frame));
            }
        }
    }

    #[test]
    fn av1_frame_requires_actual_sequence_and_accepts_existing_size() {
        let mut dec = Av1Decoder::for_frames();
        assert_eq!(dec.push_rtp(&[0x18, 0x30, 0], true, 1, 1), Ok(None));
        assert_eq!(dec.push_rtp(&[0x10, 0x30, 1], true, 2, 2), Ok(None));
        assert_eq!(
            dec.push_rtp(&[0, 3, 0x0a, 1, 0], true, 3, 3),
            Ok(Some(vec![0x0a, 1, 0]))
        );
        assert_eq!(
            dec.push_rtp(&[0x50, 0x36, 0x28, 0x81], false, 4, 4),
            Ok(None)
        );
        assert_eq!(
            dec.push_rtp(&[0x90, 0, 4], true, 5, 4),
            Ok(Some(vec![0x36, 0x28, 0x81, 0, 4]))
        );
        assert_eq!(dec.push_rtp(&[0x58, 8], true, 6, 5), Ok(None));
        assert_eq!(dec.push_rtp(&[0x10, 0x30, 1], true, 7, 6), Ok(None));
    }

    #[test]
    fn av1_frame_gap_drops_only_damaged_unit_unless_sequence_is_incomplete() {
        let mut dec = Av1Decoder::for_frames();
        let key = [0x18, 8, 1];
        let plain = [0x10, 0x30, 2];
        assert_eq!(dec.push_rtp(&key, true, 1, 10), Ok(Some(vec![0x0a, 1, 1])));
        assert_eq!(dec.push_rtp(&plain, false, 3, 11), Ok(None));
        assert_eq!(dec.push_rtp(&plain, true, 4, 11), Ok(None));
        assert_eq!(
            dec.push_rtp(&plain, true, 5, 12),
            Ok(Some(vec![0x32, 1, 2]))
        );
        assert_eq!(dec.push_rtp(&key, false, 6, 13), Ok(None));
        assert_eq!(dec.push_rtp(&plain, true, 8, 14), Ok(None));
        assert_eq!(dec.push_rtp(&plain, true, 9, 15), Ok(None));
        assert_eq!(dec.push_rtp(&key, true, 11, 16), Ok(Some(vec![0x0a, 1, 1])));
    }

    #[test]
    fn av1_frame_rejects_truncated_and_mismatched_obus() {
        let mut enc = Av1Encoder::new(100);
        for bytes in [
            &[][..],
            &[0x0e],
            &[0x0a, 0x80],
            &[0x0a, 2, 0],
            &[0x0a, 0, 0x7a, 1],
        ] {
            assert!(enc.packetize_frame(bytes).is_err());
        }
        assert_eq!(enc.packetize_frame(&[0x30, 1]), Ok(vec![]));
        let mut dec = Av1Decoder::for_frames();
        for payload in [
            &[0x10, 0x0e][..],
            &[0x10, 0x0a, 0x80],
            &[0x10, 0x0a, 0, 1],
            &[0x10, 0x0a, 2, 1],
            &[0, 0],
            &[0, 0x80],
        ] {
            assert!(dec.push(payload).is_err());
        }
        let mut oversized_leb = vec![0x0a];
        oversized_leb.extend([0x80; 8]);
        oversized_leb.push(0);
        assert_eq!(
            enc.packetize_frame(&oversized_leb),
            Err(Error::InvalidDescriptor)
        );
        assert_eq!(dec.push(&[0x10, 8, 1]), Ok(Some(vec![0x0a, 1, 1])));
    }

    #[test]
    fn av1_frame_cap_includes_restored_size_and_drops_damaged_unit() {
        // OBU 头 + 四字节 LEB128 + 内容恰好为 16 MiB。
        let mut packet = vec![0x10, 8];
        packet.resize(1 + MAX_FRAME - 4, 0x5a);
        let mut dec = Av1Decoder::for_frames();
        let frame = dec.push_rtp(&packet, true, 1, 9).unwrap().unwrap();
        assert_eq!(frame.len(), MAX_FRAME);
        assert_eq!(
            decode_leb128(&frame[1..]),
            Some(((MAX_FRAME - 5) as u64, 4))
        );
        drop(frame);
        packet.push(0x5a);
        assert_eq!(
            dec.push_rtp(&packet, false, 2, 10),
            Err(Error::FrameTooLarge)
        );
        let key = [0, 3, 0x0a, 1, 0];
        assert_eq!(dec.push_rtp(&key, true, 3, 10), Ok(None));
        assert_eq!(dec.push_rtp(&key, true, 4, 11), Ok(Some(vec![0x0a, 1, 0])));
        packet.resize(MAX_FRAME + 1, 0);
        assert_eq!(
            Av1Encoder::new(1500).packetize_frame(&packet),
            Err(Error::FrameTooLarge)
        );
    }

    #[test]
    fn av1_push_rtp_timestamp_and_marker_deliver_both_in_order() {
        let mut dec = Av1Decoder::new();
        assert_eq!(dec.push_rtp(&[0x10, 1], false, 1, 3), Ok(None));
        assert_eq!(dec.push_rtp(&[0x10, 2], true, 2, 4), Ok(Some(vec![1])));
        assert_eq!(dec.take_pending(), Some((4, vec![2])));
        assert_eq!(dec.take_pending(), None);

        assert_eq!(dec.push_rtp(&[0x10, 3], false, 3, 5), Ok(None));
        assert_eq!(
            dec.push_rtp_timed(&[0x18, 4], true, 4, 6),
            Ok(Some((5, vec![3])))
        );
        assert_eq!(
            dec.push_rtp_timed(&[0x10, 5], true, 5, 7),
            Ok(Some((6, vec![4])))
        );
        assert_eq!(dec.take_pending(), Some((7, vec![5])));

        assert_eq!(dec.push_rtp(&[0x10, 6], false, 6, 8), Ok(None));
        assert!(dec.push_rtp(&[0x20, 3, 1], true, 7, 9).is_err());
        assert_eq!(dec.take_pending(), Some((8, vec![6])));
    }

    #[test]
    fn av1_push_rtp_reassembly_cap() {
        let mut dec = Av1Decoder::new();
        assert_eq!(dec.push_rtp(&[0x50, 1, 2, 3], false, 0, 0), Ok(None));
        let mut payload = vec![0xD0];
        payload.extend(vec![0x5A; 1390]);
        let mut seq = 1u16;
        let mut outcome = Ok(None);
        for _ in 0..13_000 {
            outcome = dec.push_rtp(&payload, false, seq, 0);
            seq = seq.wrapping_add(1);
            if outcome.is_err() {
                break;
            }
        }
        assert!(matches!(outcome, Err(Error::FrameTooLarge)));
        // N 位开启新序列后恢复输出。
        assert_eq!(
            dec.push_rtp(&[0x18, 0x0a, 1, 0], true, seq, 1),
            Ok(Some(vec![0x0a, 1, 0]))
        );
    }

    // ── VP8/VP9 push_rtp：时间戳、重组上限与恢复 ────────────────────

    #[test]
    fn vp8_push_rtp_timestamp_mismatch_and_recovery() {
        let key = [
            0x10, 0x00, 0x00, 0x00, 0x9D, 0x01, 0x2A, 0x00, 0x00, 0x00, 0x00,
        ];
        let mut dec = Vp8Decoder::new();
        assert_eq!(dec.push_rtp(&[0x10, 0xAA], false, 7000, 0), Ok(None));
        assert_eq!(dec.push_rtp(&[0x00, 0xBB], false, 7000, 1), Ok(None));
        assert_eq!(dec.push_rtp(&[0x00, 0xDD], true, 7001, 0), Ok(None));
        assert_eq!(
            dec.push_rtp(&key, true, 7002, 2),
            Ok(Some(key[1..].to_vec()))
        );
    }

    #[test]
    fn vp9_push_rtp_timestamp_mismatch_and_recovery() {
        let key = [0x0C, 0x80, 0x49, 0x83, 0x42];
        let mut dec = Vp9Decoder::new();
        assert_eq!(dec.push_rtp(&[0x08, 0xAA], false, 8000, 0), Ok(None));
        assert_eq!(dec.push_rtp(&[0x00, 0xBB], false, 8000, 1), Ok(None));
        assert_eq!(dec.push_rtp(&[0x00, 0xDD], true, 8001, 0), Ok(None));
        assert_eq!(
            dec.push_rtp(&key, true, 8002, 2),
            Ok(Some(vec![0x80, 0x49, 0x83, 0x42]))
        );
    }

    #[test]
    fn vp9_push_rtp_reassembly_cap() {
        let mut dec = Vp9Decoder::new();
        assert_eq!(dec.push_rtp(&[0x08, 0x01], false, 0, 0), Ok(None));
        let mut payload = vec![0x00];
        payload.extend(vec![0x00; 1390]);
        let mut seq = 1u16;
        let mut outcome = Ok(None);
        for _ in 0..13_000 {
            outcome = dec.push_rtp(&payload, false, seq, 0);
            seq = seq.wrapping_add(1);
            if outcome.is_err() {
                break;
            }
        }
        assert!(matches!(outcome, Err(Error::FrameTooLarge)));
        assert_eq!(
            dec.push_rtp(&[0x0C, 0x80, 0x49, 0x83, 0x42], true, seq, 1),
            Ok(Some(vec![0x80, 0x49, 0x83, 0x42]))
        );
    }

    #[test]
    fn vp8_push_rtp_reassembly_cap() {
        let mut dec = Vp8Decoder::new();
        assert_eq!(dec.push_rtp(&[0x10, 0x01], false, 0, 0), Ok(None));
        let mut payload = vec![0x00];
        payload.extend(vec![0x00; 1390]);
        let mut seq = 1u16;
        let mut outcome = Ok(None);
        for _ in 0..13_000 {
            outcome = dec.push_rtp(&payload, false, seq, 0);
            seq = seq.wrapping_add(1);
            if outcome.is_err() {
                break;
            }
        }
        assert!(matches!(outcome, Err(Error::FrameTooLarge)));
        let key = [
            0x10, 0x00, 0x00, 0x00, 0x9D, 0x01, 0x2A, 0x00, 0x00, 0x00, 0x00,
        ];
        assert_eq!(
            dec.push_rtp(&key, true, seq, 1),
            Ok(Some(key[1..].to_vec()))
        );
    }
}
