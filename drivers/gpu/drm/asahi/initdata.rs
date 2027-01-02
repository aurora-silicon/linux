// SPDX-License-Identifier: GPL-2.0-only OR MIT
#![allow(clippy::unusual_byte_groupings)]

//! GPU initialization data builder.
//!
//! The root of all interaction between the GPU firmware and the host driver is a complex set of
//! nested structures that we call InitData. This includes both GPU hardware/firmware configuration
//! and the pointers to the ring buffers and global data fields that are used for communication at
//! runtime.
//!
//! Many of these structures are poorly understood, so there are lots of hardcoded unknown values
//! derived from observing the InitData structures that macOS generates.

use crate::f32;
use crate::fw::initdata::*;
use crate::fw::types::*;
use crate::module_parameters;
use crate::{
    driver::AsahiDrmDevice,
    gem,
    gpu,
    hw,
    mmu, //
};
use kernel::error::{
    Error,
    Result, //
};
use kernel::io::{
    Io, //
};
use kernel::macros::versions;
use kernel::prelude::*;
use kernel::try_init;

use ::pin_init;
use ::pin_init::Init;

// A long vertex loop can go ten firmware polls without visible TA progress.
// Use the same budget as GLOBALS_PROGRESS in the 27.2 builder. A genuinely
// stalled TA command can take correspondingly longer to detect.
const TA_PROGRESS_POLLS: u32 = 100;

const MAX_PSTATES: usize = 16;
const MAX_VOLT_CLUSTERS: usize = 8;
const MAX_POWER_ZONES: usize = 5;
const MAX_LEAK_COEFS: usize = 8;
const MAX_AUX_LEAK_COEFS: usize = 2;
const MAX_UNK_CLUSTERS: usize = 8;
const MAX_CS_PSTATES: usize = 16;
const MAX_AFR_PSTATES: usize = 8;
const MAX_AUX_VOLT_DIES: usize = 2;
const MAX_GLOBAL_TAB: usize = 0x400;
const MAX_CURVE_T1: usize = 16;
const MAX_CURVE_T2: usize = 16;
const MAX_CURVE_T3_SERIES: usize = 8;

struct HwDataAParams {
    period_ms: u32,
    ppm_filter_tc_periods: u32,
    ppm_filter_tc_periods_x4: u32,
    #[allow(dead_code)]
    ppm_filter_tc_clks: u32,
    avg_power_filter_tc_periods: u32,
    avg_power_filter_tc_periods_x4: u32,
    #[allow(dead_code)]
    avg_power_filter_tc_clks: u32,
    avg_power_target_filter_tc_x4: u32,
    avg_power_target_filter_tc_xperiod: u32,
    #[allow(dead_code)]
    avg_power_target_filter_tc_clks: u32,
    fast_die0_release_temp_cc: u32,
    fast_die0_prop_tgt_delta_cc: u32,
    #[allow(dead_code)]
    se_filter_tc_ms: u32,
    #[allow(dead_code)]
    se_filter_tc_1_ms: u32,
    #[allow(dead_code)]
    se_filter_tc_clks: u64,
    #[allow(dead_code)]
    se_filter_tc_1_clks: u64,
    base_ps_scaled: u32,
    max_ps_scaled: u32,
    boost_ps_count: u32,
    pwr_pstate_max_dc_offset: i32,
}

struct HwDataBParams {
    base_ps: usize,
    base_freq: u32,
    max_pstate: u32,
    boost_step: Option<u32>,
    num_frags: u32,
    num_cores: u32,
}

struct GlobalsParams {
    period_ms: u32,
    avg_power_filter_tc_periods: u32,
    max_ps_scaled: u32,
    fast_die0_release_temp_cc: u32,
    fast_die0_prop_tgt_delta_cc: u32,
}

fn fill_curve(
    curve: &mut raw::HwDataShared2Curve,
    unk_0: u32,
    unk_4: u32,
    t1: &[u16],
    t2: &[i16],
    t3: &[KVec<i32>],
) -> Result {
    if t1.is_empty() || t1.len() > curve.t1.len() {
        return Err(EINVAL);
    }
    if t2.is_empty() || t2.len() > curve.t2.len() {
        return Err(EINVAL);
    }
    if t3.len() > curve.t3.len() {
        return Err(EINVAL);
    }
    for (i, b) in t3.iter().enumerate() {
        if b.len() > curve.t3[i].len() {
            return Err(EINVAL);
        }
    }

    curve.unk_0 = unk_0;
    curve.unk_4 = unk_4;
    (*curve.t1)[..t1.len()].copy_from_slice(t1);
    (*curve.t1)[t1.len()..].fill(t1[0]);
    (*curve.t2)[..t2.len()].copy_from_slice(t2);
    (*curve.t2)[t2.len()..].fill(t2[0]);
    for (i, a) in curve.t3.iter_mut().enumerate() {
        a.fill(0x3ffffff);
        if i < t3.len() {
            let b = &t3[i];
            (**a)[..b.len()].copy_from_slice(b);
        }
    }
    Ok(())
}

fn compute_shared2_curve_tables(
    curve_cfg: &hw::HwConfigShared2Curves,
    perf_states: &[hw::PState],
) -> Result<(KVec<u16>, KVec<KVec<i32>>)> {
    if perf_states.is_empty()
        || perf_states.len() > MAX_CURVE_T1
        || perf_states.len() > curve_cfg.t3_coefs.len()
        || curve_cfg.t2.is_empty()
        || curve_cfg.t2.len() > MAX_CURVE_T2
        || curve_cfg.t3_scales.len() > MAX_CURVE_T3_SERIES
    {
        return Err(EINVAL);
    }

    let mut t1 = KVec::new();
    let mut t3 = KVec::new();

    for _ in 0..curve_cfg.t3_scales.len() {
        t3.push(KVec::new(), GFP_KERNEL)?;
    }

    for (i, ps) in perf_states.iter().enumerate() {
        let t3_coef = curve_cfg.t3_coefs[i];
        if t3_coef == 0 {
            t1.push(0xffff, GFP_KERNEL)?;
            for j in t3.iter_mut() {
                j.push(0x3ffffff, GFP_KERNEL)?;
            }
            continue;
        }

        if ps.volt_mv.is_empty() {
            return Err(EINVAL);
        }
        let f_khz = u64::from(ps.freq_hz / 1000);
        let v_max = u64::from(ps.max_volt_mv());
        let denom = f_khz.checked_mul(v_max).filter(|&d| d != 0).ok_or(EINVAL)?;
        let t1_num = 1_000_000_000u64
            .checked_mul(u64::from(curve_cfg.t1_coef))
            .ok_or(EINVAL)?;
        let t1_val: u16 = (t1_num / denom).try_into().map_err(|_| EINVAL)?;
        t1.push(t1_val, GFP_KERNEL)?;

        let t3_denom = denom.checked_mul(6).ok_or(EINVAL)?;
        for (j, scale) in curve_cfg.t3_scales.iter().enumerate() {
            let t3_num = u64::from(t3_coef)
                .checked_mul(1_000_000_100)
                .and_then(|v| v.checked_mul(u64::from(*scale)))
                .ok_or(EINVAL)?;
            let t3_val: i32 = (t3_num / t3_denom).try_into().map_err(|_| EINVAL)?;
            t3[j].push(t3_val, GFP_KERNEL)?;
        }
    }

    Ok((t1, t3))
}

fn compute_rel_max_power(pwr_mw: u32, max_power_mw: u32) -> Result<u32> {
    if max_power_mw == 0 {
        return Err(EINVAL);
    }
    let scaled = u64::from(pwr_mw) * 100 / u64::from(max_power_mw);
    u32::try_from(scaled).map_err(|_| EINVAL)
}

fn compute_rel_boost_freq(freq_hz: u32, base_freq: u32, boost_step: Option<u32>) -> Result<u32> {
    let step = boost_step.filter(|&s| s != 0).ok_or(EINVAL)?;
    Ok(freq_hz.checked_sub(base_freq).ok_or(EINVAL)? / step)
}

fn select_hwdata_a_blob(dyncfg: &hw::DynConfig) -> Option<&[u8]> {
    (!dyncfg.hw_data_a.is_empty()).then_some(dyncfg.hw_data_a.as_slice())
}

