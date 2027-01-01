//! HLS 分片控制与 M3U8 生成（阶段 4）。
//!
//! 对应 ZLMediaKit `src/Record/HlsMaker.h/.cpp`。
//! 切片触发条件：收到关键帧（IDR）且已超过目标时长。

use std::collections::VecDeque;
use std::fmt::Write;
use std::time::{Duration, SystemTime, UNIX_EPOCH};

pub mod m3u8;
mod playlist;
pub use playlist::{HlsPlaylistParser, PlaylistError};

fn utc_time(wall_clock: SystemTime) -> String {
    program_date_time(wall_clock.duration_since(UNIX_EPOCH).unwrap_or_default())
}

/// 以 3 月为年首、每 400 年为一个周期，把 Unix 纪元天数换算为公历日期。
pub fn program_date_time(elapsed: Duration) -> String {
    let seconds = elapsed.as_secs();
    let days = seconds / 86_400 + 719_468;
    let era = days / 146_097;
    let day_of_era = days % 146_097;
    let y = (day_of_era - day_of_era / 1460 + day_of_era / 36524 - day_of_era / 146096) / 365;
    let day_of_year = day_of_era - (y * 365 + y / 4 - y / 100);
    let m = (5 * day_of_year + 2) / 153;
    let day = day_of_year - (153 * m + 2) / 5 + 1;
    let month = if m < 10 { m + 3 } else { m - 9 };
    let year = era * 400 + y + u64::from(month <= 2);
    format!(
        "{year:04}-{month:02}-{day:02}T{:02}:{:02}:{:02}.{:03}Z",
        seconds / 3600 % 24,
        seconds / 60 % 60,
        seconds % 60,
        elapsed.subsec_millis()
    )
}

// HlsMaker 使用 std::setprecision(3)，即三位有效数字而非三位小数。
fn zlm_extinf(duration_ms: u64) -> String {
    let seconds = duration_ms as f64 / 1000.0;
    let mut value = match duration_ms {
        0..=999 => format!("{seconds:.3}"),
        1000..=9999 => format!("{seconds:.2}"),
        10_000..=99_999 => format!("{seconds:.1}"),
        100_000..=999_499 => return format!("{seconds:.0}"),
        // 舍入后达到 1000 秒时，defaultfloat 改用科学计数法。
        _ => {
            let scientific = format!("{seconds:.2e}");
            let (base, exp) = scientific.split_once('e').unwrap();
            let base = base.trim_end_matches('0').trim_end_matches('.');
            return format!("{base}e+{exp:0>2}");
        }
    };
    value.truncate(value.trim_end_matches('0').trim_end_matches('.').len());
    value
}

fn segment_start(previous: u64, stamp: u64) -> u64 {
    if previous == 0 {
        stamp
    } else {
        previous
    }
}

/// HlsMaker only calls this at an IDR. Keep the configured threshold in f32,
/// including fractional milliseconds, and register the second segment early if requested.
pub fn next_segment_start(
    file_index: u64,
    start: u64,
    previous: u64,
    stamp: u64,
    duration_seconds: f32,
    fast_register: bool,
) -> Option<u64> {
    if file_index > u64::from(fast_register)
        && (stamp.wrapping_sub(start) as f32) < duration_seconds * 1000.0
    {
        return None;
    }
    Some(segment_start(previous, stamp))
}

/// Single-frame segments use the HlsMaker minimum of 100 ms.
pub fn segment_duration_ms(start: u64, end: u64) -> u64 {
    match end.wrapping_sub(start) {
        0 => 100,
        elapsed => elapsed,
    }
}

/// 一个完成的 HLS 切片。
#[derive(Debug, Clone)]
pub struct HlsSegment {
    pub sequence: u64,
    pub duration_ms: u64,
    pub program_date_time: Option<String>,
    pub data: Vec<u8>,
}

/// HLS 分片控制器。
pub struct HlsSegmenter {
    seg_duration_ms: u64,
    num_segments: usize,
    zlm_compat: bool,
    sequence: u64,
    current_data: Vec<u8>,
    starts_with_key: bool,
    current_start_ms: u64,
    last_timestamp_ms: u64,
    wall_clock: SystemTime,
    program_date_time: bool,
    ended: bool,
    segments: VecDeque<HlsSegment>,
}

