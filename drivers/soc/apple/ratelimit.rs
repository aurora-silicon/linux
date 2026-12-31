// SPDX-License-Identifier: GPL-2.0-only OR MIT
// Copyright 2026 Ryan Murray

//! Rate-limited kernel log messages for request paths.
//!
//! Anyone who can open a SEP character device can make the driver refuse a
//! request as often as it likes, so a message printed per request must not
//! reach the log unbounded. Each call site of these macros has its own state
//! and reports how many messages it dropped when it prints again.
//!
//! - `dev_*_ratelimited!` behave like the C `dev_warn_ratelimited()` family:
//!   [`BURST`] messages per [`INTERVAL_NS`]. Use them for driver, firmware and
//!   transport failures. Without a device, use the `kernel` crate's
//!   `pr_*_ratelimited!`.
//! - `dev_info_refusal!` prints one message per [`REFUSAL_INTERVAL_NS`] at
//!   info level. Use it for an expected refusal of something the caller
//!   supplied (a record, a sealed blob, a password, a locked bag).

use core::sync::atomic::{
    AtomicU32, AtomicU64,
    Ordering::{AcqRel, Acquire, Relaxed, Release},
};

/// Window length of `*_ratelimited!`, as `DEFAULT_RATELIMIT_INTERVAL` (5 s).
pub(crate) const INTERVAL_NS: u64 = 5_000_000_000;
/// Messages per window of `*_ratelimited!`, as `DEFAULT_RATELIMIT_BURST`.
pub(crate) const BURST: u32 = 10;
/// Window length of `dev_info_refusal!`: one message per reason per minute.
pub(crate) const REFUSAL_INTERVAL_NS: u64 = 60_000_000_000;

const fn pack_state(seq: u32, printed: u32) -> u64 {
    ((seq as u64) << 32) | (printed as u64)
}

const fn unpack_state(state: u64) -> (u32, u32) {
    ((state >> 32) as u32, state as u32)
}

const fn next_even_seq(odd: u32) -> u32 {
    let next = odd.wrapping_add(1);
    if next == 0 {
        2
    } else {
        next
    }
}

/// Per-call-site state. Lock-free and IRQ/preemption-safe: the window sequence
/// and in-window print count are packed in one 64-bit word so a window opener
/// atomically reserves slot 0 and late callers from an earlier window cannot
/// clobber a newer window.
pub(crate) struct RateLimit {
    interval_ns: u64,
    burst: u32,
    /// Packed `(seq << 32) | printed`.
    /// - `seq == 0`: no window has started yet (`printed == 0`).
    /// - even `seq != 0`: active window; `printed` is in `1..=burst`.
    /// - odd `seq`: one caller is rotating the window and updating `begin` /
    ///   `missed` before publishing `(next_even_seq(seq), 1)`.
    state: AtomicU64,
    /// Start timestamp (`now_ns`) of the current window (valid for even `seq != 0`).
    begin: AtomicU64,
    /// Saturating count of dropped messages waiting to be reported on the next
    /// window rotation.
    missed: AtomicU32,
}

/// What a call site does with one message.
#[derive(Debug, PartialEq, Eq, Clone, Copy)]
pub(crate) enum Verdict {
    /// Print it; the number is how many were dropped since the last print.
    Print(u32),
    /// Drop it.
    Drop,
}

impl RateLimit {
    pub(crate) const fn new(interval_ns: u64, burst: u32) -> Self {
        Self {
            interval_ns,
            burst,
            state: AtomicU64::new(0),
            begin: AtomicU64::new(0),
            missed: AtomicU32::new(0),
        }
    }

    fn inc_missed(&self) {
        let mut cur = self.missed.load(Relaxed);
        while cur != u32::MAX {
            match self
                .missed
                .compare_exchange_weak(cur, cur + 1, Relaxed, Relaxed)
            {
                Ok(_) => break,
                Err(actual) => cur = actual,
            }
        }
    }

