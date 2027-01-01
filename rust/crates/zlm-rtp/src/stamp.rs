//! 时间戳处理模块，对应 ZLMediaKit 的 `src/Common/Stamp.cpp`。
//!
//! 实现三个核心结构：
//! - [`DeltaStamp`]：计算时间戳增量，防回退与防大跳。
//! - [`Stamp`]：在 DeltaStamp 基础上计算相对时间戳，输出 dts/pts。
//! - [`DtsGenerator`]：从 PTS 序列推断 DTS（B 帧视频场景）。

use alloc::collections::BTreeSet;

/// pts 与 dts 差值的最大允许绝对值（ms）。超过则强制差为 0。
const MAX_CTS: i64 = 500;
/// B 帧窗口上限（x264/x265 最多 16 个连续 B 帧）。
const MAX_B_FRAMES: usize = 16;

// ---------------------------------------------------------------------------
// DeltaStamp
// ---------------------------------------------------------------------------

/// 计算时间戳增量，解决回环、回退、大幅跳跃问题。
///
/// 对应 C++ 中的 `DeltaStamp` 类。
#[derive(Debug, Clone)]
pub struct DeltaStamp {
    /// 单次增量上限（ms），默认 300。
    max_delta: i64,
    /// 上次合法增量，用于回退/跳跃时的兜底值。
    last_delta: i64,
    /// 上次输入时间戳。
    last_stamp: i64,
    /// 累计相对时间戳。
    relative_stamp: i64,
}

impl Default for DeltaStamp {
    fn default() -> Self {
        Self {
            max_delta: 300,
            last_delta: 1,
            last_stamp: 0,
            relative_stamp: 0,
        }
    }
}

impl DeltaStamp {
    pub fn new() -> Self {
        Self::default()
    }

    /// 设置单次增量上限（ms）。
    pub fn set_max_delta(&mut self, max_delta: i64) {
        self.max_delta = max_delta;
    }

    /// 重置为初始状态。
    pub fn reset(&mut self) {
        self.last_stamp = 0;
        self.relative_stamp = 0;
        self.last_delta = 1;
    }

    /// 计算相对于上帧的时间戳增量。
    ///
    /// - 第一帧：增量为 0，记录基准。
    /// - 正向增量在 `[0, max_delta]`：直接返回并更新 `last_delta`。
    /// - 超过 `max_delta`（大幅跳跃）：返回 `last_delta`。
    /// - 负增量（回退）：
    ///   - `enable_rollback = true` 且回退量 ≤ `max_delta`：允许回退。
    ///   - 否则：返回 `last_delta`。
    pub fn delta_stamp(&mut self, stamp: i64, enable_rollback: bool) -> i64 {
        self.delta_with_sync(stamp, enable_rollback).0
    }

    // Stamp 在跳变时需要重新同步轨道；单独使用 DeltaStamp 时忽略这一信号。
    fn delta_with_sync(&mut self, stamp: i64, enable_rollback: bool) -> (i64, bool) {
        let previous = core::mem::replace(&mut self.last_stamp, stamp);
        Self::next_delta(
            previous,
            stamp,
            &mut self.last_delta,
            self.max_delta,
            enable_rollback,
        )
    }

    /// 纯增量计算；外部持有时间轴时，由调用方更新基准并分发同步请求。
    pub fn next_delta(
        previous: i64,
        stamp: i64,
        last_delta: &mut i64,
        max_delta: i64,
        enable_rollback: bool,
    ) -> (i64, bool) {
        if previous == 0 {
            return (0, false);
        }
        let delta = stamp.saturating_sub(previous);
        if (!enable_rollback && delta < 0) || delta.saturating_abs() > max_delta {
            return (*last_delta, true);
        }
        if delta >= 0 {
            *last_delta = delta;
        }
        (delta, false)
    }

    /// 累加增量并返回当前相对时间戳。
    pub fn relative_stamp_with(&mut self, stamp: i64, enable_rollback: bool) -> i64 {
        let d = self.delta_stamp(stamp, enable_rollback);
        self.relative_stamp = self.relative_stamp.saturating_add(d);
        self.relative_stamp
    }

    /// 返回当前累计相对时间戳（不更新）。
    pub fn relative_stamp(&self) -> i64 {
        self.relative_stamp
    }
}

