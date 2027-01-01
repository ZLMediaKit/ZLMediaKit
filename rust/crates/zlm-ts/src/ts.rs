//! 单节目 MPEG-TS 封装。PTS、DTS 和 PCR 基准均使用 90 kHz 时钟。

const TS_PACKET_SIZE: usize = 188;
const PAYLOAD_SIZE: usize = TS_PACKET_SIZE - 4;
const VIDEO_PID: u16 = 0x0100;
const AUDIO_PID: u16 = 0x0101;

// CRC-32/MPEG-2：最高位优先，不反射，也不进行最终异或。
fn crc32(data: &[u8]) -> u32 {
    let mut crc = u32::MAX;
    for &byte in data {
        crc ^= u32::from(byte) << 24;
        for _ in 0..8 {
            let high_bit = crc & 0x8000_0000;
            crc <<= 1;
            if high_bit != 0 {
                crc ^= 0x04c1_1db7;
            }
        }
    }
    crc
}

fn encode_pts(pts: u64, prefix: u8) -> [u8; 5] {
    [
        prefix | ((pts >> 29) as u8 & 0x0e) | 1,
        (pts >> 22) as u8,
        ((pts >> 14) as u8 & 0xfe) | 1,
        (pts >> 7) as u8,
        (pts as u8) << 1 | 1,
    ]
}

/// 从 PES 时间戳字段提取 33 位 PTS 或 DTS。
pub fn decode_pts(b: &[u8; 5]) -> u64 {
    (u64::from(b[0] & 0x0e) << 29)
        | (u64::from(b[1]) << 22)
        | (u64::from(b[2] & 0xfe) << 14)
        | (u64::from(b[3]) << 7)
        | u64::from(b[4] >> 1)
}

fn packet(pid: u16, cc: &mut u8, start: bool) -> [u8; TS_PACKET_SIZE] {
    let mut pkt = [0xff; TS_PACKET_SIZE];
    let [hi, lo] = pid.to_be_bytes();
    pkt[..4].copy_from_slice(&[0x47, hi | (u8::from(start) << 6), lo, 0x10 | *cc]);
    *cc = (*cc + 1) & 0x0f;
    pkt
}

fn psi_packet(
    pid: u16,
    cc: &mut u8,
    table_id: u8,
    version: u8,
    body: &[u8],
) -> [u8; TS_PACKET_SIZE] {
    let mut pkt = packet(pid, cc, true);
    pkt[4] = 0; // pointer_field
    let section = &mut pkt[5..];
    // 单节表，transport_stream_id 和 program_number 均为 1。
    let len = (body.len() + 5 + 4) as u16;
    section[0] = table_id;
    let flags = if table_id == 0x42 { 0xf000 } else { 0xb000 };
    section[1..3].copy_from_slice(&(flags | len).to_be_bytes());
    section[3..8].copy_from_slice(&[0, 1, 0xc1 | (version << 1), 0, 0]);
    let end = 8 + body.len();
    section[8..end].copy_from_slice(body);
    let crc = crc32(&section[..end]);
    section[end..end + 4].copy_from_slice(&crc.to_be_bytes());
    pkt
}

fn pes_header(
    header: &mut [u8],
    stream_id: u8,
    pts: u64,
    dts: Option<u64>,
    aligned: bool,
) -> usize {
    header[..4].copy_from_slice(&[0, 0, 1, stream_id]);
    header[6] = if aligned { 0x84 } else { 0x80 };
    if let Some(dts) = dts {
        header[7..9].copy_from_slice(&[0xc0, 10]);
        header[9..14].copy_from_slice(&encode_pts(pts, 0x31));
        header[14..19].copy_from_slice(&encode_pts(dts, 0x11));
        19
    } else {
        header[7..9].copy_from_slice(&[0x80, 5]);
        header[9..14].copy_from_slice(&encode_pts(pts, 0x21));
        14
    }
}

