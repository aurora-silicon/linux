// SPDX-License-Identifier: GPL-2.0-only

//! Hardware register tables and 60-slot MMIO descriptor encoder for G13/G14
//! Apple Silicon GPUs running firmware 27.2 (39-bit IAS, 40/42-bit OAS UAT):
//!   - T8103 (M1, G13G)
//!   - T6000 (M1 Pro, G13S) / T6001 (M1 Max, G13C) / T6002 (M1 Ultra, G13D)
//!   - T8112 (M2, G14G)
//!   - T6020 (M2 Pro, G14S) / T6021 (M2 Max, G14C) / T6022 (M2 Ultra, G14D)
//!
//! Pure data tables: per-SoC differences live here rather than in chip
//! conditionals across the runtime.

#![allow(dead_code)]

use kernel::prelude::*;

use crate::abi::{put_u32, put_u64, FwRegmapEntry};
use crate::chip::PAGE_SIZE;
use crate::uat::{Uat, PTE_FW_MMIO_RO, PTE_FW_MMIO_RW};
use crate::v27_2_abi::register_window_layout;

/// 39-bit IAS TTB1 kernel base VA (G13/G14).
pub(crate) const TTB1_BASE_39BIT: u64 = 0xffff_ff80_0000_0000;
/// 39-bit UAT kernel MMIO aperture start VA (`IOVA_KERN_MMIO_RANGE.start`).
pub(crate) const V27_2_MMIO_VA_BASE: u64 = 0xffff_ffaf_0000_0000;
/// 39-bit UAT kernel MMIO aperture end VA (`IOVA_KERN_MMIO_RANGE.end`).
pub(crate) const V27_2_MMIO_VA_END: u64 = 0xffff_ffb0_0000_0000;
/// 39-bit UAT firmware timestamp aperture base VA.
pub(crate) const V27_2_TIMESTAMP_VA_BASE: u64 = 0xffff_ffa1_8140_0000;

/// Hardware block offset of the 60-slot register map table (`TABLE_OFFSET`).
pub(crate) const V27_2_REGMAP_OFFSET: usize = 0x640;
/// Number of register map slots in the G13/G14 27.2 hardware block.
pub(crate) const V27_2_REGMAP_SLOTS: usize = 60;
/// Offset of `sgx_sram_ptr` in `HwDataBG14V27_2`.
pub(crate) const V27_2_SGX_SRAM_PTR_OFFSET: usize = 0xfa0;

/// Base of a window in the G13/G14 firmware 27.2 register table.
#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(crate) enum RegisterBaseV27_2 {
    /// Fixed SoC physical address.
    Physical(u64),
    /// Offset relative to the GPU's SGX MMIO resource (`reg` "sgx").
    Sgx(u64),
}

/// Die-to-die MMIO physical address stride on dual-die SoCs (T6002, T6022).
pub(crate) const DIE_STRIDE_V27_2: u64 = 0x20_0000_0000;

/// One record of the 60-slot G13/G14 firmware 27.2 register table.
#[derive(Copy, Clone, Debug)]
pub(crate) struct RegisterV27_2 {
    pub(crate) slot: usize,
    pub(crate) base: RegisterBaseV27_2,
    pub(crate) size: u32,
    /// Relative offset within SGX register space carried in the wire record.
    pub(crate) relative: u64,
    /// Where the window is mapped for firmware: `None` leaves the record
    /// unmapped, `Some(0)` allocates the next contiguous MMIO VA, and
    /// `Some(offset)` maps at `V27_2_MMIO_VA_BASE + offset`.
    pub(crate) install: Option<u64>,
    /// Non-zero on dual-die contiguous windows: physical stride between die 0
    /// and die 1 (`DIE_STRIDE_V27_2`).
    pub(crate) die_stride: u64,
}

