//! 对应 ZLMediaKit `src/Rtsp/RtpReceiver.h` 中的 `PacketSortor<T, uint16_t>`。

use alloc::collections::BTreeMap;
use alloc::vec::Vec;

/// 对下一个期望序号的判定。不持有包，供 Rust 和外部排序缓存共用。
pub struct SequenceWindow {
    pub ready: bool,
    pub rollback: bool,
    pub may_loop: bool,
    pub too_far: bool,
}

impl SequenceWindow {
    pub fn new(next: u16, seq: u16, max_distance: usize) -> Self {
        let may_loop =
            usize::from(u16::MAX - next) < max_distance || usize::from(seq) < max_distance;
        let delta = next.abs_diff(seq);
        // C++ distance 在回绕侧用 SEQ_MAX - delta，而不是 65536 - delta。
        let distance = usize::from(delta.min(u16::MAX - delta));
        Self {
            ready: seq == next,
            rollback: seq < next && !may_loop,
            may_loop,
            too_far: distance > max_distance,
        }
    }
}

/// RTP 乱序缓冲。连续包立即输出，遇到缺口则等待补包或触发上限。
pub struct PacketSorter<T> {
    cache: BTreeMap<u16, T>,
    /// 非回绕区间的回退包，可能来自重置了序列号的发送端。
    rollback: BTreeMap<u16, T>,
    started: bool,
    next_seq: u16,
    max_buffer_size: usize,
    max_buffer_ms: u64,
    max_distance: usize,
    now_ms: u64,
    last_output_ms: u64,
}

impl<T> Default for PacketSorter<T> {
    fn default() -> Self {
        Self::new(1024)
    }
}

impl<T> PacketSorter<T> {
    pub fn new(max_out_of_order: usize) -> Self {
        Self {
            cache: BTreeMap::new(),
            rollback: BTreeMap::new(),
            started: false,
            next_seq: 0,
            max_buffer_size: max_out_of_order,
            max_buffer_ms: 1000,
            max_distance: 256,
            now_ms: 0,
            last_output_ms: 0,
        }
    }

    /// 与 C++ setParams 参数顺序一致；仅在严格超过上限时强制输出。
    pub fn set_params(&mut self, max_buffer_size: usize, max_buffer_ms: u64, max_distance: usize) {
        self.max_buffer_size = max_buffer_size;
        self.max_buffer_ms = max_buffer_ms;
        self.max_distance = max_distance;
    }

    pub fn clear(&mut self) {
        self.cache.clear();
        self.rollback.clear();
        self.started = false;
    }

    /// 不计入可能来自旧序列的回退包。
    pub fn jitter_size(&self) -> usize {
        self.cache.len()
    }

    /// 不推进时钟，按数量和序号距离限流。需要超时处理时使用 [Self::push_at]。
    pub fn push(&mut self, seq: u16, packet: T) -> Vec<(u16, T)> {
        self.push_at(seq, packet, self.now_ms)
    }

    /// now_ms 为调用方提供的单调毫秒时间，从上一次输出算起检测超时。
    pub fn push_at(&mut self, seq: u16, packet: T, now_ms: u64) -> Vec<(u16, T)> {
        self.now_ms = now_ms;
        let window = SequenceWindow::new(self.next_seq, seq, self.max_distance);
        let mut out = Vec::new();
        if !self.started || window.ready {
            self.started = true;
            self.output(seq, packet, &mut out);
            self.drain_consecutive(&mut out);
            self.rollback.clear();
            return out;
        }

        let expired = now_ms.saturating_sub(self.last_output_ms) > self.max_buffer_ms;
        if window.rollback {
            self.rollback.entry(seq).or_insert(packet);
            if self.rollback.len() > self.max_distance || expired {
                self.force_flush(&mut out);
                self.cache = core::mem::take(&mut self.rollback);
                // 源端重置序号后只输出首包，其余包留在新的排序队列。
                let (seq, packet) = self.cache.pop_first().unwrap();
                self.output(seq, packet, &mut out);
            }
            return out;
        }

        self.cache.entry(seq).or_insert(packet);
        if self.cache.len() > self.max_buffer_size || window.too_far || expired {
            self.force_flush(&mut out);
        }
        out
    }

