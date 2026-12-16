// SPDX-License-Identifier: GPL-2.0-only

//! HAL400 (Apple M6 / T8152 / G18G) execution encoders, UMA pool descriptors,
//! parameter-buffer helpers, and queue configuration records.

use kernel::uapi;

use crate::abi::{put_u16, put_u32, put_u64};
use crate::cmd::{
    compact_va, KickSlots, RegWriter, SksmComputeArgs, SksmRenderArgs, SksmRenderDynamic,
    SksmRenderPassDerived,
};

/// Size of the HAL400 UMA descriptor state prefix fed to `pack_g18_uma_descriptor`.
pub(crate) const G18_UMA_STATE_BYTES: usize = 0x7c;
/// Size of one HAL400 hardware UMA pool descriptor (16 x u64).
pub(crate) const G18_UMA_DESCRIPTOR_BYTES: usize = 0x80;
/// Size of one HAL400 firmware UMA pool control state (`fl_ctrl`).
pub(crate) const G18_POOL_STATE_BYTES: usize = 0xa0;
/// Size of one HAL400 compute command descriptor.
pub(crate) const G18_COMPUTE_COMMAND_BYTES: usize = 0x1020;
/// Size of one HAL400 TA render command descriptor.
pub(crate) const G18_TA_COMMAND_BYTES: usize = 0x980;
/// Size of one HAL400 3D render command descriptor.
pub(crate) const G18_3D_COMMAND_BYTES: usize = 0x2240;
/// Size of one HAL400 render deflake allocation (viewport at `+0x2c00`).
pub(crate) const G18_DEFLAKE_BYTES: usize = 0xc000;
/// Size of one HAL400 auxiliary framebuffer allocation.
pub(crate) const G18_AUX_FB_BYTES: usize = 0x10000;

/// Maximum UMA virtual inventory supported by a G18G pool (2 GiB).
pub(crate) const G18_UMA_MAX_BYTES: u64 = 0x8000_0000;
/// Block size for G18G UMA pools (1 MiB, 16 x 64 KiB units).
pub(crate) const G18_UMA_BLOCK_BYTES: usize = 0x10_0000;
/// Default compute UMA pool backing in 1 MiB blocks (8 MiB).
pub(crate) const G18_DEFAULT_COMPUTE_BLOCKS: usize = 8;
/// Default render UMA pool backing in 1 MiB blocks (24 MiB).
pub(crate) const G18_DEFAULT_RENDER_BLOCKS: usize = 24;
/// Default G18G SMA resource pair (`16 | (6 << 16)`).
pub(crate) const G18_DEFAULT_RESOURCE_WORD: u64 = 0x6_0010;
/// Fragment SMA resource word (`0xa5f1`) for 4x MSAA renders (`9 | (13 << 16)`).
pub(crate) const G18_MSAA4_FRAGMENT_RESOURCE_WORD: u64 = 0xd_0009;
/// Default G18G compute per-USC chunk counters (`[0, 350]`).
pub(crate) const G18_COMPUTE_CHUNK_COUNTERS: [u32; 2] = [0, 350];
/// Default G18G render per-USC chunk counters (`[0, 1451]`).
pub(crate) const G18_RENDER_CHUNK_COUNTERS: [u32; 2] = [0, 1451];
/// Default G18G render USC required bytes for TA and 3D accounting tails.
const G18_RENDER_USC_REQUIRED: [u64; 2] = [0x7d_4000, 0x93_4000];
/// Default HAL400 literal address windows (`0xa111/0xa131/0xa151`, etc.).
const G18_ADDRESS_WINDOWS: [u64; 3] = [0xffff_0000_0000, 0x70_0000_0000, 0x71_0000_0000];

/// Resolved inputs to the 0xa0-byte HAL400 UMA pool firmware state.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) struct G18UmaPoolState {
    pub(crate) statistics_id: u64,
    pub(crate) grow_engine: u32,
    pub(crate) priority: u32,
    pub(crate) directory_gpu: u64,
    pub(crate) directory_stride: u64,
    pub(crate) chunk_counters: [u32; 2],
    pub(crate) block_list_gpu: u64,
    pub(crate) populated_blocks: u32,
    pub(crate) block_units_64k: u32,
    pub(crate) sma_mode: u32,
    pub(crate) preempt_counter_gpu: u64,
    pub(crate) preempt_counter: u64,
    pub(crate) compute: bool,
    pub(crate) policy_value: u32,
}

/// Encode the 0xa0-byte HAL400 UMA pool state (`fl_ctrl`).
///
/// The hardware slot field at `+0x08` starts unbound (`u32::MAX`) and is
/// populated with the assigned pool slot before installing the descriptor.
pub(crate) fn encode_g18_pool_state(state: &G18UmaPoolState) -> [u8; G18_POOL_STATE_BYTES] {
    let mut out = [0u8; G18_POOL_STATE_BYTES];
    for (offset, value) in [
        (0x00, state.statistics_id),
        (0x14, state.directory_gpu),
        (0x1c, state.directory_stride),
        (0x4c, state.block_list_gpu),
        (0x88, state.preempt_counter_gpu),
        (0x90, state.preempt_counter),
    ] {
        put_u64(&mut out, offset, value);
    }
    for (offset, value) in [
        (0x08, u32::MAX),
        (0x0c, state.grow_engine),
        (0x10, state.priority),
        (0x44, state.chunk_counters[1]),
        (0x48, state.chunk_counters[0]),
        (0x54, state.populated_blocks),
        (0x58, state.block_units_64k),
        (0x7c, state.sma_mode),
        (0x98, u32::from(state.compute)),
        (0x9c, state.policy_value),
    ] {
        put_u32(&mut out, offset, value);
    }
    out
}

/// Dimensions of a HAL400 UMA pool directory and block inventory.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) struct G18UmaGeometry {
    pub(crate) pool_bytes: u64,
    pub(crate) block_bytes: u64,
    pub(crate) block_count: u32,
    pub(crate) directory_bytes: u64,
    pub(crate) total_1k_chunks: u64,
    pub(crate) directory_bytes_per_usc: u64,
    pub(crate) chunks_per_usc: u32,
}