/// 将 PES 头和 ES 数据直接写入 TS 包，只有首包携带 PES 头和可选 PCR。
fn packetize(
    mut emit: impl FnMut(&[u8; TS_PACKET_SIZE]),
    pid: u16,
    cc: &mut u8,
    mut header: &[u8],
    mut data: &[u8],
    mut pcr: Option<u64>,
    is_key: bool,
) {
    let mut start_pes = true;
    while !header.is_empty() || !data.is_empty() {
        let mut pkt = packet(pid, cc, start_pes);
        let random_access = start_pes && is_key;
        let adaptation = if pcr.is_some() {
            8
        } else if random_access {
            2
        } else {
            0
        };
        let prefix_len = header.len().min(PAYLOAD_SIZE - adaptation);
        let capacity = PAYLOAD_SIZE - adaptation - prefix_len;
        let take = data.len().min(capacity);
        let start = TS_PACKET_SIZE - take - prefix_len;
        // 有效负载靠右放；若仅剩一个字节，适配字段只有长度字节，没有 flags。
        if start > 4 {
            pkt[3] |= 0x20;
            pkt[4] = (start - 5) as u8;
            if start > 5 {
                pkt[5] = if random_access { 0x40 } else { 0 };
            }
        }
        if let Some(base) = pcr.take() {
            pkt[5] |= 0x10;
            // PCR_base 占 33 位，随后是 6 个保留位和 9 位全零的 PCR_ext。
            let value = (base << 15) | 0x7e00;
            pkt[6..12].copy_from_slice(&value.to_be_bytes()[2..]);
        }
        pkt[start..start + prefix_len].copy_from_slice(&header[..prefix_len]);
        pkt[start + prefix_len..].copy_from_slice(&data[..take]);
        emit(&pkt);
        data = &data[take..];
        header = &header[prefix_len..];
        start_pes = false;
    }
}

/// 音频 ES 对应的 PMT stream_type。
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
#[repr(u8)]
pub enum AudioCodec {
    Aac = 0x0f,
    Ac3 = 0x81,
    Mp3 = 0x03,
}

pub struct TsMuxer {
    pat_pmt_interval: u32,
    video_pid: u16,
    audio_pid: u16,
    pmt_pid: u16,
    video_cc: u8,
    audio_cc: u8,
    pmt_cc: u8,
    pmt_streams: Option<(bool, bool)>,
    pmt_version: u8,
    pat_cc: u8,
    pkt_count: u32,
    audio_codec: AudioCodec,
    has_video: bool,
    has_audio: bool,
}

impl Default for TsMuxer {
    fn default() -> Self {
        Self::new()
    }
}

impl TsMuxer {
    pub fn new() -> Self {
        Self::with_config(0x1000, 10, AudioCodec::Aac)
    }

    /// 间隔按输入帧计。PMT PID 不得为保留 PID 或与 ES PID 冲突。
    pub fn with_config(pmt_pid: u16, pat_pmt_interval: u32, audio_codec: AudioCodec) -> Self {
        assert!((0x10..=0x1ffe).contains(&pmt_pid) && !matches!(pmt_pid, VIDEO_PID | AUDIO_PID));
        assert!(pat_pmt_interval > 0);
        Self {
            pat_pmt_interval,
            video_pid: VIDEO_PID,
            audio_pid: AUDIO_PID,
            pmt_pid,
            video_cc: 0,
            audio_cc: 0,
            pmt_cc: 0,
            pmt_streams: None,
            pmt_version: 0,
            pat_cc: 0,
            pkt_count: 0,
            audio_codec,
            has_video: false,
            has_audio: false,
        }
    }

    /// 已知输入轨道时可在第一帧前指定，避免首段 PMT 只包含先到达的轨道。
    /// 未指定的轨道仍会在收到第一帧时自动加入。
    pub fn set_tracks(&mut self, has_video: bool, has_audio: bool) {
        self.has_video = has_video;
        self.has_audio = has_audio;
    }

    pub fn make_pat(&mut self) -> [u8; TS_PACKET_SIZE] {
        let [hi, lo] = (0xe000 | self.pmt_pid).to_be_bytes();
        psi_packet(0, &mut self.pat_cc, 0, 0, &[0, 1, hi, lo])
    }