fn validate_hwdata_a_params(
    cfg: &hw::HwConfig,
    dyncfg: &hw::DynConfig,
    max_cores_per_cluster: usize,
) -> Result<HwDataAParams> {
    let pwr = &dyncfg.pwr;
    let period_ms = pwr.power_sample_period;
    if period_ms == 0 || pwr.max_power_mw == 0 {
        return Err(EINVAL);
    }
    let ppm_filter_tc_periods = pwr.ppm_filter_time_constant_ms / period_ms;
    let avg_power_filter_tc_periods = pwr.avg_power_filter_tc_ms / period_ms;
    if ppm_filter_tc_periods == 0
        || avg_power_filter_tc_periods == 0
        || pwr.perf_filter_time_constant == 0
        || pwr.perf_filter_time_constant2 == 0
        || pwr.avg_power_target_filter_tc == 0
        || pwr.pwr_filter_time_constant == 0
        || pwr.se_filter_time_constant == 0
        || pwr.se_filter_time_constant_1 == 0
    {
        return Err(EINVAL);
    }
    let base_clock_khz = cfg.base_clock_hz / 1000;
    let ppm_filter_tc_ms_rounded = ppm_filter_tc_periods
        .checked_mul(period_ms)
        .ok_or(EINVAL)?;
    let ppm_filter_tc_periods_x4 = ppm_filter_tc_periods.checked_mul(4).ok_or(EINVAL)?;
    let ppm_filter_tc_clks = ppm_filter_tc_ms_rounded
        .checked_mul(base_clock_khz)
        .ok_or(EINVAL)?;
    let avg_power_filter_tc_ms_rounded = avg_power_filter_tc_periods
        .checked_mul(period_ms)
        .ok_or(EINVAL)?;
    let avg_power_filter_tc_periods_x4 = avg_power_filter_tc_periods
        .checked_mul(4)
        .ok_or(EINVAL)?;
    let avg_power_filter_tc_clks = avg_power_filter_tc_ms_rounded
        .checked_mul(base_clock_khz)
        .ok_or(EINVAL)?;
    let avg_power_target_filter_tc_x4 = pwr
        .avg_power_target_filter_tc
        .checked_mul(4)
        .ok_or(EINVAL)?;
    let avg_power_target_filter_tc_xperiod = period_ms
        .checked_mul(pwr.avg_power_target_filter_tc)
        .ok_or(EINVAL)?;
    let avg_power_target_filter_tc_clks = avg_power_target_filter_tc_xperiod
        .checked_mul(base_clock_khz)
        .ok_or(EINVAL)?;
    let fast_die0_release_temp_cc = pwr
        .fast_die0_release_temp
        .checked_mul(100)
        .ok_or(EINVAL)?;
    let fast_die0_prop_tgt_delta_cc = pwr
        .fast_die0_prop_tgt_delta
        .checked_mul(100)
        .ok_or(EINVAL)?;
    let se_filter_tc_ms = pwr
        .se_filter_time_constant
        .checked_mul(period_ms)
        .ok_or(EINVAL)?;
    let se_filter_tc_1_ms = pwr
        .se_filter_time_constant_1
        .checked_mul(period_ms)
        .ok_or(EINVAL)?;
    let clocks_per_period_coarse = u64::from(base_clock_khz) * u64::from(period_ms);
    let se_filter_tc_clks = u64::from(pwr.se_filter_time_constant)
        .checked_mul(clocks_per_period_coarse)
        .ok_or(EINVAL)?;
    let se_filter_tc_1_clks = u64::from(pwr.se_filter_time_constant_1)
        .checked_mul(clocks_per_period_coarse)
        .ok_or(EINVAL)?;
    if pwr.perf_states.is_empty() || pwr.perf_states.len() > MAX_PSTATES {
        return Err(EINVAL);
    }
    let base_ps = pwr.perf_base_pstate;
    let max_ps = pwr.perf_max_pstate;
    if (max_ps as usize) >= pwr.perf_states.len() || base_ps > max_ps {
        return Err(EINVAL);
    }
    let boost_ps_count = max_ps.checked_sub(base_ps).ok_or(EINVAL)?;
    let base_ps_scaled = base_ps.checked_mul(100).ok_or(EINVAL)?;
    let max_ps_scaled = max_ps.checked_mul(100).ok_or(EINVAL)?;
    let pwr_pstate_max_dc_offset = i32::try_from(pwr.pwr_min_duty_cycle)
        .ok()
        .and_then(|dc| dc.checked_sub(max_ps_scaled as i32))
        .ok_or(EINVAL)?;

    if pwr.core_leak_coef.len() > MAX_LEAK_COEFS || pwr.sram_leak_coef.len() > MAX_LEAK_COEFS {
        return Err(EINVAL);
    }
    if let Some(csafr) = pwr.csafr.as_ref() {
        if csafr.leak_coef_afr.len() > MAX_AUX_LEAK_COEFS
            || csafr.leak_coef_cs.len() > MAX_AUX_LEAK_COEFS
        {
            return Err(EINVAL);
        }
    }
    let num_clusters = dyncfg.id.num_clusters as usize;
    if num_clusters > MAX_UNK_CLUSTERS {
        return Err(EINVAL);
    }
    for i in 0..num_clusters {
        if cfg
            .unk_coef_a
            .get(i)
            .is_some_and(|coef_a| coef_a.len() > max_cores_per_cluster)
            || cfg
                .unk_coef_b
                .get(i)
                .is_some_and(|coef_b| coef_b.len() > max_cores_per_cluster)
        {
            return Err(EINVAL);
        }
    }
    if pwr.power_zones.len() > MAX_POWER_ZONES {
        return Err(EINVAL);
    }
    for pz in &pwr.power_zones {
        pz.target.checked_sub(pz.target_offset).ok_or(EINVAL)?;
        if pz.filter_tc == 0 {
            return Err(EINVAL);
        }
        pz.filter_tc.checked_mul(4).ok_or(EINVAL)?;
        period_ms.checked_mul(pz.filter_tc).ok_or(EINVAL)?;
    }

    Ok(HwDataAParams {
        period_ms,
        ppm_filter_tc_periods,
        ppm_filter_tc_periods_x4,
        ppm_filter_tc_clks,
        avg_power_filter_tc_periods,
        avg_power_filter_tc_periods_x4,
        avg_power_filter_tc_clks,
        avg_power_target_filter_tc_x4,
        avg_power_target_filter_tc_xperiod,
        avg_power_target_filter_tc_clks,
        fast_die0_release_temp_cc,
        fast_die0_prop_tgt_delta_cc,
        se_filter_tc_ms,
        se_filter_tc_1_ms,
        se_filter_tc_clks,
        se_filter_tc_1_clks,
        base_ps_scaled,
        max_ps_scaled,
        boost_ps_count,
        pwr_pstate_max_dc_offset,
    })
}

fn validate_hwdata_b_params(dyncfg: &hw::DynConfig) -> Result<HwDataBParams> {
    let pwr = &dyncfg.pwr;
    if pwr.perf_states.is_empty() || pwr.perf_states.len() > MAX_PSTATES {
        return Err(EINVAL);
    }
    if pwr.max_power_mw == 0 {
        return Err(EINVAL);
    }
    let base_ps = pwr.perf_base_pstate as usize;
    let max_ps = pwr.perf_max_pstate as usize;
    if max_ps >= pwr.perf_states.len() || base_ps > max_ps {
        return Err(EINVAL);
    }
    let base_freq = pwr.perf_states[base_ps].freq_hz;
    let max_freq = pwr.perf_states[max_ps].freq_hz;
    let boost_step = if pwr.perf_states.len() > base_ps + 1 {
        Some(
            max_freq
                .checked_sub(base_freq)
                .map(|delta| delta / 100)
                .filter(|&step| step != 0)
                .ok_or(EINVAL)?,
        )
    } else {
        None
    };

    for (i, ps) in pwr.perf_states.iter().enumerate() {
        if ps.volt_mv.is_empty() || ps.volt_mv.len() > MAX_VOLT_CLUSTERS {
            return Err(EINVAL);
        }
        compute_rel_max_power(ps.pwr_mw, pwr.max_power_mw)?;
        if i > base_ps {
            compute_rel_boost_freq(ps.freq_hz, base_freq, boost_step)?;
        }
    }

    let num_frags = dyncfg
        .id
        .num_frags
        .checked_mul(dyncfg.id.num_clusters)
        .ok_or(EINVAL)?;
    let num_cores = dyncfg
        .id
        .num_cores
        .checked_mul(dyncfg.id.num_clusters)
        .ok_or(EINVAL)?;

    Ok(HwDataBParams {
        base_ps,
        base_freq,
        max_pstate: (pwr.perf_states.len() - 1) as u32,
        boost_step,
        num_frags,
        num_cores,
    })
}

fn validate_csafr_pstates(csafr: &hw::CsAfrPwrConfig) -> Result<(u32, u32)> {
    if csafr.perf_states_cs.is_empty()
        || csafr.perf_states_cs.len() > MAX_CS_PSTATES
        || csafr.perf_states_afr.is_empty()
        || csafr.perf_states_afr.len() > MAX_AFR_PSTATES
    {
        return Err(EINVAL);
    }
    for ps in &csafr.perf_states_cs {
        if ps.volt_mv.is_empty() || ps.volt_mv.len() > MAX_AUX_VOLT_DIES {
            return Err(EINVAL);
        }
    }
    for ps in &csafr.perf_states_afr {
        if ps.volt_mv.is_empty() || ps.volt_mv.len() > MAX_AUX_VOLT_DIES {
            return Err(EINVAL);
        }
    }
    Ok((
        (csafr.perf_states_cs.len() - 1).try_into()?,
        (csafr.perf_states_afr.len() - 1).try_into()?,
    ))
}

fn validate_globals_params(
    cfg: &hw::HwConfig,
    dyncfg: &hw::DynConfig,
) -> Result<GlobalsParams> {
    let pwr = &dyncfg.pwr;
    let period_ms = pwr.power_sample_period;
    if period_ms == 0 {
        return Err(EINVAL);
    }
    let avg_power_filter_tc_periods = pwr.avg_power_filter_tc_ms / period_ms;
    if avg_power_filter_tc_periods == 0 || pwr.avg_power_target_filter_tc == 0 {
        return Err(EINVAL);
    }
    let max_ps_scaled = pwr.perf_max_pstate.checked_mul(100).ok_or(EINVAL)?;
    let fast_die0_release_temp_cc = pwr
        .fast_die0_release_temp
        .checked_mul(100)
        .ok_or(EINVAL)?;
    let fast_die0_prop_tgt_delta_cc = pwr
        .fast_die0_prop_tgt_delta
        .checked_mul(100)
        .ok_or(EINVAL)?;
    if pwr.power_zones.len() > MAX_POWER_ZONES {
        return Err(EINVAL);
    }
    for pz in &pwr.power_zones {
        pz.target.checked_sub(pz.target_offset).ok_or(EINVAL)?;
        if pz.filter_tc == 0 {
            return Err(EINVAL);
        }
    }
    if let Some(tab) = cfg.global_tab {
        if tab.len() > MAX_GLOBAL_TAB {
            return Err(EINVAL);
        }
    }

    Ok(GlobalsParams {
        period_ms,
        avg_power_filter_tc_periods,
        max_ps_scaled,
        fast_die0_release_temp_cc,
        fast_die0_prop_tgt_delta_cc,
    })
}

/// Builder helper for the global GPU InitData.
#[versions(AGX)]
pub(crate) struct InitDataBuilder<'a> {
    dev: &'a AsahiDrmDevice,
    alloc: &'a mut gpu::KernelAllocators,
    cfg: &'static hw::HwConfig,
    dyncfg: &'a hw::DynConfig,
}

