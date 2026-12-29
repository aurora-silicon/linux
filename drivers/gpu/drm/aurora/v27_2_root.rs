// SPDX-License-Identifier: GPL-2.0-only

//! Pure data-driven InitData, channel directory, HwDataB, power/thermal
//! controller, Globals, Power, Control, and FwRoot wire builders for Tier 3
//! Apple G13/G14 GPUs running firmware 27.2:
//!   - G13G: T8103 (M1)
//!   - G13X: T6000 (M1 Pro), T6001 (M1 Max), T6002 (M1 Ultra)
//!   - G14G: T8112 (M2)
//!   - G14X: T6020 (M2 Pro), T6021 (M2 Max), T6022 (M2 Ultra)
//!
//! Uses pure-integer software IEEE-754 f32 arithmetic so kernel code never
//! touches FP/NEON registers.

#![allow(dead_code)]

use kernel::prelude::*;

use crate::abi::{put_u16, put_u32, put_u64, FwRoot, FwUatLevel};
use crate::chip::{PAGE_SHIFT, PAGE_SIZE};
use crate::uat::Uat;
use crate::v27_2_abi::{self, Layout, LAYOUT_G14G, LAYOUT_G14X};
use crate::v27_2_buffer::ClusteringConfig;
use crate::v27_2_hw::{self, HwConfigV27_2, V27_2_TIMESTAMP_VA_BASE};

/// Number of channel allocations in the 27.2 channel directory (13 TX state+ring
/// pairs and 4 RX state+ring pairs).
pub(crate) const V27_2_CHANNEL_COUNT: usize = 34;
/// Byte size of the channel directory (`runtime_pointers`).
pub(crate) const V27_2_DIRECTORY_BYTES: usize = 0x4c8;
/// Byte size of the shared power record (`root.power`).
pub(crate) const V27_2_POWER_BYTES: usize = v27_2_abi::POWER_RECORD_BYTES;
/// Byte size of the G13/G14G power/thermal controller before layout relocation.
pub(crate) const V27_2_CONTROLLER_G14G_BYTES: usize = 0x6c48;
/// Number of firmware log threads.
pub(crate) const V27_2_LOG_THREADS: usize = 9;
/// Records per standard TX/RX ring.
pub(crate) const V27_2_RING_RECORDS: u32 = 256;
/// Records in the firmware trace ring.
pub(crate) const V27_2_TRACE_RECORDS: u32 = 512;
/// Byte size of one RX channel record.
pub(crate) const V27_2_RX_BYTES: usize = 0x48;
/// Byte size of one firmware log payload entry.
pub(crate) const V27_2_LOG_PAYLOAD_BYTES: usize = 0xd8;
/// Byte size of one TX submission ring entry.
pub(crate) const V27_2_SUBMISSION_BYTES: usize = 0x18;
/// Byte size of one device-control ring record.
pub(crate) const V27_2_DEVCTL_BYTES: usize = 0x40;

/// Channel indices inside the 34-entry channel directory.
pub(crate) const V27_2_CHAN_COMPUTE_PRIO2: usize = 8;
pub(crate) const V27_2_CHAN_DEVCTL: usize = 12;
pub(crate) const V27_2_CHAN_EVENT: usize = 13;
pub(crate) const V27_2_CHAN_LOG: usize = 14;
pub(crate) const V27_2_CHAN_TRACE: usize = 15;
pub(crate) const V27_2_CHAN_STATS: usize = 16;

/// Kick doorbell words for Tier 3 firmware 27.2.
pub(crate) const V27_2_MSG_TX_DOORBELL: u64 = 0x83 << 48;
pub(crate) const V27_2_MSG_FWCTL: u64 = 0x84 << 48;
pub(crate) const V27_2_DOORBELL_DEVCTL: u64 = 0x11;
pub(crate) const V27_2_COMPUTE_KICK_PRIO2: u64 = V27_2_MSG_TX_DOORBELL | (4 * 2 + 2);
pub(crate) const V27_2_DEVCTL_KICK: u64 = V27_2_MSG_FWCTL | V27_2_DOORBELL_DEVCTL;

/// Offsets of shared 13.5 power tables carried inside 27.2 Globals/Power/Controller.
pub(crate) const GLOBALS_SHARED1_OFF: usize = 0xec;
pub(crate) const GLOBALS_SHARED2_OFF: usize = 0x1b4;
pub(crate) const SHARED1_BYTES: usize = 0xa8;
pub(crate) const SHARED2_BYTES: usize = 0x510;
pub(crate) const POWER_SHARED3_OFF: usize = 0x4f0;
pub(crate) const CONTROLLER_SHARED3_OFF: usize = 0x62ac;
pub(crate) const SHARED3_BYTES: usize = 0x50;

/// Hardware block operating-point table offsets (COMMON26 layout).
pub(crate) const HW_PERF_STATE_COUNT_OFF: usize = 0x10e0;
pub(crate) const HW_PERF_FREQUENCY_OFF: usize = 0x10e4;
pub(crate) const HW_PERF_CORE_VOLTAGE_OFF: usize = 0x1124;
pub(crate) const HW_PERF_SRAM_VOLTAGE_OFF: usize = 0x1524;
pub(crate) const HW_PERF_SCALE_OFF: usize = 0x1964;
pub(crate) const HW_PERF_RELATIVE_A_OFF: usize = 0x19e4;
pub(crate) const HW_PERF_RELATIVE_B_OFF: usize = 0x1a24;
pub(crate) const HW_PERF_INDEX_MAP_OFF: usize = 0x1ae4;
pub(crate) const HW_PERF_ROWS: usize = 16;
pub(crate) const HW_PERF_ROW_STRIDE: usize = 0x40;
pub(crate) const HW_PERF_LANES: usize = 16;
pub(crate) const V27_2_MAX_VOLT_RAILS: usize = 8;
const _: () = assert!(V27_2_MAX_VOLT_RAILS <= HW_PERF_LANES);

/// Hardware block header offsets.
pub(crate) const HW_CHIP_ID_OFF: usize = 0xfb0;
pub(crate) const HW_COREDUMP_COPY_BYTES_OFF: usize = 0xfa8;

/// Firmware workqueue priority rows (indices 0..=3).
pub(crate) const V27_2_PRIORITY_ROWS: [(u32, u32, u64, u32, u32); 4] = [
    (0, 0, 0xffff_ffff_ffff_0000, 1, 0),
    (1, 1, 0xffff_ffff_0000_0000, 0, 0),
    (2, 2, 0xffff_0000_0000_0000, 0, 0),
    (3, 3, 0x0000_0000_0000_0000, 0, 0),
];

/// GpuCore IDs carried in HwDataB +0x10d4.
pub(crate) const GPU_CORE_G13G: u32 = 11;
pub(crate) const GPU_CORE_G13S: u32 = 12;
pub(crate) const GPU_CORE_G13C: u32 = 13;
pub(crate) const GPU_CORE_G14G: u32 = 15;
pub(crate) const GPU_CORE_G14S: u32 = 16;
pub(crate) const GPU_CORE_G14C: u32 = 17;
pub(crate) const GPU_CORE_G14D: u32 = 18;

/// GpuRevisionID constants carried in HwDataB +0x10d8.
pub(crate) const GPU_REV_B0: u32 = 3;
pub(crate) const GPU_REV_B1: u32 = 4;

/* =========================================================================
 * Pure-Integer Software IEEE-754 Single-Precision Arithmetic (Zero FPU)
 * ========================================================================= */

/// Software IEEE-754 binary32 value backed purely by `u32` integer arithmetic.
#[derive(Copy, Clone, Debug, Default, PartialEq, Eq)]
#[repr(transparent)]
pub(crate) struct SoftF32(pub(crate) u32);

impl SoftF32 {
    pub(crate) const ZERO: Self = Self(0x0000_0000);
    pub(crate) const ONE: Self = Self(0x3f80_0000);
    pub(crate) const POINT_95: Self = Self(0x3f73_3333);
    pub(crate) const FIVE: Self = Self(0x40a0_0000);
    pub(crate) const FIFTEEN: Self = Self(0x4170_0000);
    pub(crate) const NINETY_FIVE: Self = Self(0x42be_0000);
    pub(crate) const HUNDRED: Self = Self(0x42c8_0000);
    pub(crate) const FOUR_HUNDRED: Self = Self(0x43c8_0000);
    pub(crate) const THOUSAND: Self = Self(0x447a_0000);
    pub(crate) const SIXTY_FIVE_K: Self = Self(0x4780_0000);
    pub(crate) const SRAM_K_1_02: Self = Self(0x3f82_8f5c);

    #[inline]
    pub(crate) const fn from_bits(bits: u32) -> Self {
        Self(bits)
    }

    #[inline]
    pub(crate) const fn to_bits(self) -> u32 {
        self.0
    }

    #[inline]
    pub(crate) const fn neg(self) -> Self {
        Self(self.0 ^ 0x8000_0000)
    }

    /// Convert an unsigned 32-bit integer to nearest-even binary32.
    pub(crate) const fn from_u32(v: u32) -> Self {
        if v == 0 {
            return Self::ZERO;
        }
        let lz = v.leading_zeros();
        let msb = 31 - lz;
        let exp = 127 + msb;
        let (mant, round_inc) = if msb <= 23 {
            (v << (23 - msb), 0u32)
        } else {
            let shift = msb - 23;
            let q = v >> shift;
            let rem = v & ((1u32 << shift) - 1);
            let half = 1u32 << (shift - 1);
            let inc = if rem > half || (rem == half && (q & 1) != 0) {
                1
            } else {
                0
            };
            (q, inc)
        };
        let mant_r = mant + round_inc;
        let (final_exp, final_mant) = if mant_r >= (1u32 << 24) {
            (exp + 1, (mant_r >> 1) & 0x7f_ffff)
        } else {
            (exp, mant_r & 0x7f_ffff)
        };
        Self((final_exp << 23) | final_mant)
    }

    /// Convert a signed 32-bit integer to nearest-even binary32.
    pub(crate) const fn from_i32(v: i32) -> Self {
        if v < 0 {
            Self::from_u32(v.unsigned_abs()).neg()
        } else {
            Self::from_u32(v as u32)
        }
    }

    #[inline]
    const fn unpack(self) -> (bool, i32, u64) {
        let sign = (self.0 >> 31) != 0;
        let exp_raw = ((self.0 >> 23) & 0xff) as i32;
        let frac = (self.0 & 0x7f_ffff) as u64;
        if exp_raw == 0 {
            (sign, -126, frac)
        } else {
            (sign, exp_raw - 127, (1u64 << 23) | frac)
        }
    }

    /// Pack `(sign, exp, sig)` where `sig` is a 55-bit-scaled significand whose
    /// binary point sits below bit `frac_bits` (so `1.0` = `1 << frac_bits`).
    const fn pack(sign: bool, mut exp: i32, mut sig: u64, frac_bits: u32) -> Self {
        if sig == 0 {
            return Self(if sign { 0x8000_0000 } else { 0 });
        }
        let target = frac_bits;
        while sig >= (1u64 << (target + 1)) {
            let sticky = sig & 1;
            sig = (sig >> 1) | sticky;
            exp += 1;
        }
        while sig < (1u64 << target) {
            sig <<= 1;
            exp -= 1;
        }
        let drop = target - 23;
        let q = sig >> drop;
        let rem = sig & ((1u64 << drop) - 1);
        let half = 1u64 << (drop - 1);
        let mut mant = q + if rem > half || (rem == half && (q & 1) != 0) {
            1
        } else {
            0
        };
        if mant >= (1u64 << 24) {
            mant >>= 1;
            exp += 1;
        }
        let biased = exp + 127;
        if biased <= 0 {
            return Self(if sign { 0x8000_0000 } else { 0 });
        }
        if biased >= 255 {
            return Self(((sign as u32) << 31) | 0x7f80_0000);
        }
        Self(((sign as u32) << 31) | ((biased as u32) << 23) | ((mant as u32) & 0x7f_ffff))
    }