/// Derive HAL400 UMA directory and block geometry for `uscs` shader cores.
pub(crate) fn g18_uma_geometry(
    max_bytes: u64,
    block_bytes: u64,
    uscs: u32,
    chunks64k: bool,
    page_aligned: bool,
    page_shift: u32,
) -> Option<G18UmaGeometry> {
    if uscs == 0
        || uscs > 128
        || !block_bytes.is_power_of_two()
        || block_bytes < 0x10000
        || !(12..=16).contains(&page_shift)
    {
        return None;
    }
    let pool_bytes = max_bytes & !(block_bytes - 1);
    if pool_bytes == 0 {
        return None;
    }
    let units = u32::try_from(pool_bytes >> 16).ok()?;
    let per_usc = units.checked_add(uscs - 1)? / uscs;
    let raw_directory = per_usc.checked_mul(if chunks64k { 4 } else { 512 })?;
    let align = if page_aligned { 1u64 << page_shift } else { 1024 };
    let directory_bytes_per_usc = (u64::from(raw_directory) + align - 1) & !(align - 1);
    Some(G18UmaGeometry {
        pool_bytes,
        block_bytes,
        block_count: u32::try_from(pool_bytes / block_bytes).ok()?,
        directory_bytes: directory_bytes_per_usc.checked_mul(u64::from(uscs))?,
        total_1k_chunks: u64::from(units.checked_mul(64)?),
        directory_bytes_per_usc,
        chunks_per_usc: (units / uscs).checked_mul(64)?,
    })
}

/// Sparse directory layout for HAL400 UMA pools (one extra guard page, GPU base
/// starting 1 KiB before the end of the first page).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) struct G18UmaSparseDirectory {
    pub(crate) reservation_bytes: u64,
    pub(crate) page_bytes: u64,
    pub(crate) initial_page_count: u32,
    pub(crate) gpu_base_offset: u64,
    directory_bytes_per_usc: u64,
}

impl G18UmaSparseDirectory {
    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn page_offset(&self, index: u32) -> Option<u64> {
        if index >= self.initial_page_count {
            return None;
        }
        let offset = self.directory_bytes_per_usc.checked_mul(u64::from(index))?;
        if offset.checked_add(self.page_bytes)? > self.reservation_bytes {
            return None;
        }
        Some(offset)
    }
}

pub(crate) fn g18_uma_sparse_directory(
    geometry: &G18UmaGeometry,
    uscs: u32,
    page_shift: u32,
) -> Option<G18UmaSparseDirectory> {
    if uscs == 0 || uscs > 128 || !(12..=16).contains(&page_shift) {
        return None;
    }
    let page_bytes = 1u64 << page_shift;
    let stride = geometry.directory_bytes_per_usc;
    if stride < page_bytes
        || stride & (page_bytes - 1) != 0
        || stride.checked_mul(u64::from(uscs))? != geometry.directory_bytes
    {
        return None;
    }
    Some(G18UmaSparseDirectory {
        reservation_bytes: geometry.directory_bytes.checked_add(page_bytes)?,
        page_bytes,
        initial_page_count: uscs + 1,
        gpu_base_offset: page_bytes - 0x400,
        directory_bytes_per_usc: stride,
    })
}

/// Compute the 1 MiB-aligned table span (directory reservation + 16 KiB block
/// list) and block-list offset for a G18G UMA pool with `uscs` shader cores.
pub(crate) fn g18_uma_table_layout(
    uscs: u32,
) -> Option<(G18UmaGeometry, G18UmaSparseDirectory, usize, usize)> {
    let uscs = uscs.max(1);
    let geom = g18_uma_geometry(
        G18_UMA_MAX_BYTES,
        G18_UMA_BLOCK_BYTES as u64,
        uscs,
        false,
        true,
        14,
    )?;
    let sparse = g18_uma_sparse_directory(&geom, uscs, 14)?;
    let block_list_off = usize::try_from(sparse.reservation_bytes).ok()?;
    let block_list_bytes = 0x4000usize;
    let raw_table = block_list_off.checked_add(block_list_bytes)?;
    let table_bytes = (raw_table + G18_UMA_BLOCK_BYTES - 1) & !(G18_UMA_BLOCK_BYTES - 1);
    Some((geom, sparse, block_list_off, table_bytes))
}

/// Encode one 32-bit HAL400 UMA block-list entry for a 1 MiB-aligned block VA.
#[inline]
pub(crate) fn g18_uma_block_entry(va: u64, flags: u32) -> Option<u32> {
    if va == 0 || va & 0xf_ffff != 0 || va >= (1u64 << 42) || flags > 0x3ff {
        return None;
    }
    Some(((va >> 20) as u32) | (flags << 22))
}

/// Split a 128-bit active-core bitmask into sixteen 16-bit SMA enable lanes.
pub(crate) fn pack_g18_sma_masks(
    primary: [u64; 2],
    fallback: [u64; 2],
    group_width: u32,
) -> Option<[u64; 4]> {
    if !(1..=16).contains(&group_width) {
        return None;
    }
    let selected = if primary == [0; 2] { fallback } else { primary };
    let mut remaining = u128::from(selected[0]) | (u128::from(selected[1]) << 64);
    let mask = (1u128 << group_width) - 1;
    let mut words = [0u64; 4];
    for group in 0..16 {
        words[group / 4] |= ((remaining & mask) as u64) << ((group % 4) * 16);
        remaining >>= group_width;
    }
    Some(words)
}

/// Derive the four 64-bit HAL400 SMA enable mask words from discovered topology.
pub(crate) fn g18_sma_masks_from_topology(
    core_masks: &[u64],
    num_clusters: u32,
    cores_per_cluster: u32,
) -> [u64; 4] {
    let width = cores_per_cluster.clamp(1, 16);
    let lane_mask = (1u128 << width) - 1;
    let mut packed = 0u128;
    let clusters = (num_clusters as usize).min(core_masks.len()).min(16);
    for (cluster, &mask) in core_masks.iter().take(clusters).enumerate() {
        let shift = cluster * (width as usize);
        if shift < 128 {
            packed |= (u128::from(mask) & lane_mask) << shift;
        }
    }
    let primary = [packed as u64, (packed >> 64) as u64];
    pack_g18_sma_masks(primary, [0; 2], width).unwrap_or([0; 4])
}

#[inline]
fn read_u64(buf: &[u8; G18_UMA_STATE_BYTES], offset: usize) -> u64 {
    let mut bytes = [0u8; 8];
    bytes.copy_from_slice(&buf[offset..offset + 8]);
    u64::from_le_bytes(bytes)
}

