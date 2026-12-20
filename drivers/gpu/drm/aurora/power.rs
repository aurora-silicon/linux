// SPDX-License-Identifier: GPL-2.0-only

//! The Classic utilization governor, as stock drm/asahi's (`g16/power/policy.rs`, driven by
//! `g16/power.rs` `service_power`). The Classic firmware runs the GPU at the performance state
//! the host publishes in three GLOBALS selectors, busy or not, so the host requests one from the
//! GPU's busy share of each window: up to the top state under load, down to the floor when idle.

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
            let idle_window = now.wrapping_sub(self.window_ns);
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
        let window = now.wrapping_sub(self.window_ns);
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
            .then(|| self.window_ns.wrapping_add(WINDOW_NS))
    }

    pub(crate) fn next_check(&self, now: u64, limit: u32) -> Option<u64> {
        let into = now.wrapping_sub(self.window_ns);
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

/// Per-window Classic GPU busy-share tracker (0..=1000 permille) driving CLPC's
/// GPU memory/fabric ladder on publication, periodic service, drain, and fail-stop.
pub(crate) struct ClpcBusyShare {
    window_start: Option<u64>,
    busy_since: Option<u64>,
    continuous_since: Option<u64>,
    idle_since: Option<u64>,
    busy_ns: u64,
    below_top: bool,
}

impl ClpcBusyShare {
    pub(crate) const fn new() -> Self {
        Self {
            window_start: None,
            busy_since: None,
            continuous_since: None,
            idle_since: None,
            busy_ns: 0,
            below_top: false,
        }
    }

    pub(crate) fn clear_active(&mut self) {
        self.window_start = None;
        self.busy_since = None;
        self.continuous_since = None;
        self.idle_since = None;
        self.busy_ns = 0;
        self.below_top = false;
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
            self.clear_active();
            true
        } else {
            false
        }
    }

    fn busy(&mut self, now: u64) -> Option<u32> {
        if self.busy_since.is_none() {
            self.idle_since = None;
            if self.window_start.is_none() {
                self.window_start = Some(now);
                self.busy_ns = 0;
            }
            self.busy_since = Some(now);
            self.continuous_since = Some(now);
        }
        if self.below_top && self.is_long_run(now) {
            self.below_top = false;
            Some(1000)
        } else {
            None
        }
    }

    fn idle(&mut self, now: u64) {
        if let Some(since) = self.busy_since.take() {
            self.busy_ns = self.busy_ns.saturating_add(now.saturating_sub(since));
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
                    return Some(ClpcBusyAction::Set(1000));
                }
            }
            return None;
        }
        if let Some(since) = self.busy_since.as_mut() {
            self.busy_ns = self.busy_ns.saturating_add(now.saturating_sub(*since));
            *since = now;
        }
        let busy = self.busy_ns;
        self.busy_ns = 0;
        self.window_start = Some(now);
        if elapsed > CLPC_BUSY_WINDOW_MAX_NS && !long_run {
            self.below_top = false;
            return Some(ClpcBusyAction::Clear);
        }
        let permille = if long_run { 1000 } else { permille_of(busy, elapsed) };
        self.below_top = permille < 1000;
        Some(ClpcBusyAction::Set(permille))
    }

    /// Record a Classic work publication at `now`.
    pub(crate) fn on_publish(&mut self, now: u64) -> Option<ClpcBusyAction> {
        let cleared = self.resume_if_stale(now);
        let lifted = self.busy(now).map(ClpcBusyAction::Set);
        let sampled = self.sample(now, true);
        sampled.or(lifted).or(cleared.then_some(ClpcBusyAction::Clear))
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
            self.clear_active();
            return Some(ClpcBusyAction::Clear);
        }
        self.sample(now, active)
    }

    /// Deadline in ns from `now` for the next window close, early lift, or idle clear.
    pub(crate) fn next_check(&self, now: u64) -> Option<u64> {
        if self.busy_since.is_some() {
            let start = self.window_start?;
            let win_rem = CLPC_BUSY_WINDOW_NS
                .saturating_sub(now.saturating_sub(start))
                .max(1_000_000);
            if self.below_top {
                let ref_start = self.continuous_since.unwrap_or(start).min(start);
                let lift_rem = CLPC_BUSY_LONG_NS
                    .saturating_sub(now.saturating_sub(ref_start))
                    .max(1_000_000);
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
            self.window_start.map(|s| s.wrapping_add(CLPC_BUSY_WINDOW_NS))
        } else {
            None
        }
    }
}

/// Native SKSM firmware idle power-off delay (ms); DT values at or below this leave the host
/// idle-power hold disabled.
pub(crate) const SKSM_FW_IDLE_OFF_MS: u32 = 2;
/// Upper bound for DT `apple,idle-off-delay-ms` (matching the existing idle-delay policy).
pub(crate) const SKSM_IDLE_OFF_MAX_MS: u32 = 1000;

