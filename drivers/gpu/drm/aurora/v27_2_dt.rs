// SPDX-License-Identifier: GPL-2.0-only

//! Device Tree loader for Tier 3 (G13/G14) firmware 27.2 operating points,
//! power/thermal controller tuning, auxiliary CS/AFR tables, and loader SRAM
//! calibration (`/chosen/aurora-gpu-resources/sgx/adt-perf-states-sram`).

#![allow(dead_code)]

use kernel::bindings;
use kernel::prelude::*;

use crate::shim;
use crate::v27_2_root::{
    SoftF32, V27_2PState, V27_2PowerParams, V27_2PowerZone, V27_2SocParams, HW_PERF_ROWS,
    V27_2_MAX_VOLT_RAILS,
};

const MAX_ZONES: usize = 5;
const MAX_AUX_STATES: usize = 16;

/* Verified IEEE-754 defaults matching Apple G13/G14 DT fallback constants. */
const DEF_PERF_KI: SoftF32 = SoftF32::from_bits(0x40fc_a95a); /* 7.8956833 */
const DEF_PERF_KP: SoftF32 = SoftF32::from_bits(0x416b_53d1); /* 14.707963 */
const DEF_PWR_KI: SoftF32 = SoftF32::from_bits(0x3ca5_9586); /* 0.0202129 */
const DEF_PWR_KP: SoftF32 = SoftF32::from_bits(0x40a9_0fdb); /* 5.2831855 */
const DEF_SE_KI: SoftF32 = SoftF32::from_bits(0xc248_0000); /* -50.0 */
const DEF_SE_KI_1: SoftF32 = SoftF32::from_bits(0xc2c8_0000); /* -100.0 */
const DEF_SE_KP: SoftF32 = SoftF32::from_bits(0xc0a0_0000); /* -5.0 */
const DEF_SE_KP_1: SoftF32 = SoftF32::from_bits(0xc120_0000); /* -10.0 */

/// Owned DT configuration loaded at probe for a G13/G14 firmware 27.2 GPU.
pub(crate) struct V27_2DtConfig {
    pub(crate) states: KVec<V27_2PState>,
    pub(crate) aux_cs: KVec<V27_2PState>,
    pub(crate) aux_afr: KVec<V27_2PState>,
    pub(crate) zones: KVec<V27_2PowerZone>,
    pub(crate) copy_bytes: u32,
    pub(crate) has_sram_table: bool,
    pub(crate) perf_base_pstate: u32,
    pub(crate) perf_max_pstate: u32,
    pub(crate) min_sram_microvolt: u32,
    pub(crate) max_power_mw: u32,
    pub(crate) max_freq_mhz: u32,
    pub(crate) power_sample_period: u32,
    pub(crate) pwr_sample_period_aic_clks: u32,
    pub(crate) pwr_controller_from_dt: bool,
    pub(crate) pwr_filter_time_constant: u32,
    pub(crate) pwr_integral_gain: SoftF32,
    pub(crate) pwr_integral_min_clamp: i32,
    pub(crate) pwr_proportional_gain: SoftF32,
    pub(crate) pwr_min_duty_cycle: u32,
    pub(crate) ppm_filter_time_constant_ms: u32,
    pub(crate) ppm_ki: SoftF32,
    pub(crate) ppm_kp: SoftF32,
    pub(crate) perf_tgt_utilization: u32,
    pub(crate) perf_boost_min_util: u32,
    pub(crate) perf_boost_ce_step: u32,
    pub(crate) perf_reset_iters: u32,
    pub(crate) perf_filter_drop_threshold: u32,
    pub(crate) perf_filter_time_constant: u32,
    pub(crate) perf_filter_time_constant2: u32,
    pub(crate) perf_integral_gain: SoftF32,
    pub(crate) perf_integral_gain2: SoftF32,
    pub(crate) perf_integral_min_clamp: i32,
    pub(crate) perf_proportional_gain: SoftF32,
    pub(crate) perf_proportional_gain2: SoftF32,
    pub(crate) fast_die0_release_temp_cc: u32,
    pub(crate) fast_die0_integral_gain: SoftF32,
    pub(crate) fast_die0_proportional_gain: SoftF32,
    pub(crate) avg_power_target_filter_tc: u32,
    pub(crate) avg_power_filter_tc_ms: u32,
    pub(crate) avg_power_ki_only: SoftF32,
    pub(crate) avg_power_kp: SoftF32,
    pub(crate) avg_power_min_duty_cycle: u32,
    pub(crate) se_filter_time_constant: u32,
    pub(crate) se_filter_time_constant_1: u32,
    pub(crate) se_ki: SoftF32,
    pub(crate) se_ki_1: SoftF32,
    pub(crate) se_kp: SoftF32,
    pub(crate) se_kp_1: SoftF32,
    pub(crate) se_reset_criteria: u32,
}