#[inline]
fn read_u32(buf: &[u8; G18_UMA_STATE_BYTES], offset: usize) -> u32 {
    let mut bytes = [0u8; 4];
    bytes.copy_from_slice(&buf[offset..offset + 4]);
    u32::from_le_bytes(bytes)
}

/// Pack a 128-byte (16 x u64) HAL400 hardware UMA pool descriptor from the
/// firmware pool state prefix and the four topology SMA enable mask words.
pub(crate) fn pack_g18_uma_descriptor(
    state: &[u8; G18_UMA_STATE_BYTES],
    sma_masks: [u64; 4],
) -> [u64; G18_UMA_DESCRIPTOR_BYTES / 8] {
    [
        ((read_u64(state, 0x1c) << 40) & 0xfffc_0000_0000_0000) | (read_u64(state, 0x14) >> 10),
        read_u64(state, 0x24),
        read_u64(state, 0x2c),
        sma_masks[0],
        sma_masks[1],
        sma_masks[2],
        sma_masks[3],
        read_u64(state, 0x34) << 7,
        read_u64(state, 0x3c) << 7,
        read_u64(state, 0x44),
        (u64::from(read_u32(state, 0x58)) << 44) | (read_u64(state, 0x4c) >> 6),
        u64::from(read_u32(state, 0x54)),
        read_u64(state, 0x5c),
        read_u64(state, 0x64),
        read_u64(state, 0x6c),
        read_u64(state, 0x74),
    ]
}

/// Validate a HAL400 parameter-buffer page-list GPU VA: 128-byte aligned,
/// bit 42 clear, and inside the `[0x10_0000_0000, 0x80_0000_0000)` lower range.
#[cfg(CONFIG_KUNIT = "y")]
pub(crate) const fn g18_pb_row_address_valid(address: u64) -> bool {
    address >= 0x10_0000_0000
        && address < 0x80_0000_0000
        && (address & 0x7f) == 0
        && (address & (1u64 << 42)) == 0
}

/// Reconstruct the parameter-buffer page-list GPU VA from a hardware PB row's
/// first two dwords (`sksm_install_pb_desc` format).
#[cfg(CONFIG_KUNIT = "y")]
pub(crate) const fn g18_pb_row_decoded_address(row: [u32; 4]) -> u64 {
    let low = (row[0] & !7) as u64;
    let seg = ((row[1] >> 28) & 0x7) as u64;
    let base = (seg + 1) << 36;
    base | (low << 4)
}

/// Encode a HAL400 (`ChannelForm::M6`) tag-15 queue configuration record.
///
/// Compared to M5 (`0x86` bytes), M6 inserts a 4-byte extension flag at `+0x6e`
/// and an 8-byte extension value at `+0x72`, placing the parameter-buffer tuple
/// at `+0x7a..+0x92` inside a `0x98`-byte record.
#[allow(clippy::too_many_arguments)]
pub(crate) fn encode_sksm_queue_config_m6(
    dst: &mut [u8],
    kick_ring_va: u64,
    kick_ring_fw_va: u64,
    qid: u32,
    install: bool,
    prio: u8,
    dm: u16,
    policy: u16,
    context_id: u32,
    fl_va: u64,
    fl_gen: u64,
    fl_slot: u32,
    scheduler_va: u64,
    qos_slot: u32,
    qos_update: bool,
    owner_pid: u32,
    pb_va: u64,
    pb_token: u64,
    pb_slot: u32,
    fragment_qid: u32,
    comp_seed: Option<u64>,
    context_update: bool,
) {
    dst[..0xc0].fill(0);
    put_u32(dst, 0x00, 0x0f);
    put_u64(dst, 0x08, kick_ring_va);
    put_u64(dst, 0x10, kick_ring_fw_va);
    put_u16(dst, 0x18, qid as u16);
    put_u32(dst, 0x1a, u32::from(install));
    put_u32(dst, 0x1e, u32::from(prio));
    put_u32(dst, 0x22, u32::from(dm));
    if let Some(seed) = comp_seed {
        put_u32(dst, 0x26, 1);
        put_u64(dst, 0x2a, seed);
    }
    put_u32(dst, 0x32, context_id);
    put_u64(dst, 0x36, fl_va);
    put_u64(dst, 0x3e, fl_gen);
    put_u32(dst, 0x46, fl_slot);
    put_u64(dst, 0x4a, scheduler_va);
    put_u32(dst, 0x52, u32::from(qos_update));
    put_u32(dst, 0x56, qos_slot);
    put_u32(dst, 0x5a, owner_pid);
    put_u32(dst, 0x5e, u32::from(policy));
    put_u32(dst, 0x62, u32::from(context_update));
    put_u32(dst, 0x66, 1);
    // +0x6a: reserved u32 (0), +0x6e: extension_flag u32 (0), +0x72: extension u64 (0).
    put_u64(dst, 0x7a, pb_va);
    put_u64(dst, 0x82, pb_token);
    put_u32(dst, 0x8a, pb_slot);
    put_u32(dst, 0x8e, fragment_qid);
}

