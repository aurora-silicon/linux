// SPDX-License-Identifier: GPL-2.0-only

//! The Classic utilization governor, as stock drm/asahi's (`g16/power/policy.rs`, driven by
//! `g16/power.rs` `service_power`). The Classic firmware runs the GPU at the performance state
//! the host publishes in three GLOBALS selectors, busy or not, so the host requests one from the
//! GPU's busy share of each window: up to the top state under load, down to the floor when idle.

use core::sync::atomic::{AtomicU64, Ordering};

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
pub(crate) const BURST_GAP_NS: u64 = 2_000_000;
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

    /// A queued publication need not wait for a utilization window. Treat
    /// the boost as transient so a short batch cannot pin the next frame.
    pub(crate) fn publication_target(&self, target: u32, limit: u32, queued: bool) -> u32 {
        if queued && self.is_busy() {
            self.top.min(limit)
        } else {
            target.min(limit)
        }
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
/// Idle gap after drain long enough to forget the prior busy share so a new isolated
/// redraw starts at the bottom ladder column, while paced streams preserve their window.
pub(crate) const CLPC_BUSY_IDLE_RESET_NS: u64 = 100_000_000;
/// Continuous busy run duration (or partial-window high-duty span) that lifts CLPC
/// immediately to 1000 permille while below the top column.
pub(crate) const CLPC_BUSY_LONG_NS: u64 = 50_000_000;
/// Measured busy share required over at least `CLPC_BUSY_LONG_NS` for an early lift.
const CLPC_BUSY_LIFT_PERMILLE: u32 = 800;
/// Wall-time share at or above which `ClpcBusyShare` reports wall time directly,
/// guarding heavy workloads against under-reporting from out-of-order pass retirements.
const CLPC_BUSY_EXEC_WALL_GUARD_PERMILLE: u32 = 500;

/// Action to apply to the CLPC GPU busy-share input strictly outside `classic_power.lock()`.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub(crate) enum ClpcBusyAction {
    /// Publish a measured or lifted busy share (0..=1000 permille).
    Set(u32),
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

/// Unmeasured cold-start state for [`ClpcBusyShare`].
///
/// After genuine idle (`>= CLPC_BUSY_IDLE_RESET_NS`), boot, or quiesce, no busy-share
/// window has been measured yet. Instead of asking CLPC for the top memory step on
/// every isolated desktop redraw, an unqueued cold kick starts at `Set(0)` (the bottom
/// ladder column) and lifts back to `Clear` (top column) as soon as work is queued,
/// batched, sustained, waited on, overlaps in flight, arrives back-to-back
/// (`< BURST_GAP_NS`), or stays active for `>= BURST_GAP_NS`.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
enum ColdVote {
    /// A measured busy-share window or an explicit top-column lift owns CLPC.
    None,
    /// No measured window yet; isolated short passes stay at `Set(0)`.
    Low,
    /// A cold pass exceeded `BURST_GAP_NS` and drained before service lifted;
    /// avoid spiking CLPC while idle, but lift to top on the next publish in this window.
    LiftOnPublish,
}

/// Per-window GPU busy-share tracker (0..=1000 permille) driving CLPC's
/// GPU memory/fabric ladder on poke, publication, periodic service, drain, and fail-stop.
pub(crate) struct ClpcBusyShare {
    window_start: Option<u64>,
    busy_since: Option<u64>,
    continuous_since: Option<u64>,
    previous_run_ns: u64,
    isolated: bool,
    idle_since: Option<u64>,
    busy_ns: u64,
    exec_ns: u64,
    has_measured_exec: bool,
    unmeasured_pass: bool,
    below_top: bool,
    cold: ColdVote,
    clpc_seeded_low: bool,
}

impl ClpcBusyShare {
    pub(crate) const fn new() -> Self {
        Self {
            window_start: None,
            busy_since: None,
            continuous_since: None,
            previous_run_ns: 0,
            isolated: false,
            idle_since: None,
            busy_ns: 0,
            exec_ns: 0,
            has_measured_exec: false,
            unmeasured_pass: false,
            below_top: true,
            cold: ColdVote::Low,
            clpc_seeded_low: false,
        }
    }

    fn reset_window(&mut self) {
        self.window_start = None;
        self.busy_since = None;
        self.continuous_since = None;
        self.previous_run_ns = 0;
        self.isolated = false;
        self.idle_since = None;
        self.busy_ns = 0;
        self.exec_ns = 0;
        self.has_measured_exec = false;
        self.unmeasured_pass = false;
        self.below_top = true;
        self.cold = ColdVote::Low;
    }

    pub(crate) fn clear_active(&mut self) {
        self.reset_window();
        self.clpc_seeded_low = false;
    }

    fn lift_cold_to_top(&mut self) -> ClpcBusyAction {
        self.cold = ColdVote::None;
        self.below_top = false;
        self.clpc_seeded_low = false;
        ClpcBusyAction::Clear
    }

    fn seed_cold_low(&mut self) -> Option<ClpcBusyAction> {
        self.cold = ColdVote::Low;
        self.below_top = true;
        if self.clpc_seeded_low {
            None
        } else {
            self.clpc_seeded_low = true;
            Some(ClpcBusyAction::Set(0))
        }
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
        }
        if unmeasured {
            self.unmeasured_pass = true;
        }
    }

    fn is_long_run(&self, now: u64) -> bool {
        self.continuous_since
            .is_some_and(|start| now.saturating_sub(start) >= CLPC_BUSY_LONG_NS)
    }

    fn resume_if_stale(&mut self, now: u64) -> bool {
        if self.busy_since.is_some() {
            return false;
        }
        let Some(since) = self.idle_since else {
            return false;
        };
        if now.saturating_sub(since) >= CLPC_BUSY_IDLE_RESET_NS {
            self.reset_window();
            true
        } else {
            false
        }
    }

    /// A short pass in a tight submit/wait loop is part of a burst. Only
    /// let isolated runs give back the active vote early on the last fence.
    pub(crate) fn light_run(&self, now: u64) -> bool {
        self.isolated && self.continuous_since.is_some_and(|start| {
            now.saturating_sub(start) < BURST_GAP_NS
        })
    }

    pub(crate) fn run_ns(&self, now: u64) -> u64 {
        self.continuous_since.map_or(0, |start| now.saturating_sub(start))
    }

    // Revisit an unknown pass after one burst gap. Once a paced stream
    // establishes a duration, allow that much work plus the same margin
    // before boosting. Cap the delay at half a governor window. A refill
    // without an idle gap gets the short deadline again.
    fn ramp_remaining(&self, now: u64) -> u64 {
        let previous = if self.isolated { self.previous_run_ns } else { 0 };
        let budget = previous.saturating_add(BURST_GAP_NS).min(WINDOW_NS / 2);
        budget.saturating_sub(self.run_ns(now))
    }

    pub(crate) fn boost_due(&self, now: u64) -> bool {
        self.ramp_remaining(now) == 0
    }

    /// Schedule one check per run. Keep the normal keepalive once boosted.
    pub(crate) fn ramp_check(&self, now: u64, next: Option<u64>) -> Option<u64> {
        let remaining = self.ramp_remaining(now);
        if remaining != 0 && self.continuous_since.is_some() {
            return classic_next_check(next, Some(remaining));
        }
        next
    }

    fn busy(&mut self, now: u64) -> Option<u32> {
        if self.busy_since.is_none() {
            self.isolated = self.idle_since
                .is_none_or(|end| now.saturating_sub(end) >= BURST_GAP_NS);
            self.idle_since = None;
            if self.window_start.is_none() {
                self.window_start = Some(now);
                self.busy_ns = 0;
                self.exec_ns = 0;
                self.has_measured_exec = false;
                self.unmeasured_pass = false;
            }
            self.busy_since = Some(now);
            self.continuous_since = Some(now);
        }
        if self.below_top && self.is_long_run(now) {
            self.cold = ColdVote::None;
            self.below_top = false;
            self.clpc_seeded_low = false;
            Some(1000)
        } else {
            None
        }
    }

    fn idle(&mut self, now: u64) {
        if let Some(since) = self.busy_since.take() {
            self.busy_ns = self.busy_ns.saturating_add(now.saturating_sub(since));
            self.previous_run_ns = self.run_ns(now);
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
            if active
                && (self.cold == ColdVote::LiftOnPublish
                    || (self.cold == ColdVote::Low && !self.light_run(now)))
            {
                return Some(self.lift_cold_to_top());
            }
            if self.below_top && active {
                let in_flight = self.busy_since.map_or(0, |s| now.saturating_sub(s));
                let actual_busy = self.busy_ns.saturating_add(in_flight);
                let high_duty = elapsed >= CLPC_BUSY_LONG_NS
                    && permille_of(actual_busy, elapsed) >= CLPC_BUSY_LIFT_PERMILLE;
                if long_run || high_duty {
                    self.cold = ColdVote::None;
                    self.below_top = false;
                    self.clpc_seeded_low = false;
                    return Some(ClpcBusyAction::Set(1000));
                }
            }
            return None;
        }
        let in_flight = self.busy_since.map_or(0, |s| now.saturating_sub(s));
        if let Some(since) = self.busy_since.as_mut() {
            self.busy_ns = self.busy_ns.saturating_add(in_flight);
            *since = now;
        }
        let busy = self.busy_ns;
        let exec_ns = self.exec_ns.saturating_add(in_flight);
        let has_measured = self.has_measured_exec;
        let unmeasured = self.unmeasured_pass;
        self.busy_ns = 0;
        self.exec_ns = 0;
        self.has_measured_exec = false;
        self.unmeasured_pass = false;
        self.window_start = Some(now);
        if elapsed > CLPC_BUSY_WINDOW_MAX_NS && !long_run {
            return Some(self.lift_cold_to_top());
        }
        let wall = permille_of(busy, elapsed);
        let exec = permille_of(exec_ns, elapsed);
        let permille = if long_run {
            1000
        } else if wall >= CLPC_BUSY_EXEC_WALL_GUARD_PERMILLE || unmeasured || !has_measured {
            wall
        } else {
            wall.min(exec)
        };
        self.cold = ColdVote::None;
        self.below_top = permille < 1000;
        self.clpc_seeded_low = permille == 0;
        Some(ClpcBusyAction::Set(permille))
    }

    /// Prepare the CLPC busy-share input before waking CLPC on a new kick.
    ///
    /// Isolated unqueued cold kicks (`!urgent`) seed `Set(0)` before CLPC wakes so
    /// unmeasured idle redraws never ask for the top memory step (and skip no-op wakes
    /// where column 0 is zero). Queued, batched, sustained, waited (`urgent`),
    /// overlapping, or back-to-back (`< BURST_GAP_NS`) kicks lift immediately back to
    /// `Clear` (top column) before CLPC wakes.
    pub(crate) fn on_poke(&mut self, now: u64, urgent: bool) -> Option<ClpcBusyAction> {
        let stale = self.resume_if_stale(now);
        if self.window_start.is_none() {
            return if urgent {
                if stale || self.cold != ColdVote::None || self.clpc_seeded_low {
                    Some(self.lift_cold_to_top())
                } else {
                    None
                }
            } else {
                self.seed_cold_low()
            };
        }
        match self.cold {
            ColdVote::None => None,
            ColdVote::LiftOnPublish => Some(self.lift_cold_to_top()),
            ColdVote::Low => {
                let back_to_back = self
                    .idle_since
                    .is_some_and(|end| now.saturating_sub(end) < BURST_GAP_NS);
                if urgent || self.busy_since.is_some() || back_to_back {
                    Some(self.lift_cold_to_top())
                } else {
                    self.seed_cold_low()
                }
            }
        }
    }

    /// Record a GPU work publication at `now`.
    pub(crate) fn on_publish(&mut self, now: u64) -> Option<ClpcBusyAction> {
        let _stale = self.resume_if_stale(now);
        let overlapping = self.busy_since.is_some();
        let lifted = self.busy(now).map(ClpcBusyAction::Set);
        let cold_action = match self.cold {
            ColdVote::None => None,
            ColdVote::LiftOnPublish => Some(self.lift_cold_to_top()),
            ColdVote::Low if overlapping || !self.isolated => Some(self.lift_cold_to_top()),
            ColdVote::Low => self.seed_cold_low(),
        };
        let sampled = self.sample(now, true);
        sampled.or(lifted).or(cold_action)
    }

    /// Record GPU work drain at `now`.
    pub(crate) fn on_drain(&mut self, now: u64) -> Option<ClpcBusyAction> {
        if self.busy_since.is_some() && self.cold == ColdVote::Low && !self.light_run(now) {
            self.cold = ColdVote::LiftOnPublish;
        }
        self.idle(now);
        self.sample(now, false)
    }

    /// Periodic power-service tick at `now`.
    pub(crate) fn on_service(&mut self, now: u64, active: bool) -> Option<ClpcBusyAction> {
        if !active
            && self
                .idle_since
                .is_some_and(|since| now.saturating_sub(since) >= CLPC_BUSY_IDLE_RESET_NS)
        {
            self.reset_window();
            return self.seed_cold_low();
        }
        self.sample(now, active)
    }

    /// Deadline in ns from `now` for the next window close, early lift, or idle reset.
    pub(crate) fn next_check(&self, now: u64) -> Option<u64> {
        if self.busy_since.is_some() {
            let start = self.window_start?;
            let elapsed = now.saturating_sub(start);
            let win_rem = CLPC_BUSY_WINDOW_NS.saturating_sub(elapsed).max(1_000_000);
            if self.cold == ColdVote::Low {
                let run_elapsed = now.saturating_sub(self.continuous_since.unwrap_or(now));
                let cold_rem = BURST_GAP_NS.saturating_sub(run_elapsed).max(1_000_000);
                return Some(win_rem.min(cold_rem));
            }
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

/// Fraction of the available effort range to request, using the same
/// low and high utilization thresholds as Classic demand.
pub(crate) fn load_effort(action: ClpcBusyAction) -> u32 {
    let ClpcBusyAction::Set(share) = action else { return 0 };
    share.clamp(100, 700).saturating_sub(100) * FULL_EFFORT / 600
}

/// First active state above base as a fraction of top, rounded up in 16.16.
/// Both tables have an off row and a base at index one. Some single-ASC
/// tables omit the intermediate rung and jump at least 50% above base.
/// Let firmware choose the light state there, as in drm/asahi/g17.
pub(crate) fn active_effort(mhz: &[u32], allow_coarse_base: bool) -> u32 {
    let [0, base, active, .., top] = mhz else { return FULL_EFFORT };
    if *base == 0 || active <= base || active > top {
        return FULL_EFFORT;
    }
    if allow_coarse_base && active - base >= base.div_ceil(2) {
        return 0;
    }
    (u64::from(*active) * u64::from(FULL_EFFORT)).div_ceil(u64::from(*top)) as u32
}

/// Reuse the governor's burst threshold for outstanding work.
pub(crate) fn deep_queue(depth: usize) -> bool {
    depth >= BURST_STREAK_ON as usize
}

/// Only treat fan-out across queues as a backlog when several clients
/// are blocked too. Avoid sampling global fence counters on a light kick.
pub(crate) fn queue_pressure(kicks: u32, slots: u32, waiters: impl FnOnce() -> u32) -> bool {
    deep_queue(kicks as usize) || (deep_queue(slots as usize) && deep_queue(waiters() as usize))
}

/// Short-term demand between completed CLPC windows. The deadline is
/// shared by doorbells and the active-work timer. A real drain ends
/// the boost, except for the idle time compatible with 70% busy.
pub(crate) struct SksmEffort {
    boost_until_ns: AtomicU64,
}

impl SksmEffort {
    pub(crate) const fn new() -> Self {
        Self { boost_until_ns: AtomicU64::new(0) }
    }

    pub(crate) fn reset(&self) {
        self.boost_until_ns.store(0, Ordering::Release);
    }

    pub(crate) fn drain(&self, now: u64, run: u64, idle: impl FnOnce() -> bool) {
        // busy / (busy + idle) >= 7/10. Ignore short client/compositor
        // handoffs and bound the history even after a very long dispatch.
        let until = if run >= BURST_GAP_NS {
            let grace = (run.saturating_mul(3) / 7).min(SKSM_CLPC_KEEPALIVE_NS);
            now.saturating_add(grace)
        } else {
            0
        };
        // A kick may boost before installing its first stamp. Sample the
        // deadline before rechecking the gate and slots. If a new boost
        // races that check, leave it intact and let its own drain expire it.
        let old = self.boost_until_ns.load(Ordering::Acquire);
        if old != until && idle() {
            let _ = self.boost_until_ns.compare_exchange(
                old, until, Ordering::Release, Ordering::Relaxed,
            );
        }
    }

    pub(crate) fn boost(&self, now: u64) {
        // Also expire a kick which failed before it could publish a slot.
        let until = now.saturating_add(SKSM_CLPC_KEEPALIVE_NS);
        self.boost_until_ns.fetch_max(until, Ordering::Release);
    }

    pub(crate) fn request(&self, now: u64, floor: u32, load: u32, urgent: bool) -> u32 {
        let until = self.boost_until_ns.load(Ordering::Acquire);
        if urgent || now < until {
            // Carry a fast refill through the current run. Do not dirty
            // the cache line on every kick in a saturated stream.
            if until <= now.saturating_add(SKSM_CLPC_KEEPALIVE_NS / 2) {
                self.boost(now);
            }
            return FULL_EFFORT;
        }
        // Interpolate *above* the calibrated active OPP. Taking the
        // maximum of two absolute floors flattens the low end of the curve.
        let span = FULL_EFFORT - floor;
        floor + ((u64::from(span) * u64::from(load)) >> 16) as u32
    }
}