fn read_u32_opt(dev: *mut bindings::device, prop: &CStr) -> Option<u32> {
    let mut v = [0u32; 1];
    if shim::of_read_u32_array(dev, prop, &mut v) == 0 {
        Some(v[0])
    } else {
        None
    }
}

fn read_u32_req(dev: *mut bindings::device, prop: &CStr) -> Result<u32> {
    match read_u32_opt(dev, prop) {
        Some(v) => Ok(v),
        None => {
            if !dev.is_null() {
                // SAFETY: `dev` is live during probe.
                let d: &kernel::device::Device = unsafe { kernel::device::Device::from_raw(dev) };
                dev_err!(d, "Tier 3 DT missing required property {:?}\n", prop);
            }
            Err(EINVAL)
        }
    }
}

fn read_f32_opt(dev: *mut bindings::device, prop: &CStr) -> Option<SoftF32> {
    read_u32_opt(dev, prop).map(SoftF32::from_bits)
}

fn read_f32_req(dev: *mut bindings::device, prop: &CStr) -> Result<SoftF32> {
    read_u32_req(dev, prop).map(SoftF32::from_bits)
}

#[inline(never)]
fn load_opp_table(
    dev: *mut bindings::device,
    table: &CStr,
    cap: usize,
) -> Result<KVec<V27_2PState>> {
    read_opp_table(cap, |hz, pwr_mw, volt_mv, cells, max_cells| {
        shim::of_read_v27_2_opps(dev, table, hz, pwr_mw, volt_mv, cells, max_cells)
    })
}

/// `read` fills one row per operating point, as [`shim::of_read_v27_2_opps`] does.
pub(crate) fn read_opp_table(
    cap: usize,
    read: impl FnOnce(&mut [u64], &mut [u32], &mut [u32], &mut [u32], usize) -> i32,
) -> Result<KVec<V27_2PState>> {
    let cap = cap.min(HW_PERF_ROWS);
    let mut hz = [0u64; HW_PERF_ROWS];
    let mut pwr_mw = [0u32; HW_PERF_ROWS];
    let mut volt_mv = [0u32; HW_PERF_ROWS * V27_2_MAX_VOLT_RAILS];
    let mut cells = [0u32; HW_PERF_ROWS];
    let n = read(
        &mut hz[..cap],
        &mut pwr_mw[..cap],
        &mut volt_mv[..cap * V27_2_MAX_VOLT_RAILS],
        &mut cells[..cap],
        V27_2_MAX_VOLT_RAILS,
    );
    if n <= 0 {
        return Err(EINVAL);
    }
    let count = (n as usize).min(cap);
    let mut out = KVec::with_capacity(count, GFP_KERNEL)?;
    for i in 0..count {
        let freq_hz = u32::try_from(hz[i]).map_err(|_| EINVAL)?;
        let vc = cells[i] as usize;
        if vc == 0 || vc > V27_2_MAX_VOLT_RAILS {
            return Err(EINVAL);
        }
        let mut vm = [0u32; V27_2_MAX_VOLT_RAILS];
        vm[..vc].copy_from_slice(
            &volt_mv[i * V27_2_MAX_VOLT_RAILS..i * V27_2_MAX_VOLT_RAILS + vc],
        );
        out.push(
            V27_2PState {
                freq_hz,
                pwr_mw: pwr_mw[i],
                volt_mv: vm,
                volt_count: vc,
                sram_mv: [0; V27_2_MAX_VOLT_RAILS],
            },
            GFP_KERNEL,
        )?;
    }
    Ok(out)
}