/// Encode a 0x1020-byte HAL400 compute command descriptor and return its main
/// register checkpoint count for the SKSM kick entry (`rce[0].tag`).
pub(crate) fn encode_sksm_compute_g18(
    d: &mut [u8],
    a: &SksmComputeArgs,
    cores_per_cluster: u32,
) -> u16 {
    d[..G18_COMPUTE_COMMAND_BYTES].fill(0);
    let key = (u64::from(a.context_id) << 8) | u64::from(a.work_state_word & 0x3f);
    let pre = a.preempt_gva;
    let op = a.operand_gva;
    let clusters = a.num_clusters.clamp(1, 16);
    let width = cores_per_cluster.clamp(1, 16);
    let extent = u64::from(width + 10 * clusters - 10) * 0x1800;
    let operand_stride = (extent + u64::from(clusters) * 64 + 0x3ff) & !0x3ff;
    let op_a = (op + operand_stride) & 0x7ff_ffff_fc00;
    let op_b = op & 0x7ff_ffff_fc00;
    let support_control = op + 2 * operand_stride;

    let scratch = a.ray.gen2;
    let scs = scratch.enabled();
    let ift = a.ray.tables.m5_words();
    let obj_ids: u64 = 0x0000_0001_0000_0001;
    let submit_seq = u64::from(a.kick_count) + 1;
    let control: u64 = 0x1_5402_4201;

    let mut mode: u64 = 0x14c0_8a60;
    if clusters > 2 || a.sampler_heap_va != 0 {
        mode |= 0x1c;
    }
    let dispatch: u64 = (if scs {
        scratch.window_word()
    } else {
        0x00ff_0000
    }) | (u64::from(a.matrix_ops) << 25);

    let main_count: u16 = {
        let (ckpt, total) = {
            let mut rw = RegWriter::new(d, 0x040);
            if scs {
                rw.push(0x81e9, 1);
            }
            if a.matrix_ops {
                rw.push(0x81f9, 1);
            }
            for &(reg, val) in &[
                (0x1a510, pre),
                (0x1a420, a.cdm_base_va),
                (0x1a4d0, pre + 0x1480),
                (0x1a4d8, pre + 0x1488),
                (0x1a4e0, pre + 0x1490),
                (0x1a4e8, pre + 0x1498),
                (0x1a440, control),
                (0xa5e1, G18_DEFAULT_RESOURCE_WORD),
            ] {
                rw.push(reg, val);
            }
            if a.sampler_heap_va != 0 {
                rw.push(0xa0f1, a.sampler_heap_va & !0xfff);
            }
            let next_driver = scratch.driver_word().wrapping_add(1);
            let driver_val = if next_driver < 32 { next_driver } else { 0 };
            for &(reg, val) in &[
                (0x1a458, mode),
                (0x101d9, 0x1c),
                (0xa111, G18_ADDRESS_WINDOWS[0]),
                (0xa131, G18_ADDRESS_WINDOWS[1]),
                (0xa151, G18_ADDRESS_WINDOWS[2]),
                (0x1a079, ift[0]),
                (0x1a081, ift[1]),
                (0x1a049, ift[2]),
                (0x1a051, ift[3]),
                (0x1a0a9, ift[4]),
                (0x1a0b1, ift[5]),
                (0x101d1, scratch.size_word()),
                (0x1a0d9, scratch.stack_word() & 0xffff_fff8),
                (0x1a109, driver_val),
                (0x107a1, dispatch),
                (0x1a540, obj_ids),
                (0x11209, obj_ids),
                (0xa351, obj_ids),
                (0xa731, 0),
                (0x10201, key),
                (0x10428, key),
                (0x10241, i64::from(a.free_list_slot as i32) as u64),
                (0xa611, 0),
                (0x10229, (support_control & 0x7ff_ffff_ffc0) | (1u64 << 60)),
            ] {
                rw.push(reg, val);
            }
            if scs {
                rw.push(0x81e1, 1);
            }
            if a.matrix_ops {
                rw.push(0x81f1, 1);
            }
            for &(reg, val) in &[
                (0x10099, op_a | 5),
                (0x10091, op_a + extent),
                (0xa5c1, op_b | 5),
                (0xa5c9, op_b + extent),
            ] {
                rw.push(reg, val);
            }
            let ckpt = rw.count as u16;
            rw.push(0xa731, 0);
            rw.push(0x1a440, control | 8);
            (ckpt, rw.count as u16)
        };
        put_u64(d, 0x740, a.desc_low_va + 0x040);
        put_u16(d, 0x748, total);
        put_u16(d, 0x018, ckpt);
        put_u16(d, 0x01a, total);
        put_u16(d, 0x01c, total);
        ckpt
    };

    {
        let sec_count = {
            let mut rw = RegWriter::new(d, 0x760);
            for &(reg, val) in &[
                (0x10099, op_b | 5),
                (0x10091, op_b + extent),
                (0xa5c1, op_a | 5),
                (0xa5c9, op_a + extent),
            ] {
                rw.push(reg, val);
            }
            rw.count as u16
        };
        put_u64(d, 0xe60, a.desc_low_va + 0x760);
        put_u16(d, 0xe68, sec_count);
    }

    put_u32(d, 0x000, 3);
    put_u64(d, 0x004, submit_seq);
    put_u32(d, 0x00c, a.context_id);
    put_u64(d, 0x010, a.work_state_va);
    put_u32(d, 0x020, 0);
    put_u64(d, 0xed8, pre);
    put_u64(d, 0xee0, a.cdm_end_va);
    put_u64(d, 0xf08, control);
    put_u32(d, 0xf20, 1);
    put_u32(d, 0xf28, u32::MAX);
    put_u64(d, 0xf40, a.stamp_va);
    put_u64(d, 0xf48, a.aux_stamp_va);
    put_u32(d, 0xf50, a.stamp_val);
    put_u32(d, 0xf54, a.qid);
    put_u32(d, 0xf58, a.channel_index);
    put_u64(d, 0xf60, a.kick_ts);
    put_u64(d, 0xf68, 1);
    put_u32(d, 0xf70, a.kick_count);
    put_u64(d, 0xf7c, a.status_va[0]);
    put_u64(d, 0xf84, a.status_va[1]);
    put_u64(d, 0xf8c, a.ts_start_va);
    put_u64(d, 0xf94, a.ts_end_va);
    d[0xfb4] = u8::from(a.free_list_control_va != 0);
    put_u64(d, 0xfb5, a.free_list_control_va);
    put_u64(d, 0x1006, dispatch);
    put_u32(d, 0x100e, 0);

    main_count
}

/// Initialize a 0xc000-byte HAL400 deflake buffer with viewport state at `+0x2c00`.
pub(crate) fn initialize_g18_deflake(page: &mut [u8], width: u32, height: u32) -> bool {
    if page.len() < G18_DEFLAKE_BYTES
        || !(1..=16384).contains(&width)
        || !(1..=16384).contains(&height)
    {
        return false;
    }
    let half = |v: u32| -> u32 {
        let b = 31 - v.leading_zeros();
        ((b + 126) << 23) | ((v << (23 - b)) & 0x7f_ffff)
    };
    page[..G18_DEFLAKE_BYTES].fill(0);
    for (off, val) in [
        (0x2c00usize, 0x3000u32),
        (0x2c04, 0x8000_0000 | (width.div_ceil(32) - 1)),
        (0x2c08, height.div_ceil(32) - 1),
        (0x2c10, half(width)),
        (0x2c14, half(width)),
        (0x2c18, half(height)),
        (0x2c1c, half(height) | 0x8000_0000),
        (0x2c24, 0x3f80_0000),
    ] {
        put_u32(page, off, val);
    }
    true
}