/// Per-SoC firmware 27.2 hardware configuration for G13/G14 GPUs.
#[derive(Copy, Clone, Debug)]
pub(crate) struct HwConfigV27_2 {
    pub(crate) chip_id: u32,
    pub(crate) name: &'static str,
    pub(crate) gpu_gen: u32,
    pub(crate) gpu_variant: u32,
    pub(crate) uat_ias_bits: u32,
    pub(crate) uat_oas_bits: u32,
    pub(crate) registers: &'static [RegisterV27_2],
    /// Bitmask of slots whose firmware mapping mode is read-write (`flag = 2`).
    pub(crate) writable: u64,
    /// Bitmask of active memory cache controllers (one bit per MCC), if the
    /// firmware programs MCW from the host hardware block.
    pub(crate) active_mccs: Option<u64>,
    /// Optional `(sgx_offset, size)` of Fender SRAM mapped separately at
    /// `sgx_sram_ptr` (`+0xfa0`).
    pub(crate) sram: Option<(u64, usize)>,
}

const fn reg(
    slot: usize,
    base: RegisterBaseV27_2,
    size: u32,
    relative: u64,
    install: Option<u64>,
) -> RegisterV27_2 {
    RegisterV27_2 {
        slot,
        base,
        size,
        relative,
        install,
        die_stride: 0,
    }
}

const fn reg_dual(
    slot: usize,
    base: RegisterBaseV27_2,
    size: u32,
    relative: u64,
    install: Option<u64>,
) -> RegisterV27_2 {
    RegisterV27_2 {
        slot,
        base,
        size,
        relative,
        install,
        die_stride: DIE_STRIDE_V27_2,
    }
}

const fn writable_mask_base(with_slot9: bool, with_t602x_extra: bool) -> u64 {
    let mut mask = 0u64;
    let mut slot = 0;
    while slot < V27_2_REGMAP_SLOTS {
        let rw = matches!(
            slot,
            0 | 2 | 3 | 5..=8 | 12 | 17 | 25..=27 | 31..=40 | 42..=48 | 52..=55 | 58
        ) || (with_slot9 && slot == 9)
            || (with_t602x_extra && matches!(slot, 11 | 18));
        if rw {
            mask |= 1u64 << slot;
        }
        slot += 1;
    }
    mask
}

const WRITABLE_T8103: u64 = writable_mask_base(false, false);
const WRITABLE_T8112_T600X: u64 = writable_mask_base(true, false);
const WRITABLE_T6002: u64 = WRITABLE_T8112_T600X | (1u64 << 13);
const WRITABLE_T602X: u64 = writable_mask_base(true, true);
const WRITABLE_T6022: u64 = WRITABLE_T602X | (1u64 << 13);

const REGISTERS_T8103: &[RegisterV27_2] = {
    use RegisterBaseV27_2::{Physical, Sgx};
    &[
        reg(0, Physical(0x23b104000), 0x4000, 0, None),
        reg(1, Physical(0x23b2e8000), 0x1000, 0, Some(0)),
        reg(2, Physical(0x23bc00000), 0x1000, 0, Some(0)),
        reg(3, Physical(0x200004000), 0x50000, 0, None),
        reg(5, Physical(0x23b738000), 0x1000, 0, Some(0)),
        reg(12, Physical(0x26b45c000), 0x4000, 0, None),
        reg(17, Sgx(0), 0x20000, 0, Some(0)),
        reg(31, Sgx(0xd04000), 0xc000, 0xd04000, Some(0)),
        reg(32, Sgx(0xd61000), 0x1000, 0xd61000, Some(0)),
        reg(34, Sgx(0xd10000), 0x4000, 0xd10000, Some(0)),
        reg(37, Sgx(0xe10000), 0x1000, 0xe10000, Some(0)),
        reg(38, Sgx(0xd18000), 0x4000, 0xd18000, Some(0)),
        reg(40, Sgx(0xd00000), 0x4000, 0xd00000, Some(0)),
        reg(44, Sgx(0xd80000), 0x5000, 0, Some(0)),
    ]
};