// ---------------------------------------------------------------------------
// Stamp
// ---------------------------------------------------------------------------

/// 各轨道由调用者持有，仅在修正当前帧时借用，避免跨轨道保存指针。
pub enum StampMode<'a> {
    Relative,
    /// 由调用者提供 SmoothTicker 的毫秒读数；同一 DTS 的多个切片只取首个读数。
    Elapsed(i64),
    Follow(&'a Stamp),
    /// 首次同步前调用 [Stamp::request_sync]，此后任一轨道跳变都会请求重同步。
    SyncTo(&'a mut Stamp),
}

/// 在 [DeltaStamp] 基础上输出平滑的 dts/pts，防 dts 回退。
#[derive(Debug, Clone, Default)]
pub struct Stamp {
    inner: DeltaStamp,
    playback: bool,
    enable_rollback: bool,
    last_dts_in: i64,
    last_dts_out: i64,
    last_pts_out: i64,
    need_sync: u32,
    follow_dts: i64,
}

impl Stamp {
    pub fn new() -> Self {
        Self::default()
    }

    pub fn set_playback(&mut self, playback: bool) {
        self.playback = playback;
    }

    pub fn enable_rollback(&mut self, flag: bool) {
        self.enable_rollback = flag;
    }

    pub fn set_max_delta(&mut self, max_delta: i64) {
        self.inner.set_max_delta(max_delta);
    }

    pub fn set_relative_stamp(&mut self, v: i64) {
        self.inner.relative_stamp = v;
    }

    pub fn get_relative_stamp(&self) -> i64 {
        self.inner.relative_stamp
    }

    pub fn request_sync(&mut self, count: u32) {
        self.need_sync = self.need_sync.saturating_add(count);
    }

    pub fn reset(&mut self) {
        self.inner.reset();
        self.last_dts_in = 0;
        self.last_dts_out = 0;
        self.last_pts_out = 0;
        self.need_sync = 0;
        self.follow_dts = 0;
    }

    /// modify_stamp 为真时沿用输入 dts 作为外部计时值；独立计时请使用 [StampMode::Elapsed]。
    pub fn revise(&mut self, dts: i64, pts: i64, modify_stamp: bool) -> (i64, i64) {
        let mode = if modify_stamp {
            StampMode::Elapsed(dts)
        } else {
            StampMode::Relative
        };
        self.revise_with(dts, pts, mode)
    }

    /// 计算当前帧的相对 DTS/PTS；跨轨道同步在本帧输出确定后才影响时间轴。
    pub fn revise_frame(dts: i64, pts: i64, relative: i64, delta: i64) -> (i64, i64) {
        let dts_out = relative.saturating_add(delta);
        let pts_out = if pts == 0 || pts.abs_diff(dts) > MAX_CTS as u64 {
            dts_out
        } else {
            dts_out.saturating_add(pts - dts)
        };
        (dts_out, pts_out)
    }

    pub fn revise_with(&mut self, dts: i64, pts: i64, mode: StampMode<'_>) -> (i64, i64) {
        if self.playback {
            self.inner.relative_stamp = dts;
            self.last_dts_in = dts;
            return (dts, if pts == 0 { dts } else { pts });
        }

        let mut delta = 0;
        if self.last_dts_in != dts {
            if let StampMode::Elapsed(ms) = mode {
                self.inner.relative_stamp = ms;
            } else {
                let jump;
                (delta, jump) = self.inner.delta_with_sync(dts, self.enable_rollback);
                if jump {
                    self.request_sync(1);
                    if let StampMode::Follow(other) = mode {
                        // 自身跳变后等待对方下一帧，避免立即跟随对方的旧时间轴。
                        self.follow_dts = other.last_dts_in;
                    }
                }
            }
            self.last_dts_in = dts;
        }

        let (dts_out, pts_out) = Self::revise_frame(dts, pts, self.inner.relative_stamp, delta);
        self.inner.relative_stamp = dts_out;

        // revise_l2 先确定当前帧输出，轨道同步只改变后续时间轴。
        match mode {
            StampMode::Follow(other) if other.last_dts_in != self.follow_dts => {
                self.follow_dts = other.last_dts_in;
                if dts.abs_diff(self.follow_dts) < 2000 {
                    self.inner.relative_stamp = other
                        .inner
                        .relative_stamp
                        .saturating_add(dts - self.follow_dts);
                }
            }
            StampMode::SyncTo(master) => self.sync_to(master),
            _ => {}
        }
        if dts_out < self.last_dts_out {
            return (self.last_dts_out, self.last_pts_out);
        }
        self.last_dts_out = dts_out;
        self.last_pts_out = pts_out;
        (dts_out, pts_out)
    }

    fn sync_to(&mut self, master: &mut Stamp) {
        if master.last_dts_in == 0 || (self.need_sync == 0 && master.need_sync == 0) {
            return;
        }
        if self.last_dts_in.abs_diff(master.last_dts_in) < 5000 || self.need_sync > 3 {
            let relative = self.inner.relative_stamp;
            let target = master.inner.relative_stamp;
            // 在 300 ms 内保留原始差值，C++ 此时提前返回，不消耗同步请求。
            if relative.abs_diff(target) <= 300 {
                return;
            }
            if target > relative || self.enable_rollback {
                self.inner.relative_stamp = target;
            } else {
                master.inner.relative_stamp = relative;
            }
        }
        self.need_sync = self.need_sync.saturating_sub(1);
        master.need_sync = master.need_sync.saturating_sub(1);
    }
}

// ---------------------------------------------------------------------------
// DtsGenerator
// ---------------------------------------------------------------------------

/// 从 PTS 推断 DTS，用于含 B 帧的视频流。
///
/// 核心思路：将 PTS 放入有序集合，集合满后取最小值作为当前帧 DTS 基准，
/// 加上不超过 P 帧间隔一半的偏移。窗口重建期间 DTS 可能回退。
///
/// 对应 C++ 中的 `DtsGenerator` 类。
#[derive(Debug, Clone, Default)]
pub struct DtsGenerator {
    /// P 帧间隔 / 2，作为 DTS 偏移。
    dts_pts_offset: u64,
    /// 上次输出 DTS。
    last_dts: u64,
    /// 上次输入 PTS。
    last_pts: u64,
    /// 上次非 B 帧的 PTS（即最大 PTS）。
    last_max_pts: u64,
    /// 上上次非 B 帧的 PTS。
    prev_max_pts: u64,
    /// 自上次非 B 帧以来的帧计数（含当前帧）。
    frames_since_last_max_pts: usize,
    /// 已确定的排序窗口（0=未知，1=无 B 帧，N=含一个 P 帧的组长度）。
    sorter_max_size: usize,
    /// 统计窗口大小用的临时计数。
    count_sorter_max_size: usize,
    pts_sorter: BTreeSet<u64>,
}

impl DtsGenerator {
    pub fn new() -> Self {
        Self::default()
    }

    /// 推断 DTS。
    ///
    /// - 相同 PTS：返回上次 DTS（同一画面多 slice）。
    /// - 窗口已满且有 B 帧：从排序最小值推算。
    /// - 窗口未满：回退到 `dts = pts`。
    ///
    /// 布尔值表示已推算出 DTS 或复用了非零的切片时间戳，否则回退到 PTS。
    pub fn get_dts(&mut self, pts: u64) -> (u64, bool) {
        let (dts, ok) = if pts == self.last_pts {
            if self.last_dts != 0 {
                (self.last_dts, true)
            } else {
                (pts, false)
            }
        } else {
            match self.get_dts_inner(pts) {
                Some(d) => (d, true),
                None => (pts, false),
            }
        };

        self.last_pts = pts;
        self.last_dts = dts;
        (dts, ok)
    }

    /// 不推进窗口，按当前状态预测 DTS；窗口刚锁定的那一帧可能与 get_dts 不同。
    pub fn peek_dts(&self, pts: u64) -> u64 {
        if pts == self.last_pts && self.last_dts != 0 {
            return self.last_dts;
        }
        if self.sorter_max_size > 1 && self.pts_sorter.len() >= self.sorter_max_size {
            return self
                .pts_sorter
                .first()
                .unwrap()
                .wrapping_add(self.dts_pts_offset)
                .min(pts);
        }
        pts
    }

    fn get_dts_inner(&mut self, pts: u64) -> Option<u64> {
        if self.sorter_max_size == 1 && pts > self.last_max_pts {
            self.prev_max_pts = self.last_max_pts;
            self.last_max_pts = pts;
            return Some(pts);
        }

        self.check_sorter(pts);
        self.pts_sorter.insert(pts);

        if self.sorter_max_size > 1 && self.pts_sorter.len() > self.sorter_max_size {
            let min_pts = self.pts_sorter.pop_first()?;
            let mut dts = min_pts.wrapping_add(self.dts_pts_offset);
            if dts > pts {
                self.dts_pts_offset = pts - min_pts;
                dts = pts;
            }
            return Some(dts);
        }

        None
    }

    fn check_sorter(&mut self, pts: u64) {
        // 检测 pts 是否小于已知基准（意味着 B 帧更多或时间戳回退）
        let baseline = match self.sorter_max_size {
            0 => 0,
            1 => self.last_max_pts,
            _ => *self.pts_sorter.first().unwrap(),
        };

        if pts < baseline {
            self.pts_sorter.clear();
            self.sorter_max_size = 0;
            self.count_sorter_max_size = 0;
        }

        if self.sorter_max_size == 0
            && (pts < self.prev_max_pts
                || (pts <= self.last_max_pts && self.frames_since_last_max_pts > MAX_B_FRAMES))
        {
            self.pts_sorter.clear();
            self.last_max_pts = 0;
            self.prev_max_pts = 0;
            self.frames_since_last_max_pts = 0;
            self.count_sorter_max_size = 0;
        }

        if pts > self.last_max_pts {
            // 非 B 帧（P 帧或关键帧）
            if self.sorter_max_size == 0 && self.frames_since_last_max_pts != 0 {
                // 窗口未知且上一 P 帧后存在其他帧；统计满两次后锁定窗口大小
                let seen_before = self.count_sorter_max_size;
                self.count_sorter_max_size += 1;
                if seen_before > 0 {
                    self.sorter_max_size = self.frames_since_last_max_pts;
                    // P 帧间隔的一半作为 dts 偏移，防止 dts 大于 pts
                    self.dts_pts_offset = (pts - self.last_max_pts) / 2;
                    // 只保留排序需要的 pts，否则 dts 会落后太多
                    while self.pts_sorter.len() > self.sorter_max_size + 1 {
                        self.pts_sorter.pop_first();
                    }
                }
            }
            self.frames_since_last_max_pts = 0;
            self.prev_max_pts = self.last_max_pts;
            self.last_max_pts = pts;
        }

        self.frames_since_last_max_pts += 1;
    }
}

// ---------------------------------------------------------------------------
// Tests
// ---------------------------------------------------------------------------

#[cfg(test)]
mod tests {
    use super::*;
    use alloc::vec::Vec;

    #[test]
    fn configured_delta_is_the_only_jump_limit() {
        let mut delta = DeltaStamp::new();
        delta.set_max_delta(4000);
        assert_eq!(delta.relative_stamp_with(50, false), 0);
        assert_eq!(delta.relative_stamp_with(4050, false), 4000);
        assert_eq!(delta.relative_stamp_with(50, true), 0);
        assert_eq!(delta.relative_stamp_with(4051, false), 4000);
        delta.reset();
        assert_eq!(delta.delta_stamp(50, false), 0);
        assert_eq!(delta.delta_stamp(4051, false), 1);
        assert_eq!(delta.delta_stamp(8051, false), 4000);
    }

    // 1. DeltaStamp 防回退：时间戳回跳到 0 → 增量为 last_delta
    #[test]
    fn delta_stamp_rollback_to_zero() {
        let mut ds = DeltaStamp::new();
        // 建立基准
        assert_eq!(ds.delta_stamp(1000, false), 0); // 第一帧，增量 0
        assert_eq!(ds.delta_stamp(1033, false), 33); // 正常增量 33，记录 last_delta
                                                     // 回跳到 0：超出 max_delta(300)，不允许回退
        let d = ds.delta_stamp(0, false);
        assert_eq!(d, 33, "回跳到 0 时应返回 last_delta=33");
    }

    // 2. DeltaStamp 防大跳：时间戳跳 5000ms → 增量为 last_delta
    #[test]
    fn delta_stamp_large_jump() {
        let mut ds = DeltaStamp::new();
        ds.delta_stamp(0, false); // 第一帧
        ds.delta_stamp(1000, false); // delta=1000 > max_delta(300)，返回 last_delta(1)
                                     // 再设置一个合法增量
        ds.delta_stamp(1033, false); // delta=33
                                     // 大幅跳跃 5000ms
        let d = ds.delta_stamp(1033 + 5000, false);
        assert_eq!(d, 33, "大幅跳跃应返回 last_delta=33");
    }

    // 3. Stamp::revise pts/dts 正常递增，以及通过 enable_rollback 触发防回退钳制
    //
    // C++ DeltaStamp 语义：第一帧增量为 0，作为基准；后续帧按 delta 累加。
    // 防回退：非回放模式下 dts_out < last_dts_out 时，输出钳制为上次值。
    #[test]
    fn stamp_revise_normal_increment() {
        let mut s = Stamp::new();
        s.enable_rollback(true); // 允许小幅回退，以便测试钳制

        // 第一帧：增量 0，relative_stamp = 0
        let (d0, p0) = s.revise(1000, 1000, false);
        assert_eq!(d0, 0, "第一帧相对时间戳应为 0");
        assert_eq!(p0, 0);

        // 第二帧：delta = 33
        let (d1, p1) = s.revise(1033, 1033, false);
        assert_eq!(d1, 33);
        assert_eq!(p1, 33);

        // 第三帧：pts 与 dts 有 4ms 差值
        let (d2, p2) = s.revise(1066, 1070, false);
        assert_eq!(d2, 66);
        assert_eq!(p2, 70, "pts_out = dts_out + 4");

        // dts 小幅回退（-16ms，在 max_delta 内，enable_rollback=true 允许）
        // relative_stamp 变为 66 + (-16) = 50 < last_dts_out(66)，触发钳制
        let (d3, _) = s.revise(1050, 1050, false);
        assert_eq!(d3, 66, "防回退：dts_out 应钳制为上次 66");
    }

    // 4. DtsGenerator 无 B 帧情形 dts == pts
    #[test]
    fn dts_generator_no_b_frames() {
        let mut gen = DtsGenerator::new();
        // 单调递增的 pts，经过足够帧数后确定无 B 帧
        let ptss = [0u64, 33, 66, 99, 132, 165];
        for &pts in &ptss {
            let (dts, _) = gen.get_dts(pts);
            // 未确定窗口前 dts==pts 是允许的；确定无 B 帧后也是 dts==pts
            assert!(dts <= pts, "dts({dts}) 不应超过 pts({pts})");
        }
        // 确定无 B 帧后（sorter_max_size==1），dts 必须等于 pts
        // 给几帧让算法收敛
        for i in 6..12u64 {
            let pts = i * 33;
            let (dts, ok) = gen.get_dts(pts);
            if ok && gen.sorter_max_size == 1 {
                assert_eq!(dts, pts, "无 B 帧时 dts 应等于 pts");
            }
        }
    }

    // 5. DtsGenerator 有 B 帧正确推断 dts 递增
    //
    // 到达顺序：P,B,B 循环（每组首先到达最大 PTS 的 P 帧，然后是两个较小的 B 帧）。
    // 任务描述中的"100,50,0,100,50,0..."模式在 BTreeSet 中因重复值去重会引起
    // 窗口统计混乱；改用等价的全唯一 PTS 值流（P 帧为300/600/900/...，
    // B 帧 PTS 均位于前后两个 P 帧之间），保证数值唯一。
    //
    // 经算法收敛后（索引 6 起），DTS 应严格单调递增且不超过 PTS。
    #[test]
    fn dts_generator_with_b_frames() {
        let mut gen = DtsGenerator::new();
        // 到达顺序：P(300), B(100), B(200), P(600), B(400), B(500),
        //          P(900), B(700), B(800), P(1200), B(1000), B(1100), ...
        let pts_stream: Vec<u64> = vec![
            300, 100, 200, 600, 400, 500, 900, 700, 800, 1200, 1000, 1100, 1500, 1300, 1400,
        ];

        let mut outputs = Vec::with_capacity(pts_stream.len());
        for &pts in &pts_stream {
            let (dts, _) = gen.get_dts(pts);
            assert!(dts <= pts, "dts({dts}) 不应超过 pts({pts})");
            outputs.push(dts);
        }

        assert_eq!(
            outputs,
            [300, 100, 200, 600, 400, 500, 450, 550, 650, 750, 850, 950, 1050, 1150, 1250]
        );
        // 窗口应收敛为 3（1 个 P 帧计数 + 2 个 B 帧 = 3）
        assert_eq!(gen.sorter_max_size, 3, "B 帧窗口应收敛为 3");

        // 前 6 帧为算法学习期（sorter_max_size 未知，回退到 dts=pts）；
        // 从索引 6 起 sorter_max_size 已锁定，DTS 应严格非递减
        for window in outputs[6..].windows(2) {
            assert!(
                window[1] >= window[0],
                "收敛后 dts 应非递减：{:?}",
                &outputs[6..]
            );
        }

        // 收敛段末尾 DTS 应持续递增（非全部相等）
        let converged = &outputs[6..];
        assert!(
            converged.last().copied().unwrap() > converged[0],
            "收敛段 dts 应递增：{converged:?}"
        );
    }

    #[test]
    fn dts_peek_is_non_consuming_and_offset_shrinks_on_short_cts() {
        let mut gen = DtsGenerator::new();
        assert_eq!(gen.get_dts(0), (0, false));
        for pts in [300, 100, 200, 600, 400, 500] {
            assert_eq!(gen.get_dts(pts), (pts, false));
            assert_eq!(gen.get_dts(pts), (pts, true));
        }
        assert_eq!(gen.peek_dts(900), 900);
        assert_eq!(gen.get_dts(900), (450, true));
        assert_eq!(gen.peek_dts(900), 450);
        assert_eq!(gen.peek_dts(700), 550);
        assert_eq!(gen.peek_dts(401), 401);
        assert_eq!(gen.get_dts(401), (401, true));
        assert_eq!(gen.peek_dts(550), 402);
        assert_eq!(gen.get_dts(550), (402, true));
    }

    // tests/test_dts_generator.cpp: 40 ms 等间隔，先解码 P 帧，再按显示顺序或金字塔顺序解码 B 帧。
    fn add_group(pts: &mut Vec<u64>, start: &mut u64, b: usize, pyramid: bool) {
        let middle = if pyramid { b.div_ceil(2) } else { 0 };
        let end = *start + (b + 1) as u64 * 40;
        pts.push(end);
        if middle != 0 {
            pts.push(*start + middle as u64 * 40);
        }
        for i in 1..=b {
            if i != middle {
                pts.push(*start + i as u64 * 40);
            }
        }
        *start = end;
    }

    fn check_dts(
        pts: &[u64],
        max_b: usize,
        begin: usize,
        settled: usize,
        expected: impl Fn(usize) -> u64,
    ) {
        let mut gen = DtsGenerator::new();
        let mut last_dts = 0;
        for (i, &pts) in pts.iter().enumerate().skip(begin) {
            let peek = gen.peek_dts(pts);
            let dts = gen.get_dts(pts).0;
            assert_eq!(dts, expected(i), "start={begin} frame={i} max_b={max_b}");
            assert!(dts <= pts);
            assert_eq!(gen.get_dts(pts).0, dts);
            assert_eq!(gen.peek_dts(pts), dts);
            if i > settled {
                assert_eq!(peek, dts);
                assert!(dts > last_dts);
                assert!(dts + (2 * max_b + 2) as u64 * 40 >= pts);
            }
            last_dts = dts;
        }
    }

    fn timeline(i: usize) -> u64 {
        100_040 + i as u64 * 40
    }

    #[test]
    fn stamp_elapsed_cts_and_playback() {
        let mut stamp = Stamp::new();
        assert_eq!(
            stamp.revise_with(1000, 1500, StampMode::Elapsed(12)),
            (12, 512)
        );
        assert_eq!(
            stamp.revise_with(1000, 499, StampMode::Elapsed(21)),
            (12, 12)
        );
        assert_eq!(
            stamp.revise_with(1040, 540, StampMode::Elapsed(53)),
            (53, -447)
        );
        assert_eq!(
            stamp.revise_with(1080, 0, StampMode::Elapsed(52)),
            (53, -447)
        );
        stamp.set_playback(true);
        assert_eq!(stamp.revise(30, 4000, false), (30, 4000));
        assert_eq!(stamp.revise(20, 0, false), (20, 20));
        assert_eq!(stamp.get_relative_stamp(), 20);
        stamp.set_playback(false);
        stamp.reset();
        stamp.set_max_delta(400);
        assert_eq!(stamp.revise(i64::MAX - 400, i64::MIN, false), (0, 0));
        assert_eq!(stamp.revise(i64::MAX, 0, false), (400, 400));
        assert_eq!(stamp.revise(i64::MIN, 0, false), (800, 800));
    }

    #[test]
    fn stamp_follow_waits_for_next_master_frame_after_jump() {
        let mut master = Stamp::new();
        let mut track = Stamp::new();
        master.set_relative_stamp(500);
        master.revise(1000, 0, false);
        assert_eq!(
            track.revise_with(1010, 0, StampMode::Follow(&master)),
            (0, 0)
        );
        assert_eq!(track.get_relative_stamp(), 510);
        assert_eq!(
            track.revise_with(1020, 0, StampMode::Follow(&master)),
            (520, 520)
        );
        master.revise(2000, 0, false);
        assert_eq!(
            track.revise_with(2000, 0, StampMode::Follow(&master)),
            (530, 530)
        );
        assert_eq!(track.get_relative_stamp(), 530);
        master.revise(2040, 0, false);
        assert_eq!(
            track.revise_with(2040, 0, StampMode::Follow(&master)),
            (570, 570)
        );
        assert_eq!(track.get_relative_stamp(), 541);
        assert_eq!(
            track.revise_with(2050, 0, StampMode::Follow(&master)),
            (570, 570)
        );
    }

    #[test]
    fn stamp_sync_adjusts_after_output_and_preserves_pending_request_within_300ms() {
        let mut master = Stamp::new();
        let mut track = Stamp::new();
        master.revise(1000, 0, false);
        track.request_sync(1);
        master.set_relative_stamp(300);
        track.revise_with(1000, 0, StampMode::SyncTo(&mut master));
        assert_eq!(track.get_relative_stamp(), 0);
        master.set_relative_stamp(341);
        assert_eq!(
            track.revise_with(1040, 0, StampMode::SyncTo(&mut master)),
            (40, 40)
        );
        assert_eq!(track.get_relative_stamp(), 341);
        track.set_relative_stamp(800);
        track.revise_with(1080, 0, StampMode::SyncTo(&mut master));
        assert_eq!(master.get_relative_stamp(), 341);
        // 输入跳变触发同步，禁止回退时推进另一轨。
        track.revise_with(2000, 0, StampMode::SyncTo(&mut master));
        assert_eq!(master.get_relative_stamp(), 880);
        track.enable_rollback(true);
        track.set_relative_stamp(1400);
        track.request_sync(4);
        track.revise_with(10_000, 0, StampMode::SyncTo(&mut master));
        assert_eq!(track.get_relative_stamp(), 880);
    }

    #[test]
    fn cpp_change_and_glitch() {
        // 从无 B 帧切换后，前两组原样输出；窗口锁定时多保留一帧。
        for (b, lead, lag) in [
            (1, 10, 80),
            (2, 10, 100),
            (3, 10, 120),
            (4, 10, 140),
            (5, 10, 160),
            (7, 10, 200),
            (16, 10, 380),
            (3, 100, 120),
        ] {
            for pyramid in [false, true] {
                let mut pts = Vec::new();
                let mut start = 100_000;
                for _ in 0..lead {
                    add_group(&mut pts, &mut start, 0, false);
                }
                if lead == 100 {
                    pts[50] += 3_600_000;
                }
                for _ in 0..100 {
                    add_group(&mut pts, &mut start, b, pyramid);
                }
                let settled = if lead == 100 { 120 } else { lead + 3 * (b + 1) };
                let lock = lead + 2 * (b + 1);
                check_dts(&pts, b, 0, settled, |i| {
                    if i < lock {
                        pts[i]
                    } else {
                        timeline(i) - lag - 40 * u64::from(i == lock)
                    }
                });
            }
        }
    }

    #[test]
    fn cpp_changing_b_frames_from_every_start() {
        // C++ 参考序列每 45 帧重复。按起始位置记录（原样输出帧数，首个偏移，稳定偏移），
        // 偏移相对未重排的 40 ms 时间轴；金字塔的 40 ms 偏移在两帧后增至 80 ms。
        let reference = [
            (8, 220, 180),
            (3, 40, 40),
            (6, 180, 180),
            (5, 220, 180),
            (14, 240, 200),
            (13, 240, 200),
            (12, 240, 200),
            (11, 240, 200),
            (4, 40, 40),
            (9, 200, 200),
            (12, 200, 160),
            (7, 240, 200),
            (10, 160, 160),
            (11, 140, 100),
            (10, 140, 100),
            (9, 140, 100),
            (8, 140, 100),
            (5, 200, 160),
            (6, 100, 100),
            (18, 380, 340),
            (17, 380, 340),
            (3, 140, 100),
            (15, 380, 340),
            (14, 380, 340),
            (5, 40, 40),
            (12, 340, 340),
            (27, 220, 180),
            (26, 220, 180),
            (9, 380, 340),
            (24, 220, 180),
            (23, 220, 180),
            (22, 220, 180),
            (21, 220, 180),
            (20, 220, 180),
            (19, 220, 180),
            (18, 220, 180),
            (17, 220, 180),
            (16, 220, 180),
            (15, 220, 180),
            (6, 220, 220),
            (13, 220, 180),
            (12, 220, 180),
            (11, 220, 180),
            (10, 220, 180),
            (9, 220, 180),
        ];
        for pyramid in [false, true] {
            let mut pts = Vec::new();
            let mut start = 100_000;
            for _ in 0..20 {
                for b in [0, 0, 1, 3, 0, 2, 5, 3, 1, 0, 3, 7, 0, 0, 0, 4] {
                    add_group(&mut pts, &mut start, b, pyramid);
                }
            }
            for begin in 0..100 {
                let (warmup, first, lag) = reference[begin % reference.len()];
                let lock = begin + warmup;
                check_dts(&pts, 7, begin, begin + 200, |i| {
                    if i < lock {
                        return pts[i];
                    }
                    if i == lock {
                        return timeline(i) - first;
                    }
                    if pyramid && lag == 40 && i >= lock + 2 {
                        return timeline(i) - 80;
                    }
                    timeline(i) - lag
                });
            }
        }
    }

    #[test]
    fn cpp_rollback() {
        for (b, lag) in [(0, 0), (1, 80), (2, 100), (3, 120), (4, 140), (5, 160)] {
            for rollback in [300, 1000, 10_000, 90_000] {
                let mut pts = Vec::new();
                let mut start = 100_000;
                for _ in 0..50 {
                    add_group(&mut pts, &mut start, b, false);
                }
                let restart = pts.len();
                start -= rollback;
                for _ in 0..200 {
                    add_group(&mut pts, &mut start, b, false);
                }
                // 小幅回退与旧窗口重叠，重新锁定需三组；5 个 B 帧时首包仍由旧窗口输出。
                let overlap = rollback == 300 && b >= 3;
                let lock = restart + if overlap { 3 } else { 2 } * (b + 1);
                check_dts(&pts, b, 0, restart + 40, |i| {
                    if i < 2 * (b + 1) {
                        return pts[i];
                    }
                    if i < restart || (i == restart && overlap && b == 5) {
                        return timeline(i) - lag;
                    }
                    if i < lock {
                        return pts[i];
                    }
                    timeline(i) - rollback - lag - 40 * u64::from(i == lock && overlap)
                });
            }
        }
    }

    #[test]
    fn cpp_no_b_frames_with_jumps() {
        let jumps = [-60, 5000, -20, -5000, -100, 3_600_000, -3_600_000, -1, -300];
        for interval in 3..=50 {
            let mut pts = Vec::new();
            let mut current = 100_000_000_i64;
            for i in 0..1000 {
                current += 40;
                if i % interval == 0 {
                    current += jumps[i / interval % jumps.len()];
                }
                pts.push(current as u64);
            }
            check_dts(&pts, 0, 0, pts.len(), |i| pts[i]);
        }
    }
}
