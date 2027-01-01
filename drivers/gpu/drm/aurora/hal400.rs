// SPDX-License-Identifier: GPL-2.0-only

//! HAL400 (Apple M6 / T8152 / G18G) UMA pool layout, descriptor packing,
//! parameter-buffer helpers, and deflake viewport initialization.
//!
//! Compute, render, and queue-configuration command encoding is shared with
//! M5/HAL300 in `cmd.rs`.

use kernel::prelude::*;
use kernel::uapi;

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
pub(crate) const COMPUTE_PLAN_ALIGN_BYTES: u64 = 0x20_0000;
pub(crate) const DEFAULT_COMPUTE_BLOCKS: usize = 8;
pub(crate) const DEFAULT_RENDER_BLOCKS: usize = 24;
pub(crate) const DEFAULT_RESOURCE_WORD: u64 = 0x6_0010;
pub(crate) const MSAA4_FRAGMENT_RESOURCE_WORD: u64 = 0xd_0009;
pub(crate) const COMPUTE_CHUNK_COUNTERS: [u32; 2] = [0, 350];
pub(crate) const RENDER_CHUNK_COUNTERS: [u32; 2] = [0, 1451];
pub(crate) const DEFAULT_POOL_POLICY: u32 = 1;
pub(crate) const COMPUTE_PLANNED_POLICY: u32 = 2;
pub(crate) const RENDER_USC_REQUIRED: [u64; 2] = [0x7d_4000, 0x93_4000];
pub(crate) const ADDRESS_WINDOWS: [u64; 3] = [0xffff_0000_0000, 0x70_0000_0000, 0x71_0000_0000];

const UMA_BLOCK_LIST_BYTES: usize = 0x4000;
const UMA_MAX_USCS: u32 = 128;
const UMA_MAX_DIR_LANES: u32 = 256;
const COMPUTE_TGMEM_POLICY: u32 = 12;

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
    pub(crate) block_list_off: usize,
    pub(crate) table_bytes: usize,
}

impl UmaPlan {
    /// Derive the 16 KiB-aligned sparse UMA directory and 1 MiB-aligned table span
    /// for `uscs` live shader cores spanning `dir_lanes` SMA directory lanes
    /// (covering sparse 16-bit cluster lanes in the hardware SMA enable mask).
    /// Returns `EINVAL` if `uscs` or `dir_lanes` is unsupported.
    pub(crate) fn for_topology(uscs: u32, dir_lanes: u32) -> Result<Self> {
        if uscs == 0 || uscs > UMA_MAX_USCS || dir_lanes < uscs || dir_lanes > UMA_MAX_DIR_LANES {
            return Err(EINVAL);
        }
        let page = PAGE_SIZE as u64;
        let units_64k = u32::try_from(UMA_MAX_BYTES >> 16).map_err(|_| EINVAL)?;
        let per_usc_units = units_64k.div_ceil(uscs);
        let raw_stride = u64::from(per_usc_units.checked_mul(512).ok_or(EINVAL)?);
        let dir_stride = (raw_stride.checked_add(page - 1).ok_or(EINVAL)?) & !(page - 1);
        let dir_bytes = dir_stride.checked_mul(u64::from(dir_lanes)).ok_or(EINVAL)?;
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
            block_list_off,
            table_bytes,
        })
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

