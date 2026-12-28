// SPDX-License-Identifier: GPL-2.0-only

//! AGX hardware statistics, pstate epochs, trace/stats rings, and frequency readout.

use super::*;

const STATS_RECORD_BYTES: usize = 18 * 4;

const STATS_RECORDS: u32 = 256;

const STATS_RING_FROM_STATE: usize = 0xafac0 - 0x280;

const CLASSIC_STATS_RING_FROM_STATE: usize = 0x0a000 - 0x000c0;

const STATS_TIMER_HZ: u64 = 24_000_000;

pub(crate) const STATS_UTIL_PERIOD_TICKS_8MS: u64 = 192_000;

pub(crate) const STATS_UTIL_PERIOD_TICKS_16MS: u64 = 384_000;

pub(crate) const STATS_UTIL_MAX_AGE_NS_8MS: u64 = 16_000_000;

pub(crate) const STATS_UTIL_MAX_AGE_NS_16MS: u64 = 32_000_000;

pub(super) const STATS_STATE_CAP: usize = 16;

pub(crate) const PSTATE_UNAVAILABLE: u32 = 0;

pub(crate) const PSTATE_VALID: u32 = 1;

pub(crate) const PSTATE_STALE: u32 = 2;

pub(crate) const PSTATE_GATED: u32 = 1 << 10;

pub(super) const STATS_NO_CUTOFF: u32 = u32::MAX;

pub(crate) struct FwPstateEpoch {
    role_interval_end: [u64; 2],
    latest_ts: u64,
    has_pstate: bool,
    view: u32,
}

impl FwPstateEpoch {
    pub(crate) const fn new() -> Self {
        Self {
            role_interval_end: [0; 2],
            latest_ts: 0,
            has_pstate: false,
            view: PSTATE_UNAVAILABLE << 8,
        }
    }

    pub(crate) fn end_epoch(&mut self, gated: bool) -> u32 {
        self.role_interval_end = [0; 2];
        self.latest_ts = 0;
        self.has_pstate = false;
        let status = (self.view >> 8) & 3;
        let status = if status == PSTATE_UNAVAILABLE { status } else { PSTATE_STALE };
        self.view = (self.view & 0xff) | (status << 8) | if gated { PSTATE_GATED } else { 0 };
        self.view
    }

    /// Record one SKSM statistics entry (`words[0..4]`) for `role` (0 or 1).
    /// Orders valid and malformed 0x1b pstate reports by each role's latest 0x19
    /// interval-end timestamp and fails closed to UNAVAILABLE on equal-timestamp conflicts.
    pub(crate) fn note_record(
        &mut self, role: usize, words: [u32; 4], max_pstate: u32,
    ) -> Option<u32> {
        if role >= self.role_interval_end.len() { return None; }
        if words[0] == 0x19 {
            self.role_interval_end[role] = u64::from(words[1]) | (u64::from(words[2]) << 32);
            return None;
        }
        let report = pstate_report([words[0], words[1], words[3]], max_pstate)?;
        let ts = self.role_interval_end[role];
        if !self.has_pstate || ts > self.latest_ts {
            self.has_pstate = true;
            self.latest_ts = ts;
            self.view = match report {
                Some(state) => (PSTATE_VALID << 8) | state,
                None => PSTATE_UNAVAILABLE << 8,
            };
            return Some(self.view);
        }
        if ts == self.latest_ts {
            let cur_status = (self.view >> 8) & 3;
            let cur_state = self.view & 0xff;
            match report {
                None => {
                    self.view = PSTATE_UNAVAILABLE << 8;
                    return Some(self.view);
                }
                Some(state) if cur_status == PSTATE_VALID && state != cur_state => {
                    self.view = PSTATE_UNAVAILABLE << 8;
                    return Some(self.view);
                }
                Some(_) => {}
            }
        }
        None
    }
}

pub(crate) const STATS_UNAVAILABLE: u32 = 0;

pub(crate) const STATS_VALID: u32 = 1;

pub(crate) const STATS_STALE: u32 = 2;

pub(crate) const STATS_UNSUPPORTED: u32 = 3;

