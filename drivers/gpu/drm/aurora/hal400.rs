// SPDX-License-Identifier: GPL-2.0-only

//! HAL400 (Apple M6 / T8152 / G18G) UMA pool layout, descriptor packing,
//! parameter-buffer helpers, and deflake viewport initialization.
//!
//! Compute, render, and queue-configuration command encoding is shared with
//! M5/HAL300 in `cmd.rs`.

use kernel::prelude::*;

use crate::abi::{put_u32, put_u64};
use crate::chip::PAGE_SIZE;

pub(crate) const UMA_STATE_PREFIX_BYTES: usize = 0x7c;
pub(crate) const UMA_DESC_BYTES: usize = 0x80;
pub(crate) const UMA_POOL_CTRL_BYTES: usize = 0xa0;
pub(crate) const COMPUTE_CMD_BYTES: usize = 0x1020;
pub(crate) const TA_CMD_BYTES: usize = 0x980;
pub(crate) const FS_CMD_BYTES: usize = 0x2240;
pub(crate) const DEFLAKE_BYTES: usize = 0xc000;
pub(crate) const AUX_FB_BYTES: usize = 0x10000;

pub(crate) const UMA_MAX_BYTES: u64 = 0x8000_0000;
pub(crate) const UMA_BLOCK_BYTES: usize = 0x10_0000;
pub(crate) const DEFAULT_COMPUTE_BLOCKS: usize = 8;
pub(crate) const DEFAULT_RENDER_BLOCKS: usize = 24;
pub(crate) const DEFAULT_RESOURCE_WORD: u64 = 0x6_0010;
pub(crate) const MSAA4_FRAGMENT_RESOURCE_WORD: u64 = 0xd_0009;
pub(crate) const COMPUTE_CHUNK_COUNTERS: [u32; 2] = [0, 350];
pub(crate) const RENDER_CHUNK_COUNTERS: [u32; 2] = [0, 1451];
pub(crate) const RENDER_USC_REQUIRED: [u64; 2] = [0x7d_4000, 0x93_4000];
pub(crate) const ADDRESS_WINDOWS: [u64; 3] = [0xffff_0000_0000, 0x70_0000_0000, 0x71_0000_0000];

const UMA_BLOCK_LIST_BYTES: usize = 0x4000;
const UMA_MAX_USCS: u32 = 128;

macro_rules! wr {
    ($buf:expr; $($k:ident $off:expr => $val:expr),* $(,)?) => {{
        $(wr!(@one $buf, $k, $off, $val);)*
    }};
    (@one $b:expr, q, $o:expr, $v:expr) => { put_u64($b, $o, $v) };
    (@one $b:expr, d, $o:expr, $v:expr) => { put_u32($b, $o, $v) };
}

/// Inputs for one 0xa0-byte HAL400 UMA pool control record (`fl_ctrl`).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) struct PoolCtrl {
    pub(crate) stats_id: u64,
    pub(crate) grow_eng: u32,
    pub(crate) prio: u32,
    pub(crate) dir_gva: u64,
    pub(crate) dir_stride: u64,
    pub(crate) chunks: [u32; 2],
    pub(crate) list_gva: u64,
    pub(crate) blocks: u32,
    pub(crate) units_64k: u32,
    pub(crate) sma_mode: u32,
    pub(crate) preempt_gva: u64,
    pub(crate) preempt_val: u64,
    pub(crate) is_compute: bool,
    pub(crate) policy: u32,
}

/// Encode the 0xa0-byte HAL400 UMA pool control record (`+0x08` starts unbound).
pub(crate) fn encode_pool_ctrl(c: &PoolCtrl) -> [u8; UMA_POOL_CTRL_BYTES] {
    let mut b = [0u8; UMA_POOL_CTRL_BYTES];
    wr!(&mut b;
        q 0x00 => c.stats_id,
        d 0x08 => u32::MAX,
        d 0x0c => c.grow_eng,
        d 0x10 => c.prio,
        q 0x14 => c.dir_gva,
        q 0x1c => c.dir_stride,
        d 0x44 => c.chunks[1],
        d 0x48 => c.chunks[0],
        q 0x4c => c.list_gva,
        d 0x54 => c.blocks,
        d 0x58 => c.units_64k,
        d 0x7c => c.sma_mode,
        q 0x88 => c.preempt_gva,
        q 0x90 => c.preempt_val,
        d 0x98 => u32::from(c.is_compute),
        d 0x9c => c.policy,
    );
    b
}