    /// 跳过首个缺口，输出一个连续区间并丢弃剩余缓存，保持下个期望序号。
    pub fn flush(&mut self) -> Vec<(u16, T)> {
        let mut out = Vec::new();
        self.force_flush(&mut out);
        self.cache.clear();
        out
    }

    fn output(&mut self, seq: u16, packet: T, out: &mut Vec<(u16, T)>) {
        self.next_seq = seq.wrapping_add(1);
        self.last_output_ms = self.now_ms;
        out.push((seq, packet));
    }

    fn drain_consecutive(&mut self, out: &mut Vec<(u16, T)>) {
        let next = self.next_seq;
        if !SequenceWindow::new(next, next, self.max_distance).may_loop {
            while self
                .cache
                .first_key_value()
                .is_some_and(|(&seq, _)| seq < next)
            {
                self.cache.pop_first();
            }
        }
        while let Some(packet) = self.cache.remove(&self.next_seq) {
            self.output(self.next_seq, packet, out);
            // C++ flushPacket 从 lower_bound 正向遍历到 end，不二次回到 begin。
            if self.next_seq == 0 {
                break;
            }
        }
    }

    fn force_flush(&mut self, out: &mut Vec<(u16, T)>) {
        let Some((&seq, _)) = self
            .cache
            .range(self.next_seq..)
            .next()
            .or_else(|| self.cache.first_key_value())
        else {
            return;
        };
        let packet = self.cache.remove(&seq).unwrap();
        self.output(seq, packet, out);
        self.drain_consecutive(out);
        self.cache
            .retain(|&seq, _| !SequenceWindow::new(self.next_seq, seq, self.max_distance).too_far);
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn in_order_passthrough() {
        let mut s = PacketSorter::default();
        let out = s.push(0, 'a');
        assert_eq!(out, vec![(0, 'a')]);
        let out = s.push(1, 'b');
        assert_eq!(out, vec![(1, 'b')]);
    }

    #[test]
    fn reorders_one_out_of_order() {
        let mut s = PacketSorter::default();
        s.push(0, 'a');
        // seq=2 先到，seq=1 后到
        let out = s.push(2, 'c');
        assert!(out.is_empty(), "seq=1 还未到，不应输出 seq=2");
        let out = s.push(1, 'b');
        assert_eq!(out, vec![(1, 'b'), (2, 'c')]);
    }

    #[test]
    fn wraps_around_u16() {
        let mut s = PacketSorter::default();
        s.push(0xFFFE, 'x');
        let out = s.push(0xFFFF, 'y');
        assert_eq!(out, vec![(0xFFFF, 'y')]);
        let out = s.push(0x0000, 'z'); // 回绕
        assert_eq!(out, vec![(0x0000, 'z')]);
    }

    #[test]
    fn forces_flush_on_overflow() {
        let mut s: PacketSorter<u8> = PacketSorter::new(3);
        s.push(0, 0); // 第一个：直接出
                      // 推入乱序包直到超出窗口
        s.push(4, 4);
        s.push(3, 3);
        s.push(2, 2);
        // 第 4 个缓存包触发强制 flush
        let out = s.push(5, 5);
        // 应输出 2、3、4、5（seq=1 丢失跳过，强制排序输出）
        let seqs: Vec<u16> = out.iter().map(|(s, _)| *s).collect();
        assert_eq!(seqs, [2, 3, 4, 5]);
    }

    #[test]
    fn overflow_starts_at_next_seq_across_wrap() {
        let mut sorter = PacketSorter::new(2);
        assert_eq!(sorter.push(65530, 'a'), [(65530, 'a')]);
        assert!(sorter.push(2, 'b').is_empty());
        assert!(sorter.push(65534, 'c').is_empty());
        assert_eq!(sorter.push(65535, 'd'), [(65534, 'c'), (65535, 'd')]);
        assert_eq!(sorter.jitter_size(), 1);
        assert_eq!(sorter.push(0, 'e'), [(0, 'e')]);
        assert_eq!(sorter.push(1, 'f'), [(1, 'f'), (2, 'b')]);
    }

    #[test]
    fn cpp_test_sortor_input() {
        // tests/test_sortor.cpp 的 input_list 按连续区间无损压缩。
        let input = [
            15125..=15175,
            15289..=15322,
            15176..=15186,
            15190..=15239,
            15323..=15438,
            15240..=15249,
            15251..=15251,
            15254..=15288,
            15439..=16084,
        ];
        let mut sorter = PacketSorter::default();
        let mut output = Vec::new();
        for seq in input.into_iter().flatten() {
            let packets = sorter.push(seq, seq);
            match seq {
                15443 => assert!(packets.is_empty()),
                15444 => assert_eq!(packets.len(), 60),
                15507 => assert_eq!(packets, [(15251, 15251)]),
                _ => {}
            }
            output.extend(packets);
        }
        assert_eq!(sorter.jitter_size(), 0);
        output.extend(sorter.flush());
        let expected: Vec<_> = [15125..=15186, 15190..=15249, 15251..=15251, 15254..=16084]
            .into_iter()
            .flatten()
            .map(|seq| (seq, seq))
            .collect();
        assert_eq!(output, expected);
    }

    #[test]
    fn wrap_with_loss_at_max_and_zero() {
        let mut sorter = PacketSorter::default();
        sorter.set_params(10, 1000, 4);
        sorter.push(65533, 0);
        assert!(sorter.push(2, 2).is_empty());
        assert!(sorter.push(1, 1).is_empty());
        assert_eq!(sorter.push(65534, 3), [(65534, 3)]);
        assert!(sorter.push(4, 4).is_empty());
        assert_eq!(sorter.push(5, 5), [(1, 1), (2, 2)]);
        assert_eq!(sorter.push(3, 3), [(3, 3), (4, 4), (5, 5)]);
    }

    #[test]
    fn timeout_uses_last_output_and_duplicates_keep_first_payload() {
        let mut sorter = PacketSorter::default();
        sorter.push_at(400, 'a', 10);
        assert!(sorter.push_at(402, 'b', 500).is_empty());
        assert!(sorter.push_at(402, 'c', 1010).is_empty());
        assert_eq!(sorter.jitter_size(), 1);
        assert_eq!(sorter.push_at(404, 'd', 1011), [(402, 'b')]);
        assert!(sorter.push_at(402, 'e', 1012).is_empty());
        assert_eq!(sorter.jitter_size(), 1);
        assert_eq!(sorter.push_at(403, 'f', 2011), [(403, 'f'), (404, 'd')]);
        assert!(sorter.push_at(400, 'g', 3011).is_empty());
        assert_eq!(sorter.push_at(401, 'h', 3012), [(400, 'g')]);
        assert_eq!(sorter.flush(), [(401, 'h')]);
    }

    #[test]
    fn rollback_flushes_old_queue_before_switching_sequence() {
        let mut sorter = PacketSorter::default();
        sorter.set_params(8, 500, 2);
        sorter.push(400, 'a');
        sorter.push(402, 'b');
        assert!(sorter.push(50, 'c').is_empty());
        assert!(sorter.push(50, 'd').is_empty());
        assert!(sorter.push(52, 'e').is_empty());
        assert_eq!(sorter.push(51, 'f'), [(402, 'b'), (50, 'c')]);
        assert_eq!(sorter.jitter_size(), 2);
        assert_eq!(sorter.flush(), [(51, 'f'), (52, 'e')]);
        assert_eq!(sorter.push(53, 'g'), [(53, 'g')]);
    }

    #[test]
    fn flush_only_returns_first_run_and_discards_later_gaps() {
        let mut sorter = PacketSorter::default();
        sorter.push(400, 0);
        sorter.push(405, 5);
        sorter.push(403, 3);
        sorter.push(402, 2);
        assert_eq!(sorter.flush(), [(402, 2), (403, 3)]);
        assert!(sorter.flush().is_empty());
        assert_eq!(sorter.push(404, 4), [(404, 4)]);
    }

    #[test]
    fn clear_resets_state() {
        let mut s = PacketSorter::default();
        s.push(10, 'x');
        s.clear();
        // clear 后第一个新包应直接输出
        let out = s.push(0, 'a');
        assert_eq!(out, vec![(0, 'a')]);
    }
}
