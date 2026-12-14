// SPDX-License-Identifier: GPL-2.0-only

//! Byte-exact `v26b123` (macOS 27.2, HAL200) merged-root InitData structures,
//! calibration validation, and zero-large-stack wire builders for G16S
//! (`apple,agx-t6040`, M4 Pro) and sibling 26B123 merged-root platforms.
//!
//! Every builder writes directly into caller-provided `&mut [u8]` backing
//! buffers without staging large structs on the kernel stack. All offsets,
//! tables, and overrides match the verified `v25g83` / `v26b123` layouts.

use crate::abi::{put_u16, put_u32, put_u64};
use crate::chip::{PAGE_SHIFT, PAGE_SIZE};
use kernel::error::code::EINVAL;
use kernel::error::Result;

/* =========================================================================
 * Wire Layout Constants & Geometry
 * ========================================================================= */

/// Merged-root interface version for HAL200 `26B123` (`[0x04c0, 0x8398, 0x6339, 0x0c8b]`).
pub(crate) const ROOT_VER_V26B123_HAL200: u64 = 0x0c8b_6339_8398_04c0;

/// Private cluster size and sub-object offsets.
pub(crate) const V26B123_PRIV_CLUSTER_SIZE: usize = 0xd4000;
pub(crate) const STATUS_B_OFF: usize = 0x1_0000;
pub(crate) const STATUS_A_OFF: usize = 0x1_f180;
pub(crate) const CONFIG_OFF: usize = 0xd_3440;
pub(crate) const MAIN_HEADER_OFF: usize = 0x8000;

/// Offsets inside `PrimaryStatusB` for firmware-control pointers.
pub(crate) const STATUS_B_FWCTL_STATE_OFF: usize = 0x48e0;
pub(crate) const STATUS_B_FWCTL_RING_OFF: usize = 0x48e8;
pub(crate) const FWCTL_RING_OFF: u64 = 0x40;

/// Bundle size and sub-object offsets.
pub(crate) const V26B123_BUNDLE_SIZE: usize = 0x34000;
pub(crate) const WORK_RINGS_OFF: usize = 0xc5c0;
pub(crate) const WORK_RING_SIZE: usize = 0x1800;
pub(crate) const MAIN_CONFIG_OFF: usize = 0x1e5c0;
pub(crate) const MAIN_CONFIG_SIZE: usize = 0x4c0;
pub(crate) const DEVCTL_RING_OFF: usize = 0x1ea80;

/// Separately allocated `v26b123` object sizes and allocation sizes.
pub(crate) const V26B123_HWDATA_SIZE: usize = 0x2850;
pub(crate) const V26B123_HWDATA_ALLOC_SIZE: usize = 0x4000;
pub(crate) const V26B123_POWER_CONFIG_SIZE: usize = 0x6c48;
pub(crate) const V26B123_POWER_CONFIG_ALLOC_SIZE: usize = 0x8000;
pub(crate) const V26B123_POWER_STATE_SIZE: usize = 0x6d8;
pub(crate) const V26B123_POWER_STATE_ALLOC_SIZE: usize = 0x4000;
pub(crate) const V26B123_REGION_C_SIZE: usize = 0x1000;
pub(crate) const V26B123_AON_TABLE_SIZE: usize = 0xe4;
pub(crate) const V26B123_MERGED_ROOT_SIZE: usize = 0xc8;

/// Live field offsets in `v26b123` Region C (+4 shifted after `+0x38`).
pub(crate) const V26B123_REGION_C_EFFORT_OFF: usize = 0x00e8;
pub(crate) const V26B123_REGION_C_EFFORT_ZERO_OFF: usize = 0x00ec;
pub(crate) const V26B123_REGION_C_POWER_ASSERT_TALLY_OFF: usize = 0x0e55;

/// Register map geometry inside `v26b123` HardwareData.
pub(crate) const V26B123_REGISTER_MAP_OFF: usize = 0x640;
pub(crate) const V26B123_REGISTER_MAP_SLOTS: usize = 60;
pub(crate) const V26B123_REGISTER_MAP_ENTRY_SIZE: usize = 0x28;
pub(crate) const V26B123_REGISTER_MAP_SIZE: usize =
    V26B123_REGISTER_MAP_SLOTS * V26B123_REGISTER_MAP_ENTRY_SIZE;

/// Separate GPTBAT MMIO resource referenced at HardwareData `+0xfa0`.
pub(crate) const GPTBAT_PHYS: u64 = 0x2_88d6_0000;
pub(crate) const GPTBAT_SIZE: u32 = 0x8000;

/// Fixed PM metrics buffer mapped in the lower kernel root.
pub(crate) const PM_METRICS_VA: u64 = 0x10_0008_0000;
pub(crate) const PM_METRICS_SIZE: usize = 0x8000;

/// Default SGX MMIO physical base on T6040 and firmware MMIO aperture constants.
pub(crate) const T6040_DEFAULT_SGX_PHYS: u64 = 0x2_8800_0000;
pub(crate) const V26B123_MMIO_APERTURE: u64 = 0xffff_fc21_8000_0000;
pub(crate) const V26B123_TIMESTAMP_WINDOW_VA: u64 = 0xffff_fc21_8140_0000;

/// Fixed upper-kernel-window offsets for merged-root companion objects.
pub(crate) const V26B123_KW_POWER_STATE: u64 = 0x17_0000;
pub(crate) const V26B123_KW_VIEWS: [u64; 5] =
    [0x41_4000, 0x40_0000, 0x40_4000, 0x40_8000, 0x40_c000];
pub(crate) const V26B123_KW_FIRMWARE_AREA: u64 = 0x41_0000;
pub(crate) const V26B123_KW_AON_TABLE: u64 = 0xc050_0000;

/// Performance-table dimensions.
pub(crate) const V26B123_PERF_STATES: usize = 11;
pub(crate) const V26B123_PERF_LANES: usize = 16;
pub(crate) const V26B123_RAW_OPPS: usize = 16;
pub(crate) const V26B123_AUX_PERF_STATES: usize = 16;
pub(crate) const V26B123_AON_MAX_ROWS: usize = 19;

/// Channel-table and state-grid geometry.
pub(crate) const V26B123_WORK_CHANNELS: usize = 12;
pub(crate) const V26B123_CONTROL_STATE_OFF: usize = 0x300;
const CHANNEL_STATE_SIZE: usize = 0x40;
const WORK_ENGINES: usize = 3;
const WORK_PRIORITIES: usize = V26B123_WORK_CHANNELS / WORK_ENGINES;

/// Status A ring offsets referenced by `MainConfig`.
const STATUS_EVENT_STATE: u64 = 0x40;
const STATUS_LOG_STATE: u64 = 0x80;
const STATUS_TRACE_STATE: u64 = 0x240;
const STATUS_STATS_STATE: u64 = 0x280;
const STATUS_EVENT_RING: u64 = 0x2c0;
const STATUS_LOG_RING: u64 = 0x4ac0;
const STATUS_UNK_2D2C0: u64 = 0x2d2c0;
const STATUS_TRACE_RING: u64 = 0xa6ac0;
const STATUS_STATS_RING: u64 = 0xafac0;

/// `InitBufferManager` render-ring lead command constants (`tag = 5`, `0x18` bytes).
pub(crate) const SKSM_INIT_BUFFER_MANAGER_TAG: u32 = 5;
pub(crate) const SKSM_INIT_BUFFER_MANAGER_SIZE: usize = 0x18;

/// Completion-ring descriptor constants.
const COMPLETION_RING_ENTRIES: u32 = 0x800;
const COMPLETION_RING_ENTRY_SIZE: u32 = 0x40;

/// Power configuration control period (200,000 clocks @ 24 MHz) and temperature sensor mask.
const POWER_PERIOD_CLOCKS: u32 = 200_000;
const POWER_TEMP_SENSOR_MASK: u32 = 0x2a22_2aa2;
const POWER_SCALE_LEGACY_OFF: usize = 0x9ec;
const POWER_LEAKAGE_LEGACY_OFF: usize = 0x642c;

/// 38 register-map slots carrying the reserved/shared bit (`flags = 2`), including unmapped slots.
pub(crate) const V26B123_SHARED_SLOTS: [usize; 38] = [
    0, 2, 3, 5, 6, 7, 8, 9, 11, 12, 17, 20, 22, 25, 26, 27, 31, 32, 33, 34, 35, 36, 37, 38, 39, 40,
    42, 43, 44, 45, 46, 47, 48, 52, 53, 54, 55, 58,
];

/// Remap a legacy 53-slot register index into the 60-slot `v26b123` register table.
#[inline]
pub(crate) const fn v26b123_register_slot(old: usize) -> Option<usize> {
    match old {
        0 | 3 | 4 | 9 | 10 | 11 | 12 | 14 | 15 | 17 | 20 | 22 => Some(old),
        26 => Some(31),
        28 => Some(33),
        29 => Some(34),
        31 => Some(36),
        32 => Some(37),
        33 => Some(38),
        34 => Some(39),
        35 => Some(40),
        37 => Some(42),
        39 => Some(44),
        40 => Some(45),
        41 => Some(46),
        43 => Some(48),
        _ => None,
    }
}

/// Slot order of work channel `channel` (`0..12`) in the state grid and work-ring array.
#[inline]
pub(crate) const fn v26b123_work_slot(channel: usize) -> usize {
    let engine = channel % WORK_ENGINES;
    let priority = channel / WORK_ENGINES;
    engine * WORK_PRIORITIES + (WORK_PRIORITIES - 1 - priority)
}

/// Offset of work channel `channel`'s 64-byte state block inside the state grid.
#[inline]
pub(crate) const fn v26b123_work_state_offset(channel: usize) -> usize {
    v26b123_work_slot(channel) * CHANNEL_STATE_SIZE
}

/// Offset of work channel `channel`'s ring relative to `work_rings_va`.
#[inline]
pub(crate) const fn v26b123_work_ring_rel_offset(channel: usize) -> usize {
    v26b123_work_slot(channel) * WORK_RING_SIZE
}

/// Offset of work channel `channel`'s ring relative to the bundle base.
#[inline]
pub(crate) const fn v26b123_work_ring_offset(channel: usize) -> usize {
    WORK_RINGS_OFF + v26b123_work_ring_rel_offset(channel)
}

/* =========================================================================
 * Register Windows, AON Sensors, Region C, and T6040 Static Overrides
 * ========================================================================= */

