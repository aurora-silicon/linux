// SPDX-License-Identifier: GPL-2.0-only OR MIT

//! Capacity hint for the blocking syncobj waits of a client that feeds the GPU back to back.
//!
//! A client that submits and then waits for each submission sleeps between its submissions. To
//! schedutil that sleep looks like a light load, so the CPU the client wakes on runs at a low
//! clock while the GPU waits for the next submission. `drm_syncobj_set_wait_hint()` lets the
//! client's blocking waits carry a utilisation floor for a few milliseconds after a submission.
//!
//! The hint is given the way the G16 and G17 backends give it: only after [`STREAK_ON`]
//! submissions that each followed the previous one within [`GAP_NS`], and for [`LINGER_NS`]
//! after the last of them. Each client (DRM file) keeps its own arming state, so paced clients,
//! such as a compositor at 60 or 120 Hz, never arm it, alone or interleaved with each other.
//!
//! The floor is half of the capacity scale, capped at the capacity of the smallest CPU. A floor
//! that fits on every core raises the clock of the core the waiter wakes on and never moves the
//! waiter to another cluster.

use core::sync::atomic::{AtomicU32, AtomicU64, Ordering};
#[cfg(not(test))]
use kernel::time::{ClockId, Monotonic};

/// Half of the CPU capacity scale (0..1024), as for the G17 feed.
const UTIL_MIN: u32 = 512;
/// How long each hint stays valid after a submission.
const HINT_MS: u32 = 8;
/// Longest gap between two submissions that still counts as back to back.
const GAP_NS: u64 = 4_000_000;
/// Back-to-back submissions that arm the hint.
const STREAK_ON: u32 = 8;
/// How long the hint stays armed after the last back-to-back submission.
const LINGER_NS: u64 = 8_000_000;
/// Matches `ASAHI_CLPC_PROFILE_LOW_POWER` in `g17/clpc.h`.
const PROFILE_LOW_POWER: u32 = 1;

#[cfg(not(test))]
extern "C" {
    fn asahi_min_cpu_capacity() -> u32;
    fn asahi_clpc_active_profile() -> u32;
}

/// The arming state of one client's syncobj wait hint.
pub(crate) struct WaitHint {
    /// Monotonic time (ns) of the last successful submission.
    last_ns: AtomicU64,
    /// Consecutive submissions that each followed the previous one within [`GAP_NS`].
    streak: AtomicU32,
    /// Monotonic deadline (ns) until which the hint is given (0: never armed).
    until_ns: AtomicU64,
}

impl WaitHint {
    pub(crate) const fn new() -> Self {
        Self {
            last_ns: AtomicU64::new(0),
            streak: AtomicU32::new(0),
            until_ns: AtomicU64::new(0),
        }
    }

    /// Records a successful submission at `now_ns` and returns the hint
    /// (`util_min`, validity in ms) to give the submitting client, if armed.
    fn note_submit(&self, now_ns: u64, smallest_capacity: u32) -> Option<(u32, u32)> {
        let prev = self.last_ns.fetch_max(now_ns, Ordering::Relaxed);
        // Two threads of one client may observe timestamps slightly out of order: keep `last_ns`
        // monotonic and count submissions within `GAP_NS` of `prev` (in either direction) as back
        // to back without letting a stale delayed thread regress `last_ns`, break a newer burst,
        // or shrink `until_ns`.
        if prev != 0 && prev.abs_diff(now_ns) <= GAP_NS {
            let streak = if self.streak.load(Ordering::Relaxed) >= STREAK_ON {
                STREAK_ON
            } else {
                self.streak
                    .fetch_update(Ordering::Relaxed, Ordering::Relaxed, |s| {
                        Some(s.saturating_add(1).min(STREAK_ON))
                    })
                    .unwrap_or(STREAK_ON)
                    .saturating_add(1)
                    .min(STREAK_ON)
            };
            if streak >= STREAK_ON {
                self.until_ns
                    .fetch_max(now_ns.saturating_add(LINGER_NS), Ordering::Relaxed);
            }
        } else if now_ns >= prev {
            self.streak.store(1, Ordering::Relaxed);
        }
        let until = self.until_ns.load(Ordering::Relaxed);
        if until == 0 || now_ns > until {
            return None;
        }
        let util_min = UTIL_MIN.min(smallest_capacity);
        (util_min > 0).then_some((util_min, HINT_MS))
    }

    /// Records a successful submission under the active platform profile
    /// (`asahi_clpc_active_profile()` encoding): in `low-power` mode the hint
    /// is skipped so waits stay on E-cores.
    fn note_submit_for_profile(
        &self,
        now_ns: u64,
        smallest_capacity: u32,
        profile: u32,
    ) -> Option<(u32, u32)> {
        if profile == PROFILE_LOW_POWER {
            return None;
        }
        self.note_submit(now_ns, smallest_capacity)
    }

