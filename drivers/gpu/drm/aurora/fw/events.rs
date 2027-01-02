// SPDX-License-Identifier: GPL-2.0-only

//! Hard-IRQ event ring draining, active slot tracking, compute folding, and feed detection.

use super::*;

pub(crate) const WAIT_UTIL_MIN_BASE: u32 = 512;

/// Minimum `uclamp_min` floor that steers latency-sensitive GPU waiters and workers onto
/// top-capacity CPUs on asymmetric systems (`0 < max_non_top < top`), without inflating the
/// P-cluster DVFS floor above what placement requires.
///
/// Both `util_fits_cpu()` and `rt_task_fits_capacity()` compare `uclamp_min` directly against
/// CPU capacity with no margin, so `max_non_top + 1` makes every non-top CPU a misfit while
/// preserving maximum thermal headroom below `top` and avoiding spurious OPP/CLPC bumps.
pub(crate) const fn top_cpu_util_min(max_non_top: u32, top: u32) -> u32 {
    if top == 0 || max_non_top == 0 || max_non_top >= top {
        return WAIT_UTIL_MIN_BASE;
    }
    max_non_top + 1
}

pub(crate) const fn backlog_cpu_util_min(max_non_top: u32, top: u32) -> u32 {
    if top == 0 || max_non_top == 0 || max_non_top >= top {
        0
    } else {
        top_cpu_util_min(max_non_top, top)
    }
}

pub(crate) const SYNCOBJ_WAIT_HINT_SHORT_MS: u32 = 8;

pub(crate) const SYNCOBJ_WAIT_HINT_LONG_MS: u32 = 20;

pub(crate) const ACTIVE_SLOT_WORDS: usize = (MAX_QIDS as usize).div_ceil(64);

/// Lock-free atomic bitmask tracking active/in-flight slots in `Firmware::slots`.
pub(crate) struct ActiveSlotMask {
    pub(super) words: [AtomicU64; ACTIVE_SLOT_WORDS],
}

/// Snapshot of [`ActiveSlotMask`] for iterating active slot indices without full-table scans.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) struct ActiveSlotSnap {
    words: [u64; ACTIVE_SLOT_WORDS],
}

/// Ascending iterator over set slot indices in an [`ActiveSlotSnap`].
pub(crate) struct ActiveSlotIter {
    words: [u64; ACTIVE_SLOT_WORDS],
    word_idx: usize,
}

impl ActiveSlotMask {
    pub(crate) const fn new() -> Self {
        Self {
            words: [const { AtomicU64::new(0) }; ACTIVE_SLOT_WORDS],
        }
    }

    #[inline]
    pub(crate) fn set(&self, slot: u32) {
        let idx = slot as usize;
        if idx < MAX_QIDS as usize {
            self.words[idx / 64].fetch_or(1u64 << (idx % 64), Ordering::SeqCst);
        }
    }

    #[inline]
    pub(crate) fn clear(&self, slot: u32) {
        let idx = slot as usize;
        if idx < MAX_QIDS as usize {
            self.words[idx / 64].fetch_and(!(1u64 << (idx % 64)), Ordering::SeqCst);
        }
    }

    #[inline]
    pub(crate) fn clear_if_idle(&self, slot: u32, in_flight: impl Fn() -> usize) -> bool {
        if in_flight() != 0 {
            return false;
        }
        self.clear(slot);
        if in_flight() != 0 {
            self.set(slot);
            return false;
        }
        true
    }

    #[inline]
    pub(crate) fn is_set(&self, slot: u32) -> bool {
        let idx = slot as usize;
        idx < MAX_QIDS as usize
            && (self.words[idx / 64].load(Ordering::Acquire) & (1u64 << (idx % 64))) != 0
    }

    #[cfg(CONFIG_KUNIT = "y")]
    #[inline]
    pub(crate) fn is_empty(&self) -> bool {
        self.words.iter().all(|w| w.load(Ordering::Acquire) == 0)
    }

    #[inline]
    pub(crate) fn snapshot(&self) -> ActiveSlotSnap {
        let mut words = [0u64; ACTIVE_SLOT_WORDS];
        for (dst, src) in words.iter_mut().zip(self.words.iter()) {
            *dst = src.load(Ordering::Acquire);
        }
        ActiveSlotSnap { words }
    }

    #[inline]
    pub(crate) fn snapshot_without_u128(&self, skip_mask: u128) -> ActiveSlotSnap {
        let mut snap = self.snapshot();
        if ACTIVE_SLOT_WORDS > 0 {
            snap.words[0] &= !(skip_mask as u64);
        }
        if ACTIVE_SLOT_WORDS > 1 {
            snap.words[1] &= !((skip_mask >> 64) as u64);
        }
        snap
    }
}

impl ActiveSlotSnap {
    #[inline]
    pub(crate) fn is_empty(&self) -> bool {
        self.words.iter().all(|&w| w == 0)
    }

    #[inline]
    pub(crate) fn iter(self) -> ActiveSlotIter {
        ActiveSlotIter {
            words: self.words,
            word_idx: 0,
        }
    }

    #[inline]
    pub(crate) fn to_u128(self) -> u128 {
        const_assert!(MAX_QIDS <= u128::BITS);
        let lo = if ACTIVE_SLOT_WORDS > 0 { u128::from(self.words[0]) } else { 0 };
        let hi = if ACTIVE_SLOT_WORDS > 1 { u128::from(self.words[1]) << 64 } else { 0 };
        lo | hi
    }
}

impl Iterator for ActiveSlotIter {
    type Item = usize;

    #[inline]
    fn next(&mut self) -> Option<usize> {
        while self.word_idx < ACTIVE_SLOT_WORDS {
            let w = self.words[self.word_idx];
            if w != 0 {
                let bit = w.trailing_zeros() as usize;
                self.words[self.word_idx] = w & (w - 1);
                let idx = self.word_idx * 64 + bit;
                if idx < MAX_QIDS as usize {
                    return Some(idx);
                }
            }
            self.word_idx += 1;
        }
        None
    }
}

const _: () = assert!((MAX_QIDS as usize) < u8::MAX as usize);

/// Lock-free auxiliary-QID to primary-slot alias table (e.g., render TA event ID -> registered
/// FS slot). Updated under `Firmware::slots`, read locklessly in hardirq.
pub(crate) struct AuxSlotAliases {
    primary: [AtomicU8; MAX_QIDS as usize],
}

impl AuxSlotAliases {
    pub(crate) const fn new() -> Self {
        Self {
            primary: [const { AtomicU8::new(u8::MAX) }; MAX_QIDS as usize],
        }
    }

    #[inline]
    pub(crate) fn set(&self, aux_qid: u32, primary_qid: u32) {
        if aux_qid < MAX_QIDS && primary_qid < MAX_QIDS && aux_qid != primary_qid {
            self.primary[aux_qid as usize].store(primary_qid as u8, Ordering::Release);
        }
    }

    #[inline]
    pub(crate) fn clear_for(&self, aux_qid: u32, primary_qid: u32) {
        if aux_qid < MAX_QIDS && primary_qid < MAX_QIDS {
            let cell = &self.primary[aux_qid as usize];
            if cell.load(Ordering::Relaxed) == primary_qid as u8 {
                cell.store(u8::MAX, Ordering::Release);
            }
        }
    }

    #[inline]
    pub(crate) fn resolve(&self, ev: u32) -> u32 {
        if ev < MAX_QIDS {
            let alias = self.primary[ev as usize].load(Ordering::Acquire);
            if alias != u8::MAX {
                return u32::from(alias);
            }
        }
        ev
    }

    #[inline]
    pub(crate) fn resolve_mask(&self, mut raw: u128) -> u128 {
        const_assert!(MAX_QIDS <= u128::BITS);
        let mut resolved = 0u128;
        while raw != 0 {
            let ev = raw.trailing_zeros();
            raw &= raw - 1;
            let primary = self.resolve(ev);
            if primary < MAX_QIDS {
                resolved |= 1u128 << primary;
            }
        }
        resolved
    }
}

/// Wait-hint validity horizon in milliseconds: always short-horizon (`8 ms`) on
/// submit, extended to `20 ms` while sustained feeder or GPU-bound work is active.
#[inline]
pub(crate) const fn syncobj_wait_hint_ms(feed_wanted: bool, feed_bound: bool) -> u32 {
    if feed_wanted || feed_bound {
        SYNCOBJ_WAIT_HINT_LONG_MS
    } else {
        SYNCOBJ_WAIT_HINT_SHORT_MS
    }
}

#[derive(Clone, Copy)]
struct IntervalUpdate {
    old_prev_end: u64,
    old_covered_lo: u64,
    old_last_end: u64,
    u_lo: u64,
    u_hi: u64,
    prefix: u64,
    suffix: u64,
    overlaps_cur: bool,
}

#[derive(Clone, Copy)]
struct RunEval {
    run_span: u64,
    pre_span: u64,
    pre_busy: u64,
    post_busy: u64,
}

pub(crate) struct FeedDetector {
    counter_hz: u64,
    max_refill_ticks: u64,
    min_run_ticks: u64,
    turnaround_busy_sum_ticks: u64,
    busy_window_ticks: u64,
    last_end: AtomicU64,
    busy_win_start: AtomicU64,
    busy_win_prev: AtomicU64,
    busy_win_cur: AtomicU64,
    prev_end: AtomicU64,
    covered_lo: AtomicU64,
    last_start: AtomicU64,
    global_run_start: AtomicU64,
    global_run_busy: AtomicU64,
    exec_ticks: AtomicU64,
    unmeasured_pass: AtomicBool,
    context_tag: [AtomicU32; crate::chip::MAX_ASIDS],
    context_end: [AtomicU64; crate::chip::MAX_ASIDS],
    context_prev_end: [AtomicU64; crate::chip::MAX_ASIDS],
    context_covered_lo: [AtomicU64; crate::chip::MAX_ASIDS],
    context_streak: [AtomicU32; crate::chip::MAX_ASIDS],
    context_run_start: [AtomicU64; crate::chip::MAX_ASIDS],
    context_run_busy: [AtomicU64; crate::chip::MAX_ASIDS],
    overlap_until: AtomicU64,
    pub(super) idle: AtomicU64,
    pub(super) busy: AtomicU64,
    streak: AtomicU32,
    pub(super) until: AtomicU64,
    bound_until: AtomicU64,
    sustained_until: AtomicU64,
    duty_hold: AtomicBool,
    was_ultra_light: AtomicBool,
    ultra_light_exit_ts: AtomicU64,
    pub(super) active: AtomicBool,
    pub(super) pending: AtomicBool,
    stopping: AtomicBool,
}