    pub(crate) const fn add(self, rhs: Self) -> Self {
        if (self.0 & 0x7fff_ffff) == 0 {
            return rhs;
        }
        if (rhs.0 & 0x7fff_ffff) == 0 {
            return self;
        }
        let (sa, ea, ma) = self.unpack();
        let (sb, eb, mb) = rhs.unpack();
        /* Scale both significands by 2^6 (29 frac bits) for guard/round/sticky. */
        let (mut s_hi, e_hi, m_hi, s_lo, e_lo, m_lo) =
            if ea > eb || (ea == eb && ma >= mb) {
                (sa, ea, ma << 6, sb, eb, mb << 6)
            } else {
                (sb, eb, mb << 6, sa, ea, ma << 6)
            };
        let shift = (e_hi - e_lo) as u32;
        let m_lo_aligned = if shift == 0 {
            m_lo
        } else if shift >= 32 {
            if m_lo != 0 { 1 } else { 0 }
        } else {
            let sticky = if (m_lo & ((1u64 << shift) - 1)) != 0 {
                1
            } else {
                0
            };
            (m_lo >> shift) | sticky
        };
        let res = if s_hi == s_lo {
            m_hi + m_lo_aligned
        } else {
            if m_hi == m_lo_aligned {
                s_hi = false;
            }
            m_hi - m_lo_aligned
        };
        Self::pack(s_hi, e_hi, res, 29)
    }

    #[inline]
    pub(crate) const fn sub(self, rhs: Self) -> Self {
        self.add(rhs.neg())
    }

    pub(crate) const fn mul(self, rhs: Self) -> Self {
        let sign = ((self.0 ^ rhs.0) >> 31) != 0;
        if (self.0 & 0x7fff_ffff) == 0 || (rhs.0 & 0x7fff_ffff) == 0 {
            return Self(if sign { 0x8000_0000 } else { 0 });
        }
        let (_, ea, ma) = self.unpack();
        let (_, eb, mb) = rhs.unpack();
        let prod = ma * mb; /* binary point at bit 46 */
        Self::pack(sign, ea + eb, prod, 46)
    }

    pub(crate) const fn div(self, rhs: Self) -> Self {
        let sign = ((self.0 ^ rhs.0) >> 31) != 0;
        if (rhs.0 & 0x7fff_ffff) == 0 {
            return Self(((sign as u32) << 31) | 0x7f80_0000);
        }
        if (self.0 & 0x7fff_ffff) == 0 {
            return Self(if sign { 0x8000_0000 } else { 0 });
        }
        let (_, ea, ma) = self.unpack();
        let (_, eb, mb) = rhs.unpack();
        /* Compute quotient with 29 fractional bits + sticky bit. */
        let num = ma << 29;
        let q = num / mb;
        let rem = num % mb;
        let sig = (q << 1) | if rem != 0 { 1 } else { 0 };
        Self::pack(sign, ea - eb, sig, 30)
    }
}

/* =========================================================================
 * Per-SoC Calibrated Static Parameters (Zero Runtime Chip Branching)
 * ========================================================================= */

#[derive(Copy, Clone, Debug)]
pub(crate) struct Shared2CurvesCfg {
    pub(crate) t1_coef: u32,
    pub(crate) t2: &'static [i16],
    pub(crate) t3_coefs: &'static [u32],
    pub(crate) t3_scales: &'static [u32],
}

#[derive(Copy, Clone)]
pub(crate) struct V27_2SocParams {
    pub(crate) chip_id: u32,
    pub(crate) is_g13: bool,
    pub(crate) gpu_core_id: u32,
    pub(crate) num_dies: u32,
    pub(crate) max_num_clusters: u32,
    pub(crate) max_num_cores: u32,
    pub(crate) max_num_gps: u32,
    pub(crate) base_clock_hz: u32,
    pub(crate) compute_preempt1: u64,
    pub(crate) tiling_control: u32,
    pub(crate) clustering: Option<ClusteringConfig>,
    pub(crate) sleep_restart: bool,
    pub(crate) da_unk_87c: i32,
    pub(crate) da_unk_8cc: u32,
    pub(crate) da_unk_e24: u32,
    pub(crate) db_unk_454: u32,
    pub(crate) db_unk_4e0: u64,
    pub(crate) db_unk_534: u32,
    pub(crate) shared1_tab: &'static [i32],
    pub(crate) shared1_a4: u32,
    pub(crate) shared2_tab: &'static [i32],
    pub(crate) shared2_unk_508: u32,
    pub(crate) shared2_curves: Option<Shared2CurvesCfg>,
    pub(crate) shared3_unk: u32,
    pub(crate) shared3_tab: &'static [u32],
    pub(crate) idle_off_standby_timer_default: u32,
    pub(crate) global_unk_54: u16,
    pub(crate) sram_k: SoftF32,
    pub(crate) unk_coef_a: &'static [&'static [u32]],
    pub(crate) unk_coef_b: &'static [&'static [u32]],
    pub(crate) global_tab: Option<&'static [u8]>,
    pub(crate) has_csafr: bool,
    pub(crate) fast_sensor_mask: [u64; 2],
    pub(crate) fast_sensor_mask_alt: [u64; 2],
    pub(crate) layout: &'static Layout,
}

const SHARED1_ALL_FFFF: &[i32] = &[0xffff; 16];
const SHARED1_T8103: &[i32] = &[
    -1, 0x7282, 0x50ea, 0x370a, 0x25be, 0x1c1f, 0x16fb, -1, -1, -1, -1, -1, -1, -1, -1, -1,
];
const SHARED2_T8103: &[i32] = &[0x800, 0x1555, -1, -1, -1, -1, -1, -1, 0, 0];
const SHARED2_T600X: &[i32] = &[-1, -1, -1, -1, 0x2aa, 0xaaa, -1, -1, 0, 0];
const SHARED2_T8112: &[i32] = &[-1, -1, -1, -1, -1, -1, -1, -1, 0xaa5aa, 0];
const SHARED2_T602X: &[i32] = &[0x800, 0x1555, -1, -1, -1, -1, -1, -1, 0xaaaaa, 0];

const SHARED3_T8112: &[u32] = &[
    10700, 10700, 10700, 10700, 10700, 6000, 1000, 1000, 1000, 10700, 10700, 10700, 10700, 10700,
    10700, 10700,
];
const SHARED3_T602X: &[u32] = &[
    125, 125, 125, 125, 125, 125, 125, 125, 7500, 125, 125, 125, 125, 125, 125, 125,
];

const CURVES_T8112: Shared2CurvesCfg = Shared2CurvesCfg {
    t1_coef: 7200,
    t2: &[
        0xf07, 0x4c0, 0x6c0, 0x8c0, 0xac0, 0xc40, 0xdc0, 0xec0, 0xf80,
    ],
    t3_coefs: &[0, 20, 28, 36, 44, 50, 56, 60, 63],
    t3_scales: &[9, 3209, 10400],
};

const CURVES_T602X: Shared2CurvesCfg = Shared2CurvesCfg {
    t1_coef: 11000,
    t2: &[
        0xf07, 0x4c0, 0x680, 0x8c0, 0xa80, 0xc40, 0xd80, 0xec0, 0xf40,
    ],
    t3_coefs: &[0, 20, 27, 36, 43, 50, 55, 60, 62],
    t3_scales: &[9, 3209, 10400],
};

/* IEEE-754 bit constants for per-sensor coefficients (zero FPU):
 * 5.3f32 = 0x40a9_999a, 6.9f32 = 0x40dc_cccd, 8.0f32 = 0x4100_0000,
 * 8.2f32 = 0x4103_3333, 9.0f32 = 0x4110_0000, 9.838f32 = 0x411d_6873,
 * 9.819f32 = 0x411d_1a9f, 9.826f32 = 0x411d_374c, 9.799f32 = 0x411c_c8b4,
 * 13.0f32 = 0x4150_0000. */
const F32_5_3: u32 = 0x40a9_999a;
const F32_6_9: u32 = 0x40dc_cccd;
const F32_8_0: u32 = 0x4100_0000;
const F32_8_2: u32 = 0x4103_3333;
const F32_9_0: u32 = 0x4110_0000;

const F32_9_838: u32 = 0x411d_6873;
const F32_9_819: u32 = 0x411d_1aa0;
const F32_9_826: u32 = 0x411d_374c;
const F32_9_799: u32 = 0x411c_c8b4;
const F32_13_0: u32 = 0x4150_0000;

const COEF_A_T600X: &[&[u32]] = &[
    &[F32_9_838],
    &[F32_9_819],
    &[F32_9_826],
    &[F32_9_799],
    &[F32_9_799],
    &[F32_9_826],
    &[F32_9_819],
    &[F32_9_838],
];

const COEF_B_T600X: &[&[u32]] = &[
    &[F32_13_0],
    &[F32_13_0],
    &[F32_13_0],
    &[F32_13_0],
    &[F32_13_0],
    &[F32_13_0],
    &[F32_13_0],
    &[F32_13_0],
];

const COEF_T8112: &[&[u32]] = &[&[0, 0, 0, 0, F32_5_3, 0, F32_5_3, F32_5_3]];

const COEF_A_T602X: &[&[u32]] = &[
    &[0, F32_8_2, 0, F32_6_9, F32_6_9],
    &[0, 0, 0, F32_6_9, F32_6_9],
    &[0, F32_8_2, 0, F32_6_9, 0],
    &[0, 0, 0, F32_6_9, 0],
    &[0, 0, 0, F32_6_9, 0],
    &[0, F32_8_2, 0, F32_6_9, 0],
    &[0, 0, 0, F32_6_9, F32_6_9],
    &[0, F32_8_2, 0, F32_6_9, F32_6_9],
];

const COEF_B_T602X: &[&[u32]] = &[
    &[0, F32_9_0, 0, F32_8_0, F32_8_0],
    &[0, 0, 0, F32_8_0, F32_8_0],
    &[0, F32_9_0, 0, F32_8_0, 0],
    &[0, 0, 0, F32_8_0, 0],
    &[0, 0, 0, F32_8_0, 0],
    &[0, F32_9_0, 0, F32_8_0, 0],
    &[0, 0, 0, F32_8_0, F32_8_0],
    &[0, F32_9_0, 0, F32_8_0, F32_8_0],
];

const CLUSTERING_G13X: ClusteringConfig = ClusteringConfig {
    max_splits: 16,
    meta1_blocksize: 0x44,
    meta2_size: 0xc0 * 8,
    meta3_size: 0x280 * 8,
    meta4_size: 0x30 * 16,
};

const CLUSTERING_G14X: ClusteringConfig = ClusteringConfig {
    max_splits: 64,
    meta1_blocksize: 0x44,
    meta2_size: 0xc0 * 16,
    meta3_size: 0x280 * 16,
    meta4_size: 0x10 * 128,
};