    /// Monotonic deadline (ns) until which this client's burst hint is armed
    /// (0 if never armed).
    pub(crate) fn armed_until_ns(&self) -> u64 {
        self.until_ns.load(Ordering::Relaxed)
    }

    /// Records a successful submission and returns the hint for the submitting client, if armed.
    /// Call once per successful submission.
    #[cfg(not(test))]
    pub(crate) fn after_submit(&self) -> Option<(u32, u32)> {
        if !cfg!(CONFIG_UCLAMP_TASK) {
            return None;
        }
        // SAFETY: Lockless read of the active CLPC platform profile.
        let profile = unsafe { asahi_clpc_active_profile() };
        if profile == PROFILE_LOW_POWER {
            return None;
        }
        let now = <Monotonic as ClockId>::ktime_get() as u64;
        // SAFETY: The helper only reads the per-CPU capacity table.
        let smallest = unsafe { asahi_min_cpu_capacity() };
        self.note_submit_for_profile(now, smallest, profile)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    const MS: u64 = 1_000_000;
    /// T6000: Icestorm cores report 456, Firestorm 1024.
    const M1_SMALLEST: u32 = 456;

    /// Submits every `period_ns` from `start`, `n` times; returns the last hint.
    fn run(h: &WaitHint, start: u64, period_ns: u64, n: u32, cap: u32) -> Option<(u32, u32)> {
        let mut last = None;
        for i in 0..n {
            last = h.note_submit(start + u64::from(i) * period_ns, cap);
        }
        last
    }

    #[test]
    fn arms_on_the_eighth_back_to_back_submission() {
        let h = WaitHint::new();
        assert_eq!(run(&h, 1, MS, STREAK_ON - 1, M1_SMALLEST), None);
        assert_eq!(
            h.note_submit(1 + u64::from(STREAK_ON - 1) * MS, M1_SMALLEST),
            Some((M1_SMALLEST, HINT_MS))
        );
    }

    #[test]
    fn capped_at_the_smallest_cpu() {
        let h = WaitHint::new();
        assert_eq!(run(&h, 1, MS, 10, M1_SMALLEST), Some((456, HINT_MS)));
        let h = WaitHint::new();
        assert_eq!(run(&h, 1, MS, 10, 1024), Some((UTIL_MIN, HINT_MS)));
        let h = WaitHint::new();
        assert_eq!(run(&h, 1, MS, 10, 0), None);
    }

    #[test]
    fn paced_clients_never_arm_it() {
        // 60 Hz and 120 Hz compositors.
        for period in [16_667_000, 8_333_000] {
            let h = WaitHint::new();
            assert_eq!(run(&h, 1, period, 1000, M1_SMALLEST), None);
        }
    }

    #[test]
    fn lingers_then_expires() {
        let h = WaitHint::new();
        let last = 1 + 9 * MS;
        assert!(run(&h, 1, MS, 10, M1_SMALLEST).is_some());
        // One isolated submission inside the linger still gets the hint, and resets the streak.
        assert!(h.note_submit(last + LINGER_NS - MS, M1_SMALLEST).is_some());
        // After the linger it does not, until a new streak forms.
        let later = last + LINGER_NS + 20 * MS;
        assert_eq!(h.note_submit(later, M1_SMALLEST), None);
        assert_eq!(
            run(&h, later + GAP_NS + 1, MS, STREAK_ON - 1, M1_SMALLEST),
            None
        );
        assert!(run(&h, later + GAP_NS + 1 + 7 * MS, MS, 2, M1_SMALLEST).is_some());
    }

    #[test]
    fn interleaved_paced_clients_never_arm_it() {
        // Three clients at about 120 Hz, staggered by 2.8 ms: together they submit every 2.8 ms,
        // but each keeps its own state and none is back to back.
        let clients = [WaitHint::new(), WaitHint::new(), WaitHint::new()];
        let period = 8_400_000;
        for i in 0..1000u64 {
            for (n, c) in clients.iter().enumerate() {
                let t = 1 + i * period + n as u64 * 2_800_000;
                assert_eq!(c.note_submit(t, M1_SMALLEST), None);
            }
        }
    }

    #[test]
    fn out_of_order_times_count_as_back_to_back() {
        let h = WaitHint::new();
        assert_eq!(run(&h, 10 * MS, MS, STREAK_ON - 1, M1_SMALLEST), None);
        // A concurrent submission that read the clock before the last one swaps in after it.
        let last = 10 * MS + u64::from(STREAK_ON - 2) * MS;
        assert!(h.note_submit(last - 500_000, M1_SMALLEST).is_some());
    }

    #[test]
    fn a_long_gap_restarts_the_streak() {
        let h = WaitHint::new();
        assert_eq!(run(&h, 1, MS, STREAK_ON - 1, M1_SMALLEST), None);
        let t = 1 + u64::from(STREAK_ON - 2) * MS + GAP_NS + 1;
        assert_eq!(h.note_submit(t, M1_SMALLEST), None);
        assert_eq!(run(&h, t + MS, MS, STREAK_ON - 2, M1_SMALLEST), None);
        assert!(h
            .note_submit(t + u64::from(STREAK_ON - 1) * MS, M1_SMALLEST)
            .is_some());
    }

    #[test]
    fn streak_saturates_without_wrapping_u32_max() {
        let h = WaitHint::new();
        h.last_ns.store(10 * MS, Ordering::Relaxed);
        h.streak.store(u32::MAX, Ordering::Relaxed);
        for i in 1..=16u64 {
            assert_eq!(
                h.note_submit(10 * MS + i * MS, M1_SMALLEST),
                Some((M1_SMALLEST, HINT_MS))
            );
            assert!(h.streak.load(Ordering::Relaxed) >= STREAK_ON);
        }
    }

    #[test]
    fn stale_out_of_order_submit_preserves_last_ns_burst_and_until_ns() {
        let h = WaitHint::new();
        // Build an active burst up to 20 ms -> arms until 28 ms.
        assert!(run(&h, 13 * MS, MS, STREAK_ON, M1_SMALLEST).is_some());
        let armed_last = h.last_ns.load(Ordering::Relaxed);
        let armed_until = h.until_ns.load(Ordering::Relaxed);
        assert_eq!(armed_last, 20 * MS);
        assert_eq!(armed_until, 20 * MS + LINGER_NS);

        // A stale delayed thread (> GAP_NS old) must not move last_ns or until_ns backwards
        // or break the active burst for the next submission 1 ms later.
        let _ = h.note_submit(10 * MS, M1_SMALLEST);
        assert_eq!(h.last_ns.load(Ordering::Relaxed), armed_last);
        assert_eq!(h.until_ns.load(Ordering::Relaxed), armed_until);
        assert_eq!(
            h.note_submit(21 * MS, M1_SMALLEST),
            Some((M1_SMALLEST, HINT_MS))
        );
        assert_eq!(h.until_ns.load(Ordering::Relaxed), 21 * MS + LINGER_NS);

        // A slightly older concurrent submit within GAP_NS must not shrink until_ns either.
        assert_eq!(
            h.note_submit(21 * MS - 500_000, M1_SMALLEST),
            Some((M1_SMALLEST, HINT_MS))
        );
        assert_eq!(h.until_ns.load(Ordering::Relaxed), 21 * MS + LINGER_NS);

        // A stale delayed submit on a 60 Hz paced client must not spuriously arm the hint.
        let paced = WaitHint::new();
        assert_eq!(paced.note_submit(100 * MS, M1_SMALLEST), None);
        assert_eq!(paced.note_submit(116 * MS, M1_SMALLEST), None);
        for k in 0..STREAK_ON {
            assert_eq!(
                paced.note_submit(100 * MS + u64::from(k) * 100_000, M1_SMALLEST),
                None
            );
        }
        assert_eq!(paced.last_ns.load(Ordering::Relaxed), 116 * MS);
        assert_eq!(paced.until_ns.load(Ordering::Relaxed), 0);
    }

    #[test]
    fn low_power_profile_skips_wait_hint_boost() {
        let h = WaitHint::new();
        // Even a continuous back-to-back burst never arms in low-power mode.
        for i in 0..16u64 {
            assert_eq!(
                h.note_submit_for_profile(10 * MS + i * MS, M1_SMALLEST, PROFILE_LOW_POWER),
                None
            );
        }
        assert_eq!(h.armed_until_ns(), 0);

        // Switching to balanced (0) allows a normal burst to arm.
        for i in 0..(STREAK_ON - 1) {
            assert_eq!(
                h.note_submit_for_profile(50 * MS + u64::from(i) * MS, M1_SMALLEST, 0),
                None
            );
        }
        let arm_t = 50 * MS + u64::from(STREAK_ON - 1) * MS;
        assert_eq!(
            h.note_submit_for_profile(arm_t, M1_SMALLEST, 0),
            Some((M1_SMALLEST, HINT_MS))
        );
        assert_eq!(h.armed_until_ns(), arm_t + LINGER_NS);

        // Performance (2) also permits the armed hint.
        assert_eq!(
            h.note_submit_for_profile(arm_t + MS, M1_SMALLEST, 2),
            Some((M1_SMALLEST, HINT_MS))
        );

        // Switching back to low-power immediately suppresses the hint.
        assert_eq!(
            h.note_submit_for_profile(arm_t + 2 * MS, M1_SMALLEST, PROFILE_LOW_POWER),
            None
        );
    }
}

// Placed strictly after `#[cfg(test)] mod tests` so host test harness
// `tools/asahi/g18-wait-hint-tests.py` (`split('#[cfg(test)]')[0]`) strips
// both test modules cleanly.
#[cfg(all(not(test), CONFIG_KUNIT = "y"))]
#[kernel::macros::kunit_tests(asahi_wait_hint)]
mod kunit_tests {
    use super::*;