    /// Decide for a message at `now_ns` (any monotonic clock).
    pub(crate) fn check_at(&self, now_ns: u64) -> Verdict {
        if self.burst == 0 {
            self.inc_missed();
            return Verdict::Drop;
        }
        if self.interval_ns == 0 {
            return Verdict::Print(0);
        }

        let mut cur = self.state.load(Acquire);
        loop {
            let (seq, _) = unpack_state(cur);

            // Another caller (possibly interrupted on this CPU) is rotating the
            // window and has already claimed slot 0. Drop and count instead of
            // spinning so logging stays lock-free and safe from any context.
            if seq & 1 != 0 {
                self.inc_missed();
                return Verdict::Drop;
            }

            let expired = if seq == 0 {
                true
            } else {
                // Seqlock validation: `cur` (Acquire) orders `begin` after the
                // writer's `state.store(even, Release)`. `begin.load(Acquire)`
                // paired with `begin.store(..., Release)` orders `cur2` after
                // `begin` so a concurrent rotation cannot expose a newer `begin`
                // while `cur2` still carries `seq`.
                let begin = self.begin.load(Acquire);
                let cur2 = self.state.load(Acquire);
                if unpack_state(cur2).0 != seq {
                    cur = cur2;
                    continue;
                }
                cur = cur2;
                now_ns.saturating_sub(begin) >= self.interval_ns
            };

            let (seq, printed) = unpack_state(cur);

            if expired {
                let odd = seq.wrapping_add(1);
                match self
                    .state
                    .compare_exchange(cur, pack_state(odd, 0), AcqRel, Acquire)
                {
                    Ok(_) => {
                        self.begin.store(now_ns, Release);
                        let dropped = self.missed.swap(0, AcqRel);
                        let next = next_even_seq(odd);
                        self.state.store(pack_state(next, 1), Release);
                        return Verdict::Print(dropped);
                    }
                    Err(actual) => {
                        cur = actual;
                        continue;
                    }
                }
            }

            if printed < self.burst {
                match self.state.compare_exchange(
                    cur,
                    pack_state(seq, printed + 1),
                    Release,
                    Acquire,
                ) {
                    Ok(_) => return Verdict::Print(0),
                    Err(actual) => {
                        cur = actual;
                        continue;
                    }
                }
            }

            self.inc_missed();
            return Verdict::Drop;
        }
    }

    pub(crate) fn check(&self) -> Verdict {
        self.check_at(crate::shim::boottime_ns())
    }
}

/// Shared body of the macros below: `$print` is a `kernel` print macro.
macro_rules! sep_ratelimited {
    ($print:ident, ($($pre:expr),*), $interval:expr, $burst:expr, $($arg:tt)+) => {{
        static RATELIMIT: $crate::ratelimit::RateLimit =
            $crate::ratelimit::RateLimit::new($interval, $burst);
        if let $crate::ratelimit::Verdict::Print(dropped) = RATELIMIT.check() {
            if dropped != 0 {
                ::kernel::$print!($($pre,)* "{} similar messages suppressed\n", dropped);
            }
            ::kernel::$print!($($pre,)* $($arg)+);
        }
    }};
}

macro_rules! sep_default_ratelimited {
    ($print:ident, ($($pre:expr),*), $($arg:tt)+) => {
        sep_ratelimited!(
            $print,
            ($($pre),*),
            $crate::ratelimit::INTERVAL_NS,
            $crate::ratelimit::BURST,
            $($arg)+
        )
    };
}

macro_rules! dev_err_ratelimited {
    ($dev:expr, $($arg:tt)+) => { sep_default_ratelimited!(dev_err, ($dev), $($arg)+) };
}
macro_rules! dev_warn_ratelimited {
    ($dev:expr, $($arg:tt)+) => { sep_default_ratelimited!(dev_warn, ($dev), $($arg)+) };
}
macro_rules! dev_notice_ratelimited {
    ($dev:expr, $($arg:tt)+) => { sep_default_ratelimited!(dev_notice, ($dev), $($arg)+) };
}
macro_rules! dev_info_ratelimited {
    ($dev:expr, $($arg:tt)+) => { sep_default_ratelimited!(dev_info, ($dev), $($arg)+) };
}
macro_rules! dev_info_refusal {
    ($dev:expr, $($arg:tt)+) => {
        sep_ratelimited!(dev_info, ($dev), $crate::ratelimit::REFUSAL_INTERVAL_NS, 1, $($arg)+)
    };
}

#[kernel::macros::kunit_tests(apple_sep_ratelimit)]
mod tests {
    use super::*;
    use kernel::{prelude::GFP_KERNEL, sync::Arc, workqueue::OwnedQueue};

    const S: u64 = 1_000_000_000;

    fn default() -> RateLimit {
        RateLimit::new(INTERVAL_NS, BURST)
    }

    #[test]
    fn burst_then_drop() {
        let rl = default();
        for _ in 0..BURST {
            assert_eq!(rl.check_at(10 * S), Verdict::Print(0));
        }
        for _ in 0..1000 {
            assert_eq!(rl.check_at(10 * S + 1), Verdict::Drop);
        }
    }