const GLOBAL_TAB_T602X: &[u8] = &[
    0, 2, 2, 1, 1, 90, 75, 1, 1, 1, 2, 90, 75, 1, 1, 1, 2, 90, 75, 1, 1, 1, 1, 90, 75, 1, 1,
];

impl V27_2SocParams {
    /// Firmware priority group of vertex and fragment work. Compute is in group 2.
    ///
    /// M1 Pro uses a separate group for each, as drm/asahi does, and the driver leaves gaps
    /// between renders so that constant drawing doesn't starve compute
    /// (`Tier3Runtime::render_yields_to_compute`). The other chips share compute's group.
    pub(crate) const fn render_group(&self) -> usize {
        if self.gpu_core_id == GPU_CORE_G13S {
            0
        } else {
            2
        }
    }

    /// Whether all compute goes through one firmware queue. On M1 Pro, with several compute
    /// queues busy, a command can stop making progress until the firmware's compute watchdog
    /// kills it (linux#7359). M1 Max and Ultra share the GPU design but have not been tested.
    /// The cost: the queue runs in order, so a job waits for all compute queued before it, other
    /// programs' too, and a render that waits for such a job is late as well.
    pub(crate) const fn single_compute_queue(&self) -> bool {
        self.gpu_core_id == GPU_CORE_G13S
    }

    /// How long the firmware waits for compute to make way for other work before it kills it, as
    /// `populate_v27_2_globals()` sets it. This does not limit a command that nothing waits for.
    pub(crate) const fn compute_kill_ms(&self) -> u32 {
        if self.is_g13 {
            G13_COMPUTE_KILL_MS
        } else {
            v27_2_abi::COMPUTE_KILL_TICKS * v27_2_abi::COMPUTE_WATCHDOG_TICK_MS
        }
    }
}

/// G13 firmware counts its compute timeouts in 1 ms ticks.
const G13_COMPUTE_KILL_MS: u32 = 3000;

pub(crate) static V27_2_SOC_PARAMS: [V27_2SocParams; 8] = [
    V27_2SocParams {
        chip_id: 0x8103,
        is_g13: true,
        gpu_core_id: GPU_CORE_G13G,
        num_dies: 1,
        max_num_clusters: 1,
        max_num_cores: 8,
        max_num_gps: 4,
        base_clock_hz: 24_000_000,
        compute_preempt1: 0x7f80,
        tiling_control: 0xa041,
        clustering: None,
        sleep_restart: false,
        da_unk_87c: -220,
        da_unk_8cc: 9880,
        da_unk_e24: 112,
        db_unk_454: 1,
        db_unk_4e0: 0,
        db_unk_534: 0,
        shared1_tab: SHARED1_T8103,
        shared1_a4: 0xffff,
        shared2_tab: SHARED2_T8103,
        shared2_unk_508: 0xc0_0007,
        shared2_curves: None,
        shared3_unk: 0,
        shared3_tab: &[],
        idle_off_standby_timer_default: 0,
        global_unk_54: 0xffff,
        sram_k: SoftF32::SRAM_K_1_02,
        unk_coef_a: &[],
        unk_coef_b: &[],
        global_tab: None,
        has_csafr: false,
        fast_sensor_mask: [0x12, 0],
        fast_sensor_mask_alt: [0x12, 0],
        layout: &LAYOUT_G14G,
    },
    V27_2SocParams {
        chip_id: 0x6000,
        is_g13: true,
        gpu_core_id: GPU_CORE_G13S,
        num_dies: 1,
        max_num_clusters: 2,
        max_num_cores: 8,
        max_num_gps: 4,
        base_clock_hz: 24_000_000,
        compute_preempt1: 0x3bd00,
        tiling_control: 0xa540,
        clustering: Some(CLUSTERING_G13X),
        sleep_restart: true,
        da_unk_87c: 900,
        da_unk_8cc: 11000,
        da_unk_e24: 125,
        db_unk_454: 1,
        db_unk_4e0: 4,
        db_unk_534: 1,
        shared1_tab: SHARED1_ALL_FFFF,
        shared1_a4: 0xffff,
        shared2_tab: SHARED2_T600X,
        shared2_unk_508: 0xcc0_0001,
        shared2_curves: None,
        shared3_unk: 0,
        shared3_tab: &[],
        idle_off_standby_timer_default: 0,
        global_unk_54: 0xffff,
        sram_k: SoftF32::SRAM_K_1_02,
        unk_coef_a: COEF_A_T600X,
        unk_coef_b: COEF_B_T600X,
        global_tab: None,
        has_csafr: false,
        fast_sensor_mask: [0x8080, 0],
        fast_sensor_mask_alt: [0x9090, 0],
        layout: &LAYOUT_G14G,
    },
    V27_2SocParams {
        chip_id: 0x6001,
        is_g13: true,
        gpu_core_id: GPU_CORE_G13C,
        num_dies: 1,
        max_num_clusters: 4,
        max_num_cores: 8,
        max_num_gps: 4,
        base_clock_hz: 24_000_000,
        compute_preempt1: 0x3bd00,
        tiling_control: 0xa540,
        clustering: Some(CLUSTERING_G13X),
        sleep_restart: false,
        da_unk_87c: 900,
        da_unk_8cc: 11000,
        da_unk_e24: 125,
        db_unk_454: 1,
        db_unk_4e0: 4,
        db_unk_534: 1,
        shared1_tab: SHARED1_ALL_FFFF,
        shared1_a4: 0xffff,
        shared2_tab: SHARED2_T600X,
        shared2_unk_508: 0xcc0_0001,
        shared2_curves: None,
        shared3_unk: 0,
        shared3_tab: &[],
        idle_off_standby_timer_default: 0,
        global_unk_54: 0xffff,
        sram_k: SoftF32::SRAM_K_1_02,
        unk_coef_a: COEF_A_T600X,
        unk_coef_b: COEF_B_T600X,
        global_tab: None,
        has_csafr: false,
        fast_sensor_mask: [0x8080_8080, 0],
        fast_sensor_mask_alt: [0x9090_9090, 0],
        layout: &LAYOUT_G14G,
    },
    V27_2SocParams {
        chip_id: 0x6002,
        is_g13: true,
        gpu_core_id: GPU_CORE_G13C,
        num_dies: 2,
        max_num_clusters: 8,
        max_num_cores: 8,
        max_num_gps: 4,
        base_clock_hz: 24_000_000,
        compute_preempt1: 0x3bd00,
        tiling_control: 0xa540,
        clustering: Some(CLUSTERING_G13X),
        sleep_restart: false,
        da_unk_87c: 900,
        da_unk_8cc: 11000,
        da_unk_e24: 125,
        db_unk_454: 1,
        db_unk_4e0: 4,
        db_unk_534: 1,
        shared1_tab: SHARED1_ALL_FFFF,
        shared1_a4: 0xffff,
        shared2_tab: SHARED2_T600X,
        shared2_unk_508: 0xcc0_0001,
        shared2_curves: None,
        shared3_unk: 0,
        shared3_tab: &[],
        idle_off_standby_timer_default: 0,
        global_unk_54: 0xffff,
        sram_k: SoftF32::SRAM_K_1_02,
        unk_coef_a: COEF_A_T600X,
        unk_coef_b: COEF_B_T600X,
        global_tab: None,
        has_csafr: false,
        fast_sensor_mask: [0x8080_8080_8080_8080, 0],
        fast_sensor_mask_alt: [0x9090_9090_9090_9090, 0],
        layout: &LAYOUT_G14G,
    },
    V27_2SocParams {
        chip_id: 0x8112,
        is_g13: false,
        gpu_core_id: GPU_CORE_G14G,
        num_dies: 1,
        max_num_clusters: 1,
        max_num_cores: 10,
        max_num_gps: 4,
        base_clock_hz: 24_000_000,
        compute_preempt1: 0x10000,
        tiling_control: 0xa041,
        clustering: None,
        sleep_restart: false,
        da_unk_87c: 900,
        da_unk_8cc: 11000,
        da_unk_e24: 125,
        db_unk_454: 1,
        db_unk_4e0: 4,
        db_unk_534: 0,
        shared1_tab: SHARED1_ALL_FFFF,
        shared1_a4: 0,
        shared2_tab: SHARED2_T8112,
        shared2_unk_508: 0xc0_0000,
        shared2_curves: Some(CURVES_T8112),
        shared3_unk: 5,
        shared3_tab: SHARED3_T8112,
        idle_off_standby_timer_default: 0,
        global_unk_54: 0xffff,
        sram_k: SoftF32::SRAM_K_1_02,
        unk_coef_a: COEF_T8112,
        unk_coef_b: COEF_T8112,
        global_tab: None,
        has_csafr: false,
        fast_sensor_mask: [0x6800, 0],
        fast_sensor_mask_alt: [0x6800, 0],
        layout: &LAYOUT_G14G,
    },
    V27_2SocParams {
        chip_id: 0x6020,
        is_g13: false,
        gpu_core_id: GPU_CORE_G14S,
        num_dies: 1,
        max_num_clusters: 2,
        max_num_cores: 10,
        max_num_gps: 4,
        base_clock_hz: 24_000_000,
        compute_preempt1: 0x25980,
        tiling_control: 0x18_0340,
        clustering: Some(CLUSTERING_G14X),
        sleep_restart: false,
        da_unk_87c: 500,
        da_unk_8cc: 11000,
        da_unk_e24: 125,
        db_unk_454: 0,
        db_unk_4e0: 4,
        db_unk_534: 0,
        shared1_tab: SHARED1_ALL_FFFF,
        shared1_a4: 0,
        shared2_tab: SHARED2_T602X,
        shared2_unk_508: 0xc0_0007,
        shared2_curves: Some(CURVES_T602X),
        shared3_unk: 8,
        shared3_tab: SHARED3_T602X,
        idle_off_standby_timer_default: 700,
        global_unk_54: 4000,
        sram_k: SoftF32::SRAM_K_1_02,
        unk_coef_a: COEF_A_T602X,
        unk_coef_b: COEF_B_T602X,
        global_tab: Some(GLOBAL_TAB_T602X),
        has_csafr: true,
        fast_sensor_mask: [0x0c00_0d00, 0],
        fast_sensor_mask_alt: [0x1d00_1d00, 0],
        layout: &LAYOUT_G14X,
    },
    V27_2SocParams {
        chip_id: 0x6021,
        is_g13: false,
        gpu_core_id: GPU_CORE_G14C,
        num_dies: 1,
        max_num_clusters: 4,
        max_num_cores: 10,
        max_num_gps: 4,
        base_clock_hz: 24_000_000,
        compute_preempt1: 0x25980,
        tiling_control: 0x18_0340,
        clustering: Some(CLUSTERING_G14X),
        sleep_restart: false,
        da_unk_87c: 500,
        da_unk_8cc: 11000,
        da_unk_e24: 125,
        db_unk_454: 1,
        db_unk_4e0: 4,
        db_unk_534: 0,
        shared1_tab: SHARED1_ALL_FFFF,
        shared1_a4: 0,
        shared2_tab: SHARED2_T602X,
        shared2_unk_508: 0xc0_0007,
        shared2_curves: Some(CURVES_T602X),
        shared3_unk: 8,
        shared3_tab: SHARED3_T602X,
        idle_off_standby_timer_default: 700,
        global_unk_54: 4000,
        sram_k: SoftF32::SRAM_K_1_02,
        unk_coef_a: COEF_A_T602X,
        unk_coef_b: COEF_B_T602X,
        global_tab: Some(GLOBAL_TAB_T602X),
        has_csafr: true,
        fast_sensor_mask: [0x0400_0500_0c00_0d00, 0],
        fast_sensor_mask_alt: [0x1400_1500_1d00_1d00, 0],
        layout: &LAYOUT_G14X,
    },
    V27_2SocParams {
        chip_id: 0x6022,
        is_g13: false,
        gpu_core_id: GPU_CORE_G14D,
        num_dies: 2,
        max_num_clusters: 8,
        max_num_cores: 10,
        max_num_gps: 4,
        base_clock_hz: 24_000_000,
        compute_preempt1: 0x25980 * 2,
        tiling_control: 0x18_0340,
        clustering: Some(CLUSTERING_G14X),
        sleep_restart: false,
        da_unk_87c: 500,
        da_unk_8cc: 11000,
        da_unk_e24: 125,
        db_unk_454: 1,
        db_unk_4e0: 4,
        db_unk_534: 0,
        shared1_tab: SHARED1_ALL_FFFF,
        shared1_a4: 0,
        shared2_tab: SHARED2_T602X,
        shared2_unk_508: 0xc0_0007,
        shared2_curves: Some(CURVES_T602X),
        shared3_unk: 8,
        shared3_tab: SHARED3_T602X,
        idle_off_standby_timer_default: 700,
        global_unk_54: 4000,
        sram_k: SoftF32::SRAM_K_1_02,
        unk_coef_a: COEF_A_T602X,
        unk_coef_b: COEF_B_T602X,
        global_tab: Some(GLOBAL_TAB_T602X),
        has_csafr: true,
        fast_sensor_mask: [0x0400_0500_0c00_0d00, 0x0d00_0c00_0500_0400],
        fast_sensor_mask_alt: [0x1400_1500_1d00_1d00, 0x1d00_1c00_1500_1400],
        layout: &LAYOUT_G14X,
    },
];