impl HlsSegmenter {
    pub fn new(seg_duration_ms: u64, num_segments: usize) -> Self {
        Self {
            seg_duration_ms,
            num_segments,
            zlm_compat: false,
            sequence: 0,
            current_data: Vec::new(),
            starts_with_key: false,
            current_start_ms: 0,
            last_timestamp_ms: 0,
            wall_clock: UNIX_EPOCH,
            program_date_time: false,
            ended: false,
            segments: VecDeque::new(),
        }
    }

    /// 对齐 HlsMaker 默认配置：由 IDR 触发切片，以上一包时间划分相邻切片。
    pub fn for_zlm(seg_duration_ms: u64, num_segments: usize) -> Self {
        Self {
            zlm_compat: true,
            ..Self::new(seg_duration_ms, num_segments)
        }
    }

    /// 默认关闭。切片完成时按此开关决定是否发布打开切片时的 UTC 时间。
    pub fn set_program_date_time(&mut self, enabled: bool) {
        self.program_date_time = enabled;
    }

    /// 推入 TS 数据和当前帧时间戳（毫秒）。
    /// `is_key_frame`：是否关键帧（IDR），只有关键帧到达时才切片。
    /// 返回本次完成的切片列表（通常 0 或 1 个）。
    pub fn push(
        &mut self,
        ts_data: &[u8],
        timestamp_ms: u64,
        is_key_frame: bool,
    ) -> Vec<HlsSegment> {
        if ts_data.is_empty() {
            return self.flush(self.last_timestamp_ms).into_iter().collect();
        }
        // new 允许 finish 输出纯音频；HlsMaker 只写入已由 IDR 打开的切片。
        if is_key_frame && !self.starts_with_key {
            self.current_data.clear();
        }
        if timestamp_ms < self.last_timestamp_ms {
            self.current_start_ms = timestamp_ms;
            self.last_timestamp_ms = timestamp_ms;
        }
        let boundary_ms = if self.zlm_compat {
            self.last_timestamp_ms
        } else {
            timestamp_ms
        };
        let mut result = Vec::new();
        let first_segment = self.sequence == 0 && self.current_data.is_empty();
        if is_key_frame
            && (first_segment || timestamp_ms - self.current_start_ms >= self.seg_duration_ms)
        {
            result.extend(self.flush(boundary_ms));
        } else if self.zlm_compat && self.current_data.is_empty() {
            return result;
        }
        self.ended = false;
        if self.current_data.is_empty() {
            self.starts_with_key = is_key_frame;
            // HlsMaker 上一包时间为 0 时，改用当前 IDR 作为新片起点。
            self.current_start_ms = segment_start(boundary_ms, timestamp_ms);
            self.wall_clock = SystemTime::now();
        }
        self.last_timestamp_ms = timestamp_ms;
        self.current_data.extend_from_slice(ts_data);
        result
    }

    /// 结束直播，强制输出剩余数据为最后一个切片。
    pub fn finish(&mut self) -> Option<HlsSegment> {
        self.ended = true;
        self.flush(self.last_timestamp_ms)
    }

    fn flush(&mut self, end_ms: u64) -> Option<HlsSegment> {
        if self.current_data.is_empty() {
            return None;
        }
        let seg = HlsSegment {
            sequence: self.sequence,
            duration_ms: segment_duration_ms(self.current_start_ms, end_ms),
            program_date_time: self.program_date_time.then(|| utc_time(self.wall_clock)),
            data: std::mem::take(&mut self.current_data),
        };
        self.sequence += 1;
        if self.num_segments != 0 && self.segments.len() == self.num_segments {
            self.segments.pop_front();
        }
        self.segments.push_back(seg.clone());
        Some(seg)
    }