const REGISTERS_T6000: &[RegisterV27_2] = {
    use RegisterBaseV27_2::{Physical, Sgx};
    &[
        reg(0, Physical(0x28e104000), 0x4000, 0, Some(0)),
        reg(1, Physical(0x28e488000), 0x4000, 0, Some(0)),
        reg(3, Physical(0x200004000), 0x14000, 0, None),
        reg(6, Physical(0x2643c4000), 0x1000, 0, Some(0)),
        reg(9, Physical(0x28e3d0000), 0x1000, 0, Some(0x10_0000)),
        reg(10, Physical(0x28e3c0000), 0x2000, 0, Some(0)),
        reg(12, Physical(0x28545c000), 0x4000, 0, None),
        reg(17, Sgx(0), 0x20000, 0, Some(0)),
        reg(31, Sgx(0xd04000), 0xc000, 0xd04000, Some(0)),
        reg(32, Sgx(0xd61000), 0x1000, 0xd61000, Some(0)),
        reg(34, Sgx(0xd10000), 0x4000, 0xd10000, Some(0)),
        reg(37, Sgx(0xe10000), 0x1000, 0xe10000, Some(0)),
        reg(38, Sgx(0xd18000), 0x4000, 0xd18000, Some(0)),
        reg(40, Sgx(0xd00000), 0x4000, 0xd00000, Some(0)),
        reg(44, Sgx(0xd80000), 0x8000, 0, Some(0)),
    ]
};

const REGISTERS_T6001: &[RegisterV27_2] = {
    use RegisterBaseV27_2::{Physical, Sgx};
    &[
        reg(0, Physical(0x28e104000), 0x4000, 0, Some(0)),
        reg(1, Physical(0x28e494000), 0x4000, 0, Some(0)),
        reg(3, Physical(0x200004000), 0x14000, 0, None),
        reg(6, Physical(0x2643c4000), 0x1000, 0, Some(0)),
        reg(9, Physical(0x28e3d0000), 0x1000, 0, Some(0x10_0000)),
        reg(10, Physical(0x28e3c0000), 0x2000, 0, Some(0)),
        reg(12, Physical(0x28545c000), 0x4000, 0, None),
        reg(17, Sgx(0), 0x20000, 0, Some(0)),
        reg(31, Sgx(0xd04000), 0xc000, 0xd04000, Some(0)),
        reg(32, Sgx(0xd61000), 0x1000, 0xd61000, Some(0)),
        reg(34, Sgx(0xd10000), 0x4000, 0xd10000, Some(0)),
        reg(37, Sgx(0xe10000), 0x1000, 0xe10000, Some(0)),
        reg(38, Sgx(0xd18000), 0x4000, 0xd18000, Some(0)),
        reg(40, Sgx(0xd00000), 0x4000, 0xd00000, Some(0)),
        reg(44, Sgx(0xd80000), 0x8000, 0, Some(0)),
    ]
};

const REGISTERS_T6002: &[RegisterV27_2] = {
    use RegisterBaseV27_2::{Physical, Sgx};
    &[
        reg(0, Physical(0x28e104000), 0x4000, 0, Some(0)),
        reg_dual(1, Physical(0x28e494000), 0x4000, 0, Some(0)),
        reg(3, Physical(0x200004000), 0x14000, 0, None),
        reg(6, Physical(0x2643c4000), 0x1000, 0, Some(0)),
        reg(7, Physical(0x22643c4000), 0x1000, 0, Some(0)),
        reg(9, Physical(0x28e3d0000), 0x1000, 0, Some(0x10_0000)),
        reg(10, Physical(0x28e3c0000), 0x2000, 0, Some(0)),
        reg(12, Physical(0x28545c000), 0x4000, 0, None),
        reg(13, Physical(0x228545c000), 0x4000, 0, None),
        reg(17, Sgx(0), 0x20000, 0, Some(0)),
        reg(31, Sgx(0xd04000), 0xc000, 0xd04000, Some(0)),
        reg(32, Sgx(0xd61000), 0x1000, 0xd61000, Some(0)),
        reg(34, Sgx(0xd10000), 0x4000, 0xd10000, Some(0)),
        reg(37, Sgx(0xe10000), 0x1000, 0xe10000, Some(0)),
        reg(38, Sgx(0xd18000), 0x4000, 0xd18000, Some(0)),
        reg(40, Sgx(0xd00000), 0x4000, 0xd00000, Some(0)),
        reg(44, Sgx(0xd80000), 0x8000, 0, Some(0)),
    ]
};