impl FeedDetector {
    const MAX_REFILL_PER_SEC: u64 = 500;
    const FEED_MIN_RUN_PER_SEC: u64 = 125;
    const BUSY_WINDOW_PER_SEC: u64 = 5;
    const TURNAROUND_ENTER_BUSY_PERMILLE: u32 = 600;
    const TURNAROUND_HOLD_BUSY_PERMILLE: u32 = 450;
    const EWMA_WINDOW: u64 = 8;
    const STREAK_ON: u32 = 8;
    const STREAK_MAX: u32 = 64;
    pub(crate) const FEED_LINGER_NS: u64 = 8_000_000;
    pub(crate) const BOUND_LINGER_NS: u64 = 20_000_000;
    const TURNAROUND_MAX_PASS_PER_SEC: u64 = 250;
    const TURNAROUND_ENTER_DIV: u64 = 16;
    const TURNAROUND_HOLD_DIV: u64 = Self::TURNAROUND_ENTER_DIV * 3;
    const OVERLAP_CONCURRENT_DIV: u64 = 4;
    const DUTY_ENTER_PERMILLE: u64 = 120;
    const DUTY_ENTER_ULTRA_LIGHT_PERMILLE: u64 = 200;
    const DUTY_HOLD_PERMILLE: u64 = 40;

    pub(crate) fn new_boxed(counter_hz: u64) -> Result<KBox<Self>> {
        let max_refill_ticks = counter_hz / Self::MAX_REFILL_PER_SEC;
        let min_run_ticks = counter_hz / Self::FEED_MIN_RUN_PER_SEC;
        let turnaround_busy_sum_ticks =
            (counter_hz / Self::TURNAROUND_MAX_PASS_PER_SEC) * Self::EWMA_WINDOW;
        let busy_window_ticks = counter_hz / Self::BUSY_WINDOW_PER_SEC;
        KBox::init(
            init!(Self {
                counter_hz,
                max_refill_ticks,
                min_run_ticks,
                turnaround_busy_sum_ticks,
                busy_window_ticks,
                last_end: AtomicU64::new(0),
                busy_win_start: AtomicU64::new(0),
                busy_win_prev: AtomicU64::new(0),
                busy_win_cur: AtomicU64::new(0),
                prev_end: AtomicU64::new(0),
                covered_lo: AtomicU64::new(0),
                last_start: AtomicU64::new(0),
                global_run_start: AtomicU64::new(0),
                global_run_busy: AtomicU64::new(0),
                exec_ticks: AtomicU64::new(0),
                unmeasured_pass: AtomicBool::new(false),
                context_tag <- pin_init::init_array_from_fn(|_| AtomicU32::new(u32::MAX)),
                context_end <- pin_init::init_array_from_fn(|_| AtomicU64::new(0)),
                context_prev_end <- pin_init::init_array_from_fn(|_| AtomicU64::new(0)),
                context_covered_lo <- pin_init::init_array_from_fn(|_| AtomicU64::new(0)),
                context_streak <- pin_init::init_array_from_fn(|_| AtomicU32::new(0)),
                context_run_start <- pin_init::init_array_from_fn(|_| AtomicU64::new(0)),
                context_run_busy <- pin_init::init_array_from_fn(|_| AtomicU64::new(0)),
                overlap_until: AtomicU64::new(0),
                idle: AtomicU64::new(0),
                busy: AtomicU64::new(0),
                streak: AtomicU32::new(0),
                until: AtomicU64::new(0),
                bound_until: AtomicU64::new(0),
                sustained_until: AtomicU64::new(0),
                duty_hold: AtomicBool::new(false),
                was_ultra_light: AtomicBool::new(false),
                ultra_light_exit_ts: AtomicU64::new(0),
                active: AtomicBool::new(false),
                pending: AtomicBool::new(false),
                stopping: AtomicBool::new(false),
            }),
            GFP_KERNEL,
        )
    }

    fn decay_add(sum: &AtomicU64, add: u64) -> u64 {
        let mut next = 0;
        let _ = sum.try_update(Ordering::AcqRel, Ordering::Acquire, |value| {
            next = value.saturating_sub(value / Self::EWMA_WINDOW).saturating_add(add);
            Some(next)
        });
        next
    }

    fn busy_share_permille(prev: u64, cur: u64, offset: u64, w: u64) -> u32 {
        if w == 0 {
            return 0;
        }
        let prev = prev.min(w);
        let cur = cur.min(w);
        let prev_weight = w.saturating_sub(offset.min(w));
        let prev_contrib = match prev.checked_mul(prev_weight) {
            Some(prod) => prod / w,
            None => (prev / 1000).saturating_mul(prev_weight) / (w / 1000).max(1),
        };
        crate::power::permille_of(cur.saturating_add(prev_contrib).min(w), w)
    }

    fn note_busy_window(&self, eff_start: u64, end: u64) -> u32 {
        let w = self.busy_window_ticks;
        if w == 0 || end <= eff_start {
            return 0;
        }
        let global_busy = end - eff_start;
        let mut win_start = self.busy_win_start.load(Ordering::Acquire);
        if win_start == 0 {
            win_start = match self.busy_win_start.compare_exchange(
                0,
                eff_start,
                Ordering::AcqRel,
                Ordering::Acquire,
            ) {
                Ok(_) => eff_start,
                Err(actual) => actual,
            };
        }
        let elapsed = end.saturating_sub(win_start);
        if elapsed < w {
            let cur = self
                .busy_win_cur
                .fetch_add(global_busy, Ordering::AcqRel)
                .saturating_add(global_busy);
            let prev = self.busy_win_prev.load(Ordering::Acquire);
            return Self::busy_share_permille(prev, cur, elapsed, w);
        }
        let steps = elapsed / w;
        let (new_start, in_old, in_prev, in_new) = if steps == 1 {
            let boundary = win_start.saturating_add(w);
            let in_old = boundary.saturating_sub(eff_start.max(win_start));
            let in_new = end.saturating_sub(eff_start.max(boundary));
            (boundary, in_old, 0, in_new)
        } else if eff_start >= win_start.saturating_add(w.saturating_mul(2)) {
            let pass_span = end.saturating_sub(eff_start);
            if pass_span >= w {
                let rem = pass_span % w;
                (end.saturating_sub(rem), 0, w, rem)
            } else {
                (eff_start, 0, 0, pass_span)
            }
        } else {
            let boundary = win_start.saturating_add(steps.saturating_mul(w));
            let prev_start = boundary.saturating_sub(w);
            let in_prev = boundary.saturating_sub(eff_start.max(prev_start));
            let in_new = end.saturating_sub(eff_start.max(boundary));
            (boundary, 0, in_prev, in_new)
        };
        let new_cur = in_new.min(w);
        if self
            .busy_win_start
            .compare_exchange(win_start, new_start, Ordering::AcqRel, Ordering::Acquire)
            .is_ok()
        {
            let old_cur = self.busy_win_cur.swap(new_cur, Ordering::AcqRel);
            let new_prev = if steps == 1 {
                old_cur.saturating_add(in_old).min(w)
            } else {
                in_prev.min(w)
            };
            self.busy_win_prev.store(new_prev, Ordering::Release);
            return Self::busy_share_permille(
                new_prev,
                new_cur,
                end.saturating_sub(new_start),
                w,
            );
        }
        let cur = self
            .busy_win_cur
            .fetch_add(global_busy, Ordering::AcqRel)
            .saturating_add(global_busy);
        let cur_start = self.busy_win_start.load(Ordering::Acquire);
        let prev = self.busy_win_prev.load(Ordering::Acquire);
        Self::busy_share_permille(prev, cur, end.saturating_sub(cur_start), w)
    }

    /// Track the latest contiguous covered interval `[covered_lo, last_end]` with frozen
    /// lower bound `prev_end`. Only passes overlapping or touching `[covered_lo, last_end]`
    /// may lower `covered_lo`; disjoint out-of-order passes advance `prev_end` instead so
    /// intervening idle gaps are never collapsed into the covered range.
    fn update_interval(
        prev_end: &AtomicU64,
        covered_lo: &AtomicU64,
        last_end: &AtomicU64,
        start: u64,
        end: u64,
    ) -> IntervalUpdate {
        let old_prev_end = prev_end.load(Ordering::Acquire);
        let old_covered_lo = covered_lo.load(Ordering::Acquire);
        let old_last_end = last_end.fetch_max(end, Ordering::AcqRel);
        let pass = end - start;
        if old_last_end == 0 {
            prev_end.store(0, Ordering::Release);
            covered_lo.store(start, Ordering::Release);
            IntervalUpdate {
                old_prev_end: 0,
                old_covered_lo: start,
                old_last_end: 0,
                u_lo: 0,
                u_hi: 0,
                prefix: 0,
                suffix: pass,
                overlaps_cur: false,
            }
        } else if start >= old_last_end {
            prev_end.store(old_last_end, Ordering::Release);
            covered_lo.store(start, Ordering::Release);
            IntervalUpdate {
                old_prev_end: old_last_end,
                old_covered_lo: start,
                old_last_end,
                u_lo: 0,
                u_hi: 0,
                prefix: 0,
                suffix: pass,
                overlaps_cur: false,
            }
        } else {
            let overlaps_cur = end >= old_covered_lo;
            let u_lo = start.max(old_prev_end);
            let u_hi = end.min(old_covered_lo);
            let prefix = u_hi.saturating_sub(u_lo);
            if prefix > 0 {
                if overlaps_cur {
                    covered_lo.fetch_min(u_lo, Ordering::AcqRel);
                } else {
                    prev_end.fetch_max(u_hi, Ordering::AcqRel);
                }
            }
            let suffix = end.saturating_sub(old_last_end);
            IntervalUpdate {
                old_prev_end,
                old_covered_lo,
                old_last_end,
                u_lo,
                u_hi,
                prefix,
                suffix,
                overlaps_cur,
            }
        }
    }

