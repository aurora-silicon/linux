// SPDX-License-Identifier: GPL-2.0-only

//! Classic Auto-PM/CLPC/cooling, SKSM CLPC/PMP effort, and M5 thermal/gating control.

use super::*;

pub(crate) struct ClassicPower {
    pub(super) gov: Governor,
    pub(super) clpc_busy: power::ClpcBusyShare,
    pub(super) clpc_busy_seq: u64,
    pub(super) clpc_busy_last: Option<power::ClpcBusyAction>,
    pub(super) sksm_clpc_deadline_ns: Option<u64>,
    pub(super) effective: u32,
    pub(super) ready: bool,
}

/// Task-context Classic thermal cooling / backstop telemetry state. Serialized under its own
/// sleepable mutex (`Firmware::classic_cooling`) so `aurora_cooling_sample()` and
/// `apple_pmp_gpu_power_state()` (which takes a HARDIRQ-UNSAFE spinlock) never nest inside
/// `Firmware::classic_power` (`SpinLockIrq`, taken in hardirq by `classic_power_drained`).
pub(super) struct ClassicCooling {
    pub(super) cooling: *mut shim::CoolingCtx,
    pub(super) zone_backstop: power::ZoneBackstop,
    pub(super) last_cooling_ns: Option<u64>,
    pub(super) last_cap_ns: Option<u64>,
    pub(super) cached_cooling_level: u32,
    pub(super) cached_cap_level: u32,
    pub(super) cached_cap_max: u32,
    pub(super) force_sample: bool,
    pub(super) long_poll_queued: bool,
}

// SAFETY: `cooling` is only accessed under `Firmware::classic_cooling` and cleared before teardown.
unsafe impl Send for ClassicCooling {}

pub(crate) struct RenderPowerHold<'a>(&'a Firmware);

impl Drop for RenderPowerHold<'_> {
    fn drop(&mut self) { let _ = self.0.sksm_devctl_power_hold(false); }
}

const CLASSIC_PSTATE_SELECTORS: [usize; 3] = [0x8c, 0x90, 0x9c];

const CLASSIC_FLOOR_SELECTOR: u32 = 100;

/// Region C offset of the SKSM power-assert tally, matching `drm/asahi`
/// (`COMMON26_GRAPH.power_assert_tally = 0x0e75`, M5 `POWER_ASSERT_TALLY = 0x1c99`,
/// v26b123 `0x0e55`, and G17P `0x0e51`).
#[inline]
pub(crate) const fn sksm_power_assert_tally_off_for(spec: &ChipSpec) -> usize {
    if spec.is_j813_forms() {
        0x0e75
    } else if spec.is_m5_family() {
        0x1c99
    } else if spec.is_sksm_v26b123() {
        v26::V26B123_REGION_C_POWER_ASSERT_TALLY_OFF
    } else {
        0x0e51
    }
}

#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(crate) enum M5GatingIdleAction {
    Rearm(u32),
    Release,
}

#[inline]
pub(crate) const fn m5_gating_idle_action(
    in_flight: bool, now_ticks: u64, last_busy_ticks: u64, freq_hz: u64,
) -> M5GatingIdleAction {
    if in_flight {
        return M5GatingIdleAction::Rearm(M5_GATING_IDLE_MS);
    }
    let hold = freq_hz.saturating_mul(M5_GATING_IDLE_MS as u64) / 1000;
    let idle = now_ticks.wrapping_sub(last_busy_ticks);
    if idle < hold {
        let denom = if freq_hz == 0 { 1 } else { freq_hz };
        let left_ms = (hold - idle).saturating_mul(1000) / denom;
        let delay = if left_ms >= u32::MAX as u64 {
            u32::MAX
        } else {
            left_ms as u32 + 1
        };
        return M5GatingIdleAction::Rearm(delay);
    }
    M5GatingIdleAction::Release
}

pub(super) const M5_BUNDLE_POLICY_OFF: usize = 0x5380;

pub(super) const M5_REGION_C_POWER_BUDGET: usize = 0x88;

pub(super) const M5_POLICY_LIMITER_MASK: usize = 0x44;

pub(super) const M5_POLICY_LIMITER_LIMIT: usize = 0x48;

pub(super) const M5_POLICY_GPU_POWER: usize = 0xad4;

const M5_LIMITER_EMERGENCY: u32 = 0x4;

const M5_LIMITER_FLOOR: u32 = 100;

const M5_THERMAL_PERIOD_MS: u32 = 1000;

const M5_THERMAL_IDLE_NS: u64 = 2_000_000_000;

const M5_FAN_STEP_RPM: u32 = 100;

fn m5_hotspot_temp_mc() -> Option<i32> {
    const DIE_ZONES: [&CStr; 8] = [
        c"smc-Tg08", c"smc-Tg12", c"smc-Tg0O", c"smc-Tg0X", c"smc-Tg29", c"smc-Tg2P", c"smc-Tg1U",
        c"smc-Tg43",
    ];
    shim::zone_temp(c"smc-TCMb").or_else(|| shim::zone_temp(c"macsmc_soc_die")).or_else(|| {
            DIE_ZONES.iter().filter_map(|z| shim::zone_temp(z)).max().map(|t| t + 6_000)
        })
}

#[allow(dead_code)]
const AURORA_CLPC_PROFILE_BALANCED: u32 = 0;

const AURORA_CLPC_PROFILE_LOW_POWER: u32 = 1;

const AURORA_CLPC_PROFILE_PERFORMANCE: u32 = 2;

#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(crate) enum M5PowerProfile {
    Balanced,
    LowPower,
    Performance,
}

impl M5PowerProfile {
    pub(crate) const fn from_raw(raw: u32) -> Self {
        match raw {
            AURORA_CLPC_PROFILE_LOW_POWER => Self::LowPower,
            AURORA_CLPC_PROFILE_PERFORMANCE => Self::Performance,
            _ => Self::Balanced,
        }
    }

    const fn cooling_rank(self) -> u8 {
        match self {
            Self::LowPower => 0,
            Self::Balanced => 1,
            Self::Performance => 2,
        }
    }
}

#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(crate) struct M5FanRequest {
    pub(crate) permille: u32,
    pub(crate) immediate: bool,
}

pub(crate) struct M5ThermalState {
    pub(super) max_mw: u32,
    pub(super) budget_mw: u32,
    unpublished: bool,
    pub(super) active: bool,
    ceiling_mw: i64,
    integral_mw: i64,
    converged_mw: i64,
    prev_temp_mc: Option<i32>,
    rise_avg_mc_per_s: i64,
    recent_power_mw: [u32; Self::POWER_SAMPLES],
    power_index: usize,
    last_step_ns: u64,
    target_offset_mc: i32,
    target_offset_ns: u64,
    was_clamped: bool,
    pub(crate) fans_active: bool,
    pub(crate) fans_profile: Option<M5PowerProfile>,
    last_profile: M5PowerProfile,
}

impl M5ThermalState {
    const FLOOR_MW: i64 = 10_000;
    const CEILING_MIN_MW: i64 = 40_000;
    const STEP_MW: i64 = 250;
    // KP / KI is the integral time. 15 s matches the die's main thermal time constant (10-16 s).
    const KP: i64 = 1500;
    const KI: i64 = 100;
    const KF: i64 = 2000;
    // GPU power that heats the die by 1 C/s (mW per C/s), fitted on J716c: at engage, the draw
    // less this times the rise is the budget that holds the die where it is (bounded below by 3/5
    // of the draw and above by the draw itself).
    const HEAT_CAPACITY: i64 = 18_000;
    // The rise assumed before there is a history to average: fast enough for the lowest start.
    const RISE_UNKNOWN_MC_PER_S: i64 = 4_000;
    // The power word is an instantaneous reading that often catches a busy GPU between passes, so
    // the draw is the largest of this many consecutive busy ticks.
    const POWER_SAMPLES: usize = 16;
    const ENGAGE_BELOW_MC: i32 = 4_000;
    const RELEASE_HYST_MC: i32 = 3_000;
    const CLAMP_STEP_MC: i32 = 1_000;
    const CLAMP_MAX_MC: i32 = 6_000;
    const CLAMP_RECOVER_NS: u64 = 600_000_000_000;
    const FAN_RELEASE_HYST_MC: i32 = 3_000;
    // Balanced: quiet until target - 10 C, ramp to 80% at target (matching the prior steady-state
    // airflow), and finish ramping to 100% by target + 2 C.
    const FAN_BALANCED_START_BELOW_MC: i32 = 10_000;
    const FAN_BALANCED_TARGET_PERMILLE: i64 = 800;
    const FAN_BALANCED_MAX_ABOVE_MC: i32 = 2_000;
    // Performance (High Power): ramp from target - 16 C to 100% at the PI engage threshold
    // (target - ENGAGE_BELOW_MC), so full airflow is used before cutting GPU watts.
    const FAN_PERF_START_BELOW_MC: i32 = 16_000;
    // Low-power: stay on SMC auto up to and at target while CLPC caps draw; ramp only when the
    // hotspot genuinely overshoots target (target + 2 C..target + 6 C).
    const FAN_LOW_POWER_START_ABOVE_MC: i32 = 2_000;
    const FAN_LOW_POWER_MAX_ABOVE_MC: i32 = 6_000;

    pub(crate) const fn new() -> Self {
        Self {
            max_mw: 0, budget_mw: 0, unpublished: false, active: false, ceiling_mw: 0,
            integral_mw: 0, converged_mw: 0, prev_temp_mc: None,
            rise_avg_mc_per_s: Self::RISE_UNKNOWN_MC_PER_S,
            recent_power_mw: [0; Self::POWER_SAMPLES], power_index: 0, last_step_ns: 0,
            target_offset_mc: 0, target_offset_ns: 0, was_clamped: false, fans_active: false,
            fans_profile: None, last_profile: M5PowerProfile::Balanced,
        }
    }