#[versions(AGX)]
impl<'a> InitDataBuilder::ver<'a> {
    /// Create a new InitData builder
    pub(crate) fn new(
        dev: &'a AsahiDrmDevice,
        alloc: &'a mut gpu::KernelAllocators,
        cfg: &'static hw::HwConfig,
        dyncfg: &'a hw::DynConfig,
    ) -> InitDataBuilder::ver<'a> {
        InitDataBuilder::ver {
            dev,
            alloc,
            cfg,
            dyncfg,
        }
    }

    /// Create the HwDataShared1 structure, which is used in two places in InitData.
    fn hw_shared1(cfg: &'static hw::HwConfig) -> impl Init<raw::HwDataShared1, Error> {
        try_init!(raw::HwDataShared1 {
            unk_a4: cfg.shared1_a4,
            ..Zeroable::init_zeroed()
        })
        .chain(|ret| {
            if cfg.shared1_tab.len() > ret.table.len() {
                return Err(EINVAL);
            }
            for (i, val) in cfg.shared1_tab.iter().enumerate() {
                ret.table[i] = *val;
            }
            Ok(())
        })
    }

    /// Create the HwDataShared2 structure, which is used in two places in InitData.
    fn hw_shared2(
        cfg: &'static hw::HwConfig,
        dyncfg: &'a hw::DynConfig,
    ) -> impl Init<raw::HwDataShared2, Error> + 'a {
        try_init!(raw::HwDataShared2 {
            unk_28: Array::new([0xff; 16]),
            g14: Default::default(),
            unk_508: cfg.shared2_unk_508,
            ..Zeroable::init_zeroed()
        })
        .chain(|ret| {
            if cfg.shared2_tab.len() > ret.table.len() {
                return Err(EINVAL);
            }
            for (i, val) in cfg.shared2_tab.iter().enumerate() {
                ret.table[i] = *val;
            }

            let curve_cfg = match cfg.shared2_curves.as_ref() {
                None => return Ok(()),
                Some(a) => a,
            };

            let (t1, t3) = compute_shared2_curve_tables(curve_cfg, &dyncfg.pwr.perf_states)?;

            ret.g14.unk_14 = 0x6000000;
            fill_curve(
                &mut ret.g14.curve1,
                0,
                0x20000000,
                &[0xffff],
                &[0x0f07],
                &[],
            )?;
            fill_curve(&mut ret.g14.curve2, 7, 0x80000000, &t1, curve_cfg.t2, &t3)?;

            Ok(())
        })
    }

    /// Create the HwDataShared3 structure, which is used in two places in InitData.
    fn hw_shared3(cfg: &'static hw::HwConfig) -> impl Init<raw::HwDataShared3, Error> {
        try_init!(raw::HwDataShared3 {
            ..Zeroable::init_zeroed()
        })
        .chain(|ret| {
            if !cfg.shared3_tab.is_empty() {
                if cfg.shared3_tab.len() != ret.table.len() {
                    return Err(EINVAL);
                }
                ret.unk_0 = 1;
                ret.unk_4 = 500;
                ret.unk_8 = cfg.shared3_unk;
                ret.table.copy_from_slice(cfg.shared3_tab);
                ret.unk_4c = 1;
            }
            Ok(())
        })
    }

    /// Create an unknown T81xx-specific data structure.
    fn t81xx_data(cfg: &'static hw::HwConfig, _max_ps_scaled: u32) -> impl Init<raw::T81xxData> {
        pin_init::init_zeroed::<raw::T81xxData>().chain(move |_ret| {
            match cfg.chip_id {
                0x8103 | 0x8112 => {
                    #[ver(V < V13_3)]
                    {
                        _ret.unk_d8c = 0x80000000;
                        _ret.unk_d90 = 4;
                        _ret.unk_d9c = f32!(0.6);
                        _ret.unk_da4 = f32!(0.4);
                        _ret.unk_dac = f32!(0.38552);
                        _ret.unk_db8 = f32!(65536.0);
                        _ret.unk_dbc = f32!(13.56);
                        _ret.max_pstate_scaled = _max_ps_scaled;
                    }
                }
                _ => (),
            }
            Ok(())
        })
    }

    /// Build the initializer for `raw::HwDataA::ver`, shared between probe and cold restart.
    fn hwdata_a_init(
        dev: &'a AsahiDrmDevice,
        cfg: &'static hw::HwConfig,
        dyncfg: &'a hw::DynConfig,
    ) -> impl Init<raw::HwDataA::ver, Error> + 'a {
        pin_init::init_scope(move || {
            #[ver(G >= G14X)]
            let max_cores_per_cluster = 16;
            #[ver(G < G14X)]
            let max_cores_per_cluster = 8;

            let params = validate_hwdata_a_params(cfg, dyncfg, max_cores_per_cluster)?;
            let pwr = &dyncfg.pwr;
            let period_ms = params.period_ms;
            let period_s = F32::from(period_ms) / f32!(1000.0);
            let ppm_filter_tc_periods = params.ppm_filter_tc_periods;
            let ppm_filter_a = f32!(1.0) / ppm_filter_tc_periods.into();
            let perf_filter_a = f32!(1.0) / pwr.perf_filter_time_constant.into();
            let perf_filter_a2 = f32!(1.0) / pwr.perf_filter_time_constant2.into();
            let avg_power_target_filter_a = f32!(1.0) / pwr.avg_power_target_filter_tc.into();
            let avg_power_filter_tc_periods = params.avg_power_filter_tc_periods;
            let avg_power_filter_a = f32!(1.0) / avg_power_filter_tc_periods.into();
            let pwr_filter_a = f32!(1.0) / pwr.pwr_filter_time_constant.into();

            let base_ps_scaled = params.base_ps_scaled;
            let max_ps_scaled = params.max_ps_scaled;
            let boost_ps_count = params.boost_ps_count;

            let v_clocks_per_period = pwr.pwr_sample_period_aic_clks;

            Ok(try_init!(raw::HwDataA::ver {
                    clocks_per_period: v_clocks_per_period,
                    #[ver(V >= V13_0B4)]
                    clocks_per_period_2: v_clocks_per_period,
                    pwr_status: AtomicU32::new(4),
                    unk_10: f32!(1.0),
                    actual_pstate: 1,
                    tgt_pstate: 1,
                    base_pstate_scaled: base_ps_scaled,
                    unk_40: 1,
                    max_pstate_scaled: max_ps_scaled,
                    min_pstate_scaled: 100,
                    unk_64c: 625,
                    pwr_filter_a_neg: f32!(1.0) - pwr_filter_a,
                    pwr_filter_a: pwr_filter_a,
                    pwr_integral_gain: pwr.pwr_integral_gain,
                    pwr_integral_min_clamp: pwr.pwr_integral_min_clamp.into(),
                    max_power_1: pwr.max_power_mw.into(),
                    pwr_proportional_gain: pwr.pwr_proportional_gain,
                    pwr_pstate_related_k: -F32::from(max_ps_scaled) / pwr.max_power_mw.into(),
                    pwr_pstate_max_dc_offset: params.pwr_pstate_max_dc_offset,
                    max_pstate_scaled_2: max_ps_scaled,
                    max_power_2: pwr.max_power_mw,
                    max_pstate_scaled_3: max_ps_scaled,
                    ppm_filter_tc_periods_x4: params.ppm_filter_tc_periods_x4,
                    ppm_filter_a_neg: f32!(1.0) - ppm_filter_a,
                    ppm_filter_a: ppm_filter_a,
                    ppm_ki_dt: pwr.ppm_ki * period_s,
                    unk_6fc: f32!(65536.0),
                    ppm_kp: pwr.ppm_kp,
                    pwr_min_duty_cycle: pwr.pwr_min_duty_cycle,
                    max_pstate_scaled_4: max_ps_scaled,
                    unk_71c: f32!(0.0),
                    max_power_3: pwr.max_power_mw,
                    cur_power_mw_2: 0x0,
                    ppm_filter_tc_ms: pwr.ppm_filter_time_constant_ms,
                    #[ver(V >= V13_0B4)]
                    ppm_filter_tc_clks: params.ppm_filter_tc_clks,
                    perf_tgt_utilization: pwr.perf_tgt_utilization,
                    perf_boost_min_util: pwr.perf_boost_min_util,
                    perf_boost_ce_step: pwr.perf_boost_ce_step,
                    perf_reset_iters: pwr.perf_reset_iters,
                    unk_774: 6,
                    unk_778: 1,
                    perf_filter_drop_threshold: pwr.perf_filter_drop_threshold,
                    perf_filter_a_neg: f32!(1.0) - perf_filter_a,
                    perf_filter_a2_neg: f32!(1.0) - perf_filter_a2,
                    perf_filter_a: perf_filter_a,
                    perf_filter_a2: perf_filter_a2,
                    perf_ki: pwr.perf_integral_gain,
                    perf_ki2: pwr.perf_integral_gain2,
                    perf_integral_min_clamp: pwr.perf_integral_min_clamp.into(),
                    unk_79c: f32!(95.0),
                    perf_kp: pwr.perf_proportional_gain,
                    perf_kp2: pwr.perf_proportional_gain2,
                    boost_state_unk_k: F32::from(boost_ps_count) / f32!(0.95),
                    base_pstate_scaled_2: base_ps_scaled,
                    max_pstate_scaled_5: max_ps_scaled,
                    base_pstate_scaled_3: base_ps_scaled,
                    perf_tgt_utilization_2: pwr.perf_tgt_utilization,
                    base_pstate_scaled_4: base_ps_scaled,
                    unk_7fc: f32!(65536.0),
                    pwr_min_duty_cycle_2: pwr.pwr_min_duty_cycle.into(),
                    max_pstate_scaled_6: max_ps_scaled.into(),
                    max_freq_mhz: pwr.max_freq_mhz,
                    pwr_min_duty_cycle_3: pwr.pwr_min_duty_cycle,
                    min_pstate_scaled_4: f32!(100.0),
                    max_pstate_scaled_7: max_ps_scaled,
                    unk_alpha_neg: f32!(0.8),
                    unk_alpha: f32!(0.2),
                    fast_die0_sensor_mask: U64(cfg.fast_sensor_mask[0]),
                    #[ver(G >= G14X)]
                    fast_die1_sensor_mask: U64(cfg.fast_sensor_mask[1]),
                    fast_die0_release_temp_cc: params.fast_die0_release_temp_cc,
                    unk_87c: cfg.da.unk_87c,
                    unk_880: 0x4,
                    unk_894: f32!(1.0),

                    fast_die0_ki_dt: pwr.fast_die0_integral_gain * period_s,
                    unk_8a8: f32!(65536.0),
                    fast_die0_kp: pwr.fast_die0_proportional_gain,
                    pwr_min_duty_cycle_4: pwr.pwr_min_duty_cycle,
                    max_pstate_scaled_8: max_ps_scaled,
                    max_pstate_scaled_9: max_ps_scaled,
                    fast_die0_prop_tgt_delta: params.fast_die0_prop_tgt_delta_cc,
                    unk_8cc: cfg.da.unk_8cc,
                    max_pstate_scaled_10: max_ps_scaled,
                    max_pstate_scaled_11: max_ps_scaled,
                    unk_c2c: 1,
                    power_zone_count: pwr.power_zones.len() as u32,
                    max_power_4: pwr.max_power_mw,
                    max_power_5: pwr.max_power_mw,
                    max_power_6: pwr.max_power_mw,
                    avg_power_target_filter_a_neg: f32!(1.0) - avg_power_target_filter_a,
                    avg_power_target_filter_a: avg_power_target_filter_a,
                    avg_power_target_filter_tc_x4: params.avg_power_target_filter_tc_x4,
                    avg_power_target_filter_tc_xperiod: params.avg_power_target_filter_tc_xperiod,
                    #[ver(V >= V13_0B4)]
                    avg_power_target_filter_tc_clks: params.avg_power_target_filter_tc_clks,
                    avg_power_filter_tc_periods_x4: params.avg_power_filter_tc_periods_x4,
                    avg_power_filter_a_neg: f32!(1.0) - avg_power_filter_a,
                    avg_power_filter_a: avg_power_filter_a,
                    avg_power_ki_dt: pwr.avg_power_ki_only * period_s,
                    unk_d20: f32!(65536.0),
                    avg_power_kp: pwr.avg_power_kp,
                    avg_power_min_duty_cycle: pwr.avg_power_min_duty_cycle,
                    max_pstate_scaled_12: max_ps_scaled,
                    max_pstate_scaled_13: max_ps_scaled,
                    max_power_7: pwr.max_power_mw.into(),
                    max_power_8: pwr.max_power_mw,
                    avg_power_filter_tc_ms: pwr.avg_power_filter_tc_ms,
                    #[ver(V >= V13_0B4)]
                    avg_power_filter_tc_clks: params.avg_power_filter_tc_clks,
                    max_pstate_scaled_14: max_ps_scaled,
                    t81xx_data <- Self::t81xx_data(cfg, max_ps_scaled),
                    #[ver(V >= V13_0B4)]
                    unk_e10_0 <- {
                        let filter_a = f32!(1.0) / pwr.se_filter_time_constant.into();
                        let filter_1_a = f32!(1.0) / pwr.se_filter_time_constant_1.into();
                        try_init!(raw::HwDataA130Extra {
                            unk_38: 4,
                            unk_3c: 8000,
                            gpu_se_inactive_threshold: pwr.se_inactive_threshold,
                            gpu_se_engagement_criteria: pwr.se_engagement_criteria,
                            gpu_se_reset_criteria: pwr.se_reset_criteria,
                            unk_54: 50,
                            unk_58: 0x1,
                            gpu_se_filter_a_neg: f32!(1.0) - filter_a,
                            gpu_se_filter_1_a_neg: f32!(1.0) - filter_1_a,
                            gpu_se_filter_a: filter_a,
                            gpu_se_filter_1_a: filter_1_a,
                            gpu_se_ki_dt: pwr.se_ki * period_s,
                            gpu_se_ki_1_dt: pwr.se_ki_1 * period_s,
                            unk_7c: f32!(65536.0),
                            gpu_se_kp: pwr.se_kp,
                            gpu_se_kp_1: pwr.se_kp_1,

                            #[ver(V >= V13_3)]
                            unk_8c: 100,
                            #[ver(V < V13_3)]
                            unk_8c: 40,

                            max_pstate_scaled_1: max_ps_scaled,
                            unk_9c: f32!(8000.0),
                            unk_a0: 1400,
                            gpu_se_filter_time_constant_ms: params.se_filter_tc_ms,
                            gpu_se_filter_time_constant_1_ms: params.se_filter_tc_1_ms,
                            gpu_se_filter_time_constant_clks: U64(params.se_filter_tc_clks),
                            gpu_se_filter_time_constant_1_clks: U64(params.se_filter_tc_1_clks),
                            unk_c4: f32!(65536.0),
                            unk_114: f32!(65536.0),
                            unk_124: 40,
                            max_pstate_scaled_2: max_ps_scaled,
                            ..Zeroable::init_zeroed()
                        })
                    },
                    fast_die0_sensor_mask_2: U64(cfg.fast_sensor_mask[0]),
                    #[ver(G >= G14X)]
                    fast_die1_sensor_mask_2: U64(cfg.fast_sensor_mask[1]),
                    unk_e24: cfg.da.unk_e24,
                    unk_e28: 1,
                    fast_die0_sensor_mask_alt: U64(cfg.fast_sensor_mask_alt[0]),
                    #[ver(G >= G14X)]
                    fast_die1_sensor_mask_alt: U64(cfg.fast_sensor_mask_alt[1]),
                    #[ver(V < V13_0B4)]
                    fast_die0_sensor_present: U64(u64::from(cfg.fast_die0_sensor_present)),
                    unk_163c: 1,
                    unk_3644: 0,
                    hws1 <- Self::hw_shared1(cfg),
                    hws2 <- Self::hw_shared2(cfg, dyncfg),
                    hws3 <- Self::hw_shared3(cfg),
                    unk_3ce8: 1,
                    ..Zeroable::init_zeroed()
                })
                .chain(move |raw| {
                    for i in 0..dyncfg.pwr.perf_states.len() {
                        raw.sram_k[i] = cfg.sram_k;
                    }

                    for (i, coef) in pwr.core_leak_coef.iter().enumerate() {
                        raw.core_leak_coef[i] = *coef;
                    }

                    for (i, coef) in pwr.sram_leak_coef.iter().enumerate() {
                        raw.sram_leak_coef[i] = *coef;
                    }

                    #[ver(V >= V13_0B4)]
                    if let Some(csafr) = pwr.csafr.as_ref() {
                        for (i, coef) in csafr.leak_coef_afr.iter().enumerate() {
                            raw.aux_leak_coef.cs_1[i] = *coef;
                            raw.aux_leak_coef.cs_2[i] = *coef;
                        }

                        for (i, coef) in csafr.leak_coef_cs.iter().enumerate() {
                            raw.aux_leak_coef.afr_1[i] = *coef;
                            raw.aux_leak_coef.afr_2[i] = *coef;
                        }
                    }

                    for i in 0..dyncfg.id.num_clusters as usize {
                        if let Some(coef_a) = cfg.unk_coef_a.get(i) {
                            (*raw.unk_coef_a1[i])[..coef_a.len()].copy_from_slice(coef_a);
                            (*raw.unk_coef_a2[i])[..coef_a.len()].copy_from_slice(coef_a);
                        }
                        if let Some(coef_b) = cfg.unk_coef_b.get(i) {
                            (*raw.unk_coef_b1[i])[..coef_b.len()].copy_from_slice(coef_b);
                            (*raw.unk_coef_b2[i])[..coef_b.len()].copy_from_slice(coef_b);
                        }
                    }

                    for (i, pz) in pwr.power_zones.iter().enumerate() {
                        raw.power_zones[i].target = pz.target;
                        raw.power_zones[i].target_off =
                            pz.target.checked_sub(pz.target_offset).ok_or(EINVAL)?;
                        raw.power_zones[i].filter_tc_x4 =
                            pz.filter_tc.checked_mul(4).ok_or(EINVAL)?;
                        raw.power_zones[i].filter_tc_xperiod =
                            period_ms.checked_mul(pz.filter_tc).ok_or(EINVAL)?;
                        let filter_a = f32!(1.0) / pz.filter_tc.into();
                        raw.power_zones[i].filter_a = filter_a;
                        raw.power_zones[i].filter_a_neg = f32!(1.0) - filter_a;
                        #[ver(V >= V13_0B4)]
                        raw.power_zones[i].unk_10 = 1320000000;
                    }

                    #[ver(V >= V13_0B4 && G >= G14X)]
                    for (i, j) in raw.hws2.g14.curve2.t1.iter().enumerate() {
                        raw.unk_hws2[i] = if *j == 0xffff { 0 } else { j / 2 };
                    }

                    if let Some(expected_blob) = select_hwdata_a_blob(dyncfg) {
                        // SAFETY: This closure owns the fully sized, initially zeroed
                        // wire allocation; the byte view remains within that allocation.
                        unsafe {
                            let mut matches: bool = true;
                            let sla = core::slice::from_raw_parts(
                                core::ptr::from_ref(raw).cast::<u8>(),
                                core::mem::size_of::<raw::HwDataA::ver>(),
                            );
                            if sla.len() != expected_blob.len() {
                                matches = false;
                                dev_err!(
                                    dev.as_ref(),
                                    "!!! Hwdata A size mismatch: {} {}",
                                    sla.len(),
                                    expected_blob.len(),
                                );
                            }
                            for (i, (actual, expected)) in
                                sla.iter().zip(expected_blob).enumerate()
                            {
                                if actual != expected {
                                    matches = false;
                                    dev_err!(dev.as_ref(), "!!! Hwdata A first mismatch: {i}");
                                    break;
                                }
                            }
                            if matches {
                                dev_info!(dev.as_ref(), "!!! Hwdata A match");
                            }
                        }
                    }

                    Ok(())
                }))
        })
    }

    /// Create the HwDataA structure. This mostly contains power-related configuration.
    fn hwdata_a(&mut self) -> Result<GpuObject<HwDataA::ver>> {
        let dev = self.dev;
        let cfg = self.cfg;
        let dyncfg = self.dyncfg;
        self.alloc
            .private
            .new_init(pin_init::init_zeroed(), |_inner, _ptr| {
                Self::hwdata_a_init(dev, cfg, dyncfg)
            })
    }

    /// Create the HwDataB structure. This mostly contains GPU-related configuration.
    fn hwdata_b(&mut self) -> Result<GpuObject<HwDataB::ver>> {
        let params = validate_hwdata_b_params(self.dyncfg)?;
        self.alloc
            .private
            .new_init(pin_init::init_zeroed(), |_inner, _ptr| {
                let cfg = &self.cfg;
                let dyncfg = &self.dyncfg;
                try_init!(raw::HwDataB::ver {
                    // Userspace VA map related
                    #[ver(V < V13_0B4)]
                    unk_0: U64(0x13_00000000),
                    unk_8: U64(0x14_00000000),
                    #[ver(V < V13_0B4)]
                    unk_10: U64(0x1_00000000),
                    unk_18: U64(0xffc00000),
                    // USC start
                    unk_20: U64(0), // U64(0x11_00000000),
                    unk_28: U64(0), // U64(0x11_00000000),
                    // Unknown page
                    //unk_30: U64(0x6f_ffff8000),
                    unk_30: U64(mmu::UatGeometry {
                        ias: cfg.uat_ias,
                        oas: cfg.uat_oas,
                    }
                    .unk_page()),
                    timestamp_area_base: U64(gpu::IOVA_KERN_TIMESTAMP_RANGE.start),
                    // TODO: yuv matrices
                    chip_id: cfg.chip_id,
                    unk_454: cfg.db.unk_454,
                    unk_458: 0x1,
                    unk_460: 0x1,
                    unk_464: 0x1,
                    unk_468: 0x1,
                    unk_47c: 0x1,
                    unk_484: 0x1,
                    unk_48c: 0x1,
                    base_clock_khz: cfg.base_clock_hz / 1000,
                    power_sample_period: dyncfg.pwr.power_sample_period,
                    unk_49c: 0x1,
                    unk_4a0: 0x1,
                    unk_4a4: 0x1,
                    unk_4c0: 0x1f,
                    unk_4e0: U64(cfg.db.unk_4e0),
                    unk_4f0: 0x1,
                    unk_4f4: 0x1,
                    unk_504: 0x31,
                    unk_524: 0x1, // use_secure_cache_flush
                    unk_534: cfg.db.unk_534,
                    num_frags: params.num_frags,
                    unk_554: 0x1,
                    uat_ttb_base: U64(dyncfg.uat_ttb_base),
                    gpu_core_id: cfg.gpu_core as u32,
                    gpu_rev_id: dyncfg.id.gpu_rev_id as u32,
                    num_cores: params.num_cores,
                    max_pstate: params.max_pstate,
                    #[ver(V < V13_0B4)]
                    num_pstates: dyncfg.pwr.perf_states.len() as u32,
                    #[ver(V < V13_0B4)]
                    min_sram_volt: dyncfg.pwr.min_sram_microvolt / 1000,
                    #[ver(V < V13_0B4)]
                    unk_ab8: cfg.db.unk_ab8,
                    #[ver(V < V13_0B4)]
                    unk_abc: cfg.db.unk_abc,
                    #[ver(V < V13_0B4)]
                    unk_ac0: 0x1020,

                    #[ver(V >= V13_0B4)]
                    unk_ae4: Array::new([0x0, 0x3, 0x7, 0x7]),
                    #[ver(V < V13_0B4)]
                    unk_ae4: Array::new([0x0, 0xf, 0x3f, 0x3f]),
                    unk_b10: 0x1,
                    timer_offset: U64(0),
                    unk_b24: 0x1,
                    unk_b28: 0x1,
                    unk_b2c: 0x1,
                    unk_b30: cfg.db.unk_b30,
                    #[ver(V >= V13_0B4)]
                    unk_b38_0: 1,
                    #[ver(V >= V13_0B4)]
                    unk_b38_4: 1,
                    unk_b38: Array::new([0xffffffff; 12]),
                    #[ver(V >= V13_0B4 && V < V13_3)]
                    unk_c3c: 0x19,
                    #[ver(V >= V13_3)]
                    unk_c3c: 0x1a,
                    ..Zeroable::init_zeroed()
                })
                .chain(|raw| {
                    #[ver(V >= V13_3)]
                    for i in 0..16 {
                        raw.unk_arr_0[i] = i as u32;
                    }

                    for (i, ps) in self.dyncfg.pwr.perf_states.iter().enumerate() {
                        raw.frequencies[i] = ps.freq_hz / 1000000;
                        for (j, mv) in ps.volt_mv.iter().enumerate() {
                            let sram_mv = (*mv).max(self.dyncfg.pwr.min_sram_microvolt / 1000);
                            raw.voltages[i][j] = *mv;
                            raw.voltages_sram[i][j] = sram_mv;
                        }
                        for j in ps.volt_mv.len()..raw.voltages[i].len() {
                            raw.voltages[i][j] = raw.voltages[i][0];
                            raw.voltages_sram[i][j] = raw.voltages_sram[i][0];
                        }
                        raw.sram_k[i] = self.cfg.sram_k;
                        raw.rel_max_powers[i] =
                            compute_rel_max_power(ps.pwr_mw, self.dyncfg.pwr.max_power_mw)?;
                        raw.rel_boost_freqs[i] = if i > params.base_ps {
                            compute_rel_boost_freq(ps.freq_hz, params.base_freq, params.boost_step)?
                        } else {
                            0
                        };
                    }

                    #[ver(V >= V13_0B4)]
                    if let Some(csafr) = self.dyncfg.pwr.csafr.as_ref() {
                        let aux = &mut raw.aux_ps;
                        let (cs_max_pstate, afr_max_pstate) = validate_csafr_pstates(csafr)?;
                        aux.cs_max_pstate = cs_max_pstate;
                        aux.afr_max_pstate = afr_max_pstate;

                        for (i, ps) in csafr.perf_states_cs.iter().enumerate() {
                            aux.cs_frequencies[i] = ps.freq_hz / 1000000;
                            for (j, mv) in ps.volt_mv.iter().enumerate() {
                                let sram_mv = (*mv).max(csafr.min_sram_microvolt / 1000);
                                aux.cs_voltages[i][j] = *mv;
                                aux.cs_voltages_sram[i][j] = sram_mv;
                            }
                        }

                        for (i, ps) in csafr.perf_states_afr.iter().enumerate() {
                            aux.afr_frequencies[i] = ps.freq_hz / 1000000;
                            for (j, mv) in ps.volt_mv.iter().enumerate() {
                                let sram_mv = (*mv).max(csafr.min_sram_microvolt / 1000);
                                aux.afr_voltages[i][j] = *mv;
                                aux.afr_voltages_sram[i][j] = sram_mv;
                            }
                        }
                    }

                    // Special case override for T602x
                    #[ver(G == G14X)]
                    if dyncfg.id.gpu_rev_id == hw::GpuRevisionID::B1 {
                        raw.gpu_rev_id = hw::GpuRevisionID::B0 as u32;
                    }

                    if !dyncfg.hw_data_b.is_empty() {
                        // SAFETY: This closure owns the fully sized, initially zeroed
                        // wire allocation; the byte view remains within that allocation.
                        unsafe {
                            let mut matches: bool = true;
                            let sla = core::slice::from_raw_parts(
                                core::ptr::from_ref(raw).cast::<u8>(),
                                core::mem::size_of::<raw::HwDataB::ver>(),
                            );
                            if sla.len() != dyncfg.hw_data_b.len() {
                                matches = false;
                                dev_err!(
                                    self.dev.as_ref(),
                                    "!!! Hwdata B size mismatch: {} {}",
                                    sla.len(),
                                    dyncfg.hw_data_b.len(),
                                );
                            }
                            for (i, (actual, expected)) in
                                sla.iter().zip(&dyncfg.hw_data_b).enumerate()
                            {
                                if actual != expected {
                                    matches = false;
                                    dev_err!(self.dev.as_ref(), "!!! Hwdata B first mismatch: {i}");
                                    break;
                                }
                            }
                            if matches {
                                dev_info!(self.dev.as_ref(), "!!! Hwdata B match");
                            }
                        }
                    }

                    Ok(())
                })
            })
    }

    /// Build the initializer for `raw::Globals::ver`, shared between probe and cold restart.
    fn globals_init(
        dev: &'a AsahiDrmDevice,
        cfg: &'static hw::HwConfig,
        dyncfg: &'a hw::DynConfig,
    ) -> impl Init<raw::Globals::ver, Error> + 'a {
        pin_init::init_scope(move || {
            let params = validate_globals_params(cfg, dyncfg)?;
            let pwr = &dyncfg.pwr;
            let period_ms = params.period_ms;
            let period_s = F32::from(period_ms) / f32!(1000.0);
            let avg_power_filter_tc_periods = params.avg_power_filter_tc_periods;
            let max_ps_scaled = params.max_ps_scaled;

            Ok(try_init!(raw::Globals::ver {
                    //ktrace_enable: 0xffffffff,
                    ktrace_enable: 0,
                    #[ver(V >= V13_2)]
                    unk_24_0: 3000,
                    unk_24: 0,
                    #[ver(V >= V13_0B4)]
                    debug: 0,
                    unk_28: 1,
                    #[ver(G >= G14X)]
                    unk_2c_0: 1,
                    #[ver(V >= V13_0B4 && G < G14X)]
                    unk_2c_0: 0,
                    unk_2c: 1,
                    unk_30: 0,
                    unk_34: 120,
                    // sub <- try_init!(raw::GlobalsSub::ver {
                        unk_54: cfg.global_unk_54,
                        unk_56: 40,
                        unk_58: 0xffff,
                        unk_5e: U32(1),
                        unk_66: U32(1),
                    //     ..Zeroable::init_zeroed()
                    // }),
                    unk_8900: 1,
                    pending_submissions: AtomicU32::new(0),
                    max_power: pwr.max_power_mw,
                    max_pstate_scaled: AtomicU32::new(max_ps_scaled),
                    max_pstate_scaled_2: AtomicU32::new(max_ps_scaled),
                    max_pstate_scaled_3: AtomicU32::new(max_ps_scaled),
                    power_zone_count: pwr.power_zones.len() as u32,
                    avg_power_filter_tc_periods: avg_power_filter_tc_periods,
                    avg_power_ki_dt: pwr.avg_power_ki_only * period_s,
                    avg_power_kp: pwr.avg_power_kp,
                    avg_power_min_duty_cycle: pwr.avg_power_min_duty_cycle,
                    avg_power_target_filter_tc: pwr.avg_power_target_filter_tc,
                    unk_89bc: cfg.da.unk_8cc,
                    fast_die0_release_temp: params.fast_die0_release_temp_cc,
                    unk_89c4: cfg.da.unk_87c,
                    fast_die0_prop_tgt_delta: params.fast_die0_prop_tgt_delta_cc,
                    fast_die0_kp: pwr.fast_die0_proportional_gain,
                    fast_die0_ki_dt: pwr.fast_die0_integral_gain * period_s,
                    unk_89e0: 1,
                    max_power_2: pwr.max_power_mw,
                    ppm_kp: pwr.ppm_kp,
                    ppm_ki_dt: pwr.ppm_ki * period_s,
                    #[ver(V >= V13_0B4)]
                    unk_89f4_8: 1,
                    unk_89f4: 0,
                    hws1 <- Self::hw_shared1(cfg),
                    hws2 <- Self::hw_shared2(cfg, dyncfg),
                    hws3 <- Self::hw_shared3(cfg),
                    #[ver(V >= V13_0B4)]
                    idle_off_standby_timer: pwr.idle_off_standby_timer,
                    #[ver(V >= V13_0B4)]
                    unk_hws2_4: cfg.unk_hws2_4.map(Array::new).unwrap_or_default(),
                    #[ver(V >= V13_0B4)]
                    unk_hws2_24: cfg.unk_hws2_24,
                    unk_900c: 1,
                    #[ver(V >= V13_0B4)]
                    unk_9010_0: 1,
                    #[ver(V >= V13_0B4)]
                    unk_903c: 1,
                    #[ver(V < V13_0B4)]
                    unk_903c: 0,
                    fault_control: module_parameters::fault_control.value(),
                    do_init: 1,
                    progress_check_interval_3d: 40,
                    progress_check_interval_ta: TA_PROGRESS_POLLS,
                    progress_check_interval_cl: 250,
                    #[ver(V >= V13_0B4)]
                    unk_1102c_0: 1,
                    #[ver(V >= V13_0B4)]
                    unk_1102c_4: 1,
                    #[ver(V >= V13_0B4)]
                    unk_1102c_8: 100,
                    #[ver(V >= V13_0B4)]
                    unk_1102c_c: 1,
                    idle_off_delay_ms: AtomicU32::new(pwr.idle_off_delay_ms),
                    fender_idle_off_delay_ms: pwr.fender_idle_off_delay_ms,
                    fw_early_wake_timeout_ms: pwr.fw_early_wake_timeout_ms,
                    cl_context_switch_timeout_ms: 40,
                    #[ver(V >= V13_0B4)]
                    cl_kill_timeout_ms: 50,
                    #[ver(V >= V13_0B4)]
                    unk_11edc: 0,
                    #[ver(V >= V13_0B4)]
                    unk_11efc: 0,
                    ..Zeroable::init_zeroed()
                })
                .chain(move |raw| {
                    for (i, pz) in dyncfg.pwr.power_zones.iter().enumerate() {
                        raw.power_zones[i].target = pz.target;
                        raw.power_zones[i].target_off =
                            pz.target.checked_sub(pz.target_offset).ok_or(EINVAL)?;
                        raw.power_zones[i].filter_tc = pz.filter_tc;
                    }

                    if let Some(tab) = cfg.global_tab.as_ref() {
                        for (i, x) in tab.iter().enumerate() {
                            raw.unk_118ec[i] = *x;
                        }
                        raw.unk_118e8 = 1;
                    }

                    if !dyncfg.hw_globals.is_empty() {
                        // SAFETY: This closure owns the fully sized, initially zeroed
                        // wire allocation; the byte view remains within that allocation.
                        unsafe {
                            let mut matches: bool = true;
                            let sla = core::slice::from_raw_parts(
                                core::ptr::from_ref(raw).cast::<u8>(),
                                core::mem::size_of::<raw::Globals::ver>(),
                            );
                            if sla.len() != dyncfg.hw_globals.len() {
                                matches = false;
                                dev_err!(
                                    dev.as_ref(),
                                    "!!! Globals size mismatch: {} {}",
                                    sla.len(),
                                    dyncfg.hw_globals.len(),
                                );
                            }
                            for (i, (actual, expected)) in
                                sla.iter().zip(&dyncfg.hw_globals).enumerate()
                            {
                                if actual != expected {
                                    matches = false;
                                    dev_err!(dev.as_ref(), "!!! Globals first mismatch: {i}");
                                    break;
                                }
                            }
                            if matches {
                                dev_info!(dev.as_ref(), "!!! Globals match");
                            }
                        }
                    }

                    // Raise firmware DM2 (compute) context-switch and kill watchdogs above
                    // the macOS defaults (40 / 50) after the hw_globals baseline check,
                    // matching g16 (commit c29c4656c213), so legitimate long compute
                    // dispatches complete under preemption without premature DMKill.
                    raw.cl_context_switch_timeout_ms = 750;
                    #[ver(V >= V13_0B4)]
                    {
                        raw.cl_kill_timeout_ms = 800;
                    }

                    Ok(())
                }))
        })
    }

    /// Create the Globals structure, which contains global firmware config including more power
    /// configuration data and globals used to exchange state between the firmware and driver.
    fn globals(&mut self) -> Result<GpuObject<Globals::ver>> {
        let dev = self.dev;
        let cfg = self.cfg;
        let dyncfg = self.dyncfg;
        self.alloc
            .private
            .new_init(pin_init::init_zeroed(), |_inner, _ptr| {
                Self::globals_init(dev, cfg, dyncfg)
            })
    }

    /// Create the RuntimePointers structure, which contains pointers to most of the other
    /// structures including the ring buffer channels, statistics structures, and HwDataA/HwDataB.
    fn runtime_pointers(&mut self) -> Result<GpuObject<RuntimePointers::ver>> {
        let hwa = self.hwdata_a()?;
        let hwb = self.hwdata_b()?;

        let mut buffer_mgr_ctl = gem::new_kernel_object(self.dev, 0x4000)?;
        // TODO: aren't new GEM shmem object zero initialized?
        let size = buffer_mgr_ctl.size();
        let vmap = buffer_mgr_ctl.vmap()?;
        for off in 0..size {
            vmap.try_write8(0x0, off)?;
        }

        GpuObject::new_init_prealloc(
            self.alloc.private.alloc_object()?,
            |_ptr| {
                let alloc = &mut *self.alloc;
                try_init!(RuntimePointers::ver {
                    stats <- {
                        let alloc = &mut *alloc;
                        try_init!(Stats::ver {
                            vtx: alloc.private.new_default::<GpuGlobalStatsVtx>()?,
                            frag: alloc.private.new_init(
                                pin_init::init_zeroed::<GpuGlobalStatsFrag::ver>(),
                                |_inner, _ptr| {
                                    try_init!(raw::GpuGlobalStatsFrag::ver {
                                        total_cmds: 0,
                                        unk_4: 0,
                                        stats: Default::default(),
                                    })
                                }
                            )?,
                            comp: alloc.private.new_default::<GpuStatsComp>()?,
                        })
                    },

                    hwdata_a: hwa,
                    unkptr_190: alloc.private.array_empty_tagged(0x80, b"I190")?,
                    unkptr_198: alloc.private.array_empty_tagged(0xc0, b"I198")?,
                    hwdata_b: hwb,

                    unkptr_1b8: alloc.private.array_empty_tagged(0x1000, b"I1B8")?,
                    unkptr_1c0: alloc.private.array_empty_tagged(0x300, b"I1C0")?,
                    unkptr_1c8: alloc.private.array_empty_tagged(0x1000, b"I1C8")?,

                    buffer_mgr_ctl,
                    buffer_mgr_ctl_low_mapping: None,
                    buffer_mgr_ctl_high_mapping: None,
                })
            },
            |inner, _ptr| {
                try_init!(raw::RuntimePointers::ver {
                    pipes: Default::default(),
                    device_control: Default::default(),
                    event: Default::default(),
                    fw_log: Default::default(),
                    ktrace: Default::default(),
                    stats: Default::default(),

                    stats_vtx: inner.stats.vtx.gpu_pointer(),
                    stats_frag: inner.stats.frag.gpu_pointer(),
                    stats_comp: inner.stats.comp.gpu_pointer(),

                    hwdata_a: inner.hwdata_a.gpu_pointer(),
                    unkptr_190: inner.unkptr_190.gpu_pointer(),
                    unkptr_198: inner.unkptr_198.gpu_pointer(),
                    hwdata_b: inner.hwdata_b.gpu_pointer(),
                    hwdata_b_2: inner.hwdata_b.gpu_pointer(),

                    fwlog_buf: None,

                    unkptr_1b8: inner.unkptr_1b8.gpu_pointer(),

                    #[ver(G < G14X)]
                    unkptr_1c0: inner.unkptr_1c0.gpu_pointer(),
                    #[ver(G < G14X)]
                    unkptr_1c8: inner.unkptr_1c8.gpu_pointer(),

                    buffer_mgr_ctl_gpu_addr: U64(gpu::IOVA_KERN_GPU_BUFMGR_LOW),
                    buffer_mgr_ctl_fw_addr: U64(gpu::IOVA_KERN_GPU_BUFMGR_HIGH),

                    __pad0: Default::default(),
                    unk_160: U64(0),
                    unk_168: U64(0),
                    unk_1d0: 0,
                    unk_1d4: 0,
                    unk_1d8: Default::default(),

                    __pad1: Default::default(),
                    gpu_scratch: raw::RuntimeScratch::ver {
                        unk_6b38: 0xff,
                        ..Default::default()
                    },
                })
            },
        )
    }

    /// Create the FwStatus structure, which is used to coordinate the firmware halt state between
    /// the firmware and the driver.
    fn fw_status(&mut self) -> Result<GpuObject<FwStatus>> {
        self.alloc
            .shared
            .new_object(Default::default(), |_inner| Default::default())
    }

    /// Create one UatLevelInfo structure, which describes one level of translation for the UAT MMU.
    fn uat_level_info(
        cfg: &'static hw::HwConfig,
        index_shift: usize,
        num_entries: usize,
    ) -> raw::UatLevelInfo {
        raw::UatLevelInfo {
            index_shift: index_shift as u8,
            unk_1: 14,
            unk_2: 14,
            unk_3: 8,
            unk_4: 0x4000,
            num_entries: num_entries as u16,
            unk_8: U64(1),
            unk_10: U64(((1u64 << cfg.uat_oas) - 1) & !(mmu::UAT_PGMSK as u64)),
            index_mask: U64(((num_entries - 1) << index_shift) as u64),
        }
    }

    /// Build the top-level InitData object.
    #[inline(never)]
    pub(crate) fn build(&mut self) -> Result<KBox<GpuObject<InitData::ver>>> {
        let runtime_pointers = self.runtime_pointers()?;
        let globals = self.globals()?;
        let fw_status = self.fw_status()?;
        let shared_ro = &mut self.alloc.shared_ro;

        let obj = self.alloc.private.new_init(
            try_init!(InitData::ver {
                unk_buf: shared_ro.array_empty_tagged(0x4000, b"IDTA")?,
                runtime_pointers,
                globals,
                fw_status,
            }),
            |inner, _ptr| {
                let cfg = &self.cfg;
                try_init!(raw::InitData::ver {
                    #[ver(V == V13_5 && G != G14X)]
                    ver_info: Array::new([0x6ba0, 0x1f28, 0x601, 0xb0]),
                    #[ver(V == V13_5 && G == G14X)]
                    ver_info: Array::new([0xb390, 0x70f8, 0x601, 0xb0]),
                    unk_buf: inner.unk_buf.gpu_pointer(),
                    unk_8: 0,
                    unk_c: 0,
                    runtime_pointers: inner.runtime_pointers.gpu_pointer(),
                    globals: inner.globals.gpu_pointer(),
                    fw_status: inner.fw_status.gpu_pointer(),
                    uat_page_size: 0x4000,
                    uat_page_bits: 14,
                    uat_num_levels: 3,
                    uat_level_info: Array::new([
                        Self::uat_level_info(cfg, 36, 8),
                        Self::uat_level_info(cfg, 25, 2048),
                        Self::uat_level_info(cfg, 14, 2048),
                    ]),
                    __pad0: Default::default(),
                    host_mapped_fw_allocations: 1,
                    unk_ac: 0,
                    unk_b0: 0,
                    unk_b4: 0,
                    unk_b8: 0,
                })
            },
        )?;
        Ok(KBox::new(obj, GFP_KERNEL)?)
    }

    /// Resets all firmware-mutated `InitData` structures in place to their cold-boot state,
    /// keeping every existing GPU VA, channel ring pointer, and MMIO mapping intact.
    ///
    /// # Safety
    ///
    /// The GPU firmware must not be running, and no other CPU thread may access `initdata`
    /// concurrently (called during cold hibernation restore while submissions are sealed).
    pub(crate) unsafe fn reset_for_cold_restart(
        dev: &'a AsahiDrmDevice,
        cfg: &'static hw::HwConfig,
        dyncfg: &'a hw::DynConfig,
        initdata: &GpuObject<InitData::ver>,
    ) -> Result {
        // SAFETY: Caller guarantees exclusive access while firmware is stopped.
        unsafe {
            initdata.unk_buf.zero_all();
            initdata.fw_status.with_raw_mut(|raw, _| {
                raw.flags = Default::default();
            });
            initdata
                .globals
                .reinit_raw(|_, _| Self::globals_init(dev, cfg, dyncfg))?;
            initdata
                .runtime_pointers
                .hwdata_a
                .reinit_raw(|_, _| Self::hwdata_a_init(dev, cfg, dyncfg))?;
            initdata
                .runtime_pointers
                .stats
                .vtx
                .with_raw_mut(|raw, _| core::ptr::write_bytes(raw, 0, 1));
            initdata.runtime_pointers.stats.frag.with_raw_mut(|raw, _| {
                core::ptr::write_bytes(raw, 0, 1);
                raw.stats.cur_stamp_id = -1;
                raw.stats.unk_id = -1;
            });
            initdata
                .runtime_pointers
                .stats
                .comp
                .with_raw_mut(|raw, _| core::ptr::write_bytes(raw, 0, 1));
            initdata.runtime_pointers.unkptr_190.zero_all();
            initdata.runtime_pointers.unkptr_198.zero_all();
            initdata.runtime_pointers.unkptr_1b8.zero_all();
            initdata.runtime_pointers.unkptr_1c0.zero_all();
            initdata.runtime_pointers.unkptr_1c8.zero_all();
            initdata.runtime_pointers.with_raw_mut(|raw, _| {
                raw.unk_160 = U64(0);
                raw.unk_168 = U64(0);
                raw.unk_1d0 = 0;
                raw.unk_1d4 = 0;
                raw.unk_1d8 = Default::default();
                core::ptr::write_bytes(&mut raw.gpu_scratch, 0, 1);
                raw.gpu_scratch.unk_6b38 = 0xff;
            });
        }
        let size = initdata.runtime_pointers.buffer_mgr_ctl.size();
        let vmap = initdata
            .runtime_pointers
            .buffer_mgr_ctl
            .vmap_ref()
            .ok_or(EINVAL)?;
        // SAFETY: Caller guarantees exclusive access while firmware is stopped;
        // `vmap.addr` is valid for `size` bytes per `VMap` invariants.
        unsafe {
            core::ptr::write_bytes(vmap.addr.cast::<u8>(), 0, size);
        }
        Ok(())
    }
}

