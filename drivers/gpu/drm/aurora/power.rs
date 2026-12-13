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
