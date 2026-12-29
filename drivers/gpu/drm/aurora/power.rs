// SPDX-License-Identifier: GPL-2.0-only

//! The Classic utilization governor, as stock drm/asahi's (`g16/power/policy.rs`, driven by
//! `g16/power.rs` `service_power`). The Classic firmware runs the GPU at the performance state
//! the host publishes in three GLOBALS selectors, busy or not, so the host requests one from the
//! GPU's busy share of each window: up to the top state under load, down to the floor when idle.

use core::sync::atomic::{AtomicBool, AtomicU32, AtomicU64, Ordering};

/// Highest selector any Classic table can have: S10 on the eleven-row J773g table (stock
/// policy.rs:11).
pub(crate) const PSTATE_MAX: u32 = 10;
/// Maximum thermal cooling state (0..=8; full cooling clamps to S1).
pub(crate) const COOLING_MAX: u32 = 8;
/// Minimum spacing between thermal/CLPC telemetry samples (5 ms, policy.rs:15).
pub(crate) const SAMPLE_NS: u64 = 5_000_000;
/// Utilization window (the slow decay cadence) and the fast upward ramp window (policy.rs:15-21).
pub(crate) const WINDOW_NS: u64 = 20_000_000;
pub(crate) const RAMP_WINDOW_NS: u64 = 5_000_000;
/// Startup/fault confirmation cadence across 10 distinct sensor polls and gradual release interval.
pub(crate) const ZONE_CONFIRM_NS: u64 = 20_000_000;
pub(crate) const ZONE_CONFIRM_READS: u32 = 10;
pub(crate) const ZONE_RELEASE_NS: u64 = 200_000_000;
/// Fast poll interval while confirming startup or stepping down thermal protection (250 ms).
pub(crate) const ZONE_POLL_FAST_NS: u64 = 250_000_000;
/// Lowest governed state, S2 (policy.rs:32).
pub(crate) const FLOOR: u32 = 2;
/// Submissions closer than this count as one burst; four in a row count their gaps as busy
/// (policy.rs:208-210).
const BURST_GAP_NS: u64 = 2_000_000;
const BURST_STREAK_ON: u32 = 4;

/// The board's top state, from its table's row count (row 0 is off) (policy.rs:46).
pub(crate) fn top_of(rows: u32) -> u32 {
    rows.saturating_sub(1).clamp(FLOOR, PSTATE_MAX)
}

/// Whether a new telemetry sample is due (independent of completion polling cadence).
pub(crate) fn read_due(last: Option<u64>, now: u64) -> bool {
    last.is_none_or(|last| now.wrapping_sub(last) >= SAMPLE_NS)
}

/// Remaining nanoseconds until the next thermal telemetry sample is due, floored at 1 ms so a
/// busy GPU with thermal cooling attached polls at most every `SAMPLE_NS` even during a single
/// long dispatch without starving rapid submissions.
pub(crate) fn next_cooling_sample_ns(last: Option<u64>, now: u64) -> u64 {
    let rem = last.map_or(SAMPLE_NS, |prev| {
        SAMPLE_NS.saturating_sub(now.wrapping_sub(prev))
    });
    rem.clamp(1_000_000, SAMPLE_NS)
}

/// Effective PMP cooling level combining the thermal-framework governor state, PMP GPU
/// power-budget state (which fails closed to `COOLING_MAX` on telemetry loss or lease expiry),
/// and the hotspot backstop level (matches `drm/asahi` `g16/power.rs:497`).
pub(crate) const fn effective_pmp_cooling_level(governor: u32, power: u32, backstop: u32) -> u32 {
    let a = if governor > power { governor } else { power };
    if a > backstop {
        a
    } else {
        backstop
    }
}

/// Performance-state ceiling for thermal cooling `level` (0..=COOLING_MAX) under `top`:
/// one state per level below `top`, clamping to S1 at full cooling (`COOLING_MAX`).
pub(crate) fn cooling_ceiling(top: u32, level: u32) -> u32 {
    if level >= COOLING_MAX {
        1
    } else {
        top.saturating_sub(level).max(1)
    }
}

/// Performance-state ceiling for a CLPC low-power GPU cap reduction `level` out of `max_level`:
/// 0 means no reduction (`top`); `level >= max_level` reaches S1, stepping monotonically down.
pub(crate) fn clpc_cap_ceiling(top: u32, level: u32, max_level: u32) -> u32 {
    let top = top.clamp(1, PSTATE_MAX);
    if level == 0 || max_level == 0 {
        return top;
    }
    if level >= max_level {
        return 1;
    }
    let span = top.saturating_sub(1);
    let drop = (level.saturating_mul(span).saturating_add(max_level / 2)) / max_level;
    top.saturating_sub(drop).max(1)
}

/// Machine-supplied thermal-zone trip limits (millidegrees Celsius).
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub(crate) struct ZoneLimits {
    pub(crate) release_mc: i64,
    pub(crate) hot_mc: i64,
    pub(crate) critical_mc: i64,
}

impl ZoneLimits {
    pub(crate) const fn is_valid(&self) -> bool {
        self.release_mc > 0 && self.release_mc <= self.hot_mc && self.critical_mc > self.hot_mc
    }
}

/// Cooling level for a measured die temperature against machine-supplied trip limits.
pub(crate) fn zone_heat_level(mc: i64, limits: ZoneLimits) -> u32 {
    if !limits.is_valid() {
        return COOLING_MAX;
    }
    if mc < limits.hot_mc {
        0
    } else if mc >= limits.critical_mc {
        COOLING_MAX
    } else {
        let span = limits.critical_mc - limits.hot_mc;
        let delta = mc - limits.hot_mc;
        let steps = (COOLING_MAX - 1) as i64;
        (((delta * steps) / span) as u32 + 1).min(COOLING_MAX)
    }
}

/// Fail-closed thermal backstop driven by kernel SoC die thermal zones when no `apple,pmp`
/// telemetry provider is present (drm/asahi #3873, #5529, #5866).
pub(crate) struct ZoneBackstop {
    level: u32,
    hard: bool,
    good_reads: u32,
    last_seq: u64,
    good_ns: u64,
    release_ns: u64,
}

impl ZoneBackstop {
    pub(crate) const fn new() -> Self {
        Self {
            level: COOLING_MAX,
            hard: true,
            good_reads: 0,
            last_seq: 0,
            good_ns: 0,
            release_ns: 0,
        }
    }