#[kernel::macros::kunit_tests(asahi_initdata)]
mod tests {
    use super::*;

    fn make_pstate(freq_hz: u32, volts: &[u32], pwr_mw: u32) -> hw::PState {
        let mut volt_mv = KVec::new();
        for &v in volts {
            volt_mv.push(v, GFP_KERNEL).unwrap();
        }
        hw::PState {
            volt_mv,
            freq_hz,
            pwr_mw,
        }
    }

    fn make_valid_dyncfg() -> hw::DynConfig {
        let mut perf_states = KVec::new();
        perf_states
            .push(make_pstate(396_000_000, &[600], 1_000), GFP_KERNEL)
            .unwrap();
        perf_states
            .push(make_pstate(744_000_000, &[700], 4_000), GFP_KERNEL)
            .unwrap();
        perf_states
            .push(make_pstate(1_278_000_000, &[900], 10_000), GFP_KERNEL)
            .unwrap();

        let mut power_zones = KVec::new();
        power_zones
            .push(
                hw::PowerZone {
                    target: 30_000,
                    target_offset: 100,
                    filter_tc: 6875,
                },
                GFP_KERNEL,
            )
            .unwrap();

        let mut core_leak_coef = KVec::new();
        core_leak_coef.push(f32!(1.0), GFP_KERNEL).unwrap();
        let mut sram_leak_coef = KVec::new();
        sram_leak_coef.push(f32!(1.0), GFP_KERNEL).unwrap();

        hw::DynConfig {
            uat_ttb_base: 0,
            id: hw::GpuIdConfig {
                gpu_gen: hw::GpuGen::G13,
                gpu_variant: hw::GpuVariant::G,
                gpu_rev: hw::GpuRevision::B1,
                gpu_rev_id: hw::GpuRevisionID::B1,
                num_clusters: 1,
                num_cores: 8,
                num_frags: 8,
                num_gps: 4,
                total_active_cores: 8,
                core_masks: KVec::new(),
                core_masks_packed: KVec::new(),
            },
            pwr: hw::PwrConfig {
                perf_states,
                power_zones,
                core_leak_coef,
                sram_leak_coef,
                csafr: None,
                max_power_mw: 10_000,
                max_freq_mhz: 1278,
                perf_base_pstate: 1,
                perf_max_pstate: 2,
                min_sram_microvolt: 750_000,
                avg_power_filter_tc_ms: 100,
                avg_power_ki_only: f32!(1.0),
                avg_power_kp: f32!(1.0),
                avg_power_min_duty_cycle: 40,
                avg_power_target_filter_tc: 10,
                fast_die0_integral_gain: f32!(1.0),
                fast_die0_proportional_gain: f32!(1.0),
                fast_die0_prop_tgt_delta: 0,
                fast_die0_release_temp: 80,
                fender_idle_off_delay_ms: 40,
                fw_early_wake_timeout_ms: 5,
                idle_off_delay_ms: 2,
                idle_off_standby_timer: 100,
                perf_boost_ce_step: 25,
                perf_boost_min_util: 100,
                perf_filter_drop_threshold: 10,
                perf_filter_time_constant: 10,
                perf_filter_time_constant2: 10,
                perf_integral_gain: f32!(1.0),
                perf_integral_gain2: f32!(1.0),
                perf_integral_min_clamp: 0,
                perf_proportional_gain: f32!(1.0),
                perf_proportional_gain2: f32!(1.0),
                perf_reset_iters: 6,
                perf_tgt_utilization: 80,
                power_sample_period: 10,
                ppm_filter_time_constant_ms: 50,
                ppm_ki: f32!(1.0),
                ppm_kp: f32!(1.0),
                pwr_controller_from_dt: true,
                pwr_filter_time_constant: 313,
                pwr_integral_gain: f32!(1.0),
                pwr_integral_min_clamp: 0,
                pwr_min_duty_cycle: 40,
                pwr_proportional_gain: f32!(1.0),
                pwr_sample_period_aic_clks: 240_000,
                se_engagement_criteria: -1,
                se_filter_time_constant: 9,
                se_filter_time_constant_1: 3,
                se_inactive_threshold: 2500,
                se_ki: f32!(-50.0),
                se_ki_1: f32!(-100.0),
                se_kp: f32!(-5.0),
                se_kp_1: f32!(-10.0),
                se_reset_criteria: 50,
            },
            firmware_version: KVec::new(),
            hw_data_a: KVVec::new(),
            hw_data_b: KVVec::new(),
            hw_globals: KVVec::new(),
        }
    }