/// One register window descriptor mapped for the firmware.
#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(crate) struct V26b123Window {
    /// Pre-remap register slot (remapped via [`v26b123_register_slot`]).
    pub(crate) slot: usize,
    /// Physical address of instance 0.
    pub(crate) phys: u64,
    /// Firmware GPU virtual address of instance 0.
    pub(crate) va: u64,
    /// Size in bytes of one instance.
    pub(crate) size: u32,
    /// Number of instances (`va + i * size` maps `phys + i * phys_stride`).
    pub(crate) instances: u32,
    /// Physical stride between consecutive instances.
    pub(crate) phys_stride: u64,
    /// Per-window tag written to `RegisterMapEntry +0x18`.
    pub(crate) tag: u64,
    /// Per-window flags written to `RegisterMapEntry +0x20` (`2` = shared/RW, `0` = RO).
    pub(crate) flags: u32,
    /// Whether `phys` is relative to the SGX base address (`T6040_DEFAULT_SGX_PHYS`).
    pub(crate) sgx_rel: bool,
}

impl V26b123Window {
    const fn single(
        slot: usize,
        phys: u64,
        va_off: u64,
        size: u32,
        tag: u64,
        flags: u32,
        sgx_rel: bool,
    ) -> Self {
        Self {
            slot,
            phys,
            va: V26B123_MMIO_APERTURE + va_off,
            size,
            instances: 1,
            phys_stride: 0,
            tag,
            flags,
            sgx_rel,
        }
    }

    const fn multi(mut self, instances: u32, phys_stride: u64) -> Self {
        self.instances = instances;
        self.phys_stride = phys_stride;
        self
    }

    /// Resolve the physical base of instance 0 against live DT `sgx_phys` (`0` keeps default).
    #[inline]
    pub(crate) const fn resolved_phys(&self, sgx_phys: u64) -> Option<u64> {
        if !self.sgx_rel || sgx_phys == 0 || sgx_phys == T6040_DEFAULT_SGX_PHYS {
            return Some(self.phys);
        }
        let Some(rel) = self.phys.checked_sub(T6040_DEFAULT_SGX_PHYS) else {
            return None;
        };
        sgx_phys.checked_add(rel)
    }

    /// Page-aligned `(phys, va, span)` for `instance`, or `None` on subpage mismatch / overflow.
    pub(crate) const fn mapping(&self, instance: u32, sgx_phys: u64) -> Option<(u64, u64, u64)> {
        let mask = (PAGE_SIZE as u64) - 1;
        let Some(base_phys) = self.resolved_phys(sgx_phys) else {
            return None;
        };
        let Some(phys_off) = self.phys_stride.checked_mul(instance as u64) else {
            return None;
        };
        let Some(phys) = base_phys.checked_add(phys_off) else {
            return None;
        };
        let Some(va_off) = (self.size as u64).checked_mul(instance as u64) else {
            return None;
        };
        let Some(va) = self.va.checked_add(va_off) else {
            return None;
        };
        if (phys & mask) != (va & mask) {
            return None;
        }
        let start = va & !mask;
        let Some(end) = va.checked_add(self.size as u64) else {
            return None;
        };
        let Some(raw_span) = end.checked_sub(start) else {
            return None;
        };
        let Some(aligned) = raw_span.checked_add(mask) else {
            return None;
        };
        Some((phys & !mask, start, aligned & !mask))
    }
}

/// All 25 physical register windows for T6040 (M4 Pro), verified against `hw/t6040.rs:106-140`.
pub(crate) const T6040_REGISTER_WINDOWS: [V26b123Window; 25] = [
    V26b123Window::single(0, 0x5_0241_4000, 0x20_0000, 0x4000, 0, 2, false),
    V26b123Window::single(3, 0x2_201c_4000, 0x20_8000, 0x1_8000, 0, 2, false).multi(4, 0x200_0000),
    V26b123Window::single(4, 0x5_0244_c000, 0x26_c000, 0x4000, 0, 0, false),
    V26b123Window::single(9, 0x5_003d_0000, 0x27_4000, 0x4000, 0, 2, false),
    V26b123Window::single(10, 0x5_003c_0000, 0x27_c000, 0x4000, 0, 0, false),
    V26b123Window::single(11, 0x5_003d_8000, 0x28_4000, 0x4000, 0, 2, false),
    V26b123Window::single(12, 0x4_8565_c000, 0x28_c000, 0x4000, 0, 2, false),
    V26b123Window::single(14, 0x5_0040_0000, 0x29_4000, 0x1_0000, 0, 0, false),
    V26b123Window::single(15, 0x5_0cdc_0000, 0x2a_8000, 0x4000, 0, 0, false),
    V26b123Window::single(17, 0x2_8800_0000, 0x2b_0000, 0x2_1400, 0, 2, true),
    V26b123Window::single(20, 0x2_8b00_0000, 0x2d_8000, 0x4_0000, 0, 2, true).multi(4, 0x20_0000),
    V26b123Window::single(22, 0x2_8900_0000, 0x3d_c000, 0x8000, 0, 2, true),
    V26b123Window::single(26, 0x2_88d0_4000, 0x3e_8000, 0x8000, 0xd0_4000, 2, true),
    V26b123Window::single(28, 0x2_88d5_8000, 0x3f_4000, 0x8000, 0xd5_8000, 2, true),
    V26b123Window::single(29, 0x2_88d1_0000, 0x40_0000, 0x4000, 0xd1_0000, 2, true),
    V26b123Window::single(31, 0x2_88d4_0000, 0x40_8000, 0x4000, 0xd4_0000, 2, true),
    V26b123Window::single(32, 0x2_88d6_0000, 0x41_0000, 0x2_0000, 0xd6_0000, 2, true),
    V26b123Window::single(33, 0x2_88d4_4000, 0x43_4000, 0x4000, 0xd4_4000, 2, true),
    V26b123Window::single(34, 0x2_88d4_c000, 0x43_c000, 0x200, 0xd4_c000, 2, true),
    V26b123Window::single(35, 0x2_88e0_0000, 0x44_4000, 0x4000, 0xe0_0000, 2, true),
    V26b123Window::single(37, 0x2_88e4_0000, 0x44_c000, 0x4000, 0xe4_0000, 2, true),
    V26b123Window::single(39, 0x2_88e0_8000, 0x45_4000, 0x8000, 0, 2, true),
    V26b123Window::single(40, 0x2_88e1_c000, 0x46_0000, 0x4000, 0xe1_c000, 2, true),
    V26b123Window::single(41, 0x2_88e1_f800, 0x46_b800, 0x4000, 0, 2, true),
    V26b123Window::single(43, 0x2_88e6_0000, 0x47_4000, 0x58, 0xe6_0000, 2, true),
];

/// One AON temperature-source sensor row (12 bytes on the wire).
#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(crate) struct V26b123AonSensor {
    pub(crate) key: [u8; 4],
    pub(crate) selector: u32,
    pub(crate) config: u32,
}

/// T6040 AON sensor rows (`g0TR`, `g1TR`, `r0TR`; `hw/t6040.rs:421-437`).
pub(crate) const T6040_AON_SENSORS: [V26b123AonSensor; 3] = [
    V26b123AonSensor {
        key: *b"g0TR",
        selector: 0x006b_0001,
        config: 0x0000_1401,
    },
    V26b123AonSensor {
        key: *b"g1TR",
        selector: 0x00b5_0001,
        config: 0x0000_1401,
    },
    V26b123AonSensor {
        key: *b"r0TR",
        selector: 0x00c1_0001,
        config: 0x0000_1401,
    },
];

/// Per-SoC Region C fields (`initdata.rs:1223-1238`).
#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(crate) struct V26b123RegionCConfig {
    pub(crate) unk_54: u16,
    pub(crate) unk_78: [u32; 3],
    pub(crate) max_power_mw: u32,
    pub(crate) unk_9c: u32,
    pub(crate) unk_a0: u32,
    pub(crate) unk_7c4: u32,
    pub(crate) unk_9e0: [u32; 8],
}

/// T6040 Region C configuration (`hw/t6040.rs:155-172`).
pub(crate) const T6040_REGION_C: V26b123RegionCConfig = V26b123RegionCConfig {
    unk_54: 0x0fa0,
    unk_78: [1, 0, 0],
    max_power_mw: 0,
    unk_9c: 0,
    unk_a0: 0,
    unk_7c4: 1500,
    unk_9e0: [
        1,
        0x0102_0200,
        0x010a_2801,
        0x2802_0101,
        0x0101_010a,
        0x010a_2802,
        0x2801_0101,
        0x0001_010a,
    ],
};

/// T6040 PowerState overrides relative to the T6041 base (`hw/t6040.rs:441-448`).
pub(crate) const T6040_POWER_STATE_OVERRIDES: [(usize, u32); 6] = [
    (0x014, 0x3d25_bea1),
    (0x018, 0x3f4f_2e49),
    (0x0d8, 0x4214_0000),
    (0x0dc, 0x414e_eeee),
    (0x130, 0x3ecf_2e49),
    (0x134, 0x3e3b_d7b3),
];

/// T6040 HardwareData overrides relative to the T6041 base (`hw/t6040.rs:440`).
pub(crate) const T6040_HWDATA_OVERRIDES: [(usize, u32); 1] = [(0x10d4, 19)];

/* =========================================================================
 * Calibration & Operating-Point Structures and Validation
 * ========================================================================= */

/// One operating point from the device tree (main GPU, CS, or AFR domain).
#[derive(Copy, Clone, Debug, Default, PartialEq, Eq)]
pub(crate) struct V26b123Opp {
    pub(crate) freq_hz: u64,
    pub(crate) volt_uv: [u32; V26B123_PERF_LANES],
    pub(crate) cells: usize,
}

/// Validated per-chip loader calibration for merged-root 26B123 GPUs.
#[derive(Clone, Debug, PartialEq, Eq)]
pub(crate) struct V26b123Calibration {
    pub(crate) states_a: [u8; V26B123_PERF_STATES],
    pub(crate) states_b: [u8; V26B123_PERF_STATES],
    pub(crate) relative_a: [u32; V26B123_PERF_STATES],
    pub(crate) relative_b: [u32; V26B123_PERF_STATES],
    pub(crate) sram_min_mv: u32,
    pub(crate) leakage: [u32; 56],
    pub(crate) max_power_mw: u32,
    pub(crate) active_mcc_mask: Option<u32>,
    pub(crate) aon_table: Option<[u32; 15]>,
    pub(crate) clusters: usize,
    pub(crate) core_mask: u64,
    pub(crate) base_pstate: usize,
}