    pub fn make_pmt(&mut self, has_video: bool, has_audio: bool) -> [u8; TS_PACKET_SIZE] {
        let pcr_pid = match (has_video, has_audio) {
            (true, _) => self.video_pid,
            (false, true) => self.audio_pid,
            (false, false) => 0x1fff,
        };
        let mut body = [0; 14];
        body[..2].copy_from_slice(&(0xe000 | pcr_pid).to_be_bytes());
        body[2] = 0xf0; // program_info_length = 0
        let mut end = 4;
        for (present, kind, pid) in [
            (has_video, 0x1b, self.video_pid),
            (has_audio, self.audio_codec as u8, self.audio_pid),
        ] {
            if present {
                let [hi, lo] = (0xe000 | pid).to_be_bytes();
                body[end..end + 5].copy_from_slice(&[kind, hi, lo, 0xf0, 0]);
                end += 5;
            }
        }
        let streams = (has_video, has_audio);
        if self
            .pmt_streams
            .replace(streams)
            .is_some_and(|last| last != streams)
        {
            self.pmt_version = (self.pmt_version + 1) & 31;
        }
        psi_packet(
            self.pmt_pid,
            &mut self.pmt_cc,
            2,
            self.pmt_version,
            &body[..end],
        )
    }

    /// 写入一帧 Annex B H.264 数据，时间戳以 90 kHz 为单位。
    pub fn write_video(&mut self, data: &[u8], pts: u64, dts: u64, is_key: bool) -> Vec<u8> {
        self.write_frame(data, pts, Some(dts), is_key)
    }

    /// 写入一帧音频（AAC 使用 ADTS），时间戳以 90 kHz 为单位。
    pub fn write_audio(&mut self, data: &[u8], pts: u64) -> Vec<u8> {
        self.write_frame(data, pts, None, false)
    }

    fn write_frame(
        &mut self,
        mut data: &[u8],
        pts: u64,
        dts: Option<u64>,
        is_key: bool,
    ) -> Vec<u8> {
        if data.is_empty() {
            return Vec::new();
        }
        let video = dts.is_some();
        self.has_video |= video;
        self.has_audio |= !video;
        let tables = self.pmt_streams != Some((self.has_video, self.has_audio))
            || is_key
            || self.pkt_count == 0
            || self.pkt_count >= self.pat_pmt_interval;
        let packets = (data.len() + 19 + 8).div_ceil(PAYLOAD_SIZE) + if tables { 2 } else { 0 };
        let mut out = Vec::with_capacity(packets * TS_PACKET_SIZE);
        if tables {
            out.extend_from_slice(&self.make_pat());
            out.extend_from_slice(&self.make_pmt(self.has_video, self.has_audio));
            self.pkt_count = 0;
        }
        self.pkt_count += 1;

        let (pid, cc, stream_id, mut pcr) = if video {
            (self.video_pid, &mut self.video_cc, 0xe0, dts)
        } else {
            let id = if self.audio_codec == AudioCodec::Ac3 {
                0xbd
            } else {
                0xc0
            };
            (
                self.audio_pid,
                &mut self.audio_cc,
                id,
                (!self.has_video).then_some(pts),
            )
        };
        let mut header = [0; 19];
        pes_header(&mut header, stream_id, pts, dts, false);

        // 只有视频允许 PES_packet_length 为零；超长音频拆成有界 PES，续包不重复 PTS。
        loop {
            let overhead = 3 + usize::from(header[8]);
            let size = if video {
                data.len()
            } else {
                data.len().min(u16::MAX as usize - overhead)
            };
            let len = u16::try_from(size + overhead).unwrap_or(0);
            header[4..6].copy_from_slice(&len.to_be_bytes());
            packetize(
                |packet| out.extend_from_slice(packet),
                pid,
                cc,
                &header[..6 + overhead],
                &data[..size],
                pcr.take(),
                is_key,
            );
            data = &data[size..];
            if data.is_empty() {
                return out;
            }
            header[7..9].fill(0);
        }
    }
}

const PMT_PID: u16 = 0x100;
const MAX_STREAMS: usize = 4;
const OPUS: u8 = 0x9c;

struct Stream {
    pid: u16,
    codec: u8,
    stream_id: u8,
    cc: u8,
}