    const MS: u64 = 1_000_000;
    const M1_SMALLEST: u32 = 456;

    fn run(h: &WaitHint, start: u64, period_ns: u64, n: u32, cap: u32) -> Option<(u32, u32)> {
        let mut last = None;
        for i in 0..n {
            last = h.note_submit(start + u64::from(i) * period_ns, cap);
        }
        last
    }

    #[test]
    fn streak_saturates_without_wrapping_u32_max() {
        let h = WaitHint::new();
        h.last_ns.store(10 * MS, Ordering::Relaxed);
        h.streak.store(u32::MAX, Ordering::Relaxed);
        for i in 1..=16u64 {
            assert_eq!(
                h.note_submit(10 * MS + i * MS, M1_SMALLEST),
                Some((M1_SMALLEST, HINT_MS))
            );
            assert!(h.streak.load(Ordering::Relaxed) >= STREAK_ON);
        }
    }

    #[test]
    fn monotonic_last_ns_and_until_ns_handle_close_and_stale_out_of_order_submits() {
        // Close out-of-order submit (500 us) still counts as back-to-back.
        let h = WaitHint::new();
        assert_eq!(run(&h, 10 * MS, MS, STREAK_ON - 1, M1_SMALLEST), None);
        let last = 10 * MS + u64::from(STREAK_ON - 2) * MS;
        assert_eq!(
            h.note_submit(last - 500_000, M1_SMALLEST),
            Some((M1_SMALLEST, HINT_MS))
        );
        assert_eq!(h.last_ns.load(Ordering::Relaxed), last);

        // Stale delayed submit (> GAP_NS old) never regresses last_ns/until_ns or breaks burst.
        let armed_until = h.until_ns.load(Ordering::Relaxed);
        let _ = h.note_submit(1 * MS, M1_SMALLEST);
        assert_eq!(h.last_ns.load(Ordering::Relaxed), last);
        assert_eq!(h.until_ns.load(Ordering::Relaxed), armed_until);
        assert_eq!(
            h.note_submit(last + MS, M1_SMALLEST),
            Some((M1_SMALLEST, HINT_MS))
        );
        assert_eq!(h.until_ns.load(Ordering::Relaxed), last + MS + LINGER_NS);

        // Close out-of-order submit does not shrink until_ns backwards.
        assert_eq!(
            h.note_submit(last + MS - 500_000, M1_SMALLEST),
            Some((M1_SMALLEST, HINT_MS))
        );
        assert_eq!(h.until_ns.load(Ordering::Relaxed), last + MS + LINGER_NS);
    }

    #[test]
    fn low_power_profile_skips_wait_hint_boost() {
        let h = WaitHint::new();
        for i in 0..16u64 {
            assert_eq!(
                h.note_submit_for_profile(10 * MS + i * MS, M1_SMALLEST, PROFILE_LOW_POWER),
                None
            );
        }
        assert_eq!(h.armed_until_ns(), 0);

        for i in 0..(STREAK_ON - 1) {
            assert_eq!(
                h.note_submit_for_profile(50 * MS + u64::from(i) * MS, M1_SMALLEST, 0),
                None
            );
        }
        let arm_t = 50 * MS + u64::from(STREAK_ON - 1) * MS;
        assert_eq!(
            h.note_submit_for_profile(arm_t, M1_SMALLEST, 0),
            Some((M1_SMALLEST, HINT_MS))
        );
        assert_eq!(h.armed_until_ns(), arm_t + LINGER_NS);
        assert_eq!(
            h.note_submit_for_profile(arm_t + MS, M1_SMALLEST, 2),
            Some((M1_SMALLEST, HINT_MS))
        );
        assert_eq!(
            h.note_submit_for_profile(arm_t + 2 * MS, M1_SMALLEST, PROFILE_LOW_POWER),
            None
        );
    }
}