/// Convenience alias for T6040 callers.
pub(crate) type T6040Calibration = V26b123Calibration;

/// Validate a 16-entry handoff selector array: trailing 5 entries must be zero.
pub(crate) fn v26b123_active_11(
    raw: &[u32; V26B123_RAW_OPPS],
) -> Result<[u32; V26B123_PERF_STATES]> {
    if raw[V26B123_PERF_STATES..].iter().any(|&v| v != 0) {
        return Err(EINVAL);
    }
    let mut out = [0u32; V26B123_PERF_STATES];
    out.copy_from_slice(&raw[..V26B123_PERF_STATES]);
    Ok(out)
}

/// Validate a 16-entry OPP map (`apple,perf-map-a/b`) into 11 strictly increasing indices `[0..15]`.
pub(crate) fn v26b123_parse_perf_map(
    raw: &[u32; V26B123_RAW_OPPS],
) -> Result<[u8; V26B123_PERF_STATES]> {
    let vals = v26b123_active_11(raw)?;
    if vals[0] != 0
        || vals[V26B123_PERF_STATES - 1] != (V26B123_RAW_OPPS as u32) - 1
        || vals.iter().any(|&v| v >= V26B123_RAW_OPPS as u32)
        || vals.windows(2).any(|p| p[0] >= p[1])
    {
        return Err(EINVAL);
    }
    Ok(vals.map(|v| v as u8))
}

/// Validate a relative-performance percent ladder (`0 ..= 100`, non-decreasing).
pub(crate) fn v26b123_relative_valid(values: &[u32; V26B123_PERF_STATES]) -> bool {
    values[0] == 0
        && values[V26B123_PERF_STATES - 1] == 100
        && values.windows(2).all(|p| p[0] <= p[1] && p[1] <= 100)
}

impl V26b123Calibration {
    /// Validate cluster core masks read from hardware against the loader handoff mask.
    pub(crate) fn check_cores(&self, masks: &[u32]) -> Result {
        if masks.len() != self.clusters {
            return Err(EINVAL);
        }
        for (index, &mask) in masks.iter().enumerate() {
            let shift = index.checked_mul(10).ok_or(EINVAL)?;
            if shift >= 64 {
                return Err(EINVAL);
            }
            let expected = ((self.core_mask >> shift) & 0x3ff) as u32;
            if mask != expected {
                return Err(EINVAL);
            }
        }
        Ok(())
    }

    /// Validate DT operating points against the handoff performance maps and relative ladder B.
    pub(crate) fn check_opps(&self, opps: &[V26b123Opp]) -> Result {
        if opps.len() != V26B123_RAW_OPPS
            || self.clusters == 0
            || self.clusters > V26B123_PERF_LANES
            || self.base_pstate >= V26B123_PERF_STATES
            || opps[0].freq_hz != 0
            || opps.iter().any(|opp| opp.cells != self.clusters)
        {
            return Err(EINVAL);
        }
        for map in [&self.states_a, &self.states_b] {
            let mut previous = 0u64;
            for &index in &map[1..] {
                let opp = opps.get(usize::from(index)).ok_or(EINVAL)?;
                let mhz = opp.freq_hz / 1_000_000;
                if mhz <= previous
                    || opp.volt_uv[..self.clusters]
                        .iter()
                        .any(|v| !(400_000..=1_300_000).contains(v))
                {
                    return Err(EINVAL);
                }
                previous = mhz;
            }
        }
        let base_idx = usize::from(self.states_a[self.base_pstate]);
        let top_idx = usize::from(self.states_a[V26B123_PERF_STATES - 1]);
        let base_freq = opps.get(base_idx).ok_or(EINVAL)?.freq_hz / 1_000_000;
        let top_freq = opps.get(top_idx).ok_or(EINVAL)?.freq_hz / 1_000_000;
        let span = top_freq.checked_sub(base_freq).ok_or(EINVAL)?;
        if span == 0 {
            return Err(EINVAL);
        }
        for (i, &index) in self.states_a.iter().enumerate() {
            let freq = opps.get(usize::from(index)).ok_or(EINVAL)?.freq_hz / 1_000_000;
            let expected = if i < self.base_pstate {
                0
            } else {
                let delta = freq.checked_sub(base_freq).ok_or(EINVAL)?;
                100u64.checked_mul(delta).ok_or(EINVAL)? / span
            };
            if u64::from(self.relative_b[i]) != expected {
                return Err(EINVAL);
            }
        }
        Ok(())
    }

    /// Update slot 3 MCC instance count and shift subsequent window VAs when `active_mcc_mask` is set.
    pub(crate) fn apply_mcc(&self, windows: &mut [V26b123Window], sgx_phys: u64) -> Result {
        let Some(mask) = self.active_mcc_mask else {
            return Ok(());
        };
        let instances = mask.count_ones();
        if instances == 0 {
            return Err(EINVAL);
        }
        let mut slot3_index = None;
        for (index, window) in windows.iter().enumerate() {
            if window.slot == 3 {
                if slot3_index.is_some() {
                    return Err(EINVAL);
                }
                slot3_index = Some(index);
            }
        }
        let slot3_index = slot3_index.ok_or(EINVAL)?;
        let slot3 = windows.get_mut(slot3_index).ok_or(EINVAL)?;
        let old_instances = slot3.instances;
        let page_mask = (PAGE_SIZE as u64) - 1;
        let page_offset = slot3.phys & page_mask;
        let per_instance = page_offset
            .checked_add(u64::from(slot3.size))
            .and_then(|v| v.checked_add(page_mask))
            .ok_or(EINVAL)?
            & !page_mask;
        slot3.instances = instances;
        if slot3.mapping(instances - 1, sgx_phys).is_none() {
            return Err(EINVAL);
        }
        let slot3_end = slot3
            .va
            .checked_add(
                u64::from(instances)
                    .checked_mul(per_instance)
                    .ok_or(EINVAL)?,
            )
            .ok_or(EINVAL)?;
        if instances >= old_instances {
            let delta = u64::from(instances - old_instances)
                .checked_mul(per_instance)
                .ok_or(EINVAL)?;
            for window in &mut windows[slot3_index + 1..] {
                window.va = window.va.checked_add(delta).ok_or(EINVAL)?;
                if window.va < slot3_end {
                    return Err(EINVAL);
                }
            }
        } else {
            let delta = u64::from(old_instances - instances)
                .checked_mul(per_instance)
                .ok_or(EINVAL)?;
            for window in &mut windows[slot3_index + 1..] {
                window.va = window.va.checked_sub(delta).ok_or(EINVAL)?;
                if window.va < slot3_end {
                    return Err(EINVAL);
                }
            }
        }
        Ok(())
    }
}

/* =========================================================================
 * Pure-Integer IEEE-754 Soft Float Helpers (matches `asahi/float.rs`)
 * ========================================================================= */

#[derive(Copy, Clone)]
struct SoftF32 {
    sign: bool,
    exp: i32,
    frac: i64,
}

impl SoftF32 {
    const fn unpack(bits: u32) -> Self {
        Self {
            sign: (bits & (1u32 << 31)) != 0,
            exp: ((bits >> 23) & 0xff) as i32 - 127,
            frac: (((bits & 0x7f_ffff) | 0x80_0000) as i64) << 9,
        }
        .norm()
    }

    const fn is_zero(&self) -> bool {
        self.frac == 0 || self.exp < -126
    }

    const fn is_inf(&self) -> bool {
        self.exp > 127
    }

    const fn norm(mut self) -> Self {
        let lz = self.frac.leading_zeros() as i32;
        if lz > 31 {
            self.frac <<= lz - 31;
            self.exp -= lz - 31;
        } else if lz < 31 {
            self.frac >>= 31 - lz;
            self.exp += 31 - lz;
        }
        if self.is_zero() {
            return Self {
                sign: self.sign,
                exp: 0,
                frac: 0,
            };
        }
        self
    }

    const fn pack(mut self) -> u32 {
        self = self.norm();
        if !self.is_zero() {
            self.frac += 0x100;
            self = self.norm();
        }
        if self.is_inf() {
            return if self.sign { 0xff80_0000 } else { 0x7f80_0000 };
        }
        if self.is_zero() {
            return if self.sign { 0x8000_0000 } else { 0x0000_0000 };
        }
        (if self.sign { 1u32 << 31 } else { 0 })
            | (((self.exp + 127) as u32) << 23)
            | (((self.frac >> 9) & 0x7f_ffff) as u32)
    }
}

/// Convert an unsigned 32-bit integer to IEEE-754 single-precision bits without FPU hardware,
/// matching `asahi/float.rs::F32::from(u32)`.
#[inline]
pub(crate) const fn u32_to_f32_bits(v: u32) -> u32 {
    SoftF32 {
        sign: false,
        exp: 32,
        frac: v as i64,
    }
    .norm()
    .pack()
}

/// Compute `(-1000.0 / f32(v)).to_bits()` in pure integer arithmetic,
/// matching `asahi/float.rs` (`-f32!(1000.0) / F32::from(max_power_mw)`).
#[inline]
pub(crate) const fn neg_1000_div_u32_f32_bits(v: u32) -> u32 {
    if v == 0 {
        return 0xff80_0000;
    }
    let num = SoftF32::unpack(0xc47a_0000); /* -1000.0f32 */
    let den = SoftF32::unpack(u32_to_f32_bits(v));
    if den.frac == 0 {
        return 0xff80_0000;
    }
    SoftF32 {
        sign: num.sign != den.sign,
        exp: num.exp - den.exp,
        frac: (num.frac << 24) / (den.frac >> 8),
    }
    .pack()
}

/* =========================================================================
 * Wire Helpers
 * ========================================================================= */

fn apply_override_words(dst: &mut [u8], limit: usize, words: &[(usize, u32)]) -> Result {
    if dst.len() < limit {
        return Err(EINVAL);
    }
    for &(offset, value) in words {
        if offset % 4 != 0 || offset.checked_add(4).is_none_or(|end| end > limit) {
            return Err(EINVAL);
        }
        put_u32(dst, offset, value);
    }
    Ok(())
}

/* =========================================================================
 * 1. Register Table Builder (`HardwareData +0x640..+0xfa0`)
 * ========================================================================= */