/// Resolved HAL400 UMA directory and block-list span for a live shader-core count.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) struct UmaPlan {
    pub(crate) block_count: u32,
    pub(crate) dir_stride: u64,
    pub(crate) dir_bytes: u64,
    pub(crate) dir_resv: u64,
    pub(crate) dir_gpu_off: u64,
    pub(crate) init_pages: u32,
    pub(crate) block_list_off: usize,
    pub(crate) table_bytes: usize,
}

impl UmaPlan {
    /// Derive the 16 KiB-aligned sparse UMA directory and 1 MiB-aligned table span
    /// for `uscs` live shader cores. Returns `EINVAL` if `uscs` is unsupported.
    pub(crate) fn for_uscs(uscs: u32) -> Result<Self> {
        if uscs == 0 || uscs > UMA_MAX_USCS {
            return Err(EINVAL);
        }
        let page = PAGE_SIZE as u64;
        let units_64k = u32::try_from(UMA_MAX_BYTES >> 16).map_err(|_| EINVAL)?;
        let per_usc_units = units_64k.div_ceil(uscs);
        let raw_stride = u64::from(per_usc_units.checked_mul(512).ok_or(EINVAL)?);
        let dir_stride = (raw_stride.checked_add(page - 1).ok_or(EINVAL)?) & !(page - 1);
        let dir_bytes = dir_stride.checked_mul(u64::from(uscs)).ok_or(EINVAL)?;
        let dir_resv = dir_bytes.checked_add(page).ok_or(EINVAL)?;
        let block_list_off = usize::try_from(dir_resv).map_err(|_| EINVAL)?;
        let raw_table = block_list_off.checked_add(UMA_BLOCK_LIST_BYTES).ok_or(EINVAL)?;
        let align = UMA_BLOCK_BYTES;
        let table_bytes = (raw_table.checked_add(align - 1).ok_or(EINVAL)?) & !(align - 1);
        let block_count = u32::try_from(UMA_MAX_BYTES / (UMA_BLOCK_BYTES as u64))
            .map_err(|_| EINVAL)?;
        Ok(Self {
            block_count,
            dir_stride,
            dir_bytes,
            dir_resv,
            dir_gpu_off: page - 0x400,
            init_pages: uscs + 1,
            block_list_off,
            table_bytes,
        })
    }

    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn page_offset(&self, idx: u32) -> Option<u64> {
        if idx >= self.init_pages {
            return None;
        }
        let off = self.dir_stride.checked_mul(u64::from(idx))?;
        (off.checked_add(PAGE_SIZE as u64)? <= self.dir_resv).then_some(off)
    }
}

/// Encode a 1 MiB-aligned block GPU VA into a 32-bit HAL400 block-list slot.
#[inline]
pub(crate) fn encode_uma_block_slot(va: u64, flags: u32) -> Option<u32> {
    let aligned = (va & ((UMA_BLOCK_BYTES as u64) - 1)) == 0;
    if va == 0 || !aligned || va >= (1u64 << 42) || flags > 0x3ff {
        return None;
    }
    Some(((va >> 20) as u32) | (flags << 22))
}

/// Pack discovered per-cluster core masks into four 64-bit HAL400 SMA enable words
/// (sixteen 16-bit cluster lanes).
pub(crate) fn sma_masks_from_topology(
    core_masks: &[u64],
    clusters: u32,
    cores_per_cluster: u32,
) -> [u64; 4] {
    let width = cores_per_cluster.clamp(1, 16);
    let lane_bits = (1u64 << width) - 1;
    let mut words = [0u64; 4];
    let n = (clusters as usize).min(core_masks.len()).min(16);
    for (idx, &mask) in core_masks.iter().take(n).enumerate() {
        let lane = mask & lane_bits;
        words[idx / 4] |= lane << ((idx % 4) * 16);
    }
    words
}