    #[test]
    fn next_window_reports_the_drops() {
        let rl = default();
        for _ in 0..BURST + 7 {
            rl.check_at(0);
        }
        assert_eq!(rl.check_at(INTERVAL_NS - 1), Verdict::Drop);
        assert_eq!(rl.check_at(INTERVAL_NS), Verdict::Print(8));
        for _ in 1..BURST {
            assert_eq!(rl.check_at(INTERVAL_NS + 1), Verdict::Print(0));
        }
        assert_eq!(rl.check_at(INTERVAL_NS + 2), Verdict::Drop);
    }

    #[test]
    fn quiet_site_always_prints() {
        let rl = default();
        for i in 0..100 {
            assert_eq!(rl.check_at(i * INTERVAL_NS), Verdict::Print(0));
        }
    }

    #[test]
    fn a_flood_is_bounded() {
        // 100000 refusals over 60 s print at most BURST per window.
        let rl = default();
        let mut printed = 0u32;
        for i in 0..100_000u64 {
            if let Verdict::Print(_) = rl.check_at(i * 600_000) {
                printed += 1;
            }
        }
        assert!(printed <= BURST * (60 / 5 + 1));
        assert!(printed >= BURST);
    }

    #[test]
    fn refusals_print_once_a_minute() {
        let rl = RateLimit::new(REFUSAL_INTERVAL_NS, 1);
        assert_eq!(rl.check_at(5 * S), Verdict::Print(0));
        for i in 1..700u64 {
            assert_eq!(rl.check_at(5 * S + i * 80_000_000), Verdict::Drop);
        }
        assert_eq!(rl.check_at(65 * S), Verdict::Print(699));
    }

    #[test]
    fn zero_burst_always_drops_and_counts_missed() {
        let rl = RateLimit::new(INTERVAL_NS, 0);
        for &t in &[0, 1, INTERVAL_NS, u64::MAX] {
            assert_eq!(rl.check_at(t), Verdict::Drop);
        }
        assert_eq!(rl.missed.load(Relaxed), 4);
        assert_eq!(rl.state.load(Relaxed), 0);

        let rl_zero_both = RateLimit::new(0, 0);
        assert_eq!(rl_zero_both.check_at(0), Verdict::Drop);
        assert_eq!(rl_zero_both.check_at(u64::MAX), Verdict::Drop);
        assert_eq!(rl_zero_both.missed.load(Relaxed), 2);
    }

    #[test]
    fn zero_interval_always_prints() {
        let rl1 = RateLimit::new(0, 1);
        for &t in &[0, 0, 10 * S, u64::MAX, u64::MAX] {
            assert_eq!(rl1.check_at(t), Verdict::Print(0));
        }

        let rl_burst = RateLimit::new(0, BURST);
        for _ in 0..BURST * 3 {
            assert_eq!(rl_burst.check_at(42), Verdict::Print(0));
        }
    }

    #[test]
    fn timestamp_extremes_and_non_monotonic() {
        let rl = RateLimit::new(INTERVAL_NS, 1);
        assert_eq!(rl.check_at(0), Verdict::Print(0));
        assert_eq!(rl.check_at(INTERVAL_NS - 1), Verdict::Drop);
        assert_eq!(rl.check_at(INTERVAL_NS), Verdict::Print(1));

        // Exact boundary at u64::MAX must rotate after INTERVAL_NS without
        // off-by-one saturation.
        let rl_max = RateLimit::new(INTERVAL_NS, 1);
        let start = u64::MAX - INTERVAL_NS;
        assert_eq!(rl_max.check_at(start), Verdict::Print(0));
        assert_eq!(rl_max.check_at(u64::MAX - 1), Verdict::Drop);
        assert_eq!(rl_max.check_at(u64::MAX), Verdict::Print(1));
        assert_eq!(rl_max.check_at(u64::MAX), Verdict::Drop);

        // Non-monotonic (earlier) timestamp stays in the active window.
        let rl_back = RateLimit::new(INTERVAL_NS, 1);
        assert_eq!(rl_back.check_at(10 * S), Verdict::Print(0));
        assert_eq!(rl_back.check_at(5 * S), Verdict::Drop);
        assert_eq!(rl_back.check_at(0), Verdict::Drop);
        assert_eq!(rl_back.check_at(10 * S + INTERVAL_NS), Verdict::Print(2));
    }

