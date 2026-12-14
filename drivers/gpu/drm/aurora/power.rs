// SPDX-License-Identifier: GPL-2.0-only

//! The Classic utilization governor, as stock drm/asahi's (`g16/power/policy.rs`, driven by
//! `g16/power.rs` `service_power`). The Classic firmware runs the GPU at the performance state
//! the host publishes in three GLOBALS selectors, busy or not, so the host requests one from the
//! GPU's busy share of each window: up to the top state under load, down to the floor when idle.

/// Highest selector any Classic table can have: S10 on the eleven-row J773g table (stock
/// policy.rs:11).
pub(crate) const PSTATE_MAX: u32 = 10;
/// Utilization window (the slow decay cadence) and the fast upward ramp window (policy.rs:15-21).
pub(crate) const WINDOW_NS: u64 = 20_000_000;
pub(crate) const RAMP_WINDOW_NS: u64 = 5_000_000;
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

/// Region C word holding the M5 host GPU power budget (mW) (`drm/asahi` `g17/thermal.rs`).
pub(crate) const REGION_C_POWER_BUDGET: usize = 0x88;
/// Policy reason written alongside a CLPC low-power target in M5 `status_config`.
pub(crate) const POWER_TARGET_REASON_LOW_POWER: u32 = 0x3120_0003;
/// Policy reason written when restoring the M5 `status_config`'s initial maximum target.
pub(crate) const POWER_TARGET_REASON_RESTORE: u32 = 0x3000_001d;

/// Fast host power-target offsets in M5 `status_config`: `[enable, target_mw, reason]`.
/// Common-interface builds (base M5 / G17P / G18G) place the block at `+0x128/+0x12c/+0x144`;
/// M5 Pro/Max (G17X) holds `0x28` extra bytes from `+0xec`, placing it at `+0x150/+0x154/+0x16c`
/// in both 26A428 and 26B123 layouts (`drm/asahi` `#5738` `6f5eaa7770d1`).
pub(crate) const fn m5_power_target_words(common26: bool) -> [usize; 3] {
    if common26 {
        [0x128, 0x12c, 0x144]
    } else {
        [0x150, 0x154, 0x16c]
    }
}

/// Fast host power-target state machine backed by M5 `status_config` words (`drm/asahi`
/// `d66564acbf5f`, `fbc9a7d6f44c`). Keeps low-power capping decoupled from Region C when the
/// firmware populates a non-zero initial target, while re-publishing if firmware initdata is
/// re-initialized after wake or recovery.
pub(crate) struct PowerTarget {
    maximum_mw: u32,
    published: Option<(u32, u32)>,
    engaged: bool,
}

impl PowerTarget {
    pub(crate) const fn new() -> Self {
        Self {
            maximum_mw: 0,
            published: None,
            engaged: false,
        }
    }

    pub(crate) fn apply(&mut self, cap_mw: u32, current_mw: u32) -> Option<(u32, u32)> {
        if !self.engaged {
            if cap_mw == 0 || current_mw == 0 || cap_mw >= current_mw {
                return None;
            }
            self.engaged = true;
            self.maximum_mw = current_mw;
            self.published = Some((current_mw, POWER_TARGET_REASON_RESTORE));
        } else if let Some((published_mw, _)) = self.published {
            if current_mw != published_mw {
                self.published = None;
            }
        }
        let desired = if cap_mw > 0 && cap_mw < self.maximum_mw {
            (cap_mw, POWER_TARGET_REASON_LOW_POWER)
        } else {
            (self.maximum_mw, POWER_TARGET_REASON_RESTORE)
        };
        if desired.1 == POWER_TARGET_REASON_RESTORE {
            self.engaged = false;
        }
        if self.published == Some(desired) {
            return None;
        }
        self.published = Some(desired);
        Some(desired)
    }

    pub(crate) const fn engaged(&self) -> bool {
        self.engaged
    }
}

/// Coordinated M5 CLPC low-power GPU cap controller combining `status_config` (`PowerTarget`)
/// with the Region C `+0x88` budget fallback when the firmware ships an unset (0) status-config
/// target as on M5 Pro/Max (`drm/asahi` `#5738` `fbc9a7d6f44c`).
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub(crate) struct M5CapWrites {
    pub(crate) status_target: Option<(u32, u32)>,
    pub(crate) region_c_budget: Option<u32>,
}

pub(crate) struct M5PowerCap {
    target: PowerTarget,
    region_c_max_mw: u32,
    region_c_published: Option<u32>,
    region_c_capped: bool,
}

impl M5PowerCap {
    pub(crate) const fn new() -> Self {
        Self {
            target: PowerTarget::new(),
            region_c_max_mw: 0,
            region_c_published: None,
            region_c_capped: false,
        }
    }

    pub(crate) const fn is_active(&self) -> bool {
        self.target.engaged() || self.region_c_capped
    }

    /// Evaluate the writes needed for CLPC `cap_mw` (0 when uncapped or idle), given the live
    /// `status_config` target word `status_mw` and Region C `+0x88` word `region_c_mw`.
    pub(crate) fn evaluate(
        &mut self,
        cap_mw: u32,
        status_mw: u32,
        region_c_mw: u32,
    ) -> M5CapWrites {
        /* Prefer status_config when firmware populates a non-zero target or a prior
         * status_config cap still needs restore; otherwise fall back to Region C (+0x88) so
         * M5 Pro/Max firmware images that ship +0x154 == 0 still honor CLPC low-power caps. */
        let use_status = status_mw != 0 || self.target.engaged();
        let status_target = if use_status {
            self.target.apply(cap_mw, status_mw)
        } else {
            None
        };
        let rc_cap = if use_status { 0 } else { cap_mw };
        let region_c_budget = self.apply_region_c(rc_cap, region_c_mw);
        M5CapWrites {
            status_target,
            region_c_budget,
        }
    }

    fn apply_region_c(&mut self, cap_mw: u32, current_mw: u32) -> Option<u32> {
        if !self.region_c_capped {
            if cap_mw == 0 || current_mw == 0 || cap_mw >= current_mw {
                return None;
            }
            self.region_c_capped = true;
            self.region_c_max_mw = current_mw;
            self.region_c_published = Some(current_mw);
        } else if let Some(published_mw) = self.region_c_published {
            if current_mw != published_mw {
                self.region_c_published = None;
            }
        }
        let desired = if cap_mw > 0 && cap_mw < self.region_c_max_mw {
            cap_mw
        } else {
            self.region_c_capped = false;
            self.region_c_max_mw
        };
        if self.region_c_published == Some(desired) {
            return None;
        }
        self.region_c_published = Some(desired);
        Some(desired)
    }
}