    #[test]
    fn hwdata_a_blob_selects_hw_data_a_not_hw_data_b() {
        let mut dyncfg = make_valid_dyncfg();
        assert!(select_hwdata_a_blob(&dyncfg).is_none());

        dyncfg.hw_data_b.push(0xaa, GFP_KERNEL).unwrap();
        assert!(select_hwdata_a_blob(&dyncfg).is_none());

        dyncfg.hw_data_b.clear();
        dyncfg.hw_data_a.push(0x55, GFP_KERNEL).unwrap();
        assert_eq!(select_hwdata_a_blob(&dyncfg), Some(&[0x55u8][..]));
    }

    #[test]
    fn hwdata_a_rejects_zero_divisors_underflow_and_oob() {
        let cfg = &hw::t8103::HWCONFIG;
        let base = make_valid_dyncfg();
        let params = validate_hwdata_a_params(cfg, &base, 8).unwrap();
        assert_eq!(params.period_ms, 10);
        assert_eq!(params.ppm_filter_tc_periods, 5);
        assert_eq!(params.avg_power_filter_tc_periods, 10);
        assert_eq!(params.boost_ps_count, 1);

        let mut bad = make_valid_dyncfg();
        bad.pwr.power_sample_period = 0;
        assert!(validate_hwdata_a_params(cfg, &bad, 8).is_err());

        let mut bad = make_valid_dyncfg();
        bad.pwr.max_power_mw = 0;
        assert!(validate_hwdata_a_params(cfg, &bad, 8).is_err());

        let mut bad = make_valid_dyncfg();
        bad.pwr.perf_base_pstate = 3;
        assert!(validate_hwdata_a_params(cfg, &bad, 8).is_err());

        let mut bad = make_valid_dyncfg();
        bad.pwr.perf_max_pstate = 3;
        assert!(validate_hwdata_a_params(cfg, &bad, 8).is_err());

        let mut bad = make_valid_dyncfg();
        bad.pwr.perf_states.clear();
        assert!(validate_hwdata_a_params(cfg, &bad, 8).is_err());

        let mut bad = make_valid_dyncfg();
        for _ in 0..MAX_PSTATES {
            bad.pwr
                .perf_states
                .push(make_pstate(500_000_000, &[700], 2_000), GFP_KERNEL)
                .unwrap();
        }
        assert!(validate_hwdata_a_params(cfg, &bad, 8).is_err());

        let mut bad = make_valid_dyncfg();
        bad.pwr.power_zones[0].target_offset = bad.pwr.power_zones[0].target + 1;
        assert!(validate_hwdata_a_params(cfg, &bad, 8).is_err());

        let mut bad = make_valid_dyncfg();
        for _ in 0..MAX_POWER_ZONES {
            bad.pwr
                .power_zones
                .push(
                    hw::PowerZone {
                        target: 100,
                        target_offset: 10,
                        filter_tc: 10,
                    },
                    GFP_KERNEL,
                )
                .unwrap();
        }
        assert!(validate_hwdata_a_params(cfg, &bad, 8).is_err());

        let mut bad = make_valid_dyncfg();
        for _ in 0..MAX_LEAK_COEFS {
            bad.pwr.core_leak_coef.push(f32!(1.0), GFP_KERNEL).unwrap();
        }
        assert!(validate_hwdata_a_params(cfg, &bad, 8).is_err());

        let mut bad = make_valid_dyncfg();
        bad.id.num_clusters = (MAX_UNK_CLUSTERS + 1) as u32;
        assert!(validate_hwdata_a_params(cfg, &bad, 8).is_err());

        let mut bad = make_valid_dyncfg();
        let mut leak_afr = KVec::new();
        for _ in 0..=MAX_AUX_LEAK_COEFS {
            leak_afr.push(f32!(1.0), GFP_KERNEL).unwrap();
        }
        bad.pwr.csafr = Some(hw::CsAfrPwrConfig {
            perf_states_cs: KVec::new(),
            perf_states_afr: KVec::new(),
            leak_coef_cs: KVec::new(),
            leak_coef_afr: leak_afr,
            min_sram_microvolt: 750_000,
        });
        assert!(validate_hwdata_a_params(cfg, &bad, 8).is_err());
    }