const REGISTERS_T8112: &[RegisterV27_2] = {
    use RegisterBaseV27_2::{Physical, Sgx};
    &[
        reg(0, Physical(0x23b0c4000), 0x4000, 0, None),
        reg(1, Physical(0x23b2c0000), 0x1000, 0, Some(0)),
        reg(3, Physical(0x200f04000), 0x18000, 0, None),
        reg(8, Physical(0x27d050000), 0x4000, 0, None),
        reg(9, Physical(0x23b3d0000), 0x1000, 0, Some(0x10_0000)),
        reg(10, Physical(0x23b3c0000), 0x1000, 0, Some(0)),
        reg(12, Physical(0x26b45c000), 0x4000, 0, None),
        reg(17, Sgx(0), 0x20000, 0, Some(0)),
        reg(31, Sgx(0xd04000), 0xc000, 0xd04000, Some(0)),
        reg(32, Sgx(0xd61000), 0x1000, 0xd61000, Some(0)),
        reg(33, Sgx(0xe0c000), 0x4000, 0xe0c000, Some(0)),
        reg(34, Sgx(0xd10000), 0x4000, 0xd10000, Some(0)),
        reg(37, Sgx(0xe10000), 0x1000, 0xe10000, Some(0)),
        reg(40, Sgx(0xd00000), 0x4000, 0xd00000, Some(0)),
        reg(44, Sgx(0xd80000), 0x8000, 0, Some(0)),
    ]
};

const REGISTERS_T6020: &[RegisterV27_2] = {
    use RegisterBaseV27_2::{Physical, Sgx};
    &[
        reg(0, Physical(0x28e106000), 0x4000, 0, Some(0)),
        reg(1, Physical(0x28e460000), 0x4000, 0, Some(0)),
        reg(3, Physical(0x2001c4000), 0x18000, 0, None),
        reg(4, Physical(0x28e118000), 0x4000, 0, Some(0)),
        reg(9, Physical(0x28e3d0000), 0x4000, 0, Some(0x10_0000)),
        reg(10, Physical(0x28e3c0000), 0x4000, 0, Some(0)),
        reg(11, Physical(0x28e3d8000), 0x4000, 0, Some(0)),
        reg(12, Physical(0x28545c000), 0x4000, 0, None),
        reg(17, Sgx(0), 0x20000, 0, Some(0)),
        reg(18, Sgx(0xeac000), 0x4000, 0, Some(0)),
        reg(31, Sgx(0xd04000), 0x8000, 0xd04000, Some(0)),
        reg(33, Sgx(0xd50000), 0x4000, 0xd50000, Some(0)),
        reg(34, Sgx(0xd10000), 0x4000, 0xd10000, Some(0)),
        reg(36, Sgx(0xd40000), 0x4000, 0xd40000, Some(0)),
        reg(37, Sgx(0xd60000), 0x20000, 0xd60000, Some(0)),
        reg(38, Sgx(0xd44000), 0x4000, 0xd44000, Some(0)),
        reg(39, Sgx(0xd4c000), 0x200, 0xd4c000, Some(0)),
        reg(40, Sgx(0xe40000), 0x4000, 0xe40000, Some(0)),
        reg(42, Sgx(0xe00000), 0x4000, 0xe00000, Some(0)),
        reg(44, Sgx(0xe08000), 0x8000, 0, Some(0)),
    ]
};

