// SPDX-License-Identifier: GPL-2.0-only

//! HAL400 (Apple M6 / T8152 / G18G) command encoders, UMA pool layout,
//! parameter-buffer helpers, and queue configuration records.

use kernel::prelude::*;
use kernel::uapi;

use crate::abi::{put_u16, put_u32, put_u64};
use crate::chip::PAGE_SIZE;
use crate::cmd::{
    compact_va, KickSlots, RegWriter, SksmComputeArgs, SksmRenderArgs, SksmRenderDynamic,
    SksmRenderPassDerived,
};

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

const G18_RENDER_USC_REQUIRED: [u64; 2] = [0x7d_4000, 0x93_4000];
const G18_ADDRESS_WINDOWS: [u64; 3] = [0xffff_0000_0000, 0x70_0000_0000, 0x71_0000_0000];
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
    d[..COMPUTE_CMD_BYTES].fill(0);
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
                (0xa5e1, DEFAULT_RESOURCE_WORD),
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
    if page.len() < DEFLAKE_BYTES
        || !(1..=16384).contains(&width)
        || !(1..=16384).contains(&height)
    {
        return false;
    }
    let half = |v: u32| -> u32 {
        let b = 31 - v.leading_zeros();
        ((b + 126) << 23) | ((v << (23 - b)) & 0x7f_ffff)
    };
    page[..DEFLAKE_BYTES].fill(0);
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
    ta[..TA_CMD_BYTES].fill(0);
    fs[..FS_CMD_BYTES].fill(0);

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
        MSAA4_FRAGMENT_RESOURCE_WORD
    } else {
        DEFAULT_RESOURCE_WORD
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
            (0xa5e9, DEFAULT_RESOURCE_WORD),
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