/// Apply loader `/chosen/aurora-gpu-resources/sgx/adt-perf-states-sram` onto
/// `states[..count]`. Returns `Ok(true)` if the table was present and applied,
/// `Ok(false)` if absent, or `Err(EINVAL)` if malformed.
pub(crate) fn apply_adt_sram_table(
    raw: &[u8],
    states: &mut [V27_2PState],
    min_sram_mv: u32,
) -> Result<bool> {
    if raw.is_empty() {
        return Ok(false);
    }
    let count = states.len();
    let row = count * 8;
    if row == 0 || raw.len() % row != 0 {
        return Err(EINVAL);
    }
    let tables = raw.len() / row;
    if tables > 16 {
        return Err(EINVAL);
    }
    for (i, st) in states.iter_mut().enumerate() {
        if st.volt_count == 0 || st.volt_count > V27_2_MAX_VOLT_RAILS {
            return Err(EINVAL);
        }
        for rail in 0..st.volt_count {
            let mv = st.volt_mv[rail];
            if rail < tables {
                let at = (rail * count + i) * 8;
                let freq = u32::from_le_bytes([
                    raw[at],
                    raw[at + 1],
                    raw[at + 2],
                    raw[at + 3],
                ]);
                let sram = u32::from_le_bytes([
                    raw[at + 4],
                    raw[at + 5],
                    raw[at + 6],
                    raw[at + 7],
                ]);
                if freq != st.freq_hz || sram < mv || sram == 0 {
                    return Err(EINVAL);
                }
                st.sram_mv[rail] = sram;
            } else if min_sram_mv == 0 {
                return Err(EINVAL);
            } else {
                st.sram_mv[rail] = mv.max(min_sram_mv);
            }
        }
    }
    Ok(true)
}