/// Populate the 60-slot `v26b123` register table at `hw_buf[0x640..0xfa0]`, remapping each
/// window via [`v26b123_register_slot`], marking all [`V26B123_SHARED_SLOTS`] reserved, and
/// invoking `map_fn(va, phys, size, flags)` for every page-aligned window instance.
pub(crate) fn populate_v26b123_register_table<F>(
    hw_buf: &mut [u8],
    windows: &[V26b123Window],
    sgx_phys: u64,
    mut map_fn: F,
) -> Result
where
    F: FnMut(u64, u64, u64, u32) -> Result,
{
    let table_end = V26B123_REGISTER_MAP_OFF + V26B123_REGISTER_MAP_SIZE;
    if hw_buf.len() < table_end || windows.len() != 25 {
        return Err(EINVAL);
    }
    hw_buf[V26B123_REGISTER_MAP_OFF..table_end].fill(0);

    for &slot in &V26B123_SHARED_SLOTS {
        let off = V26B123_REGISTER_MAP_OFF + slot * V26B123_REGISTER_MAP_ENTRY_SIZE;
        put_u32(hw_buf, off + 0x20, 2);
    }

    let mut used = [false; V26B123_REGISTER_MAP_SLOTS];
    for window in windows {
        let slot = v26b123_register_slot(window.slot).ok_or(EINVAL)?;
        let phys = window.resolved_phys(sgx_phys).ok_or(EINVAL)?;
        if phys == 0 || window.va == 0 || window.size == 0 || window.instances == 0 {
            return Err(EINVAL);
        }
        let total_size = window.size.checked_mul(window.instances).ok_or(EINVAL)?;
        let slot_used = used.get_mut(slot).ok_or(EINVAL)?;
        if *slot_used {
            return Err(EINVAL);
        }
        *slot_used = true;

        for inst in 0..window.instances {
            let (inst_phys, inst_va, span) = window.mapping(inst, sgx_phys).ok_or(EINVAL)?;
            map_fn(inst_va, inst_phys, span, window.flags)?;
        }

        let off = V26B123_REGISTER_MAP_OFF + slot * V26B123_REGISTER_MAP_ENTRY_SIZE;
        put_u64(hw_buf, off, phys);
        put_u64(hw_buf, off + 0x08, window.va);
        put_u32(hw_buf, off + 0x10, total_size);
        put_u32(hw_buf, off + 0x14, window.size);
        put_u64(hw_buf, off + 0x18, window.tag);
        put_u32(hw_buf, off + 0x20, window.flags);
        put_u32(hw_buf, off + 0x24, 0);
    }
    Ok(())
}

/* =========================================================================
 * 2. HardwareData Builder (`0x2850` bytes, written directly in-place)
 * ========================================================================= */

/// Inputs for [`populate_v26b123_hwdata`].
pub(crate) struct V26b123HwDataArgs<'a> {
    pub(crate) chip_id: u32,
    pub(crate) active_cores: u32,
    pub(crate) opps: &'a [V26b123Opp],
    pub(crate) cs_opps: Option<&'a [V26b123Opp]>,
    pub(crate) afr_opps: &'a [V26b123Opp],
    pub(crate) cal: &'a V26b123Calibration,
    pub(crate) perf_a_replicate_lanes: bool,
    pub(crate) gptbat_va: u64,
    pub(crate) gptbat_size: u32,
    pub(crate) completion_low: [u64; 2],
    pub(crate) completion_high: [u64; 2],
    pub(crate) qos_va: u64,
    pub(crate) auxiliary_va: u64,
    /// Optional exact f32 relative-performance words; `None` converts `cal.relative_{a,b}` to f32.
    pub(crate) relative_words: Option<([u32; V26B123_PERF_STATES], [u32; V26B123_PERF_STATES])>,
    /// Optional legacy 25G83 hardware-data overlay `(legacy_off, val, repeat)` tuples.
    pub(crate) legacy_hw_overlay: &'a [(usize, u32, usize)],
    /// Final 26B123 hardware-data overrides (`T6040_HWDATA_OVERRIDES` on T6040).
    pub(crate) overrides: &'a [(usize, u32)],
}

/// Relocate a 4-byte legacy `HwData25G83` offset into `v26b123::HardwareData`.
#[inline]
const fn v26b123_hwdata_reloc(old_off: usize) -> Option<usize> {
    if old_off + 4 <= 0x0640 {
        Some(old_off)
    } else if old_off >= 0x0e90 && old_off + 4 <= 0x0ebc {
        Some(old_off + 0x120)
    } else if old_off >= 0x0ec0 && old_off + 4 <= 0x2618 {
        Some(old_off + 0x11c)
    } else if old_off >= 0x2618 && old_off + 4 <= 0x26c0 {
        Some(old_off + 0x120)
    } else if old_off >= 0x26c0 && old_off + 4 <= 0x2728 {
        Some(old_off + 0x128)
    } else {
        None
    }
}

fn fill_perf_group(
    hw_buf: &mut [u8],
    base: usize,
    opps: &[V26b123Opp],
    map: &[u8; V26B123_PERF_STATES],
    sram_min_mv: u32,
    replicate_first_lane: bool,
) -> Result {
    let first_opp = opps.get(usize::from(map[0])).ok_or(EINVAL)?;
    if first_opp.cells < 2 || first_opp.cells > V26B123_PERF_LANES {
        return Err(EINVAL);
    }
    put_u32(hw_buf, base, 10);
    for (state_idx, &opp_idx) in map.iter().enumerate() {
        let opp = opps.get(usize::from(opp_idx)).ok_or(EINVAL)?;
        if opp.cells == 0 || opp.cells > V26B123_PERF_LANES {
            return Err(EINVAL);
        }
        let freq_mhz = u32::try_from(opp.freq_hz / 1_000_000).map_err(|_| EINVAL)?;
        put_u32(hw_buf, base + 0x04 + state_idx * 4, freq_mhz);
        for lane in 0..opp.cells {
            let core_mv = opp.volt_uv[lane] / 1000;
            let sram_mv = core_mv.max(sram_min_mv);
            let lane_idx = state_idx * V26B123_PERF_LANES + lane;
            put_u32(hw_buf, base + 0x44 + lane_idx * 4, core_mv);
            put_u32(hw_buf, base + 0x444 + lane_idx * 4, sram_mv);
        }
        if replicate_first_lane {
            let core_mv0 = opp.volt_uv[0] / 1000;
            let sram_mv0 = core_mv0.max(sram_min_mv);
            for lane in first_opp.cells.max(1)..V26B123_PERF_LANES {
                let lane_idx = state_idx * V26B123_PERF_LANES + lane;
                put_u32(hw_buf, base + 0x44 + lane_idx * 4, core_mv0);
                put_u32(hw_buf, base + 0x444 + lane_idx * 4, sram_mv0);
            }
        }
    }
    Ok(())
}

fn fill_aux_perf_table(
    hw_buf: &mut [u8],
    base: usize,
    opps: &[V26b123Opp],
    sram_min_mv: u32,
) -> Result {
    if !(2..=V26B123_AUX_PERF_STATES).contains(&opps.len()) {
        return Err(EINVAL);
    }
    let max_state = (opps.len() as u32) - 1;
    put_u32(hw_buf, base, max_state);
    put_u32(hw_buf, base + 0x04, max_state);
    for (index, opp) in opps.iter().enumerate() {
        if opp.cells != 1 {
            return Err(EINVAL);
        }
        let freq_mhz = u32::try_from(opp.freq_hz / 1_000_000).map_err(|_| EINVAL)?;
        let mv = opp.volt_uv[0] / 1000;
        let sram_mv = mv.max(sram_min_mv);
        put_u32(hw_buf, base + 0x08 + index * 4, freq_mhz);
        put_u32(hw_buf, base + 0x48 + index * 8, mv);
        put_u32(hw_buf, base + 0xc8 + index * 8, sram_mv);
    }
    Ok(())
}