    fn fan_curve_permille(profile: M5PowerProfile, target_mc: i32, temp_mc: i32) -> Option<u32> {
        let start_mc = Self::fan_start_mc(profile, target_mc);
        if temp_mc < start_mc {
            return None;
        }
        let permille = match profile {
            M5PowerProfile::Performance => {
                let top_mc = target_mc.saturating_sub(Self::ENGAGE_BELOW_MC);
                let span = i64::from(top_mc.saturating_sub(start_mc)).max(1);
                i64::from(temp_mc.saturating_sub(start_mc)) * 1000 / span
            }
            M5PowerProfile::Balanced => {
                if temp_mc <= target_mc {
                    let span = i64::from(target_mc.saturating_sub(start_mc)).max(1);
                    i64::from(temp_mc.saturating_sub(start_mc))
                        * Self::FAN_BALANCED_TARGET_PERMILLE / span
                } else {
                    let top_mc = target_mc.saturating_add(Self::FAN_BALANCED_MAX_ABOVE_MC);
                    let span = i64::from(top_mc.saturating_sub(target_mc)).max(1);
                    Self::FAN_BALANCED_TARGET_PERMILLE
                        + i64::from(temp_mc.saturating_sub(target_mc))
                            * (1000 - Self::FAN_BALANCED_TARGET_PERMILLE) / span
                }
            }
            M5PowerProfile::LowPower => {
                let top_mc = target_mc.saturating_add(Self::FAN_LOW_POWER_MAX_ABOVE_MC);
                let span = i64::from(top_mc.saturating_sub(start_mc)).max(1);
                i64::from(temp_mc.saturating_sub(start_mc)) * 1000 / span
            }
        };
        Some(permille.clamp(1, 1000) as u32)
    }

    const fn fan_start_mc(profile: M5PowerProfile, target_mc: i32) -> i32 {
        match profile {
            M5PowerProfile::Performance => target_mc.saturating_sub(Self::FAN_PERF_START_BELOW_MC),
            M5PowerProfile::Balanced => target_mc.saturating_sub(Self::FAN_BALANCED_START_BELOW_MC),
            M5PowerProfile::LowPower => {
                target_mc.saturating_add(Self::FAN_LOW_POWER_START_ABOVE_MC)
            }
        }
    }

    #[cfg(CONFIG_DRM_AURORA_KUNIT_TEST)]
    pub(crate) const fn converged_mw(&self) -> i64 {
        self.converged_mw
    }

    #[cfg(CONFIG_DRM_AURORA_KUNIT_TEST)]
    pub(crate) const fn ceiling_mw(&self) -> i64 {
        self.ceiling_mw
    }

    /// The integral to engage with when none has converged yet.
    ///
    /// Starting at the draw overshoots where cooling is weak, and a fixed cut stalls the GPU where
    /// it is strong. The rise tells them apart, so take off only the power that is heating the die,
    /// but never start below 3/5 of the draw. Without a power reading, start there.
    fn cold_integral_mw(&self, draw_mw: i64) -> i64 {
        let lowest = self.ceiling_mw * 3 / 5;
        if draw_mw == 0 {
            return lowest;
        }
        let heating = Self::HEAT_CAPACITY * self.rise_avg_mc_per_s.max(0) / 1000;
        (self.ceiling_mw - heating).max(lowest)
    }

    #[allow(clippy::too_many_arguments)]
    pub(crate) fn step(
        &mut self, target_mc: Option<i32>, live_budget_mw: u32, fallback_max_mw: u32, power_mw: u32,
        clamped: bool, cap_mw: u32, profile: M5PowerProfile, temp_mc: Option<i32>, idle: bool,
        now_ns: u64,
    ) -> (Option<u32>, Option<M5FanRequest>) {
        let Some(base_target_mc) = (!idle).then_some(target_mc).flatten() else {
            self.last_step_ns = now_ns;
            self.was_clamped = false;
            self.active = false;
            self.prev_temp_mc = None;
            self.recent_power_mw = [0; Self::POWER_SAMPLES];
            // Without a passive trip there is no temperature to regulate, but the low-power
            // profile's cap still applies while the GPU is busy.
            let cap_mw = if idle { 0 } else { cap_mw };
            if self.max_mw != 0 || cap_mw != 0 {
                self.note_live_budget(live_budget_mw, fallback_max_mw);
            }
            let pub_budget = if self.max_mw != 0 {
                self.set_budget(i64::from(self.max_mw), cap_mw)
            } else { None };
            let fan_req = self.fans_active.then_some(M5FanRequest { permille: 0, immediate: true });
            return (pub_budget, fan_req);
        };
        let profile_upgraded = profile.cooling_rank() > self.last_profile.cooling_rank();
        let warm_upgrade = profile_upgraded && self.prev_temp_mc.is_some();
        if profile_upgraded {
            self.converged_mw = 0;
            self.active = false;
            self.recent_power_mw = [0; Self::POWER_SAMPLES];
        }
        self.last_profile = profile;
        self.note_live_budget(live_budget_mw, fallback_max_mw);
        if !warm_upgrade {
            let sample_mw = if self.max_mw != 0 && power_mw > self.max_mw { 0 } else { power_mw };
            self.recent_power_mw[self.power_index] = sample_mw;
            self.power_index = (self.power_index + 1) % Self::POWER_SAMPLES;
        }
        let dt_ms = if self.last_step_ns == 0 {
            1000
        } else { (now_ns.saturating_sub(self.last_step_ns) / 1_000_000).clamp(100, 5000) as i64 };
        self.last_step_ns = now_ns;
        let target_floor_mc = base_target_mc.saturating_sub(Self::CLAMP_MAX_MC);
        let max_off = (base_target_mc - target_floor_mc).max(0);
        if clamped && !self.was_clamped && self.active {
            self.target_offset_mc = (self.target_offset_mc + Self::CLAMP_STEP_MC).min(max_off);
            self.target_offset_ns = now_ns;
        } else if !clamped && self.target_offset_mc > 0
            && now_ns.saturating_sub(self.target_offset_ns) >= Self::CLAMP_RECOVER_NS {
            self.target_offset_mc = (self.target_offset_mc - Self::CLAMP_STEP_MC).max(0);
            self.target_offset_ns = now_ns;
        } else { self.target_offset_mc = self.target_offset_mc.min(max_off); }
        self.was_clamped = clamped;
        let target = (base_target_mc - self.target_offset_mc).max(target_floor_mc);
        let fan_start_mc = Self::fan_start_mc(profile, target);
        let fan_release_mc = fan_start_mc.saturating_sub(Self::FAN_RELEASE_HYST_MC);
        let profile_changed = self.fans_active && self.fans_profile != Some(profile);
        let fan_req = match temp_mc {
            Some(temp) => match Self::fan_curve_permille(profile, target, temp) {
                Some(permille) => Some(M5FanRequest { permille, immediate: profile_changed }),
                None if self.fans_active && (temp < fan_release_mc || profile_changed) => {
                    Some(M5FanRequest { permille: 0, immediate: true })
                }
                None => None,
            },
            None if self.fans_active => Some(M5FanRequest { permille: 0, immediate: true }),
            None => None,
        };
        if self.max_mw == 0 {
            self.active = false;
            self.prev_temp_mc = None;
            return (None, fan_req);
        }
        let maximum = i64::from(self.max_mw);
        let desired = match temp_mc {
            None => {
                self.active = false;
                self.prev_temp_mc = None;
                maximum
            }
            Some(temp) => {
                let prev = self.prev_temp_mc.replace(temp);
                let slope_mc_per_s = i64::from(temp - prev.unwrap_or(temp)) * 1000 / dt_ms;
                self.rise_avg_mc_per_s = if prev.is_some() {
                    self.rise_avg_mc_per_s + (slope_mc_per_s - self.rise_avg_mc_per_s) / 4
                } else { Self::RISE_UNKNOWN_MC_PER_S };
                let error_mc = i64::from(target - temp);
                let rise_mc_per_s = slope_mc_per_s.max(0);
                let prop = Self::KP * error_mc / 1000;
                let ff = Self::KF * rise_mc_per_s / 1000;
                let mut just_engaged = false;
                if !self.active && temp >= target - Self::ENGAGE_BELOW_MC {
                    if !warm_upgrade || temp >= target {
                        self.active = true;
                        just_engaged = true;
                        if warm_upgrade {
                            self.ceiling_mw = maximum;
                            self.integral_mw = i64::from(self.budget_mw)
                                .max(Self::CEILING_MIN_MW)
                                .clamp(Self::FLOOR_MW, maximum);
                        } else {
                            let draw_mw = self
                                .recent_power_mw
                                .iter()
                                .copied()
                                .max()
                                .map_or(0, i64::from);
                            self.ceiling_mw = draw_mw
                                .max(Self::CEILING_MIN_MW)
                                .clamp(Self::FLOOR_MW, maximum);
                            let cold_mw = self.cold_integral_mw(draw_mw);
                            self.integral_mw = if self.converged_mw != 0 {
                                self.converged_mw.min(cold_mw)
                            } else { cold_mw };
                        }
                    }
                }
                if self.active && clamped {
                    i64::from(self.budget_mw)
                } else if self.active {
                    let floor = Self::FLOOR_MW.min(self.ceiling_mw);
                    let cand = self.integral_mw + Self::KI * error_mc * dt_ms / 1_000_000;
                    let out = prop + cand - ff;
                    if out >= self.ceiling_mw
                        && temp < target - Self::ENGAGE_BELOW_MC - Self::RELEASE_HYST_MC {
                        self.active = false;
                        maximum
                    } else {
                        if !just_engaged
                            && out > self.ceiling_mw
                            && self.ceiling_mw < maximum
                            && error_mc > 0
                        {
                            let cap_step =
                                (Self::KP * error_mc * dt_ms / 1_000_000).max(Self::STEP_MW);
                            self.ceiling_mw = (self.ceiling_mw
                                + (out - self.ceiling_mw).min(cap_step))
                                .min(maximum);
                        }
                        if out > self.ceiling_mw {
                            self.integral_mw = self.ceiling_mw - prop + ff;
                            self.ceiling_mw
                        } else if out < floor {
                            self.integral_mw = floor - prop + ff;
                            floor
                        } else {
                            self.integral_mw = cand;
                            self.converged_mw = cand;
                            out
                        }
                    }
                } else { maximum }
            }
        };
        (self.set_budget(desired, cap_mw), fan_req)
    }