    pub(crate) const fn is_unsettled(&self) -> bool {
        self.hard || self.level > 0
    }

    /// Process the latest cached poll, latching any hard fault/trip that occurred while idle.
    pub(crate) fn sample_cached(
        &mut self,
        now: u64,
        seq: u64,
        mc: i64,
        limits: Option<ZoneLimits>,
        error: bool,
        reconfirm: bool,
    ) -> u32 {
        if reconfirm {
            *self = Self::new();
        }
        self.sample(now, seq, mc, limits, error)
    }

    pub(crate) fn sample(
        &mut self,
        now: u64,
        seq: u64,
        mc: i64,
        limits: Option<ZoneLimits>,
        error: bool,
    ) -> u32 {
        let Some(limits) = limits.filter(ZoneLimits::is_valid) else {
            self.level = COOLING_MAX;
            self.hard = true;
            self.good_reads = 0;
            if seq != 0 {
                self.last_seq = seq;
            }
            self.good_ns = now;
            self.release_ns = now;
            return self.level;
        };

        if error || seq == 0 || mc <= 0 || mc >= limits.critical_mc {
            self.level = COOLING_MAX;
            self.hard = true;
            self.good_reads = 0;
            if seq != 0 {
                self.last_seq = seq;
            }
            self.good_ns = now;
            self.release_ns = now;
            return self.level;
        }

        let fresh = seq != self.last_seq;
        if self.hard {
            if mc < limits.hot_mc {
                let due = self.good_reads == 0 || now.wrapping_sub(self.good_ns) >= ZONE_CONFIRM_NS;
                if fresh && due {
                    self.last_seq = seq;
                    self.good_ns = now;
                    self.good_reads = self.good_reads.saturating_add(1).min(ZONE_CONFIRM_READS);
                }
                if self.good_reads >= ZONE_CONFIRM_READS {
                    self.hard = false;
                }
            } else {
                self.last_seq = seq;
                self.good_reads = 0;
                self.good_ns = now;
            }
            self.release_ns = now;
            if self.hard {
                return self.level;
            }
        }

        if fresh {
            self.last_seq = seq;
        }
        let target = zone_heat_level(mc, limits);
        if target > self.level {
            self.level = target;
            self.release_ns = now;
        } else if fresh
            && mc < limits.release_mc
            && now.wrapping_sub(self.release_ns) >= ZONE_RELEASE_NS
        {
            self.level = self.level.saturating_sub(1);
            self.release_ns = now;
        } else if mc >= limits.release_mc {
            self.release_ns = now;
        }
        self.level
    }

    pub(crate) fn observe(&mut self, now: u64, governor: u32) {
        let clamped = governor.min(COOLING_MAX);
        if clamped > self.level {
            self.level = clamped;
            self.release_ns = now;
        }
    }
}

/// Percentage of `window` ns the GPU was busy for (policy.rs:77).
pub(crate) fn utilization(busy: u64, window: u64) -> u32 {
    if window == 0 {
        100
    } else {
        let busy = busy.min(window);
        let util = match busy.checked_mul(100) {
            Some(scaled) => scaled / window,
            None => busy / (window / 100),
        };
        util.min(100) as u32
    }
}

/// Utilization averaged over about four windows; a longer gap restarts it (policy.rs:92).
pub(crate) fn smooth(average: u32, util: u32, window: u64) -> u32 {
    if window >= 4 * WINDOW_NS {
        util
    } else {
        (3 * average.min(100) + util.min(100)) / 4
    }
}

/// The state to request from the `current` published one: up on the last window's utilization,
/// to the top state under heavy load, and down on the smoothed average, to the floor when idle
/// (policy.rs:103).
pub(crate) fn demand(current: u32, util: u32, average: u32, top: u32) -> u32 {
    let top = top.clamp(FLOOR, PSTATE_MAX);
    let next = if util >= 70 {
        top
    } else if util >= 40 {
        current.saturating_add(1)
    } else if average < 10 {
        FLOOR
    } else if average < 25 {
        current.saturating_sub(1)
    } else {
        current
    };
    next.clamp(FLOOR, top)
}

/// Fast upward-only step for a partial window: `demand`'s upward thresholds, never down
/// (policy.rs:123).
pub(crate) fn ramp_demand(current: u32, util: u32, top: u32) -> u32 {
    let top = top.clamp(FLOOR, PSTATE_MAX);
    let next = if util >= 70 {
        top
    } else if util >= 40 {
        current.saturating_add(1)
    } else {
        current
    };
    next.max(current).clamp(FLOOR, top)
}

/// Busy-time accounting over the governor's windows (policy.rs:411-537). The engine reports each
/// publication and drain; each service closes the window once it is due.
pub(crate) struct Governor {
    /// The requested state and the smoothed utilization.
    pub(crate) demand: u32,
    pub(crate) average: u32,
    /// The board's top state.
    pub(crate) top: u32,
    window_ns: u64,
    busy_since: Option<u64>,
    idle_since: Option<u64>,
    burst_streak: u32,
    busy_ns: u64,
}

impl Governor {
    pub(crate) const fn new(top: u32) -> Self {
        Self {
            demand: FLOOR,
            average: 0,
            top,
            window_ns: 0,
            busy_since: None,
            idle_since: None,
            burst_streak: 0,
            busy_ns: 0,
        }
    }

    /// Whether work is outstanding (between `busy` and `idle`).
    pub(crate) fn is_busy(&self) -> bool {
        self.busy_since.is_some()
    }

    /// The engine published work; it stays busy until [`Governor::idle`].
    pub(crate) fn busy(&mut self, now: u64) {
        if self.busy_since.is_none() {
            let idle_window = now.saturating_sub(self.window_ns);
            if self.busy_ns == 0 && self.demand == FLOOR && idle_window >= WINDOW_NS {
                /* Close a stale empty idle window on burst entry so the incoming burst is
                 * measured cleanly over `RAMP_WINDOW_NS` instead of diluted against a long
                 * prior idle interval (drm/asahi 591257613d43). */
                self.average = smooth(self.average, 0, idle_window);
                self.window_ns = now;
            }
            if let Some(idle_at) = self.idle_since.take() {
                let gap = now.saturating_sub(idle_at);
                if gap < BURST_GAP_NS {
                    self.burst_streak = self.burst_streak.saturating_add(1);
                    if self.burst_streak >= BURST_STREAK_ON {
                        self.busy_ns = self.busy_ns.saturating_add(gap);
                    }
                } else {
                    self.burst_streak = 0;
                }
            }
            self.busy_since = Some(now);
        }
    }