    fn update_run_window(
        &self,
        run_start: &AtomicU64,
        run_busy: &AtomicU64,
        iv: &IntervalUpdate,
        start: u64,
        end: u64,
        paced: bool,
        allow_reanchor: bool,
        ultra_exit: u64,
    ) -> (RunEval, u64) {
        let union_add = iv.prefix.saturating_add(iv.suffix);
        if paced {
            run_start.store(start, Ordering::Release);
            run_busy.store(union_add, Ordering::Release);
            return (
                RunEval {
                    run_span: end - start,
                    pre_span: 0,
                    pre_busy: 0,
                    post_busy: union_add,
                },
                union_add,
            );
        }
        let mut rs = run_start.load(Ordering::Acquire);
        if rs == 0 || (allow_reanchor && rs < ultra_exit) {
            run_start.store(start, Ordering::Release);
            run_busy.store(union_add, Ordering::Release);
            return (
                RunEval {
                    run_span: end - start,
                    pre_span: 0,
                    pre_busy: 0,
                    post_busy: union_add,
                },
                union_add,
            );
        }
        if start >= iv.old_last_end && start > rs {
            let pre_span = start - rs;
            let pre_busy = run_busy.load(Ordering::Acquire).min(pre_span);
            let next_busy = if self.min_run_ticks != 0
                && pre_span >= self.min_run_ticks.saturating_mul(2)
            {
                let half = pre_span / 2;
                rs = rs.saturating_add(half);
                let nb = (pre_busy / 2).saturating_add(union_add);
                run_start.store(rs, Ordering::Release);
                run_busy.store(nb, Ordering::Release);
                nb
            } else {
                let nb = pre_busy.saturating_add(union_add);
                run_busy.store(nb, Ordering::Release);
                nb
            };
            let run_span = end.saturating_sub(rs);
            return (
                RunEval {
                    run_span,
                    pre_span,
                    pre_busy,
                    post_busy: next_busy.min(run_span),
                },
                union_add,
            );
        }
        let gap_before_cur = iv.old_covered_lo.saturating_sub(iv.old_prev_end);
        let non_paced_gap = iv.old_prev_end != 0 && gap_before_cur < self.max_refill_ticks;
        if !iv.overlaps_cur && !non_paced_gap && iv.suffix == 0 {
            return (
                RunEval { run_span: 0, pre_span: 0, pre_busy: 0, post_busy: 0 },
                0,
            );
        }
        if iv.prefix > 0 && iv.overlaps_cur && rs == iv.old_covered_lo && iv.u_lo < rs {
            rs = iv.u_lo;
            run_start.store(rs, Ordering::Release);
        }
        let in_win_prefix = if iv.prefix > 0 && iv.u_hi > rs {
            iv.u_hi.saturating_sub(iv.u_lo.max(rs))
        } else {
            0
        };
        let add = in_win_prefix.saturating_add(iv.suffix);
        let new_end = end.max(iv.old_last_end);
        let run_span = new_end.saturating_sub(rs);
        let mut next_busy = 0;
        let _ = run_busy.try_update(Ordering::AcqRel, Ordering::Acquire, |v| {
            next_busy = v.saturating_add(add).min(run_span);
            Some(next_busy)
        });
        if self.min_run_ticks != 0 && run_span >= self.min_run_ticks.saturating_mul(2) {
            let half = run_span / 2;
            run_start.store(rs.saturating_add(half), Ordering::Release);
            run_busy.store(next_busy / 2, Ordering::Release);
        }
        (
            RunEval {
                run_span,
                pre_span: 0,
                pre_busy: 0,
                post_busy: next_busy,
            },
            add,
        )
    }

    #[inline]
    fn duty_passes(busy: u64, span: u64, threshold: u64) -> bool {
        span != 0
            && busy != 0
            && busy.saturating_mul(1000) >= span.saturating_mul(threshold)
    }

    /// Evaluate whether a run window satisfies `threshold` permille duty:
    /// - Cycle-aligned pre-pass ratio `[rs, start]` for steady `>= min_run_ticks` streams
    ///   (zero fencepost bias, zero trailing-gap lag).
    /// - Post-pass ratio with a worst-case `max_refill_ticks` trailing-gap guard for
    ///   `>= min_run_ticks` runs (eliminates trailing-burst fencepost bias across overlaps
    ///   and halvings without excluding ongoing continuous bursts).
    /// - When `allow_sub_min_run` is set, sub-`min_run_ticks` bursts are evaluated against a
    ///   `2 * min_run_ticks` (16 ms) frame budget so 4-7.9 ms 60/120 fps GPU-bound frames
    ///   stay boosted while sub-millisecond compositor/scroll bursts stay filtered.
    #[inline]
    fn eval_duty_ok(&self, ev: &RunEval, threshold: u64, allow_sub_min_run: bool) -> bool {
        if ev.pre_span >= self.min_run_ticks
            && Self::duty_passes(ev.pre_busy, ev.pre_span, threshold)
        {
            return true;
        }
        if ev.run_span >= self.min_run_ticks {
            let guarded_span = ev.run_span.saturating_add(self.max_refill_ticks);
            Self::duty_passes(ev.post_busy, guarded_span, threshold)
        } else if allow_sub_min_run {
            let frame_span = self.min_run_ticks.saturating_mul(2);
            Self::duty_passes(ev.post_busy, frame_span, threshold)
        } else {
            false
        }
    }

    #[cfg(CONFIG_KUNIT)]
    pub(crate) fn note(&self, context: u32, start: u64, end: u64, now_ns: u64) {
        self.note_pass_tier(context, start, end, now_ns, true, false);
    }

    #[cfg(CONFIG_KUNIT)]
    pub(crate) fn note_pass(
        &self, context: u32, start: u64, end: u64, now_ns: u64, measured: bool,
    ) {
        self.note_pass_tier(context, start, end, now_ns, measured, false);
    }

    #[cfg(CONFIG_KUNIT)]
    pub(crate) fn note_with_tier(
        &self, context: u32, start: u64, end: u64, now_ns: u64, ultra_light: bool,
    ) {
        self.note_pass_tier(context, start, end, now_ns, true, ultra_light);
    }