/// Encode HAL400 TA (`0x980` bytes) and 3D (`0x2240` bytes) render command
/// descriptors and return their SKSM RCE checkpoint slots.
pub(crate) fn encode_sksm_render_g18(
    ta: &mut [u8],
    fs: &mut [u8],
    a: &SksmRenderArgs<'_>,
) -> (KickSlots, KickSlots) {
    let p = a.pkt;
    let d = SksmRenderPassDerived::compute(p, a.usc_exec_base);
    let v = SksmRenderDynamic::with(a, &d, true);
    ta[..G18_TA_COMMAND_BYTES].fill(0);
    fs[..G18_3D_COMMAND_BYTES].fill(0);

    let key = v.key;
    let clusters = a.num_clusters.max(1);
    let few_primitives =
        (p.render_flags & uapi::drm_aurora_render_flags_DRM_AURORA_RENDER_FEW_PRIMITIVES) != 0;
    let groups = if few_primitives { 1 } else { clusters };
    let min_free_tvb: u64 = 32 + 16 * u64::from(clusters);
    let (seg_ctrl, seg_idx): (u64, u64) = match groups {
        1 => (1, 0),
        2 => (0x0020_0440, 4),
        4 => (0x0028_0540, 4),
        8 => (0x0030_0640, 4),
        _ => (0x0020_0440, 4),
    };
    let disp_ctrl: u64 = if clusters > 4 { 0x10c0_88fc } else { 0x10c0_8860 };
    let frag_disp: u64 = if clusters > 4 { 0x88fc } else { 0x8860 };

    let tilemap = v.tilemap;
    let layermeta = v.ta_layermeta;
    let heapmeta = v.heapmeta;
    let tpc = compact_va(a.tpc_va);
    let gtp = |i: usize| -> u64 {
        if groups < 2 || a.gtp_va[i] == 0 {
            0
        } else {
            compact_va(a.gtp_va[i])
        }
    };
    let deflake_aux = v.deflake_aux;
    let deflake_stream = v.deflake_stream;
    let vdm = v.vdm;

    let samples = 1u32 << d.samples_log2;
    let isp_sample_ctrl: u64 = if samples <= 1 {
        0
    } else {
        u64::from(samples) << 16
    };
    let fs_resource_word = if samples >= 4 {
        G18_MSAA4_FRAGMENT_RESOURCE_WORD
    } else {
        G18_DEFAULT_RESOURCE_WORD
    };

    let aux_flags: u64 = 0x10_c000
        | u64::from(few_primitives)
        | (u64::from(
            (p.render_flags & uapi::drm_aurora_render_flags_DRM_AURORA_RENDER_DBIAS_IS_INT) != 0,
        ) << 18);
    let empty_flag =
        (p.render_flags & uapi::drm_aurora_render_flags_DRM_AURORA_RENDER_PROCESS_EMPTY_TILES) != 0;
    let main_tile_cfg = d.tile_config
        | (u64::from(!empty_flag) << 17)
        | (u64::from(
            p.depth_base != 0 && ((p.zls_ctrl & (1 << 15)) != 0 || (p.zls_ctrl & (1 << 19)) == 0),
        ) << 18)
        | (u64::from(
            p.stencil_base != 0 && ((p.zls_ctrl & (1 << 14)) != 0 || (p.zls_ctrl & (1 << 18)) == 0),
        ) << 19);

    let tile_state: u64 = 0x20_0003_6011
        | ((d.tiles_x - 1) << 42)
        | ((d.tiles_y - 1) << 52)
        | ((d.utile_config & 0xf000) << 26)
        | if p.layers > 1 { 1u64 << 32 } else { 0 };

    let n_ta = {
        let mut rw = RegWriter::new(ta, 0x060);
        for &(reg, val) in &[
            (0x10141, 0x200),
            (0x1c039, tilemap),
            (0x1c9c8, tilemap),
            (0x1c041, gtp(1)),
            (0x1c9d0, gtp(1)),
            (0x1c0a1, tpc),
            (0x1c031, heapmeta),
            (0x1c9c0, heapmeta),
            (0x1c051, 0x003a_0012_006b_0003),
            (0x1c061, 1),
            (0x10149, d.utile_config),
            (0x10139, p.ppp_multisamplectl),
            (0x10111, deflake_stream),
            (0x1c9b0, deflake_stream),
            (0x10119, deflake_aux),
            (0x1c9b8, deflake_aux),
            (0x1c958, 1),
            (0x1c950, v.deflake),
            (0x1c930, 0),
            (0x1c880, vdm),
            (0x1c948, gtp(4)),
            (0x1c888, gtp(5)),
            (0x1c890, seg_ctrl),
            (0x1c918, seg_idx),
            (0x1c079, layermeta),
            (0x1c9d8, layermeta),
            (0x1c089, gtp(2)),
            (0x1c9e0, gtp(2)),
            (0x16c41, gtp(6) & !0x7f),
            (0x1ca40, gtp(6) & !0x7f),
            (0x1c9a8, min_free_tvb),
            (0x1c920, gtp(7) & !0x3f),
            (0x10151, 0),
            (0x1c199, 0),
            (0x1c1a1, 0),
            (0x1c1a9, 0),
            (0x1c1b1, 0),
            (0x1c1b9, 0),
            (0xa5e9, G18_DEFAULT_RESOURCE_WORD),
            (0x1c8f8, disp_ctrl),
            (0x1c0b1, d.region_size),
            (0x1c850, d.region_size),
            (0x10131, 0x88),
            (0x10121, p.ppp_ctrl | 0x200),
            (0x10129, d.pixels),
            (0x101b9, d.screen),
            (0x1c069, d.x_blocks_10),
            (0x1c071, d.y_blocks_10),
            (0x1c081, d.macro_tiles),
            (0x1c0a9, d.utile_slots),
            (0x1ca50, d.screen),
            (0x1ca58, d.utile_config),
            (0x1ca60, 0x200),
            (0x1ca70, d.x_blocks_10),
            (0x1ca78, d.y_blocks_10),
            (0x1ca68, d.macro_tiles),
            (0x10171, 0x100),
            (0x10169, d.layer_mode),
            (0xa109, G18_ADDRESS_WINDOWS[0]),
            (0xa129, G18_ADDRESS_WINDOWS[1]),
            (0xa149, G18_ADDRESS_WINDOWS[2]),
            (0x1c8e0, u64::MAX),
            (0x1c8e8, u64::MAX),
            (0x1c898, 0x700),
            (0x101e1, 0x1c),
            (0x1c9e8, d.layer_mode & 0x47ff),
            (0x1a089, 0),
            (0x1a091, 0),
            (0x1a059, 0),
            (0x1a061, 0),
            (0x1a0b9, 0),
            (0x1a0c1, 0),
            (0x101c9, 0),
            (0x1a0e1, 8),
            (0x1a111, 1),
            (0x10799, 0x00ff_0000),
        ] {
            rw.push(reg, val);
        }
        if a.mesh_storage != 0 {
            rw.push(0x1ca48, a.mesh_storage);
        }
        for &(reg, val) in &[
            (0x1c830, u64::from(a.pb_slot)),
            (0x1ca30, a.pm_scratch & !63),
            (0x16c39, a.pm_scratch & !63),
            (0x1c910, a.pm_metric),
            (0x1ca10, a.ta_ids),
            (0x11201, a.ta_ids),
            (0x0a349, a.ta_ids),
            (0x0a739, 0),
            (0x10209, key),
            (0x1c9f0, key),
            (0x10249, u64::from(a.fl_slot)),
            (0x0a619, 0),
            (0x0a739, 0),
            (0x1c880, deflake_stream),
            (0x1c898, 0x701),
        ] {
            rw.push(reg, val);
        }
        rw.count
    };
    let ta_rce = (n_ta - 3) as u16;
    put_u32(ta, 0x000, 0);
    put_u64(ta, 0x004, v.ta_sequence);
    put_u32(ta, 0x00c, a.context_id);
    put_u64(ta, 0x010, a.kick_record_va);
    put_u32(ta, 0x018, a.pb_slot);
    put_u32(ta, 0x01c, a.cluster_affinity);
    put_u64(ta, 0x020, a.pb_va);
    put_u64(ta, 0x028, a.scene_va);
    put_u64(ta, 0x030, a.scene_end_va);
    put_u16(ta, 0x038, ta_rce);
    put_u16(ta, 0x03a, n_ta as u16);
    put_u16(ta, 0x03c, n_ta as u16);
    put_u64(ta, 0x060 + 0x700, a.ta_desc_low_va + 0x060);
    put_u16(ta, 0x060 + 0x708, n_ta as u16);
    put_u64(ta, 0x780, a.tpc_va);
    put_u64(ta, 0x788, a.tpc_size);
    put_u32(ta, 0x79c, a.fs_qid);
    put_u32(ta, 0x7a0, a.stamp_val);
    put_u32(ta, 0x7a4, u32::from(a.fragment_busy));
    put_u64(ta, 0x7a8, a.fs_kick_ts & 0x00ff_ffff_ffff);
    ta[0x7b0] = a.pass_seq;
    ta[0x7b1] = a.pass_seq;
    put_u64(ta, 0x7d6, deflake_stream);
    put_u64(ta, 0x85e, 0x700);
    put_u32(ta, 0x86e, (a.ta_ids >> 32) as u32);
    put_u32(ta, 0x876, u32::MAX);
    put_u32(ta, 0x892, 1);
    put_u32(
        ta,
        0x89a,
        u32::from(
            (p.render_flags & uapi::drm_aurora_render_flags_DRM_AURORA_RENDER_SHADER_WRITES) != 0,
        ),
    );
    put_u64(ta, 0x8a6, a.ta_stamp_va);
    put_u64(ta, 0x8ae, a.ta_aux_stamp_va);
    put_u32(ta, 0x8b6, a.stamp_val);
    put_u32(ta, 0x8ba, a.ta_qid);
    put_u32(ta, 0x8be, a.render_channel);
    put_u64(ta, 0x8c6, v.ta_completion);
    put_u64(ta, 0x8ce, a.ta_ids & 0xffff_ffff);
    put_u64(ta, 0x8fe, a.timestamp_va);
    put_u64(ta, 0x906, a.timestamp_va + 8);
    put_u64(ta, 0x91e, G18_RENDER_USC_REQUIRED[0]);
    put_u64(ta, 0x92e, a.fl_ctrl_va);
    ta[0x936] = 1;
    put_u64(ta, 0x937, v.tail_descriptor);

    let stencil_word = v.stencil_word;

    let n_f0 = {
        let mut rw = RegWriter::new(fs, 0x0a0);
        for &(reg, val) in &[
            (0x8139, 1),
            (0x10009, d.utile_config),
            (0x15379, p.eot.rsrc_spec),
            (0x15381, v.eot_va),
            (0x153b1, p.eot.rsrc_spec << 32),
            (0x153b9, v.eot_va),
            (0x15369, p.bg.rsrc_spec),
            (0x15371, v.bg_va),
            (0x15131, u64::from(p.isp_merge_upper_x)),
            (0x15139, u64::from(p.isp_merge_upper_y)),
            (0x100a1, 0),
            (0x15069, 0),
            (0x15071, 0),
            (0x16058, 0),
            (0x10019, p.ppp_multisamplectl),
            (0x16469, d.macro_size),
            (0x16030, d.macro_size),
            (0x16471, d.screen),
            (0xa101, G18_ADDRESS_WINDOWS[0]),
            (0xa121, G18_ADDRESS_WINDOWS[1]),
            (0xa141, G18_ADDRESS_WINDOWS[2]),
            (0x10791, 0x2000_00ff_03ef),
            (0x16098, a.heapmeta_va),
            (0x15021, aux_flags),
            (0x15211, (u64::from(p.height_px) << 32) | u64::from(p.width_px)),
            (0x15049, 0x10_0000),
            (0x10051, isp_sample_ctrl),
            (0xa5f1, fs_resource_word),
            (0x15321, u64::from(p.isp_zls_pixels)),
            (0x15301, u64::from(p.depth_clear_value)),
            (0x15309, stencil_word),
            (0x15311, p.isp_oclqry_base),
            (0x15319, p.zls_ctrl),
            (0x15349, 0x0404_0404),
            (0x15351, 0),
            (0x15329, p.depth_base),
            (0x15331, p.depth_base),
            (0x15339, p.stencil_base),
            (0x15341, p.stencil_base),
            (0x15231, 0),
            (0x15221, 0),
            (0x15239, 0),
            (0x15229, 0),
            (0x15401, u64::from(p.depth_stride_bytes)),
            (0x15421, u64::from(p.depth_stride_bytes)),
            (0x15409, u64::from(p.stencil_stride_bytes)),
            (0x15429, u64::from(p.stencil_stride_bytes)),
            (0x153c1, p.depth_comp_base),
            (0x15411, u64::from(p.depth_comp_stride_bytes)),
            (0x153c9, p.depth_comp_base),
            (0x15431, u64::from(p.depth_comp_stride_bytes)),
            (0x153d1, p.stencil_comp_base),
            (0x15419, u64::from(p.stencil_comp_stride_bytes)),
            (0x153d9, p.stencil_comp_base),
            (0x15439, u64::from(p.stencil_comp_stride_bytes)),
            (0x16429, a.tilemap_va),
            (0x16060, v.fs_layermeta),
            (0x16431, (4 * d.region_size) << 24),
            (0x10039, main_tile_cfg),
            (0x16020, 0),
            (0x16451, 0),
            (0x15359, 0),
            (0x16138, frag_disp),
            (0x16461, a.aux_fb_va),
            (0x16090, a.aux_fb_va),
            (0x101e9, 0x1c),
            (0x160a8, 0),
            (0x16068, tile_state),
            (0x1a099, 0),
            (0x1a0a1, 0),
            (0x1a069, 0),
            (0x1a071, 0),
            (0x1a0c9, 0),
            (0x1a0d1, 0),
            (0x101c1, 0),
            (0x1a0e9, 8),
            (0x1a119, 1),
            (0x160e0, a.fs_ids),
            (0x111f9, a.fs_ids),
            (0x0a341, a.fs_ids),
            (0x1c838, u64::from(a.pb_slot)),
            (0x1ca28, a.pm_scratch & !15),
            (0x0a741, 0),
            (0x10211, key),
            (0x10420, key),
            (0x10251, u64::from(a.fl_slot)),
            (0x0a621, 0),
            (0x8131, 1),
            (0x0a741, 0),
            (0x16020, 1),
            (0x160a8, 0x20),
            (0x16068, 0x4_0000),
        ] {
            rw.push(reg, val);
        }
        rw.finish_m5(a.fs_desc_low_va)
    };

    // Partial-render ZLS flags: force depth/stencil store on split-store,
    // load+store on split-resume, and load on final split-load (including
    // compressed aux bits when aux buffers are attached).
    let p_store_zls = p.zls_ctrl
        | if p.depth_base != 0 { 1 << 19 } else { 0 }
        | if p.depth_base != 0 && p.depth_comp_base != 0 { 1 << 6 } else { 0 }
        | if p.stencil_base != 0 { 1 << 18 } else { 0 }
        | if p.stencil_base != 0 && p.stencil_comp_base != 0 { 1 << 8 } else { 0 };
    let p_load_zls = p.zls_ctrl
        | if p.depth_base != 0 { 1 << 15 } else { 0 }
        | if p.depth_base != 0 && p.depth_comp_base != 0 { 1 << 2 } else { 0 }
        | if p.stencil_base != 0 { 1 << 14 } else { 0 };
    let p_resume_zls = p_store_zls | p_load_zls;

    let store_flag = if d.samples_log2 == 0 {
        empty_flag
    } else {
        empty_flag && (p.bg.rsrc_spec & (1 << 6)) != 0
    };
    let store_empty = store_flag || p.depth_base != 0 || p.stencil_base != 0;
    let load_empty = d.samples_log2 > 0 || empty_flag;

    let partial_tile_base = d.tile_config & 0x1_ffff;
    let n_f1 = {
        let mut rw = RegWriter::new(fs, 0x7c0);
        for &(reg, val) in &[
            (0x15379, p.partial_eot.rsrc_spec),
            (0x15381, v.peot_va),
            (0x153b1, p.partial_eot.rsrc_spec << 32),
            (0x153b9, v.peot_va),
            (
                0x10039,
                ((partial_tile_base | 0x20_0000) & !(1 << 16)) | (u64::from(store_empty) << 16),
            ),
            (0x15331, p.depth_base),
            (0x153c9, p.depth_comp_base),
            (0x15341, p.stencil_base),
            (0x153d9, p.stencil_comp_base),
            (0x15421, u64::from(p.depth_stride_bytes)),
            (0x15431, u64::from(p.depth_comp_stride_bytes)),
            (0x15429, u64::from(p.stencil_stride_bytes)),
            (0x15439, u64::from(p.stencil_comp_stride_bytes)),
            (0x15221, 0),
            (0x15229, 0),
            (0x15319, p_store_zls),
            (0x15349, 0x0404_0404),
        ] {
            rw.push(reg, val);
        }
        rw.finish_m5(a.fs_desc_low_va)
    };

    let n_f2 = {
        let mut rw = RegWriter::new(fs, 0xee0);
        for &(reg, val) in &[
            (0x15379, p.partial_eot.rsrc_spec),
            (0x15381, v.peot_va),
            (0x153b1, p.partial_eot.rsrc_spec << 32),
            (0x153b9, v.peot_va),
            (0x15369, p.partial_bg.rsrc_spec),
            (0x15371, v.pbg_va),
            (0x10039, (partial_tile_base & !(1 << 16)) | 0x20_0000),
            (0x15331, p.depth_base),
            (0x153c9, p.depth_comp_base),
            (0x15341, p.stencil_base),
            (0x153d9, p.stencil_comp_base),
            (0x15421, u64::from(p.depth_stride_bytes)),
            (0x15431, u64::from(p.depth_comp_stride_bytes)),
            (0x15429, u64::from(p.stencil_stride_bytes)),
            (0x15439, u64::from(p.stencil_comp_stride_bytes)),
            (0x15221, 0),
            (0x15229, 0),
            (0x15309, stencil_word),
            (0x15329, p.depth_base),
            (0x153c1, p.depth_comp_base),
            (0x15339, p.stencil_base),
            (0x153d1, p.stencil_comp_base),
            (0x15319, p_resume_zls),
            (0x15349, 0x0404_0404),
        ] {
            rw.push(reg, val);
        }
        rw.finish_m5(a.fs_desc_low_va)
    };

    let n_f3 = {
        let mut rw = RegWriter::new(fs, 0x1600);
        let load_tile_cfg = ((partial_tile_base | 0x20_0000) & !(1 << 16))
            | (u64::from(load_empty) << 16);
        for &(reg, val) in &[
            (0x15369, p.partial_bg.rsrc_spec),
            (0x15371, v.pbg_va),
            (0x10039, load_tile_cfg),
            (0x15309, stencil_word),
            (0x153b1, p.eot.rsrc_spec << 32),
            (0x153b9, v.eot_va),
            (0x15329, p.depth_base),
            (0x153c1, p.depth_comp_base),
            (0x15339, p.stencil_base),
            (0x153d1, p.stencil_comp_base),
            (0x15319, p_load_zls),
            (0x15349, 0x0404_0404),
        ] {
            rw.push(reg, val);
        }
        rw.finish_m5(a.fs_desc_low_va)
    };

    put_u32(fs, 0x000, 1);
    put_u64(fs, 0x004, v.fs_sequence);
    put_u32(fs, 0x00c, a.context_id);
    put_u64(fs, 0x020, a.kick_record_va);
    put_u64(fs, 0x028, a.pb_va);
    put_u64(fs, 0x030, a.scene_va);
    put_u64(fs, 0x038, a.scene_end_va);
    put_u64(fs, 0x040, a.tilemap_va);
    put_u64(fs, 0x048, p.ppp_multisamplectl);
    put_u32(fs, 0x050, samples);
    put_u32(fs, 0x054, d.macro_size as u32);
    put_u64(
        fs,
        0x068,
        u64::from(p.isp_merge_upper_x) | (u64::from(p.isp_merge_upper_y) << 32),
    );
    put_u32(fs, 0x078, (d.tiles_x * d.tiles_y) as u32);
    put_u16(fs, 0x080, (n_f0 - 4) as u16);
    put_u16(fs, 0x082, (n_f0 - 2) as u16);
    put_u16(fs, 0x084, (n_f0 - 2) as u16);
    put_u16(fs, 0x088, n_f0 as u16);
    fs[0x090] = a.pass_seq;

    put_u64(fs, 0x1d20, p.isp_dbias_base);
    put_u64(fs, 0x1d30, p.isp_scissor_base);
    put_u64(fs, 0x1d40, p.isp_oclqry_base);
    put_u64(fs, 0x1d58 + 18 * 16, p.bg.rsrc_spec);
    put_u64(fs, 0x1d58 + 18 * 16 + 8, v.bg_va);
    put_u64(fs, 0x1d58 + 21 * 16, p.partial_bg.rsrc_spec);
    put_u64(fs, 0x1d58 + 21 * 16 + 8, v.pbg_va);
    put_u64(fs, 0x1d58 + 22 * 16, p.zls_ctrl);
    put_u64(fs, 0x1d58 + 22 * 16 + 8, 0x0404_0404);
    put_u64(fs, 0x1ec8, p.depth_base);
    put_u64(fs, 0x1ed0, u64::from(p.depth_stride_bytes));
    put_u64(fs, 0x1ed8, u64::from(p.depth_comp_stride_bytes));
    put_u64(fs, 0x1ee0, p.depth_base);
    put_u64(fs, 0x1ee8, p.depth_base);
    put_u64(fs, 0x1ef0, p.depth_comp_base);
    put_u64(fs, 0x1ef8, p.stencil_base);
    put_u64(fs, 0x1f00, u64::from(p.stencil_stride_bytes));
    put_u64(fs, 0x1f08, u64::from(p.stencil_comp_stride_bytes));
    put_u64(fs, 0x1f10, p.stencil_base);
    put_u64(fs, 0x1f18, p.stencil_base);
    put_u64(fs, 0x1f20, p.stencil_comp_base);
    put_u64(fs, 0x1f38, isp_sample_ctrl);
    put_u64(fs, 0x1f40, aux_flags);
    put_u64(fs, 0x1f48, u64::from(p.width_px) | (u64::from(p.height_px) << 32));
    put_u64(fs, 0x1f50, 0x10_0000);
    put_u64(fs, 0x1f58, main_tile_cfg);
    put_u64(fs, 0x1f74, p.eot.rsrc_spec << 32);
    put_u64(fs, 0x1f7c, v.eot_va);
    put_u64(fs, 0x1f94, p.partial_eot.rsrc_spec << 32);
    put_u64(fs, 0x1f9c, v.peot_va);
    put_u64(fs, 0x1fa8, v.zs_clear);
    put_u32(fs, 0x1fb0, u32::from(p.sample_size_bytes));
    put_u64(fs, 0x1fd0, u64::from(p.isp_zls_pixels));

    put_u32(fs, 0x2108, (a.fs_ids >> 32) as u32);
    put_u32(fs, 0x2110, u32::MAX);
    put_u32(fs, 0x2124, u32::from(empty_flag));
    put_u32(fs, 0x2128, u32::from(store_flag));
    put_u32(fs, 0x212c, u32::from(load_empty));
    put_u64(fs, 0x2140, a.fs_stamp_va);
    put_u64(fs, 0x2148, a.fs_aux_stamp_va);
    put_u32(fs, 0x2150, a.stamp_val);
    put_u32(fs, 0x2154, a.fs_qid);
    put_u32(fs, 0x2158, a.render_channel);
    put_u64(fs, 0x2160, v.fs_completion);
    put_u64(fs, 0x2168, a.fs_ids & 0xffff_ffff);
    put_u64(fs, 0x2198, a.timestamp_va + 16);
    put_u64(fs, 0x21a0, a.timestamp_va + 24);
    put_u64(fs, 0x21b8, G18_RENDER_USC_REQUIRED[1]);
    put_u64(fs, 0x21c8, a.fl_ctrl_va);
    fs[0x21d0] = 1;
    // Pass-per-scene accounting balance against TA completion in PB state.
    put_u32(fs, 0x21f9, 1);
    fs[0x21fd] = 1;

    (
        [Some((0x060, ta_rce as u8)), None, None, None],
        [
            Some((0x0a0, (n_f0 - 4) as u8)),
            Some((0x7c0, n_f1 as u8)),
            Some((0xee0, n_f2 as u8)),
            Some((0x1600, n_f3 as u8)),
        ],
    )
}