const REGISTERS_T6021: &[RegisterV27_2] = {
    use RegisterBaseV27_2::{Physical, Sgx};
    &[
        reg(0, Physical(0x28e106000), 0x4000, 0, Some(0)),
        reg(1, Physical(0x28e478000), 0x4000, 0, Some(0)),
        reg(3, Physical(0x2001c4000), 0x18000, 0, None),
        reg(4, Physical(0x28e118000), 0x4000, 0, Some(0)),
        reg(9, Physical(0x28e3d0000), 0x4000, 0, Some(0x10_0000)),
        reg(10, Physical(0x28e3c0000), 0x4000, 0, Some(0)),
        reg(11, Physical(0x28e3d8000), 0x4000, 0, Some(0)),
        reg(12, Physical(0x28545c000), 0x4000, 0, None),
        reg(17, Sgx(0), 0x20000, 0, Some(0)),
        reg(18, Sgx(0xeac000), 0x4000, 0, Some(0)),
        reg(31, Sgx(0xd04000), 0x8000, 0xd04000, Some(0)),
        reg(33, Sgx(0xd50000), 0x4000, 0xd50000, Some(0)),
        reg(34, Sgx(0xd10000), 0x4000, 0xd10000, Some(0)),
        reg(36, Sgx(0xd40000), 0x4000, 0xd40000, Some(0)),
        reg(37, Sgx(0xd60000), 0x20000, 0xd60000, Some(0)),
        reg(38, Sgx(0xd44000), 0x4000, 0xd44000, Some(0)),
        reg(39, Sgx(0xd4c000), 0x200, 0xd4c000, Some(0)),
        reg(40, Sgx(0xe40000), 0x4000, 0xe40000, Some(0)),
        reg(42, Sgx(0xe00000), 0x4000, 0xe00000, Some(0)),
        reg(44, Sgx(0xe08000), 0x8000, 0, Some(0)),
    ]
};

const REGISTERS_T6022: &[RegisterV27_2] = {
    use RegisterBaseV27_2::{Physical, Sgx};
    &[
        reg(0, Physical(0x28e106000), 0x4000, 0, Some(0)),
        reg_dual(1, Physical(0x28e478000), 0x4000, 0, Some(0)),
        reg(3, Physical(0x2001c4000), 0x18000, 0, None),
        reg(4, Physical(0x28e118000), 0x4000, 0, Some(0)),
        reg(9, Physical(0x28e3d0000), 0x4000, 0, Some(0x10_0000)),
        reg(10, Physical(0x28e3c0000), 0x4000, 0, Some(0)),
        reg(11, Physical(0x28e3d8000), 0x4000, 0, Some(0)),
        reg(12, Physical(0x28545c000), 0x4000, 0, None),
        reg(13, Physical(0x228545c000), 0x4000, 0, None),
        reg(17, Sgx(0), 0x20000, 0, Some(0)),
        reg_dual(18, Sgx(0xeac000), 0x4000, 0, Some(0)),
        reg(31, Sgx(0xd04000), 0x8000, 0xd04000, Some(0)),
        reg(33, Sgx(0xd50000), 0x4000, 0xd50000, Some(0)),
        reg(34, Sgx(0xd10000), 0x4000, 0xd10000, Some(0)),
        reg(36, Sgx(0xd40000), 0x4000, 0xd40000, Some(0)),
        reg(37, Sgx(0xd60000), 0x20000, 0xd60000, Some(0)),
        reg(38, Sgx(0xd44000), 0x4000, 0xd44000, Some(0)),
        reg(39, Sgx(0xd4c000), 0x200, 0xd4c000, Some(0)),
        reg(40, Sgx(0xe40000), 0x4000, 0xe40000, Some(0)),
        reg(42, Sgx(0xe00000), 0x4000, 0xe00000, Some(0)),
        reg(44, Sgx(0xe08000), 0x8000, 0, Some(0)),
    ]
};