    /// Latch the calibrated maximum, or note that the live word is not what was last published.
    fn note_live_budget(&mut self, live_budget_mw: u32, fallback_max_mw: u32) {
        if self.max_mw == 0 {
            let init_max = if i64::from(live_budget_mw) >= Self::FLOOR_MW {
                live_budget_mw
            } else if i64::from(fallback_max_mw) >= Self::FLOOR_MW { fallback_max_mw } else { 0 };
            if init_max != 0 {
                self.max_mw = init_max;
                self.budget_mw = init_max;
            }
        } else if live_budget_mw != self.budget_mw { self.unpublished = true; }
    }

    /// The budget to publish for `desired_mw` under CLPC's cap (0: none), if it has to change.
    fn set_budget(&mut self, desired_mw: i64, cap_mw: u32) -> Option<u32> {
        let maximum = i64::from(self.max_mw);
        let cap = if cap_mw != 0 { i64::from(cap_mw).max(Self::STEP_MW) } else { maximum };
        let capped = desired_mw.min(cap);
        let target_mw = if capped >= maximum {
            maximum as u32
        } else { (capped - capped % Self::STEP_MW) as u32 };
        (target_mw != self.budget_mw || self.unpublished).then(|| {
            self.budget_mw = target_mw;
            self.unpublished = false;
            target_mw
        })
    }
}

pub(crate) fn m5_history_slot(
    counter: u64, frequency: u64, period: u64, count: u64,
) -> Option<usize> {
    if frequency == 0 || period == 0 || count == 0 || count > 256 { return None; }
    let ticks = crate::qos::firmware_time(counter, frequency);
    let idx = (ticks % period) / 25_000;
    (idx < count).then_some(idx as usize)
}

pub(crate) const fn sksm_ring_ptes(spec: &ChipSpec) -> (u64, u64) {
    if spec.is_sksm_v26b123() {
        (PTE_FW_SHARED_RW, PTE_GPU_FW_SHARED_RW)
    } else if spec.is_m5_family() {
        (PTE_FW_CACHED_RW, PTE_GPU_FW_SHARED_RW)
    } else { (PTE_FW_CACHED_RW, PTE_FW_CACHED_RW) }
}

/// PMGR automatic PM on the GFX domain, for a firmware that gates the GPU through it
/// ([`PoweredAccess::AutoPmHold`]).
pub(crate) struct ClassicAutoPm {
    /// Turned on once the firmware was ready, and not withdrawn since.
    pub(crate) enabled: bool,
    /// Live [`AutoPmHold`]s; automatic PM is off while there is one.
    pub(crate) holds: u32,
}

impl ClassicAutoPm {
    /// Turns automatic PM on through `set`. While a hold is live its holder still needs the GPU
    /// powered, so the last [`Self::release`] does it instead.
    pub(crate) fn enable(&mut self, set: impl FnOnce() -> Result) -> Result {
        if self.holds == 0 {
            set()?;
        }
        self.enabled = true;
        Ok(())
    }

    /// Ends one hold. The last one turns automatic PM back on through `set`, unless it was
    /// withdrawn or paused meanwhile.
    pub(crate) fn release(&mut self, set: impl FnOnce() -> Result) -> Result {
        self.holds -= 1;
        if self.holds == 0 && self.enabled { set() } else { Ok(()) }
    }
}

/// Whether a [`read_while_powered`] caller got automatic PM held off.
pub(crate) enum AutoPm<G> {
    /// Held off until the guard drops.
    Held(G),
    /// Not on: nothing can power the GPU off behind the host.
    Off,
    /// PMGR refused to hold it off (the domain is not on, or an error).
    Refused,
}

/// Runs `read` only while the GPU is powered, for a firmware that gates the GPU through PMGR
/// automatic PM without a handoff byte (stock g16/boot.rs `while_powered`): `None` while the
/// always-on `pstate` word is zero. Otherwise automatic PM is held off through `hold`, which
/// powers the domain up and keeps it up until its guard drops after `read`, and `pstate` is
/// read again under the hold, since the firmware may have gated the GPU after the first look.
pub(crate) fn read_while_powered<T, G>(
    mut pstate: impl FnMut() -> u32, hold: impl FnOnce() -> AutoPm<G>, read: impl FnOnce() -> T,
) -> Option<T> {
    if pstate() == 0 {
        return None;
    }
    let _held = match hold() {
        AutoPm::Held(guard) => Some(guard),
        AutoPm::Off => None,
        AutoPm::Refused => return None,
    };
    if pstate() == 0 {
        return None;
    }
    Some(read())
}

/// Holds PMGR automatic PM off on the GFX domain while alive. The last hold to drop turns it
/// back on, unless it was withdrawn meanwhile.
pub(super) struct AutoPmHold<'a>(&'a Firmware);

impl Drop for AutoPmHold<'_> {
    fn drop(&mut self) {
        let fw = self.0;
        let mut state = fw.classic_auto_pm.lock();
        if let Err(e) = state.release(|| shim::set_auto_pm(fw.raw_dev, true)) {
            if let Some(dev) = fw.dev() {
                dev_warn!(dev, "PMGR automatic PM not restored: {:?}\n", e);
            }
        }
    }
}

/// # Safety
///
/// `data` points to the mapped, always-on SGX core P-state word.
unsafe extern "C" fn cores_powered(data: *mut c_void) -> bool {
    // SAFETY: registration checks the mapping and drains readers before taking it offline.
    let word = unsafe { core::ptr::read_volatile(data.cast::<u32>()) };
    word & regs::SGX_CORE_PSTATE_MASK != 0
}

impl Firmware {
    /// The always-on GPU performance state; zero while the GPU is powered off (or unmapped).
    pub(super) fn gpu_pstate(&self) -> u32 {
        if self.sgx_base.is_null() || self.sgx_size < (regs::SGX_CORE_PSTATE + 4) as u64 {
            return 0;
        }
        // SAFETY: bounds checked above; the word stays readable while the GPU is off.
        let word = unsafe {
            core::ptr::read_volatile(self.sgx_base.add(regs::SGX_CORE_PSTATE).cast::<u32>())
        };
        word & regs::SGX_CORE_PSTATE_MASK
    }

    /// Turns PMGR automatic PM on once the firmware is ready, under a policy that lets it power
    /// the GPU off while idle.
    pub(super) fn enable_auto_pm(&self) {
        let mut state = self.classic_auto_pm.lock();
        match state.enable(|| shim::set_auto_pm(self.raw_dev, true)) {
            Ok(()) => {}
            Err(e) if e == EOPNOTSUPP => {}
            Err(e) => {
                if let Some(dev) = self.dev() {
                    dev_warn!(dev, "PMGR automatic PM not enabled: {:?}\n", e);
                }
            }
        }
    }

    /// Turns PMGR automatic PM off for good, holding the GPU powered for teardown.
    pub(super) fn withdraw_auto_pm(&self) {
        let mut state = self.classic_auto_pm.lock();
        state.enabled = false;
        let _ = shim::set_auto_pm(self.raw_dev, false);
    }

    /// Turns PMGR automatic PM off across a deep sleep, which powers the GPU up and keeps it up
    /// for the stop and the restart. [`Self::enable_auto_pm`] ends it.
    pub(super) fn pause_auto_pm(&self) -> Result {
        let mut state = self.classic_auto_pm.lock();
        match shim::set_auto_pm(self.raw_dev, false) {
            Ok(()) => state.enabled = false,
            Err(e) if e == EOPNOTSUPP => {}
            Err(e) => return Err(e),
        }
        Ok(())
    }