/// Number of UMA directory lanes required to cover every active bit position in
/// the four 64-bit HAL400 SMA enable words (`highest_set_bit + 1`, or `0` if empty).
pub(crate) fn sma_dir_lanes(sma: [u64; 4]) -> u32 {
    for word_idx in (0..4).rev() {
        let w = sma[word_idx];
        if w != 0 {
            return (word_idx as u32) * 64 + (64 - w.leading_zeros());
        }
    }
    0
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

/// Per-dispatch HAL400 compute resource fields carried inside `ComputePlan`.
#[derive(Clone, Copy, Default, Debug, PartialEq, Eq)]
pub(crate) struct ComputePlanFields {
    pub(crate) chunk_demand: u32,
    pub(crate) sma_units: u32,
    pub(crate) register_pair: [u32; 2],
}

/// Per-render HAL400 resource fields carried inside `RenderPlan`.
#[derive(Clone, Copy, Default, Debug, PartialEq, Eq)]
pub(crate) struct RenderPlanFields {
    /// Combined TA + 3D per-USC chunk demand for HAL400 `PoolCtrl.chunks[1]`.
    pub(crate) chunk_demand: u32,
    /// Per-stage `[TA, 3D]` USC required budgets in 1 MiB UMA blocks (`0` = default).
    pub(crate) usc_required_blocks: [u16; 2],
}

/// Monotonic high-water-mark for a HAL400 compute queue's private-memory pool.
#[derive(Clone, Copy, Default, Debug, PartialEq, Eq)]
pub(crate) struct ComputePoolHwm {
    /// Required 1 MiB UMA blocks (always even, rounded up to 2 MiB plan units).
    pub(crate) blocks: usize,
    pub(crate) chunk_demand: u32,
    pub(crate) sma_units: u32,
    pub(crate) header: u32,
}

impl ComputePoolHwm {
    /// Whether a pool configured with `self` satisfies `other` without
    /// resizing or re-encoding the pool control record.
    #[inline]
    pub(crate) const fn covers(&self, other: &Self) -> bool {
        self.blocks >= other.blocks
            && self.chunk_demand >= other.chunk_demand
            && self.sma_units >= other.sma_units
            && self.header >= other.header
    }

    /// Monotonic union of two HAL400 compute pool requirements, ensuring pool
    /// backing covers `max(chunk_demand) + max(sma_units) + max(header) + 3`.
    pub(crate) fn union(&self, other: Self, uscs: u32) -> Result<Self> {
        if uscs == 0 || uscs > UMA_MAX_USCS {
            return Err(EINVAL);
        }
        let chunk_demand = self.chunk_demand.max(other.chunk_demand);
        let sma_units = self.sma_units.max(other.sma_units);
        let header = self.header.max(other.header);
        let uscs64 = u64::from(uscs);
        let max_chunks = (UMA_MAX_BYTES / 0x1_0000 / uscs64) * 64;
        let combined_chunks = u64::from(chunk_demand)
            .checked_add(u64::from(sma_units))
            .and_then(|v| v.checked_add(u64::from(header)))
            .and_then(|v| v.checked_add(3 + 63))
            .map(|v| v & !63)
            .ok_or(ENOSPC)?;
        if combined_chunks > max_chunks {
            return Err(ENOSPC);
        }
        let min_bytes = combined_chunks
            .checked_mul(uscs64 * 1024)
            .and_then(|v| v.checked_add(COMPUTE_PLAN_ALIGN_BYTES - 1))
            .map(|v| v & !(COMPUTE_PLAN_ALIGN_BYTES - 1))
            .ok_or(ENOSPC)?;
        let max_blocks = self.blocks.max(other.blocks);
        let existing_bytes = (max_blocks as u64)
            .checked_mul(UMA_BLOCK_BYTES as u64)
            .ok_or(ENOSPC)?;
        let bytes = min_bytes.max(existing_bytes);
        if bytes == 0 || bytes > UMA_MAX_BYTES {
            return Err(ENOSPC);
        }
        let blocks = usize::try_from(bytes / (UMA_BLOCK_BYTES as u64)).map_err(|_| ENOSPC)?;
        Ok(Self {
            blocks,
            chunk_demand,
            sma_units,
            header,
        })
    }
}

#[derive(Clone, Copy, Default)]
struct ComputeDemand {
    scratch_bytes: u32,
    constant_scratch_bytes: u32,
    registers_32: u32,
    ipr_bytes: u32,
    constant_ipr_bytes: u32,
    threadgroup_bytes: u32,
    imageblock_bytes: u32,
    threads: u32,
}

impl ComputeDemand {
    fn from_uapi(raw: &uapi::drm_aurora_g18_compute_resources) -> Option<Self> {
        let flags = raw.flags;
        if !matches!(raw.version, 1 | 2) || flags & !0xf != 0 || raw.reserved != 0 {
            return None;
        }
        let local = if flags & 8 != 0 {
            if raw.local_size != [0; 3] {
                return None;
            }
            None
        } else {
            Some(raw.local_size)
        };
        let staging_known = flags & 1 != 0;
        let constant_present = flags & 2 != 0;
        let constant_staging_known = flags & 4 != 0;
        if raw.registers_16 == 0
            || raw.registers_16 > 256
            || !staging_known
            || raw.staging_16 > 0xffff
            || raw.imageblock_stride != 0
        {
            return None;
        }
        if constant_present {
            if raw.constant_registers_16 == 0
                || raw.constant_registers_16 > 256
                || !constant_staging_known
                || raw.constant_staging_16 > 0xffff
            {
                return None;
            }
        } else if raw.constant_registers_16 != 0
            || raw.constant_scratch_bytes != 0
            || raw.constant_staging_16 != 0
            || constant_staging_known
        {
            return None;
        }
        let threads = if let Some(dims) = local {
            if dims[0] == 0 || dims[1] == 0 || dims[2] == 0 {
                return None;
            }
            dims[0].checked_mul(dims[1])?.checked_mul(dims[2])?
        } else {
            0
        };
        if threads > 1024 {
            return None;
        }
        let scratch = raw.scratch_bytes.max(raw.spectpr_scratch_bytes);
        let scratch = scratch.checked_add(15)? & !15;
        let constant_scratch = raw.constant_scratch_bytes.checked_add(15)? & !15;
        if scratch > 0xffff * 4 || constant_scratch > 0xffff * 4 {
            return None;
        }
        let shared_scale = if raw.version == 2 { 1u32 } else { 4u32 };
        let shared = raw
            .local_bytes
            .checked_add(raw.variable_shared_bytes)?
            .checked_mul(shared_scale)?;
        let shared = if shared == 0 {
            0
        } else {
            (shared.checked_add(63)? & !63).max(256)
        };
        if shared > 32768 {
            return None;
        }
        Some(Self {
            scratch_bytes: scratch,
            constant_scratch_bytes: constant_scratch,
            registers_32: (raw.registers_16 + 1) / 2,
            ipr_bytes: raw.staging_16 * 2,
            constant_ipr_bytes: raw.constant_staging_16 * 2,
            threadgroup_bytes: shared,
            imageblock_bytes: 0,
            threads,
        })
    }
}

/// Merge one program's storage demand into the 58-word HAL400 resource accumulator.
fn merge_resource_demand(words: &mut [u32; 58], item: ComputeDemand) -> Option<()> {
    if item.scratch_bytes > 0xffff * 4
        || item.constant_scratch_bytes > 0xffff * 4
        || item.registers_32 > 128
        || item.ipr_bytes > 0xffff * 2
        || item.constant_ipr_bytes > 0xffff * 2
        || item.threadgroup_bytes > 32768
        || item.imageblock_bytes > 32768
        || item.threads > 1024
    {
        return None;
    }
    let align = |v: u64, a: u64| (v + a - 1) & !(a - 1);
    let pages = |v: u64| (v + 8191) / 8192;
    let warps = if item.threads == 0 {
        32
    } else {
        (u64::from(item.threads) + 31) / 32
    };
    let mut groups = 96 / if item.threads == 0 { 1 } else { warps };
    if item.threadgroup_bytes != 0 && COMPUTE_TGMEM_POLICY < 63 {
        let capacity = 65536 + u64::from(COMPUTE_TGMEM_POLICY) * 4096;
        groups = groups.min(capacity / align(u64::from(item.threadgroup_bytes), 64));
    }
    let ideal_warps = (groups * warps).min(96);
    let minimum_page_warps = warps.min(8);
    let ideal_page_warps = (groups * warps).min(8);

    let scratch_warp = align(u64::from(item.scratch_bytes) * 32 + 896, 1024);
    let register_warp = align(u64::from(item.registers_32) * 128, 1024);
    let ipr_warp = align(u64::from(item.ipr_bytes) * 32, 1024);
    let constant_scratch = align(u64::from(item.constant_scratch_bytes) * 32 + 896, 1024);
    let constant_ipr = align(u64::from(item.constant_ipr_bytes) * 32, 1024);
    let constant_floor = (constant_scratch + constant_ipr) / 1024 + 16;
    let warp_kib = (scratch_warp + register_warp + ipr_warp) / 1024;
    let local_kib = align(u64::from(item.threadgroup_bytes), 1024) / 1024;
    let image_kib = align(u64::from(item.imageblock_bytes), 1024) / 1024;
    let scratch_pages = pages(scratch_warp);
    let register_pages = pages(register_warp);
    let ipr_pages = pages(ipr_warp);
    let constant_scratch_pages = pages(constant_scratch);
    let constant_ipr_pages = pages(constant_ipr);
    let local_pages = pages(u64::from(item.threadgroup_bytes));
    let image_pages = pages(u64::from(item.imageblock_bytes));

    words[0x08 / 4] = 3;
    let mut max_at = |off: usize, val: u64| -> Option<()> {
        let v = u32::try_from(val).ok()?;
        words[off / 4] = words[off / 4].max(v);
        Some(())
    };
    max_at(0x44, (warps * warp_kib).max(constant_floor) + local_kib + image_kib)?;
    max_at(
        0x84,
        (ideal_warps * warp_kib).max(constant_floor) + groups * (local_kib + image_kib),
    )?;
    max_at(0x0c, (minimum_page_warps * register_pages).max(2))?;
    max_at(0x10, (minimum_page_warps * scratch_pages).max(constant_scratch_pages))?;
    max_at(0x14, (minimum_page_warps * ipr_pages).max(constant_ipr_pages))?;
    max_at(0x18, register_pages.max(2))?;
    max_at(0x1c, scratch_pages.max(constant_scratch_pages))?;
    max_at(0x20, ipr_pages.max(constant_ipr_pages))?;
    max_at(0x24, local_pages)?;
    max_at(0x28, image_pages)?;
    max_at(0x30, local_pages)?;
    max_at(0x34, image_pages)?;
    max_at(0x4c, (ideal_page_warps * register_pages).max(2))?;
    max_at(0x50, (ideal_page_warps * scratch_pages).max(constant_scratch_pages))?;
    max_at(0x54, (ideal_page_warps * ipr_pages).max(constant_ipr_pages))?;
    max_at(0x58, register_pages.max(2))?;
    max_at(0x5c, scratch_pages.max(constant_scratch_pages))?;
    max_at(0x60, ipr_pages.max(constant_ipr_pages))?;
    max_at(0x64, local_pages * groups.min(6))?;
    max_at(0x68, image_pages * groups.min(6))?;
    max_at(0x70, local_pages)?;
    max_at(0x74, image_pages)?;
    Some(())
}

fn new_resource_acc() -> [u32; 58] {
    let mut words = [0u32; 58];
    words[0xc4 / 4] = 4;
    words[0xc8 / 4] = 1;
    words[0xcc / 4] = 128;
    words
}

fn serialize_descriptor(words: &[u32; 58]) -> [u32; 23] {
    let w = |off: usize| words[off / 4];
    [
        w(0x44),
        w(0x0c) + w(0x10) + w(0x14) + w(0x24) + w(0x28),
        0,
        0,
        w(0x84),
        w(0x4c) + w(0x50) + w(0x54) + w(0x64) + w(0x68),
        0,
        0,
        w(0x58),
        w(0x5c),
        w(0x60),
        w(0x70),
        w(0x74),
        0,
        0,
        0,
        w(0xc8),
        0,
        0,
        w(0xcc),
        w(0xc4),
        0,
        0,
    ]
}

/// Outlined compute resource descriptor builder so packet decoding stays well
/// under the kernel stack-frame limit.
#[inline(never)]
fn compute_descriptor(d: ComputeDemand) -> Option<[u32; 23]> {
    let mut words = new_resource_acc();
    merge_resource_demand(&mut words, d)?;
    merge_resource_demand(&mut words, ComputeDemand::default())?;
    Some(serialize_descriptor(&words))
}

/// Validate a HAL400 compute resource sub-block and derive its pool geometry,
/// chunk demand, launch register pair (`0xa5e1`), and reserved SMA units (`0x10241`).
#[inline(never)]
pub(crate) fn plan_compute_uapi(
    raw: &uapi::drm_aurora_g18_compute_resources,
    uscs: u32,
    dir_lanes: u32,
) -> Result<crate::resources::ComputePlan> {
    if uscs == 0 || uscs > UMA_MAX_USCS || dir_lanes < uscs || dir_lanes > UMA_MAX_DIR_LANES {
        return Err(EINVAL);
    }
    let demand = ComputeDemand::from_uapi(raw).ok_or(EINVAL)?;
    let desc = compute_descriptor(demand).ok_or(EINVAL)?;
    for idx in [2, 3, 6, 7, 13, 14, 15, 17, 18, 21, 22] {
        if desc[idx] != 0 {
            return Err(EINVAL);
        }
    }
    if desc[16] != 1
        || desc[19] != 128
        || desc[20] != 4
        || desc[0] < 32
        || desc[1] < 10
        || desc[0] > desc[4]
        || desc[1] > desc[5]
    {
        return Err(EINVAL);
    }
    let d = desc.map(u64::from);
    let h = &d[8..16];
    let header = h.iter().sum::<u64>()
        + d[16]
        + ((h[1] + 131) >> 7)
        + ((h[2] + h[3] + 127) >> 7)
        + ((h[4] + h[5] + 127) >> 7)
        + ((h[6] + h[2] + h[7] + d[16] + 127) >> 7);
    let reserved = d[0] + d[1] + d[19] + d[20];
    let uscs64 = u64::from(uscs);
    let max_chunks = (UMA_MAX_BYTES / 0x1_0000 / uscs64) * 64;

    let size_one = |ideal: bool| -> Result<(u64, u32, u32)> {
        let registers = if ideal { d[5] } else { d[1] };
        let scratch = if ideal { d[4] } else { d[0] };
        let chunk_demand = scratch.saturating_sub(d[0] * 2)
            + (registers - d[1])
            + if ideal { d[1] * 2 } else { 0 };
        let chunks = (chunk_demand + reserved + header + 3 + 63) & !63;
        if chunks > max_chunks || registers > 0xffff || header > 0xffff {
            return Err(ENOSPC);
        }
        let bytes = (chunks * uscs64 * 1024 + COMPUTE_PLAN_ALIGN_BYTES - 1)
            & !(COMPUTE_PLAN_ALIGN_BYTES - 1);
        if bytes == 0 || bytes > UMA_MAX_BYTES {
            return Err(ENOSPC);
        }
        Ok((
            bytes,
            registers as u32,
            u32::try_from(chunk_demand).map_err(|_| ENOSPC)?,
        ))
    };

    let (min_bytes, _, _) = size_one(false)?;
    let (ideal_bytes, ideal_regs, chunk_demand) = size_one(true)?;
    let blocks = usize::try_from(ideal_bytes / (UMA_BLOCK_BYTES as u64)).map_err(|_| ENOSPC)?;
    let geometry = crate::resources::PoolGeometry::g18(blocks, uscs, dir_lanes)?;
    let header_u32 = header as u32;
    let sma_units = u32::try_from(reserved).map_err(|_| ENOSPC)?;
    Ok(crate::resources::ComputePlan {
        minimum_bytes: min_bytes,
        ideal_bytes,
        geometry,
        resource_flags: u64::from(ideal_regs) | (u64::from(header_u32) << 16),
        pressure: 0,
        g18: ComputePlanFields {
            chunk_demand,
            sma_units,
            register_pair: [ideal_regs, header_u32],
        },
    })
}

/// Add per-USC Gen2 ray-query SCS storage to an already-planned HAL400 compute plan.
#[inline(never)]
pub(crate) fn add_compute_scs_to_plan(
    plan: &mut crate::resources::ComputePlan,
    scs_pages: u16,
    auxiliary_pages: u32,
    uscs: u32,
    dir_lanes: u32,
) -> Result {
    if scs_pages == 0 {
        return Ok(());
    }
    if uscs == 0 || uscs > UMA_MAX_USCS || dir_lanes < uscs || dir_lanes > UMA_MAX_DIR_LANES
        || auxiliary_pages > 0x3ff || scs_pages.div_ceil(256) > 0xf
    {
        return Err(EINVAL);
    }
    let small = u64::from(scs_pages);
    let per_core_pages = small
        .checked_add(small.div_ceil(256))
        .and_then(|v| v.checked_add(u64::from(auxiliary_pages.max(8))))
        .ok_or(ENOSPC)?;
    let scs_kib = per_core_pages.checked_mul(4).ok_or(ENOSPC)?;
    let uscs64 = u64::from(uscs);
    let max_chunks = (UMA_MAX_BYTES / 0x1_0000 / uscs64) * 64;
    let chunk_demand = u64::from(plan.g18.chunk_demand)
        .checked_add(scs_kib)
        .ok_or(ENOSPC)?;
    let reserved = u64::from(plan.g18.sma_units);
    let header = u64::from(plan.g18.register_pair[1]);
    let chunks = chunk_demand
        .checked_add(reserved)
        .and_then(|v| v.checked_add(header))
        .and_then(|v| v.checked_add(3 + 63))
        .map(|v| v & !63)
        .ok_or(ENOSPC)?;
    if chunks > max_chunks {
        return Err(ENOSPC);
    }
    let bytes = chunks
        .checked_mul(uscs64 * 1024)
        .and_then(|v| v.checked_add(COMPUTE_PLAN_ALIGN_BYTES - 1))
        .map(|v| v & !(COMPUTE_PLAN_ALIGN_BYTES - 1))
        .ok_or(ENOSPC)?;
    if bytes == 0 || bytes > UMA_MAX_BYTES {
        return Err(ENOSPC);
    }
    let blocks = usize::try_from(bytes / (UMA_BLOCK_BYTES as u64)).map_err(|_| ENOSPC)?;
    plan.geometry = crate::resources::PoolGeometry::g18(blocks, uscs, dir_lanes)?;
    plan.ideal_bytes = plan.ideal_bytes.max(bytes);
    plan.minimum_bytes = plan
        .minimum_bytes
        .max(per_core_pages.checked_mul(4096 * uscs64).ok_or(ENOSPC)?);
    plan.g18.chunk_demand = u32::try_from(chunk_demand).map_err(|_| ENOSPC)?;
    Ok(())
}

const G18_RENDER_SCRATCH_MAX_TILE_BYTES: u32 = 131072;
const G18_RENDER_SCRATCH_MAX_MSAA_TILE_BYTES: u32 = 98304;

#[derive(Clone, Copy)]
struct GraphicsProgram {
    registers_16: u32,
    scratch_bytes: u32,
    staging_16: u32,
}

impl GraphicsProgram {
    fn valid(self) -> bool {
        (1..=256).contains(&self.registers_16)
            && (self.scratch_bytes & 15) == 0
            && self.scratch_bytes <= 0xffff * 4
            && self.staging_16 <= 0xffff
    }

    fn components(self) -> Option<[u32; 58]> {
        let mut words = new_resource_acc();
        merge_resource_demand(
            &mut words,
            ComputeDemand {
                scratch_bytes: self.scratch_bytes,
                constant_scratch_bytes: 0,
                registers_32: (self.registers_16 + 1) / 2,
                ipr_bytes: self.staging_16 * 2,
                constant_ipr_bytes: 0,
                threadgroup_bytes: 0,
                imageblock_bytes: 0,
                threads: 32,
            },
        )?;
        Some(words)
    }
}

#[derive(Clone, Copy)]
struct RenderStageSizing {
    resource_word: u64,
    chunks_per_usc: u32,
    bytes: u64,
}

fn size_render_stage(
    desc: &[u32; 23],
    minimum: bool,
    uscs: u32,
    floor_word: u64,
) -> Result<RenderStageSizing> {
    let d = desc.map(u64::from);
    let h = &d[8..16];
    let header = (h.iter().sum::<u64>()
        + d[16]
        + ((h[1] + 131) >> 7)
        + ((h[2] + h[3] + 127) >> 7)
        + ((h[4] + h[5] + 127) >> 7)
        + ((h[6] + h[2] + h[7] + d[16] + 127) >> 7))
        .max(floor_word >> 16);
    let (first, counter) = if minimum {
        (d[1], d[0] + d[19])
    } else {
        (d[5], d[4] + d[1] + d[19])
    };
    let first = first.max(floor_word & 0xffff);
    let uscs64 = u64::from(uscs);
    let max_chunks = (UMA_MAX_BYTES / 0x1_0000 / uscs64) * 64;
    let chunks = (counter + header + 3 + 63) & !63;
    if chunks > max_chunks || first > 0xffff || header > 0xffff {
        return Err(ENOSPC);
    }
    let blk = UMA_BLOCK_BYTES as u64;
    let bytes = (chunks * uscs64 * 1024 + blk - 1) & !(blk - 1);
    if bytes == 0 || bytes > UMA_MAX_BYTES {
        return Err(ENOSPC);
    }
    Ok(RenderStageSizing {
        resource_word: first | (header << 16),
        chunks_per_usc: u32::try_from(chunks).map_err(|_| ENOSPC)?,
        bytes,
    })
}

/// Outlined HAL400 graphics-scratch descriptor builder for TA and 3D stages.
#[inline(never)]
fn render_scratch_descriptors(
    vertex: GraphicsProgram,
    fragment: GraphicsProgram,
    tiles: &[Option<GraphicsProgram>; 4],
    tile_bytes: u32,
) -> Option<([u32; 23], [u32; 23])> {
    let ta = serialize_descriptor(&vertex.components()?);
    let main = fragment.components()?;
    let mut acc = main;
    for prog in tiles.iter().flatten() {
        let words = prog.components()?;
        for (a, b) in acc.iter_mut().zip(words.iter()) {
            *a = (*a).max(*b);
        }
    }
    let kib = tile_bytes.div_ceil(1024);
    let pages = tile_bytes.div_ceil(8192);
    let mut passed = main;
    passed[0x44 / 4] = passed[0x44 / 4].checked_add(kib)?;
    passed[0x84 / 4] = passed[0x84 / 4].checked_add(kib.checked_mul(11)?)?;
    for (off, val) in [(0x28usize, pages), (0x68, pages * 6), (0x74, pages)] {
        passed[off / 4] = passed[off / 4].max(val);
    }
    for (a, b) in acc.iter_mut().zip(passed.iter()) {
        *a = (*a).max(*b);
    }
    let mut d3 = serialize_descriptor(&acc);
    for (a, b) in d3[..19].iter_mut().zip(ta[..19].iter()) {
        *a = (*a).max(*b);
    }
    Some((ta, d3))
}

/// Combine `[TA, 3D]` stage UMA requirements into a shared render pool
/// budget (total bytes and per-USC chunks), bounded by `UMA_MAX_BYTES`.
fn combine_render_stages(stages: &[RenderStageSizing; 2], uscs: u32) -> Option<(u64, u32)> {
    let uscs64 = u64::from(uscs);
    let max_chunks = (UMA_MAX_BYTES / 0x1_0000 / uscs64) * 64;
    let total_chunks = stages[0].chunks_per_usc.checked_add(stages[1].chunks_per_usc)?;
    let total_bytes = stages[0].bytes.checked_add(stages[1].bytes)?;
    if u64::from(total_chunks) > max_chunks || total_bytes == 0 || total_bytes > UMA_MAX_BYTES {
        return None;
    }
    Some((total_bytes, total_chunks))
}

/// Validate a HAL400 graphics-scratch sub-block and derive TA (`0xa5e9`) and
/// 3D (`0xa5f1`) launch resource words plus the render UMA pool sizing
/// (selecting ideal when both stages fit within `UMA_MAX_BYTES`, otherwise
/// falling back to native minimum).
#[inline(never)]
pub(crate) fn plan_render_scratch_uapi(
    raw: &uapi::drm_aurora_g18_render_resources,
    pkt: &uapi::drm_aurora_pkt_render,
    uscs: u32,
) -> Result<crate::resources::RenderPlan> {
    if uscs == 0 || uscs > UMA_MAX_USCS {
        return Err(EINVAL);
    }
    if !matches!(pkt.samples, 1 | 2 | 4)
        || pkt.layers == 0
        || !matches!(
            (pkt.utile_width_px, pkt.utile_height_px),
            (16, 16) | (32, 16) | (32, 32)
        )
    {
        return Err(EINVAL);
    }
    let tile_bytes = u32::from(pkt.utile_width_px)
        .checked_mul(u32::from(pkt.utile_height_px))
        .and_then(|v| v.checked_mul(u32::from(pkt.samples)))
        .and_then(|v| v.checked_mul(u32::from(pkt.sample_size_bytes)))
        .ok_or(EINVAL)?;
    let max_tile_bytes = if pkt.samples > 1 {
        G18_RENDER_SCRATCH_MAX_MSAA_TILE_BYTES
    } else {
        G18_RENDER_SCRATCH_MAX_TILE_BYTES
    };
    if raw.version != 1
        || raw.flags != 3
        || raw.reserved != [0; 4]
        || tile_bytes == 0
        || tile_bytes > max_tile_bytes
    {
        return Err(EINVAL);
    }
    let vertex = GraphicsProgram {
        registers_16: raw.vertex_registers_16,
        scratch_bytes: raw.vertex_scratch_bytes,
        staging_16: raw.vertex_staging_16,
    };
    let fragment = GraphicsProgram {
        registers_16: raw.fragment_registers_16,
        scratch_bytes: raw.fragment_scratch_bytes,
        staging_16: raw.fragment_staging_16,
    };
    if !vertex.valid()
        || !fragment.valid()
        || (vertex.scratch_bytes == 0 && fragment.scratch_bytes == 0)
    {
        return Err(EINVAL);
    }
    let mut tiles = [None; 4];
    for i in 0..4 {
        let prog = GraphicsProgram {
            registers_16: raw.tile_registers_16[i],
            scratch_bytes: 0,
            staging_16: raw.tile_staging_16[i],
        };
        if prog.registers_16 == 0 {
            if prog.staging_16 != 0 {
                return Err(EINVAL);
            }
        } else if prog.valid() {
            tiles[i] = Some(prog);
        } else {
            return Err(EINVAL);
        }
    }
    let (ta_desc, d3_desc) =
        render_scratch_descriptors(vertex, fragment, &tiles, tile_bytes).ok_or(EINVAL)?;
    /*
     * Multisampled renders require at least the native MSAA4 fragment size
     * class/count floor (`MSAA4_FRAGMENT_RESOURCE_WORD`); below it small
     * 8B/16B MSAA passes fault into firmware recovery.
     */
    let fs_floor = if pkt.samples > 1 {
        MSAA4_FRAGMENT_RESOURCE_WORD
    } else {
        0
    };
    let ideal = match (
        size_render_stage(&ta_desc, false, uscs, 0),
        size_render_stage(&d3_desc, false, uscs, fs_floor),
    ) {
        (Ok(ta), Ok(d3)) => Some([ta, d3]),
        _ => None,
    };
    let minimum = [
        size_render_stage(&ta_desc, true, uscs, 0)?,
        size_render_stage(&d3_desc, true, uscs, fs_floor)?,
    ];
    let (min_bytes, min_chunks) = combine_render_stages(&minimum, uscs).ok_or(ENOSPC)?;
    let (selected, selected_bytes, selected_chunks) = match ideal
        .and_then(|stages| combine_render_stages(&stages, uscs).map(|c| (stages, c)))
    {
        Some((stages, (bytes, chunks))) => (stages, bytes, chunks),
        None => (minimum, min_bytes, min_chunks),
    };
    let default_bytes = (DEFAULT_RENDER_BLOCKS as u64) * (UMA_BLOCK_BYTES as u64);
    let pool_bytes = selected_bytes.max(default_bytes);
    let pool_chunks = selected_chunks.max(RENDER_CHUNK_COUNTERS[1]);
    let blk = UMA_BLOCK_BYTES as u64;
    let usc_required_blocks = [
        u16::try_from(selected[0].bytes / blk).map_err(|_| ENOSPC)?,
        u16::try_from(selected[1].bytes / blk).map_err(|_| ENOSPC)?,
    ];
    Ok(crate::resources::RenderPlan {
        minimum_bytes: min_bytes,
        ideal_bytes: pool_bytes,
        stages: [
            crate::resources::StagePlan {
                resource_flags: selected[0].resource_word,
                ptc_max: 0,
            },
            crate::resources::StagePlan {
                resource_flags: selected[1].resource_word,
                ptc_max: 0,
            },
        ],
        mesh_class: crate::resources::MESH_CLASS_NONE,
        g18: RenderPlanFields {
            chunk_demand: pool_chunks,
            usc_required_blocks,
        },
    })
}