    #[test]
    fn missed_counter_saturates_without_wrapping() {
        let rl = RateLimit::new(INTERVAL_NS, 1);
        assert_eq!(rl.check_at(0), Verdict::Print(0));
        rl.missed.store(u32::MAX - 2, Relaxed);
        for _ in 0..5 {
            assert_eq!(rl.check_at(1), Verdict::Drop);
        }
        assert_eq!(rl.missed.load(Relaxed), u32::MAX);
        assert_eq!(rl.check_at(INTERVAL_NS), Verdict::Print(u32::MAX));
        assert_eq!(rl.missed.load(Relaxed), 0);

        let rl_zero = RateLimit::new(INTERVAL_NS, 0);
        rl_zero.missed.store(u32::MAX, Relaxed);
        assert_eq!(rl_zero.check_at(0), Verdict::Drop);
        assert_eq!(rl_zero.missed.load(Relaxed), u32::MAX);
    }

    #[test]
    fn rotation_reserves_slot_zero_and_drops_leave_state_unchanged() {
        let rl = RateLimit::new(INTERVAL_NS, 1);
        assert_eq!(rl.check_at(0), Verdict::Print(0));
        assert_eq!(unpack_state(rl.state.load(Relaxed)), (2, 1));

        for _ in 0..4 {
            assert_eq!(rl.check_at(1), Verdict::Drop);
        }
        assert_eq!(unpack_state(rl.state.load(Relaxed)), (2, 1));

        assert_eq!(rl.check_at(INTERVAL_NS), Verdict::Print(4));
        assert_eq!(unpack_state(rl.state.load(Relaxed)), (4, 1));

        let rl3 = RateLimit::new(INTERVAL_NS, 3);
        assert_eq!(rl3.check_at(0), Verdict::Print(0));
        assert_eq!(unpack_state(rl3.state.load(Relaxed)), (2, 1));
        assert_eq!(rl3.check_at(1), Verdict::Print(0));
        assert_eq!(unpack_state(rl3.state.load(Relaxed)), (2, 2));
        assert_eq!(rl3.check_at(2), Verdict::Print(0));
        assert_eq!(unpack_state(rl3.state.load(Relaxed)), (2, 3));
        assert_eq!(rl3.check_at(3), Verdict::Drop);
        assert_eq!(unpack_state(rl3.state.load(Relaxed)), (2, 3));
    }

    #[test]
    fn odd_seq_in_progress_rotation_drops_without_spinning() {
        let rl = RateLimit::new(INTERVAL_NS, BURST);
        rl.state.store(pack_state(3, 0), Relaxed);
        assert_eq!(rl.check_at(INTERVAL_NS), Verdict::Drop);
        assert_eq!(rl.missed.load(Relaxed), 1);
        assert_eq!(rl.state.load(Relaxed), pack_state(3, 0));
    }

    #[test]
    fn seq_wraparound_skips_uninitialized_sentinel() {
        let rl = RateLimit::new(INTERVAL_NS, 1);
        rl.state.store(pack_state(u32::MAX - 1, 1), Relaxed);
        rl.begin.store(0, Relaxed);
        rl.missed.store(4, Relaxed);

        assert_eq!(rl.check_at(INTERVAL_NS), Verdict::Print(4));
        assert_eq!(unpack_state(rl.state.load(Relaxed)), (2, 1));
        assert_eq!(rl.check_at(INTERVAL_NS + 1), Verdict::Drop);
    }

    #[test]
    fn concurrent_window_rollover_conserves_burst1_drops() {
        struct Shared {
            rl: RateLimit,
            printed: AtomicU64,
            dropped: AtomicU64,
            reported: AtomicU64,
        }

        const WORKERS: usize = 4;
        const STEPS: u64 = 2_000;
        const INTERVAL: u64 = 100;
        const STRIDE: u64 = 10;
        const MAX_WINDOWS: u64 = STEPS / STRIDE;

        let shared = Arc::new(
            Shared {
                rl: RateLimit::new(INTERVAL, 1),
                printed: AtomicU64::new(0),
                dropped: AtomicU64::new(0),
                reported: AtomicU64::new(0),
            },
            GFP_KERNEL,
        )
        .unwrap();

        let wq = OwnedQueue::new_unbound_reclaim(c"sep_rl_b1", false).unwrap();
        for _ in 0..WORKERS {
            let s = shared.clone();
            wq.try_spawn(GFP_KERNEL, move || {
                let mut local_printed = 0u64;
                let mut local_dropped = 0u64;
                let mut local_reported = 0u64;
                for step in 0..STEPS {
                    let t = (step / STRIDE) * INTERVAL + (step % STRIDE);
                    match s.rl.check_at(t) {
                        Verdict::Print(d) => {
                            local_printed += 1;
                            local_reported += d as u64;
                        }
                        Verdict::Drop => {
                            local_dropped += 1;
                        }
                    }
                }
                s.printed.fetch_add(local_printed, Relaxed);
                s.dropped.fetch_add(local_dropped, Relaxed);
                s.reported.fetch_add(local_reported, Relaxed);
            })
            .unwrap();
        }
        wq.drain();

        let printed = shared.printed.load(Acquire);
        let dropped = shared.dropped.load(Acquire);
        let reported = shared.reported.load(Acquire);
        let pending = shared.rl.missed.load(Acquire) as u64;

        assert_eq!(printed + dropped, (WORKERS as u64) * STEPS);
        assert!(printed >= 1 && printed <= MAX_WINDOWS);
        assert_eq!(reported + pending, dropped);

        // A final rollover flushes any remaining pending drops without loss.
        let final_t = (MAX_WINDOWS + 2) * INTERVAL;
        assert_eq!(shared.rl.check_at(final_t), Verdict::Print(pending as u32));
        assert_eq!(shared.rl.missed.load(Acquire), 0);
    }