    /// The engine drained.
    pub(crate) fn idle(&mut self, now: u64) {
        if let Some(since) = self.busy_since.take() {
            self.busy_ns += now.saturating_sub(since);
            self.idle_since = Some(now);
        }
    }

    /// Live utilization percentage (0..=100) for thermal power accounting: the smoothed
    /// average, raised to the open window's measured busy share while work is outstanding,
    /// so a burst is reported before its first window closes (drm/asahi g16
    /// `Governor::current_load_pct()`).
    pub(crate) fn current_load_pct(&self, now: u64, busy: bool) -> u32 {
        if !busy {
            return self.average.min(100);
        }
        let window = now.saturating_sub(self.window_ns);
        let active = self.busy_since.map_or(0, |since| now.saturating_sub(since));
        let live = if window > 0 {
            utilization(self.busy_ns.saturating_add(active), window)
        } else {
            100
        };
        self.average.max(live).min(100)
    }

    /// Whether an idle engine still has a state above the floor to give back.
    pub(crate) fn decaying(&self) -> bool {
        self.busy_since.is_none() && self.demand > FLOOR
    }

    /// Closes the window once it is due and returns the state to publish under the ceiling
    /// `limit`; `busy` is whether work is outstanding.
    pub(crate) fn govern(&mut self, now: u64, limit: u32, busy: bool) -> u32 {
        if !busy {
            self.idle(now);
            if self
                .idle_since
                .is_some_and(|at| now.saturating_sub(at) >= BURST_GAP_NS)
            {
                self.burst_streak = 0;
            }
        }
        let window = now.saturating_sub(self.window_ns);
        if window >= WINDOW_NS {
            if let Some(since) = self.busy_since.as_mut() {
                self.busy_ns += now.saturating_sub(*since);
                *since = now;
            }
            let util = utilization(self.busy_ns, window);
            self.average = smooth(self.average, util, window);
            self.demand = demand(self.demand.min(limit), util, self.average, self.top);
            self.window_ns = now;
            self.busy_ns = 0;
        } else if busy && window >= RAMP_WINDOW_NS && self.demand < self.top.min(limit) {
            let active = self.busy_since.map_or(0, |since| now.saturating_sub(since));
            let util = utilization(self.busy_ns.saturating_add(active), window);
            let next = ramp_demand(self.demand.min(limit), util, self.top).min(limit);
            if next > self.demand {
                self.demand = next;
            }
        }
        self.demand.min(limit)
    }

    /// When the next [`Governor::govern`] can change anything, in ns from `now`: stock polls a
    /// busy engine every pass (100 us) and its housekeeping every 5 ms, and an idle one once a
    /// window while it decays (g16/poll.rs:134-150). Here: busy below `limit`, each 1 ms from the
    /// ramp window on; busy at `limit`, at the window's close; decaying, a window on; else never.
    /// While busy at its top state (`limit`), the end of the current window: until then
    /// `govern` and `busy` change nothing and `next_check` asks for the window's close, so a
    /// publication before it can skip the service. `None` in any other state.
    pub(crate) fn steady_until(&self, limit: u32) -> Option<u64> {
        (self.is_busy() && self.demand >= self.top.min(limit))
            .then(|| self.window_ns.saturating_add(WINDOW_NS))
    }

    pub(crate) fn next_check(&self, now: u64, limit: u32) -> Option<u64> {
        let into = now.saturating_sub(self.window_ns);
        if self.is_busy() {
            if self.demand < self.top.min(limit) {
                return Some(RAMP_WINDOW_NS.saturating_sub(into).max(1_000_000));
            }
            return Some(WINDOW_NS.saturating_sub(into).max(1_000_000));
        }
        self.decaying().then_some(WINDOW_NS)
    }
}

/// CLPC GPU busy-share measurement window (200 ms).
pub(crate) const CLPC_BUSY_WINDOW_NS: u64 = 200_000_000;
/// Maximum window span before discarding a stale gap and clearing any cached share.
pub(crate) const CLPC_BUSY_WINDOW_MAX_NS: u64 = 2_000_000_000;
/// Idle gap after drain long enough to forget the prior busy share so a new burst
/// after genuine idle starts at the top column, while paced streams preserve their window.
pub(crate) const CLPC_BUSY_IDLE_RESET_NS: u64 = 100_000_000;
/// Continuous busy run duration (or partial-window high-duty span) that lifts CLPC
/// immediately to 1000 permille while below the top column.
pub(crate) const CLPC_BUSY_LONG_NS: u64 = 50_000_000;
/// Measured busy share required over at least `CLPC_BUSY_LONG_NS` for an early lift.
const CLPC_BUSY_LIFT_PERMILLE: u32 = 800;
/// Wall-time share at or above which `ClpcBusyShare` reports wall time directly,
/// guarding heavy workloads against under-reporting from out-of-order pass retirements.
const CLPC_BUSY_EXEC_WALL_GUARD_PERMILLE: u32 = 500;

/// Maximum number of active OPP effort entries passed to the CLPC effort controller.
pub(crate) const CLPC_EFFORT_TABLE_MAX: usize = 16;