    #[test]
    fn hwdata_b_rejects_invalid_pstates_voltages_and_boost_divisors() {
        let valid = make_valid_dyncfg();
        let params = validate_hwdata_b_params(&valid).unwrap();
        assert_eq!(params.max_pstate, 2);
        assert_eq!(
            compute_rel_max_power(4_000, valid.pwr.max_power_mw).unwrap(),
            40
        );
        assert_eq!(
            compute_rel_boost_freq(1_278_000_000, params.base_freq, params.boost_step).unwrap(),
            100
        );

        // Single-pstate DT (base_ps == max_ps == 0, no boost states) is valid.
        let mut single = make_valid_dyncfg();
        single.pwr.perf_states.truncate(1);
        single.pwr.perf_base_pstate = 0;
        single.pwr.perf_max_pstate = 0;
        let single_params = validate_hwdata_b_params(&single).unwrap();
        assert_eq!(single_params.max_pstate, 0);
        assert!(single_params.boost_step.is_none());

        // Boost divisor underflow / div-by-zero: max_freq - base_freq < 100.
        let mut bad = make_valid_dyncfg();
        bad.pwr.perf_states[2].freq_hz = bad.pwr.perf_states[1].freq_hz + 50;
        assert!(validate_hwdata_b_params(&bad).is_err());

        // Boost frequency below base frequency underflows.
        let mut bad = make_valid_dyncfg();
        bad.pwr.perf_states[2].freq_hz = bad.pwr.perf_states[1].freq_hz - 1;
        assert!(validate_hwdata_b_params(&bad).is_err());

        // Empty or oversized volt_mv slice must be rejected.
        let mut bad = make_valid_dyncfg();
        bad.pwr.perf_states[0].volt_mv.clear();
        assert!(validate_hwdata_b_params(&bad).is_err());

        let mut bad = make_valid_dyncfg();
        for _ in 0..MAX_VOLT_CLUSTERS {
            bad.pwr.perf_states[0]
                .volt_mv
                .push(700, GFP_KERNEL)
                .unwrap();
        }
        assert!(validate_hwdata_b_params(&bad).is_err());

        // CS/AFR pstate bounds: empty, oversized pstates, or >2 die voltages fail.
        let mut cs = KVec::new();
        cs.push(make_pstate(500_000_000, &[700], 0), GFP_KERNEL)
            .unwrap();
        let mut afr = KVec::new();
        afr.push(make_pstate(500_000_000, &[700], 0), GFP_KERNEL)
            .unwrap();
        let mut csafr = hw::CsAfrPwrConfig {
            perf_states_cs: cs,
            perf_states_afr: afr,
            leak_coef_cs: KVec::new(),
            leak_coef_afr: KVec::new(),
            min_sram_microvolt: 750_000,
        };
        assert_eq!(validate_csafr_pstates(&csafr).unwrap(), (0, 0));

        csafr.perf_states_cs[0]
            .volt_mv
            .push(710, GFP_KERNEL)
            .unwrap();
        csafr.perf_states_cs[0]
            .volt_mv
            .push(720, GFP_KERNEL)
            .unwrap();
        assert!(validate_csafr_pstates(&csafr).is_err());

        csafr.perf_states_cs[0].volt_mv.truncate(2);
        csafr.perf_states_afr.clear();
        assert!(validate_csafr_pstates(&csafr).is_err());
    }

