// SPDX-License-Identifier: GPL-2.0-only OR MIT

//! Tier 3 (G13/G14) firmware 27.2 parameter-buffer (TVB) geometry, 127-slot LRU allocator,
//! block-list / BlockControl wire helpers, and render scene scratch layout calculator with
//! no kernel or MMIO dependencies.

use super::v27_2_render::{BufferOp, EncodeError, PbInfoParams, SceneRefs};
use super::v27_2_tiling::TilingLayout;

/// Firmware parameter-buffer manager slot count (127 slots, 0..127).
pub(crate) const NUM_PB_SLOTS: usize = 127;

/// Parameter-buffer page and block geometry (32 KiB pages, 4 pages = 128 KiB blocks).
pub(crate) const PB_PAGE_SHIFT: u32 = 15;
pub(crate) const PB_PAGE_SIZE: usize = 1 << PB_PAGE_SHIFT;
pub(crate) const PB_PAGES_PER_BLOCK: usize = 4;
pub(crate) const PB_BLOCK_SIZE: usize = PB_PAGE_SIZE * PB_PAGES_PER_BLOCK;

/// Default maximum parameter-buffer sizes (matching macOS / drm/asahi).
pub(crate) const PB_MAX_BYTES: usize = 862_322_688;
pub(crate) const PB_MAX_BYTES_NOMEMLESS: usize = PB_MAX_BYTES / 3;
pub(crate) const PB_MAX_BLOCKS: usize = PB_MAX_BYTES / PB_BLOCK_SIZE;
pub(crate) const PB_MAX_BLOCKS_NOMEMLESS: usize = PB_MAX_BYTES_NOMEMLESS / PB_BLOCK_SIZE;
pub(crate) const PB_MAX_PAGES: usize = PB_MAX_BLOCKS * PB_PAGES_PER_BLOCK;
pub(crate) const PB_MAX_PAGES_NOMEMLESS: usize = PB_MAX_BLOCKS_NOMEMLESS * PB_PAGES_PER_BLOCK;

/// Backing byte sizes for the parameter-buffer metadata and lists.
pub(crate) const PB_PAGE_LIST_BYTES: usize = 4 * PB_MAX_PAGES;
pub(crate) const PB_BLOCK_LIST_BYTES: usize = 8 * PB_MAX_BLOCKS;
pub(crate) const PB_BLOCK_CTL_BYTES: usize = 0x40;
pub(crate) const PB_COUNTER_BYTES: usize = 0x40;
pub(crate) const PB_STATS_BYTES: usize = 0x40;
pub(crate) const PB_KERNEL_BUF_BYTES: usize = 0x40;
pub(crate) const PB_AUX_FB_BYTES: usize = 0x8000;

/// Wire offsets inside `BlockControl`, `Counter`, and `Stats`.
pub(crate) const PB_BLOCK_CTL_TOTAL_OFF: usize = 0x00;
pub(crate) const PB_BLOCK_CTL_WPTR_OFF: usize = 0x04;
pub(crate) const PB_STATS_MAX_PAGES_OFF: usize = 0x00;
pub(crate) const PB_STATS_RESET_OFF: usize = 0x20;

/// UAT 16 KiB page size used to round TPC backing allocations.
const UAT_PAGE_SIZE: usize = 0x4000;

const fn align_up(v: usize, align: usize) -> usize {
    (v + align - 1) & !(align - 1)
}

fn put32(b: &mut [u8], at: usize, v: u32) {
    b[at..at + 4].copy_from_slice(&v.to_le_bytes());
}

/// Writes one 128 KiB block descriptor into the firmware-owned block list (`8 * block_index`).
///
/// The block's GPU VA must be 32 KiB aligned (`PB_PAGE_SIZE`). On firmware 27.2, the firmware
/// builds the page list itself from this block descriptor and `BlockControl`.
pub(crate) fn encode_block_descriptor(
    block_list: &mut [u8],
    block_index: usize,
    block_gpu_va: u64,
) -> Result<(), EncodeError> {
    if (block_gpu_va & ((PB_PAGE_SIZE as u64) - 1)) != 0 {
        return Err(EncodeError::InvalidInput);
    }
    let page_num = u32::try_from(block_gpu_va >> PB_PAGE_SHIFT)
        .map_err(|_| EncodeError::InvalidInput)?;
    let off = block_index
        .checked_mul(8)
        .ok_or(EncodeError::BufferTooSmall)?;
    if off + 8 > block_list.len() {
        return Err(EncodeError::BufferTooSmall);
    }
    put32(block_list, off, page_num);
    put32(block_list, off + 4, 0);
    Ok(())
}