    pub(crate) fn note_pass_tier(
        &self,
        context: u32,
        start: u64,
        end: u64,
        now_ns: u64,
        measured: bool,
        ultra_light: bool,
    ) {
        if !measured {
            self.unmeasured_pass.store(true, Ordering::Release);
        }
        if start == 0 || end <= start || self.max_refill_ticks == 0 { return; }
        let pass = end - start;
        let prev_start = if measured {
            self.last_start.fetch_max(start, Ordering::AcqRel)
        } else {
            0
        };
        let slot = (context as usize) & (crate::chip::MAX_ASIDS - 1);
        let global_iv = Self::update_interval(
            &self.prev_end,
            &self.covered_lo,
            &self.last_end,
            start,
            end,
        );
        let global_prev = global_iv.old_last_end;
        let union_add = global_iv.prefix.saturating_add(global_iv.suffix);
        let gap_before_cur = global_iv.old_covered_lo.saturating_sub(global_iv.old_prev_end);
        let non_paced_gap =
            global_iv.old_prev_end != 0 && gap_before_cur < self.max_refill_ticks;
        if global_prev != 0 && end <= global_prev {
            if measured {
                self.exec_ticks.fetch_add(pass, Ordering::Relaxed);
            }
            let (_, g_add) = if global_iv.prefix > 0 {
                self.update_run_window(
                    &self.global_run_start,
                    &self.global_run_busy,
                    &global_iv,
                    start,
                    end,
                    false,
                    false,
                    0,
                )
            } else {
                (RunEval { run_span: 0, pre_span: 0, pre_busy: 0, post_busy: 0 }, 0)
            };
            let tag = self.context_tag[slot].load(Ordering::Acquire);
            if tag == context {
                let ctx_iv = Self::update_interval(
                    &self.context_prev_end[slot],
                    &self.context_covered_lo[slot],
                    &self.context_end[slot],
                    start,
                    end,
                );
                let ctx_paced = ctx_iv.old_last_end == 0
                    || (start >= ctx_iv.old_last_end
                        && start - ctx_iv.old_last_end >= self.max_refill_ticks);
                if ctx_paced {
                    self.context_streak[slot].store(1, Ordering::Release);
                } else if start >= ctx_iv.old_last_end {
                    let _ = self.context_streak[slot].try_update(
                        Ordering::AcqRel,
                        Ordering::Acquire,
                        |v| Some((v + 1).min(Self::STREAK_MAX)),
                    );
                }
                let _ = self.update_run_window(
                    &self.context_run_start[slot],
                    &self.context_run_busy[slot],
                    &ctx_iv,
                    start,
                    end,
                    ctx_paced,
                    false,
                    0,
                );
            } else if tag == u32::MAX
                && self.context_tag[slot]
                    .compare_exchange(u32::MAX, context, Ordering::AcqRel, Ordering::Acquire)
                    .is_ok()
            {
                self.context_prev_end[slot].store(0, Ordering::Release);
                self.context_covered_lo[slot].store(start, Ordering::Release);
                self.context_end[slot].store(end, Ordering::Release);
                self.context_streak[slot].store(1, Ordering::Release);
                self.context_run_start[slot].store(start, Ordering::Release);
                self.context_run_busy[slot].store(pass, Ordering::Release);
            }
            if g_add > 0 {
                if non_paced_gap {
                    let ewma_add = g_add.min(gap_before_cur);
                    let _ = self.idle.try_update(Ordering::AcqRel, Ordering::Acquire, |v| {
                        Some(v.saturating_sub(ewma_add))
                    });
                    let _ = self.busy.try_update(Ordering::AcqRel, Ordering::Acquire, |v| {
                        Some(v.saturating_add(ewma_add))
                    });
                } else if global_iv.overlaps_cur {
                    let _ = self.busy.try_update(Ordering::AcqRel, Ordering::Acquire, |v| {
                        Some(v.saturating_add(g_add))
                    });
                }
            }
            return;
        }
        let eff_start = if global_prev == 0 || start >= global_prev { start } else { global_prev };
        let busy_permille = self.note_busy_window(eff_start, end);
        let ooo_start = prev_start != 0 && start < prev_start;
        if measured {
            let add = if ooo_start {
                pass
            } else {
                end - eff_start
            };
            self.exec_ticks.fetch_add(add, Ordering::Relaxed);
        }
        let was_ultra = self.was_ultra_light.swap(ultra_light, Ordering::AcqRel);
        let hold_now = self.duty_hold.load(Ordering::Acquire);
        if was_ultra && !ultra_light && !hold_now {
            self.ultra_light_exit_ts.store(start, Ordering::Release);
        }
        let ultra_exit = self.ultra_light_exit_ts.load(Ordering::Acquire);
        let allow_reanchor = !ultra_light && !hold_now;
        let prev_tag = self.context_tag[slot].swap(context, Ordering::AcqRel);
        let ctx_iv = if prev_tag == context {
            Self::update_interval(
                &self.context_prev_end[slot],
                &self.context_covered_lo[slot],
                &self.context_end[slot],
                start,
                end,
            )
        } else {
            self.context_prev_end[slot].store(0, Ordering::Release);
            self.context_covered_lo[slot].store(start, Ordering::Release);
            self.context_end[slot].store(end, Ordering::Release);
            IntervalUpdate {
                old_prev_end: 0,
                old_covered_lo: start,
                old_last_end: 0,
                u_lo: 0,
                u_hi: 0,
                prefix: 0,
                suffix: pass,
                overlaps_cur: false,
            }
        };
        let ctx_prev = ctx_iv.old_last_end;
        let ctx_paced = ctx_prev == 0
            || (start >= ctx_prev && start - ctx_prev >= self.max_refill_ticks);
        let ctx_streak = if ctx_paced {
            self.context_streak[slot].store(1, Ordering::Release);
            1u32
        } else {
            match self.context_streak[slot].try_update(
                Ordering::AcqRel,
                Ordering::Acquire,
                |v| Some((v + 1).min(Self::STREAK_MAX)),
            ) {
                Ok(v) => (v + 1).min(Self::STREAK_MAX),
                Err(_) => 1,
            }
        };
        let (ctx_eval, _) = self.update_run_window(
            &self.context_run_start[slot],
            &self.context_run_busy[slot],
            &ctx_iv,
            start,
            end,
            ctx_paced,
            allow_reanchor,
            ultra_exit,
        );
        let ctx_sustained =
            ctx_streak >= Self::STREAK_ON && ctx_eval.run_span >= self.min_run_ticks;
        let paced = global_prev == 0
            || (start >= global_prev && start - global_prev >= self.max_refill_ticks);
        let (global_eval, _) = self.update_run_window(
            &self.global_run_start,
            &self.global_run_busy,
            &global_iv,
            start,
            end,
            paced,
            allow_reanchor,
            ultra_exit,
        );
        let overlap = if global_prev > ctx_prev && start < global_prev {
            end.min(global_prev) - start
        } else { 0 };
        if overlap.saturating_mul(Self::OVERLAP_CONCURRENT_DIV) >= pass {
            self.overlap_until
                .fetch_max(now_ns.saturating_add(Self::BOUND_LINGER_NS), Ordering::AcqRel);
        }
        let prev = if start < global_prev && now_ns < self.overlap_until.load(Ordering::Acquire) {
            ctx_prev
        } else { global_prev };
        let (idle, busy) = if prev == 0 {
            (0, pass)
        } else if start >= prev {
            let gap = start - prev;
            if gap < self.max_refill_ticks { (gap, pass) } else { (0, pass) }
        } else if global_iv.prefix > 0 {
            (0, union_add)
        } else if end > prev { (0, end - prev) } else { (0, 0) };
        let (idle_sum, busy_sum) = if idle == 0 && busy == 0 {
            (self.idle.load(Ordering::Acquire), self.busy.load(Ordering::Acquire))
        } else {
            if global_iv.prefix > 0 && non_paced_gap {
                let idle_sub = global_iv.prefix.min(gap_before_cur);
                let _ = self.idle.try_update(Ordering::AcqRel, Ordering::Acquire, |v| {
                    Some(v.saturating_sub(idle_sub))
                });
            }
            (Self::decay_add(&self.idle, idle), Self::decay_add(&self.busy, busy))
        };
        if paced || !self.force_full_effort(now_ns) {
            self.duty_hold.store(false, Ordering::Release);
        }
        let duty_threshold = if self.duty_hold.load(Ordering::Acquire) {
            Self::DUTY_HOLD_PERMILLE
        } else if ultra_light {
            Self::DUTY_ENTER_ULTRA_LIGHT_PERMILLE
        } else {
            Self::DUTY_ENTER_PERMILLE
        };
        let ctx_duty_ok = ctx_sustained && self.eval_duty_ok(&ctx_eval, duty_threshold, false);
        let burst_duty_ok = self.eval_duty_ok(&global_eval, duty_threshold, true);
        /*
         * Duty gates:
         * - ctx_duty_ok: per-context sliding window (8-16 ms) passes the enter/hold duty floor.
         * - burst_duty_ok: run-scoped global burst window passes the enter/hold floor (using a
         *   16 ms frame budget for sub-8 ms bursts so 4-7.9 ms 60/120 fps GPU-bound frames stay
         *   boosted while sub-millisecond compositor bursts stay filtered).
         * - streak: consecutive non-paced passes across all contexts (>= STREAK_ON) required
         *   alongside duty_ok before arming wanted() or bound_until.
         */
        let duty_ok = burst_duty_ok || ctx_duty_ok;
        if ctx_sustained && duty_ok {
            self.sustained_until
                .fetch_max(now_ns.saturating_add(Self::BOUND_LINGER_NS), Ordering::AcqRel);
            self.duty_hold.store(true, Ordering::Release);
        }
        let streak = if paced {
            self.streak.store(0, Ordering::Release);
            0
        } else {
            match self.streak.try_update(Ordering::AcqRel, Ordering::Acquire, |value| {
                Some((value + 1).min(Self::STREAK_MAX))
            }) {
                Ok(value) => value + 1,
                Err(_) => 0,
            }
        };
        if streak < Self::STREAK_ON || !duty_ok { return; }
        let refill_bound = idle_sum.saturating_mul(4) >= busy_sum;
        let hold = self.active.load(Ordering::Acquire)
            && now_ns < self.until.load(Ordering::Acquire);
        let (turnaround_div, turnaround_busy_min) = if hold {
            (Self::TURNAROUND_HOLD_DIV, Self::TURNAROUND_HOLD_BUSY_PERMILLE)
        } else {
            (Self::TURNAROUND_ENTER_DIV, Self::TURNAROUND_ENTER_BUSY_PERMILLE)
        };
        let turnaround_candidate = busy_sum <= self.turnaround_busy_sum_ticks
            && idle_sum.saturating_mul(turnaround_div) >= busy_sum;
        let turnaround_exposed = turnaround_candidate && busy_permille >= turnaround_busy_min;
        if refill_bound || turnaround_exposed {
            if ctx_sustained {
                self.until.fetch_max(now_ns.saturating_add(Self::FEED_LINGER_NS), Ordering::AcqRel);
                self.duty_hold.store(true, Ordering::Release);
                if !self.active.swap(true, Ordering::AcqRel) {
                    self.pending.store(true, Ordering::Release);
                }
            }
        } else if !turnaround_candidate {
            self.bound_until
                .fetch_max(now_ns.saturating_add(Self::BOUND_LINGER_NS), Ordering::AcqRel);
            self.duty_hold.store(true, Ordering::Release);
        }
    }

    #[inline]
    pub(crate) fn wanted(&self, now_ns: u64) -> bool {
        !self.stopping.load(Ordering::Acquire) && now_ns < self.until.load(Ordering::Acquire)
    }

    #[inline]
    pub(crate) fn bound(&self, now_ns: u64) -> bool {
        !self.stopping.load(Ordering::Acquire) && now_ns < self.bound_until.load(Ordering::Acquire)
    }

    /// True while a sustained GPU workload is active, whether GPU-bound (`bound`) or
    /// refill/turnaround-exposed (`wanted`). Paced desktop compositing and short bursts
    /// leave both false.
    #[inline]
    pub(crate) fn sustained(&self, now_ns: u64) -> bool {
        self.bound(now_ns) || self.wanted(now_ns)
    }

    #[inline]
    fn sustained_duty(&self, now_ns: u64) -> bool {
        !self.stopping.load(Ordering::Acquire)
            && now_ns < self.sustained_until.load(Ordering::Acquire)
    }

    #[inline]
    pub(crate) fn force_full_effort(&self, now_ns: u64) -> bool {
        self.wanted(now_ns) || self.bound(now_ns) || self.sustained_duty(now_ns)
    }

    #[inline]
    pub(crate) fn gpu_bound(&self, now_ns: u64) -> bool {
        self.bound(now_ns) && !self.wanted(now_ns)
    }

    #[inline]
    pub(crate) fn take_pending(&self) -> bool { self.pending.swap(false, Ordering::AcqRel) }

    pub(crate) fn take_clpc_exec(&self) -> (u64, bool) {
        let ticks = self.exec_ticks.swap(0, Ordering::AcqRel);
        let unmeasured = self.unmeasured_pass.swap(false, Ordering::AcqRel);
        (shim::counter_to_ns(ticks, self.counter_hz), unmeasured)
    }

    pub(crate) fn begin_shutdown(&self) { self.stopping.store(true, Ordering::Release); }
}

pub(super) const COMP_RECORDS: usize = 0x800;

const COMP_RECORD_BYTES: usize = 0x40;

const COMP_TIME_MASK: u64 = 0x003f_ffff_ffff_ffff;

pub(crate) fn decode_compute_record_control(control: u64) -> (usize, u64) {
    let qid = ((control >> 9) & 0x7f) as usize;
    let kick =
        (((control >> 8) & 0x00ff_ffff_ff00) | ((control >> 48) & 0xff)) & 0xff_ffff_ffff;
    (qid, kick)
}