    #[test]
    fn globals_rejects_zero_period_underflow_and_oversized_tables() {
        let cfg = &hw::t8103::HWCONFIG;
        let valid = make_valid_dyncfg();
        let params = validate_globals_params(cfg, &valid).unwrap();
        assert_eq!(params.period_ms, 10);
        assert_eq!(params.avg_power_filter_tc_periods, 10);
        assert_eq!(params.max_ps_scaled, 200);

        let mut bad = make_valid_dyncfg();
        bad.pwr.power_sample_period = 0;
        assert!(validate_globals_params(cfg, &bad).is_err());

        let mut bad = make_valid_dyncfg();
        bad.pwr.power_zones[0].target_offset = bad.pwr.power_zones[0].target + 1;
        assert!(validate_globals_params(cfg, &bad).is_err());

        static OVERSIZED_GLOBAL_TAB: [u8; MAX_GLOBAL_TAB + 1] = [0; MAX_GLOBAL_TAB + 1];
        let mut bad_cfg = hw::t8103::HWCONFIG;
        bad_cfg.global_tab = Some(&OVERSIZED_GLOBAL_TAB);
        assert!(validate_globals_params(&bad_cfg, &valid).is_err());
    }

    #[test]
    fn curve_helpers_reject_empty_oob_zero_divisor_and_overflow() {
        let mut curve = raw::HwDataShared2Curve::default();
        assert!(fill_curve(&mut curve, 0, 0, &[], &[1], &[]).is_err());
        assert!(fill_curve(&mut curve, 0, 0, &[1], &[], &[]).is_err());
        assert!(fill_curve(&mut curve, 0, 0, &[1; MAX_CURVE_T1 + 1], &[1], &[]).is_err());
        assert!(fill_curve(&mut curve, 0, 0, &[1], &[1; MAX_CURVE_T2 + 1], &[]).is_err());

        let mut bad_t3 = KVec::new();
        let mut long_row = KVec::new();
        for _ in 0..=MAX_CURVE_T1 {
            long_row.push(1, GFP_KERNEL).unwrap();
        }
        bad_t3.push(long_row, GFP_KERNEL).unwrap();
        assert!(fill_curve(&mut curve, 0, 0, &[1], &[1], &bad_t3).is_err());

        let curve_cfg = hw::HwConfigShared2Curves {
            t1_coef: 100,
            t2: &[1, 2],
            t3_coefs: &[0, 10],
            t3_scales: &[2],
        };

        // Valid curve computation.
        let mut states = KVec::new();
        states
            .push(make_pstate(400_000_000, &[600], 1_000), GFP_KERNEL)
            .unwrap();
        states
            .push(make_pstate(1_000_000_000, &[800], 5_000), GFP_KERNEL)
            .unwrap();
        let (t1, t3) = compute_shared2_curve_tables(&curve_cfg, &states).unwrap();
        assert_eq!(t1.len(), 2);
        assert_eq!(t1[0], 0xffff);
        assert!(fill_curve(&mut curve, 7, 0x80000000, &t1, curve_cfg.t2, &t3).is_ok());

        // perf_states longer than t3_coefs must fail instead of panicking OOB.
        states
            .push(make_pstate(1_200_000_000, &[900], 8_000), GFP_KERNEL)
            .unwrap();
        assert!(compute_shared2_curve_tables(&curve_cfg, &states).is_err());

        // Zero f_khz or zero voltage must fail instead of dividing by zero.
        let mut zero_f = KVec::new();
        zero_f
            .push(make_pstate(400_000_000, &[600], 1_000), GFP_KERNEL)
            .unwrap();
        zero_f
            .push(make_pstate(500, &[800], 1_000), GFP_KERNEL)
            .unwrap();
        assert!(compute_shared2_curve_tables(&curve_cfg, &zero_f).is_err());

        let mut zero_v = KVec::new();
        zero_v
            .push(make_pstate(400_000_000, &[600], 1_000), GFP_KERNEL)
            .unwrap();
        zero_v
            .push(make_pstate(1_000_000_000, &[0], 1_000), GFP_KERNEL)
            .unwrap();
        assert!(compute_shared2_curve_tables(&curve_cfg, &zero_v).is_err());

        // Value overflowing u16 must return Err(EINVAL) instead of unwrap()-panicking.
        let overflow_cfg = hw::HwConfigShared2Curves {
            t1_coef: u32::MAX,
            t2: &[1],
            t3_coefs: &[1],
            t3_scales: &[1],
        };
        let mut small = KVec::new();
        small
            .push(make_pstate(1_000, &[1], 1_000), GFP_KERNEL)
            .unwrap();
        assert!(compute_shared2_curve_tables(&overflow_cfg, &small).is_err());
    }