/// Populate the `0x2850`-byte `v26b123` HardwareData directly into `hw_buf` without allocating
/// any large struct on the stack.
///
/// The register table range `0x640..0xfa0` is owned by [`populate_v26b123_register_table`] and
/// preserved untouched here, so either function may be called first.
pub(crate) fn populate_v26b123_hwdata(hw_buf: &mut [u8], args: &V26b123HwDataArgs<'_>) -> Result {
    if hw_buf.len() < V26B123_HWDATA_SIZE
        || args.gptbat_size != GPTBAT_SIZE
        || args.gptbat_va == 0
        || args.qos_va == 0
        || args.auxiliary_va == 0
    {
        return Err(EINVAL);
    }

    let regmap_end = V26B123_REGISTER_MAP_OFF + V26B123_REGISTER_MAP_SIZE;
    hw_buf[..V26B123_REGISTER_MAP_OFF].fill(0);
    hw_buf[regmap_end..V26B123_HWDATA_SIZE].fill(0);

    /* Band 0 (0x0000..0x0640, delta +0x000): aperture & timestamp bounds */
    put_u64(hw_buf, 0x00, 0x6f_0000_0000);
    put_u64(hw_buf, 0x08, 0xffc0_0000);
    put_u64(hw_buf, 0x10, 0x10_0000_0000);
    put_u64(hw_buf, 0x18, 0x10_0000_0000);
    put_u64(hw_buf, 0x20, 0x2ff_ffff_8000);
    put_u64(hw_buf, 0x28, V26B123_TIMESTAMP_WINDOW_VA);

    /* Inserted GPTBAT resource (+0xfa0..+0xfb0) */
    put_u64(hw_buf, 0x0fa0, args.gptbat_va);
    put_u32(hw_buf, 0x0fa8, args.gptbat_size);

    /* Band 1 (legacy 0x0e90..0x0ebc -> 0x0fb0..0x0fdc, delta +0x120) */
    put_u32(hw_buf, 0x0fb0, args.chip_id);
    for off in [0x0fb4, 0x0fb8, 0x0fc0, 0x0fc4, 0x0fd8] {
        put_u32(hw_buf, off, 1);
    }

    /* Band 2 (legacy 0x0ec0..0x2618 -> 0x0fdc..0x2734, delta +0x11c) */
    #[rustfmt::skip]
    const BAND2_FIXED: &[(usize, u32)] = &[
        (0x0fdc, 1), (0x0fe4, 1), (0x0fec, 0x5dc0), (0x0ff0, 1), (0x0ff4, 8),
        (0x0ffc, 1), (0x1000, 1), (0x1004, 1), (0x1020, 0x1f),
        (0x1040, 0x0700_2004), (0x1044, 6), (0x1050, 1), (0x1054, 1),
        (0x1068, 0x31), (0x10a8, 0x0f), (0x10d4, 0x1c), (0x10d8, 4),
        (0x2660, 5), (0x2664, 6), (0x2668, 3), (0x266c, 7), (0x2670, 7),
        (0x2694, 1), (0x26b8, 1), (0x26bc, 1), (0x26c0, 1),
        (0x26c8, 1), (0x26cc, 1), (0x26d0, 1),
        (0x2710, 2), (0x2718, 1), (0x2730, 1),
    ];
    for &(off, val) in BAND2_FIXED {
        put_u32(hw_buf, off, val);
    }
    put_u32(hw_buf, 0x10a4, args.active_cores);
    put_u32(hw_buf, 0x10dc, args.active_cores);
    put_u32(hw_buf, 0x268c, args.active_cores);
    for ch in 0..V26B123_WORK_CHANNELS {
        put_u32(hw_buf, 0x26d8 + ch * 4, u32::MAX);
    }

    /* Performance group A (+0x10e0) and B (+0x1df4), state maps, and aux CS/AFR tables */
    let cal = args.cal;
    fill_perf_group(
        hw_buf,
        0x10e0,
        args.opps,
        &cal.states_a,
        cal.sram_min_mv,
        args.perf_a_replicate_lanes,
    )?;
    fill_perf_group(
        hw_buf,
        0x1df4,
        args.opps,
        &cal.states_b,
        cal.sram_min_mv,
        false,
    )?;

    for index in 0..V26B123_PERF_STATES {
        let opp_b = args
            .opps
            .get(usize::from(cal.states_b[index]))
            .ok_or(EINVAL)?;
        let freq_b_mhz = u32::try_from(opp_b.freq_hz / 1_000_000).map_err(|_| EINVAL)?;
        put_u32(hw_buf, 0x1924 + index * 4, freq_b_mhz);
        put_u32(hw_buf, 0x1964 + index * 4, 0x3f82_8f5c);
        put_u32(hw_buf, 0x1ae4 + index * 4, u32::from(cal.states_a[index]));
        put_u32(hw_buf, 0x1b24 + index * 4, u32::from(cal.states_b[index]));
    }

    if let Some(cs_opps) = args.cs_opps {
        fill_aux_perf_table(hw_buf, 0x1b64, cs_opps, cal.sram_min_mv)?;
    }
    fill_aux_perf_table(hw_buf, 0x1cac, args.afr_opps, cal.sram_min_mv)?;

    /* Band 3 (legacy 0x2618..0x26c0 -> 0x2738..0x27e0, delta +0x120) */
    put_u32(hw_buf, 0x273c, 0x100);
    for (idx, (ring_off, ring_id)) in [(0x2740usize, 0u32), (0x2780usize, 2u32)]
        .into_iter()
        .enumerate()
    {
        put_u64(hw_buf, ring_off, args.completion_low[idx]);
        put_u64(hw_buf, ring_off + 0x08, args.completion_high[idx]);
        put_u32(hw_buf, ring_off + 0x10, COMPLETION_RING_ENTRIES);
        put_u32(hw_buf, ring_off + 0x14, COMPLETION_RING_ENTRY_SIZE);
        put_u32(hw_buf, ring_off + 0x18, ring_id);
        put_u32(hw_buf, ring_off + 0x1c, 0);
    }
    put_u64(hw_buf, 0x27d8, args.qos_va);

    /* Inserted auxiliary pointer (+0x27e0) */
    put_u64(hw_buf, 0x27e0, args.auxiliary_va);

    /* Band 4 (legacy 0x26c0..0x2728 -> 0x27e8..0x2850, delta +0x128) */
    put_u32(hw_buf, 0x27e8, 1);
    put_u32(hw_buf, 0x27ec, 1);
    put_u32(hw_buf, 0x281c, 1);

    /* Optional legacy 25G83 hw_data_words overlay routed through band relocation */
    for &(legacy_off, val, repeat) in args.legacy_hw_overlay {
        for i in 0..repeat {
            let src = legacy_off.checked_add(i * 4).ok_or(EINVAL)?;
            if src >= 0x3db4 {
                return Err(EINVAL);
            }
            if let Some(dst_off) = v26b123_hwdata_reloc(src) {
                put_u32(hw_buf, dst_off, val);
            }
        }
    }

    /* Native 26B123 startup policy words (v26b123.rs:390-401) */
    for &(off, val) in &[
        (0x1044usize, 12u32),
        (0x10c8, 0),
        (0x10d4, 20),
        (0x271c, 150),
        (0x272c, 0),
        (0x2734, 1),
        (0x2844, 0x10000),
        (0x2848, 0x10000),
    ] {
        put_u32(hw_buf, off, val);
    }

    /* Re-assert completion pointers, QoS VA, auxiliary VA after any legacy overlay */
    for (idx, ring_off) in [0x2740usize, 0x2780usize].into_iter().enumerate() {
        put_u64(hw_buf, ring_off, args.completion_low[idx]);
        put_u64(hw_buf, ring_off + 0x08, args.completion_high[idx]);
    }
    put_u64(hw_buf, 0x27d8, args.qos_va);
    put_u64(hw_buf, 0x27e0, args.auxiliary_va);

    /* IEEE-754 f32 relative-performance ladders at +0x19e4 / +0x1a24 */
    let (rel_a, rel_b) = match args.relative_words {
        Some(words) => words,
        None => (
            cal.relative_a.map(u32_to_f32_bits),
            cal.relative_b.map(u32_to_f32_bits),
        ),
    };
    for index in 0..V26B123_PERF_STATES {
        put_u32(hw_buf, 0x19e4 + index * 4, rel_a[index]);
        put_u32(hw_buf, 0x1a24 + index * 4, rel_b[index]);
    }

    /* SoC-specific 26B123 overrides (e.g. T6040 `(0x10d4, 19)`) */
    apply_override_words(hw_buf, V26B123_HWDATA_SIZE, args.overrides)
}

/* =========================================================================
 * 3. PowerConfig Builder (`0x6c48` bytes, written directly in-place)
 * ========================================================================= */

/// Inputs for [`populate_v26b123_power_config`].
pub(crate) struct V26b123PowerConfigArgs<'a> {
    pub(crate) config_va: u64,
    pub(crate) aon_va: u64,
    pub(crate) startup_word: u32,
    pub(crate) max_power_mw: u32,
    pub(crate) leakage: &'a [u32; 56],
    /// Optional legacy 25G83 `power_config_words` overlay (`&[]` on T6040).
    pub(crate) legacy_power_overlay: &'a [(usize, u32, usize)],
}

/// Relocate a 4-byte legacy `PowerConfig25G83` offset into `v26b123::PowerConfig` (`0x6c48` bytes).
#[inline]
const fn v26b123_power_reloc(old_off: usize) -> Option<usize> {
    if old_off >= 0x0004 && old_off + 4 <= 0x009c {
        Some(old_off)
    } else if old_off >= 0x00a0 && old_off + 4 <= 0x00ec {
        Some(old_off + 0x010)
    } else if old_off >= 0x0924 && old_off + 4 <= 0x2878 {
        Some(old_off + 0x010)
    } else if old_off >= 0x2878 && old_off + 4 <= 0x2c88 {
        Some(old_off + 0x028)
    } else if old_off >= 0x2d00 && old_off + 4 <= 0x3140 {
        Some(old_off + 0x020)
    } else if old_off >= 0x3b50 && old_off + 4 <= 0x62c4 {
        Some(old_off + 0x048)
    } else if old_off >= 0x6320 && old_off + 4 <= 0x63c8 {
        Some(old_off + 0x028)
    } else if old_off >= 0x642c && old_off + 4 <= 0x650c {
        Some(old_off + 0x6a8)
    } else {
        None
    }
}