// media-server checks the first Annex B NAL, ignoring empty H.264 NALs.
fn aud_prefix(codec: u8, data: &[u8]) -> &'static [u8] {
    if !matches!(codec, 0x1b | 0x24 | 0x33) {
        return &[];
    }
    let first = data
        .windows(5)
        .find(|w| w[..3] == [0, 0, 1] && (codec != 0x1b || w[3] & 31 != 0));
    match codec {
        0x1b if first.is_none_or(|n| n[3] & 31 != 9) => &[0, 0, 0, 1, 9, 0xf0],
        0x24 if first.is_none_or(|n| (n[3] >> 1) & 63 != 35) => &[0, 0, 0, 1, 0x46, 1, 0x50],
        0x33 if first.is_none_or(|n| n[4] >> 3 != 20) => &[0, 0, 0, 1, 0, 0xa1, 0x28],
        _ => &[],
    }
}

/// Single-program TS for MpegMuxer. The caller assigns PIDs in registration order.
#[derive(Default)]
pub struct MpegTsMuxer {
    streams: Vec<Stream>,
    sdt_cc: u8,
    sent_sdt: bool,
    pat_cc: u8,
    pmt_cc: u8,
    pcr_pid: u16,
    last_pat: u64,
    pat_cycle: u8,
}

impl MpegTsMuxer {
    pub fn add_stream(&mut self, pid: u16, codec: u8) -> bool {
        if self.streams.len() == MAX_STREAMS || pid != PMT_PID + 1 + self.streams.len() as u16 {
            return false;
        }
        // PSI_STREAM_* and PES stream IDs used by media-server's mpeg_stream_type_*.
        let stream_id = match codec {
            0x02 | 0x1b | 0x24 | 0x33 | 0x80 | 0x9d..=0x9f => 0xe0,
            0x03 | 0x04 | 0x0f | 0x90..=0x93 | 0x99 | 0x9b | OPUS => 0xc0,
            0x21 => 0xbd,
            _ => return false,
        };
        self.streams.push(Stream {
            pid,
            codec,
            stream_id,
            cc: 0,
        });
        self.last_pat = 0;
        true
    }

    fn pmt(&mut self) -> [u8; TS_PACKET_SIZE] {
        // With no extradata only Opus needs ES descriptors (registration and channel count).
        const OPUS_DESC: &[u8] = b"\x05\x04Opus\x7f\x02\x80\x02";
        let mut body = [0; 4 + MAX_STREAMS * (5 + OPUS_DESC.len())];
        body[..2].copy_from_slice(&(0xe000 | self.pcr_pid).to_be_bytes());
        body[2] = 0xf0;
        let mut end = 4;
        for stream in &self.streams {
            let (kind, desc) = if stream.codec == OPUS {
                (6, OPUS_DESC)
            } else {
                (stream.codec, &[][..])
            };
            let [hi, lo] = (0xe000 | stream.pid).to_be_bytes();
            body[end..end + 5].copy_from_slice(&[kind, hi, lo, 0xf0, desc.len() as u8]);
            end += 5;
            body[end..end + desc.len()].copy_from_slice(desc);
            end += desc.len();
        }
        psi_packet(
            PMT_PID,
            &mut self.pmt_cc,
            2,
            self.streams.len() as u8,
            &body[..end],
        )
    }

    /// Upper bound: SDT, PAT, PMT, PCR, both timestamps, and AUD or Opus control bytes.
    pub fn output_bound(len: usize) -> Option<usize> {
        let bytes = len.checked_add(8 + 19 + 7.max(3 + len / 255))?;
        (3 + bytes.div_ceil(PAYLOAD_SIZE)).checked_mul(TS_PACKET_SIZE)
    }