/// Updates `BlockControl` (`total` at +0x00, `wptr` at +0x04) with the committed block count.
pub(crate) fn encode_block_control(
    block_ctl: &mut [u8],
    block_count: u32,
) -> Result<(), EncodeError> {
    if block_ctl.len() < PB_BLOCK_CTL_BYTES {
        return Err(EncodeError::BufferTooSmall);
    }
    put32(block_ctl, PB_BLOCK_CTL_TOTAL_OFF, block_count);
    put32(block_ctl, PB_BLOCK_CTL_WPTR_OFF, block_count);
    Ok(())
}

/// Initializes a parameter-buffer `Stats` record (`reset = 1` at +0x20).
pub(crate) fn init_pb_stats(stats: &mut [u8]) -> Result<(), EncodeError> {
    if stats.len() < PB_STATS_BYTES {
        return Err(EncodeError::BufferTooSmall);
    }
    stats[..PB_STATS_BYTES].fill(0);
    put32(stats, PB_STATS_RESET_OFF, 1);
    Ok(())
}

/// Computes the target block count requested by firmware overflow statistics, or `None` if
/// `cur_blocks` already covers `2 * max_pages_used`. When growth is needed, requests
/// `3 * max_pages_used` rounded up to blocks and clamped to `max_blocks_nomemless`.
pub(crate) fn stats_target_blocks(
    max_pages_used: usize,
    cur_blocks: usize,
    max_blocks_nomemless: usize,
) -> Option<usize> {
    let need = (max_pages_used.saturating_mul(2))
        .div_ceil(PB_PAGES_PER_BLOCK)
        .min(max_blocks_nomemless);
    let want = (max_pages_used.saturating_mul(3))
        .div_ceil(PB_PAGES_PER_BLOCK)
        .min(max_blocks_nomemless);
    (need > cur_blocks).then_some(want)
}

/// Selects the parameter-buffer maintenance command (`Rebuild` or `Grow`) required before
/// submitting a render on a binding whose firmware state has `(initialized, published_blocks)`
/// and whose backing has `cur_blocks`.
pub(crate) const fn plan_buffer_op(
    initialized: bool,
    published_blocks: u32,
    cur_blocks: u32,
) -> Option<BufferOp> {
    if !initialized {
        Some(BufferOp::Rebuild)
    } else if cur_blocks > published_blocks {
        Some(BufferOp::Grow)
    } else {
        None
    }
}

/// Builds the [`PbInfoParams`] passed to [`super::v27_2_render::encode_pb_info`] for a
/// standard-sized Tier 3 parameter buffer.
pub(crate) const fn build_pb_info_params(
    slot: u32,
    page_list_va: u64,
    block_list_va: u64,
    block_control_va: u64,
    counter_va: u64,
) -> PbInfoParams {
    PbInfoParams {
        slot,
        page_list: page_list_va,
        page_list_size: PB_PAGE_LIST_BYTES as u32,
        max_blocks: PB_MAX_BLOCKS as u32,
        block_list: block_list_va,
        block_control: block_control_va,
        block_size: PB_BLOCK_SIZE as u32,
        counter: counter_va,
        max_pages: PB_MAX_PAGES as u32,
        max_linear_pages: PB_MAX_PAGES_NOMEMLESS as u32,
    }
}

/// Token identifying a parameter-buffer slot binding and its epoch so a buffer detects
/// whether its previously held slot was evicted and needs a `Rebuild`.
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub(crate) struct SlotToken {
    pub(crate) slot: u32,
    pub(crate) epoch: u64,
}

#[derive(Clone, Copy, Debug, Default)]
struct SlotEntry {
    in_use: bool,
    epoch: u64,
    last_used: u64,
}

/// Pure-`core` 127-slot LRU allocator for Tier 3 parameter-buffer manager slots.
#[derive(Clone, Debug)]
pub(crate) struct PbSlotAllocator {
    slots: [SlotEntry; NUM_PB_SLOTS],
    clock: u64,
    next_epoch: u64,
}

impl Default for PbSlotAllocator {
    fn default() -> Self {
        Self::new()
    }
}

impl PbSlotAllocator {
    pub(crate) const fn new() -> Self {
        Self {
            slots: [SlotEntry {
                in_use: false,
                epoch: 0,
                last_used: 0,
            }; NUM_PB_SLOTS],
            clock: 0,
            next_epoch: 1,
        }
    }