/// Complete `v25g83::POWER_CONFIG_WORDS` table (`v25g83.rs:457-616`), relocated on the fly.
#[rustfmt::skip]
static V25G83_POWER_CONFIG_WORDS: &[(usize, u32, usize)] = &[
    (0x0004, POWER_PERIOD_CLOCKS, 2),
    (0x0010, 0x4, 1),
    (0x0014, 0x3f80_0000, 1),
    (0x002c, 0x1, 2),
    (0x0040, 0x64, 1),
    (0x0044, 0x1, 1),
    (0x0048, 0x3e8, 1),
    (0x0050, 0x64, 1),
    (0x0060, 0x4, 1),
    (0x0064, 0x3f80_0000, 1),
    (0x006c, 0x1, 2),
    (0x0080, 0x64, 1),
    (0x0084, 0x1, 1),
    (0x0088, 0x3e8, 1),
    (0x0090, 0x64, 1),
    (0x00c0, 0x3f82_8f5c, 11),
    (0x09b8, 0x271, 1),
    (0x09c4, 0x3f7f_2e9f, 1),
    (0x09cc, 0x3b51_6154, 1),
    (0x09d4, 0x3ca5_9586, 1),
    (0x09e4, 0x40a9_0fdb, 1),
    (0x09f0, 0x64, 1),
    (0x09f4, 0x3e8, 2),
    (0x0a38, 0x3e8, 1),
    (0x0a70, 0x8, 1),
    (0x0a7c, 0x3f00_0000, 1),
    (0x0a84, 0x3f00_0000, 1),
    (0x0a8c, 0x3e3b_d7b3, 1),
    (0x0a98, 0x4780_0000, 1),
    (0x0a9c, 0x3ecf_2e49, 1),
    (0x0aa8, 0x64, 1),
    (0x0aac, 0x3e8, 1),
    (0x0ac8, 0x10, 1),
    (0x0ad0, 0x5dc00, 1),
    (0x0b28, 0x50, 1),
    (0x0b30, 0x55, 1),
    (0x0b34, 0x32, 1),
    (0x0b38, 0x6, 1),
    (0x0b40, 0x6, 1),
    (0x0b44, 0x1, 1),
    (0x0b4c, 0x3f4c_cccd, 1),
    (0x0b50, 0x3f7e_b852, 1),
    (0x0b54, 0x3e4c_cccd, 1),
    (0x0b58, 0x3ba3_d70a, 1),
    (0x0b5c, 0x3f64_c986, 2),
    (0x0b68, 0x42be_0000, 1),
    (0x0b6c, 0x403e_a7f0, 2),
    (0x0b74, 0x4117_9436, 1),
    (0x0b78, 0x64, 1),
    (0x0b7c, 0x3e8, 1),
    (0x0b80, 0x64, 1),
    (0x0b8c, 0x50, 1),
    (0x0bc0, 0x64, 1),
    (0x1bec, 0xff00_0000, 1),
    (0x1bf0, 0xff7f_ff7f, 255),
    (0x1fec, 0x007f_ff7f, 1),
    (0x21f0, 0x4780_0000, 1),
    (0x21f4, 0x42c8_0000, 1),
    (0x21f8, 0x447a_0000, 1),
    (0x21fc, 0x62a, 1),
    (0x2210, 0x64, 1),
    (0x2218, 0x42c8_0000, 1),
    (0x221c, 0x3e8, 1),
    (0x2224, 0x3f4c_cccd, 1),
    (0x2228, 0x3e4c_cccd, 1),
    (0x2268, POWER_TEMP_SENSOR_MASK, 1),
    (0x2270, 0x1f40, 1),
    (0x2278, 0x4, 1),
    (0x228c, 0x3f80_0000, 1),
    (0x2294, 0x414e_eeee, 1),
    (0x22a0, 0x4780_0000, 1),
    (0x22a4, 0x4214_0000, 1),
    (0x22b0, 0x64, 1),
    (0x22b4, 0x3e8, 2),
    (0x22c4, 0x2af8, 1),
    (0x22f8, 0x3e8, 1),
    (0x2728, 0xb852_0000, 1),
    (0x272c, 0x3f7e, 1),
    (0x2730, 0xd70a_0000, 1),
    (0x2734, 0x3ba3, 1),
    (0x273c, 0x43c8, 1),
    (0x2748, 0x4780, 1),
    (0x274c, 0x42c8, 1),
    (0x2754, 0x0384_bac8, 1),
    (0x2758, 0x03e8_0000, 2),
    (0x2764, 0x8000_0000, 1),
    (0x2768, 0x26ac_453b, 1),
    (0x279c, 0x03e8_0000, 1),
    (0x27b8, 0x00c8_0000, 1),
    (0x2870, 0x3e8, 1),
    (0x28c0, 0x1, 1),
    (0x28e0, 0x3f80_0000, 1),
    (0x28e4, 0x4, 1),
    (0x28e8, 0x8, 1),
    (0x28ec, 0x2ee00, 1),
    (0x29bc, 0x7c, 1),
    (0x29c8, 0x3f77_bdef, 1),
    (0x29d0, 0x3d04_2108, 1),
    (0x29d8, 0x3d25_bea1, 1),
    (0x29e4, 0x4780_0000, 1),
    (0x29e8, 0x3f4f_2e49, 1),
    (0x29f4, 0x28, 1),
    (0x29f8, 0x3e8, 2),
    (0x2a14, 0xf8, 1),
    (0x2a1c, 0x5ad200, 1),
    (0x2a3c, 0x3e8, 1),
    (0x2b4c, 0x32, 1),
    (0x2b50, 0x1, 1),
    (0x2b58, 0x3f63_8e39, 1),
    (0x2b5c, 0x3f2a_aaab, 1),
    (0x2b60, 0x3de3_8e39, 1),
    (0x2b64, 0x3eaa_aaab, 1),
    (0x2b68, 0xbecc_cccd, 2),
    (0x2b74, 0x4780_0000, 1),
    (0x2b78, 0xc0a0_0000, 2),
    (0x2b84, 0x64, 1),
    (0x2b88, 0x3e8, 1),
    (0x2b8c, 0x64, 1),
    (0x2b94, 0x45fa_0000, 1),
    (0x2b98, 0x578, 1),
    (0x2ba4, 0x48, 1),
    (0x2ba8, 0x18, 1),
    (0x2bac, 0x1a5e00, 1),
    (0x2bb4, 0x8ca00, 1),
    (0x2bc0, 0x4780_0000, 1),
    (0x2be8, 0x1f40, 1),
    (0x2bec, 0x4, 1),
    (0x2bf0, 0x9c4, 1),
    (0x2bf4, 0x258, 1),
    (0x2bf8, 0x2, 1),
    (0x2bfc, 0x4, 1),
    (0x2c00, 0x32, 1),
    (0x2c30, 0x4780_0000, 1),
    (0x2c40, 0x64, 1),
    (0x2c44, 0x3e8, 1),
    (0x2e2c, 0x4, 1),
    (0x2e38, 0x3f78_0000, 1),
    (0x2e40, 0x3d00_0000, 1),
    (0x2e48, 0x40a0_0000, 1),
    (0x2e54, 0x4780_0000, 1),
    (0x2e58, 0x4170_0000, 1),
    (0x2e64, 0x384, 1),
    (0x2e68, 0x3e8, 2),
    (0x2e78, 0x3e8, 1),
    (0x2eac, 0x3e8, 1),
    (0x2eec, 0x64, 1),
    (0x2f08, POWER_TEMP_SENSOR_MASK, 1),
    (0x2f10, 0x7d, 1),
    (0x2f14, 0x1, 1),
    (0x3b58, POWER_TEMP_SENSOR_MASK, 1),
    (0x3b60, 0x1, 1),
    (0x5b64, 0x40a0_0000, 1),
    (0x6320, u32::from_be_bytes(*b"g0TR"), 1),
    (0x6324, u32::from_be_bytes(*b"g1TR"), 1),
    (0x6360, 0x3, 1),
    (0x6368, u32::from_be_bytes(*b"r0TR"), 1),
    (0x6370, 0x1, 1),
    (0x6420, 0x1, 1),
];

/// Populate the `0x6c48`-byte `v26b123` PowerConfig directly into `dst` without allocating any
/// large intermediate struct on the stack.
pub(crate) fn populate_v26b123_power_config(
    dst: &mut [u8],
    args: &V26b123PowerConfigArgs<'_>,
) -> Result {
    if dst.len() < V26B123_POWER_CONFIG_SIZE
        || args.config_va == 0
        || args.aon_va == 0
        || args.max_power_mw == 0
    {
        return Err(EINVAL);
    }
    let status_va = args.config_va.checked_add(0x80).ok_or(EINVAL)?;

    /* Validate optional legacy overlay cannot overwrite the derived power-scale slope. */
    for &(legacy_off, _, repeat) in args.legacy_power_overlay {
        let span = repeat.checked_mul(4).ok_or(EINVAL)?;
        let end = legacy_off.checked_add(span).ok_or(EINVAL)?;
        if end > 0x6510 || (legacy_off <= POWER_SCALE_LEGACY_OFF && POWER_SCALE_LEGACY_OFF < end) {
            return Err(EINVAL);
        }
    }

    dst[..V26B123_POWER_CONFIG_SIZE].fill(0);

    /* Base v25g83 power table relocated directly into v26b123 bands */
    for &(legacy_off, val, repeat) in V25G83_POWER_CONFIG_WORDS {
        for i in 0..repeat {
            if let Some(dst_off) = v26b123_power_reloc(legacy_off + i * 4) {
                put_u32(dst, dst_off, val);
            }
        }
    }

    /* Per-chip leakage coefficients (legacy 0x642c..0x650c -> 0x6ad4..0x6bb4) */
    for (idx, &word) in args.leakage.iter().enumerate() {
        if let Some(dst_off) = v26b123_power_reloc(POWER_LEAKAGE_LEGACY_OFF + idx * 4) {
            put_u32(dst, dst_off, word);
        }
    }

    /* Calibrated power ceiling (integer mW, f32 mW, and -1000.0 / max_power_mw slope) */
    for legacy_off in [0xa04usize, 0xabc, 0x28c8, 0x28cc, 0x28d0, 0x2a08] {
        if let Some(dst_off) = v26b123_power_reloc(legacy_off) {
            put_u32(dst, dst_off, args.max_power_mw);
        }
    }
    let power_bits = u32_to_f32_bits(args.max_power_mw);
    for legacy_off in [0x9e0usize, 0x2a04] {
        if let Some(dst_off) = v26b123_power_reloc(legacy_off) {
            put_u32(dst, dst_off, power_bits);
        }
    }
    let neg_inv_kw = neg_1000_div_u32_f32_bits(args.max_power_mw);
    if let Some(dst_off) = v26b123_power_reloc(POWER_SCALE_LEGACY_OFF) {
        put_u32(dst, dst_off, neg_inv_kw);
    }

    /* Optional legacy chip overlay (relocated on the fly) */
    for &(legacy_off, val, repeat) in args.legacy_power_overlay {
        for i in 0..repeat {
            if let Some(dst_off) = v26b123_power_reloc(legacy_off + i * 4) {
                put_u32(dst, dst_off, val);
            }
        }
    }

    /* Zero ranges cleared on v26b123 cold-start (v26b123.rs:134-154) */
    for &(start, end) in &[
        (0x0ac8usize, 0x0accusize),
        (0x0ad0, 0x0ad4),
        (0x0af0, 0x0b34),
        (0x0b3c, 0x0b40),
        (0x0b98, 0x0b9c),
        (0x0ba0, 0x0ba4),
        (0x0bd8, 0x0be8),
        (0x2274, 0x2278),
        (0x22d8, 0x22dc),
        (0x2878, 0x287c),
        (0x2884, 0x2888),
        (0x2900, 0x2904),
        (0x2a34, 0x2a38),
        (0x2a54, 0x2a58),
        (0x2a6c, 0x2b70),
        (0x2bc4, 0x2bc8),
        (0x2bec, 0x2bf8),
    ] {
        dst[start..end].fill(0);
    }

    /* Native 26B123 cold-start policy words (v26b123.rs:157-172) */
    for &(off, val) in &[
        (0x0a80usize, 8u32),
        (0x0a8c, 0x3f00_0000),
        (0x0a94, 0x3f00_0000),
        (0x0ae0, 0x5dc00),
        (0x2204, 0x42c8_0000),
        (0x2220, 100),
        (0x29e4, 124),
        (0x29f0, 0x3f77_bdef),
        (0x29f8, 0x3d04_2108),
        (0x2bbc, 0x45fa_0000),
        (0x2c10, 8000),
        (0x2f0c, 0x42c8_0000),
    ] {
        put_u32(dst, off, val);
    }

    /* Copy legacy 0x9e0 (relocated to 0x9f0) into 0x2a2c (v26b123.rs:173) */
    dst.copy_within(0x09f0..0x09f4, 0x2a2c);

    /* Enable flags (v26b123.rs:174-176) */
    for off in [0x0044usize, 0x009c, 0x00a0, 0x00a4, 0x00a8, 0x2f34, 0x6ac8] {
        put_u32(dst, off, 1);
    }

    /* Pointers & startup entropy word (v26b123.rs:177-179) */
    put_u64(dst, 0x3b98, status_va);
    put_u64(dst, 0x6340, args.aon_va);
    put_u32(dst, 0x6a7c, args.startup_word);
    Ok(())
}