/// Derive the sorted active OPP effort table (16.16 fixed-point, ending at
/// [`FULL_EFFORT`]) from a raw OPP MHz table and performance-state index map.
///
/// The `base_pstate` entry is included (rounded down via `base * 0x10000 / top`
/// so `(top * effort) >> 16 <= base` and firmware never rounds up into the next
/// state) only when the base-to-active frequency jump is at least 50% (e.g.
/// T6041's 338 -> 618 MHz gap). Intermediate active states round up
/// (`freq * 0x10000 / top`) so `(top * effort) >> 16 == freq`, and the top
/// state is [`FULL_EFFORT`] (`0x10000`).
///
/// Returns `(count, include_base)` where `count >= 2` is the number of entries
/// written to `out` and `include_base` is `true` iff `out[0]` is an ultra-low
/// `base_pstate` rung (enabling `opp01` entry/stay bounds and the 5.0 ms lift
/// threshold for index `0`). Returns `(0, false)` when the table is malformed,
/// non-monotonic, or lacks at least two ascending active states.
pub(crate) fn clpc_effort_table(
    opp_freq_mhz: &[u32],
    states: &[u8],
    base_pstate: usize,
    out: &mut [u32; CLPC_EFFORT_TABLE_MAX],
) -> (usize, bool) {
    let Some(active_state) = base_pstate.checked_add(1) else {
        return (0, false);
    };
    if base_pstate
        .checked_add(2)
        .is_none_or(|min_len| states.len() <= min_len)
    {
        return (0, false);
    }
    let freq_at = |state: usize| -> Option<u64> {
        let idx = usize::from(*states.get(state)?);
        Some(u64::from(*opp_freq_mhz.get(idx)?))
    };
    let (Some(base), Some(active), Some(top)) = (
        freq_at(base_pstate),
        freq_at(active_state),
        freq_at(states.len() - 1),
    ) else {
        return (0, false);
    };
    if base == 0 || active <= base || active >= top {
        return (0, false);
    }
    let include_base = active.saturating_sub(base) >= base.div_ceil(2);
    let start_state = if include_base {
        base_pstate
    } else {
        active_state
    };
    let count = states.len() - start_state;
    if !(2..=CLPC_EFFORT_TABLE_MAX).contains(&count) {
        return (0, false);
    }

    let mut prev_freq = 0u64;
    let mut prev_effort = 0u32;
    let mut n = 0usize;
    for state in start_state..states.len() {
        let Some(freq) = freq_at(state) else {
            return (0, false);
        };
        if freq <= prev_freq || freq > top {
            return (0, false);
        }
        let effort = if state == states.len() - 1 {
            FULL_EFFORT
        } else if state == base_pstate {
            let e = freq.saturating_mul(u64::from(FULL_EFFORT)) / top;
            if e == 0 || e >= u64::from(FULL_EFFORT) {
                return (0, false);
            }
            e as u32
        } else {
            let e = freq.saturating_mul(u64::from(FULL_EFFORT)).div_ceil(top);
            if e == 0 || e >= u64::from(FULL_EFFORT) {
                return (0, false);
            }
            e as u32
        };
        if effort <= prev_effort {
            return (0, false);
        }
        out[n] = effort;
        n += 1;
        prev_freq = freq;
        prev_effort = effort;
    }
    if n < 2 || out[n - 1] != FULL_EFFORT {
        return (0, false);
    }
    (n, include_base)
}

/// Action to apply to the CLPC GPU busy-share input strictly outside `classic_power.lock()`.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub(crate) enum ClpcBusyAction {
    /// Publish a measured or lifted busy share (0..=1000 permille).
    Set(u32),
    /// Reset an idle or stale window to 0 permille for CLPC's memory ladder while
    /// returning effort classification to full until a fresh window is measured.
    IdleReset,
    /// Clear any cached busy share so active work starts at the top column.
    Clear,
}

/// Permille of `window` ns the GPU spent busy (0..=1000).
pub(crate) fn permille_of(busy: u64, window: u64) -> u32 {
    if window == 0 {
        1000
    } else {
        let busy = busy.min(window);
        let share = match busy.checked_mul(1000) {
            Some(scaled) => scaled / window,
            None => busy / (window / 1000),
        };
        share.min(1000) as u32
    }
}

/// Combine governor and CLPC busy-share delayed-work deadlines.
#[inline]
pub(crate) const fn classic_next_check(
    gov_next: Option<u64>, clpc_next: Option<u64>,
) -> Option<u64> {
    match (gov_next, clpc_next) {
        (Some(a), Some(b)) => Some(if a < b { a } else { b }),
        (Some(a), None) => Some(a),
        (None, Some(b)) => Some(b),
        (None, None) => None,
    }
}

/// How `classic_power_service` should schedule `classic_power_work`.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub(crate) enum ClassicPowerSchedule {
    None,
    ArmMs(u32),
    ModMs(u32),
}

/// Decide how `classic_power_service` schedules `classic_power_work` and whether it must force a
/// fresh thermal sample on the next worker run.
///
/// The first submission after idle (`publishing && !was_busy`) leaves synchronous cooling and CLPC
/// reads off the submit path. When either is attached and a sample is already due (`>= SAMPLE_NS`
/// since the last read), it brings any already-queued delayed work forward immediately via
/// `ModMs(0)` (e.g. an unsettled 250 ms `ZoneBackstop` poll). When a sample ran `< SAMPLE_NS` ago,
/// rapid submit-wait-repeat loops stay on `ArmMs` unless a longer idle poll (`> SAMPLE_NS`) is
/// queued, preventing per-submit worker wakeups and mutex contention.
pub(crate) fn classic_power_schedule(
    publishing: bool,
    was_busy: bool,
    has_cooling: bool,
    has_clpc: bool,
    sample_due: bool,
    long_poll_queued: bool,
    next_ns: Option<u64>,
) -> (ClassicPowerSchedule, bool) {
    if publishing && !was_busy && (has_cooling || has_clpc) && sample_due {
        return (ClassicPowerSchedule::ModMs(0), has_cooling);
    }
    let Some(ns) = next_ns else {
        return (ClassicPowerSchedule::None, false);
    };
    let delay_ms = ns.div_ceil(1_000_000).min(u64::from(u32::MAX)) as u32;
    let sched = if ((has_cooling || has_clpc) && !publishing)
        || (publishing && !was_busy && long_poll_queued)
    {
        ClassicPowerSchedule::ModMs(delay_ms)
    } else {
        ClassicPowerSchedule::ArmMs(delay_ms)
    };
    (sched, false)
}

/// Maximum interval between active-work CLPC keepalive refreshes on SKSM (25 ms), half of
/// `AURORA_CLPC_IDLE_MS` (50 ms) so long-running GPU passes never trip `aurora_clpc_idle_fn`
/// and lose CLPC active state or `RegionC` performance effort mid-frame.
pub(crate) const SKSM_CLPC_KEEPALIVE_NS: u64 = 25_000_000;

/// Combine `ClpcBusyShare::next_check` with the active-work CLPC keepalive cadence on SKSM.
pub(crate) fn sksm_clpc_next_check(clpc_next: Option<u64>, active: bool) -> Option<u64> {
    if active {
        Some(clpc_next.map_or(SKSM_CLPC_KEEPALIVE_NS, |ns| ns.min(SKSM_CLPC_KEEPALIVE_NS)))
    } else {
        clpc_next
    }
}