pub(crate) fn lookup_v27_2_soc(chip_id: u32) -> Option<&'static V27_2SocParams> {
    V27_2_SOC_PARAMS.iter().find(|s| s.chip_id == chip_id)
}

/* =========================================================================
 * Channel Directory, Flush Ring, Submission Entry & Queue Header Builders
 * ========================================================================= */

/// Byte size of channel buffer `index` (`0..34`) in the 27.2 channel directory.
pub(crate) const fn v27_2_channel_alloc_size(index: usize) -> Option<usize> {
    match index {
        0..=23 if index % 2 == 0 => Some(0x30),
        0..=23 => Some(V27_2_RING_RECORDS as usize * V27_2_SUBMISSION_BYTES),
        24 | 26 | 30 | 32 => Some(0x30),
        25 => Some(V27_2_RING_RECORDS as usize * V27_2_DEVCTL_BYTES),
        27 | 33 => Some(V27_2_RING_RECORDS as usize * V27_2_RX_BYTES),
        28 => Some(V27_2_LOG_THREADS * 0x30),
        29 => Some(V27_2_LOG_THREADS * V27_2_RING_RECORDS as usize * V27_2_RX_BYTES),
        31 => Some(V27_2_TRACE_RECORDS as usize * V27_2_RX_BYTES),
        _ => None,
    }
}

/// Write the 13 TX channel descriptors and 4 RX state/ring pairs into the
/// channel directory (`runtime_pointers`, at least `0x200` bytes).
pub(crate) fn write_v27_2_channels(dir: &mut [u8], addrs: &[u64; V27_2_CHANNEL_COUNT]) -> Result {
    if dir.len() < 0x200 || addrs.contains(&0) {
        return Err(EINVAL);
    }
    for channel in 0..13 {
        let off = 0x20 + channel * 0x20;
        let state = addrs[channel * 2];
        put_u64(dir, off, state);
        put_u64(dir, off + 0x08, state + 0x10);
        put_u64(dir, off + 0x10, state + 0x20);
        put_u64(dir, off + 0x18, addrs[channel * 2 + 1]);
    }
    for (i, &addr) in addrs[26..].iter().enumerate() {
        put_u64(dir, 0x1c0 + i * 8, addr);
    }
    Ok(())
}

/// Write the shared cache-flush ring `(state_va, entries_va)` pair into the
/// control region at `offset`.
pub(crate) fn write_v27_2_flush_ring(
    ctrl: &mut [u8],
    offset: usize,
    state_va: u64,
    entries_va: u64,
) -> Result {
    if state_va == 0
        || entries_va == 0
        || ((state_va | entries_va) & 0x3f) != 0
        || offset + 16 > ctrl.len()
    {
        return Err(EINVAL);
    }
    put_u64(ctrl, offset, state_va);
    put_u64(ctrl, offset + 8, entries_va);
    Ok(())
}

/// Encode a 24-byte TX submission channel entry (DM selector `0..=2`).
pub(crate) fn encode_v27_2_submission_entry(
    selector: u32,
    queue_va: u64,
    position: u16,
    event_slot: u8,
    first: bool,
) -> Result<[u8; V27_2_SUBMISSION_BYTES]> {
    if selector > 2 || queue_va == 0 {
        return Err(EINVAL);
    }
    let mut entry = [0u8; V27_2_SUBMISSION_BYTES];
    put_u64(&mut entry, 8, queue_va);
    put_u32(&mut entry, 16, selector);
    put_u16(&mut entry, 20, position);
    entry[22] = event_slot;
    entry[23] = u8::from(first);
    Ok(entry)
}

/// Initialize a kernel-owned 27.2 firmware queue scheduler context.
pub(crate) fn init_v27_2_scheduler_context(ctx: &mut [u8], layout: &Layout) -> Result {
    if ctx.len() <= layout.scheduler_marker || ctx.len() < 6 {
        return Err(EINVAL);
    }
    put_u16(ctx, 0, u16::MAX);
    ctx[5] = 1;
    ctx[layout.scheduler_marker] = 0xff;
    Ok(())
}

/// Write a kernel-owned 27.2 firmware queue header (`pointers` =
/// `[positions, commands, stamps, first_record, scheduler_ctx]`).
pub(crate) fn put_v27_2_queue_header(
    q: &mut [u8],
    layout: &Layout,
    pointers: [u64; 5],
    priority: usize,
) -> Result {
    let row = V27_2_PRIORITY_ROWS.get(priority).ok_or(EINVAL)?;
    if q.len() < layout.queue_scheduler + 8 || q.len() < 0x48 {
        return Err(EINVAL);
    }
    let [positions, commands, stamps, first, scheduler] = pointers;
    for (off, val) in [
        (0x00, positions),
        (0x08, commands),
        (0x10, stamps),
        (0x18, first),
        (layout.queue_scheduler, scheduler),
    ] {
        put_u64(q, off, val);
    }
    for &off in layout.queue_sentinels {
        if off + 4 > q.len() {
            return Err(EINVAL);
        }
        put_u32(q, off, u32::MAX);
    }
    put_u32(q, 0x30, row.0);
    put_u32(q, 0x34, row.1);
    put_u64(q, 0x38, row.2);
    put_u32(q, 0x40, row.3);
    put_u32(q, 0x44, row.4);
    Ok(())
}

/* =========================================================================
 * Operating Points, Power Inputs & Shared Power Tables (HwDataShared1/2/3)
 * ========================================================================= */

#[derive(Copy, Clone, Debug)]
pub(crate) struct V27_2PState {
    pub(crate) freq_hz: u32,
    pub(crate) pwr_mw: u32,
    pub(crate) volt_mv: [u32; V27_2_MAX_VOLT_RAILS],
    pub(crate) volt_count: usize,
    pub(crate) sram_mv: [u32; V27_2_MAX_VOLT_RAILS],
}

impl V27_2PState {
    pub(crate) fn max_volt_mv(&self) -> u32 {
        let n = self.volt_count.min(V27_2_MAX_VOLT_RAILS);
        let mut max_v = 0u32;
        for &v in &self.volt_mv[..n] {
            if v > max_v {
                max_v = v;
            }
        }
        max_v
    }
}

#[derive(Copy, Clone, Debug)]
pub(crate) struct V27_2PowerZone {
    pub(crate) target: u32,
    pub(crate) target_offset: u32,
    pub(crate) filter_tc: u32,
}

#[derive(Copy, Clone, Debug)]
pub(crate) struct V27_2PowerParams<'a> {
    pub(crate) perf_states: &'a [V27_2PState],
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
    pub(crate) power_zones: &'a [V27_2PowerZone],
    pub(crate) aux_cs: Option<&'a [V27_2PState]>,
    pub(crate) aux_afr: Option<&'a [V27_2PState]>,
}

#[derive(Copy, Clone)]
pub(crate) struct V27_2BoardInput<'a> {
    pub(crate) soc: &'static V27_2SocParams,
    pub(crate) hw_cfg: &'static HwConfigV27_2,
    pub(crate) sgx_base_pa: u64,
    pub(crate) sgx_size: u64,
    pub(crate) uat_ttb_base: u64,
    pub(crate) gpu_rev_id: u32,
    pub(crate) num_clusters: u32,
    pub(crate) num_frags: u32,
    pub(crate) total_active_cores: u32,
    pub(crate) core_mask_wide: u128,
    pub(crate) id_unk18: u32,
    pub(crate) id_clusters: u32,
    pub(crate) copy_bytes: u32,
    pub(crate) has_sram_table: bool,
    pub(crate) pwr: &'a V27_2PowerParams<'a>,
}

/// Write `HwDataShared1` (`0xa8` bytes) into `dst` at `at`.
pub(crate) fn put_shared1(dst: &mut [u8], at: usize, soc: &V27_2SocParams) -> Result {
    if at + SHARED1_BYTES > dst.len() {
        return Err(EINVAL);
    }
    for (i, &val) in soc.shared1_tab.iter().enumerate().take(16) {
        put_u32(dst, at + 4 * i, val as u32);
    }
    put_u32(dst, at + 0xa0, soc.shared1_a4);
    Ok(())
}

fn put_curve(
    dst: &mut [u8],
    at: usize,
    unk_0: u32,
    unk_4: u32,
    t1: &[u16],
    t2: &[i16],
    t3: &[[i32; 16]; 3],
    t3_rows: usize,
) -> Result {
    if at + 0x248 > dst.len() || t1.is_empty() || t2.is_empty() {
        return Err(EINVAL);
    }
    put_u32(dst, at, unk_0);
    put_u32(dst, at + 4, unk_4);
    for i in 0..16 {
        let v = if i < t1.len() { t1[i] } else { t1[0] };
        put_u16(dst, at + 8 + 2 * i, v);
    }
    for i in 0..16 {
        let v = if i < t2.len() { t2[i] } else { t2[0] };
        put_u16(dst, at + 0x28 + 2 * i, v as u16);
    }
    for row in 0..8 {
        for col in 0..16 {
            let v = if row < t3_rows { t3[row][col] } else { 0x3ff_ffff };
            put_u32(dst, at + 0x48 + 4 * (16 * row + col), v as u32);
        }
    }
    Ok(())
}