/* =========================================================================
 * 4. PowerState Builder (`0x6d8` bytes)
 * ========================================================================= */

/// Populate the `0x6d8`-byte `v26b123` PowerState directly into `dst`, applying `overrides`
/// (e.g. [`T6040_POWER_STATE_OVERRIDES`]).
pub(crate) fn populate_v26b123_power_state(
    dst: &mut [u8],
    max_power_mw: u32,
    overrides: &[(usize, u32)],
) -> Result {
    if dst.len() < V26B123_POWER_STATE_SIZE {
        return Err(EINVAL);
    }
    dst[..V26B123_POWER_STATE_SIZE].fill(0);
    for &(off, val) in &[
        (0x010usize, 31u32),
        (0x014, 0x3cf5_c290),
        (0x018, 0x3f19_999a),
        (0x01c, 40),
        (0x020, 1),
        (0x0c8, 11000),
        (0x0cc, 8000),
        (0x0d8, 0x4208_0000),
        (0x0dc, 0x40ba_aaaa),
        (0x0f0, 9900),
        (0x0f4, 200),
        (0x108, 0x42c8_0000),
        (0x10c, 0x43c8_0000),
        (0x110, 200),
        (0x128, 1),
        (0x12c, max_power_mw),
        (0x130, 0x3e99_999a),
        (0x134, 0x3e0b_4396),
        (0x624, 0x4170_0000),
        (0x628, 0x40a0_0000),
        (0x62c, 32),
        (0x630, 1000),
        (0x640, 900),
    ] {
        put_u32(dst, off, val);
    }
    apply_override_words(dst, V26B123_POWER_STATE_SIZE, overrides)
}

/* =========================================================================
 * 5. Region C Builder (`0x1000` bytes, +4 shift after `+0x38`)
 * ========================================================================= */

/// Populate the `0x1000`-byte `v26b123` Region C prefix directly into `dst`.
///
/// Fields after `+0x38` shift by +4 bytes, `+0x38` receives `1`, `+0x9dc` receives `50`, and
/// `+0xe0c` receives `250`.
pub(crate) fn populate_v26b123_region_c(
    dst: &mut [u8],
    cfg: &V26b123RegionCConfig,
    max_power_mw: u32,
) -> Result {
    if dst.len() < V26B123_REGION_C_SIZE {
        return Err(EINVAL);
    }
    dst[..V26B123_REGION_C_SIZE].fill(0);

    /* Prefix before +0x38 (unshifted) */
    put_u32(dst, 0x0024, 0xbb8);
    put_u32(dst, 0x0030, 1); /* idle_power_off */
    put_u32(dst, 0x0034, 1);

    /* Inserted word at +0x38 */
    put_u32(dst, 0x0038, 1);

    /* Shifted (+4) Region C fields */
    put_u32(dst, 0x0040, 0x78);
    put_u16(dst, 0x0058, cfg.unk_54);
    put_u16(dst, 0x005a, 0x28);
    put_u16(dst, 0x005c, 0xffff);
    put_u32(dst, 0x0062, 1);
    put_u32(dst, 0x0066, 1);
    put_u32(dst, 0x006a, 3);
    dst[0x006e] = 1; /* context_switch_timer_multiplier */

    for (i, &val) in cfg.unk_78.iter().enumerate() {
        put_u32(dst, 0x007c + i * 4, val);
    }
    put_u32(dst, 0x0088, max_power_mw);
    put_u32(dst, 0x008c, 0x3e8);
    put_u32(dst, 0x0090, 0x3e8);
    put_u32(dst, 0x009c, 0x3e8);
    put_u32(dst, 0x00a0, cfg.unk_9c);
    put_u32(dst, 0x00a4, cfg.unk_a0);

    put_u32(dst, 0x07c8, cfg.unk_7c4);
    put_u32(dst, 0x07cc, 0x3f80_0000);
    put_u32(dst, 0x07d0, 0x3f4c_cccd);
    put_u32(dst, 0x07d4, 0x3e4c_cccd);
    put_u32(dst, 0x07d8, 0x3f66_6666);
    put_u32(dst, 0x07dc, 0x3dcc_cccd);
    put_u32(dst, 0x07e0, 0x3e80_0000);
    put_u32(dst, 0x07e4, 0x3f19_999a);
    put_u32(dst, 0x07e8, 0x3f66_6666);
    put_u32(dst, 0x07ec, 6);
    put_u32(dst, 0x07f0, 1);
    put_u32(dst, 0x07f4, 1);
    put_u32(dst, 0x07f8, 0x64);
    put_u32(dst, 0x07fc, 0x64);

    put_u32(dst, 0x099c, 0x28);
    put_u32(dst, 0x09a0, 0x0a);
    put_u32(dst, 0x09a4, 0xfa);
    put_u32(dst, 0x09a8, 1);
    put_u32(dst, 0x09bc, 2);
    put_u32(dst, 0x09c0, 40); /* idle_power_off_delay */
    put_u32(dst, 0x09c4, 5);
    put_u32(dst, 0x09cc, 0x28);
    put_u32(dst, 0x09d0, 50); /* compute_watchdog */
    put_u32(dst, 0x09d4, 1);

    /* Cold-start policy word in previously reserved field */
    put_u32(dst, 0x09dc, 50);

    for (i, &val) in cfg.unk_9e0.iter().enumerate() {
        put_u32(dst, 0x09e4 + i * 4, val);
    }

    /* Second cold-start policy word in previously reserved field */
    put_u32(dst, 0x0e0c, 250);

    put_u32(dst, 0x0e21, 1);
    put_u32(dst, 0x0e3d, 3);
    put_u32(dst, 0x0e41, 1);
    Ok(())
}

/* =========================================================================
 * 6. AON Sensor Table Builder (`0xe4` bytes)
 * ========================================================================= */

/// Populate the `0xe4`-byte (19 x 12-byte rows) `v26b123` AON sensor table directly into `dst`.
pub(crate) fn populate_v26b123_aon_table(dst: &mut [u8], sensors: &[V26b123AonSensor]) -> Result {
    if dst.len() < V26B123_AON_TABLE_SIZE || sensors.len() > V26B123_AON_MAX_ROWS {
        return Err(EINVAL);
    }
    dst[..V26B123_AON_TABLE_SIZE].fill(0);
    for (index, sensor) in sensors.iter().enumerate() {
        if sensor.key == [0; 4] || sensors[..index].iter().any(|row| row.key == sensor.key) {
            return Err(EINVAL);
        }
        let off = index * 12;
        put_u32(dst, off, u32::from_be_bytes(sensor.key));
        put_u32(dst, off + 4, sensor.selector);
        put_u32(dst, off + 8, sensor.config);
    }
    Ok(())
}

/* =========================================================================
 * 7. MainConfig Builder (`0x4c0` bytes at `bundle + 0x1e5c0`)
 * ========================================================================= */

/// Inputs for [`populate_v26b123_main_config`].
pub(crate) struct V26b123MainConfigArgs {
    /// Separate `v26b123` HardwareData GPU VA.
    pub(crate) hw_data_va: u64,
    /// MainConfig GPU VA (`bundle_va + MAIN_CONFIG_OFF`).
    pub(crate) main_config_va: u64,
    /// State-grid GPU VA (`priv_cluster_va`).
    pub(crate) state_grid_va: u64,
    /// Status A GPU VA (`priv_cluster_va + STATUS_A_OFF`).
    pub(crate) status_a_va: u64,
    /// Work-rings array GPU VA (`bundle_va + WORK_RINGS_OFF`).
    pub(crate) work_rings_va: u64,
    /// Five separately allocated view pages.
    pub(crate) view_va: [u64; 5],
    /// Firmware-area GPU VAs (equal pair on `26B123`).
    pub(crate) firmware_area_va: [u64; 2],
    /// Zeroed page VA.
    pub(crate) zero_page_va: u64,
    /// Context-0 low alias of parameter-buffer descriptors.
    pub(crate) pb_descriptors_low_va: u64,
    /// Firmware VA of parameter-buffer descriptors.
    pub(crate) pb_descriptors_va: u64,
    /// Context-0 low alias of page-pool descriptors.
    pub(crate) page_pool_descriptors_low_va: u64,
    /// Firmware VA of page-pool descriptors.
    pub(crate) page_pool_descriptors_va: u64,
    /// Separate `v26b123` PowerConfig GPU VA (written at unaligned `+0x481`).
    pub(crate) power_config_va: u64,
}

fn put_channel(dst: &mut [u8], ch: usize, words: [u64; 4]) {
    let off = 0x020 + ch * 0x20;
    put_u64(dst, off, words[0]);
    put_u64(dst, off + 0x08, words[1]);
    put_u64(dst, off + 0x10, words[2]);
    put_u64(dst, off + 0x18, words[3]);
}