    #[test]
    fn concurrent_burst_never_exceeds_window_limit() {
        struct Shared {
            rl: RateLimit,
            printed: AtomicU64,
            dropped: AtomicU64,
            reported: AtomicU64,
        }

        const WORKERS: usize = 4;
        const STEPS: u64 = 1_000;
        const BURST_N: u32 = 4;

        // Part 1: all workers hammer a single window simultaneously.
        let single = Arc::new(
            Shared {
                rl: RateLimit::new(INTERVAL_NS, BURST_N),
                printed: AtomicU64::new(0),
                dropped: AtomicU64::new(0),
                reported: AtomicU64::new(0),
            },
            GFP_KERNEL,
        )
        .unwrap();

        let wq = OwnedQueue::new_unbound_reclaim(c"sep_rl_bn", false).unwrap();
        for _ in 0..WORKERS {
            let s = single.clone();
            wq.try_spawn(GFP_KERNEL, move || {
                let mut local_printed = 0u64;
                let mut local_dropped = 0u64;
                let mut local_reported = 0u64;
                for _ in 0..STEPS {
                    match s.rl.check_at(10 * S) {
                        Verdict::Print(d) => {
                            local_printed += 1;
                            local_reported += d as u64;
                        }
                        Verdict::Drop => {
                            local_dropped += 1;
                        }
                    }
                }
                s.printed.fetch_add(local_printed, Relaxed);
                s.dropped.fetch_add(local_dropped, Relaxed);
                s.reported.fetch_add(local_reported, Relaxed);
            })
            .unwrap();
        }
        wq.drain();

        let printed = single.printed.load(Acquire);
        let dropped = single.dropped.load(Acquire);
        let reported = single.reported.load(Acquire);
        let pending = single.rl.missed.load(Acquire) as u64;

        assert_eq!(printed + dropped, (WORKERS as u64) * STEPS);
        assert!(printed >= 1 && printed <= BURST_N as u64);
        assert_eq!(reported, 0);
        assert_eq!(pending, dropped);

        // Part 2: concurrent burst across 100 consecutive windows.
        const INTERVAL: u64 = 100;
        const STRIDE: u64 = 10;
        const MAX_WINDOWS: u64 = STEPS / STRIDE;

        let multi = Arc::new(
            Shared {
                rl: RateLimit::new(INTERVAL, BURST_N),
                printed: AtomicU64::new(0),
                dropped: AtomicU64::new(0),
                reported: AtomicU64::new(0),
            },
            GFP_KERNEL,
        )
        .unwrap();

        for _ in 0..WORKERS {
            let s = multi.clone();
            wq.try_spawn(GFP_KERNEL, move || {
                let mut local_printed = 0u64;
                let mut local_dropped = 0u64;
                let mut local_reported = 0u64;
                for step in 0..STEPS {
                    let t = (step / STRIDE) * INTERVAL + (step % STRIDE);
                    match s.rl.check_at(t) {
                        Verdict::Print(d) => {
                            local_printed += 1;
                            local_reported += d as u64;
                        }
                        Verdict::Drop => {
                            local_dropped += 1;
                        }
                    }
                }
                s.printed.fetch_add(local_printed, Relaxed);
                s.dropped.fetch_add(local_dropped, Relaxed);
                s.reported.fetch_add(local_reported, Relaxed);
            })
            .unwrap();
        }
        wq.drain();

        let printed = multi.printed.load(Acquire);
        let dropped = multi.dropped.load(Acquire);
        let reported = multi.reported.load(Acquire);
        let pending = multi.rl.missed.load(Acquire) as u64;

        assert_eq!(printed + dropped, (WORKERS as u64) * STEPS);
        assert!(printed >= 1 && printed <= MAX_WINDOWS * (BURST_N as u64));
        assert_eq!(reported + pending, dropped);
    }
}