fn stats_quality(status: u32) -> &'static str {
    match status {
        STATS_VALID => "valid",
        STATS_STALE => "stale",
        STATS_UNSUPPORTED => "unsupported",
        _ => "unavailable",
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum UtilSource {
    Unsupported,
    Statistics,
    Controller,
}

/// The firmware tick stops when the GPU idles. Use the same 100 ms reporting
/// window as drm/asahi so we do not report zero between ordinary frames.
const IDLE_NS: u64 = 100_000_000;

/// Track the power tick under the existing PMP activity lock. All slot owners
/// share the controller. There is no per-client or per-engine split.
#[derive(Default)]
pub(crate) struct GpuActivity {
    pub(crate) busy: bool,
    pub(crate) idle_since: Option<u64>,
    restart: Option<u32>,
    seen: Option<(u32, u64)>,
}

impl GpuActivity {
    fn idle(&self, now: u64) -> bool {
        !self.busy && self.idle_since.is_none_or(|at| now.saturating_sub(at) >= IDLE_NS)
    }

    pub(crate) fn begin(&mut self, now: u64, sequence: impl FnOnce() -> u32) {
        if self.idle(now) {
            self.restart = Some(sequence());
            self.seen = None;
        }
    }

    /// Reject a tick from before this burst, or one that stopped advancing.
    pub(crate) fn sample(
        &mut self, now: u64, tick: Option<(u32, [u32; 4])>,
    ) -> Option<[u32; 4]> {
        let (seq, mut words) = tick?;
        if self.idle(now) {
            words[0] = 0;
            words[3] = 0;
        } else {
            if self.restart == Some(seq) {
                return None;
            }
            self.restart = None;
            match self.seen {
                Some((prev, at)) if prev == seq => {
                    if now.saturating_sub(at) >= IDLE_NS {
                        return None;
                    }
                }
                _ => self.seen = Some((seq, now)),
            }
        }
        Some(words)
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) struct AgxStatsSnapshot {
    pub(crate) util_status: u32,
    pub(crate) tiler: u32,
    pub(crate) renderer: u32,
    pub(crate) device: u32,
    pub(crate) pstate_status: u32,
    pub(crate) pstate: u32,
    pub(crate) requested_frequency_hz: Option<u64>,
    pub(crate) achieved_frequency_hz: u64,
    pub(crate) busy_status: u32,
    pub(crate) busy_ns: u64,
    pub(crate) power_mw: Option<u32>,
    pub(crate) temperature_raw: Option<u32>,
    pub(crate) source: UtilSource,
    pub(crate) util_samples: u64,
    pub(crate) util_host_ns: u64,
}

impl AgxStatsSnapshot {
    const UNSUPPORTED: Self = Self {
        util_status: STATS_UNSUPPORTED,
        tiler: 0,
        renderer: 0,
        device: 0,
        pstate_status: STATS_UNSUPPORTED,
        pstate: 0,
        requested_frequency_hz: None,
        achieved_frequency_hz: 0,
        busy_status: STATS_UNSUPPORTED,
        busy_ns: 0,
        power_mw: None,
        temperature_raw: None,
        source: UtilSource::Unsupported,
        util_samples: 0,
        util_host_ns: 0,
    };

    /// The controller reports state and target independently. Its target is
    /// a time-weighted average of adjacent operating points, in hundredths.
    pub(crate) fn controller(
        tick: Option<[u32; 4]>, top: u32, hz: impl Fn(u32) -> u64,
    ) -> Self {
        let mut out = Self { source: UtilSource::Controller, ..Self::UNSUPPORTED };
        let Some([busy, state, target, mw]) = tick else {
            out.util_status = STATS_STALE;
            out.pstate_status = STATS_STALE;
            return out;
        };
        out.power_mw = Some(if state == 0 { 0 } else { mw });
        out.util_status = STATS_UNAVAILABLE;
        out.pstate_status = STATS_UNAVAILABLE;
        if state == 0 || busy <= 100 {
            out.device = if state == 0 { 0 } else { busy };
            out.util_status = STATS_VALID;
        }
        if state <= top {
            out.pstate = state;
            out.achieved_frequency_hz = hz(state);
            out.pstate_status = STATS_VALID;
        }
        if target <= top.saturating_mul(100) {
            let lo = target / 100;
            let part = u64::from(target % 100);
            let base = hz(lo);
            out.requested_frequency_hz = Some(if part == 0 {
                base
            } else {
                base + (hz(lo + 1) - base) * part / 100
            });
        }
        out
    }

    pub(crate) fn clock(&self, max: u64) -> Option<(Option<u64>, u64)> {
        let current = (self.pstate_status == STATS_VALID
            && (self.achieved_frequency_hz != 0 || self.pstate == 0))
            .then_some(self.achieved_frequency_hz);
        (max != 0).then_some((current, max))
    }

    pub(crate) fn write<W: core::fmt::Write>(&self, w: &mut W) -> core::fmt::Result {
        writeln!(w, "utilisation_status {}", stats_quality(self.util_status))?;
        let controller = self.source == UtilSource::Controller;
        let missing = if controller && self.util_status == STATS_STALE {
            "stale"
        } else {
            "unsupported"
        };
        if self.util_status == STATS_VALID && !controller {
            writeln!(w, "util_tiler_percent {}", self.tiler)?;
            writeln!(w, "util_renderer_percent {}", self.renderer)?;
        } else {
            writeln!(w, "util_tiler_percent unsupported")?;
            writeln!(w, "util_renderer_percent unsupported")?;
        }
        if self.util_status == STATS_VALID {
            writeln!(w, "util_device_percent {}", self.device)?;
        } else {
            writeln!(w, "util_device_percent unsupported")?;
        }
        writeln!(w, "pstate_status {}", stats_quality(self.pstate_status))?;
        if self.pstate_status == STATS_VALID {
            writeln!(w, "pstate {}", self.pstate)?;
        } else {
            writeln!(w, "pstate {}", stats_quality(self.pstate_status))?;
        }
        if let Some(hz) = self.requested_frequency_hz {
            writeln!(w, "requested_frequency_hz {}", hz)?;
        } else {
            writeln!(w, "requested_frequency_hz {}", missing)?;
        }
        if self.pstate_status == STATS_VALID
            && (self.achieved_frequency_hz != 0 || self.pstate == 0)
        {
            writeln!(w, "achieved_frequency_hz {}", self.achieved_frequency_hz)?;
        } else if self.pstate_status == STATS_VALID {
            writeln!(w, "achieved_frequency_hz unsupported")?;
        } else {
            writeln!(w, "achieved_frequency_hz {}", stats_quality(self.pstate_status))?;
        }
        if self.busy_status == STATS_VALID {
            writeln!(w, "busy_ns {}", self.busy_ns)?;
        } else if self.busy_status == STATS_STALE {
            writeln!(w, "busy_ns stale")?;
        } else {
            writeln!(w, "busy_ns unsupported")?;
        }
        if let Some(mw) = self.power_mw {
            writeln!(w, "power_mw {}", mw)?;
        } else {
            writeln!(w, "power_mw {}", missing)?;
        }
        if let Some(raw) = self.temperature_raw {
            writeln!(w, "temperature_raw {}", raw)?;
        } else {
            writeln!(w, "temperature_raw unsupported")?;
        }
        writeln!(
            w,
            "utilisation_source {}",
            match self.source {
                UtilSource::Statistics => "firmware-statistics-tag-0x13",
                UtilSource::Controller => "firmware-power-controller",
                UtilSource::Unsupported => "unsupported",
            }
        )?;
        writeln!(w, "utilisation_samples {}", self.util_samples)?;
        writeln!(w, "utilisation_host_ns {}", self.util_host_ns)
    }
}

pub(crate) struct AgxStats {
    util_status: u32,
    pub(super) tiler: u32,
    renderer: u32,
    pub(super) device: u32,
    sums: [u64; 3],
    util_samples: u64,
    util_host_ns: u64,
    window_ns: u64,
    delivery_ns: Option<u64>,
    delivery_intervals: [Option<u64>; 2],
    gated: bool,
    busy_mark: Option<u64>,
    busy_ns: u64,
    util_period_ticks: u64,
    max_age_ns: u64,
    pub(super) supported: bool,
    pub(crate) pstate_epoch: FwPstateEpoch,
}

impl AgxStats {
    pub(crate) const fn new(supported: bool, util_period_ticks: u64, max_age_ns: u64) -> Self {
        Self {
            util_status: if supported { STATS_UNAVAILABLE } else { STATS_UNSUPPORTED },
            tiler: 0,
            renderer: 0,
            device: 0,
            sums: [0; 3],
            util_samples: 0,
            util_host_ns: 0,
            window_ns: 0,
            delivery_ns: None,
            delivery_intervals: [None; 2],
            gated: false,
            busy_mark: None,
            busy_ns: 0,
            util_period_ticks,
            max_age_ns,
            supported,
            pstate_epoch: FwPstateEpoch::new(),
        }
    }

    fn delivery_slack(&self) -> u64 {
        match self.delivery_intervals {
            [Some(a), Some(b)] => a.min(b),
            _ => 0,
        }
    }

    fn note_delivery(&mut self, host_ns: u64) {
        match self.delivery_ns {
            Some(last) if host_ns == last => return,
            Some(last) if host_ns > last => {
                self.delivery_intervals = [self.delivery_intervals[1], Some(host_ns - last)];
            }
            _ => self.delivery_intervals = [None; 2],
        }
        self.delivery_ns = Some(host_ns);
    }

    fn integrate_busy(&mut self, ts: u64, device: u32) {
        if self.util_period_ticks == 0 {
            return;
        }
        let max_window = 2 * self.util_period_ticks;
        let rebase = 2 * u64::from(STATS_RECORDS) * self.util_period_ticks;
        match self.busy_mark {
            Some(mark) if ts > mark => {
                let gap = ts - mark;
                let window = if gap <= max_window { gap } else { self.util_period_ticks };
                let ns = window * u64::from(device) * 1_000_000_000 / (100 * STATS_TIMER_HZ);
                self.busy_ns = self.busy_ns.saturating_add(ns);
            }
            Some(mark) if mark - ts <= rebase => return,
            _ => {}
        }
        self.busy_mark = Some(ts);
    }

    pub(crate) fn record_util(
        &mut self, ts: u64, tiler: u32, renderer: u32, device: u32, host_ns: u64,
        include_avg: bool,
    ) {
        if !self.supported {
            return;
        }
        let values = [tiler, renderer, device];
        if values.iter().any(|&v| v > 100) {
            if include_avg {
                self.note_delivery(host_ns);
                self.util_status = STATS_UNAVAILABLE;
                self.util_samples = 0;
            }
            return;
        }
        self.integrate_busy(ts, device);
        if !include_avg {
            return;
        }
        self.note_delivery(host_ns);
        if self.util_samples == 0
            || host_ns.saturating_sub(self.window_ns) >= self.max_age_ns
            || host_ns < self.window_ns
            || self.util_samples >= u64::MAX / 100
        {
            self.sums = [0; 3];
            self.util_samples = 0;
            self.window_ns = host_ns;
        }
        for (sum, value) in self.sums.iter_mut().zip(values) {
            *sum += u64::from(value);
        }
        self.util_samples += 1;
        self.util_host_ns = host_ns;
        self.util_status = STATS_VALID;
        self.tiler = (self.sums[0] / self.util_samples) as u32;
        self.renderer = (self.sums[1] / self.util_samples) as u32;
        self.device = (self.sums[2] / self.util_samples) as u32;
    }

    pub(crate) fn invalidate(&mut self) {
        if !self.supported {
            return;
        }
        if self.util_status != STATS_UNAVAILABLE {
            self.util_status = STATS_STALE;
        }
        self.util_samples = 0;
        self.delivery_ns = None;
        self.delivery_intervals = [None; 2];
        self.gated = false;
    }

    pub(crate) fn gate(&mut self) {
        if !self.supported {
            return;
        }
        let prev_status = self.util_status;
        self.invalidate();
        self.util_status = prev_status;
        self.gated = true;
    }

    /// Classic reports transitions only. Use the always-on sample until this power
    /// epoch sees a report, without hiding a malformed or conflicting report.
    pub(crate) fn classic_snapshot(
        &self, now_ns: u64, mhz: &[u32], live: u32, requested: Option<u32>,
    ) -> AgxStatsSnapshot {
        let mapped = |state: u32| mhz.get(state as usize).copied().filter(|&m| m != 0);
        let mut view = self.pstate_epoch.view;
        if !self.pstate_epoch.has_pstate && mapped(live).is_some() {
            view = (PSTATE_VALID << 8) | live;
        }
        let mut snap = self.snapshot(now_ns, view, mhz);
        snap.requested_frequency_hz = requested.and_then(mapped).map(|m| u64::from(m) * 1_000_000);
        snap
    }

    pub(crate) fn snapshot(&self, now_ns: u64, pstate_view: u32, mhz: &[u32]) -> AgxStatsSnapshot {
        if !self.supported {
            return AgxStatsSnapshot::UNSUPPORTED;
        }
        let limit = self.max_age_ns.saturating_add(self.delivery_slack());
        let expired = now_ns < self.window_ns || now_ns - self.window_ns >= limit;
        let (util_status, tiler, renderer, device, util_samples) =
            if self.gated && (self.util_status != STATS_VALID || expired) {
                (STATS_VALID, 0, 0, 0, 0)
            } else if self.util_status == STATS_VALID && expired {
                (STATS_STALE, self.tiler, self.renderer, self.device, self.util_samples)
            } else {
                (self.util_status, self.tiler, self.renderer, self.device, self.util_samples)
            };
        let has_freq = mhz.iter().any(|&m| m != 0);
        let (pstate_status, pstate, achieved_frequency_hz) = if !has_freq {
            (STATS_UNSUPPORTED, 0, 0)
        } else if self.gated || (pstate_view & PSTATE_GATED) != 0 {
            (STATS_VALID, 0, 0)
        } else {
            let st = (pstate_view >> 8) & 3;
            let ps = pstate_view & 0xff;
            let hz = if st == PSTATE_VALID {
                mhz.get(ps as usize)
                    .filter(|&&m| m != 0)
                    .map_or(0, |&m| u64::from(m) * 1_000_000)
            } else {
                0
            };
            (st, ps, hz)
        };
        AgxStatsSnapshot {
            util_status,
            tiler,
            renderer,
            device,
            pstate_status,
            pstate,
            requested_frequency_hz: None,
            achieved_frequency_hz,
            busy_status: if self.util_period_ticks != 0 {
                STATS_VALID
            } else {
                STATS_UNSUPPORTED
            },
            busy_ns: self.busy_ns,
            power_mw: None,
            temperature_raw: None,
            source: UtilSource::Statistics,
            util_samples,
            util_host_ns: self.util_host_ns,
        }
    }
}

pub(super) struct FwPstate {
    pub(super) view: AtomicU32,
    pub(super) powered: AtomicBool,
    pub(super) cutoff: [AtomicU32; 2],
}

impl FwPstate {
    pub(super) const fn new() -> Self {
        Self {
            view: AtomicU32::new(PSTATE_UNAVAILABLE << 8), powered: AtomicBool::new(true),
            cutoff: [const { AtomicU32::new(STATS_NO_CUTOFF) }; 2],
        }
    }
}

pub(crate) fn pstate_report(words: [u32; 3], max_pstate: u32) -> Option<Option<u32>> {
    let [tag, state, check] = words;
    (tag == 0x1b).then_some((state == check && state != 0 && state <= max_pstate).then_some(state))
}

pub(crate) fn state_frequency(mhz: &[u32], view: u32) -> Option<(Option<u64>, u64)> {
    let max = u64::from(*mhz.iter().max().filter(|&&m| m != 0)?) * 1_000_000;
    let (status, state) = if view & PSTATE_GATED != 0 {
        (PSTATE_VALID, 0)
    } else { ((view >> 8) & 3, view & 0xff) };
    let hz = mhz.get(state as usize).filter(|&&m| m != 0).map_or(0, |&m| u64::from(m) * 1_000_000);
    Some(((status == PSTATE_VALID && (hz != 0 || state == 0)).then_some(hz), max))
}

impl Firmware {
    pub(super) fn stats_states(&self) -> impl Iterator<Item = &AtomicU64> {
        [&self.stats_state_ptr, &self.sec_stats_state_ptr].into_iter()
    }

    /// # Safety
    ///
    /// `st` is a valid device-lifetime `FwRingState`.
    pub(super) unsafe fn drain_trace_ring(&self, st: *mut FwRingState) {
        const TRACE_RECORDS: u32 = 512;
        // SAFETY: the caller's.
        unsafe {
            let tc = u32::from_le(core::ptr::read_volatile(&raw const (*st).consumer));
            let tp = u32::from_le(core::ptr::read_volatile(&raw const (*st).producer));
            if tc != tp && tp < TRACE_RECORDS {
                shim::dsb_ld();
                core::ptr::write_volatile(&raw mut (*st).consumer, tp.to_le());
                shim::dsb_sy();
            }
        }
    }

    pub(super) fn store_opp_mhz(&self, len: usize, f: impl Fn(usize) -> u32) {
        let n = len.min(STATS_STATE_CAP);
        for (i, slot) in self.opp_mhz[..n].iter().enumerate() {
            slot.store(f(i), Ordering::Relaxed);
        }
        self.opp_mhz_len.store(n as u32, Ordering::Release);
    }

    fn copy_state_mhz(&self) -> ([u32; STATS_STATE_CAP], usize) {
        let mut out = [0u32; STATS_STATE_CAP];
        if let Some(mhz) = self.state_mhz {
            let n = mhz.len().min(STATS_STATE_CAP);
            out[..n].copy_from_slice(&mhz[..n]);
            return (out, n);
        }
        let n = (self.opp_mhz_len.load(Ordering::Acquire) as usize).min(STATS_STATE_CAP);
        for (i, dst) in out[..n].iter_mut().enumerate() {
            *dst = self.opp_mhz[i].load(Ordering::Relaxed);
        }
        (out, n)
    }

    fn stats_ring_offset(&self) -> usize {
        if self.spec.is_classic() {
            CLASSIC_STATS_RING_FROM_STATE
        } else {
            STATS_RING_FROM_STATE
        }
    }

    /// # Safety
    ///
    /// `st` is a valid device-lifetime `FwRingState`, followed by its ring at
    /// `stats_ring_offset()` on non-Tier-3 chips.
    pub(super) unsafe fn drain_stats_ring(&self, st: *mut FwRingState, role: usize, now_ns: u64) {
        // SAFETY: the caller's.
        unsafe {
            let sc = u32::from_le(core::ptr::read_volatile(&raw const (*st).consumer));
            let sp = u32::from_le(core::ptr::read_volatile(&raw const (*st).producer));
            if sc != sp && sp < STATS_RECORDS {
                shim::dsb_ld();
                if !self.spec.is_tier3() && sc < STATS_RECORDS {
                    self.observe_stats_power();
                    self.note_stats_records(st.cast::<u8>(), role, sc, sp, now_ns);
                }
                core::ptr::write_volatile(&raw mut (*st).consumer, sp.to_le());
                shim::dsb_sy();
            }
        }
    }

    fn drain_stats_rings_now(&self, now_ns: u64) {
        if self.stats_draining.swap(true, Ordering::Acquire) {
            return;
        }
        self.last_report_drain_ns.store(now_ns, Ordering::Relaxed);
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

    fn observe_stats_power(&self) -> u32 {
        if self.sgx_base.is_null() || self.sgx_size < (regs::SGX_CORE_PSTATE + 4) as u64 {
            return 0;
        }
        let live = self.gpu_pstate();
        let powered = live != 0;
        let prev = self.pstate.powered.swap(powered, Ordering::AcqRel);
        if prev == powered { return live; }
        self.v26_temp_epoch_gen.store(0, Ordering::Release);
        self.v26_temp_need_bump.store(true, Ordering::Release);
        {
            let mut st = self.agx_stats.lock();
            let v = st.pstate_epoch.end_epoch(!powered);
            self.pstate.view.store(v, Ordering::Release);
            if powered {
                st.invalidate();
            } else {
                st.gate();
            }
        }
        if powered {
            for (ptr, cutoff) in self.stats_states().zip(&self.pstate.cutoff) {
                let st = load_ptr::<FwRingState>(ptr);
                if st.is_null() { continue; }
                // SAFETY: `st` is a valid device-lifetime `FwRingState`, write-combined.
                let producer =
                    u32::from_le(unsafe { core::ptr::read_volatile(&raw const (*st).producer) });
                if producer < STATS_RECORDS { cutoff.store(producer, Ordering::Relaxed); }
            }
        }
        live
    }

    /// # Safety
    ///
    /// `state` is the statistics ring state of firmware role `role`, `from` and `to`
    /// below [`STATS_RECORDS`].
    unsafe fn note_stats_records(
        &self, state: *const u8, role: usize, from: u32, to: u32, now_ns: u64,
    ) {
        let Some(cutoff) = self.pstate.cutoff.get(role) else { return; };
        let (_, state_len) = self.copy_state_mhz();
        let max_pstate = state_len.saturating_sub(1) as u32;
        // SAFETY: the ring follows its state in `priv_cluster` (`stats_ring_offset()`).
        let ring = unsafe { state.add(self.stats_ring_offset()) };
        let mut i = from;
        while i != to {
            if cutoff.load(Ordering::Relaxed) == i {
                cutoff.store(STATS_NO_CUTOFF, Ordering::Relaxed);
            }
            let live = cutoff.load(Ordering::Relaxed) == STATS_NO_CUTOFF
                && self.pstate.powered.load(Ordering::Acquire);
            // SAFETY: record `i < STATS_RECORDS` of the ring.
            let rec = unsafe { ring.add(i as usize * STATS_RECORD_BYTES).cast::<u32>() };
            // SAFETY: word 0 is the record tag inside the 72-byte record.
            let tag = u32::from_le(unsafe { core::ptr::read_volatile(rec) });
            match tag {
                0x13 => {
                    // SAFETY: words 1, 2, 3, 4, 6 lie inside the 18-word record.
                    let [w1, w2, w3, w4, w6] = [1, 2, 3, 4, 6].map(|w| unsafe {
                        u32::from_le(core::ptr::read_volatile(rec.add(w)))
                    });
                    let ts = u64::from(w1) | (u64::from(w2) << 32);
                    self.agx_stats.lock().record_util(ts, w3, w4, w6, now_ns, live);
                }
                0x19 if live => {
                    // SAFETY: words 1 and 2 hold the 64-bit interval-end timestamp.
                    let [w1, w2] = [1, 2].map(|w| unsafe {
                        u32::from_le(core::ptr::read_volatile(rec.add(w)))
                    });
                    let _ = self.agx_stats.lock().pstate_epoch.note_record(
                        role,
                        [tag, w1, w2, 0],
                        max_pstate,
                    );
                }
                0x1b if live && max_pstate != 0 => {
                    // SAFETY: words 1 and 3 lie inside the 18-word record.
                    let [w1, w3] = [1, 3].map(|w| unsafe {
                        u32::from_le(core::ptr::read_volatile(rec.add(w)))
                    });
                    if let Some(v) = self.agx_stats.lock().pstate_epoch.note_record(
                        role,
                        [tag, w1, 0, w3],
                        max_pstate,
                    ) {
                        self.pstate.view.store(v, Ordering::Release);
                    }
                }
                _ => {}
            }
            i = (i + 1) % STATS_RECORDS;
        }
        if cutoff.load(Ordering::Relaxed) == to {
            cutoff.store(STATS_NO_CUTOFF, Ordering::Relaxed);
        }
    }

    fn sample_sksm_telemetry(
        &self, mhz: &[u32], live: u32,
    ) -> (Option<u64>, Option<u32>, Option<u32>) {
        if self.spec.is_sksm_v26b123() {
            if live == 0 {
                return (Some(0), Some(0), None);
            }
            let store = self.init_store.lock();
            let Some(owned) = store.as_deref() else { return (None, None, None); };
            let Some(v26) = owned._v26.as_deref() else { return (None, None, None); };
            if v26.power_state.cpu.is_null()
                || v26.power_state.size < v26::V26B123_POWER_STATE_SIZE
                || v26.power_cfg.cpu.is_null()
                || v26.power_cfg.size < v26::V26B123_POWER_CONFIG_SIZE
                || owned.data.priv_cluster.cpu.is_null()
                || owned.data.priv_cluster.size < v26::CONFIG_TEMP_GEN_OFF + 4
            {
                return (None, None, None);
            }
            let mut sampled = None;
            for _ in 0..8 {
                // SAFETY: bounds checked above against live WC-mapped firmware objects.
                unsafe {
                    let seq_ptr =
                        v26.power_state.cpu.add(v26::V26B123_POWER_STATE_SEQ_OFF).cast::<u32>();
                    let s1 = u32::from_le(core::ptr::read_volatile(seq_ptr));
                    if s1 == 0 {
                        break;
                    }
                    if (s1 & 1) != 0 {
                        core::hint::spin_loop();
                        continue;
                    }
                    shim::dsb_ld();
                    let target = u32::from_le(core::ptr::read_volatile(
                        v26.power_cfg.cpu.add(v26::V26B123_POWER_CFG_TARGET_OFF).cast::<u32>(),
                    ));
                    let pwr_mw = u32::from_le(core::ptr::read_volatile(
                        v26.power_state
                            .cpu
                            .add(v26::V26B123_POWER_STATE_FILTERED_POWER_OFF)
                            .cast::<u32>(),
                    ));
                    shim::dsb_ld();
                    let s2 = u32::from_le(core::ptr::read_volatile(seq_ptr));
                    if s1 == s2 {
                        sampled = Some((target, pwr_mw));
                        break;
                    }
                }
            }
            let requested_hz =
                sampled.and_then(|(target, _)| v26::v26b123_target_freq_hz(target, mhz));
            let power_mw = sampled.and_then(|(_, raw_mw)| v26::v26b123_power_mw(raw_mw));
            // SAFETY: bounds checked above against live WC-mapped `priv_cluster` and `power_cfg`.
            let temp_raw = unsafe {
                let gen_ptr =
                    owned.data.priv_cluster.cpu.add(v26::CONFIG_TEMP_GEN_OFF).cast::<u32>();
                let req_gen = u32::from_le(core::ptr::read_volatile(gen_ptr));
                let fw_gen = u32::from_le(core::ptr::read_volatile(
                    v26.power_cfg.cpu.add(v26::V26B123_POWER_CFG_TEMP_GEN_OFF).cast::<u32>(),
                ));
                if self.v26_temp_need_bump.swap(false, Ordering::AcqRel) {
                    if req_gen == 0 || req_gen == fw_gen {
                        let next = v26::v26b123_next_temp_gen(fw_gen);
                        core::ptr::write_volatile(gen_ptr, next.to_le());
                        shim::dsb_sy();
                    }
                    None
                } else {
                    shim::dsb_ld();
                    let temp_c = i32::from_le(core::ptr::read_volatile(
                        v26.power_cfg.cpu.add(v26::V26B123_POWER_CFG_TEMP_MAX_OFF).cast::<i32>(),
                    ));
                    let epoch_gen = self.v26_temp_epoch_gen.load(Ordering::Acquire);
                    let (raw, next_req, next_epoch) =
                        v26::v26b123_temp_step(temp_c, req_gen, fw_gen, epoch_gen);
                    self.v26_temp_epoch_gen.store(next_epoch, Ordering::Release);
                    if let Some(next) = next_req {
                        core::ptr::write_volatile(gen_ptr, next.to_le());
                        shim::dsb_sy();
                    }
                    raw
                }
            };
            return (requested_hz, power_mw, temp_raw);
        }
        if self.spec.has_m5_policy_gpu_power() {
            let store = self.init_store.lock();
            let Some(owned) = store.as_deref() else { return (None, None, None); };
            let off = M5_BUNDLE_POLICY_OFF + M5_POLICY_GPU_POWER;
            if !owned.data.bundle.cpu.is_null() && owned.data.bundle.size >= off + 4 {
                // SAFETY: `bundle` is a live coherent mapping with `off + 4 <= size`.
                let mw = unsafe {
                    u32::from_le(core::ptr::read_volatile(
                        owned.data.bundle.cpu.add(off).cast::<u32>(),
                    ))
                };
                return (None, Some(mw), None);
            }
        }
        (None, None, None)
    }

    fn tier3_stats(&self) -> (AgxStatsSnapshot, u64) {
        let unavailable = AgxStatsSnapshot::UNSUPPORTED;
        let rt = self.tier3.lock().clone();
        let Some(rt) = rt else { return (unavailable, 0) };
        let top = rt.top_pstate();
        let max = rt.pstate_hz(top);
        let words = {
            let mut activity = self.pmp_floor_busy.lock();
            if self.sleep_paused.load(Ordering::Acquire) || !self.is_healthy() || self.stopped()
                || !rt.healthy.load(Ordering::Acquire) || rt.is_recovering()
            {
                return (unavailable, max);
            }
            activity.sample(crate::fence::now_ns(), rt.usage_words())
        };
        let out = AgxStatsSnapshot::controller(words, top, |state| rt.pstate_hz(state));
        (out, max)
    }

    pub(crate) fn agx_stats_snapshot(&self) -> AgxStatsSnapshot {
        if self.spec.is_tier3() {
            return self.tier3_stats().0;
        }
        let (mhz, len) = self.copy_state_mhz();
        let now_ns = crate::fence::now_ns();
        if !self.sleep_paused.load(Ordering::Acquire) {
            if !self.is_healthy() || self.stopped() {
                let mut st = self.agx_stats.lock();
                let v = st.pstate_epoch.end_epoch(false);
                self.pstate.view.store(v, Ordering::Release);
                st.invalidate();
            } else {
                self.observe_stats_power();
                self.drain_stats_rings_now(now_ns);
                let live = self.observe_stats_power();
                let requested = self
                    .spec
                    .is_classic()
                    .then(|| {
                        let power = self.classic_power.lock();
                        power.ready.then_some(power.effective)
                    })
                    .flatten();
                let mut snap =
                    self.agx_stats.lock().classic_snapshot(now_ns, &mhz[..len], live, requested);
                if !self.spec.is_classic() {
                    let (req_hz, power_mw, temp_raw) =
                        self.sample_sksm_telemetry(&mhz[..len], live);
                    if req_hz.is_some() {
                        snap.requested_frequency_hz = req_hz;
                    }
                    snap.power_mw = power_mw;
                    snap.temperature_raw = temp_raw;
                }
                return snap;
            }
        }
        let pstate_view = self.pstate.view.load(Ordering::Acquire);
        self.agx_stats.lock().snapshot(now_ns, pstate_view, &mhz[..len])
    }

    pub(crate) fn engine_frequency(&self) -> Option<(Option<u64>, u64)> {
        if self.spec.is_tier3() {
            let (out, max) = self.tier3_stats();
            return out.clock(max);
        }
        let (mhz, len) = self.copy_state_mhz();
        if len == 0 {
            return None;
        }
        if !self.sleep_paused.load(Ordering::Acquire) && self.is_healthy() && !self.stopped() {
            self.observe_stats_power();
        }
        state_frequency(&mhz[..len], self.pstate.view.load(Ordering::Acquire))
    }
}