    /// Holds PMGR automatic PM off, which powers the GPU up and keeps it up. Process context.
    pub(super) fn hold_auto_pm(&self) -> AutoPm<AutoPmHold<'_>> {
        let mut state = self.classic_auto_pm.lock();
        if !state.enabled {
            return AutoPm::Off;
        }
        if state.holds == 0 {
            if let Err(e) = shim::set_auto_pm(self.raw_dev, false) {
                if e != EBUSY {
                    if let Some(dev) = self.dev() {
                        dev_warn!(dev, "PMGR automatic PM not held off: {:?}\n", e);
                    }
                }
                return AutoPm::Refused;
            }
        }
        state.holds += 1;
        AutoPm::Held(AutoPmHold(self))
    }

    /// Runs `access`, which touches a GPU register that takes an SError while the GPU is
    /// powered off, with the GPU held powered; `None` while it is off. Process context: the
    /// [`PoweredAccess::AutoPmHold`] path takes a mutex and waits for PMGR.
    pub(super) fn with_gpu_powered<T>(&self, access: impl FnOnce() -> T) -> Option<T> {
        match self.spec.powered_access() {
            PoweredAccess::Direct => Some(access()),
            PoweredAccess::HandoffByte(offset) => self.uat.while_gpu_powered(offset, access),
            PoweredAccess::AutoPmHold => {
                read_while_powered(|| self.gpu_pstate(), || self.hold_auto_pm(), access)
            }
        }
    }

    #[inline]
    fn sksm_power_assert_tally_off(&self) -> usize {
        sksm_power_assert_tally_off_for(self.spec)
    }

    pub(super) fn sksm_power_assert_tally(&self) -> u32 {
        let pol_cpu = load_ptr::<u8>(&self.sksm_policy_cpu);
        if pol_cpu.is_null() { return 0; }
        let tally_off = self.sksm_power_assert_tally_off();
        let _tx = self.sksm_tx.lock();
        let mut raw = [0u8; 4];
        // SAFETY: `pol_cpu` covers 0x4000 bytes (`tally_off + 4 <= 0x4000`); serialized by
        // `sksm_tx` against `inc_sksm_power_assert_tally`.
        unsafe {
            shim::flush_inval_range(pol_cpu.add(tally_off & !63), 128);
            core::ptr::copy_nonoverlapping(pol_cpu.add(tally_off), raw.as_mut_ptr(), 4);
        }
        u32::from_le_bytes(raw)
    }

    pub(super) fn release_m5_gating_hold(&self) {
        if self.m5_gating_held.swap(false, Ordering::AcqRel)
            && self.sgx_size >= (regs::SGX_G17_GATING_CTRL + 4) as u64 {
            self.sgx_rmw32(regs::SGX_G17_GATING_CTRL, 0x4, 0, true);
            shim::dsb_sy();
        }
        self.debugfs_state.set_gating_held(false);
    }

    #[inline]
    pub(super) fn arm_m5_gating_idle_if_needed(&self, newly_held: bool) {
        if newly_held && !self.shutdown_done.load(Ordering::Acquire) {
            shim::delayed_work_arm(self.m5_idle_work(), M5_GATING_IDLE_MS);
        }
    }

    pub(super) fn note_m5_busy(&self) {
        if self.m5_gating_held.load(Ordering::Relaxed) {
            self.m5_last_busy.store(shim::timer_counter(), Ordering::Relaxed);
            shim::delayed_work_arm(self.m5_idle_work(), M5_GATING_IDLE_MS);
        }
        self.note_m5_thermal_activity();
    }

    #[inline]
    fn note_m5_thermal_activity(&self) {
        if !self.spec.has_m5_thermal_governor() || !self.is_healthy() { return; }
        if !self.m5_thermal_active.load(Ordering::Relaxed) {
            self.m5_thermal_active.store(true, Ordering::Release);
            core::sync::atomic::fence(Ordering::SeqCst);
        }
        if !self.m5_thermal_armed.load(Ordering::Acquire)
            && !self.m5_thermal_armed.swap(true, Ordering::AcqRel)
        {
            shim::delayed_work_arm(self.m5_thermal_work(), M5_THERMAL_PERIOD_MS);
        }
    }

    fn power_now(&self) -> u64 { self.power_epoch.elapsed().as_nanos() as u64 }

    fn arm_classic_power(&self, next: Option<u64>) {
        if let Some(ns) = next {
            shim::delayed_work_arm(
                self.classic_power_work(), ns.div_ceil(1_000_000).min(u64::from(u32::MAX)) as u32,
            );
        }
    }

    /// Attach or detach the Classic thermal cooling / backstop context in task context. Passing
    /// null clears the pointer under `classic_cooling` so no concurrent sampling pass can observe
    /// a freed context.
    pub(crate) fn set_cooling_ctx(&self, cooling: *mut shim::CoolingCtx) {
        let attach = {
            let mut c = self.classic_cooling.lock();
            c.cooling = cooling;
            c.last_cooling_ns = None;
            c.force_sample = false;
            c.long_poll_queued = false;
            if !cooling.is_null() {
                c.zone_backstop = power::ZoneBackstop::new();
                c.cached_cooling_level = power::COOLING_MAX;
                let _ = shim::cooling_arm_startup(cooling);
                true
            } else {
                c.cached_cooling_level = 0;
                false
            }
        };
        if attach {
            let ready = {
                let p = self.classic_power.lock();
                self.classic_power_steady.store(0, Ordering::Release);
                p.ready
            };
            if ready {
                shim::delayed_work_arm(self.classic_power_work(), 1);
            }
        }
    }

    fn record_clpc_busy_action(
        &self,
        p: &mut ClassicPower,
        action: Option<power::ClpcBusyAction>,
    ) -> Option<(u64, power::ClpcBusyAction)> {
        let action = action?;
        let seq = p.clpc_busy_seq.wrapping_add(1);
        p.clpc_busy_seq = seq;
        p.clpc_busy_last = Some(action);
        self.clpc_busy_seq.store(seq, Ordering::Release);
        Some((seq, action))
    }

    fn apply_clpc_busy_raw(
        &self,
        raw: *mut shim::ClpcCtx,
        pending: Option<(u64, power::ClpcBusyAction)>,
    ) {
        let Some((mut seq, mut action)) = pending else { return; };
        for _ in 0..8 {
            match action {
                power::ClpcBusyAction::Set(permille) => shim::clpc_set_busy(raw, permille),
                power::ClpcBusyAction::Clear => shim::clpc_clear_busy(raw),
            }
            if self.clpc_busy_seq.load(Ordering::Acquire) == seq {
                break;
            }
            if self.clpc_raw.load(Ordering::Acquire) == 0 {
                break;
            }
            let next = {
                let p = self.classic_power.lock();
                p.clpc_busy_last.map(|act| (p.clpc_busy_seq, act))
            };
            let Some((next_seq, next_action)) = next else { break; };
            seq = next_seq;
            action = next_action;
        }
    }

    fn apply_classic_clpc_busy(&self, pending: Option<(u64, power::ClpcBusyAction)>) {
        let Some(pending) = pending else { return; };
        if self.clpc_raw.load(Ordering::Relaxed) == 0 { return; }
        self.clpc_poking.fetch_add(1, Ordering::SeqCst);
        let raw = self.clpc_raw.load(Ordering::SeqCst) as usize as *mut shim::ClpcCtx;
        if !raw.is_null() {
            self.apply_clpc_busy_raw(raw, Some(pending));
        }
        self.clpc_poking.fetch_sub(1, Ordering::Release);
    }

    /// Called under classic_power after a verified last retirement. A new
    /// kick can poke before installing its first stamp. Sample the sequence
    /// first, then exclude both pre-publication and already published work.
    fn clpc_light_drain(&self) {
        self.clpc_poking.fetch_add(1, Ordering::SeqCst);
        let raw = self.clpc_raw.load(Ordering::SeqCst) as usize as *mut shim::ClpcCtx;
        if !raw.is_null() {
            let seq = shim::clpc_poke_seq(raw);
            if self.kick_in_flight.load(Ordering::Acquire) == 0 && self.active_slots.is_empty() {
                shim::clpc_drained(raw, seq);
            }
        }
        self.clpc_poking.fetch_sub(1, Ordering::Release);
    }

    fn refresh_classic_clpc_active(&self) {
        if self.clpc_raw.load(Ordering::Relaxed) == 0 { return; }
        self.clpc_poking.fetch_add(1, Ordering::SeqCst);
        let raw = self.clpc_raw.load(Ordering::SeqCst) as usize as *mut shim::ClpcCtx;
        if !raw.is_null() {
            shim::clpc_poke_effort(raw, power::FULL_EFFORT, 0);
        }
        self.clpc_poking.fetch_sub(1, Ordering::Release);
    }

    pub(crate) fn classic_power_service(&self, publishing: bool) {
        if publishing {
            /* Pair with `classic_power_drained()`: order the caller's slot activation
             * before testing `classic_power_steady` so a concurrent drain cannot mark
             * the governor idle while this submission skips `classic_power_service`. */
            core::sync::atomic::fence(Ordering::SeqCst);
            if self.power_now() < self.classic_power_steady.load(Ordering::Acquire) {
                return;
            }
        }
        let mut c = self.classic_cooling.lock();
        let (ready, was_busy) = {
            let p = self.classic_power.lock();
            (p.ready, p.gov.is_busy())
        };
        if !ready { return; }
        let force_sample = !publishing && core::mem::take(&mut c.force_sample);
        let cooling_now = crate::fence::now_ns();
        let (has_cooling, cooling_level, cooling_due_ns, idle_poll_ns) = if c.cooling.is_null() {
            (false, 0u32, None, None)
        } else {
            // Keep synchronous cooling_sample() off the hot submit path: rely on the periodic
            // delayed worker while preserving fail-closed cached_cooling_level clamping.
            if !publishing
                && (force_sample || power::read_due(c.last_cooling_ns, cooling_now) || !was_busy)
            {
                let s = shim::cooling_sample(c.cooling, cooling_now, !was_busy);
                let level = if shim::cooling_has_pmp(c.cooling) {
                    power::effective_pmp_cooling_level(s.governor, s.power, s.backstop)
                } else {
                    let limits = s.limits_valid.then_some(power::ZoneLimits {
                        release_mc: s.release_mc,
                        hot_mc: s.hot_mc,
                        critical_mc: s.critical_mc,
                    });
                    let z = c.zone_backstop.sample_cached(
                        cooling_now, s.zone_seq, s.temperature, limits,
                        s.err != 0, s.zone_reconfirm,
                    );
                    c.zone_backstop.observe(cooling_now, s.governor);
                    z.max(s.governor)
                };
                c.cached_cooling_level = level;
                c.last_cooling_ns = Some(cooling_now);
            }
            let poll_ns = if shim::cooling_has_pmp(c.cooling) {
                let ms = shim::cooling_startup_poll_ms(c.cooling);
                (ms > 0).then_some(u64::from(ms) * 1_000_000)
            } else {
                c.zone_backstop.is_unsettled().then_some(power::ZONE_POLL_FAST_NS)
            };
            (
                true,
                c.cached_cooling_level,
                Some(power::next_cooling_sample_ns(c.last_cooling_ns, cooling_now)),
                poll_ns,
            )
        };
        let (cap_level, cap_max) = if publishing {
            (c.cached_cap_level, c.cached_cap_max)
        } else {
            let guard = {
                let slot = self.clpc_ctx.lock();
                slot.as_ref().cloned()
            };
            let caps = match guard {
                Some(clpc) => shim::clpc_power_cap_level(clpc.raw().cast_const()),
                None => (0, 0),
            };
            c.cached_cap_level = caps.0;
            c.cached_cap_max = caps.1;
            c.last_cap_ns = Some(cooling_now);
            caps
        };
        let has_clpc = self.clpc_raw.load(Ordering::Relaxed) != 0;
        let cooling_due_ns = cooling_due_ns.or_else(|| has_clpc.then_some(power::SAMPLE_NS));
        let (next, clpc_action, was_busy_before, is_busy_after) = {
            let mut p = self.classic_power.lock();
            if !p.ready { return; }
            let now = self.power_now();
            let busy = p.gov.is_busy();
            let cooling_ceil = if has_cooling {
                power::cooling_ceiling(p.gov.top, cooling_level)
            } else {
                p.gov.top
            };
            let clpc_ceil = power::clpc_cap_ceiling(p.gov.top, cap_level, cap_max);
            let limit = p.gov.top.min(cooling_ceil).min(clpc_ceil).max(1);
            let target = p.gov.govern(now, limit, busy);
            let target = p.gov.publication_target(target, limit, publishing);
            if target != p.effective {
                self.classic_publish_pstate(target);
                p.effective = target;
            }
            let (exec_ns, unmeasured) = self.feed.take_clpc_exec();
            p.clpc_busy.record_exec(exec_ns, unmeasured);
            let clpc_action = if publishing {
                p.gov.busy(now);
                p.clpc_busy.on_publish(now)
            } else {
                p.clpc_busy.on_service(now, busy)
            };
            let clpc_pending = self.record_clpc_busy_action(&mut p, clpc_action);
            let is_busy_after = p.gov.is_busy();
            let mut next = power::classic_next_check(
                p.gov.next_check(now, limit),
                p.clpc_busy.next_check(now),
            );
            if is_busy_after {
                if let Some(ns) = cooling_due_ns {
                    next = Some(next.map_or(ns, |cur| cur.min(ns)));
                }
            }
            if let Some(ns) = idle_poll_ns {
                next = Some(next.map_or(ns, |cur| cur.min(ns)));
            }
            let steady = if limit < p.gov.top {
                0
            } else {
                p.gov.steady_until(limit)
                    .zip(p.clpc_busy.steady_until())
                    .map(|(a, b)| a.min(b))
                    .map_or(0, |until| {
                        if let Some(ns) = cooling_due_ns {
                            until.min(now.saturating_add(ns))
                        } else {
                            until
                        }
                    })
            };
            self.classic_power_steady.store(steady, Ordering::Release);
            (next, clpc_pending, busy, is_busy_after)
        };
        self.apply_classic_clpc_busy(clpc_action);
        if !publishing && is_busy_after {
            self.refresh_classic_clpc_active();
        }
        let sample_due = (has_cooling && power::read_due(c.last_cooling_ns, cooling_now))
            || (has_clpc && power::read_due(c.last_cap_ns, cooling_now));
        let (sched, set_force_sample) = power::classic_power_schedule(
            publishing, was_busy_before, has_cooling, has_clpc, sample_due, c.long_poll_queued,
            next,
        );
        if set_force_sample {
            c.force_sample = true;
        }
        if !publishing {
            c.long_poll_queued = false;
        }
        match sched {
            power::ClassicPowerSchedule::None => {
                c.long_poll_queued = false;
            }
            power::ClassicPowerSchedule::ArmMs(delay_ms) => {
                if u64::from(delay_ms) * 1_000_000 > power::SAMPLE_NS {
                    c.long_poll_queued = true;
                }
                shim::delayed_work_arm(self.classic_power_work(), delay_ms);
            }
            power::ClassicPowerSchedule::ModMs(delay_ms) => {
                c.long_poll_queued = u64::from(delay_ms) * 1_000_000 > power::SAMPLE_NS;
                shim::delayed_work_mod(self.classic_power_work(), delay_ms);
            }
        }
        drop(c);
    }

    pub(super) fn classic_power_drained(&self) {
        let (next, clpc_action) = {
            let mut p = self.classic_power.lock();
            if !p.ready { return; }
            /* Dekker pair with `classic_power_service(true)`: clear `classic_power_steady`
             * before re-checking `any_work_in_flight()` so a concurrent submission cannot
             * both take the steady fast path and be overwritten as idle here. */
            self.classic_power_steady.store(0, Ordering::Release);
            core::sync::atomic::fence(Ordering::SeqCst);
            if self.any_work_in_flight() { return; }
            let now = self.power_now();
            p.gov.idle(now);
            let (exec_ns, unmeasured) = self.feed.take_clpc_exec();
            p.clpc_busy.record_exec(exec_ns, unmeasured);
            if p.clpc_busy.light_run(now) && p.gov.demand == power::FLOOR {
                // Undo only the temporary queue boost. A thermal cap may
                // have already brought the effective selector below FLOOR.
                if p.effective > power::FLOOR {
                    self.classic_publish_pstate(power::FLOOR);
                    p.effective = power::FLOOR;
                }
                self.clpc_light_drain();
            }
            let clpc_action = p.clpc_busy.on_drain(now);
            let clpc_pending = self.record_clpc_busy_action(&mut p, clpc_action);
            let next = power::classic_next_check(
                p.gov.next_check(now, p.gov.top),
                p.clpc_busy.next_check(now),
            );
            (next, clpc_pending)
        };
        self.apply_classic_clpc_busy(clpc_action);
        self.arm_classic_power(next);
    }

    fn classic_publish_pstate(&self, target: u32) {
        let g = load_ptr::<u8>(&self.classic_globals_cpu);
        if g.is_null() { return; }
        // SAFETY: `classic_globals_cpu` is the live GLOBALS object (16 KiB coherent DMA).
        unsafe {
            for off in [0x8cusize, 0x90, 0x9c] {
                core::ptr::write_volatile(g.add(off).cast::<u32>(), (target * 100).to_le());
            }
        }
        shim::dsb_sy();
    }

    pub(super) fn classic_power_work(&self) -> *mut shim::DelayedWorkCtx {
        load_ptr::<shim::DelayedWorkCtx>(&self.classic_power_work)
    }

    pub(super) fn m5_idle_work(&self) -> *mut shim::DelayedWorkCtx {
        load_ptr::<shim::DelayedWorkCtx>(&self.m5_idle_work)
    }

    pub(super) fn m5_thermal_work(&self) -> *mut shim::DelayedWorkCtx {
        load_ptr::<shim::DelayedWorkCtx>(&self.m5_thermal_work)
    }

    fn publish_m5_power_budget(&self, budget_mw: u32) {
        let pol = load_ptr::<u8>(&self.sksm_policy_cpu);
        if pol.is_null() { return; }
        // SAFETY: `sksm_policy_cpu` is a live 0x4000-byte RegionC mapping (`0x88 + 4 <= 0x4000`).
        unsafe {
            let p = pol.add(M5_REGION_C_POWER_BUDGET);
            core::ptr::write_volatile(p.cast::<u32>(), budget_mw.to_le());
            shim::clean_range(p, 4);
        }
    }

    fn release_m5_thermal_outputs(&self) {
        let mut st = self.m5_thermal.lock();
        st.active = false;
        st.prev_temp_mc = None;
        st.recent_power_mw = [0; M5ThermalState::POWER_SAMPLES];
        if st.max_mw != 0 && (st.budget_mw != st.max_mw || st.unpublished) {
            self.publish_m5_power_budget(st.max_mw);
            st.budget_mw = st.max_mw;
            st.unpublished = false;
        }
        if st.fans_active && shim::fans_request(core::ptr::null_mut(), 0, 0) >= 0 {
            st.fans_active = false;
            st.fans_profile = None;
        }
        self.debugfs_state.set_thermal(st.active, st.budget_mw, st.max_mw, st.fans_active, 0, 0);
        drop(st);
        let clpc = self.clpc_ctx.lock().clone();
        if let Some(clpc) = clpc { shim::clpc_set_power_mw(clpc.raw(), 0); }
    }

    pub(super) fn run_m5_thermal_tick(&self) {
        if !self.spec.has_m5_thermal_governor() { return; }
        if !self.is_healthy() {
            self.m5_thermal_armed.store(false, Ordering::Release);
            self.release_m5_thermal_outputs();
            return;
        }
        let pol = load_ptr::<u8>(&self.sksm_policy_cpu);
        let bundle = load_ptr::<u8>(&self.sksm_bundle_cpu);
        if pol.is_null() || bundle.is_null() {
            self.m5_thermal_armed.store(false, Ordering::Release);
            return;
        }
        let now_ns = crate::fence::now_ns();
        // A long job must not look idle only because nothing was submitted since.
        if self.m5_thermal_active.swap(false, Ordering::AcqRel) || self.any_work_in_flight() {
            self.m5_thermal_last_activity_ns.store(now_ns, Ordering::Relaxed);
        }
        let last = self.m5_thermal_last_activity_ns.load(Ordering::Relaxed);
        let idle = last == 0 || now_ns.saturating_sub(last) >= M5_THERMAL_IDLE_NS;
        // SAFETY: `pol` is 0x4000 bytes (`0x88 + 4`) and coherent WB `bundle` is 0x34000 bytes
        // (`0x5380 + 0xad4 + 4 <= 0x34000`). Invalidate the Region C cache line before sampling.
        let (live_budget, power_mw, clamped) = unsafe {
            shim::flush_inval_range(pol.add(M5_REGION_C_POWER_BUDGET & !63), 64);
            let live_budget = u32::from_le(core::ptr::read_volatile(
                pol.add(M5_REGION_C_POWER_BUDGET).cast::<u32>(),
            ));
            let base = bundle.add(M5_BUNDLE_POLICY_OFF);
            let power_mw = if self.spec.has_m5_policy_gpu_power() {
                u32::from_le(core::ptr::read_volatile(
                    base.add(M5_POLICY_GPU_POWER).cast::<u32>(),
                ))
            } else {
                0
            };
            let mask = u32::from_le(core::ptr::read_volatile(
                base.add(M5_POLICY_LIMITER_MASK).cast::<u32>(),
            ));
            let limit = u32::from_le(core::ptr::read_volatile(
                base.add(M5_POLICY_LIMITER_LIMIT).cast::<u32>(),
            ));
            let clamped = (mask & M5_LIMITER_EMERGENCY) != 0 && limit <= M5_LIMITER_FLOOR;
            (live_budget, power_mw, clamped)
        };
        let target_mc = if idle { None } else { shim::zone_passive(c"macsmc_soc_die") };
        let clpc = self.clpc_ctx.lock().clone();
        let (cap_mw, profile) = if let Some(ref clpc) = clpc {
            shim::clpc_set_power_mw(clpc.raw(), if idle { 0 } else { power_mw });
            let profile = M5PowerProfile::from_raw(shim::clpc_profile(clpc.raw()));
            (shim::clpc_power_cap(clpc.raw()), profile)
        } else {
            (0, M5PowerProfile::Balanced)
        };
        let temp_mc = target_mc.and_then(|_| m5_hotspot_temp_mc());
        let mut st = self.m5_thermal.lock();
        let (pub_budget, fan_req) = st.step(
            target_mc, live_budget, self.spec.max_power_budget, power_mw, clamped, cap_mw, profile,
            temp_mc, idle, now_ns,
        );
        if let Some(budget_mw) = pub_budget { self.publish_m5_power_budget(budget_mw); }
        if let Some(req) = fan_req {
            let step = if req.permille != 0 && req.permille < 1000 && st.fans_active
                && !req.immediate
            {
                M5_FAN_STEP_RPM
            } else { 0 };
            let ret = shim::fans_request(core::ptr::null_mut(), req.permille, step);
            if ret >= 0 {
                st.fans_active = req.permille != 0;
                st.fans_profile = st.fans_active.then_some(profile);
            } else if req.permille != 0 {
                let rb = shim::fans_request(core::ptr::null_mut(), 0, 0);
                st.fans_active = rb < 0;
                if !st.fans_active { st.fans_profile = None; }
            }
        }
        let rearm = !idle || st.fans_active || (st.max_mw != 0 && st.budget_mw != st.max_mw);
        self.debugfs_state.set_thermal(
            st.active, st.budget_mw, st.max_mw, st.fans_active, cap_mw, profile as u32,
        );
        drop(st);
        if !self.is_healthy() {
            self.m5_thermal_armed.store(false, Ordering::Release);
            self.release_m5_thermal_outputs();
            return;
        }
        if rearm {
            shim::delayed_work_arm(self.m5_thermal_work(), M5_THERMAL_PERIOD_MS);
        } else {
            self.m5_thermal_armed.store(false, Ordering::Release);
            core::sync::atomic::fence(Ordering::SeqCst);
            if self.m5_thermal_active.load(Ordering::Acquire) && self.is_healthy()
                && !self.m5_thermal_armed.swap(true, Ordering::AcqRel) {
                shim::delayed_work_arm(self.m5_thermal_work(), M5_THERMAL_PERIOD_MS);
            }
        }
    }

    pub(super) fn stop_m5_thermal(&self) {
        if !self.spec.has_m5_thermal_governor() { return; }
        shim::delayed_work_cancel(self.m5_thermal_work());
        self.m5_thermal_active.store(false, Ordering::Release);
        self.m5_thermal_armed.store(false, Ordering::Release);
        self.release_m5_thermal_outputs();
    }

    pub(super) fn run_m5_gating_idle(&self) {
        if self.shutdown_done.load(Ordering::Acquire)
            || !self.m5_gating_held.load(Ordering::Acquire) { return; }
        let _tx = self.sksm_tx.lock();
        if self.shutdown_done.load(Ordering::Acquire)
            || !self.m5_gating_held.load(Ordering::Acquire) { return; }
        match m5_gating_idle_action(
            self.any_work_in_flight(), shim::timer_counter(),
            self.m5_last_busy.load(Ordering::Relaxed), shim::timer_freq(),
        ) {
            M5GatingIdleAction::Rearm(delay) => {
                if !self.shutdown_done.load(Ordering::Acquire) {
                    shim::delayed_work_arm(self.m5_idle_work(), delay);
                }
            }
            M5GatingIdleAction::Release => self.release_m5_gating_hold(),
        }
    }

    pub(crate) fn set_clpc_ctx(&self, ctx: Option<Arc<shim::ClpcGuard>>) {
        let _set_guard = self.clpc_set_lock.lock();
        self.clpc_raw.store(0, Ordering::SeqCst);
        while self.clpc_poking.load(Ordering::SeqCst) != 0 {
            core::hint::spin_loop();
            shim::cond_resched();
        }
        let next_raw = ctx.as_ref().map_or(0u64, |cur| cur.raw() as usize as u64);
        let prev = {
            let mut slot = self.clpc_ctx.lock();
            core::mem::replace(&mut *slot, ctx)
        };
        if let Some(prev) = prev {
            prev.clear_core_probe();
            shim::clpc_set_power_mw(prev.raw(), 0);
            shim::clpc_set_effort(prev.raw(), core::ptr::null_mut(), false);
            shim::clpc_quiesce(prev.raw());
        }
        {
            let mut st = self.m5_effort.lock();
            st.reset();
            self.m5_effort_fast.invalidate();
        }
        {
            let mut p = self.classic_power.lock();
            p.clpc_busy.clear_active();
            p.clpc_busy_last = None;
            self.classic_power_steady.store(0, Ordering::Release);
        }
        self.restore_clpc_effort();
        if next_raw != 0 { self.clpc_raw.store(next_raw, Ordering::Release); }
    }

    pub(super) fn restore_clpc_effort(&self) {
        self.last_light_drain_ns.store(0, Ordering::Release);
        self.sksm_load_effort.store(0, Ordering::Relaxed);
        let ctx = self.clpc_ctx.lock().clone();
        if let Some(cur) = ctx {
            if !self.spec.is_classic() {
                let pol = load_ptr::<u8>(&self.sksm_policy_cpu);
                if !pol.is_null() {
                    // SAFETY: SKSM `RegionC` is >= 0xe60 bytes (`0x1ca0` on M5).
                    let effort_ptr = unsafe { pol.add(region_c_effort_offset(self.spec)) };
                    let (mhz, len) = self.copy_state_mhz();
                    self.sksm_light_effort.store(
                        self.spec.light_effort(&mhz[..len]), Ordering::Release,
                    );
                    shim::clpc_set_effort(cur.raw(), effort_ptr, self.spec.has_demand_effort());
                    if !self.sgx_base.is_null()
                        && self.sgx_size >= (regs::SGX_CORE_PSTATE + 4) as u64
                    {
                        // SAFETY: same always-on word as gpu_pstate(). Stage A and
                        // set_clpc_ctx() withdraw the probe before power loss or teardown.
                        unsafe {
                            let reg = self.sgx_base.add(regs::SGX_CORE_PSTATE);
                            cur.set_core_probe(cores_powered, reg.cast());
                        }
                    }
                }
            }
        }
    }

    /// Sets the AGX request of a T6031-layout PMP report (M3 Max), which nothing else sets:
    /// without it the PMP ignores the GPU's bandwidth demand and memory stays at its idle floor.
    /// Called once the firmware runs, since a request made earlier is acknowledged without
    /// enabling bandwidth scaling. The helper finds the report and its AGX record in the DT and
    /// returns -ENODEV where there is none; any other failure leaves the GPU running without
    /// it. The firmware, and the request with it, stays until reboot.
    #[cfg(CONFIG_APPLE_PMP_REPORT)]
    pub(super) fn request_pmp_agx(&self) {
        // SAFETY: plain C call, made once from probe; drm/asahi, its other caller, cannot be
        // built with this driver, so it is not reentered.
        let ret = unsafe { bindings::apple_pmp_report_t6031_gfx(true) };
        let Some(dev) = self.dev() else { return };
        if ret == 0 {
            dev_info!(dev, "PMP AGX request set (memory bandwidth scaling)\n");
        } else if ret != ENODEV.to_errno() {
            dev_warn!(dev, "PMP AGX request failed ({}); bandwidth scaling unavailable\n", ret);
        }
    }

    pub(crate) fn note_pmp_gpu_busy(&self) {
        let mut busy = self.pmp_floor_busy.lock();
        if !*busy && self.is_healthy() {
            *busy = true;
            #[cfg(CONFIG_APPLE_PMP_REPORT)]
            // SAFETY: serialized under `pmp_floor_busy`; `apple_pmp_floor_gpu_activity`
            // uses `spin_lock_irqsave` and is callable in any non-NMI context.
            unsafe { bindings::apple_pmp_floor_gpu_activity(true); }
        }
    }

    /// Lock order: `pmp_floor_busy -> slots -> StampSlot::inner` (caller must not hold `slots`).
    pub(crate) fn maybe_clear_pmp_gpu_busy(&self) {
        let mut busy = self.pmp_floor_busy.lock();
        if *busy && !self.any_work_in_flight() {
            *busy = false;
            #[cfg(CONFIG_APPLE_PMP_REPORT)]
            // SAFETY: serialized under `pmp_floor_busy`; `apple_pmp_floor_gpu_activity`
            // uses `spin_lock_irqsave` and is callable in any non-NMI context.
            unsafe { bindings::apple_pmp_floor_gpu_activity(false); }
        }
    }

    pub(super) fn force_clear_pmp_gpu_busy(&self) {
        let mut busy = self.pmp_floor_busy.lock();
        if *busy {
            *busy = false;
            #[cfg(CONFIG_APPLE_PMP_REPORT)]
            // SAFETY: serialized under `pmp_floor_busy`; `apple_pmp_floor_gpu_activity`
            // uses `spin_lock_irqsave` and is callable in any non-NMI context.
            unsafe { bindings::apple_pmp_floor_gpu_activity(false); }
        }
    }

    /// Schedule `classic_power_work` for the SKSM CLPC busy-share path under `classic_power.lock()`,
    /// pulling an already-pending timer forward with `delayed_work_mod` whenever a shorter lift or
    /// idle-clear deadline supersedes an earlier window-close / idle-reset timer.
    fn schedule_sksm_clpc_power(
        &self,
        armed_deadline_ns: &mut Option<u64>,
        now: u64,
        next: Option<u64>,
        from_service: bool,
    ) {
        let (sched, new_deadline) =
            power::sksm_clpc_schedule(*armed_deadline_ns, now, next, from_service);
        match sched {
            power::ClassicPowerSchedule::None => {
                *armed_deadline_ns = new_deadline;
            }
            power::ClassicPowerSchedule::ArmMs(delay_ms) => {
                if shim::delayed_work_arm(self.classic_power_work(), delay_ms) {
                    *armed_deadline_ns = new_deadline;
                }
            }
            power::ClassicPowerSchedule::ModMs(delay_ms) => {
                let work = self.classic_power_work();
                if !work.is_null() {
                    shim::delayed_work_mod(work, delay_ms);
                    *armed_deadline_ns = new_deadline;
                }
            }
        }
    }

    /// Record completed windows in order under classic_power. Do not take
    /// the governor lock or divide on a steady-state submission.
    fn record_sksm_load(&self, action: Option<power::ClpcBusyAction>) {
        if let Some(sample) = action {
            self.sksm_load_effort.store(power::load_effort(sample), Ordering::Relaxed);
        }
    }

    pub(super) fn sksm_clpc_busy_publish(&self) {
        if self.spec.is_classic() || self.clpc_raw.load(Ordering::Relaxed) == 0 { return; }
        /* Pair with `sksm_clpc_busy_drained()`: order the caller's slot activation before
         * testing `classic_power_steady` so a concurrent drain cannot mark CLPC busy-share
         * idle while this doorbell takes the steady fast path. */
        core::sync::atomic::fence(Ordering::SeqCst);
        if self.power_now() < self.classic_power_steady.load(Ordering::Acquire) {
            return;
        }
        let pending = {
            let mut p = self.classic_power.lock();
            let now = self.power_now();
            let (exec_ns, unmeasured) = self.feed.take_clpc_exec();
            p.clpc_busy.record_exec(exec_ns, unmeasured);
            let action = p.clpc_busy.on_publish(now);
            self.record_sksm_load(action);
            let pending = self.record_clpc_busy_action(&mut p, action);
            let mut next = power::sksm_clpc_next_check(p.clpc_busy.next_check(now), true);
            if self.spec.has_demand_effort() {
                next = p.clpc_busy.ramp_check(now, next);
            }
            self.schedule_sksm_clpc_power(&mut p.sksm_clpc_deadline_ns, now, next, false);
            let steady = power::sksm_clpc_steady_until(
                p.clpc_busy.steady_until(),
                p.sksm_clpc_deadline_ns.is_some(),
            );
            self.classic_power_steady.store(steady, Ordering::Release);
            pending
        };
        self.apply_classic_clpc_busy(pending);
    }

    pub(super) fn sksm_clpc_busy_drained(&self) {
        if self.spec.is_classic() || self.clpc_raw.load(Ordering::Relaxed) == 0 { return; }
        let pending = {
            let mut p = self.classic_power.lock();
            /* Dekker pair with `sksm_clpc_busy_publish()`: clear `classic_power_steady`
             * before re-checking `any_work_in_flight()` so a concurrent doorbell cannot
             * both take the steady fast path and be overwritten as idle here. */
            self.classic_power_steady.store(0, Ordering::Release);
            core::sync::atomic::fence(Ordering::SeqCst);
            if self.any_work_in_flight() { return; }
            let now = self.power_now();
            let (exec_ns, unmeasured) = self.feed.take_clpc_exec();
            p.clpc_busy.record_exec(exec_ns, unmeasured);
            if self.spec.has_demand_effort() {
                let end = crate::fence::now_ns();
                let light = p.clpc_busy.light_run(now) && !self.feed.sustained(end);
                self.last_light_drain_ns.store(if light { end } else { 0 }, Ordering::Release);
                if light {
                    self.clpc_light_drain();
                }
            }
            let action = p.clpc_busy.on_drain(now);
            self.record_sksm_load(action);
            let pending = self.record_clpc_busy_action(&mut p, action);
            let next = p.clpc_busy.next_check(now);
            self.schedule_sksm_clpc_power(&mut p.sksm_clpc_deadline_ns, now, next, false);
            pending
        };
        self.apply_classic_clpc_busy(pending);
    }

    pub(super) fn sksm_clpc_busy_service(&self) {
        if self.spec.is_classic() || self.clpc_raw.load(Ordering::Relaxed) == 0 { return; }
        let (active, boost, pending) = {
            let mut p = self.classic_power.lock();
            /* Dekker pair with `sksm_clpc_busy_publish()`: clear `classic_power_steady`
             * before sampling `any_work_in_flight()` so an early service tick cannot
             * observe `active == false` while a concurrent doorbell skips the lock via
             * the steady fast path. */
            self.classic_power_steady.store(0, Ordering::Release);
            core::sync::atomic::fence(Ordering::SeqCst);
            let now = self.power_now();
            let active = self.is_healthy() && self.any_work_in_flight();
            let (exec_ns, unmeasured) = self.feed.take_clpc_exec();
            p.clpc_busy.record_exec(exec_ns, unmeasured);
            let action = p.clpc_busy.on_service(now, active);
            self.record_sksm_load(action);
            let pending = self.record_clpc_busy_action(&mut p, action);
            let mut next = power::sksm_clpc_next_check(p.clpc_busy.next_check(now), active);
            let boost = !p.clpc_busy.light_run(now);
            if active && self.spec.has_demand_effort() {
                next = p.clpc_busy.ramp_check(now, next);
            }
            self.schedule_sksm_clpc_power(&mut p.sksm_clpc_deadline_ns, now, next, true);
            let steady = power::sksm_clpc_steady_until(
                p.clpc_busy.steady_until(),
                active && p.sksm_clpc_deadline_ns.is_some(),
            );
            self.classic_power_steady.store(steady, Ordering::Release);
            (active, boost, pending)
        };
        self.apply_classic_clpc_busy(pending);
        if active {
            self.refresh_sksm_clpc_active(boost);
        }
    }

    pub(super) fn sksm_clpc_busy_clear(&self) {
        if self.spec.is_classic() { return; }
        shim::delayed_work_cancel(self.classic_power_work());
        let pending = {
            let mut p = self.classic_power.lock();
            let _ = self.feed.take_clpc_exec();
            p.clpc_busy.clear_active();
            self.sksm_load_effort.store(0, Ordering::Relaxed);
            p.sksm_clpc_deadline_ns = None;
            self.classic_power_steady.store(0, Ordering::Release);
            self.record_clpc_busy_action(&mut p, Some(power::ClpcBusyAction::Clear))
        };
        self.apply_classic_clpc_busy(pending);
    }

    fn sksm_desired_effort(&self, keepalive: bool, queued: bool) -> (u32, u64) {
        let (effort, waits) = self.sksm_demand(keepalive, queued);
        if effort == power::FULL_EFFORT {
            return (effort, waits);
        }
        // Apply both floors even on a cache hit or an active-work refresh.
        let floor = self.sksm_light_effort.load(Ordering::Acquire);
        let load = self.sksm_load_effort.load(Ordering::Relaxed);
        (effort.max(floor).max(load), waits)
    }

    fn sksm_demand(&self, keepalive: bool, queued: bool) -> (u32, u64) {
        if !self.spec.has_demand_effort() {
            return (power::FULL_EFFORT, 0);
        }
        let now = crate::fence::now_ns();
        let bound = queued || self.feed.sustained(now);
        let paced = !bound && power::paced_redraw(
            now, self.last_light_drain_ns.load(Ordering::Acquire),
        );
        let waiters = shim::out_waiters();
        let compute_waiters = shim::out_compute_waiters();
        if !keepalive && !paced {
            if let Some(hit) = self.m5_effort_fast.try_fast(now, bound, waiters, compute_waiters) {
                return hit;
            }
        }
        let mut st = self.m5_effort.lock();
        st.note_bound(bound);
        st.note_waiters(now, waiters);
        st.note_compute_waiters(now, compute_waiters);
        let effort = if keepalive {
            self.m5_effort_fast.invalidate();
            st.keepalive_effort()
        } else if paced {
            // The exception is for this frame only. Do not cache it across
            // a subsequent kick which may be feeding a busy game.
            self.m5_effort_fast.invalidate();
            let eff = st.paced_effort(waiters.0);
            st.note_published(eff);
            eff
        } else {
            let eff = power::m5_submission_effort(true, &st);
            st.note_published(eff);
            let valid_until = st.fastpath_valid_until(now, eff, waiters, compute_waiters);
            self.m5_effort_fast.publish(eff, valid_until, waiters.1, compute_waiters.1, bound);
            eff
        };
        (effort, waiters.1)
    }

    fn refresh_sksm_clpc_active(&self, boost: bool) {
        if self.clpc_raw.load(Ordering::Relaxed) != 0 {
            self.clpc_poking.fetch_add(1, Ordering::SeqCst);
            let raw = self.clpc_raw.load(Ordering::SeqCst) as usize as *mut shim::ClpcCtx;
            if !raw.is_null() {
                let (effort, seen_waits) = self.sksm_desired_effort(true, boost);
                shim::clpc_poke_effort(raw, effort, seen_waits);
            }
            self.clpc_poking.fetch_sub(1, Ordering::Release);
        }
        self.note_m5_thermal_activity();
    }

    fn prepare_clpc_busy_for_poke(&self, raw: *mut shim::ClpcCtx, queued_work: bool) {
        if self.power_now() < self.classic_power_steady.load(Ordering::Acquire) {
            return;
        }
        let urgent = queued_work
            || self.feed.sustained(crate::fence::now_ns())
            || shim::out_waiters().0 != 0
            || shim::out_compute_waiters().0 != 0
            || (self.spec.is_classic() && self.classic_waiter_count.load(Ordering::Acquire) != 0);
        let pending = {
            let mut p = self.classic_power.lock();
            if self.spec.is_classic() && !p.ready {
                return;
            }
            let now = self.power_now();
            let action = p.clpc_busy.on_poke(now, urgent);
            if !self.spec.is_classic() {
                self.record_sksm_load(action);
            }
            self.record_clpc_busy_action(&mut p, action)
        };
        self.apply_clpc_busy_raw(raw, pending);
    }

    #[inline]
    pub(crate) fn poke_clpc(&self, batch: bool) {
        if self.clpc_raw.load(Ordering::Relaxed) != 0 {
            self.clpc_poking.fetch_add(1, Ordering::SeqCst);
            let raw = self.clpc_raw.load(Ordering::SeqCst) as usize as *mut shim::ClpcCtx;
            if !raw.is_null() {
                // Before the first slot of this kick becomes visible, include other
                // submitters at the gate as well as previously published work.
                let queued_work = batch
                    || self.kick_in_flight.load(Ordering::Acquire) > 1
                    || !self.active_slots.is_empty();
                self.prepare_clpc_busy_for_poke(raw, queued_work);
                let queued = self.spec.has_demand_effort() && queued_work;
                let (effort, seen_waits) = self.sksm_desired_effort(false, queued);
                shim::clpc_poke_effort(raw, effort, seen_waits);
            }
            self.clpc_poking.fetch_sub(1, Ordering::Release);
        }
        self.note_m5_thermal_activity();
    }

    #[inline]
    pub(crate) fn note_clpc_submissions(&self, count: u32) {
        if count == 0 || self.clpc_raw.load(Ordering::Relaxed) == 0 {
            return;
        }
        self.clpc_poking.fetch_add(1, Ordering::SeqCst);
        let raw = self.clpc_raw.load(Ordering::SeqCst) as usize as *mut shim::ClpcCtx;
        if !raw.is_null() {
            shim::clpc_note_submissions(raw, count);
        }
        self.clpc_poking.fetch_sub(1, Ordering::Release);
    }

    pub(crate) fn note_m5_submission_history(&self, submissions: u8) {
        let base = load_ptr::<u8>(&self.m5_status_cfg_cpu);
        if base.is_null() || submissions == 0 { return; }
        let (off_hist, off_gen, off_slots) =
            initdata::m5_submission_history_offs(self.profile.abi_id);
        for _ in 0..8 {
            // SAFETY: `base` points into live `priv_cluster` (`off_slots + 256` within bounds).
            unsafe {
                let g0 = rd_u32(base.add(off_gen));
                if (g0 & 1) != 0 {
                    core::hint::spin_loop();
                    continue;
                }
                let s0 = self.m5_hist_seq.load(Ordering::Acquire);
                let cached = if s0 != 0 && (s0 & 1) == 0 {
                    let (gen, period, count) = (
                        self.m5_hist_gen.load(Ordering::Relaxed),
                        self.m5_hist_period.load(Ordering::Relaxed),
                        self.m5_hist_count.load(Ordering::Relaxed),
                    );
                    core::sync::atomic::fence(Ordering::Acquire);
                    (s0 == self.m5_hist_seq.load(Ordering::Relaxed) && gen == g0)
                        .then_some((period, count))
                } else { None };
                let (period, count) = match cached {
                    Some(geom) => geom,
                    None => {
                        let [w0, w1, w2, w3] =
                            core::array::from_fn(|i| u64::from(rd_u32(base.add(off_hist + i * 4))));
                        core::sync::atomic::fence(Ordering::Acquire);
                        if g0 != rd_u32(base.add(off_gen)) {
                            core::hint::spin_loop();
                            continue;
                        }
                        let (period, count) = (w0 | (w1 << 32), w2 | (w3 << 32));
                        let seq = self.m5_hist_seq.load(Ordering::Relaxed);
                        if (seq & 1) == 0 && self.m5_hist_seq.compare_exchange(
                                seq, seq.wrapping_add(1), Ordering::Acquire, Ordering::Relaxed,
                            ).is_ok() {
                            core::sync::atomic::fence(Ordering::Release);
                            self.m5_hist_gen.store(g0, Ordering::Relaxed);
                            self.m5_hist_period.store(period, Ordering::Relaxed);
                            self.m5_hist_count.store(count, Ordering::Relaxed);
                            let next = seq.wrapping_add(2);
                            let nv = if next == 0 { 2 } else { next };
                            self.m5_hist_seq.store(nv, Ordering::Release);
                        }
                        (period, count)
                    }
                };
                let Some(idx) =
                    m5_history_slot(shim::timer_counter(), shim::timer_freq(), period, count)
                else { return; };
                let slot_ptr = base.add(off_slots + idx);
                let cur = core::ptr::read_volatile(slot_ptr);
                core::ptr::write_volatile(slot_ptr, cur.wrapping_add(submissions));
                shim::dsb_st();
                return;
            }
        }
    }

    /// # Safety
    /// Caller holds `self.sksm_tx`.
    pub(super) unsafe fn inc_sksm_power_assert_tally(&self) {
        let pol_cpu = load_ptr::<u8>(&self.sksm_policy_cpu);
        if pol_cpu.is_null() { return; }
        let tally_off = self.sksm_power_assert_tally_off();
        // SAFETY: `pol_cpu` covers 0x4000 bytes (`tally_off + 4 <= 0x4000`), under `sksm_tx`.
        unsafe {
            shim::flush_inval_range(pol_cpu.add(tally_off & !63), 128);
            let p = pol_cpu.add(tally_off);
            let mut raw = [0u8; 4];
            core::ptr::copy_nonoverlapping(p, raw.as_mut_ptr(), 4);
            let nv = u32::from_le_bytes(raw).wrapping_add(1).to_le_bytes();
            core::ptr::copy_nonoverlapping(nv.as_ptr(), p, 4);
            shim::clean_range(pol_cpu.add(tally_off & !63), 128);
        }
    }

    pub(super) fn sksm_post_idle_power(&self, allow: bool, wait: bool) -> Result<u32> {
        let asserts_power = !self.spec.is_hal400();
        let fill = |r: &mut [u8]| {
            put_u32(r, 0x00, abi::DEVCTL_IDLE_POWER_OFF);
            put_u32(r, 0x04, u32::from(allow));
        };
        if wait { return self.sksm_devctl_post_waiting(asserts_power, fill); }
        self.sksm_devctl_post(asserts_power, fill).map_err(|e| if e == EBUSY { EAGAIN } else { e })
    }

    fn sksm_wait_idle_power(&self, next: u32, powered: bool) -> Result {
        const RETIRE_POLLS: u32 = 20;
        const POWER_POLLS: u32 = 250;
        let ctrl_st = self.pri_ctrl_state();
        if ctrl_st.is_null() { return Err(ENODEV); }
        let mut retired = false;
        for elapsed in 0..RETIRE_POLLS + POWER_POLLS {
            if self.crashed.load(Ordering::Acquire) != 0 { return Err(EIO); }
            if !retired {
                shim::flush_inval_range(ctrl_st.cast::<u8>(), core::mem::size_of::<FwRingState>());
                // SAFETY: `ctrl_st` is a valid device-lifetime `FwRingState`.
                let (cons, comp) = unsafe {
                    (
                        u32::from_le(core::ptr::read_volatile(&raw const (*ctrl_st).consumer)),
                        u32::from_le(core::ptr::read_volatile(&raw const (*ctrl_st).completion)),
                    )
                };
                retired = (cons.wrapping_sub(next) & 0xff) < 128
                    && (comp.wrapping_sub(next) & 0xff) < 128;
                if !retired && elapsed + 1 >= RETIRE_POLLS { break; }
            }
            if retired && (!powered || self.sksm_render_powered().is_ok()) { return Ok(()); }
            fsleep(Delta::from_millis(1));
        }
        Err(ETIMEDOUT)
    }

    pub(crate) fn sksm_devctl_power_hold(&self, hold: bool) -> Result {
        if !hold {
            let res = self.sksm_post_idle_power(true, true)
                .and_then(|next| self.sksm_wait_idle_power(next, false));
            self.render_release_pending.store(res.is_err(), Ordering::Release);
            if let Err(e) = res {
                if let Some(dev) = self.dev() {
                    dev_warn!(dev, "Could not restore render idle policy: {:?}\n", e);
                }
            }
            return res;
        }
        let mut posted = false;
        let res = (|| {
            for _ in 0..3 {
                let powered = self.sksm_render_powered().is_ok();
                let next = self.sksm_post_idle_power(false, false)?;
                posted = true;
                self.sksm_wait_idle_power(next, true)?;
                if !powered {
                    let next = self.sksm_post_idle_power(false, false)?;
                    self.sksm_wait_idle_power(next, true)?;
                }
                if self.sksm_render_powered().is_ok() { return Ok(()); }
            }
            Err(EAGAIN)
        })();
        if res.is_err() && posted { let _ = self.sksm_devctl_power_hold(false); }
        res
    }

    pub(crate) fn render_power_release_pending(&self) -> bool {
        self.render_release_pending.load(Ordering::Acquire)
    }

    pub(crate) fn retry_render_power_release(&self) {
        if self.render_release_pending.load(Ordering::Acquire) {
            let _ = self.sksm_devctl_power_hold(false);
        }
    }

    pub(crate) fn hold_render_power(&self) -> Result<RenderPowerHold<'_>> {
        self.sksm_devctl_power_hold(true)?;
        Ok(RenderPowerHold(self))
    }

    pub(crate) fn sksm_render_powered(&self) -> Result {
        if self.sgx_base.is_null() || self.sgx_size <= 0xe01004 { return Err(ENODEV); }
        // SAFETY: bounds checked above.
        let pwr = unsafe { core::ptr::read_volatile(self.sgx_base.add(0xe01000).cast::<u32>()) };
        if (pwr & 0xf) == 0 { Err(EAGAIN) } else { Ok(()) }
    }

    pub(super) fn floor_classic_power(&self, err: Error) {
        let globals: *mut u8 = load_ptr(&self.classic_globals_cpu);
        let (before, pending) = {
            let mut p = self.classic_power.lock();
            p.ready = false;
            let _ = self.feed.take_clpc_exec();
            p.clpc_busy.clear_active();
            self.classic_power_steady.store(0, Ordering::Release);
            let pending = self.record_clpc_busy_action(&mut p, Some(power::ClpcBusyAction::Clear));
            (p.effective, pending)
        };
        self.apply_classic_clpc_busy(pending);
        let mut written = 0usize;
        if !globals.is_null() {
            // SAFETY: Globals live until `Firmware` drops; selectors sit in first 0x100 B.
            unsafe {
                for off in CLASSIC_PSTATE_SELECTORS {
                    wr_u32(globals.add(off), CLASSIC_FLOOR_SELECTOR);
                    written += 1;
                }
                shim::clean_range(globals.add(0x80), 64);
            }
        }
        if let Some(dev) = self.dev() {
            let outcome = if written == CLASSIC_PSTATE_SELECTORS.len() {
                "S1"
            } else { "unchanged (Globals unwritable)" };
            dev_err!(
                dev, "fail-stop ({:?}): host p-state S{} -> {} ({}/{} selectors written)\n",
                err, before, outcome, written, CLASSIC_PSTATE_SELECTORS.len(),
            );
        }
    }
}