    /// 窗口为 0 时保留完整事件列表；仅在 finish 后输出 ENDLIST。
    pub fn m3u8(&self, base_url: &str) -> String {
        let max_duration = self
            .segments
            .iter()
            .map(|s| s.duration_ms)
            .max()
            .unwrap_or(self.seg_duration_ms);
        let target_duration = max_duration.div_ceil(1000).max(1);
        let first_seq = self.segments.front().map(|s| s.sequence).unwrap_or(0);

        let version = if self.zlm_compat { 4 } else { 3 };
        let mut m3u8 = format!("#EXTM3U\n#EXT-X-VERSION:{version}\n");
        m3u8.push_str(if self.num_segments == 0 {
            "#EXT-X-PLAYLIST-TYPE:EVENT\n"
        } else {
            "#EXT-X-ALLOW-CACHE:NO\n"
        });
        writeln!(m3u8, "#EXT-X-TARGETDURATION:{target_duration}").unwrap();
        writeln!(m3u8, "#EXT-X-MEDIA-SEQUENCE:{first_seq}").unwrap();
        for seg in &self.segments {
            if let Some(time) = &seg.program_date_time {
                writeln!(m3u8, "#EXT-X-PROGRAM-DATE-TIME:{time}").unwrap();
            }
            if self.zlm_compat {
                writeln!(m3u8, "#EXTINF:{},", zlm_extinf(seg.duration_ms)).unwrap();
            } else {
                writeln!(
                    m3u8,
                    "#EXTINF:{}.{:03},",
                    seg.duration_ms / 1000,
                    seg.duration_ms % 1000
                )
                .unwrap();
            }
            if !base_url.is_empty() {
                m3u8.push_str(base_url.trim_end_matches('/'));
                m3u8.push('/');
            }
            writeln!(m3u8, "seg_{}.ts", seg.sequence).unwrap();
        }
        if self.ended {
            m3u8.push_str("#EXT-X-ENDLIST\n");
        }
        m3u8
    }