/// Write `HwDataShared2` (`0x510` bytes) into `dst` at `at`, and optionally
/// return curve 2's 16-entry `t1` Imax budget table (for G14X `dpe_ppt`).
pub(crate) fn put_shared2(
    dst: &mut [u8],
    at: usize,
    soc: &V27_2SocParams,
    states: &[V27_2PState],
) -> Result<[u16; 16]> {
    if at + SHARED2_BYTES > dst.len() {
        return Err(EINVAL);
    }
    for (i, &val) in soc.shared2_tab.iter().enumerate().take(10) {
        put_u32(dst, at + 4 * i, val as u32);
    }
    dst[at + 0x28..at + 0x38].fill(0xff);
    put_u32(dst, at + 0x508, soc.shared2_unk_508);

    let mut curve2_t1 = [0u16; 16];
    let Some(curve_cfg) = soc.shared2_curves else {
        return Ok(curve2_t1);
    };
    if states.len() > curve_cfg.t3_coefs.len() || states.len() > 16 || states.is_empty() {
        return Err(EINVAL);
    }
    let mut t1 = [0xffffu16; 16];
    let mut t3 = [[0x3ff_ffffi32; 16]; 3];
    for (i, ps) in states.iter().enumerate() {
        let coef = curve_cfg.t3_coefs[i];
        if coef == 0 {
            t1[i] = 0xffff;
            continue;
        }
        let f_khz = u64::from(ps.freq_hz / 1000);
        let v_max = u64::from(ps.max_volt_mv());
        if f_khz == 0 || v_max == 0 {
            return Err(EINVAL);
        }
        let t1_val = 1_000_000_000u64 * u64::from(curve_cfg.t1_coef) / (f_khz * v_max);
        t1[i] = u16::try_from(t1_val).map_err(|_| EINVAL)?;
        for (j, &scale) in curve_cfg.t3_scales.iter().enumerate().take(3) {
            let v = u64::from(coef) * 1_000_000_100u64 * u64::from(scale) / (f_khz * v_max * 6);
            t3[j][i] = i32::try_from(v).map_err(|_| EINVAL)?;
        }
    }
    /* Replicate t1[0] past states.len() to match Curve init_curve semantics. */
    let t1_0 = t1[0];
    for slot in &mut t1[states.len()..] {
        *slot = t1_0;
    }
    curve2_t1 = t1;

    put_u32(dst, at + 0x4c, 0x0600_0000);
    let empty_t3 = [[0x3ff_ffffi32; 16]; 3];
    put_curve(dst, at + 0x70, 0, 0x2000_0000, &[0xffff], &[0x0f07], &empty_t3, 0)?;
    put_curve(
        dst,
        at + 0x2b8,
        7,
        0x8000_0000,
        &t1[..states.len()],
        curve_cfg.t2,
        &t3,
        curve_cfg.t3_scales.len().min(3),
    )?;
    Ok(curve2_t1)
}

/// Write `HwDataShared3` (`0x50` bytes) into `dst` at `at`.
pub(crate) fn put_shared3(dst: &mut [u8], at: usize, soc: &V27_2SocParams) -> Result {
    if at + SHARED3_BYTES > dst.len() {
        return Err(EINVAL);
    }
    if soc.shared3_tab.is_empty() {
        return Ok(());
    }
    if soc.shared3_tab.len() != 16 {
        return Err(EINVAL);
    }
    put_u32(dst, at, 1);
    put_u32(dst, at + 4, 500);
    put_u32(dst, at + 8, soc.shared3_unk);
    for (i, &val) in soc.shared3_tab.iter().enumerate() {
        put_u32(dst, at + 0x0c + 4 * i, val);
    }
    put_u32(dst, at + 0x4c, 1);
    Ok(())
}

/// Build the G14X DPE peak-power configuration (`DPE_PPT_BYTES` = `0x5dc` bytes).
pub(crate) fn build_dpe_ppt(
    soc: &V27_2SocParams,
    states: &[V27_2PState],
    out: &mut [u8],
) -> Result {
    if out.len() < v27_2_abi::DPE_PPT_BYTES {
        return Err(EINVAL);
    }
    out[..v27_2_abi::DPE_PPT_BYTES].fill(0);
    put_shared1(out, v27_2_abi::DPE_PPT_SHARED1, soc)?;
    let t1 = put_shared2(out, v27_2_abi::DPE_PPT_SHARED2, soc, states)?;
    let budgets = v27_2_abi::dpe_dc_cond_budgets(&t1);
    for (i, &budget) in budgets.iter().enumerate() {
        put_u16(out, v27_2_abi::DPE_PPT_DC_BUDGETS + 2 * i, budget);
    }
    Ok(())
}

/* =========================================================================
 * Hardware Data Block (HwDataBG14V27_2)
 * ========================================================================= */

fn put_aux_pstates(
    hw: &mut [u8],
    at: usize,
    states: &[V27_2PState],
    min_sram_uv: u32,
) -> Result {
    if states.is_empty()
        || states.len() > v27_2_abi::AUX_PSTATE_ROWS
        || at + v27_2_abi::AUX_PSTATE_BYTES > hw.len()
    {
        return Err(EINVAL);
    }
    let top = (states.len() - 1) as u32;
    let floor_mv = min_sram_uv / 1000;
    put_u32(hw, at + v27_2_abi::AUX_PSTATE_TOP, top);
    put_u32(hw, at + v27_2_abi::AUX_PSTATE_CAP, top);
    for (row, st) in states.iter().enumerate() {
        if st.volt_count == 0 || st.volt_count > V27_2_MAX_VOLT_RAILS {
            return Err(EINVAL);
        }
        let lanes = st.volt_count.min(v27_2_abi::AUX_PSTATE_LANES);
        put_u32(
            hw,
            at + v27_2_abi::AUX_PSTATE_FREQUENCY + 4 * row,
            st.freq_hz / 1_000_000,
        );
        for lane in 0..lanes {
            let mv = st.volt_mv[lane];
            let cell = 4 * (v27_2_abi::AUX_PSTATE_LANES * row + lane);
            put_u32(hw, at + v27_2_abi::AUX_PSTATE_VOLTAGE + cell, mv);
            put_u32(
                hw,
                at + v27_2_abi::AUX_PSTATE_SRAM_VOLTAGE + cell,
                mv.max(floor_mv),
            );
        }
    }
    Ok(())
}

/// Populate `HwDataBG14V27_2` (`layout.hardware_bytes`) including the 60-slot
/// MMIO register table, optional Fender SRAM mapping, chip/revision/topology
/// fields, per-family inline words, kick masks, core masks, operating-point
/// tables, and optional CS/AFR auxiliary tables.
#[inline(never)]
pub(crate) fn populate_v27_2_hwdata(
    board: &V27_2BoardInput<'_>,
    uat: Option<&Uat>,
    hw: &mut [u8],
) -> Result<u64> {
    let soc = board.soc;
    let layout = soc.layout;
    let pwr = board.pwr;
    let states = pwr.perf_states;
    if hw.len() < layout.hardware_bytes
        || !(2..=HW_PERF_ROWS).contains(&states.len())
        || pwr.perf_base_pstate == 0
        || pwr.perf_base_pstate as usize >= states.len()
        || board.total_active_cores == 0
        || board.copy_bytes == 0
        || board.sgx_size < 0xe1_4000
    {
        return Err(EINVAL);
    }
    if states
        .windows(2)
        .any(|w| w[1].pwr_mw <= w[0].pwr_mw || w[1].freq_hz <= w[0].freq_hz)
    {
        return Err(EINVAL);
    }

    let next_io_va = v27_2_hw::populate_v27_2_regmap(
        board.hw_cfg,
        board.sgx_base_pa,
        board.sgx_size,
        uat,
        hw,
    )?;

    put_u64(hw, HW_COREDUMP_COPY_BYTES_OFF, u64::from(board.copy_bytes));
    for (off, val) in [
        (0x00, 0x14_0000_0000u64),
        (0x08, 0xffc0_0000),
        (0x10, 0x11_0000_0000),
        (0x18, 0x11_0000_0000),
        (0x20, 0x6f_ffff_8000),
        (0x28, V27_2_TIMESTAMP_VA_BASE),
        (0x10cc, board.uat_ttb_base),
    ] {
        put_u64(hw, off, val);
    }

    let rev_id = if layout.wide_core_mask && board.gpu_rev_id == GPU_REV_B1 {
        GPU_REV_B0
    } else {
        board.gpu_rev_id
    };
    let top = (states.len() - 1) as u32;
    for (off, val) in [
        (0x10d4, soc.gpu_core_id),
        (0x10d8, rev_id),
        (0x10dc, board.total_active_cores),
        (0x10e0, top),
    ] {
        put_u32(hw, off, val);
    }

    put_u32(hw, HW_CHIP_ID_OFF, soc.chip_id);
    put_u32(hw, HW_CHIP_ID_OFF + 4, soc.db_unk_454);
    put_u32(hw, HW_CHIP_ID_OFF + 8, 1);
    put_u32(hw, HW_CHIP_ID_OFF + 12, 0);

    if soc.is_g13 {
        put_u64(hw, 0x1040, soc.db_unk_4e0);
        put_u32(hw, 0x109c, soc.db_unk_534);
        let g13_masks = v27_2_abi::g13_kick_masks(board.id_unk18, board.id_clusters);
        let [ta_mask, frag_mask, comp_mask] = if g13_masks.contains(&0) {
            [3, 7, 7]
        } else {
            g13_masks
        };
        for (at, v) in [
            (0xfc0usize, 1u32),
            (0xfc4, 1),
            (0xfd8, 1),
            (0xfdc, 1),
            (0xfe4, 1),
            (0xfec, soc.base_clock_hz / 1000),
            (0xff0, 1),
            (0xff4, pwr.power_sample_period),
            (0xffc, 1),
            (0x1000, 1),
            (0x1004, 1),
            (0x1020, 0x1f),
            (0x1050, 1),
            (0x1054, 1),
            (0x1068, 0x31),
            (0x1088, 1),
            (0x10a4, board.num_frags * board.num_clusters),
            (0x2664, soc.max_num_gps),
            (0x2668, ta_mask),
            (0x266c, frag_mask),
            (0x2670, comp_mask),
            (0x2684, board.total_active_cores),
            (0x268c, 1),
            (0x26a8, 0xe_0000),
            (0x26b0, 1),
            (0x26b4, 1),
            (0x26b8, 0),
            (0x26c0, 1),
            (0x26c4, 1),
            (0x277c, 0x1_0000),
            (0x2780, 0x1_0000),
        ] {
            put_u32(hw, at, v);
        }
        put_u64(hw, 0x10a8, board.hw_cfg.active_mccs.unwrap_or(1));
        let g13_core_mask = if board.num_clusters > 1 {
            board.core_mask_wide as u64
        } else {
            0
        };
        put_u64(hw, 0x267c, g13_core_mask);
        hw[0x26d0..0x2700].fill(0xff);
    } else {
        let at = |offset: usize| layout.hardware_at(offset).ok_or(EINVAL);
        for (off, val) in [
            (0xff4usize, pwr.power_sample_period),
            (0xffc, 1),
            (0x1000, 1),
            (0x1004, 1),
            (0x1020, 0x1f),
            (0x1050, 1),
            (0x1054, 1),
            (0x1068, 0x31),
            (0x1088, 1),
            (0x109c, soc.db_unk_534),
            (0x10a4, board.num_frags * board.num_clusters),
        ] {
            put_u32(hw, off, val);
        }
        put_u64(hw, 0x1040, soc.db_unk_4e0);

        for (off, val) in v27_2_abi::HW_DATA_B_INLINE_WORDS {
            put_u32(hw, at(off)?, val);
        }

        let kick_masks = if layout.wide_core_mask {
            let m = v27_2_abi::g14x_kick_masks(board.id_unk18);
            if m.contains(&0) {
                return Err(EINVAL);
            }
            m
        } else {
            [
                v27_2_abi::engine_mask(board.num_clusters),
                v27_2_abi::engine_mask(board.total_active_cores),
                v27_2_abi::engine_mask(board.total_active_cores),
            ]
        };
        for (off, mask) in [0x2668usize, 0x266c, 0x2670].into_iter().zip(kick_masks) {
            put_u32(hw, at(off)?, mask);
        }
        for off in [0xfc0usize, 0x26b8] {
            put_u32(hw, at(off)?, 1);
        }
        put_u32(hw, at(0x1054)?, u32::from(layout.assisted_completion));
        for &(off, val) in layout.hardware_words {
            put_u32(hw, off, val);
        }

        if let Some(cs) = pwr.aux_cs {
            put_aux_pstates(
                hw,
                at(v27_2_abi::AUX_PSTATES_CS)?,
                cs,
                pwr.min_sram_microvolt,
            )?;
        }
        if let Some(afr) = pwr.aux_afr {
            put_aux_pstates(
                hw,
                at(v27_2_abi::AUX_PSTATES_AFR)?,
                afr,
                pwr.min_sram_microvolt,
            )?;
        }
        if let Some(mask) = board.hw_cfg.active_mccs {
            put_u64(hw, at(0x10a8)?, mask);
        }
        if layout.wide_core_mask {
            put_u64(hw, 0x267c, board.core_mask_wide as u64);
            put_u64(hw, 0x2684, (board.core_mask_wide >> 64) as u64);
        } else {
            put_u64(hw, 0x267c, board.core_mask_wide as u64);
        }
        put_u32(hw, at(0x2684)?, board.total_active_cores);
    }

    /* Operating points: relative power %, relative boost freq %, MHz, core/SRAM mV, sram_k. */
    let top_idx = states.len() - 1;
    let pwr_base = states[0].pwr_mw;
    let pwr_span = SoftF32::from_u32(states[top_idx].pwr_mw - pwr_base);
    for (i, st) in states.iter().enumerate() {
        let pct = SoftF32::from_u32(st.pwr_mw - pwr_base)
            .mul(SoftF32::HUNDRED)
            .div(pwr_span);
        put_u32(hw, HW_PERF_RELATIVE_A_OFF + i * 4, pct.to_bits());
    }

    let base_idx = pwr.perf_base_pstate as usize;
    let base_hz = states[base_idx].freq_hz;
    let freq_span = SoftF32::from_u32(states[top_idx].freq_hz - base_hz);
    for (i, st) in states.iter().enumerate().skip(base_idx + 1) {
        let rel = SoftF32::from_u32(st.freq_hz - base_hz)
            .mul(SoftF32::HUNDRED)
            .div(freq_span);
        put_u32(hw, HW_PERF_RELATIVE_B_OFF + i * 4, rel.to_bits());
    }

    let min_sram_mv = pwr.min_sram_microvolt / 1000;
    let sram_lanes = if soc.is_g13 && !board.has_sram_table {
        1
    } else {
        HW_PERF_LANES
    };
    for (i, st) in states.iter().enumerate() {
        if st.volt_count == 0 || st.volt_count > V27_2_MAX_VOLT_RAILS {
            return Err(EINVAL);
        }
        let rails = st.volt_count;
        put_u32(hw, HW_PERF_FREQUENCY_OFF + i * 4, st.freq_hz / 1_000_000);
        put_u32(hw, HW_PERF_SCALE_OFF + i * 4, soc.sram_k.to_bits());
        for lane in 0..HW_PERF_LANES {
            let rail = if lane < rails { lane } else { 0 };
            let core_mv = st.volt_mv[rail];
            let sram_mv = if st.sram_mv[rail] != 0 {
                st.sram_mv[rail]
            } else {
                core_mv.max(min_sram_mv)
            };
            let row = i * HW_PERF_ROW_STRIDE + lane * 4;
            put_u32(hw, HW_PERF_CORE_VOLTAGE_OFF + row, core_mv);
            if lane < sram_lanes {
                put_u32(hw, HW_PERF_SRAM_VOLTAGE_OFF + row, sram_mv);
            }
        }
    }
    for i in 0..HW_PERF_ROWS {
        put_u32(hw, HW_PERF_INDEX_MAP_OFF + i * 4, i as u32);
    }

    Ok(next_io_va)
}