pub(crate) static V27_2_HW_CONFIGS: [HwConfigV27_2; 8] = [
    HwConfigV27_2 {
        chip_id: 0x8103,
        name: "Apple G13G (M1)",
        gpu_gen: 13,
        gpu_variant: b'G' as u32,
        uat_ias_bits: 39,
        uat_oas_bits: 40,
        registers: REGISTERS_T8103,
        writable: WRITABLE_T8103,
        active_mccs: None,
        sram: None,
    },
    HwConfigV27_2 {
        chip_id: 0x6000,
        name: "Apple G13S (M1 Pro)",
        gpu_gen: 13,
        gpu_variant: b'S' as u32,
        uat_ias_bits: 39,
        uat_oas_bits: 42,
        registers: REGISTERS_T6000,
        writable: WRITABLE_T8112_T600X,
        active_mccs: Some(0xf),
        sram: None,
    },
    HwConfigV27_2 {
        chip_id: 0x6001,
        name: "Apple G13C (M1 Max)",
        gpu_gen: 13,
        gpu_variant: b'C' as u32,
        uat_ias_bits: 39,
        uat_oas_bits: 42,
        registers: REGISTERS_T6001,
        writable: WRITABLE_T8112_T600X,
        active_mccs: Some(0xff),
        sram: None,
    },
    HwConfigV27_2 {
        chip_id: 0x6002,
        name: "Apple G13D (M1 Ultra)",
        gpu_gen: 13,
        gpu_variant: b'D' as u32,
        uat_ias_bits: 39,
        uat_oas_bits: 42,
        registers: REGISTERS_T6002,
        writable: WRITABLE_T6002,
        active_mccs: Some(0xffff),
        sram: None,
    },
    HwConfigV27_2 {
        chip_id: 0x8112,
        name: "Apple G14G (M2)",
        gpu_gen: 14,
        gpu_variant: b'G' as u32,
        uat_ias_bits: 39,
        uat_oas_bits: 40,
        registers: REGISTERS_T8112,
        writable: WRITABLE_T8112_T600X,
        active_mccs: None,
        sram: None,
    },
    HwConfigV27_2 {
        chip_id: 0x6020,
        name: "Apple G14S (M2 Pro)",
        gpu_gen: 14,
        gpu_variant: b'S' as u32,
        uat_ias_bits: 39,
        uat_oas_bits: 42,
        registers: REGISTERS_T6020,
        writable: WRITABLE_T602X,
        active_mccs: Some(0xf),
        sram: Some((0xd60000, 0x20000)),
    },
    HwConfigV27_2 {
        chip_id: 0x6021,
        name: "Apple G14C (M2 Max)",
        gpu_gen: 14,
        gpu_variant: b'C' as u32,
        uat_ias_bits: 39,
        uat_oas_bits: 42,
        registers: REGISTERS_T6021,
        writable: WRITABLE_T602X,
        active_mccs: Some(0xff),
        sram: Some((0xd60000, 0x20000)),
    },
    HwConfigV27_2 {
        chip_id: 0x6022,
        name: "Apple G14D (M2 Ultra)",
        gpu_gen: 14,
        gpu_variant: b'D' as u32,
        uat_ias_bits: 39,
        uat_oas_bits: 42,
        registers: REGISTERS_T6022,
        writable: WRITABLE_T6022,
        active_mccs: Some(0xffff),
        sram: Some((0xd60000, 0x20000)),
    },
];

pub(crate) fn lookup_v27_2_hw(chip_id: u32) -> Option<&'static HwConfigV27_2> {
    V27_2_HW_CONFIGS.iter().find(|c| c.chip_id == chip_id)
}