impl V27_2DtConfig {
    /// Load all G13/G14 firmware 27.2 power and OPP parameters from Device Tree.
    #[inline(never)]
    pub(crate) fn load(dev: *mut bindings::device, soc: &'static V27_2SocParams) -> Result<Self> {
        let mut states = load_opp_table(dev, c"operating-points-v2", HW_PERF_ROWS)?;
        let state_count = states.len();
        if state_count < 2 {
            return Err(EINVAL);
        }

        let min_sram_microvolt = read_u32_req(dev, c"apple,min-sram-microvolt")?;
        let min_sram_mv = min_sram_microvolt / 1000;

        /* Apply optional loader SRAM calibration table under /chosen/aurora-gpu-resources/sgx. */
        let mut sram_raw = KVec::new();
        sram_raw.resize(16 * HW_PERF_ROWS * 8, 0u8, GFP_KERNEL)?;
        let sram_len = shim::of_read_adt_sram(&mut sram_raw);
        let has_sram_table = if sram_len > 0 {
            apply_adt_sram_table(
                &sram_raw[..(sram_len as usize).min(sram_raw.len())],
                &mut states[..state_count],
                min_sram_mv,
            )?
        } else {
            false
        };
        if !soc.is_g13 && !has_sram_table {
            return Err(EINVAL);
        }
        if !has_sram_table {
            if min_sram_mv == 0 {
                return Err(EINVAL);
            }
            for st in &mut states[..state_count] {
                if st.volt_count > V27_2_MAX_VOLT_RAILS {
                    return Err(EINVAL);
                }
                for rail in 0..st.volt_count {
                    st.sram_mv[rail] = st.volt_mv[rail].max(min_sram_mv);
                }
            }
        }

        let (aux_cs, aux_afr) = if soc.has_csafr {
            let mut cs = load_opp_table(dev, c"apple,cs-opp", MAX_AUX_STATES)?;
            let mut afr = load_opp_table(dev, c"apple,afr-opp", MAX_AUX_STATES)?;
            let csafr_min_sram_mv = read_u32_opt(dev, c"apple,csafr-min-sram-microvolt")
                .map_or(min_sram_mv, |uv| uv / 1000);
            for st in Iterator::chain(cs.iter_mut(), afr.iter_mut()) {
                if st.volt_count > V27_2_MAX_VOLT_RAILS {
                    return Err(EINVAL);
                }
                for rail in 0..st.volt_count {
                    st.sram_mv[rail] = st.volt_mv[rail].max(csafr_min_sram_mv);
                }
            }
            (cs, afr)
        } else {
            (KVec::new(), KVec::new())
        };

        let mut pz_raw = [0u32; MAX_ZONES * 3];
        let pz_n = shim::of_read_u32_var(dev, c"apple,power-zones", &mut pz_raw);
        let mut zones = KVec::new();
        if pz_n > 0 {
            let n = (pz_n as usize).min(pz_raw.len());
            if n % 3 != 0 || n / 3 > MAX_ZONES {
                return Err(EINVAL);
            }
            for chunk in pz_raw[..n].chunks_exact(3) {
                zones.push(
                    V27_2PowerZone {
                        target: chunk[0],
                        target_offset: chunk[1],
                        filter_tc: chunk[2],
                    },
                    GFP_KERNEL,
                )?;
            }
        }

        let copy_bytes = read_u32_req(dev, c"apple,coredump-copy-buffer")?;
        let power_sample_period = read_u32_req(dev, c"apple,power-sample-period")?;
        if power_sample_period == 0 {
            return Err(EINVAL);
        }

        let pwr_tc_opt = read_u32_opt(dev, c"apple,pwr-filter-time-constant");
        let pwr_ki_opt = read_f32_opt(dev, c"apple,pwr-integral-gain");
        let pwr_clamp_opt = read_u32_opt(dev, c"apple,pwr-integral-min-clamp");
        let pwr_kp_opt = read_f32_opt(dev, c"apple,pwr-proportional-gain");
        let pwr_controller_from_dt = pwr_tc_opt.is_some()
            && pwr_ki_opt.is_some()
            && pwr_clamp_opt.is_some()
            && pwr_kp_opt.is_some();

        let mut max_power_mw = 0u32;
        let mut max_freq_hz = 0u32;
        for st in &states[..state_count] {
            if st.pwr_mw > max_power_mw {
                max_power_mw = st.pwr_mw;
            }
            if st.freq_hz > max_freq_hz {
                max_freq_hz = st.freq_hz;
            }
        }

        let release_temp = read_u32_opt(dev, c"apple,fast-die0-release-temp").unwrap_or(80);
        let default_aic_clks = (soc.base_clock_hz / 1000).saturating_mul(power_sample_period);

        Ok(Self {
            states,
            aux_cs,
            aux_afr,
            zones,
            copy_bytes,
            has_sram_table,
            perf_base_pstate: read_u32_opt(dev, c"apple,perf-base-pstate").unwrap_or(1),
            perf_max_pstate: (state_count - 1) as u32,
            min_sram_microvolt,
            max_power_mw,
            max_freq_mhz: max_freq_hz / 1_000_000,
            power_sample_period,
            pwr_sample_period_aic_clks: read_u32_opt(dev, c"apple,pwr-sample-period-aic-clks")
                .unwrap_or(default_aic_clks),
            pwr_controller_from_dt,
            pwr_filter_time_constant: pwr_tc_opt.unwrap_or(313),
            pwr_integral_gain: pwr_ki_opt.unwrap_or(DEF_PWR_KI),
            pwr_integral_min_clamp: pwr_clamp_opt.unwrap_or(0) as i32,
            pwr_proportional_gain: pwr_kp_opt.unwrap_or(DEF_PWR_KP),
            pwr_min_duty_cycle: read_u32_req(dev, c"apple,pwr-min-duty-cycle")?,
            ppm_filter_time_constant_ms: read_u32_req(dev, c"apple,ppm-filter-time-constant-ms")?,
            ppm_ki: read_f32_req(dev, c"apple,ppm-ki")?,
            ppm_kp: read_f32_req(dev, c"apple,ppm-kp")?,
            perf_tgt_utilization: read_u32_req(dev, c"apple,perf-tgt-utilization")?,
            perf_boost_min_util: read_u32_opt(dev, c"apple,perf-boost-min-util").unwrap_or(100),
            perf_boost_ce_step: read_u32_opt(dev, c"apple,perf-boost-ce-step").unwrap_or(25),
            perf_reset_iters: read_u32_opt(dev, c"apple,perf-reset-iters").unwrap_or(6),
            perf_filter_drop_threshold: read_u32_req(dev, c"apple,perf-filter-drop-threshold")?,
            perf_filter_time_constant: read_u32_req(dev, c"apple,perf-filter-time-constant")?,
            perf_filter_time_constant2: read_u32_req(dev, c"apple,perf-filter-time-constant2")?,
            perf_integral_gain: read_f32_opt(dev, c"apple,perf-integral-gain")
                .unwrap_or(DEF_PERF_KI),
            perf_integral_gain2: read_f32_req(dev, c"apple,perf-integral-gain2")?,
            perf_integral_min_clamp: read_u32_req(dev, c"apple,perf-integral-min-clamp")? as i32,
            perf_proportional_gain: read_f32_opt(dev, c"apple,perf-proportional-gain")
                .unwrap_or(DEF_PERF_KP),
            perf_proportional_gain2: read_f32_req(dev, c"apple,perf-proportional-gain2")?,
            fast_die0_release_temp_cc: 100 * release_temp,
            fast_die0_integral_gain: read_f32_req(dev, c"apple,fast-die0-integral-gain")?,
            fast_die0_proportional_gain: read_f32_req(dev, c"apple,fast-die0-proportional-gain")?,
            avg_power_target_filter_tc: read_u32_req(dev, c"apple,avg-power-target-filter-tc")?,
            avg_power_filter_tc_ms: read_u32_req(dev, c"apple,avg-power-filter-tc-ms")?,
            avg_power_ki_only: read_f32_req(dev, c"apple,avg-power-ki-only")?,
            avg_power_kp: read_f32_req(dev, c"apple,avg-power-kp")?,
            avg_power_min_duty_cycle: read_u32_req(dev, c"apple,avg-power-min-duty-cycle")?,
            se_filter_time_constant: read_u32_opt(dev, c"apple,se-filter-time-constant")
                .unwrap_or(9),
            se_filter_time_constant_1: read_u32_opt(dev, c"apple,se-filter-time-constant-1")
                .unwrap_or(3),
            se_ki: read_f32_opt(dev, c"apple,se-ki").unwrap_or(DEF_SE_KI),
            se_ki_1: read_f32_opt(dev, c"apple,se-ki-1").unwrap_or(DEF_SE_KI_1),
            se_kp: read_f32_opt(dev, c"apple,se-kp").unwrap_or(DEF_SE_KP),
            se_kp_1: read_f32_opt(dev, c"apple,se-kp-1").unwrap_or(DEF_SE_KP_1),
            se_reset_criteria: read_u32_opt(dev, c"apple,se-reset-criteria").unwrap_or(50),
        })
    }