    pub fn segments(&self) -> &VecDeque<HlsSegment> {
        &self.segments
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn utc_epoch_and_leap_day() {
        assert_eq!(utc_time(UNIX_EPOCH), "1970-01-01T00:00:00.000Z");
        let leap_day = UNIX_EPOCH + std::time::Duration::from_millis(951_827_696_007);
        assert_eq!(utc_time(leap_day), "2000-02-29T12:34:56.007Z");
    }

    #[test]
    fn idr_clock_preserves_fast_registration_and_fractional_thresholds() {
        assert_eq!(next_segment_start(0, 0, 0, 42, 1.0, false), Some(42));
        assert_eq!(next_segment_start(1, 42, 70, 80, 1.0, false), None);
        assert_eq!(next_segment_start(1, 42, 70, 80, 1.0, true), Some(70));
        assert_eq!(next_segment_start(2, 70, 90, 1070, 1.0005, true), None);
        assert_eq!(next_segment_start(2, 70, 90, 1071, 1.0005, true), Some(90));
        assert_eq!(next_segment_start(2, 0, 0, 1000, 1.0, false), Some(1000));
        assert_eq!(segment_duration_ms(70, 70), 100);
        assert_eq!(segment_duration_ms(70, 71), 1);
    }

    #[test]
    fn no_segment_before_duration_elapsed() {
        let mut s = HlsSegmenter::new(2000, 5);
        // 推入 1.9 秒内的关键帧
        let segs = s.push(&[0u8; 100], 0, true);
        assert!(segs.is_empty());
        let segs2 = s.push(&[0u8; 100], 1900, true);
        assert!(segs2.is_empty());
    }

    #[test]
    fn segment_emitted_after_duration() {
        let mut s = HlsSegmenter::new(2000, 5);
        s.push(&[0u8; 100], 0, true); // 起始帧
        s.push(&[0u8; 200], 1000, false); // 非关键帧
        let segs = s.push(&[0u8; 50], 2100, true); // 关键帧，超 2s
        assert_eq!(segs.len(), 1);
        assert_eq!(segs[0].sequence, 0);
        assert_eq!(segs[0].duration_ms, 2100);
    }

    #[test]
    fn sliding_window_evicts_old_segments() {
        let mut s = HlsSegmenter::new(1000, 3); // 窗口最多 3 个
        let mut total_segs = 0usize;
        for i in 0u64..6 {
            let ts = i * 1200;
            let out = s.push(&[0u8; 20], ts, true);
            total_segs += out.len();
        }
        assert_eq!(total_segs, 5);
        assert_eq!(s.segments().len(), 3);
        assert_eq!(s.segments()[0].sequence, 2);
    }

    #[test]
    fn m3u8_format_has_required_headers() {
        let mut s = HlsSegmenter::new(2000, 5);
        s.push(&[0u8; 100], 0, true);
        s.push(&[0u8; 100], 2500, true);
        let m3u8 = s.m3u8("");
        assert!(m3u8.starts_with("#EXTM3U"), "m3u8 must start with #EXTM3U");
        assert!(m3u8.contains("#EXT-X-TARGETDURATION:"));
        assert!(m3u8.contains("#EXT-X-MEDIA-SEQUENCE:"));
        assert!(m3u8.contains("#EXTINF:"));
        assert!(m3u8.contains("seg_0.ts"));
    }

    #[test]
    fn finish_outputs_remaining_data() {
        let mut s = HlsSegmenter::new(10000, 5); // 长目标时长，不会自动切
        s.push(&[0xABu8; 500], 0, false);
        let seg = s.finish().unwrap();
        assert_eq!(seg.data.len(), 500);
        assert!(s.finish().is_none());
    }

    #[test]
    fn finish_publishes_last_segment_with_elapsed_time_once() {
        // tests/test_hls_program_date_time.cpp: makeM3u8, with nonzero media origin.
        let mut s = HlsSegmenter::new(1000, 3);
        for stamp in [5000, 6000, 7000] {
            s.push(&[1; 188], stamp, true);
            s.push(&[2; 188], stamp + 1000, false);
        }
        assert!(!s.m3u8("").contains("#EXT-X-ENDLIST"));
        let last = s.finish().unwrap();
        assert_eq!(
            (last.sequence, last.duration_ms, last.data.len()),
            (2, 1000, 376)
        );
        assert_eq!(s.segments().len(), 3);
        let text = s.m3u8("");
        assert_eq!(text.matches("#EXTINF:1.000,\n").count(), 3);
        assert!(text.ends_with("seg_2.ts\n#EXT-X-ENDLIST\n"));
        assert!(s.finish().is_none());
        assert_eq!(s.m3u8(""), text);
    }

    #[test]
    fn live_window_stays_bounded_over_10001_segments() {
        let mut hls = HlsSegmenter::new(1000, 3);
        hls.set_program_date_time(true);
        for i in 0..10_001 {
            let stamp = i * 1000;
            let closed = hls.push(&[0x47; 188 * 7], stamp, true);
            assert_eq!(closed.len(), usize::from(i != 0));
            hls.push(&[0x47; 188], stamp + 960, false);
            assert_eq!(hls.segments().len(), i.min(3) as usize);
            if i >= 3 {
                assert_eq!(hls.segments()[0].sequence, i - 3);
                assert_eq!(
                    hls.segments().iter().map(|s| s.data.len()).sum::<usize>(),
                    3 * 8 * 188
                );
                let text = hls.m3u8("live/");
                assert_eq!(text.matches("#EXTINF:").count(), 3);
                assert_eq!(text.matches("#EXT-X-PROGRAM-DATE-TIME:").count(), 3);
            }
        }
        assert_eq!(hls.finish().unwrap().duration_ms, 960);
        assert_eq!(hls.segments().len(), 3);
        let text = hls.m3u8("live/");
        assert!(text.contains("#EXT-X-MEDIA-SEQUENCE:9998\n"));
        assert!(text.ends_with("#EXTINF:0.960,\nlive/seg_10000.ts\n#EXT-X-ENDLIST\n"));
    }

    #[test]
    fn event_mode_flush_and_timestamp_reset() {
        let mut hls = HlsSegmenter::new(1000, 0);
        hls.push(&[1], 5000, true);
        hls.push(&[2], 10, false);
        hls.push(&[3], 60, false);
        let early = hls.push(&[], 6000, false);
        assert_eq!(early[0].duration_ms, 50);
        assert_eq!(early[0].data, [1, 2, 3]);
        assert!(!hls.m3u8("").contains("ENDLIST"));
        hls.push(&[4], 100, true);
        hls.push(&[5], 2301, true);
        assert_eq!(hls.finish().unwrap().duration_ms, 100);
        let text = hls.m3u8("");
        assert!(text.contains("#EXT-X-PLAYLIST-TYPE:EVENT\n"));
        assert!(text.contains("#EXT-X-TARGETDURATION:3\n"));
        assert_eq!(text.matches("#EXTINF:").count(), 3);
    }

    #[test]
    fn first_idr_drops_video_preroll() {
        let mut hls = HlsSegmenter::new(1000, 3);
        hls.push(&[1], 0, false);
        assert!(hls.push(&[2], 2000, true).is_empty());
        assert_eq!(hls.push(&[3], 3000, true)[0].data, [2]);
    }
}