/* =========================================================================
 * Power & Thermal Controller (G13/G14G 0x6c48, G14X 0x9c68)
 * ========================================================================= */

const fn relocate_common26_policy(off: usize) -> Option<usize> {
    if off < 0x009c {
        Some(off)
    } else if off >= 0x00a0 && off < 0x0200 {
        Some(off + 0x10)
    } else if off >= 0x09b8 && off < 0x295c {
        Some(off + 0x10)
    } else if off >= 0x2960 && off < 0x29c1 {
        Some(off + 0x29)
    } else if off >= 0x2a01 && off < 0x2a05 {
        Some(off + 0x8d)
    } else if off >= 0x2a08 && off < 0x2e5c {
        Some(off + 0x90)
    } else if off >= 0x2e6c && off < 0x2e70 {
        Some(off + 0x9c)
    } else if off >= 0x2e78 && off < 0x2e7c {
        Some(off + 0x74)
    } else if off >= 0x2f37 && off < 0x2f43 {
        Some(off - 0x2b)
    } else if off >= 0x2f43 && off < 0x2f53 {
        Some(off + 0x71)
    } else if off >= 0x2f58 && off < 0x3260 {
        Some(off + 0x70)
    } else {
        None
    }
}

fn populate_controller_g14g(
    policy: &mut [u8],
    board: &V27_2BoardInput<'_>,
    temp_gen_va: u64,
    sensors0: u64,
    inventory0: u64,
) -> Result {
    let soc = board.soc;
    let pwr = board.pwr;
    if policy.len() < V27_2_CONTROLLER_G14G_BYTES || pwr.power_sample_period == 0 {
        return Err(EINVAL);
    }

    let period_ms = pwr.power_sample_period;
    let period_s = SoftF32::from_u32(period_ms).div(SoftF32::THOUSAND);
    let base_ps = pwr.perf_base_pstate;
    let max_ps = pwr.perf_max_pstate;
    let base_ps_scaled = 100 * base_ps;
    let max_ps_scaled = 100 * max_ps;
    let boost_ps_count = max_ps.saturating_sub(base_ps);

    let ppm_samples = pwr.ppm_filter_time_constant_ms / period_ms;
    let avg_pwr_samples = pwr.avg_power_filter_tc_ms / period_ms;
    if ppm_samples == 0 || avg_pwr_samples == 0 || pwr.avg_power_target_filter_tc == 0 {
        return Err(EINVAL);
    }

    let ppm_a = SoftF32::ONE.div(SoftF32::from_u32(ppm_samples));
    let ppm_a_neg = SoftF32::ONE.sub(ppm_a);
    let ppm_ki_dt = pwr.ppm_ki.mul(period_s);

    let perf_a = SoftF32::ONE.div(SoftF32::from_u32(pwr.perf_filter_time_constant.max(1)));
    let perf_a_neg = SoftF32::ONE.sub(perf_a);
    let perf_a2 = SoftF32::ONE.div(SoftF32::from_u32(pwr.perf_filter_time_constant2.max(1)));
    let perf_a2_neg = SoftF32::ONE.sub(perf_a2);
    let boost_k = SoftF32::from_u32(boost_ps_count).div(SoftF32::POINT_95);

    let fast_die0_ki_dt = pwr.fast_die0_integral_gain.mul(period_s);
    let avg_tgt_a = SoftF32::ONE.div(SoftF32::from_u32(pwr.avg_power_target_filter_tc));
    let avg_tgt_a_neg = SoftF32::ONE.sub(avg_tgt_a);
    let avg_pwr_a = SoftF32::ONE.div(SoftF32::from_u32(avg_pwr_samples));
    let avg_pwr_a_neg = SoftF32::ONE.sub(avg_pwr_a);
    let avg_pwr_ki_dt = pwr.avg_power_ki_only.mul(period_s);

    let se_a = SoftF32::ONE.div(SoftF32::from_u32(pwr.se_filter_time_constant.max(1)));
    let se_a_neg = SoftF32::ONE.sub(se_a);
    let se_a1 = SoftF32::ONE.div(SoftF32::from_u32(pwr.se_filter_time_constant_1.max(1)));
    let se_a1_neg = SoftF32::ONE.sub(se_a1);
    let se_ki_dt = pwr.se_ki.mul(period_s);
    let se_ki1_dt = pwr.se_ki_1.mul(period_s);

    put_u64(policy, 0x3b98, temp_gen_va);
    put_u64(policy, 0x3ba0, inventory0);

    for (src, val, width) in [
        (0x2270usize, u64::from(pwr.fast_die0_release_temp_cc), 4usize),
        (0x2268, sensors0, 8),
        (0x2294, u64::from(fast_die0_ki_dt.to_bits()), 4),
        (0x22a4, u64::from(pwr.fast_die0_proportional_gain.to_bits()), 4),
    ] {
        let at = relocate_common26_policy(src).ok_or(EINVAL)?;
        if width == 8 {
            put_u64(policy, at, val);
        } else {
            put_u32(policy, at, val as u32);
        }
    }

    for (at, val) in [
        (0x22d4usize, soc.da_unk_8cc),
        (0x2284, soc.da_unk_87c as u32),
        (0x2f30, soc.da_unk_e24),
        (0x2288, 4),
        (0x229c, SoftF32::ONE.to_bits()),
        (0x2f34, 1),
    ] {
        put_u32(policy, at, val);
    }
    put_u64(policy, 0x2f28, sensors0);
    put_u32(policy, 0x3ba8, 1);
    put_shared3(policy, CONTROLLER_SHARED3_OFF, soc)?;

    /* Warm-restart operands. */
    for (at, val) in [(0x9cusize, 1u32), (0xa0, 1), (0xa4, base_ps), (0xa8, 1)] {
        put_u32(policy, at, val);
    }

    for (src, bits) in [
        (0x04usize, pwr.pwr_sample_period_aic_clks),
        (0x08, pwr.pwr_sample_period_aic_clks),
        (0x2c, base_ps),
        (0x30, base_ps),
        (0x9f0, pwr.pwr_min_duty_cycle),
        (0xb5c, pwr.perf_integral_gain.to_bits()),
        (0xb60, pwr.perf_integral_gain2.to_bits()),
        (0xb6c, pwr.perf_proportional_gain.to_bits()),
        (0xb70, pwr.perf_proportional_gain2.to_bits()),
    ] {
        let dst = relocate_common26_policy(src).ok_or(EINVAL)?;
        put_u32(policy, dst, bits);
    }

    if pwr.pwr_controller_from_dt {
        if pwr.pwr_filter_time_constant == 0 || pwr.max_power_mw == 0 {
            return Err(EINVAL);
        }
        let pwr_a = SoftF32::ONE.div(SoftF32::from_u32(pwr.pwr_filter_time_constant));
        let pwr_a_neg = SoftF32::ONE.sub(pwr_a);
        let max_pwr_f = SoftF32::from_u32(pwr.max_power_mw);
        let pstate_k = SoftF32::from_u32(max_ps_scaled).neg().div(max_pwr_f);
        for (at, val) in [
            (0x9c8usize, 625u32),
            (0x9d4, pwr_a_neg.to_bits()),
            (0x9dc, pwr_a.to_bits()),
            (0x9e4, pwr.pwr_integral_gain.to_bits()),
            (0x9ec, SoftF32::from_i32(pwr.pwr_integral_min_clamp).to_bits()),
            (0x9f0, max_pwr_f.to_bits()),
            (0x9f4, pwr.pwr_proportional_gain.to_bits()),
            (0x9fc, pstate_k.to_bits()),
            (0xa04, max_ps_scaled),
            (0xa08, max_ps_scaled),
            (0xa14, pwr.max_power_mw),
        ] {
            put_u32(policy, at, val);
        }
    }

    let max_pwr_f = SoftF32::from_u32(pwr.max_power_mw);
    for (at, val) in [
        (0x50usize, 100u32),
        (0xa80, ppm_samples * 4),
        (0xa8c, ppm_a_neg.to_bits()),
        (0xa94, ppm_a.to_bits()),
        (0xa9c, ppm_ki_dt.to_bits()),
        (0xaa8, SoftF32::SIXTY_FIVE_K.to_bits()),
        (0xaac, pwr.ppm_kp.to_bits()),
        (0xab8, pwr.pwr_min_duty_cycle),
        (0xabc, max_ps_scaled),
        (0xacc, pwr.max_power_mw),
        (0xad8, ppm_samples),
        (0x2200, SoftF32::SIXTY_FIVE_K.to_bits()),
        (0xa48, max_ps_scaled),
        (0xb38, pwr.perf_tgt_utilization),
        (0xb40, pwr.perf_boost_min_util),
        (0xb44, pwr.perf_boost_ce_step),
        (0xb48, pwr.perf_reset_iters),
        (0xb4c, 1),
        (0xb50, 6),
        (0xb54, 1),
        (0xb58, pwr.perf_filter_drop_threshold),
        (0xb5c, perf_a_neg.to_bits()),
        (0xb60, perf_a2_neg.to_bits()),
        (0xb64, perf_a.to_bits()),
        (0xb68, perf_a2.to_bits()),
        (0xb74, SoftF32::from_i32(pwr.perf_integral_min_clamp).to_bits()),
        (0xb78, SoftF32::NINETY_FIVE.to_bits()),
        (0xb84, boost_k.to_bits()),
        (0xb88, base_ps_scaled),
        (0xb8c, max_ps_scaled),
        (0xb90, base_ps_scaled),
        (0xb9c, pwr.perf_tgt_utilization),
        (0xbd0, base_ps_scaled),
        (0x2204, SoftF32::from_u32(pwr.pwr_min_duty_cycle).to_bits()),
        (0x2208, SoftF32::from_u32(max_ps_scaled).to_bits()),
        (0x220c, pwr.max_freq_mhz),
        (0x22b0, SoftF32::SIXTY_FIVE_K.to_bits()),
        (0x22c0, pwr.pwr_min_duty_cycle),
        (0x22c4, max_ps_scaled),
        (0x22c8, max_ps_scaled),
        (0x2308, max_ps_scaled),
        (0x28e8, 0),
        (0x28f0, pwr.max_power_mw),
        (0x28f4, pwr.max_power_mw),
        (0x28f8, pwr.max_power_mw),
        (0x2904, avg_tgt_a_neg.to_bits()),
        (0x2908, avg_tgt_a.to_bits()),
        (0x29f0, avg_pwr_a_neg.to_bits()),
        (0x29f8, avg_pwr_a.to_bits()),
        (0x2a00, avg_pwr_ki_dt.to_bits()),
        (0x2a0c, SoftF32::SIXTY_FIVE_K.to_bits()),
        (0x222c, max_ps_scaled),
        (0x2880, max_ps_scaled),
        (0x2a10, pwr.avg_power_kp.to_bits()),
        (0x2a1c, pwr.avg_power_min_duty_cycle),
        (0x2a20, max_ps_scaled),
        (0x2a2c, max_pwr_f.to_bits()),
        (0x2a30, pwr.max_power_mw),
        (0x2b80, se_a_neg.to_bits()),
        (0x2b84, se_a1_neg.to_bits()),
        (0x2b88, se_a.to_bits()),
        (0x2b8c, se_a1.to_bits()),
        (0x2b90, se_ki_dt.to_bits()),
        (0x2b94, se_ki1_dt.to_bits()),
        (0x2b9c, SoftF32::SIXTY_FIVE_K.to_bits()),
        (0x2ba0, pwr.se_kp.to_bits()),
        (0x2ba4, pwr.se_kp_1.to_bits()),
        (0x2bac, 100),
        (0x2bb0, max_ps_scaled),
        (0x2c10, 8000),
        (0x2c14, 4),
        (0x2c28, pwr.se_reset_criteria),
        (0x6ac8, 1),
    ] {
        put_u32(policy, at, val);
    }
    put_u64(
        policy,
        0xae0,
        u64::from(ppm_samples) * u64::from(pwr.pwr_sample_period_aic_clks),
    );
    Ok(())
}