#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(super) struct UnfinishedCompRecord {
    pub(super) at: usize,
    pub(super) first_start: u64,
}

pub(crate) struct CompScan {
    pub(super) next: usize,
    pub(super) seen: KVec<u64>,
    pub(super) unfinished: [Option<UnfinishedCompRecord>; COMP_UNFINISHED],
    pub(super) resynced_at: u64,
}

const COMP_UNFINISHED: usize = 8;

impl CompScan {
    pub(super) const fn empty() -> Self {
        Self { next: 0, seen: KVec::new(), unfinished: [None; COMP_UNFINISHED], resynced_at: 0 }
    }

    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn new_for_test(slots: usize) -> Result<Self> {
        let seen = KVec::from_elem(0u64, slots, GFP_KERNEL)?;
        Ok(Self { seen, ..Self::empty() })
    }

    fn read_again(&mut self, at: usize, start: u64) {
        if let Some(u) = self.unfinished.iter_mut().flatten().find(|u| u.at == at) {
            u.first_start = crate::fence::merge_earliest_start(u.first_start, start);
            return;
        }
        let drop_at = self.unfinished.iter().position(Option::is_none)
            .unwrap_or(COMP_UNFINISHED - 1);
        self.unfinished[..=drop_at].rotate_right(1);
        self.unfinished[0] = Some(UnfinishedCompRecord { at, first_start: start });
    }

    fn take_unfinished(&mut self, at: usize) -> Option<UnfinishedCompRecord> {
        for slot in &mut self.unfinished {
            if slot.is_some_and(|u| u.at == at) {
                return slot.take();
            }
        }
        None
    }

    pub(crate) fn fold_step(
        &mut self,
        mut read_record: impl FnMut(usize) -> (u64, u64, u64),
        mut on_complete: impl FnMut(u64, u64, u64),
    ) {
        let cap = self.seen.len();
        if cap == 0 {
            return;
        }
        for i in 0..COMP_UNFINISHED {
            let Some(u) = self.unfinished[i] else { continue; };
            let (control, start, end) = read_record(u.at);
            if control != self.seen[u.at] {
                self.unfinished[i] = None;
            } else if start != 0 && end >= start {
                self.unfinished[i] = None;
                let earliest = crate::fence::merge_earliest_start(u.first_start, start);
                on_complete(control, earliest, end);
            } else if start != 0 {
                self.unfinished[i] = Some(UnfinishedCompRecord {
                    at: u.at,
                    first_start: crate::fence::merge_earliest_start(u.first_start, start),
                });
            }
        }
        for _ in 0..cap {
            let at = self.next;
            let (control, start, end) = read_record(at);
            if control == self.seen[at] { break; }
            self.seen[at] = control;
            self.next = (at + 1) % cap;
            self.take_unfinished(at);
            if control == 0 { continue; }
            if start == 0 || end < start {
                self.read_again(at, start);
            } else {
                on_complete(control, start, end);
            }
        }
    }

    pub(crate) fn resync(
        &mut self,
        mut read_record: impl FnMut(usize) -> (u64, u64, u64),
        mut on_complete: impl FnMut(u64, u64, u64),
    ) {
        let cap = self.seen.len();
        if cap == 0 {
            return;
        }
        let mut newest: Option<(usize, u64)> = None;
        for at in 0..cap {
            let (control, start, end) = read_record(at);
            let old_seen = self.seen[at];
            self.seen[at] = control;
            if control != old_seen {
                self.take_unfinished(at);
            }
            if control == 0 { continue; }
            if newest.is_none_or(|(_, latest)| end > latest) { newest = Some((at, end)); }
            if start != 0 && end >= start {
                let first_start = self.take_unfinished(at).map_or(0, |u| u.first_start);
                let earliest = crate::fence::merge_earliest_start(first_start, start);
                on_complete(control, earliest, end);
            } else {
                self.read_again(at, start);
            }
        }
        self.next = newest.map_or(0, |(at, _)| (at + 1) % cap);
    }
}

/// # Safety
/// The caller has observed the producer and issued a load barrier. It owns the
/// 8-byte aligned slot at `rec` and the aligned WC consumer word until publication.
#[inline]
pub(crate) unsafe fn take_event(
    rec: *const FwEventRecord, consumer: *mut u32, cons: &mut u32, classic: bool,
    enqueue: impl FnOnce(TvbGrowReq) -> bool,
) -> Option<(u32, [u32; 17])> {
    let next = cons.wrapping_add(1) & 0xff;
    if classic {
        *cons = next;
        // SAFETY: the caller owns this slot until the batch completes. Keep Classic's
        // four payload loads for stamps and restarts, and its full dump otherwise.
        let tag = u32::from_le(unsafe { core::ptr::read_volatile(&raw const (*rec).tag) });
        let mut words = [0; 17];
        let count = match tag {
            abi::EVENT_TAG_STAMP | abi::EVENT_TAG_RESTART => 4,
            _ => words.len(),
        };
        for (i, word) in words[..count].iter_mut().enumerate() {
            // SAFETY: `i` is within the published record.
            *word = u32::from_le(unsafe { core::ptr::read_volatile(&raw const (*rec).words[i]) });
        }
        return Some((tag, words));
    }

    let mut raw = [0u32; 18];
    for (i, pair) in raw.chunks_exact_mut(2).enumerate() {
        // SAFETY: nine aligned loads cover the 0x48-byte record before publication.
        let value = u64::from_le(unsafe { rec.cast::<u64>().add(i).read_volatile() });
        pair[0] = value as u32;
        pair[1] = (value >> 32) as u32;
    }
    let [tag, words @ ..] = raw;
    if tag == abi::EVENT_TAG_TVB_GROW {
        let [w0, w1, w2, w3, w4, w5, ..] = words;
        if !enqueue(TvbGrowReq {
            token: 0, vm_slot: w0 as i32, buffer_slot: w1, counter: w2, subpipe: w3,
            halt_count: u64::from(w4) | (u64::from(w5) << 32),
        }) { return None; }
    }
    *cons = next;
    shim::dsb_ld();
    // SAFETY: the caller is the sole consumer under event_lock.
    unsafe { core::ptr::write_volatile(consumer, cons.to_le()) };
    shim::dsb_sy();
    Some((tag, words))
}

#[inline]
pub(crate) fn any_active_slot_in_flight_except(
    active: &ActiveSlotMask, slots: &[Option<SlotEntry>], ignore_mask: u128,
    mut clear_idle: impl FnMut(u32, &StampSlot),
) -> bool {
    const_assert!(MAX_QIDS <= u128::BITS);
    for idx in active.snapshot().iter() {
        let Some(ent) = slots.get(idx).and_then(Option::as_ref) else {
            active.clear(idx as u32);
            continue;
        };
        if ent.slot.in_flight() > 0 {
            if (ignore_mask & (1u128 << idx)) == 0 {
                return true;
            }
            continue;
        }
        clear_idle(idx as u32, &ent.slot);
    }
    false
}

#[inline]
pub(crate) fn slots_work_left_except(
    active: &ActiveSlotMask, slots: &[Option<SlotEntry>], ignore_mask: u128,
) -> (usize, usize) {
    const_assert!(MAX_QIDS <= u128::BITS);
    active.snapshot().iter()
        .filter(|&idx| (ignore_mask & (1u128 << idx)) == 0)
        .filter_map(|idx| slots.get(idx).and_then(Option::as_ref))
        .map(|ent| ent.slot.in_flight()).filter(|&n| n > 0)
        .fold((0, 0), |(jobs, queues), n| (jobs + n, queues + 1))
}

impl Firmware {
    pub(super) fn handle_msg_irq(&self, is_secondary: bool, ep: u8, msg: u64) -> bool {
        if ep != regs::EP_FIRMWARE {
            return false;
        }
        if self.spec.is_tier3() {
            self.tier3_recheck_step.store(0, Ordering::Relaxed);
            self.tier3_epilogue_tries.store(0, Ordering::Relaxed);
            let state = {
                let guard = self.tier3.lock();
                guard.as_ref().map(|rt| {
                    let (_saw_notif, needs_work) = rt.drain_event_notifications_hardirq();
                    let (cs, c_ep) = rt.completed_compute_stamps();
                    let (rs, r_ep) = rt.completed_render_stamp();
                    let due = rt.recheck_due();
                    let telem = rt.telemetry_rings_need_drain();
                    (needs_work, cs, c_ep, rs, r_ep, due, telem)
                })
            };
            let mut queue_ev = true;
            if let Some((needs_work, cs, c_ep, rs, r_ep, due, telem)) = state {
                let _ = self.retire_tier3_slots_values(cs, rs);
                if due && (c_ep || r_ep) {
                    shim::hrtimer_arm(
                        load_ptr(&self.tier3_recheck_timer),
                        crate::v27_2_rt::TIER3_EPILOGUE_RECHECK_NS,
                    );
                } else if due {
                    shim::hrtimer_arm(
                        load_ptr(&self.tier3_recheck_timer),
                        crate::v27_2_rt::TIER3_RECHECK_STEPS_NS[0],
                    );
                }
                queue_ev = needs_work || telem || !self.tier3_parked.is_empty();
            }
            if queue_ev {
                let w = self.tier3_event_work.load(Ordering::Acquire) as usize
                    as *mut shim::WorkCtx;
                let _ = shim::work_queue(w);
            }
            return true;
        }
        if (msg >> 48) == regs::RTKIT_MSG_INITDATA_ACK {
            self.init_acked.store(true, Ordering::Release);
            return true;
        }
        if msg == regs::RTKIT_MSG_EVENTS {
            shim::trace_irq(0, is_secondary, ep, msg);
            if self.spec.is_classic() {
                self.drain_event_ring_hardirq(is_secondary);
            } else { self.drain_events_hardirq(); }
            shim::trace_irq(1, is_secondary, ep, msg);
            return true;
        }
        false
    }