    /// Acquires a parameter-buffer slot, preferring to reclaim `prev` without rebinding if
    /// its epoch has not been evicted. Returns `(token, rebind)` or `None` if all 127 slots
    /// are currently active.
    pub(crate) fn acquire(&mut self, prev: Option<SlotToken>) -> Option<(SlotToken, bool)> {
        self.clock = self.clock.wrapping_add(1);
        if let Some(tok) = prev {
            let idx = tok.slot as usize;
            if idx < NUM_PB_SLOTS {
                let e = &mut self.slots[idx];
                if !e.in_use && e.epoch == tok.epoch {
                    e.in_use = true;
                    e.last_used = self.clock;
                    return Some((tok, false));
                }
            }
        }
        // Pick an unused slot: never-used (epoch == 0) first, else least-recently-used.
        let mut best: Option<usize> = None;
        for (i, e) in self.slots.iter().enumerate() {
            if e.in_use {
                continue;
            }
            best = match best {
                None => Some(i),
                Some(cur) => {
                    let c = &self.slots[cur];
                    let better = (e.epoch == 0 && c.epoch != 0)
                        || ((e.epoch == 0) == (c.epoch == 0) && e.last_used < c.last_used);
                    if better { Some(i) } else { Some(cur) }
                }
            };
        }
        let idx = best?;
        let epoch = self.next_epoch;
        self.next_epoch = self.next_epoch.wrapping_add(1).max(1);
        self.slots[idx] = SlotEntry {
            in_use: true,
            epoch,
            last_used: self.clock,
        };
        Some((
            SlotToken {
                slot: idx as u32,
                epoch,
            },
            true,
        ))
    }

    /// Releases an active slot back to the idle LRU pool (preserving its epoch so the same
    /// buffer can reclaim it without rebinding unless evicted).
    pub(crate) fn release(&mut self, tok: SlotToken) {
        let idx = tok.slot as usize;
        if idx < NUM_PB_SLOTS && self.slots[idx].in_use && self.slots[idx].epoch == tok.epoch {
            self.slots[idx].in_use = false;
        }
    }

    pub(crate) fn active_count(&self) -> usize {
        self.slots.iter().filter(|e| e.in_use).count()
    }
}

/// Optional multi-cluster scratch configuration parameters.
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub(crate) struct ClusteringConfig {
    pub(crate) max_splits: usize,
    pub(crate) meta1_blocksize: usize,
    pub(crate) meta2_size: usize,
    pub(crate) meta3_size: usize,
    pub(crate) meta4_size: usize,
}

/// Byte sizes and internal offsets of one render scene's GPU scratch buffers.
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub(crate) struct SceneScratchLayout {
    pub(crate) user_buffer_bytes: usize,
    pub(crate) tvb_heapmeta_bytes: usize,
    pub(crate) tvb_tilemap_bytes: usize,
    pub(crate) tpc_bytes: usize,
    pub(crate) preempt_total_bytes: usize,
    pub(crate) preempt2_off: usize,
    pub(crate) preempt3_off: usize,
    pub(crate) cluster_tilemaps_bytes: usize,
    pub(crate) cluster_meta_bytes: usize,
    pub(crate) meta1_off: usize,
    pub(crate) meta2_off: usize,
    pub(crate) meta3_off: usize,
    pub(crate) meta4_off: usize,
}