/// Decide how the SKSM CLPC busy-share path should schedule `classic_power_work` and what pending
/// deadline to record.
///
/// Unlike plain `queue_delayed_work()` (which silently ignores shorter deadlines whenever a later
/// window-close or idle-reset timer is already pending), this pulls an already-pending timer
/// forward via `ModMs` whenever the unrounded deadline `now + next_ns` is at least 1 ms earlier
/// than the tracked deadline (matching `mod_delayed_work()`'s millisecond resolution and avoiding
/// sub-millisecond `div_ceil` phase-wobble churn). Steady-state submissions whose desired deadline
/// is not meaningfully earlier than an already-pending future deadline return `None`.
pub(crate) fn sksm_clpc_schedule(
    armed_deadline_ns: Option<u64>,
    now: u64,
    next_ns: Option<u64>,
    from_service: bool,
) -> (ClassicPowerSchedule, Option<u64>) {
    let Some(ns) = next_ns else {
        return (
            ClassicPowerSchedule::None,
            if from_service { None } else { armed_deadline_ns },
        );
    };
    let delay_ms = ns.div_ceil(1_000_000).min(u64::from(u32::MAX)) as u32;
    let want = now.saturating_add(ns);
    match armed_deadline_ns {
        Some(cur) if want.saturating_add(1_000_000) <= cur => {
            (ClassicPowerSchedule::ModMs(delay_ms), Some(want))
        }
        Some(cur) if !from_service && now < cur => (ClassicPowerSchedule::None, Some(cur)),
        _ => (ClassicPowerSchedule::ArmMs(delay_ms), Some(want)),
    }
}

/// Steady-state deadline for the lockless SKSM/Tier-3 CLPC busy-share publish fast path.
///
/// Returns `0` (slow path required) unless `ClpcBusyShare::steady_until()` is active and
/// the periodic service timer is armed so window close is guaranteed to run.
#[inline]
pub(crate) fn sksm_clpc_steady_until(steady: Option<u64>, armed: bool) -> u64 {
    if armed {
        steady.unwrap_or(0)
    } else {
        0
    }
}

/// Per-window Classic GPU busy-share tracker (0..=1000 permille) driving CLPC's
/// GPU memory/fabric ladder on publication, periodic service, drain, and fail-stop.
pub(crate) struct ClpcBusyShare {
    window_start: Option<u64>,
    busy_since: Option<u64>,
    continuous_since: Option<u64>,
    idle_since: Option<u64>,
    busy_ns: u64,
    exec_ns: u64,
    run_wall_ns: u64,
    run_exec_ns: u64,
    max_run_ns: u64,
    last_exec_permille: u32,
    last_max_run_us: u32,
    has_measured_exec: bool,
    unmeasured_pass: bool,
    run_has_measured: bool,
    run_unmeasured: bool,
    below_top: bool,
    idle_reset_below_top: bool,
}

impl ClpcBusyShare {
    pub(crate) const fn new() -> Self {
        Self {
            window_start: None,
            busy_since: None,
            continuous_since: None,
            idle_since: None,
            busy_ns: 0,
            exec_ns: 0,
            run_wall_ns: 0,
            run_exec_ns: 0,
            max_run_ns: 0,
            last_exec_permille: 1000,
            last_max_run_us: 0,
            has_measured_exec: false,
            unmeasured_pass: false,
            run_has_measured: false,
            run_unmeasured: false,
            below_top: false,
            idle_reset_below_top: false,
        }
    }

    #[inline]
    fn ns_to_us(ns: u64) -> u32 {
        (ns / 1_000).min(u64::from(u32::MAX)) as u32
    }

    /// Configure whether idle and stale-window resets keep CLPC at 0 permille
    /// ([`ClpcBusyAction::IdleReset`], leaving `below_top` armed for cold-burst
    /// lift) rather than clearing CLPC back to the top column (`Clear`, keeping
    /// `steady_until()`'s lockless publish fast path active on non-graded chips).
    pub(crate) fn set_idle_reset_below_top(&mut self, enable: bool) {
        self.idle_reset_below_top = enable;
    }

    pub(crate) fn clear_active(&mut self) {
        self.window_start = None;
        self.busy_since = None;
        self.continuous_since = None;
        self.idle_since = None;
        self.busy_ns = 0;
        self.exec_ns = 0;
        self.run_wall_ns = 0;
        self.run_exec_ns = 0;
        self.max_run_ns = 0;
        self.last_exec_permille = 1000;
        self.last_max_run_us = 0;
        self.has_measured_exec = false;
        self.unmeasured_pass = false;
        self.run_has_measured = false;
        self.run_unmeasured = false;
        self.below_top = false;
    }

    /// Execution-only busy share (0..=1000 permille) from the most recent window
    /// or lift, falling back to wall time only on long runs or unmeasured windows.
    pub(crate) fn last_exec_permille(&self) -> u32 {
        self.last_exec_permille
    }

    /// Longest single continuous GPU execution run (in microseconds) observed
    /// during the most recent closed window or early lift.
    pub(crate) fn last_max_run_us(&self) -> u32 {
        self.last_max_run_us
    }

    /// Accumulate hardware-measured GPU execution time for the active window.
    /// Any pass retired without hardware timestamps (`unmeasured`) forces the
    /// current window to fall back to wall-clock busy time.
    pub(crate) fn record_exec(&mut self, exec_ns: u64, unmeasured: bool) {
        if self.window_start.is_none() {
            return;
        }
        if exec_ns != 0 {
            self.exec_ns = self.exec_ns.saturating_add(exec_ns);
            self.has_measured_exec = true;
            if self.busy_since.is_some() {
                self.run_exec_ns = self.run_exec_ns.saturating_add(exec_ns);
                self.run_has_measured = true;
            } else {
                self.max_run_ns = self.max_run_ns.max(exec_ns);
            }
        }
        if unmeasured {
            self.unmeasured_pass = true;
            if self.busy_since.is_some() {
                self.run_unmeasured = true;
            }
        }
    }

    fn reset_idle(&mut self) -> ClpcBusyAction {
        self.clear_active();
        if self.idle_reset_below_top {
            self.below_top = true;
            ClpcBusyAction::IdleReset
        } else {
            ClpcBusyAction::Clear
        }
    }

    fn is_long_run(&self, now: u64) -> bool {
        self.continuous_since
            .is_some_and(|start| now.saturating_sub(start) >= CLPC_BUSY_LONG_NS)
    }