/// Populate the 60-slot G13/G14 firmware 27.2 MMIO register table inside `hw`
/// (`HwDataBG14V27_2`), optionally installing UAT mappings in `uat` and mapping
/// Fender SRAM at `sgx_sram_ptr` (`+0xfa0`) when `cfg.sram` is present.
///
/// Returns the next free MMIO VA cursor on success.
pub(crate) fn populate_v27_2_regmap(
    cfg: &HwConfigV27_2,
    sgx_base_pa: u64,
    sgx_size: u64,
    uat: Option<&Uat>,
    hw: &mut [u8],
) -> Result<u64> {
    let entry_sz = core::mem::size_of::<FwRegmapEntry>();
    let table_end = V27_2_REGMAP_OFFSET + V27_2_REGMAP_SLOTS * entry_sz;
    if hw.len() < table_end {
        return Err(EINVAL);
    }

    let slot_mode = |slot: usize| -> u32 {
        if slot < 64 && (cfg.writable & (1u64 << slot)) != 0 {
            2
        } else {
            0
        }
    };

    for slot in 0..V27_2_REGMAP_SLOTS {
        let off = V27_2_REGMAP_OFFSET + slot * entry_sz;
        put_u64(hw, off, 0);
        put_u64(hw, off + 0x08, 0);
        put_u32(hw, off + 0x10, 0);
        put_u32(hw, off + 0x14, 0);
        put_u64(hw, off + 0x18, 0);
        put_u32(hw, off + 0x20, slot_mode(slot));
        put_u32(hw, off + 0x24, 0);
    }

    let mut io_va = V27_2_MMIO_VA_BASE;
    for r in cfg.registers {
        if r.slot >= V27_2_REGMAP_SLOTS || r.size == 0 {
            return Err(EINVAL);
        }
        let Some(va_offset) = r.install else {
            continue;
        };
        let physical = match r.base {
            RegisterBaseV27_2::Physical(pa) => pa,
            RegisterBaseV27_2::Sgx(offset) => sgx_base_pa.checked_add(offset).ok_or(EOVERFLOW)?,
        };
        let win = register_window_layout(physical, r.size, r.die_stride, PAGE_SIZE - 1)
            .ok_or(EINVAL)?;
        let subpage = win.subpage as u64;
        let range_span = win.range_span as u64;
        let total_span = win.total_span as u64;
        let page_start = physical - subpage;
        let va = if va_offset == 0 {
            io_va
        } else {
            V27_2_MMIO_VA_BASE
                .checked_add(va_offset)
                .ok_or(EOVERFLOW)?
        };
        if va.checked_add(total_span).ok_or(EOVERFLOW)? > V27_2_MMIO_VA_END {
            return Err(ENOMEM);
        }
        let mode = slot_mode(r.slot);
        if let Some(u) = uat {
            let pte_attr = if mode == 2 {
                PTE_FW_MMIO_RW
            } else {
                PTE_FW_MMIO_RO
            };
            u.map_kernel_fw_range(va - TTB1_BASE_39BIT, page_start, range_span, pte_attr)?;
            if let Some(pa2) = win.second_physical {
                u.map_kernel_fw_range(
                    va - TTB1_BASE_39BIT + range_span,
                    pa2,
                    range_span,
                    pte_attr,
                )?;
            }
        }
        let off = V27_2_REGMAP_OFFSET + r.slot * entry_sz;
        put_u64(hw, off, physical);
        put_u64(hw, off + 0x08, va + subpage);
        put_u32(hw, off + 0x10, win.total_size);
        put_u32(hw, off + 0x14, win.range_size);
        put_u64(hw, off + 0x18, r.relative);
        put_u32(hw, off + 0x20, mode);
        put_u32(hw, off + 0x24, 0);

        if va_offset == 0 {
            io_va = io_va.checked_add(total_span).ok_or(EOVERFLOW)?;
        }
    }

    if let Some((offset, size)) = cfg.sram {
        if hw.len() < V27_2_SGX_SRAM_PTR_OFFSET + 8 {
            return Err(EINVAL);
        }
        let sram_end = offset.checked_add(size as u64).ok_or(EOVERFLOW)?;
        if sram_end > sgx_size
            || (offset & ((PAGE_SIZE as u64) - 1)) != 0
            || (size & (PAGE_SIZE - 1)) != 0
        {
            return Err(EINVAL);
        }
        if io_va.checked_add(size as u64).ok_or(EOVERFLOW)? > V27_2_MMIO_VA_END {
            return Err(ENOMEM);
        }
        if let Some(u) = uat {
            let sram_pa = sgx_base_pa.checked_add(offset).ok_or(EOVERFLOW)?;
            u.map_kernel_fw_range(io_va - TTB1_BASE_39BIT, sram_pa, size as u64, PTE_FW_MMIO_RW)?;
        }
        put_u64(hw, V27_2_SGX_SRAM_PTR_OFFSET, io_va);
        io_va = io_va.checked_add(size as u64).ok_or(EOVERFLOW)?;
    }

    Ok(io_va)
}