impl SceneScratchLayout {
    /// Computes the exact GPU scratch buffer sizes and sub-buffer offsets for a render scene.
    pub(crate) fn compute(
        tiling: &TilingLayout,
        num_clusters: usize,
        preempt_sizes: [usize; 3],
        clustering: Option<&ClusteringConfig>,
    ) -> Result<Self, EncodeError> {
        if num_clusters == 0 {
            return Err(EncodeError::InvalidInput);
        }
        let mult = if num_clusters > 1 {
            num_clusters + 1
        } else {
            1
        };
        let p1 = mult * preempt_sizes[0];
        let p2 = mult * preempt_sizes[1];
        let p3 = mult * preempt_sizes[2];

        let user_buffer_bytes = if num_clusters > 1 { 0x10080 } else { 0x80 };
        let tvb_heapmeta_bytes = 0x200 + tiling.layermeta_size;
        let tvb_tilemap_bytes = tiling.tilemap_size;
        let tpc_bytes = align_up(tiling.tile.tpc_size, UAT_PAGE_SIZE);

        let (cluster_tilemaps_bytes, cluster_meta_bytes, meta1_off, meta2_off, meta3_off, meta4_off) =
            if num_clusters > 1 {
                let cfg = clustering.ok_or(EncodeError::InvalidInput)?;
                let clmeta = tiling.layermeta_size * cfg.max_splits;
                let m1 = align_up(tiling.tile.meta1_blocks as usize * cfg.meta1_blocksize, 0x80);
                let m2 = align_up(cfg.meta2_size, 0x80);
                let m3 = align_up(cfg.meta3_size, 0x80);
                let m4 = cfg.meta4_size;
                (
                    cfg.max_splits * tvb_tilemap_bytes,
                    clmeta + m1 + m2 + m3 + m4,
                    clmeta,
                    clmeta + m1,
                    clmeta + m1 + m2,
                    clmeta + m1 + m2 + m3,
                )
            } else {
                (0, 0, 0, 0, 0, 0)
            };

        Ok(Self {
            user_buffer_bytes,
            tvb_heapmeta_bytes,
            tvb_tilemap_bytes,
            tpc_bytes,
            preempt_total_bytes: p1 + p2 + p3,
            preempt2_off: p1,
            preempt3_off: p1 + p2,
            cluster_tilemaps_bytes,
            cluster_meta_bytes,
            meta1_off,
            meta2_off,
            meta3_off,
            meta4_off,
        })
    }

    /// Populates a [`SceneRefs`] directly consumable by `v27_2_render::encode_vertex` and
    /// `encode_fragment` from the allocated GPU VAs.
    #[allow(clippy::too_many_arguments)]
    pub(crate) const fn build_scene_refs(
        &self,
        slot: u32,
        user_buffer_va: u64,
        statistics_va: u64,
        kernel_buffer_va: u64,
        tvb_tilemap_va: u64,
        tpc_va: u64,
        tvb_heapmeta_va: u64,
        preempt_base_va: u64,
        cluster_tilemaps_va: u64,
        cluster_meta_va: u64,
    ) -> SceneRefs {
        let layermeta = if self.tvb_heapmeta_bytes > 0x200 {
            tvb_heapmeta_va + 0x200
        } else {
            0
        };
        let (cl_lm, m1, m2, m3, m4) = if cluster_meta_va != 0 {
            (
                cluster_meta_va,
                cluster_meta_va + self.meta1_off as u64,
                cluster_meta_va + self.meta2_off as u64,
                cluster_meta_va + self.meta3_off as u64,
                cluster_meta_va + self.meta4_off as u64,
            )
        } else {
            (0, 0, 0, 0, 0)
        };
        SceneRefs {
            slot,
            user_buffer: user_buffer_va,
            statistics: statistics_va,
            kernel_buffer: kernel_buffer_va,
            tvb_tilemap: tvb_tilemap_va,
            cluster_tilemaps: cluster_tilemaps_va,
            tpc: tpc_va,
            tvb_heapmeta: tvb_heapmeta_va,
            tvb_layermeta: layermeta,
            cluster_layermeta: cl_lm,
            preempt_buf1: preempt_base_va,
            preempt_buf2: preempt_base_va + self.preempt2_off as u64,
            preempt_buf3: preempt_base_va + self.preempt3_off as u64,
            meta1: m1,
            meta2: m2,
            meta3: m3,
            meta4: m4,
        }
    }