    fn resume_if_stale(&mut self, now: u64) -> Option<ClpcBusyAction> {
        if self.busy_since.is_some() {
            return None;
        }
        let since = self.idle_since?;
        if now.saturating_sub(since) >= CLPC_BUSY_IDLE_RESET_NS {
            Some(self.reset_idle())
        } else {
            None
        }
    }

    fn busy(&mut self, now: u64) -> Option<u32> {
        if self.busy_since.is_none() {
            self.idle_since = None;
            if self.window_start.is_none() {
                self.window_start = Some(now);
                self.busy_ns = 0;
                self.exec_ns = 0;
                self.max_run_ns = 0;
                self.has_measured_exec = false;
                self.unmeasured_pass = false;
            }
            self.busy_since = Some(now);
            self.continuous_since = Some(now);
            self.run_wall_ns = 0;
            self.run_exec_ns = 0;
            self.run_has_measured = false;
            self.run_unmeasured = false;
        }
        if self.below_top && self.is_long_run(now) {
            self.below_top = false;
            self.last_exec_permille = 1000;
            self.last_max_run_us = Self::ns_to_us(
                self.continuous_since
                    .map_or(CLPC_BUSY_LONG_NS, |s| now.saturating_sub(s)),
            );
            Some(1000)
        } else {
            None
        }
    }

    fn idle(&mut self, now: u64) {
        if let Some(since) = self.busy_since.take() {
            let seg = now.saturating_sub(since);
            self.busy_ns = self.busy_ns.saturating_add(seg);
            let wall_run = self.run_wall_ns.saturating_add(seg);
            let eff_run = if self.run_unmeasured || !self.run_has_measured {
                wall_run
            } else {
                wall_run.min(self.run_exec_ns)
            };
            self.max_run_ns = self.max_run_ns.max(eff_run);
            self.run_wall_ns = 0;
            self.run_exec_ns = 0;
            self.run_has_measured = false;
            self.run_unmeasured = false;
            self.continuous_since = None;
            self.idle_since = Some(now);
        }
    }

    fn sample(&mut self, now: u64, active: bool) -> Option<ClpcBusyAction> {
        if !active {
            self.idle(now);
        } else if self.busy_since.is_none() {
            let _ = self.busy(now);
        }
        let long_run = self.is_long_run(now);
        let start = self.window_start?;
        let elapsed = now.saturating_sub(start);
        if elapsed < CLPC_BUSY_WINDOW_NS {
            if self.below_top && active {
                let in_flight = self.busy_since.map_or(0, |s| now.saturating_sub(s));
                let actual_busy = self.busy_ns.saturating_add(in_flight);
                let high_duty = elapsed >= CLPC_BUSY_LONG_NS
                    && permille_of(actual_busy, elapsed) >= CLPC_BUSY_LIFT_PERMILLE;
                if long_run || high_duty {
                    self.below_top = false;
                    self.last_exec_permille = 1000;
                    let cur_run = self.continuous_since.map_or(0, |s| now.saturating_sub(s));
                    self.last_max_run_us = Self::ns_to_us(self.max_run_ns.max(cur_run));
                    return Some(ClpcBusyAction::Set(1000));
                }
            }
            return None;
        }
        let in_flight = self.busy_since.map_or(0, |s| now.saturating_sub(s));
        if let Some(since) = self.busy_since.as_mut() {
            self.busy_ns = self.busy_ns.saturating_add(in_flight);
            self.run_wall_ns = self.run_wall_ns.saturating_add(in_flight);
            *since = now;
        }
        let active_run_ns = if self.busy_since.is_some() {
            if self.run_unmeasured || !self.run_has_measured {
                self.run_wall_ns
            } else {
                self.run_wall_ns
                    .min(self.run_exec_ns.saturating_add(in_flight))
            }
        } else {
            0
        };
        let win_max_run_ns = self.max_run_ns.max(active_run_ns);
        let busy = self.busy_ns;
        let exec_ns = self.exec_ns.saturating_add(in_flight);
        let has_measured = self.has_measured_exec;
        let unmeasured = self.unmeasured_pass;
        self.busy_ns = 0;
        self.exec_ns = 0;
        self.max_run_ns = 0;
        self.has_measured_exec = false;
        self.unmeasured_pass = false;
        self.window_start = Some(now);
        if elapsed > CLPC_BUSY_WINDOW_MAX_NS && !long_run {
            self.last_exec_permille = 1000;
            self.last_max_run_us = 0;
            if self.idle_reset_below_top {
                self.below_top = true;
                return Some(ClpcBusyAction::IdleReset);
            }
            self.below_top = false;
            return Some(ClpcBusyAction::Clear);
        }
        let wall = permille_of(busy, elapsed);
        let exec = permille_of(exec_ns, elapsed);
        let exec_share = if long_run {
            1000
        } else if unmeasured || !has_measured {
            wall
        } else {
            wall.min(exec)
        };
        let permille = if long_run {
            1000
        } else if wall >= CLPC_BUSY_EXEC_WALL_GUARD_PERMILLE {
            wall
        } else {
            exec_share
        };
        self.last_exec_permille = exec_share;
        self.last_max_run_us = Self::ns_to_us(if long_run {
            win_max_run_ns.max(CLPC_BUSY_LONG_NS)
        } else {
            win_max_run_ns
        });
        self.below_top = permille < 1000;
        Some(ClpcBusyAction::Set(permille))
    }

    /// Record a Classic work publication at `now`.
    pub(crate) fn on_publish(&mut self, now: u64) -> Option<ClpcBusyAction> {
        let reset = self.resume_if_stale(now);
        let lifted = self.busy(now).map(ClpcBusyAction::Set);
        let sampled = self.sample(now, true);
        sampled.or(lifted).or(reset)
    }

    /// Record Classic drain at `now`.
    pub(crate) fn on_drain(&mut self, now: u64) -> Option<ClpcBusyAction> {
        self.idle(now);
        self.sample(now, false)
    }

    /// Periodic Classic power-service tick at `now`.
    pub(crate) fn on_service(&mut self, now: u64, active: bool) -> Option<ClpcBusyAction> {
        if !active
            && self
                .idle_since
                .is_some_and(|since| now.saturating_sub(since) >= CLPC_BUSY_IDLE_RESET_NS)
        {
            return Some(self.reset_idle());
        }
        self.sample(now, active)
    }