    #[test]
    fn hwdata_a_rejects_zero_filter_tcs_and_mul_overflows_with_u64_se_clks() {
        let cfg = &hw::t8103::HWCONFIG;

        // All 9 filter time constants must reject zero (avoiding +Inf/-Inf IIR coefficients).
        let zero_cases: [fn(&mut hw::DynConfig); 9] = [
            |d| d.pwr.ppm_filter_time_constant_ms = d.pwr.power_sample_period - 1,
            |d| d.pwr.avg_power_filter_tc_ms = d.pwr.power_sample_period - 1,
            |d| d.pwr.perf_filter_time_constant = 0,
            |d| d.pwr.perf_filter_time_constant2 = 0,
            |d| d.pwr.avg_power_target_filter_tc = 0,
            |d| d.pwr.pwr_filter_time_constant = 0,
            |d| d.pwr.se_filter_time_constant = 0,
            |d| d.pwr.se_filter_time_constant_1 = 0,
            |d| d.pwr.power_zones[0].filter_tc = 0,
        ];
        for mutate in zero_cases {
            let mut bad = make_valid_dyncfg();
            mutate(&mut bad);
            assert!(validate_hwdata_a_params(cfg, &bad, 8).is_err());
        }

        // Checked u32 multiplications must reject overflow instead of panicking or wrapping.
        let overflow_cases: [fn(&mut hw::DynConfig); 10] = [
            |d| d.pwr.ppm_filter_time_constant_ms = u32::MAX,
            |d| d.pwr.avg_power_filter_tc_ms = u32::MAX,
            |d| d.pwr.avg_power_target_filter_tc = (u32::MAX / 4) + 1,
            |d| d.pwr.avg_power_target_filter_tc = (u32::MAX / 24_000) + 1,
            |d| d.pwr.fast_die0_release_temp = (u32::MAX / 100) + 1,
            |d| d.pwr.fast_die0_prop_tgt_delta = (u32::MAX / 100) + 1,
            |d| d.pwr.se_filter_time_constant = (u32::MAX / 10) + 1,
            |d| d.pwr.se_filter_time_constant_1 = (u32::MAX / 10) + 1,
            |d| d.pwr.power_zones[0].filter_tc = (u32::MAX / 4) + 1,
            |d| d.pwr.power_zones[0].filter_tc = (u32::MAX / 10) + 1,
        ];
        for mutate in overflow_cases {
            let mut bad = make_valid_dyncfg();
            mutate(&mut bad);
            assert!(validate_hwdata_a_params(cfg, &bad, 8).is_err());
        }

        // SE filter clock fields are U64 wire fields: values exceeding u32::MAX must widen
        // cleanly in u64 without premature u32 truncation or overflow.
        let mut wide = make_valid_dyncfg();
        wide.pwr.se_filter_time_constant = 20_000;
        wide.pwr.se_filter_time_constant_1 = 25_000;
        let params = validate_hwdata_a_params(cfg, &wide, 8).unwrap();
        let expected_coarse =
            u64::from(cfg.base_clock_hz / 1000) * u64::from(wide.pwr.power_sample_period);
        assert_eq!(params.se_filter_tc_ms, 200_000);
        assert_eq!(params.se_filter_tc_1_ms, 250_000);
        assert_eq!(params.se_filter_tc_clks, 20_000u64 * expected_coarse);
        assert_eq!(params.se_filter_tc_1_clks, 25_000u64 * expected_coarse);
        assert!(params.se_filter_tc_clks > u64::from(u32::MAX));
    }

    #[test]
    fn hwdata_b_and_globals_reject_mul_overflow_and_zero_filter_tcs() {
        let cfg = &hw::t8103::HWCONFIG;

        let valid = make_valid_dyncfg();
        let b_params = validate_hwdata_b_params(&valid).unwrap();
        assert_eq!((b_params.num_frags, b_params.num_cores), (8, 8));

        let mut bad_frags = make_valid_dyncfg();
        bad_frags.id.num_clusters = 2;
        bad_frags.id.num_frags = (u32::MAX / 2) + 1;
        assert!(validate_hwdata_b_params(&bad_frags).is_err());

        let mut bad_cores = make_valid_dyncfg();
        bad_cores.id.num_clusters = 2;
        bad_cores.id.num_cores = (u32::MAX / 2) + 1;
        assert!(validate_hwdata_b_params(&bad_cores).is_err());

        let g_params = validate_globals_params(cfg, &valid).unwrap();
        assert_eq!(g_params.fast_die0_release_temp_cc, 8_000);
        assert_eq!(g_params.fast_die0_prop_tgt_delta_cc, 0);

        let mut bad_g = make_valid_dyncfg();
        bad_g.pwr.avg_power_filter_tc_ms = bad_g.pwr.power_sample_period - 1;
        assert!(validate_globals_params(cfg, &bad_g).is_err());

        let mut bad_g = make_valid_dyncfg();
        bad_g.pwr.avg_power_target_filter_tc = 0;
        assert!(validate_globals_params(cfg, &bad_g).is_err());

        let mut bad_g = make_valid_dyncfg();
        bad_g.pwr.power_zones[0].filter_tc = 0;
        assert!(validate_globals_params(cfg, &bad_g).is_err());

        let mut bad_g = make_valid_dyncfg();
        bad_g.pwr.fast_die0_release_temp = (u32::MAX / 100) + 1;
        assert!(validate_globals_params(cfg, &bad_g).is_err());

        let mut bad_g = make_valid_dyncfg();
        bad_g.pwr.fast_die0_prop_tgt_delta = (u32::MAX / 100) + 1;
        assert!(validate_globals_params(cfg, &bad_g).is_err());
    }
}