    pub(super) fn drain_events_hardirq(&self) {
        if self.sksm_parked.load(Ordering::Acquire) { return; }
        {
            let _guard = self.event_lock.lock();
            if self.sksm_parked.load(Ordering::Acquire) { return; }
            let mut retired_mask = self.drain_one_event_ring_locked(false);
            if self.sec_event_state_ptr.load(Ordering::Acquire) != 0 {
                retired_mask |= self.drain_one_event_ring_locked(true);
            }
            if !self.spec.is_classic() { self.retire_ready_sksm_slots_locked(retired_mask); }
        }
        self.finish_event_pass_hardirq();
    }

    #[inline]
    pub(crate) fn note_slot_active(&self, ev: u32) {
        self.active_slots.set(ev);
    }

    #[inline]
    pub(crate) fn clear_slot_if_idle(&self, ev: u32, slot: &StampSlot) {
        let _ = self.active_slots.clear_if_idle(ev, || slot.in_flight());
    }

    #[inline]
    pub(super) fn any_active_in_flight_locked_except(
        &self, slots: &[Option<SlotEntry>; MAX_QIDS as usize], ignore_mask: u128,
    ) -> bool {
        any_active_slot_in_flight_except(
            &self.active_slots,
            slots.as_slice(),
            ignore_mask,
            |ev, slot| self.clear_slot_if_idle(ev, slot),
        )
    }

    #[inline]
    pub(super) fn any_active_in_flight_locked(
        &self, slots: &[Option<SlotEntry>; MAX_QIDS as usize],
    ) -> bool {
        self.any_active_in_flight_locked_except(slots, 0)
    }

    #[inline]
    fn any_render_in_flight_locked(&self, slots: &[Option<SlotEntry>; MAX_QIDS as usize]) -> bool {
        for idx in self.active_slots.snapshot().iter() {
            if !is_sksm_render_qid(idx as u32) {
                continue;
            }
            let Some(ent) = slots[idx].as_ref() else {
                self.active_slots.clear(idx as u32);
                continue;
            };
            if ent.slot.in_flight() > 0 {
                return true;
            }
            self.clear_slot_if_idle(idx as u32, &ent.slot);
        }
        false
    }

    #[inline]
    pub(super) fn idle_fl_slot_retired_locked(
        &self, slots: &[Option<SlotEntry>; MAX_QIDS as usize], entry: &IdleFlEntry,
    ) -> bool {
        if self.active_slots.is_set(entry.fs_qid) {
            return false;
        }
        let Some(ent) = slots.get(entry.fs_qid as usize).and_then(Option::as_ref) else {
            return false;
        };
        ent.slot.in_flight() == 0
            && idle_fl_entry_retired(
                ent.slot.retired_lockless(),
                ent.slot.settled_unfinished(entry.stamp),
                entry.stamp,
                self.reset_generation(),
                entry.rgen,
            )
    }

    #[inline]
    fn maybe_queue_idle_fl_locked(&self, slots: &[Option<SlotEntry>; MAX_QIDS as usize]) -> bool {
        if !sksm_idle_render_freelist_release(self.spec)
            || self.is_classic_recovering()
            || self.any_render_in_flight_locked(slots)
        {
            return false;
        }
        self.idle_fl.lock().queue_armed_if(|entry| self.idle_fl_slot_retired_locked(slots, entry))
    }

    #[inline(never)]
    fn retire_ready_sksm_slots_locked(&self, skip_mask: u128) {
        const_assert!(MAX_QIDS <= u128::BITS);
        let active = self.active_slots.snapshot_without_u128(skip_mask);
        if active.is_empty() { return; }
        let has_ready = {
            let slots = self.slots.lock();
            active.iter().any(|idx| {
                let Some(ent) = slots[idx].as_ref() else {
                    self.active_slots.clear(idx as u32);
                    return false;
                };
                if ent.slot.in_flight() == 0 {
                    self.clear_slot_if_idle(idx as u32, &ent.slot);
                    return false;
                }
                let hw_stamp = Self::completion_stamp(ent);
                let delta = (hw_stamp as u32).wrapping_sub(ent.slot.retired_lockless() as u32)
                    & 0x00ff_ffff;
                delta != 0 && delta < 0x0080_0000
            })
        };
        if !has_ready { return; }
        self.fold_compute_records(&[0; 4]);
        let gpu_ts = shim::timer_counter();
        let now_ns = crate::fence::now_ns();
        let mut remaining = self.active_slots.snapshot_without_u128(skip_mask).to_u128();
        let mut retry = MAX_QIDS;
        let mut render_retired = false;
        let mut retired = 0u32;
        let mut drained = false;
        let mut clpc_seq = 0u64;
        let mut queue_idle_fl = false;
        let mut batch = crate::fence::SignalBatch::new();
        while remaining != 0 {
            {
                let slots = self.slots.lock();
                let mut iter_bits = remaining;
                while iter_bits != 0 {
                    let ev = iter_bits.trailing_zeros();
                    iter_bits &= iter_bits - 1;
                    let idx = ev as usize;
                    let Some(ent) = slots[idx].as_ref() else {
                        self.active_slots.clear(ev);
                        remaining &= !(1u128 << ev);
                        continue;
                    };
                    // A retry may still have held QoS owners after the last fence.
                    if ev != retry && ent.slot.in_flight() == 0 {
                        self.clear_slot_if_idle(ev, &ent.slot);
                        remaining &= !(1u128 << ev);
                        continue;
                    }
                    let hw_stamp = Self::completion_stamp(ent);
                    let delta = (hw_stamp as u32).wrapping_sub(ent.slot.retired_lockless() as u32)
                        & 0x00ff_ffff;
                    if ev != retry && (delta == 0 || delta >= 0x0080_0000) {
                        remaining &= !(1u128 << ev);
                        continue;
                    }
                    let asid = ent.asid;
                    let ultra_light = self.clpc_is_ultra_light();
                    let (r, more) = ent.slot.retire_hardirq_into(
                        hw_stamp, gpu_ts, &mut batch, |start, end, measured| {
                            self.feed.note_pass_tier(
                                asid, start, end, now_ns, measured, ultra_light,
                            );
                        },
                    );
                    retired = retired.saturating_add(r);
                    if r != 0 && is_sksm_render_qid(ev) { render_retired = true; }
                    if more {
                        // The stamp already advanced, but some entries still need signalling.
                        // Flush before retrying this slot, even if the next stamp is unchanged.
                        retry = ev;
                        break;
                    }
                    if ent.slot.in_flight() == 0 {
                        self.clear_slot_if_idle(ev, &ent.slot);
                    }
                    remaining &= !(1u128 << ev);
                    if batch.is_full() {
                        break;
                    }
                }
                if remaining == 0 {
                    if retired != 0 {
                        clpc_seq = self.clpc_poke_seq();
                        drained = !self.any_active_in_flight_locked(&slots);
                    }
                    queue_idle_fl = render_retired && self.maybe_queue_idle_fl_locked(&slots);
                }
            }
            batch.flush();
        }
        if drained {
            self.maybe_clear_pmp_gpu_busy();
            self.sksm_clpc_busy_drained(clpc_seq);
        }
        if retired != 0 {
            self.sksm_last_retire_ns.fetch_max(now_ns, Ordering::Release);
            self.note_m5_busy();
        }
        if queue_idle_fl { queue_work(&self.sksm_event_work); }
    }

    fn drain_event_ring_hardirq(&self, is_secondary: bool) { {
            let _guard = self.event_lock.lock();
            if self.sksm_parked.load(Ordering::Acquire) { return; }
            let _ = self.drain_one_event_ring_locked(is_secondary);
        }
        self.finish_event_pass_hardirq();
    }