    /// Deadline in ns from `now` for the next window close, early lift, or idle clear.
    pub(crate) fn next_check(&self, now: u64) -> Option<u64> {
        if self.busy_since.is_some() {
            let start = self.window_start?;
            let elapsed = now.saturating_sub(start);
            let win_rem = CLPC_BUSY_WINDOW_NS.saturating_sub(elapsed).max(1_000_000);
            if self.below_top {
                // If the window has already elapsed, `win_rem` is 1 ms (the floor), which
                // dominates `win_rem.min(lift_rem)`. Short-circuiting here also guarantees
                // `elapsed < CLPC_BUSY_WINDOW_NS` (200 ms), keeping the `high_duty` math
                // strictly in `u64` without overflow or emitting `__udivti3` on ARM64.
                if elapsed >= CLPC_BUSY_WINDOW_NS {
                    return Some(win_rem);
                }
                // Early lift triggers in `sample()` when either:
                // 1) `long_run`: continuous busy run reaches `CLPC_BUSY_LONG_NS`, or
                // 2) `high_duty`: `elapsed + dt >= CLPC_BUSY_LONG_NS` AND
                //    `(actual_busy + dt) * 1000 / (elapsed + dt) >= CLPC_BUSY_LIFT_PERMILLE`.
                // Compute the exact earliest `dt` where either can become true so light paced
                // workloads during `[CLPC_BUSY_LONG_NS, CLPC_BUSY_WINDOW_NS)` do not spin-poll
                // at 1 ms (1000 Hz) when neither lift threshold can be reached soon.
                let long_rem = CLPC_BUSY_LONG_NS.saturating_sub(
                    now.saturating_sub(self.continuous_since.unwrap_or(now)),
                );
                let in_flight = self.busy_since.map_or(0, |s| now.saturating_sub(s));
                let actual_busy = self.busy_ns.saturating_add(in_flight);
                let lift_p = u64::from(CLPC_BUSY_LIFT_PERMILLE);
                let target = lift_p * elapsed;
                let current = actual_busy.saturating_mul(1000);
                let duty_dt = if current >= target {
                    0
                } else {
                    (target - current).div_ceil(1000 - lift_p)
                };
                let high_duty_rem = CLPC_BUSY_LONG_NS.saturating_sub(elapsed).max(duty_dt);
                let lift_rem = long_rem.min(high_duty_rem).max(1_000_000);
                return Some(win_rem.min(lift_rem));
            }
            return Some(win_rem);
        }
        let idle_at = self.idle_since?;
        let idle_rem = CLPC_BUSY_IDLE_RESET_NS
            .saturating_sub(now.saturating_sub(idle_at))
            .max(1_000_000);
        if let Some(start) = self.window_start {
            let win_rem = CLPC_BUSY_WINDOW_NS
                .saturating_sub(now.saturating_sub(start))
                .max(1_000_000);
            Some(idle_rem.min(win_rem))
        } else {
            Some(idle_rem)
        }
    }

    /// Timestamp until which hot-path publication can skip taking `classic_power.lock()`.
    pub(crate) fn steady_until(&self) -> Option<u64> {
        if self.busy_since.is_some() && !self.below_top {
            self.window_start.map(|s| s.saturating_add(CLPC_BUSY_WINDOW_NS))
        } else {
            None
        }
    }
}

/// Full firmware performance effort (16.16 fixed point, 1.0).
pub(crate) const FULL_EFFORT: u32 = 0x10000;
/// Hold window after the last host waiter before M5 effort drops back to 0 (40 ms).
///
/// Spans 25–60+ FPS frame intervals so once-per-frame fence waits do not drop effort
/// mid-frame, while still decaying below `AURORA_CLPC_IDLE_MS` (50 ms) when idle.
pub(crate) const EFFORT_IDLE_HOLD_NS: u64 = 40_000_000;
/// Refresh cadence for `last_wait_ns` while a host waiter remains continuously blocked (5 ms).
pub(crate) const EFFORT_FASTPATH_REFRESH_NS: u64 = 5_000_000;

/// Demand-based M5 firmware performance effort tracker.
///
/// Light paced work (such as desktop compositing without a blocked host waiter or sustained
/// GPU workload) publishes effort `0`, letting the M5 firmware keep the GPU at its base
/// operating point instead of pinning maximum clocks between frames. Any host waiter on an
/// exported submission fence (`waited`), any host waiter on a pure-compute submission
/// (`compute_waited`), or sustained GPU execution (`bound`, via
/// [`crate::fw::FeedDetector::sustained`]) lifts effort to [`FULL_EFFORT`], held for
/// [`EFFORT_IDLE_HOLD_NS`] after the last waiter across submit-and-wait loop turnarounds.
pub(crate) struct M5Effort {
    waited: bool,
    seen_waits: u64,
    last_wait_ns: u64,
    compute_waited: bool,
    seen_compute_waits: u64,
    last_compute_wait_ns: u64,
    bound: bool,
    run_full: bool,
}

impl M5Effort {
    pub(crate) const fn new() -> Self {
        Self {
            waited: false,
            seen_waits: 0,
            last_wait_ns: 0,
            compute_waited: false,
            seen_compute_waits: 0,
            last_compute_wait_ns: 0,
            bound: false,
            run_full: false,
        }
    }

    pub(crate) fn reset(&mut self) {
        self.waited = false;
        self.last_wait_ns = 0;
        self.compute_waited = false;
        self.last_compute_wait_ns = 0;
        self.bound = false;
        self.run_full = false;
    }

    pub(crate) fn note_waiters(&mut self, now_ns: u64, (waiters, waits): (u32, u64)) -> bool {
        if waiters > 0 || waits != self.seen_waits {
            self.last_wait_ns = now_ns.max(1);
        }
        self.seen_waits = waits;
        let waited = self.last_wait_ns != 0
            && now_ns.saturating_sub(self.last_wait_ns) < EFFORT_IDLE_HOLD_NS;
        let changed = waited != self.waited;
        self.waited = waited;
        changed
    }

    pub(crate) fn note_compute_waiters(
        &mut self,
        now_ns: u64,
        (waiters, waits): (u32, u64),
    ) -> bool {
        if waiters > 0 || waits != self.seen_compute_waits {
            self.last_compute_wait_ns = now_ns.max(1);
        }
        self.seen_compute_waits = waits;
        let compute_waited = self.last_compute_wait_ns != 0
            && now_ns.saturating_sub(self.last_compute_wait_ns) < EFFORT_IDLE_HOLD_NS;
        let changed = compute_waited != self.compute_waited;
        self.compute_waited = compute_waited;
        changed
    }