/// Populate the power/thermal controller buffer (`layout.controller_bytes`)
/// in the family's layout (relocating from G14G runs, installing `dpe_ppt`,
/// per-sensor coefficients, and second-die masks where applicable).
#[inline(never)]
pub(crate) fn populate_v27_2_controller(
    board: &V27_2BoardInput<'_>,
    temp_gen_va: u64,
    policy: &mut [u8],
) -> Result {
    let soc = board.soc;
    let layout = soc.layout;
    if policy.len() < layout.controller_bytes {
        return Err(EINVAL);
    }
    let sensors = soc.fast_sensor_mask;
    let inventory = soc.fast_sensor_mask_alt;
    if !v27_2_abi::sensor_masks_valid(
        sensors,
        inventory,
        layout.sensor_entries,
        layout.die1_words.is_some(),
    ) {
        return Err(EINVAL);
    }

    let mut g14g: KVec<u8> = KVec::with_capacity(V27_2_CONTROLLER_G14G_BYTES, GFP_KERNEL)?;
    g14g.resize(V27_2_CONTROLLER_G14G_BYTES, 0, GFP_KERNEL)?;
    populate_controller_g14g(&mut g14g, board, temp_gen_va, sensors[0], inventory[0])?;

    for run in layout.controller {
        let dst_start = run.start.checked_add(run.delta).ok_or(EOVERFLOW)?;
        let dst_end = run.end.checked_add(run.delta).ok_or(EOVERFLOW)?;
        let src = g14g.get(run.start..run.end).ok_or(EINVAL)?;
        let dst = policy.get_mut(dst_start..dst_end).ok_or(EINVAL)?;
        dst.copy_from_slice(src);
    }

    if let Some((at, _)) = layout.dpe_ppt {
        let dst = policy
            .get_mut(at..at + v27_2_abi::DPE_PPT_BYTES)
            .ok_or(EINVAL)?;
        build_dpe_ppt(soc, board.pwr.perf_states, dst)?;
    }

    if !soc.unk_coef_a.is_empty() && !soc.unk_coef_b.is_empty() {
        let [a1, a2, b1, b2] = layout.coefficients;
        let per_cluster = (soc.max_num_cores as usize).next_power_of_two();
        for (at, coef) in [
            (a1, soc.unk_coef_a),
            (a2, soc.unk_coef_a),
            (b1, soc.unk_coef_b),
            (b2, soc.unk_coef_b),
        ] {
            for sid in 0..layout.sensor_entries.min(128) {
                if (sensors[sid / 64] & (1u64 << (sid % 64))) == 0 {
                    continue;
                }
                let val = v27_2_abi::sensor_coefficient(coef, sid, per_cluster).ok_or(EINVAL)?;
                put_u32(policy, at + 4 * sid, val);
            }
        }
    } else if !soc.is_g13 {
        return Err(EINVAL);
    }

    if let Some([fast1, alarm1, inv1]) = layout.die1_words {
        put_u64(policy, fast1, sensors[1]);
        put_u64(policy, alarm1, sensors[1]);
        put_u64(policy, inv1, inventory[1]);
    }
    Ok(())
}

/* =========================================================================
 * Globals, Power Record, Control Region, Directory & FwRoot Builders
 * ========================================================================= */

/// Populate the shared Globals buffer (`layout.globals_bytes`) including
/// `#6047` `GLOBALS_PROGRESS` watchdog, shared power tables / G14X DPE mirror,
/// and `fwutil_tunables`.
#[inline(never)]
pub(crate) fn populate_v27_2_globals(board: &V27_2BoardInput<'_>, data: &mut [u8]) -> Result {
    let soc = board.soc;
    let layout = soc.layout;
    let pwr = board.pwr;
    if data.len() < layout.globals_bytes {
        return Err(EINVAL);
    }
    let at = |offset: usize| layout.globals_at(offset).ok_or(EINVAL);

    for (off, val) in [
        (0x58usize, soc.global_unk_54),
        (0x5a, 0x28),
        (0x5c, 0xffff),
    ] {
        put_u16(data, at(off)?, val);
    }
    put_u32(data, at(0x6e)?, 1);

    let ceiling = pwr.perf_max_pstate * 100;
    if soc.is_g13 {
        for (off, val) in [
            (0x30usize, 1u32),
            (0x38, 1),
            (0x40, 120),
            (0x60, 0x1_0000),
            (0x64, 0x1_0000),
            (0x68, 0x3_0000),
            (0x84, pwr.max_power_mw),
            (0x88, ceiling),
            (0x8c, ceiling),
            (0x98, ceiling),
            (0x128, u32::MAX),
            (0x18c, soc.shared1_a4),
            (0x7ec, 1),
            (0x7f0, 1),
            (0x7f4, 100),
            (0x7f8, 100),
            (0x990, 400_000),
            (0x9a4, 1),
            (0x9d0, 1),
            (0x9d8, 50),
            (0xe08, 250),
            (0xe2c, 1),
        ] {
            put_u32(data, off, val);
        }
        data[0xec..0x128].fill(0xff);
        let _ = put_shared2(data, GLOBALS_SHARED2_OFF, soc, pwr.perf_states)?;
    } else {
        for (off, val) in [
            (0x84usize, pwr.max_power_mw),
            (0x88, ceiling),
            (0x8c, ceiling),
            (0x98, ceiling),
        ] {
            put_u32(data, at(off)?, val);
        }
        if layout.globals_shared_tables {
            put_shared1(data, GLOBALS_SHARED1_OFF, soc)?;
            let _ = put_shared2(data, GLOBALS_SHARED2_OFF, soc, pwr.perf_states)?;
        }
        if let Some((_, mirror)) = layout.dpe_ppt {
            let mut ppt: KVec<u8> = KVec::with_capacity(v27_2_abi::DPE_PPT_BYTES, GFP_KERNEL)?;
            ppt.resize(v27_2_abi::DPE_PPT_BYTES, 0, GFP_KERNEL)?;
            build_dpe_ppt(soc, pwr.perf_states, &mut ppt)?;
            let start = v27_2_abi::DPE_PPT_SHARED1;
            data.get_mut(mirror + start..mirror + ppt.len())
                .ok_or(EINVAL)?
                .copy_from_slice(&ppt[start..]);
        }
        if let (Some(off), Some(tab)) = (layout.fwutil_tunables, soc.global_tab) {
            let tunables = v27_2_abi::fwutil_tunables(tab).ok_or(EINVAL)?;
            data.get_mut(off..off + tunables.len())
                .ok_or(EINVAL)?
                .copy_from_slice(&tunables);
        }
    }

    for (off, val) in v27_2_abi::GLOBALS_PROGRESS {
        if let Some(target) = layout.globals_at(off) {
            put_u32(data, target, val);
        }
    }
    /* On G13 firmware 27.2, Globals +0x9c8 (cl_context_switch_timeout_ms) and +0x9cc
     * (cl_kill_timeout_ms) count in 1 ms ticks rather than 4 ms ticks, so 750 kills
     * legitimate 1.5 s compute dispatches under contention (`compute.starve` / `mix.wedge`). */
    if soc.is_g13 {
        for (off, val) in [(0x9c8usize, 2500u32), (0x9cc, G13_COMPUTE_KILL_MS)] {
            if let Some(target) = layout.globals_at(off) {
                put_u32(data, target, val);
            }
        }
    }
    Ok(())
}