    fn drain_one_event_ring_locked(&self, is_secondary: bool) -> u128 {
        const_assert!(MAX_QIDS <= u128::BITS);
        let (st, ring) = if is_secondary {
            (
                load_ptr::<FwRingState>(&self.sec_event_state_ptr),
                load_ptr::<FwEventRecord>(&self.sec_event_ring_ptr),
            )
        } else {
            (
                load_ptr::<FwRingState>(&self.event_state_ptr),
                load_ptr::<FwEventRecord>(&self.event_ring_ptr),
            )
        };
        if st.is_null() || ring.is_null() { return 0; }
        let classic = self.spec.is_classic();
        let mut retired_mask = 0u128;
        let mut saw_stamp_event = false;
        // SAFETY: `st` and `ring` are valid device-lifetime 256-slot event rings.
        unsafe {
            let mut cons = u32::from_le(core::ptr::read_volatile(&raw const (*st).consumer));
            let mut prod = u32::from_le(core::ptr::read_volatile(&raw const (*st).producer));
            shim::dsb_ld();
            let mut gpu_ts = shim::timer_counter();
            let mut processed = 0u32;
            loop {
                let batch_start = cons;
                while cons != prod && processed < 256 {
                    let idx = (cons & 0xff) as usize;
                    let Some((tag, words)) = take_event(
                        ring.add(idx), &raw mut (*st).consumer, &mut cons, classic,
                        |req| self.sksm_tvb_queue.lock().enqueue(req),
                    ) else {
                        processed = 256;
                        break;
                    };
                    if tag == abi::EVENT_TAG_STAMP {
                        let [w0, w1, w2, w3, ..] = words;
                        let events = [w0, w1, w2, w3];
                        self.fold_compute_records(&events);
                        let mask = self.aux_slot_aliases.resolve_mask(
                            Self::event_mask_to_u128(events),
                        );
                        if mask != 0 {
                            saw_stamp_event = true;
                            retired_mask |= self.retire_events_hardirq(mask, gpu_ts);
                        }
                    } else if !classic && tag == abi::EVENT_TAG_TVB_GROW {
                        queue_work(&self.sksm_event_work);
                    } else if !classic && tag == abi::EVENT_TAG_CTX_KILLED {
                        let [w0, w1, w2, w3, ..] = words;
                        let c0 = u64::from(w0) | (u64::from(w1) << 32);
                        let c1 = u64::from(w2) | (u64::from(w3) << 32);
                        {
                            let mut kc = self.killed_cookies.lock();
                            for c in [c0, c1] {
                                if c != 0 {
                                    let idx = kc.head & 63;
                                    kc.ring[idx] = c;
                                    kc.head = kc.head.wrapping_add(1);
                                }
                            }
                        }
                        queue_work(&self.sksm_event_work);
                    } else if !classic && tag == abi::EVENT_TAG_FAULT {
                        self.sksm_event7_hardirq(&words, gpu_ts);
                    } else if tag == abi::EVENT_TAG_RESTART {
                        let [w0, w1, w2, w3, ..] = words;
                        // Holding PMGR automatic PM off takes a mutex and waits for the domain,
                        // so under `AutoPmHold` the recovery worker reads the registers.
                        let (finfo, faddr, fault_conflict) = match self.spec.powered_access() {
                            PoweredAccess::Direct => self.classic_read_fault_regs(),
                            PoweredAccess::HandoffByte(offset) => self
                                .uat
                                .while_gpu_powered(offset, || self.classic_read_fault_regs())
                                .unwrap_or((0, 0, false)),
                            PoweredAccess::AutoPmHold => {
                                self.classic_fault_read_deferred.store(true, Ordering::Release);
                                (0, 0, false)
                            }
                        };
                        if let Some(dev) = self.dev().filter(|_| self.allow_fw_event_log()) {
                            if fault_conflict {
                                dev_warn!(dev,
                                    "fw event tag={} w=[{:#x},{:#x},{:#x},{:#x}] conflicting fault bank contexts; ignoring fault ASID\n",
                                    tag, w0, w1, w2, w3,
                                );
                            } else {
                                dev_warn!(dev,
                                    "fw event tag={} w=[{:#x},{:#x},{:#x},{:#x}] fault_info={:#x} fault_addr={:#x}\n",
                                    tag, w0, w1, w2, w3, finfo, faddr,
                                );
                            }
                        }
                        self.fault_count.fetch_add(1, Ordering::Relaxed);
                        self.classic_last_fault_info.store(finfo, Ordering::Release);
                        self.classic_last_fault_addr.store(faddr, Ordering::Release);
                        let blamed_qid = restart_blamed_qid(w2);
                        let (blamed_gen, fault_gen) = {
                            let slots = self.slots.lock();
                            let blamed = slots.iter().enumerate()
                                .filter_map(|(q, e)| e.as_ref().map(|e| (q, e)))
                                .find(|(q, e)| {
                                    blamed_qid >= 0 && (*q as u32 == w2 || e.aux_qid == w2)
                                })
                                .map_or(0, |(_, e)| e.reg_gen);
                            (blamed, self.slot_reg_gen.load(Ordering::Relaxed))
                        };
                        self.classic_last_blamed_gen.store(blamed_gen, Ordering::Release);
                        self.classic_last_fault_gen.store(fault_gen, Ordering::Release);
                        self.classic_last_blamed_qid.store(blamed_qid, Ordering::Release);
                        queue_work(&self.classic_recovery_work);
                    } else {
                        if let Some(dev) = self.dev()
                            .filter(|_| classic || self.allow_fw_event_log())
                        {
                            let w = words;
                            dev_warn!(dev,
                                "fw event tag={} w=[{:#x} {:#x} {:#x} {:#x} {:#x} {:#x} {:#x} {:#x} {:#x} {:#x} {:#x} {:#x} {:#x} {:#x} {:#x} {:#x} {:#x}]\n",
                                tag, w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7], w[8], w[9],
                                w[10], w[11], w[12], w[13], w[14], w[15], w[16],
                            );
                        }
                        if classic { self.fail_stop("unexpected firmware event"); }
                    }
                    processed += 1;
                }
                if classic && cons != batch_start {
                    core::ptr::write_volatile(&raw mut (*st).consumer, cons.to_le());
                    shim::dsb_sy();
                }
                if processed >= 256 { break; }
                prod = u32::from_le(core::ptr::read_volatile(&raw const (*st).producer));
                if prod == cons { break; }
                shim::dsb_ld();
                gpu_ts = shim::timer_counter();
            }
        }
        if saw_stamp_event {
            self.note_m5_busy();
        }
        retired_mask
    }

    fn finish_event_pass_hardirq(&self) {
        const REPORT_DRAIN_NS: u64 = 20_000_000;
        let now_ns = crate::fence::now_ns();
        let last_drain = self.last_report_drain_ns.load(Ordering::Relaxed);
        if (last_drain == 0 || now_ns.saturating_sub(last_drain) >= REPORT_DRAIN_NS)
            && !self.stats_draining.swap(true, Ordering::Acquire) {
            self.last_report_drain_ns.store(now_ns, Ordering::Relaxed);
            for ptr in [&self.trace_state_ptr, &self.sec_trace_state_ptr] {
                let st = load_ptr::<FwRingState>(ptr);
                if !st.is_null() {
                    // SAFETY: published trace ring state is a device-lifetime `FwRingState`.
                    unsafe { self.drain_trace_ring(st) };
                }
            }
            for (role, ptr) in self.stats_states().enumerate() {
                let st = load_ptr::<FwRingState>(ptr);
                if !st.is_null() {
                    // SAFETY: a published stats ring state is a valid device-lifetime
                    // `FwRingState`, followed by its ring (`stats_ring_offset()`).
                    unsafe { self.drain_stats_ring(st, role, now_ns) };
                }
            }
            self.stats_draining.store(false, Ordering::Release);
        }
        self.progress.notify();
        self.sweep_quarantine_soon();
        self.maybe_queue_feed_work();
    }

    fn maybe_queue_feed_work(&self) {
        let mut queue = self.feed.take_pending();
        if !queue {
            if let Some(rx_min) = self.spec.gpu_bound_rx_util_min {
                let now = crate::fence::now_ns();
                let want_rx = if self.feed.gpu_bound(now) { rx_min } else { -1 };
                if self.rx_util_applied.load(Ordering::Relaxed) != want_rx { queue = true; }
            }
        }
        if queue {
            let w = load_ptr::<shim::WorkCtx>(&self.feed_work);
            let _ = shim::work_queue(w);
        }
    }

    fn sync_g17p_rx_util_min(&self, now_ns: u64) {
        let Some(rx_min) = self.spec.gpu_bound_rx_util_min else { return; };
        let want = if self.feed.gpu_bound(now_ns) { rx_min } else { -1 };
        if self.rx_util_applied.load(Ordering::Relaxed) == want { return; }
        if let Some(rtk) = self.acquire_rtk_pri() {
            if shim::rtkit_set_rx_util_min(rtk.ptr, want) == 0 {
                self.rx_util_applied.store(want, Ordering::Relaxed);
            }
        }
    }

    pub(super) fn run_feed_work(&self) {
        const POLL_MS: i64 = 2;
        let qos = load_ptr::<shim::FeedQosCtx>(&self.feed_qos);
        loop {
            let now = crate::fence::now_ns();
            if self.feed.wanted(now) {
                let _ = shim::feed_qos_apply(qos, true);
                self.sync_g17p_rx_util_min(now);
                fsleep(Delta::from_millis(POLL_MS));
                continue;
            }
            let _ = shim::feed_qos_apply(qos, false);
            self.feed.active.store(false, Ordering::SeqCst);
            let now2 = crate::fence::now_ns();
            if self.feed.wanted(now2) && !self.feed.active.swap(true, Ordering::AcqRel) {
                continue;
            }
            self.sync_g17p_rx_util_min(now2);
            return;
        }
    }

    pub(crate) fn backlog_util_min(&self) -> u32 { self.backlog_util_min }

    pub(crate) fn backlog_pool(&self) -> &Arc<shim::BacklogPool> {
        &self.backlog_pool
    }

    pub(crate) fn syncobj_wait_hint(&self) -> Option<(u32, u32)> {
        if !cfg!(CONFIG_UCLAMP_TASK) { return None; }
        let now = crate::fence::now_ns();
        Some((
            self.wait_util_min,
            syncobj_wait_hint_ms(self.feed.wanted(now), self.feed.bound(now)),
        ))
    }

    pub(super) fn sweep_quarantine_soon(&self) {
        if self.sksm_quarantine_waiting.sweep_due() { queue_work(&self.sksm_event_work); }
        if self.classic_quarantine_waiting.sweep_due() { queue_work(&self.classic_reclaim_work); }
    }

    pub(crate) fn request_event_pass(&self) {
        let w: *mut shim::WorkCtx = load_ptr(&self.event_pass_work);
        if !w.is_null() { let _ = shim::work_queue(w); }
    }

    pub(crate) fn progress_observe(&self) -> u64 { self.progress.observe() }

    pub(crate) fn progress_wait(&self, observed: u64, slice_ns: u64) -> Result<Option<Fence>> {
        self.progress.wait(observed, slice_ns)
    }

    pub(crate) fn progress_notify(&self) { self.progress.notify(); }

    fn sksm_event7_hardirq(&self, words: &[u32; 17], gpu_ts: u64) {
        self.fault_count.fetch_add(1, Ordering::Relaxed);
        let first = !self.event7_logged.swap(true, Ordering::AcqRel);
        if first || self.allow_fw_event_log() {
            if let Some(dev) = self.dev() {
                let w = words;
                dev_warn!(dev,
                    "fw event 7 w=[{:#x} {:#x} {:#x} {:#x} {:#x} {:#x} {:#x} {:#x} {:#x} {:#x} {:#x} {:#x} {:#x} {:#x} {:#x} {:#x} {:#x}]\n",
                    w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7], w[8], w[9], w[10], w[11],
                    w[12], w[13], w[14], w[15], w[16],
                );
            }
        }
        let (qid, stamp, engine) = match abi::decode_sksm_event7(
            words, self.spec.is_m5_family() || self.spec.is_sksm_v26b123(),
        ) {
            abi::SksmEvent7::ComputeFault { qid, stamp } => (qid, stamp, None),
            abi::SksmEvent7::ChannelError {
                engine, qid, stamp, ..
            } => (qid, stamp, Some(engine)),
            abi::SksmEvent7::Unknown => return,
        };
        let compute = (SKSM_COMP_QID_BASE..SKSM_COMP_QID_BASE + SKSM_COMP_GRAPH_SLOTS as u32)
            .contains(&qid) && engine.is_none_or(|e| e == abi::ENGINE_COMPUTE);
        if compute {
            let slots = self.slots.lock();
            if let Some(ent) = slots[qid as usize].as_ref() {
                ent.slot.note_compute_fault(stamp);
                // SAFETY: as in `retire_qid_hardirq`.
                let hw_stamp = unsafe { Self::read_user_stamp(ent) };
                ent.slot.retire_hardirq(hw_stamp, gpu_ts);
                if ent.slot.fail_entry(u64::from(stamp / 0x100), EIO) {
                    ent.slot.note_fault_hardirq(
                        kernel::uapi::drm_aurora_vm_status_code_DRM_AURORA_VM_STATUS_FAULT,
                    );
                    for o in slots.iter().flatten().filter(|o| o.asid == ent.asid) {
                        o.slot.kick_worker();
                    }
                }
            }
            drop(slots);
            self.maybe_clear_pmp_gpu_busy();
        }
        let Some(engine) = engine else { return; };
        let queue_va = self.sksm_queue_va[qid as usize].load(Ordering::Acquire);
        if queue_va == 0 { return; }
        let ack = ChannelAck { engine, queue_va, stamp };
        {
            let mut q = self.channel_acks.lock();
            let mut i = q.tail;
            while i != q.head {
                if q.ring[i].ack == ack { return; }
                i = (i + 1) % q.ring.len();
            }
            let next = (q.head + 1) % q.ring.len();
            if next == q.tail {
                q.overflow[qid as usize] =
                    (1u64 << 63) | (u64::from(engine) << 32) | u64::from(stamp);
            } else {
                let h = q.head;
                q.ring[h] = ChannelAckEntry { ack, qid, cursor: None, refused: false };
                q.head = next;
            }
        }
        queue_work(&self.sksm_event_work);
    }

    pub(crate) fn allow_fw_event_log(&self) -> bool {
        let now = shim::timer_counter();
        let interval = (shim::timer_freq() / 5).max(1); /* ~200 ms refill */
        let prev = self.fw_event_log_last_tick.load(Ordering::Relaxed);
        if now.wrapping_sub(prev) >= interval {
            if self.fw_event_log_last_tick
                .compare_exchange(prev, now, Ordering::Relaxed, Ordering::Relaxed).is_ok() {
                self.fw_event_log_budget.store(15, Ordering::Relaxed);
                return true;
            }
        }
        let mut cur = self.fw_event_log_budget.load(Ordering::Relaxed);
        while cur > 0 {
            match self.fw_event_log_budget.compare_exchange_weak(
                cur, cur - 1, Ordering::Relaxed, Ordering::Relaxed,
            ) {
                Ok(_) => return true,
                Err(next) => cur = next,
            }
        }
        false
    }

    fn completion_stamp(ent: &SlotEntry) -> u64 {
        let fs = ent.user_stamp_cpu as *mut u8;
        let ta = ent.watch.as_ref().map_or(0, |w| w.tiling_stamp_cpu);
        if ta == 0 {
            // SAFETY: the slots lock pins the registered cell.
            return unsafe { Self::read_user_stamp(ent) };
        }
        // SAFETY: both aligned WC cells live until unregister under the same lock.
        let (fs, ta) = unsafe {
            (
                u32::from_le(core::ptr::read_volatile(fs.cast::<u32>())),
                u32::from_le(core::ptr::read_volatile(ta as *const u32)),
            )
        };
        crate::fence::m5_render_stamp(ta, fs, ent.slot.retired_lockless())
    }

    /// # Safety
    /// The registration must still pin its stamp cell.
    pub(super) unsafe fn read_user_stamp(ent: &SlotEntry) -> u64 {
        let p = ent.user_stamp_cpu as *mut u8;
        // SAFETY: the caller guarantees `p` is a live `user_stamp` cell.
        let raw = u32::from_le(unsafe { core::ptr::read_volatile(p.cast::<u32>()) });
        if ent.m5_compute {
            crate::fence::m5_compute_stamp(raw, ent.slot.retired_lockless())
        } else { u64::from(raw / 0x100) }
    }

    fn fold_compute_records(&self, events: &[u32; 4]) {
        let ring = load_ptr::<u8>(&self.comp_records_cpu);
        if ring.is_null() { return; }
        let mut scan = self.comp_scan.lock();
        if scan.seen.len() != COMP_RECORDS { return; }
        let slots = self.slots.lock();
        core::sync::atomic::fence(Ordering::Acquire);
        scan.fold_step(
            |at| Self::compute_record(ring, at),
            |control, start, end| Self::hand_compute_record(&slots[..], control, start, end),
        );
        let missing = events.iter().enumerate().any(|(w, &mask)| {
            (0..32).filter(|b| mask & (1 << b) != 0).any(|b| {
                slots.get(w * 32 + b).and_then(Option::as_ref).is_some_and(|ent| {
                        // SAFETY: as in `retire_qid_hardirq`.
                        let hw = unsafe { Self::read_user_stamp(ent) };
                        ent.slot.awaits_compute_record(hw)
                    })
            })
        });
        let now = shim::timer_counter();
        if !missing || now.wrapping_sub(scan.resynced_at) < shim::timer_freq() / 10 { return; }
        scan.resynced_at = now;
        core::sync::atomic::fence(Ordering::Acquire);
        scan.resync(
            |at| Self::compute_record(ring, at),
            |control, start, end| Self::hand_compute_record(&slots[..], control, start, end),
        );
    }

    fn compute_record(ring: *mut u8, at: usize) -> (u64, u64, u64) {
        // SAFETY: `at < COMP_RECORDS`; the ring is a device-lifetime object of `COMP_RECORDS`
        // records.
        let rec = unsafe { ring.add(at * COMP_RECORD_BYTES) };
        // SAFETY: `word < 8` of the record above.
        let read = |word: usize| unsafe {
            u64::from_le(core::ptr::read_volatile(rec.cast::<u64>().add(word)))
        };
        (read(0), read(2) & COMP_TIME_MASK, read(5) & COMP_TIME_MASK)
    }

    fn hand_compute_record(slots: &[Option<SlotEntry>], control: u64, start: u64, end: u64) {
        let (qid, kick) = decode_compute_record_control(control);
        if let Some(ent) = slots.get(qid).and_then(Option::as_ref) {
            ent.slot.note_compute_record(kick, start, end);
        }
    }

    #[inline]
    fn event_mask_to_u128(events: [u32; 4]) -> u128 {
        const_assert!(MAX_QIDS <= u128::BITS);
        let raw = u128::from(events[0])
            | (u128::from(events[1]) << 32)
            | (u128::from(events[2]) << 64)
            | (u128::from(events[3]) << 96);
        if MAX_QIDS >= u128::BITS {
            raw
        } else {
            raw & ((1u128 << MAX_QIDS) - 1)
        }
    }

    #[inline(never)]
    fn retire_events_hardirq(&self, mut remaining: u128, gpu_ts: u64) -> u128 {
        let now_ns = crate::fence::now_ns();
        let classic = self.spec.is_classic();
        let mut retired_mask = 0u128;
        let mut any_retired = false;
        let mut render_retired = false;
        let mut drained = false;
        let mut clpc_seq = 0u64;
        let mut queue_idle_fl = false;
        let mut batch = crate::fence::SignalBatch::new();
        while remaining != 0 {
            let mut classic_events: [(u32, usize); 8] = [(0, 0); 8];
            let mut classic_n = 0usize;
            {
                let slots = self.slots.lock();
                let mut iter_bits = remaining;
                while iter_bits != 0 {
                    let ev = iter_bits.trailing_zeros();
                    iter_bits &= iter_bits - 1;
                    let mut more = false;
                    if let Some(ent) = slots[ev as usize].as_ref() {
                        let hw_stamp = Self::completion_stamp(ent);
                        let asid = ent.asid;
                        let ultra_light = self.clpc_is_ultra_light();
                        let (retired, slot_more) = ent.slot.retire_hardirq_into(
                            hw_stamp, gpu_ts, &mut batch, |start, end, measured| {
                                self.feed.note_pass_tier(
                                    asid, start, end, now_ns, measured, ultra_light,
                                );
                            },
                        );
                        more = slot_more;
                        if retired != 0 {
                            any_retired = true;
                            retired_mask |= 1u128 << ev;
                            if is_sksm_render_qid(ev) {
                                render_retired = true;
                            }
                        }
                        if !more {
                            let left = ent.slot.in_flight();
                            if left == 0 {
                                self.clear_slot_if_idle(ev, &ent.slot);
                            }
                            if classic && (retired_mask & (1u128 << ev)) != 0 {
                                classic_events[classic_n] = (ev, left);
                                classic_n += 1;
                            }
                        }
                    }
                    if !more {
                        remaining &= !(1u128 << ev);
                    }
                    if batch.is_full() || (classic && classic_n == classic_events.len()) {
                        break;
                    }
                }
                if remaining == 0 {
                    if self.spec.is_classic_or_tier3() || any_retired {
                        if any_retired {
                            clpc_seq = self.clpc_poke_seq();
                        }
                        drained = !self.any_active_in_flight_locked(&slots);
                    }
                    queue_idle_fl = render_retired && self.maybe_queue_idle_fl_locked(&slots);
                }
            }
            batch.flush();
            if classic && classic_n != 0 {
                for &(ev, left) in &classic_events[..classic_n] {
                    self.flush_classic_tx_if_event(ev, left);
                }
                self.classic_wake_next_waiter();
            }
        }
        if !classic && any_retired {
            self.sksm_last_retire_ns.fetch_max(now_ns, Ordering::Release);
        }
        if drained {
            if classic { self.classic_power_drained(); }
            self.maybe_clear_pmp_gpu_busy();
            self.sksm_clpc_busy_drained(clpc_seq);
        }
        if queue_idle_fl { queue_work(&self.sksm_event_work); }
        retired_mask
    }

    pub(super) fn any_work_in_flight(&self) -> bool {
        self.any_work_in_flight_except(0)
    }

    pub(super) fn any_work_in_flight_except(&self, ignore_mask: u128) -> bool {
        let slots = self.slots.lock();
        self.any_active_in_flight_locked_except(&slots, ignore_mask)
    }
}