/// Validate an optional DT `apple,idle-off-delay-ms` value for SKSM GPUs.
/// Missing DT property preserves the native 2 ms firmware delay; out-of-range values fail closed.
pub(crate) fn sksm_idle_off_delay_ms(dt_ms: Option<u32>) -> kernel::error::Result<u32> {
    let ms = dt_ms.unwrap_or(SKSM_FW_IDLE_OFF_MS);
    if !(SKSM_FW_IDLE_OFF_MS..=SKSM_IDLE_OFF_MAX_MS).contains(&ms) {
        return Err(kernel::error::code::EINVAL);
    }
    Ok(ms)
}

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub(crate) enum SksmIdleHoldAction {
    None,
    /// Assert `DEVCTL_IDLE_POWER_OFF(0)` (keep cores powered) for streaming work.
    Assert,
    /// Release streaming hold; post `DEVCTL_IDLE_POWER_OFF(1)` if no render hold remains.
    Release,
    /// Recheck after the given delay in milliseconds.
    Rearm(u32),
}

/// Serialized coordinator for SKSM `DEVCTL_IDLE_POWER_OFF` transitions across both render-pair
/// registration (`hold_render_power`) and DT-configured streaming idle holds
/// (`apple,idle-off-delay-ms`). Keeping both callers in one state machine guarantees neither can
/// drop the other's keep-powered hold or emit out-of-order `AllowPowerOff` records.
pub(crate) struct SksmIdlePowerState {
    render_holds: u32,
    stream_held: bool,
    hw_held: bool,
    release_pending: bool,
    seen_submissions: u64,
    idle_since_ns: Option<u64>,
}

impl SksmIdlePowerState {
    pub(crate) const fn new() -> Self {
        Self {
            render_holds: 0,
            stream_held: false,
            hw_held: false,
            release_pending: false,
            seen_submissions: 0,
            idle_since_ns: None,
        }
    }

    pub(crate) const fn is_hw_held(&self) -> bool {
        self.hw_held
    }

    pub(crate) const fn is_stream_held(&self) -> bool {
        self.stream_held
    }

    pub(crate) const fn has_render_holds(&self) -> bool {
        self.render_holds > 0
    }

    pub(crate) fn on_render_hold_acquired(&mut self) {
        self.render_holds = self.render_holds.saturating_add(1);
        self.hw_held = true;
        self.release_pending = false;
    }

    /// Drop one render-registration hold. Returns `true` iff firmware should now be returned to
    /// `DEVCTL_IDLE_POWER_OFF(1)`.
    pub(crate) fn on_render_hold_released(&mut self) -> bool {
        self.render_holds = self.render_holds.saturating_sub(1);
        self.render_holds == 0 && !self.stream_held && self.hw_held
    }

    pub(crate) fn on_hw_released(&mut self) {
        self.hw_held = false;
        self.release_pending = false;
    }

    pub(crate) fn on_hw_release_failed(&mut self) {
        self.hw_held = true;
        self.release_pending = true;
    }

    pub(crate) const fn should_retry_release(&self) -> bool {
        self.release_pending && self.render_holds == 0 && !self.stream_held && self.hw_held
    }

    /// Step the streaming idle-hold policy at `now_ns` with current `in_flight`, monotonic
    /// `submissions` counter, and `last_activity_ns` (recorded on submit and drain).
    pub(crate) fn step_stream(
        &mut self,
        now_ns: u64,
        in_flight: bool,
        submissions: u64,
        last_activity_ns: u64,
        hold_ms: u32,
    ) -> SksmIdleHoldAction {
        let enabled = hold_ms > SKSM_FW_IDLE_OFF_MS;
        let fresh = submissions != self.seen_submissions;
        self.seen_submissions = submissions;
        if in_flight {
            self.idle_since_ns = None;
        }
        if !self.stream_held {
            return if enabled && (in_flight || fresh) {
                SksmIdleHoldAction::Assert
            } else {
                SksmIdleHoldAction::None
            };
        }
        if in_flight {
            return SksmIdleHoldAction::Rearm(hold_ms);
        }
        if !enabled {
            return SksmIdleHoldAction::Release;
        }
        let act = if last_activity_ns == 0 {
            now_ns.max(1)
        } else {
            last_activity_ns.min(now_ns).max(1)
        };
        let since = if fresh {
            self.idle_since_ns = Some(act);
            act
        } else {
            *self.idle_since_ns.get_or_insert(act)
        };
        let hold_ns = u64::from(hold_ms) * 1_000_000;
        let idle = now_ns.saturating_sub(since);
        if idle >= hold_ns {
            SksmIdleHoldAction::Release
        } else {
            let rem_ms = (hold_ns - idle).div_ceil(1_000_000).clamp(1, u64::from(hold_ms)) as u32;
            SksmIdleHoldAction::Rearm(rem_ms)
        }
    }

    pub(crate) fn on_stream_asserted(
        &mut self,
        now_ns: u64,
        in_flight: bool,
        last_activity_ns: u64,
        hw_asserted: bool,
    ) {
        self.stream_held = true;
        self.idle_since_ns = (!in_flight).then(|| {
            if last_activity_ns == 0 {
                now_ns.max(1)
            } else {
                last_activity_ns.min(now_ns).max(1)
            }
        });
        if hw_asserted {
            self.hw_held = true;
            self.release_pending = false;
        }
    }

    /// Clear the streaming hold. Returns `true` iff firmware should now be returned to
    /// `DEVCTL_IDLE_POWER_OFF(1)`.
    pub(crate) fn on_stream_released(&mut self) -> bool {
        self.stream_held = false;
        self.idle_since_ns = None;
        self.render_holds == 0 && self.hw_held
    }
}