#[inline]
fn le64(buf: &[u8; UMA_STATE_PREFIX_BYTES], off: usize) -> u64 {
    u64::from_le_bytes([
        buf[off], buf[off + 1], buf[off + 2], buf[off + 3],
        buf[off + 4], buf[off + 5], buf[off + 6], buf[off + 7],
    ])
}

#[inline]
fn le32(buf: &[u8; UMA_STATE_PREFIX_BYTES], off: usize) -> u32 {
    u32::from_le_bytes([buf[off], buf[off + 1], buf[off + 2], buf[off + 3]])
}

/// Pack one 128-byte (16 x u64) hardware UMA pool descriptor from the pool
/// control prefix and the four topology SMA enable words.
pub(crate) fn pack_uma_desc(
    ctrl: &[u8; UMA_STATE_PREFIX_BYTES],
    sma: [u64; 4],
) -> [u64; UMA_DESC_BYTES / 8] {
    [
        ((le64(ctrl, 0x1c) << 40) & 0xfffc_0000_0000_0000) | (le64(ctrl, 0x14) >> 10),
        le64(ctrl, 0x24),
        le64(ctrl, 0x2c),
        sma[0],
        sma[1],
        sma[2],
        sma[3],
        le64(ctrl, 0x34) << 7,
        le64(ctrl, 0x3c) << 7,
        le64(ctrl, 0x44),
        (u64::from(le32(ctrl, 0x58)) << 44) | (le64(ctrl, 0x4c) >> 6),
        u64::from(le32(ctrl, 0x54)),
        le64(ctrl, 0x5c),
        le64(ctrl, 0x64),
        le64(ctrl, 0x6c),
        le64(ctrl, 0x74),
    ]
}

/// Check HAL400 parameter-buffer page-list GPU VA constraints (128-byte aligned,
/// bit 42 clear, inside `[0x10_0000_0000, 0x80_0000_0000)`).
#[cfg(CONFIG_KUNIT = "y")]
pub(crate) const fn pb_row_va_valid(va: u64) -> bool {
    va >= 0x10_0000_0000 && va < 0x80_0000_0000 && (va & 0x7f) == 0 && (va & (1u64 << 42)) == 0
}

/// Decode the parameter-buffer page-list GPU VA from a hardware PB row.
#[cfg(CONFIG_KUNIT = "y")]
pub(crate) const fn pb_row_decode_va(row: [u32; 4]) -> u64 {
    let seg = ((row[1] >> 28) & 7) as u64;
    ((seg + 1) << 36) | (((row[0] & !7) as u64) << 4)
}

/// Maximum render viewport width/height accepted by the HAL400 deflake buffer.
pub(crate) const MAX_DEFLAKE_DIM: u32 = 16384;

/// Check whether render viewport dimensions fit the HAL400 deflake encoding.
#[inline]
pub(crate) const fn deflake_dims_valid(width: u32, height: u32) -> bool {
    width >= 1 && width <= MAX_DEFLAKE_DIM && height >= 1 && height <= MAX_DEFLAKE_DIM
}

/// Write HAL400 deflake viewport state at `+0x2c00` inside a 0xc000-byte slot.
/// Zeroes the full slot only when `zero_all` is set (first use / after reset).
pub(crate) fn write_deflake_viewport(
    page: &mut [u8],
    width: u32,
    height: u32,
    zero_all: bool,
) -> bool {
    if page.len() < DEFLAKE_BYTES || !deflake_dims_valid(width, height) {
        return false;
    }
    if zero_all {
        page[..DEFLAKE_BYTES].fill(0);
    }
    crate::cmd::encode_sksm_viewport(&mut page[0x2c00..0x2c28], width, height, 0x3000);
    true
}