    /// Write one ES access unit. PTS, DTS and PCR use the 90 kHz time base.
    pub fn write(
        &mut self,
        pid: u16,
        data: &[u8],
        pts: u64,
        dts: u64,
        key: bool,
        mut emit: impl FnMut(&[u8; TS_PACKET_SIZE]),
    ) -> bool {
        let Some(index) = pid.checked_sub(PMT_PID + 1).map(usize::from) else {
            return false;
        };
        let Some(stream) = self.streams.get(index) else {
            return false;
        };
        let video = stream.stream_id == 0xe0;
        if self.pcr_pid == 0 {
            // Keep libmpeg's initial PAT counter, but don't count subsequent SDT packets on PID 0.
            self.pat_cc = 1;
            self.pcr_pid = pid;
        }
        if !self.sent_sdt {
            // DVB service descriptor: keep the provider and service advertised by libmpeg.
            let service =
                b"\x00\x01\xff\x00\x01\xfc\x80\x20\x48\x1e\x01\x07ireader\x14ireader/media-server";
            emit(&psi_packet(0x11, &mut self.sdt_cc, 0x42, 0, service));
            self.sent_sdt = dts != 0;
        }
        if video && self.pcr_pid != pid {
            self.pcr_pid = pid;
            self.last_pat = 0;
        }
        self.pat_cycle += 1;
        if self.pat_cycle == 50
            || self.last_pat == 0
            || dts.saturating_sub(self.last_pat) >= 400 * 90
            || (video && key)
        {
            self.last_pat = dts;
            self.pat_cycle = 0;
            let [hi, lo] = (0xe000 | PMT_PID).to_be_bytes();
            emit(&psi_packet(0, &mut self.pat_cc, 0, 0, &[0, 1, hi, lo]));
            emit(&self.pmt());
        }
        if data.is_empty() {
            return true;
        }

        let stream = &mut self.streams[index];
        let mut header = [0; 19 + 7];
        let len = pes_header(
            &mut header,
            stream.stream_id,
            pts,
            (dts != pts).then_some(dts),
            key,
        );
        let mut opus;
        let prefix = if stream.codec == OPUS
            && !(data.len() >= 3 && data[0] == 0x7f && data[1] & 0xe0 == 0xe0)
        {
            // ETSI TS 103 491: one lacing byte per 255 bytes, then the remainder.
            opus = header[..len].to_vec();
            opus.extend_from_slice(&[0x7f, 0xe0]);
            opus.resize(len + 2 + data.len() / 255, 255);
            opus.push((data.len() % 255) as u8);
            opus.as_mut_slice()
        } else {
            let aud = aud_prefix(stream.codec, data);
            header[len..len + aud.len()].copy_from_slice(aud);
            &mut header[..len + aud.len()]
        };
        let pes_len = u16::try_from(prefix.len() - 6 + data.len()).unwrap_or(0);
        prefix[4..6].copy_from_slice(&pes_len.to_be_bytes());
        packetize(
            emit,
            pid,
            &mut stream.cc,
            prefix,
            data,
            (pid == self.pcr_pid).then_some(dts),
            key,
        );
        true
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn pid(packet: &[u8]) -> u16 {
        u16::from_be_bytes([packet[1], packet[2]]) & 0x1fff
    }

    fn payload(packet: &[u8]) -> &[u8] {
        if packet[3] & 0x20 == 0 {
            &packet[4..]
        } else {
            &packet[5 + usize::from(packet[4])..]
        }
    }

    #[test]
    fn pat_is_188_bytes_and_starts_with_sync() {
        let mut m = TsMuxer::new();
        let pkt = m.make_pat();
        assert_eq!(pkt.len(), 188);
        assert_eq!(pkt[0], 0x47);
        assert_eq!(pid(&pkt), 0);
        assert_eq!(&pkt[4..8], &[0, 0, 0xb0, 13]);
        assert_eq!(&pkt[15..17], &[0xf0, 0]);
        assert_eq!(crc32(&pkt[5..21]), 0);
        assert!(pkt[21..].iter().all(|&b| b == 0xff));
    }

    #[test]
    fn pmt_is_188_bytes_with_table_id_02() {
        let mut m = TsMuxer::new();
        let pkt = m.make_pmt(true, true);
        assert_eq!(pkt.len(), 188);
        assert_eq!(pkt[0], 0x47);
        assert_eq!(pid(&pkt), m.pmt_pid);
        assert_eq!(&pkt[4..8], &[0, 2, 0xb0, 23]);
        assert_eq!(&pkt[13..17], &[0xe1, 0, 0xf0, 0]);
        assert_eq!(&pkt[17..22], &[0x1b, 0xe1, 0, 0xf0, 0]);
        assert_eq!(&pkt[22..27], &[0x0f, 0xe1, 1, 0xf0, 0]);
        assert_eq!(crc32(&pkt[5..31]), 0);
    }

    #[test]
    fn pmt_version_tracks_the_advertised_streams() {
        let mut mux = TsMuxer::new();
        for i in 0..36 {
            let video = i % 2 == 0;
            for _ in 0..2 {
                let pmt = mux.make_pmt(video, true);
                assert_eq!((pmt[10] >> 1) & 31, i & 31);
                assert_eq!(pid(&pmt), 0x1000);
            }
        }
    }

    #[test]
    fn empty_input_does_not_announce_tracks_or_consume_counters() {
        let mut mux = TsMuxer::new();
        assert!(mux.write_video(&[], 0, 0, true).is_empty());
        assert!(mux.write_audio(&[], 0).is_empty());
        let audio = mux.write_audio(&[1], 0);
        assert_eq!(&audio[188 + 13..188 + 18], &[0xe1, 1, 0xf0, 0, 0x0f]);
        let (packets, rest) = audio.as_chunks::<188>();
        assert!(rest.is_empty());
        assert!(packets.iter().all(|p| p[3] & 15 == 0));
    }

    #[test]
    fn write_video_output_is_multiple_of_188() {
        for size in [16, 157, 158, 340, 341, 500, 70_000] {
            let data = vec![0x55; size];
            let out = TsMuxer::new().write_video(&data, 90_000, 87_000, true);
            let (packets, rest) = out.as_chunks::<188>();
            assert!(rest.is_empty());
            let mut pes = Vec::new();
            for (i, packet) in packets[2..].iter().enumerate() {
                assert_eq!(packet[0], 0x47);
                assert_eq!(pid(packet), 0x100);
                assert_eq!(packet[1] & 0x40 != 0, i == 0);
                assert_eq!(packet[3] & 0x0f, (i & 15) as u8);
                if i == 0 {
                    assert_eq!(packet[5], 0x50);
                    assert_eq!(&packet[6..12], &[0, 0, 0xa9, 0xec, 0x7e, 0]);
                }
                pes.extend_from_slice(payload(packet));
            }
            assert_eq!(&pes[..4], &[0, 0, 1, 0xe0]);
            assert_eq!(
                u16::from_be_bytes([pes[4], pes[5]]),
                u16::try_from(size + 13).unwrap_or(0)
            );
            assert_eq!(&pes[6..9], &[0x80, 0xc0, 10]);
            assert_eq!(&pes[9..14], &encode_pts(90_000, 0x31));
            assert_eq!(&pes[14..19], &encode_pts(87_000, 0x11));
            assert_eq!(&pes[19..], data);
        }
    }

    #[test]
    fn one_byte_adaptation_field_has_no_flags() {
        let mut mux = TsMuxer::new();
        mux.write_video(&[0; 500], 0, 0, true);
        let out = mux.write_audio(&[0xab; 169], 90_000);
        let packet = out.last_chunk::<188>().unwrap();
        assert_eq!(&packet[3..5], &[0x30, 0]);
        assert_eq!(&payload(packet)[14..], &[0xab; 169]);
    }

    #[test]
    fn audio_starts_program_and_video_updates_pmt() {
        let mut mux = TsMuxer::new();
        let out = mux.write_audio(&[1; 12], 0);
        assert_eq!(out.len(), 3 * 188);
        let pmt = &out[188..376];
        assert_eq!(&pmt[13..18], &[0xe1, 1, 0xf0, 0, 0x0f]);
        assert_eq!(out[376 + 5], 0x10);
        assert_eq!(
            &payload(&out[376..])[..9],
            &[0, 0, 1, 0xc0, 0, 20, 0x80, 0x80, 5]
        );
        let out = mux.write_video(&[2; 16], 90_000, 90_000, false);
        assert_eq!(out.len(), 3 * 188);
        assert_eq!(out[188 + 10], 0xc3);
        assert_eq!(&out[188 + 13..188 + 18], &[0xe1, 0, 0xf0, 0, 0x1b]);
        assert_eq!(out[188 + 22], 0x0f);
        assert_eq!(out[376 + 5], 0x10);
    }

    #[test]
    fn configured_tables_follow_frame_interval_and_wrap_counters() {
        for (codec, kind, stream_id) in [(AudioCodec::Ac3, 0x81, 0xbd), (AudioCodec::Mp3, 3, 0xc0)]
        {
            let mut mux = TsMuxer::with_config(0x1200, 2, codec);
            for frame in 0..35 {
                let out = mux.write_audio(&[1; 8], frame * 1920);
                let (packets, rest) = out.as_chunks::<188>();
                assert!(rest.is_empty());
                if frame % 2 == 0 {
                    assert_eq!(packets.len(), 3);
                    assert_eq!(&packets[0][15..17], &[0xf2, 0]);
                    assert_eq!(pid(&packets[1]), 0x1200);
                    assert_eq!(packets[1][17], kind);
                    for table in &packets[..2] {
                        assert_eq!(table[3] & 15, (frame / 2) as u8 & 15);
                    }
                } else {
                    assert_eq!(packets.len(), 1);
                }
                let packet = packets.last().unwrap();
                assert_eq!(packet[3] & 15, frame as u8 & 15);
                assert_eq!(payload(packet)[3], stream_id);
            }
        }
    }

    #[test]
    fn long_audio_has_bounded_pes_lengths() {
        let data = vec![0x55; 65_528];
        let out = TsMuxer::new().write_audio(&data, 90_000);
        let (packets, rest) = out.as_chunks::<188>();
        assert!(rest.is_empty());
        let mut recovered = Vec::new();
        let mut pes_count = 0;
        for packet in &packets[2..] {
            let mut bytes = payload(packet);
            if packet[1] & 0x40 != 0 {
                if pes_count == 0 {
                    assert_eq!(&bytes[4..9], &[0xff, 0xff, 0x80, 0x80, 5]);
                } else {
                    assert_eq!(&bytes[4..9], &[0, 4, 0x80, 0, 0]);
                }
                pes_count += 1;
                bytes = &bytes[9 + usize::from(bytes[8])..];
            }
            recovered.extend_from_slice(bytes);
        }
        assert_eq!(pes_count, 2);
        assert_eq!(recovered, data);
    }

    #[test]
    fn program_tracks_keep_their_own_pid_pcr_and_continuity() {
        let mut mux = MpegTsMuxer::default();
        assert!(mux.add_stream(0x101, 0x0f));
        assert!(mux.add_stream(0x102, 0x0f));
        assert!(!mux.add_stream(0x102, 0x1b));
        assert!(!mux.add_stream(0x103, 0));
        let mut out = Vec::new();
        assert!(!mux.write(0x103, &[1], 0, 0, false, |_| unreachable!()));
        assert!(mux.write(0x102, &[1], 900, 900, false, |p| out.push(*p)));
        assert_eq!(
            out.iter().map(|p| pid(p)).collect::<Vec<_>>(),
            [0x11, 0, 0x100, 0x102]
        );
        for packet in &out[..3] {
            let size = 3 + usize::from(packet[7]);
            assert_eq!(crc32(&packet[5..5 + size]), 0);
        }
        assert_eq!(&out[2][13..17], &[0xe1, 2, 0xf0, 0]);
        assert_eq!(out[3][5], 0x10);
        assert!(mux.add_stream(0x103, 0x24));
        assert!(mux.add_stream(0x104, 0x1b));
        assert!(!mux.add_stream(0x105, 0x0f));
        out.clear();
        let nalu = [0, 0, 1, 0x26, 1, 0x80];
        assert!(mux.write(0x103, &nalu, 4500, 2700, true, |p| out.push(*p)));
        assert_eq!(
            out.iter().map(|p| pid(p)).collect::<Vec<_>>(),
            [0, 0x100, 0x103]
        );
        assert_eq!(&out[1][13..17], &[0xe1, 3, 0xf0, 0]);
        assert_eq!(
            [out[1][17], out[1][22], out[1][27], out[1][32]],
            [0x0f, 0x0f, 0x24, 0x1b]
        );
        assert_eq!(out[2][5], 0x50);
        let pes = payload(&out[2]);
        assert_eq!(&pes[6..9], &[0x84, 0xc0, 10]);
        assert_eq!(decode_pts(pes[9..14].try_into().unwrap()), 4500);
        assert_eq!(decode_pts(pes[14..19].try_into().unwrap()), 2700);
        assert_eq!(&pes[19..26], &[0, 0, 0, 1, 0x46, 1, 0x50]);
        assert_eq!(&pes[26..], &nalu);
        for (id, cc) in [(0x102, 1), (0x101, 0), (0x102, 2)] {
            out.clear();
            assert!(mux.write(id, &[1; 169], 3000, 3000, false, |p| out.push(*p)));
            assert_eq!(out.len(), 1);
            assert_eq!(&out[0][3..5], &[0x30 | cc, 0]);
        }
    }

    #[test]
    fn program_repeats_tables_on_idr_time_and_frame_intervals_without_duplicating_aud() {
        let mut mux = MpegTsMuxer::default();
        assert!(mux.add_stream(0x101, 0x1b));
        let data = [0, 0, 1, 9, 0xf0, 0, 0, 1, 0x65, 0x88];
        for frame in 0..55 {
            let dts = if frame < 53 { 90 } else { 36_090 };
            let mut out = Vec::new();
            assert!(mux.write(0x101, &data, dts, dts, frame == 2, |p| out.push(*p)));
            let count = match frame {
                0 => 4,
                2 | 52 | 53 => 3,
                _ => 1,
            };
            assert_eq!(out.len(), count, "frame {frame}");
            let pes = payload(out.last().unwrap());
            assert_eq!(&pes[7..9], &[0x80, 5]);
            assert_eq!(&pes[14..], &data);
        }
    }

    #[test]
    fn zero_start_repeats_service_tables_with_per_pid_counters() {
        let mut mux = MpegTsMuxer::default();
        assert!(mux.add_stream(0x101, 0x0f));
        for (i, dts) in [0, 0, 1920].into_iter().enumerate() {
            let mut cc = Vec::new();
            assert!(mux.write(0x101, &[0xff; 17], dts, dts, false, |p| cc.push(p[3] & 15)));
            let i = i as u8;
            assert_eq!(cc, [i, i + 1, i, i]);
        }
        let mut ids = Vec::new();
        assert!(mux.write(0x101, &[0xff; 17], 3840, 3840, false, |p| ids.push(pid(p))));
        assert_eq!(ids, [0x101]);
    }

    #[test]
    fn opus_lacing_spans_packets_and_stays_inside_the_output_bound() {
        for len in [1, 254, 255, 510, 65_000] {
            let mut mux = MpegTsMuxer::default();
            assert!(mux.add_stream(0x101, OPUS));
            let mut packets = Vec::new();
            let data = vec![0x33; len];
            assert!(mux.write(0x101, &data, 90, 90, false, |p| packets.push(*p)));
            assert!(packets.len() * TS_PACKET_SIZE <= MpegTsMuxer::output_bound(len).unwrap());
            assert_eq!(
                &packets[2][17..32],
                b"\x06\xe1\x01\xf0\x0a\x05\x04Opus\x7f\x02\x80\x02"
            );
            let mut pes = Vec::new();
            for (i, pkt) in packets[3..].iter().enumerate() {
                assert_eq!(pkt[1] & 0x40 != 0, i == 0);
                assert_eq!(pkt[3] & 15, (i & 15) as u8);
                pes.extend_from_slice(payload(pkt));
            }
            assert_eq!(&pes[14..16], &[0x7f, 0xe0]);
            assert!(pes[16..16 + len / 255].iter().all(|&v| v == 255));
            assert_eq!(pes[16 + len / 255], (len % 255) as u8);
            assert_eq!(&pes[17 + len / 255..], data);
        }
    }

    #[test]
    fn pts_encode_decode_roundtrip() {
        assert_eq!(encode_pts(90_000, 0x21), [0x21, 0, 5, 0xbf, 0x21]);
        for pts in [0, 90_000, 1_234_567, (1 << 33) - 1, 1 << 33, u64::MAX] {
            assert_eq!(decode_pts(&encode_pts(pts, 0x21)), pts & 0x1_ffff_ffff);
        }
    }

    #[test]
    fn crc32_known_value() {
        assert_eq!(crc32(b"123456789"), 0x0376_e6e7);
    }
}