    pub(crate) fn as_power_params(&self) -> V27_2PowerParams<'_> {
        V27_2PowerParams {
            perf_states: &self.states,
            perf_base_pstate: self.perf_base_pstate,
            perf_max_pstate: self.perf_max_pstate,
            min_sram_microvolt: self.min_sram_microvolt,
            max_power_mw: self.max_power_mw,
            max_freq_mhz: self.max_freq_mhz,
            power_sample_period: self.power_sample_period,
            pwr_sample_period_aic_clks: self.pwr_sample_period_aic_clks,
            pwr_controller_from_dt: self.pwr_controller_from_dt,
            pwr_filter_time_constant: self.pwr_filter_time_constant,
            pwr_integral_gain: self.pwr_integral_gain,
            pwr_integral_min_clamp: self.pwr_integral_min_clamp,
            pwr_proportional_gain: self.pwr_proportional_gain,
            pwr_min_duty_cycle: self.pwr_min_duty_cycle,
            ppm_filter_time_constant_ms: self.ppm_filter_time_constant_ms,
            ppm_ki: self.ppm_ki,
            ppm_kp: self.ppm_kp,
            perf_tgt_utilization: self.perf_tgt_utilization,
            perf_boost_min_util: self.perf_boost_min_util,
            perf_boost_ce_step: self.perf_boost_ce_step,
            perf_reset_iters: self.perf_reset_iters,
            perf_filter_drop_threshold: self.perf_filter_drop_threshold,
            perf_filter_time_constant: self.perf_filter_time_constant,
            perf_filter_time_constant2: self.perf_filter_time_constant2,
            perf_integral_gain: self.perf_integral_gain,
            perf_integral_gain2: self.perf_integral_gain2,
            perf_integral_min_clamp: self.perf_integral_min_clamp,
            perf_proportional_gain: self.perf_proportional_gain,
            perf_proportional_gain2: self.perf_proportional_gain2,
            fast_die0_release_temp_cc: self.fast_die0_release_temp_cc,
            fast_die0_integral_gain: self.fast_die0_integral_gain,
            fast_die0_proportional_gain: self.fast_die0_proportional_gain,
            avg_power_target_filter_tc: self.avg_power_target_filter_tc,
            avg_power_filter_tc_ms: self.avg_power_filter_tc_ms,
            avg_power_ki_only: self.avg_power_ki_only,
            avg_power_kp: self.avg_power_kp,
            avg_power_min_duty_cycle: self.avg_power_min_duty_cycle,
            se_filter_time_constant: self.se_filter_time_constant,
            se_filter_time_constant_1: self.se_filter_time_constant_1,
            se_ki: self.se_ki,
            se_ki_1: self.se_ki_1,
            se_kp: self.se_kp,
            se_kp_1: self.se_kp_1,
            se_reset_criteria: self.se_reset_criteria,
            power_zones: &self.zones,
            aux_cs: if !self.aux_cs.is_empty() {
                Some(&self.aux_cs)
            } else {
                None
            },
            aux_afr: if !self.aux_afr.is_empty() {
                Some(&self.aux_afr)
            } else {
                None
            },
        }
    }
}