    pub(crate) fn note_bound(&mut self, bound: bool) -> bool {
        let changed = bound != self.bound;
        self.bound = bound;
        changed
    }

    pub(crate) fn desired_effort(&self) -> u32 {
        if self.waited || self.bound || self.compute_waited {
            FULL_EFFORT
        } else {
            0
        }
    }

    /// Record the effort published for the current submission so periodic active-work keepalives
    /// preserve `FULL_EFFORT` while a heavy pass stays continuously in flight past the linger
    /// windows, without lifting light unwaited passes.
    pub(crate) fn note_published(&mut self, effort: u32) {
        self.run_full = effort == FULL_EFFORT;
    }

    /// Effort to publish on an active-work SKSM CLPC keepalive tick while work remains in flight.
    pub(crate) fn keepalive_effort(&mut self) -> u32 {
        if self.desired_effort() == FULL_EFFORT {
            self.run_full = true;
        }
        if self.run_full {
            FULL_EFFORT
        } else {
            0
        }
    }

    /// Monotonic deadline (`now_ns`) until which [`M5EffortFastpath`] can return `effort`
    /// without taking `m5_effort.lock()`.
    pub(crate) fn fastpath_valid_until(
        &self,
        now_ns: u64,
        effort: u32,
        waiters: (u32, u64),
        compute_waiters: (u32, u64),
    ) -> u64 {
        if effort == 0 {
            return u64::MAX;
        }
        if waiters.0 > 0 || compute_waiters.0 > 0 {
            return now_ns.saturating_add(EFFORT_FASTPATH_REFRESH_NS);
        }
        if self.bound {
            return u64::MAX;
        }
        let w_exp = if self.waited {
            self.last_wait_ns.saturating_add(EFFORT_IDLE_HOLD_NS)
        } else {
            0
        };
        let cw_exp = if self.compute_waited {
            self.last_compute_wait_ns.saturating_add(EFFORT_IDLE_HOLD_NS)
        } else {
            0
        };
        w_exp.max(cw_exp)
    }
}

/// Lock-free steady-state cache for [`M5Effort`], avoiding `m5_effort` spinlock acquisition on
/// submissions when neither effort nor waiter hold deadlines need to update.
pub(crate) struct M5EffortFastpath {
    seq: AtomicU32,
    effort: AtomicU32,
    valid_until_ns: AtomicU64,
    seen_waits: AtomicU64,
    seen_compute_waits: AtomicU64,
    bound: AtomicBool,
}

impl M5EffortFastpath {
    const INVALID: u32 = u32::MAX;

    pub(crate) const fn new() -> Self {
        Self {
            seq: AtomicU32::new(0),
            effort: AtomicU32::new(Self::INVALID),
            valid_until_ns: AtomicU64::new(0),
            seen_waits: AtomicU64::new(0),
            seen_compute_waits: AtomicU64::new(0),
            bound: AtomicBool::new(false),
        }
    }

    /// Invalidate the cached state. Caller must hold `m5_effort.lock()`.
    pub(crate) fn invalidate(&self) {
        let s = self.seq.load(Ordering::Relaxed);
        let odd = s.wrapping_add(1) | 1;
        self.seq.store(odd, Ordering::Relaxed);
        core::sync::atomic::fence(Ordering::Release);
        self.effort.store(Self::INVALID, Ordering::Relaxed);
        self.valid_until_ns.store(0, Ordering::Relaxed);
        let next = odd.wrapping_add(1);
        self.seq.store(if next == 0 { 2 } else { next }, Ordering::Release);
    }

    /// Publish a freshly computed effort snapshot. Caller must hold `m5_effort.lock()`.
    pub(crate) fn publish(
        &self,
        effort: u32,
        valid_until_ns: u64,
        seen_waits: u64,
        seen_compute_waits: u64,
        bound: bool,
    ) {
        let s = self.seq.load(Ordering::Relaxed);
        let odd = s.wrapping_add(1) | 1;
        self.seq.store(odd, Ordering::Relaxed);
        core::sync::atomic::fence(Ordering::Release);
        self.effort.store(effort, Ordering::Relaxed);
        self.valid_until_ns.store(valid_until_ns, Ordering::Relaxed);
        self.seen_waits.store(seen_waits, Ordering::Relaxed);
        self.seen_compute_waits.store(seen_compute_waits, Ordering::Relaxed);
        self.bound.store(bound, Ordering::Relaxed);
        let next = odd.wrapping_add(1);
        self.seq.store(if next == 0 { 2 } else { next }, Ordering::Release);
    }

    /// Lock-free read of steady-state `(effort, seen_waits)` if no state transition is due.
    #[inline]
    pub(crate) fn try_fast(
        &self,
        now_ns: u64,
        bound: bool,
        waiters: (u32, u64),
        compute_waiters: (u32, u64),
    ) -> Option<(u32, u64)> {
        let s1 = self.seq.load(Ordering::Acquire);
        if s1 == 0 || (s1 & 1) != 0 {
            return None;
        }
        let effort = self.effort.load(Ordering::Relaxed);
        let valid_until_ns = self.valid_until_ns.load(Ordering::Relaxed);
        let seen_waits = self.seen_waits.load(Ordering::Relaxed);
        let seen_compute_waits = self.seen_compute_waits.load(Ordering::Relaxed);
        let cached_bound = self.bound.load(Ordering::Relaxed);
        core::sync::atomic::fence(Ordering::Acquire);
        if self.seq.load(Ordering::Relaxed) != s1 {
            return None;
        }
        if effort == Self::INVALID || bound != cached_bound {
            return None;
        }
        if waiters.1 != seen_waits || compute_waiters.1 != seen_compute_waits {
            return None;
        }
        if effort == 0 {
            if waiters.0 != 0 || compute_waiters.0 != 0 {
                return None;
            }
            return Some((0, waiters.1));
        }
        if now_ns < valid_until_ns {
            if (waiters.0 != 0 || compute_waiters.0 != 0) && valid_until_ns == u64::MAX {
                return None;
            }
            return Some((effort, waiters.1));
        }
        None
    }
}

/// Effort value to publish on submission for M5 (`is_m5 = true`) vs other SKSM chips.
pub(crate) fn m5_submission_effort(is_m5: bool, effort: &M5Effort) -> u32 {
    if is_m5 {
        effort.desired_effort()
    } else {
        FULL_EFFORT
    }
}