/// Populate the `0x4c0`-byte `v26b123` merged-role MainConfig directly into `dst`.
pub(crate) fn populate_v26b123_main_config(dst: &mut [u8], args: &V26b123MainConfigArgs) -> Result {
    if dst.len() < MAIN_CONFIG_SIZE {
        return Err(EINVAL);
    }
    dst[..MAIN_CONFIG_SIZE].fill(0);

    put_u64(dst, 0x000, args.hw_data_va);
    put_u64(dst, 0x008, args.firmware_area_va[0]);
    put_u64(dst, 0x010, args.firmware_area_va[1]);

    /* 12 work channels (TA, 3D, Compute x 4 priorities) */
    for ch in 0..V26B123_WORK_CHANNELS {
        let state_va = args
            .state_grid_va
            .checked_add(v26b123_work_state_offset(ch) as u64)
            .ok_or(EINVAL)?;
        let ring_va = args
            .work_rings_va
            .checked_add(v26b123_work_ring_rel_offset(ch) as u64)
            .ok_or(EINVAL)?;
        put_channel(
            dst,
            ch,
            [
                state_va,
                state_va.checked_add(0x10).ok_or(EINVAL)?,
                state_va.checked_add(0x20).ok_or(EINVAL)?,
                ring_va,
            ],
        );
    }

    /* Channel 12: device-control ring directly after MainConfig (+0x4c0) */
    let ctrl_state_va = args
        .state_grid_va
        .checked_add(V26B123_CONTROL_STATE_OFF as u64)
        .ok_or(EINVAL)?;
    let ctrl_ring_va = args
        .main_config_va
        .checked_add(MAIN_CONFIG_SIZE as u64)
        .ok_or(EINVAL)?;
    put_channel(
        dst,
        12,
        [
            ctrl_state_va,
            ctrl_state_va.checked_add(0x10).ok_or(EINVAL)?,
            ctrl_state_va.checked_add(0x20).ok_or(EINVAL)?,
            ctrl_ring_va,
        ],
    );

    /* Channels 13..15: event/log, trace/stats, and auxiliary status pointer */
    let sa = args.status_a_va;
    put_channel(
        dst,
        13,
        [
            sa.checked_add(STATUS_EVENT_STATE).ok_or(EINVAL)?,
            sa.checked_add(STATUS_EVENT_RING).ok_or(EINVAL)?,
            sa.checked_add(STATUS_LOG_STATE).ok_or(EINVAL)?,
            sa.checked_add(STATUS_LOG_RING).ok_or(EINVAL)?,
        ],
    );
    put_channel(
        dst,
        14,
        [
            sa.checked_add(STATUS_TRACE_STATE).ok_or(EINVAL)?,
            sa.checked_add(STATUS_TRACE_RING).ok_or(EINVAL)?,
            sa.checked_add(STATUS_STATS_STATE).ok_or(EINVAL)?,
            sa.checked_add(STATUS_STATS_RING).ok_or(EINVAL)?,
        ],
    );
    put_channel(
        dst,
        15,
        [sa.checked_add(STATUS_UNK_2D2C0).ok_or(EINVAL)?, 0, 0, 0],
    );

    /* Five views (+0x254..+0x27c, unaligned 4 mod 8) */
    for (i, &va) in args.view_va.iter().enumerate() {
        put_u64(dst, 0x254 + i * 8, va);
    }

    /* Zero page & parameter-buffer / page-pool descriptor pointers */
    put_u64(dst, 0x2d0, args.zero_page_va);
    put_u64(dst, 0x2d8, args.pb_descriptors_low_va);
    put_u64(dst, 0x2e0, args.pb_descriptors_va);
    put_u64(dst, 0x2e8, args.page_pool_descriptors_low_va);
    put_u64(dst, 0x2f0, args.page_pool_descriptors_va);

    /* Merged-role control words: unk_300=4, unk_32c=0, unk_344=0, unk_3e0=0xff */
    put_u32(dst, 0x300, 4);
    put_u32(dst, 0x32c, 0);
    put_u32(dst, 0x344, 0);
    put_u32(dst, 0x3e0, 0xff);

    /* 26B123 unaligned PowerConfig VA at +0x481 (legacy +0x471 stays zero) */
    put_u64(dst, 0x481, args.power_config_va);
    Ok(())
}

/* =========================================================================
 * 8. Merged Root Builder (`0xc8` bytes)
 * ========================================================================= */

/// Inputs for [`populate_v26b123_merged_root`].
pub(crate) struct V26b123MergedRootArgs {
    pub(crate) region_a_va: u64,
    pub(crate) main_config_va: u64,
    pub(crate) region_c_va: u64,
    pub(crate) status_a_va: u64,
    pub(crate) status_b_va: u64,
    pub(crate) power_state_va: u64,
    pub(crate) config_va: u64,
    pub(crate) uat_ias: u32,
    pub(crate) uat_oas: u32,
}

/// Populate the `0xc8`-byte `v26b123` merged root (`version = 0x0c8b_6339_8398_04c0`, `role = 0`)
/// directly into `dst`.
pub(crate) fn populate_v26b123_merged_root(dst: &mut [u8], args: &V26b123MergedRootArgs) -> Result {
    if dst.len() < V26B123_MERGED_ROOT_SIZE
        || !(37..=48).contains(&args.uat_ias)
        || !(15..=48).contains(&args.uat_oas)
    {
        return Err(EINVAL);
    }
    dst[..V26B123_MERGED_ROOT_SIZE].fill(0);

    let bits_per_level: u32 = PAGE_SHIFT - 3;
    let pa_mask: u64 = ((1u64 << args.uat_oas) - 1) & !((PAGE_SIZE as u64) - 1);

    put_u64(dst, 0x00, ROOT_VER_V26B123_HAL200);
    put_u64(dst, 0x08, args.region_a_va);
    put_u64(dst, 0x10, 0);
    put_u64(dst, 0x18, args.main_config_va);
    put_u64(dst, 0x20, args.region_c_va);
    put_u32(dst, 0x28, 0); /* Role::Primary */
    put_u32(dst, 0x2c, 1); /* flag_2c */
    put_u16(dst, 0x30, PAGE_SIZE as u16);
    dst[0x32] = PAGE_SHIFT as u8;
    dst[0x33] = 3; /* num_levels */

    for level in 0..3u32 {
        let index_shift = PAGE_SHIFT + (2 - level) * bits_per_level;
        let index_bits = if level == 0 {
            args.uat_ias - index_shift
        } else {
            bits_per_level
        };
        let entries = 1u64 << index_bits;
        let off = 0x34 + (level as usize) * 0x20;
        dst[off] = 8;
        dst[off + 1] = PAGE_SHIFT as u8;
        dst[off + 2] = PAGE_SHIFT as u8;
        dst[off + 3] = index_shift as u8;
        put_u16(dst, off + 0x04, entries as u16);
        put_u16(dst, off + 0x06, PAGE_SIZE as u16);
        put_u64(dst, off + 0x08, 1);
        put_u64(dst, off + 0x10, pa_mask);
        put_u64(dst, off + 0x18, (entries - 1) << index_shift);
    }

    put_u64(dst, 0xa8, args.status_a_va);
    put_u64(dst, 0xb0, args.status_b_va);
    put_u64(dst, 0xb8, args.power_state_va);
    put_u64(dst, 0xc0, args.config_va);
    Ok(())
}

/* =========================================================================
 * 9. SKSM `InitBufferManager` Command Encoder (`tag = 5`, `0x18` bytes)
 * ========================================================================= */

/// Encode the `0x18`-byte SKSM `InitBufferManager` (`tag = 5`) lead command directly into `dst`.
pub(crate) fn encode_sksm_init_buffer_manager(
    dst: &mut [u8],
    ctx_id: u32,
    pb_slot: u32,
    pb_va: u64,
    stamp_val: u32,
) -> Result {
    if dst.len() < SKSM_INIT_BUFFER_MANAGER_SIZE {
        return Err(EINVAL);
    }
    put_u32(dst, 0x00, SKSM_INIT_BUFFER_MANAGER_TAG);
    put_u32(dst, 0x04, ctx_id);
    put_u32(dst, 0x08, pb_slot);
    put_u64(dst, 0x0c, pb_va);
    put_u32(dst, 0x14, stamp_val);
    Ok(())
}

/* =========================================================================
 * Compile-Time Layout & Table Invariants
 * ========================================================================= */

const fn t6040_windows_valid() -> bool {
    let mut next = V26B123_MMIO_APERTURE + 0x20_0000;
    let mut seen = [false; V26B123_REGISTER_MAP_SLOTS];
    let mut found_gptbat = false;
    let mut i = 0;
    while i < T6040_REGISTER_WINDOWS.len() {
        let w = &T6040_REGISTER_WINDOWS[i];
        let Some(new_slot) = v26b123_register_slot(w.slot) else {
            return false;
        };
        if new_slot >= V26B123_REGISTER_MAP_SLOTS || seen[new_slot] {
            return false;
        }
        seen[new_slot] = true;
        let page_off = w.phys & ((PAGE_SIZE as u64) - 1);
        if w.va != next + page_off {
            return false;
        }
        let pages =
            (page_off + w.size as u64 + ((PAGE_SIZE as u64) - 1)) & !((PAGE_SIZE as u64) - 1);
        next += pages * w.instances as u64 + PAGE_SIZE as u64;
        if w.phys == GPTBAT_PHYS && w.size >= GPTBAT_SIZE {
            found_gptbat = true;
        }
        i += 1;
    }
    found_gptbat
}

const fn shared_slots_valid() -> bool {
    let mut i = 0;
    while i < V26B123_SHARED_SLOTS.len() {
        if V26B123_SHARED_SLOTS[i] >= V26B123_REGISTER_MAP_SLOTS {
            return false;
        }
        if i > 0 && V26B123_SHARED_SLOTS[i] <= V26B123_SHARED_SLOTS[i - 1] {
            return false;
        }
        i += 1;
    }
    true
}

const fn overrides_valid(words: &[(usize, u32)], limit: usize) -> bool {
    let mut i = 0;
    while i < words.len() {
        let off = words[i].0;
        if off % 4 != 0 || off + 4 > limit {
            return false;
        }
        i += 1;
    }
    true
}

const _: () = {
    assert!(V26B123_REGISTER_MAP_OFF + V26B123_REGISTER_MAP_SIZE == 0x0fa0);
    assert!(WORK_RINGS_OFF + V26B123_WORK_CHANNELS * WORK_RING_SIZE == MAIN_CONFIG_OFF);
    assert!(MAIN_CONFIG_OFF + MAIN_CONFIG_SIZE == DEVCTL_RING_OFF);
    assert!(DEVCTL_RING_OFF + 256 * 0x40 <= V26B123_BUNDLE_SIZE);
    assert!(STATUS_B_OFF + 0xf180 == STATUS_A_OFF);
    assert!(CONFIG_OFF + 0x80 <= V26B123_PRIV_CLUSTER_SIZE);
    assert!(V26B123_HWDATA_SIZE <= V26B123_HWDATA_ALLOC_SIZE);
    assert!(V26B123_POWER_CONFIG_SIZE <= V26B123_POWER_CONFIG_ALLOC_SIZE);
    assert!(V26B123_POWER_STATE_SIZE <= V26B123_POWER_STATE_ALLOC_SIZE);
    assert!(V26B123_AON_MAX_ROWS * 12 == V26B123_AON_TABLE_SIZE);
    assert!(t6040_windows_valid());
    assert!(shared_slots_valid());
    assert!(overrides_valid(
        &T6040_POWER_STATE_OVERRIDES,
        V26B123_POWER_STATE_SIZE
    ));
    assert!(overrides_valid(
        &T6040_HWDATA_OVERRIDES,
        V26B123_HWDATA_SIZE
    ));
    assert!(u32_to_f32_bits(0) == 0x0000_0000);
    assert!(u32_to_f32_bits(1) == 0x3f80_0000);
    assert!(u32_to_f32_bits(100) == 0x42c8_0000);
    assert!(u32_to_f32_bits(9550) == 0x4615_3800);
    assert!(neg_1000_div_u32_f32_bits(9550) == 0xbdd6_7344);
    assert!(neg_1000_div_u32_f32_bits(70_000) == 0xbc6a_0ea1);
};