/// Populate the shared Power record (`0x6a0` bytes). On G14, mirrors thermal
/// words from the already-populated `controller` slice.
#[inline(never)]
pub(crate) fn populate_v27_2_power(
    board: &V27_2BoardInput<'_>,
    controller: &[u8],
    data: &mut [u8],
) -> Result {
    let soc = board.soc;
    let layout = soc.layout;
    let pwr = board.pwr;
    if data.len() < V27_2_POWER_BYTES || pwr.power_sample_period == 0 {
        return Err(EINVAL);
    }
    let period = pwr.power_sample_period;
    let dt = SoftF32::from_u32(period).div(SoftF32::THOUSAND);

    if soc.is_g13 {
        let zone = pwr.power_zones.first();
        for (at, val) in [
            (0x0cusize, 0u32),
            (0x10, pwr.avg_power_filter_tc_ms / period),
            (0x14, pwr.avg_power_ki_only.mul(dt).to_bits()),
            (0x18, pwr.avg_power_kp.to_bits()),
            (0x1c, pwr.avg_power_min_duty_cycle),
            (0x20, pwr.avg_power_target_filter_tc),
            (0x24, zone.map_or(0, |z| z.target)),
            (
                0x28,
                zone.map_or(0, |z| z.target.saturating_sub(z.target_offset)),
            ),
            (0x2c, zone.map_or(0, |z| z.filter_tc)),
            (0xc8, soc.da_unk_8cc),
            (0xcc, 8000),
            (0xd0, soc.da_unk_87c as u32),
            (0xd8, pwr.fast_die0_proportional_gain.to_bits()),
            (0xdc, pwr.fast_die0_integral_gain.mul(dt).to_bits()),
            (0xf0, 9900),
            (0xf4, 200),
            (0x108, SoftF32::HUNDRED.to_bits()),
            (0x10c, SoftF32::FOUR_HUNDRED.to_bits()),
            (0x110, 200),
            (0x12c, pwr.max_power_mw),
            (0x130, pwr.ppm_kp.to_bits()),
            (0x134, pwr.ppm_ki.mul(dt).to_bits()),
            (0x5e0, 1),
            (0x5e4, 0x1b),
            (0x624, SoftF32::FIFTEEN.to_bits()),
            (0x628, SoftF32::FIVE.to_bits()),
            (0x62c, 32),
            (0x630, pwr.perf_max_pstate * 100),
            (0x640, 500),
            (0x68c, 1),
        ] {
            put_u32(data, at, val);
        }
    } else {
        for (at, val) in [
            (0x12cusize, pwr.max_power_mw),
            (0x130, pwr.ppm_kp.to_bits()),
            (0x134, pwr.ppm_ki.mul(dt).to_bits()),
            (0x10, pwr.avg_power_filter_tc_ms / period),
            (0x14, pwr.avg_power_ki_only.mul(dt).to_bits()),
            (0x18, pwr.avg_power_kp.to_bits()),
            (0x1c, pwr.avg_power_min_duty_cycle),
            (0x20, pwr.avg_power_target_filter_tc),
        ] {
            put_u32(data, at, val);
        }
        put_shared3(data, POWER_SHARED3_OFF, soc)?;
        for (dst, src) in [
            (0xc8usize, 0x22d4usize),
            (0xcc, 0x2280),
            (0xd0, 0x2284),
            (0xd4, 0x22cc),
            (0xd8, 0x22b4),
            (0xdc, 0x22a4),
        ] {
            let src_at = layout.controller_at(src).ok_or(EINVAL)?;
            let word = controller.get(src_at..src_at + 4).ok_or(EINVAL)?;
            data[dst..dst + 4].copy_from_slice(word);
        }
    }
    Ok(())
}

/// Populate the shared Control region (`layout.control_bytes`): installs the
/// cache-flush ring pointers and sets `install_request = 1`.
#[inline(never)]
pub(crate) fn populate_v27_2_control(
    layout: &Layout,
    flush_state_va: u64,
    flush_entries_va: u64,
    ctrl: &mut [u8],
) -> Result {
    if ctrl.len() < layout.control_bytes {
        return Err(EINVAL);
    }
    write_v27_2_flush_ring(ctrl, layout.flush_ring, flush_state_va, flush_entries_va)?;
    put_u32(ctrl, layout.install_request, 1);
    Ok(())
}

/// Addresses of all sub-objects referenced by the 27.2 channel directory.
#[derive(Copy, Clone, Debug)]
pub(crate) struct V27_2DirectoryAddrs {
    pub(crate) channels: [u64; V27_2_CHANNEL_COUNT],
    pub(crate) hardware_va: u64,
    pub(crate) record_vas: [u64; 5],
    pub(crate) controller_va: u64,
    pub(crate) ids_va: u64,
    /// Required when `layout.pb_descriptor == true`; ignored otherwise.
    pub(crate) pb_descriptor_va: u64,
    pub(crate) buffer_mgr_ctl_low_va: u64,
    pub(crate) buffer_mgr_ctl_high_va: u64,
    pub(crate) log_payloads_va: u64,
}

/// Populate the `0x4c8`-byte 27.2 channel directory (`runtime_pointers`).
pub(crate) fn populate_v27_2_directory(
    layout: &Layout,
    addrs: &V27_2DirectoryAddrs,
    dir: &mut [u8],
) -> Result {
    if dir.len() < V27_2_DIRECTORY_BYTES
        || addrs.hardware_va == 0
        || addrs.controller_va == 0
        || addrs.ids_va == 0
        || addrs.buffer_mgr_ctl_low_va == 0
        || addrs.buffer_mgr_ctl_high_va == 0
        || addrs.log_payloads_va == 0
    {
        return Err(EINVAL);
    }
    write_v27_2_channels(dir, &addrs.channels)?;
    put_u64(dir, 0, addrs.hardware_va);

    for (&(offset, _), &va) in layout.records.iter().zip(addrs.record_vas.iter()) {
        if va == 0 {
            return Err(EINVAL);
        }
        put_u64(dir, offset, va);
        if offset == 0x10 {
            put_u64(dir, 0x08, va);
        }
    }
    put_u64(dir, layout.controller_pointer, addrs.controller_va);

    put_u64(dir, 0x2c8, addrs.ids_va);
    if layout.pb_descriptor {
        if addrs.pb_descriptor_va == 0 {
            return Err(EINVAL);
        }
        put_u64(dir, 0x2d0, addrs.pb_descriptor_va);
        put_u64(dir, 0x2d8, addrs.pb_descriptor_va);
    } else {
        put_u64(dir, 0x2d0, addrs.ids_va + 0x1000);
        put_u64(dir, 0x2d8, addrs.ids_va + 0x1300);
    }

    put_u64(dir, 0x2e0, addrs.buffer_mgr_ctl_low_va);
    put_u64(dir, 0x2e8, addrs.buffer_mgr_ctl_high_va);
    dir[layout.directory_marker] = 0xff;
    if layout.firmware_log {
        put_u32(dir, 0x250, 1);
    }
    put_u64(dir, 0x200, addrs.log_payloads_va);
    Ok(())
}

/// Root pointer addresses for `InitDataG14V27_2` (`FwRoot`, `0xc8` bytes).
#[derive(Copy, Clone, Debug)]
pub(crate) struct V27_2RootAddrs {
    pub(crate) boot_page_va: u64,
    pub(crate) directory_va: u64,
    pub(crate) globals_va: u64,
    pub(crate) status_va: u64,
    pub(crate) control_va: u64,
    pub(crate) power_va: u64,
    pub(crate) extra_va: u64,
}

fn fill_uat_level(shift: u8, entries: u16, pa_mask: u64) -> FwUatLevel {
    FwUatLevel {
        config: [8, PAGE_SHIFT as u8, PAGE_SHIFT as u8, shift],
        entries: entries.to_le(),
        page_size: (PAGE_SIZE as u16).to_le(),
        unk_08: 1u64.to_le(),
        pa_mask: pa_mask.to_le(),
        va_mask: ((u64::from(entries) - 1) << shift).to_le(),
    }
}

/// Populate the `0xc8`-byte G13/G14 firmware 27.2 `FwRoot` structure.
pub(crate) fn populate_v27_2_root(
    hw_cfg: &HwConfigV27_2,
    layout: &Layout,
    addrs: &V27_2RootAddrs,
    dst: &mut [u8],
) -> Result {
    let sz = core::mem::size_of::<FwRoot>();
    if dst.len() < sz || hw_cfg.uat_ias_bits < 36 || hw_cfg.uat_oas_bits < 36 {
        return Err(EINVAL);
    }
    let l1_entries = 1u16 << (hw_cfg.uat_ias_bits - 36);
    let pa_mask = ((1u64 << hw_cfg.uat_oas_bits) - 1) & !((PAGE_SIZE as u64) - 1);
    let root = FwRoot {
        version: layout.firmware_word.to_le(),
        region_a_va: addrs.boot_page_va.to_le(),
        reserved_10: 0,
        main_config_va: addrs.directory_va.to_le(),
        region_c_va: addrs.globals_va.to_le(),
        role: 0,
        flag_2c: 1u32.to_le(),
        page_size: (PAGE_SIZE as u16).to_le(),
        page_bits: PAGE_SHIFT as u8,
        num_levels: 3,
        levels: [
            fill_uat_level(36, l1_entries, pa_mask),
            fill_uat_level(25, 2048, pa_mask),
            fill_uat_level(14, 2048, pa_mask),
        ],
        reserved_94: [0; 0x14],
        status_a_va: addrs.status_va.to_le(),
        status_b_va: addrs.control_va.to_le(),
        power_state_va: addrs.power_va.to_le(),
        dynamic_va: addrs.extra_va.to_le(),
    };
    // SAFETY: `FwRoot` is a `#[repr(C, packed)]` plain-old-data struct.
    let bytes = unsafe {
        core::slice::from_raw_parts(core::ptr::from_ref::<FwRoot>(&root).cast::<u8>(), sz)
    };
    dst[..sz].copy_from_slice(bytes);
    Ok(())
}