    /// Validates that fixed backing scratch capacities cover all derived scene regions.
    pub(crate) const fn check_scratch_bounds(
        &self,
        user_buffer_cap: usize,
        heapmeta_cap: usize,
        preempt_cap: usize,
        tpc_cap: usize,
        tilemap_cap: usize,
    ) -> Result<(), EncodeError> {
        if self.user_buffer_bytes > user_buffer_cap
            || self.tvb_heapmeta_bytes > heapmeta_cap
            || self.preempt_total_bytes > preempt_cap
            || self.tpc_bytes > tpc_cap
            || self.tvb_tilemap_bytes > tilemap_cap
        {
            return Err(EncodeError::BufferTooSmall);
        }
        Ok(())
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use super::super::v27_2_render::GpuFamily;
    use super::super::v27_2_tiling::{compute_tiling_params, TilingInput};

    fn get32(b: &[u8], at: usize) -> u32 {
        u32::from_le_bytes(b[at..at + 4].try_into().unwrap())
    }

    #[test]
    fn slot_allocator_reclaims_uncontested_slot_and_evicts_lru() {
        let mut alloc = PbSlotAllocator::new();
        let (t0, rebind0) = alloc.acquire(None).unwrap();
        assert!(rebind0);
        assert_eq!(t0.slot, 0);
        alloc.release(t0);
        assert_eq!(alloc.active_count(), 0);

        // Re-acquiring with the same token skips rebind.
        let (t0_again, rebind_again) = alloc.acquire(Some(t0)).unwrap();
        assert!(!rebind_again);
        assert_eq!(t0_again, t0);
        alloc.release(t0_again);

        // Allocate all 127 slots -> evicts slot 0 when full.
        let mut active = [SlotToken { slot: 0, epoch: 0 }; NUM_PB_SLOTS];
        for entry in active.iter_mut() {
            let (tok, rebind) = alloc.acquire(None).unwrap();
            assert!(rebind);
            *entry = tok;
        }
        assert_eq!(alloc.active_count(), NUM_PB_SLOTS);
        assert_eq!(alloc.acquire(None), None);

        // Release slot 0's new owner -> old token t0 must now rebind!
        let old_slot0 = active.iter().find(|t| t.slot == 0).copied().unwrap();
        assert_ne!(old_slot0.epoch, t0.epoch);
        alloc.release(old_slot0);
        let (rebound, rebind) = alloc.acquire(Some(t0)).unwrap();
        assert!(rebind);
        assert_eq!(rebound.slot, 0);
        assert_ne!(rebound.epoch, t0.epoch);
    }

    #[test]
    fn block_descriptor_control_stats_and_buffer_op_planning() {
        let mut blist = [0u8; 32];
        assert_eq!(
            encode_block_descriptor(&mut blist, 0, 0x1000_4000),
            Err(EncodeError::InvalidInput) // not 32 KiB aligned
        );
        encode_block_descriptor(&mut blist, 0, 0x1000_8000).unwrap();
        encode_block_descriptor(&mut blist, 1, 0x1002_8000).unwrap();
        assert_eq!(get32(&blist, 0), (0x1000_8000u64 >> 15) as u32);
        assert_eq!(get32(&blist, 4), 0);
        assert_eq!(get32(&blist, 8), (0x1002_8000u64 >> 15) as u32);

        let mut ctl = [0u8; PB_BLOCK_CTL_BYTES];
        encode_block_control(&mut ctl, 12).unwrap();
        assert_eq!(get32(&ctl, PB_BLOCK_CTL_TOTAL_OFF), 12);
        assert_eq!(get32(&ctl, PB_BLOCK_CTL_WPTR_OFF), 12);

        let mut stats = [0xaa; PB_STATS_BYTES];
        init_pb_stats(&mut stats).unwrap();
        assert_eq!(get32(&stats, PB_STATS_MAX_PAGES_OFF), 0);
        assert_eq!(get32(&stats, PB_STATS_RESET_OFF), 1);

        // 10 pages -> need ceil(20/4)=5 blocks, want ceil(30/4)=8 blocks.
        assert_eq!(stats_target_blocks(10, 4, PB_MAX_BLOCKS_NOMEMLESS), Some(8));
        assert_eq!(stats_target_blocks(10, 5, PB_MAX_BLOCKS_NOMEMLESS), None);

        assert_eq!(plan_buffer_op(false, 0, 8), Some(BufferOp::Rebuild));
        assert_eq!(plan_buffer_op(true, 8, 12), Some(BufferOp::Grow));
        assert_eq!(plan_buffer_op(true, 12, 12), None);
    }

    #[test]
    fn scene_scratch_layout_single_and_multi_cluster() {
        let inp = TilingInput {
            flags: 0,
            width: 640,
            height: 480,
            layers: 1,
            utile_width: 32,
            utile_height: 32,
            ppp_ctrl: 0,
            vertex_helper_cfg: 0,
        };
        let tiling = compute_tiling_params(&inp, 1, GpuFamily::G14).unwrap();
        let sc = SceneScratchLayout::compute(&tiling, 1, [0x1000, 0x2000, 0x3000], None).unwrap();
        assert_eq!(sc.user_buffer_bytes, 0x80);
        assert_eq!(sc.tvb_heapmeta_bytes, 0x200);
        assert_eq!(sc.tpc_bytes, 0x4000); // rounded up to 16 KiB UAT page
        assert_eq!(sc.preempt_total_bytes, 0x6000);
        assert_eq!(sc.preempt2_off, 0x1000);
        assert_eq!(sc.preempt3_off, 0x3000);

        let refs = sc.build_scene_refs(3, 0x100, 0x200, 0x300, 0x400, 0x500, 0x600, 0x10000, 0, 0);
        assert_eq!(refs.tvb_layermeta, 0);
        assert_eq!(refs.preempt_buf1, 0x10000);
        assert_eq!(refs.preempt_buf2, 0x11000);
        assert_eq!(refs.preempt_buf3, 0x13000);

        // Multi-cluster with layers > 1.
        let mut inp2 = inp;
        inp2.layers = 2;
        let tiling2 = compute_tiling_params(&inp2, 2, GpuFamily::G14X).unwrap();
        let cl_cfg = ClusteringConfig {
            max_splits: 2,
            meta1_blocksize: 0x44,
            meta2_size: 0x100,
            meta3_size: 0x200,
            meta4_size: 0x80,
        };
        let sc2 = SceneScratchLayout::compute(&tiling2, 2, [0x1000, 0x2000, 0x3000], Some(&cl_cfg))
            .unwrap();
        assert_eq!(sc2.user_buffer_bytes, 0x10080);
        assert_eq!(sc2.tvb_heapmeta_bytes, 0x300);
        assert_eq!(sc2.preempt_total_bytes, 3 * 0x6000); // num_clusters + 1 = 3
        let refs2 = sc2.build_scene_refs(
            5, 0x100, 0x200, 0x300, 0x400, 0x500, 0x600, 0x10000, 0x20000, 0x30000,
        );
        assert_eq!(refs2.tvb_layermeta, 0x800);
        assert_eq!(refs2.cluster_layermeta, 0x30000);
        assert_eq!(refs2.meta1, 0x30000 + 0x200);
    }

    #[test]
    fn multicluster_g13x_g14x_and_scratch_bounds_checks() {
        let cl_cfg = ClusteringConfig {
            max_splits: 2,
            meta1_blocksize: 0x44,
            meta2_size: 0x100,
            meta3_size: 0x200,
            meta4_size: 0x80,
        };
        let inp = TilingInput {
            flags: 0,
            width: 3840,
            height: 2160,
            layers: 4,
            utile_width: 32,
            utile_height: 32,
            ppp_ctrl: 0,
            vertex_helper_cfg: 0,
        };
        // T6000 (2 clusters, G13X) and T6021 (4 clusters, G14X, preempt3 = 0x40).
        let t_g13x = compute_tiling_params(&inp, 2, GpuFamily::G13).unwrap();
        let sc_g13x = SceneScratchLayout::compute(&t_g13x, 2, [0x540, 0x280, 0x20], Some(&cl_cfg))
            .unwrap();
        assert_eq!(sc_g13x.user_buffer_bytes, 0x10080);
        assert_eq!(sc_g13x.preempt_total_bytes, 3 * (0x540 + 0x280 + 0x20));
        assert_eq!(sc_g13x.meta1_off % 0x80, 0);
        assert_eq!(sc_g13x.meta2_off % 0x80, 0);
        assert_eq!(sc_g13x.meta3_off % 0x80, 0);
        assert_eq!(sc_g13x.meta4_off % 0x80, 0);
        assert!(sc_g13x.cluster_meta_bytes >= sc_g13x.meta4_off + cl_cfg.meta4_size);

        let t_g14x4 = compute_tiling_params(&inp, 4, GpuFamily::G14X).unwrap();
        let sc_g14x4 =
            SceneScratchLayout::compute(&t_g14x4, 4, [0x540, 0x280, 0x40], Some(&cl_cfg)).unwrap();
        assert_eq!(sc_g14x4.preempt_total_bytes, 5 * (0x540 + 0x280 + 0x40));
        assert_eq!(sc_g14x4.preempt3_off, 5 * (0x540 + 0x280));

        // Single-cluster Tier3RenderState fixed scratch capacities (0x4000, 0x3c000, 0x1c0000, 0x100000, 0x400000).
        let t_g14 = compute_tiling_params(&inp, 1, GpuFamily::G14).unwrap();
        let sc_g14 = SceneScratchLayout::compute(&t_g14, 1, [0x540, 0x280, 0x20], None).unwrap();
        assert!(sc_g14
            .check_scratch_bounds(0x4000, 0x3c000, 0x1c_0000, 0x10_0000, 0x40_0000)
            .is_ok());
        // Tight tilemap capacity fails bounds check instead of overrunning FwPool.
        assert_eq!(
            sc_g14.check_scratch_bounds(0x4000, 0x3c000, 0x1c_0000, 0x10_0000, 0x100),
            Err(EncodeError::BufferTooSmall)
        );
    }
}
