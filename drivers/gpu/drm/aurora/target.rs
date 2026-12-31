// SPDX-License-Identifier: GPL-2.0-only

//! SKSM (G17P and M5) render targets: the bytes one render's target needs (tile map, target
//! record, TPC and, on M5, the tiler's partial-render tile maps), where a render graph's TPC
//! object places the tiler's slices, and the larger records and TPC objects a graph grows to
//! when a render needs more than its default objects hold.
//!
//! The formulas are stock drm/asahi's: `g17/buffer/target.rs` `Layout::new` and, on M5,
//! `g17/fw/m5/target.rs` `TargetSlices::new` with the 64 segments `m5_render_submission.rs`
//! `m5_slices` gives it. Growth follows stock `Target::ensure_capacity`: grow-only, each object
//! on its own, the replaced object kept until the renders that use it have finished.

use kernel::alloc::kvec::PushError;
use kernel::prelude::*;
use kernel::sync::Arc;
use kernel::uapi;

use crate::chip::PAGE_SIZE;
use crate::driver::AuroraDrmDevice;
use crate::fw::Firmware;
use crate::gem;
use crate::queue::{sksm_render_compact_slice, sksm_render_slots, SKSM_RENDER_COMPACT_BASE};
use crate::shim::PinnedPages;
use crate::vm::Vm;

/// Target record stride of a render graph's default records object, one record per render slot
/// (`64 KiB`, holding single-sample passes up to 4K 32x32 and 1080p 16x16 MSAA without growth;
/// larger passes grow on demand via [`SksmTargets`]).
pub(crate) const DEFAULT_RECORD_STRIDE: u64 = 0x1_0000;
/// The TA mesh rendering buffer's unit: its chunks are 64 KiB aligned, and its register counts
/// them (stock `MESH_STORAGE_CHUNK`, g17/buffer/compact.rs:28-30).
pub(crate) const MESH_STORAGE_CHUNK: u64 = 0x1_0000;
/// Chunks of the buffer a render graph maps for its task-stage renders: stock's
/// `m5_mesh_storage_chunks` default (asahi_core.rs:152-155), 32 MiB.
pub(crate) const MESH_STORAGE_CHUNKS: u64 = 0x200;
/// TPC bytes a render graph's default TPC object holds (`512 KiB`, >= stock `TPC_MIN` `192 KiB`,
/// holding 2560x1600/2976x1872 and 4K 32x32 passes without growth; larger passes grow on demand
/// via [`SksmTargets`]).
const DEFAULT_TPC_BYTES: u64 = 0x8_0000;
/// Partial-render segments the M5 tiler can split a pass into, each with its own tile map
/// (`gtp[1]`) and layer metadata (`gtp[2]`): stock `m5_slices` passes 64.
pub(crate) const M5_SEGMENTS: u64 = 64;
/// The M5 slices after the segment tile maps, as offsets from where those end: segment layer
/// metadata (`gtp[2]`), cluster state (`gtp[4]`), cluster scratch (`gtp[5]`), parameter-buffer
/// groups (`gtp[6]`) and tiler trailer (`gtp[7]`). The default TPC object has always placed them
/// so; stock sizes them `0x100 * 64`, `groups * 0x300 + 0x680`, `groups * 0x5c0`,
/// `8 * 64 * (pb groups)` and `0x80`, which these slots hold for every cluster count.
const M5_TAIL_SLICES: [(usize, u64); 5] =
    [(2, 0), (4, 0x4000), (5, 0x8000), (6, 0xc000), (7, 0x1_0000)];
/// Bytes of the M5 slices after the segment tile maps.
const M5_TAIL_BYTES: u64 = 0x4_0000;
/// T6041 26B123: where the clustering metadata (`gtp[4..8]`) starts in the tail, and the bytes
/// from there to the tail's end, one render's zeroed copy of it (`SksmTargets::render_meta`).
const META_TAIL_OFF: u64 = M5_TAIL_SLICES[1].1;
pub(crate) const META_SLOT_BYTES: u64 = M5_TAIL_BYTES - META_TAIL_OFF;
const _: () = {
    assert!(M5_TAIL_SLICES[1].0 == 4);
    assert!(META_SLOT_BYTES % PAGE_SIZE as u64 == 0);
};

/// Active `(offset, len)` sub-ranges inside one `META_SLOT_BYTES` per-render clustering metadata
/// copy (`gtp[4..8]`) that the TA tiler reads and writes:
/// - `gtp[4]` (`0x0000`, `0x1c948`): cluster state, `groups * 0x300 + 0x680`
/// - `gtp[5]` (`0x4000`, `0x1c888`): cluster scratch, `max(groups * 0x5c0, 0x2800 / 0xa00)`
/// - `gtp[6]` (`0x8000`, `0x16c41`/`0x1ca40`): PB groups,
///   `max((pb_pages.div_ceil(0x1800) + 1) * 8 * 64, 0x1c00)` (128-byte aligned)
/// - `gtp[7]` (`0xc000`, `0x1c920`): tiler trailer, `0x4000` for >2 clusters (`0x80` otherwise)
///
/// Sizing takes the max of stock `TargetSlices` and multi-cluster `ClassicClusterLayout` floors so
/// 4-cluster T6041 TA hardware never sees stale state across renders while skipping the unused
/// inter-slice gaps and the 176 KiB trailing padding past `gtp[7] + 0x4000`. The backing object is
/// zero-initialized at allocation (`__GFP_ZERO`), and each range is bounded by its slice capacity.
pub(crate) const fn meta_clear_ranges(num_clusters: u32, max_pb_pages: u64) -> [(usize, usize); 4] {
    const OFF4: usize = (M5_TAIL_SLICES[1].1 - META_TAIL_OFF) as usize;
    const OFF5: usize = (M5_TAIL_SLICES[2].1 - META_TAIL_OFF) as usize;
    const OFF6: usize = (M5_TAIL_SLICES[3].1 - META_TAIL_OFF) as usize;
    const OFF7: usize = (M5_TAIL_SLICES[4].1 - META_TAIL_OFF) as usize;
    const CAP4: u64 = (OFF5 - OFF4) as u64;
    const CAP5: u64 = (OFF6 - OFF5) as u64;
    const CAP6: u64 = (OFF7 - OFF6) as u64;
    const CAP7: u64 = META_SLOT_BYTES - (OFF7 as u64);
    const GTP5_MIN_2C: u64 = 0xa00;
    const GTP5_MIN_4C: u64 = 0x2800;
    const GTP6_MIN: u64 = 0x1c00;
    const GTP7_MIN_2C: u64 = 0x80;
    const GTP7_MIN_4C: u64 = 0x4000;
    const _: () = {
        assert!(M5_TAIL_SLICES[1].0 == 4);
        assert!(M5_TAIL_SLICES[2].0 == 5);
        assert!(M5_TAIL_SLICES[3].0 == 6);
        assert!(M5_TAIL_SLICES[4].0 == 7);
        assert!(GTP5_MIN_4C <= CAP5);
        assert!(GTP6_MIN <= CAP6);
        assert!(GTP7_MIN_4C <= CAP7);
    };

    let groups = if num_clusters == 0 { 1u64 } else { num_clusters as u64 };
    let len4_raw = align_up(sat_add(sat_mul(groups, 0x300), 0x680), 64);
    let len4 = if len4_raw > CAP4 { CAP4 } else { len4_raw } as usize;
    let gtp5_stock = sat_mul(groups, 0x5c0);
    let gtp5_floor = if groups > 2 { GTP5_MIN_4C } else { GTP5_MIN_2C };
    let len5_raw = align_up(if gtp5_stock > gtp5_floor { gtp5_stock } else { gtp5_floor }, 64);
    let len5 = if len5_raw > CAP5 { CAP5 } else { len5_raw } as usize;
    let pages = if max_pb_pages == 0 { 1u64 } else { max_pb_pages };
    let pb_groups = sat_add(pages.div_ceil(0x1800), 1);
    let gtp6_stock = sat_mul(pb_groups, 8 * M5_SEGMENTS);
    let len6_raw = align_up(if gtp6_stock > GTP6_MIN { gtp6_stock } else { GTP6_MIN }, 128);
    let len6 = if len6_raw > CAP6 { CAP6 } else { len6_raw } as usize;
    let len7 = (if groups > 2 { GTP7_MIN_4C } else { GTP7_MIN_2C }) as usize;
    [(OFF4, len4), (OFF5, len5), (OFF6, len6), (OFF7, len7)]
}

/// Grown records and TPC objects take GPU VA directly above the render graphs' compact slices
/// (`SksmRenderLayout`, which end here), in the part of the compact window userspace leaves the
/// kernel: on M5 from their client VM's own window (`Vm::alloc_window_va`), as stock maps a render
/// pair's objects in its client's compact window only (g17/buffer/compact.rs, target.rs
/// `Object::new`); on G17P from one device-wide arena, since they are aliased in the firmware's
/// lower table too. The TA and register lists carry 32-bit offsets from `0x10_0000_0000` there.
pub(crate) const fn target_arena_start(is_m5: bool, g17p_compact: bool) -> u64 {
    SKSM_RENDER_COMPACT_BASE + 32 * sksm_render_compact_slice(is_m5, g17p_compact)
}

/// End of the grown-target arena: on M5 HAL300 the end of the 4 GiB compact window (Mesa hands
/// the kernel `[0x10_0000_0000, 0x18_0000_0000)`, `agx_m5_va.h`); on G17P HAL200 (both 26.6.2
/// and 27.2 common26) the end of the range Mesa keeps out of its compact alias heap for the
/// kernel (`AGX_G17P_VDM_ALIAS_RESERVED_END`, `agx_va_runtime_hole.h`).
pub(crate) const fn target_arena_end(is_m5: bool, g17p_compact: bool) -> u64 {
    if is_m5 && !g17p_compact {
        0x11_0000_0000
    } else {
        0x10_8000_0000
    }
}

/// G17P: the largest target record and TPC stock accepts (`hw/t8140.rs` `TARGET_RECORD_MAX`
/// and `TPC_MAX`). Stock bounds an M5 pair by its compact window alone.
const G17P_RECORD_MAX: u64 = 0x80_0000;
const G17P_TPC_MAX: u64 = 0x200_0000;

#[inline]
const fn sat_add(a: u64, b: u64) -> u64 {
    a.saturating_add(b)
}

#[inline]
const fn sat_mul(a: u64, b: u64) -> u64 {
    a.saturating_mul(b)
}

/// `v` rounded up to the power of two `align`, `u64::MAX` when that overflows.
#[inline]
pub(crate) const fn align_up(v: u64, align: u64) -> u64 {
    match v.checked_add(align - 1) {
        Some(x) => x & !(align - 1),
        None => u64::MAX,
    }
}

/// What one render's target needs. Arithmetic saturates at `u64::MAX`, which no object holds,
/// so a target too large to describe is refused like one too large to back.
#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(crate) struct SksmTargetLayout {
    /// Tile-map bytes, at the start of the target record.
    pub(crate) tilemap: u64,
    /// Offset of the layer metadata in the target record.
    pub(crate) layer_off: u64,
    /// Offset of the heap metadata in the target record.
    pub(crate) heap_off: u64,
    /// Target record bytes: tile map, layer and heap metadata.
    pub(crate) record: u64,
    /// TPC bytes (the TA's TPC size).
    pub(crate) tpc: u64,
    /// M5: tile-map bytes of each partial-render segment (`gtp[1]`), zero when the pass tiles
    /// with one cluster group and the TA names no slices.
    pub(crate) segment: u64,
}

impl SksmTargetLayout {
    /// The layout of `pkt`'s target on a GPU with `clusters` clusters. The tile is 32x32 pixels;
    /// a utile is 16 or 32 pixels on a side, as the encoder programs it.
    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn new(pkt: &uapi::drm_aurora_pkt_render, clusters: u32) -> Self {
        Self::new_for(pkt, clusters, true)
    }

    /// Like `new`, ignoring `DRM_AURORA_RENDER_FEW_PRIMITIVES` when `allow_few_primitives` is
    /// false (T6040 `V25G83`).
    pub(crate) fn new_for(
        pkt: &uapi::drm_aurora_pkt_render,
        clusters: u32,
        allow_few_primitives: bool,
    ) -> Self {
        let w = u64::from(pkt.width_px.max(1));
        let h = u64::from(pkt.height_px.max(1));
        let uw: u64 = if pkt.utile_width_px == 16 { 16 } else { 32 };
        let uh: u64 = if pkt.utile_height_px == 16 { 16 } else { 32 };
        let utiles = (32 / uw) * (32 / uh);
        let layers = u64::from(pkt.layers.max(1));
        let clusters = u64::from(clusters.max(1));
        /* Below the multiplications by layers and clusters nothing can overflow: macro tiles
         * are at most 2^50 for a 2^32-pixel side. */
        let mt_x = align_up(w.div_ceil(32).div_ceil(4), 4);
        let mt_y = align_up(h.div_ceil(32).div_ceil(4), 4);
        let macro_tiles = mt_x * mt_y;
        let tilemap = sat_mul(align_up(5 * macro_tiles * utiles, 4) * 16, layers);
        let tpc = sat_mul(sat_mul(8 * 16 * macro_tiles * utiles, layers), clusters);
        let layer_off = align_up(tilemap, 0x1000);
        let heap_off = sat_add(layer_off, if layers > 1 { 0x100 } else { 0 });
        let record = sat_add(heap_off, 0x200);
        let few_flag = uapi::drm_aurora_render_flags_DRM_AURORA_RENDER_FEW_PRIMITIVES;
        let few = allow_few_primitives && pkt.render_flags & few_flag != 0;
        let groups = if few { 1 } else { clusters };
        Self {
            tilemap,
            layer_off,
            heap_off,
            record,
            tpc,
            segment: if groups >= 2 { tilemap } else { 0 },
        }
    }

    /// Record stride that holds this target: its record, page aligned (stock `record_stride`).
    #[inline]
    pub(crate) fn record_stride(&self) -> u64 {
        align_up(self.record, PAGE_SIZE as u64)
    }

    /// Clear only this render's record, even if a larger stride was retained.
    #[inline]
    pub(crate) fn clear_range(
        &self,
        is_m5: bool,
        slot: usize,
        stride: usize,
        bytes: usize,
    ) -> Option<core::ops::Range<usize>> {
        let span = if is_m5 {
            self.record_stride()
        } else {
            align_up(self.record, 64)
        };
        let start = slot.checked_mul(stride)?;
        let end = start.checked_add(span as usize)?;
        (span <= stride as u64 && end <= bytes).then_some(start..end)
    }
}

/// A TPC object holds the TPC and, on M5 and T6040, the tiler's slices after it, placed by the
/// capacity of the TPC and of each segment's tile map.
#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(crate) struct TpcGeometry {
    /// TPC bytes the object holds.
    pub(crate) tpc: u64,
    /// Tile-map bytes per GTP segment on M5 and T6040, zero on G17P.
    pub(crate) segment: u64,
}

impl TpcGeometry {
    /// The geometry of a render graph's default TPC object.
    pub(crate) const fn default_for(is_m5: bool) -> Self {
        Self {
            tpc: DEFAULT_TPC_BYTES,
            segment: if is_m5 { DEFAULT_RECORD_STRIDE } else { 0 },
        }
    }

    /// Bytes of a TPC object of this geometry, page aligned.
    pub(crate) const fn bytes(&self, is_m5: bool) -> u64 {
        if !is_m5 {
            return align_up(self.tpc, PAGE_SIZE as u64);
        }
        let slices = sat_add(
            sat_add(self.tpc, sat_mul(M5_SEGMENTS, self.segment)),
            M5_TAIL_BYTES,
        );
        align_up(slices, PAGE_SIZE as u64)
    }

    /// GPU VAs of the tiler's slices (`gtp[0..8]`) of an object at `base`; zero for the slices
    /// G17P and M5 do not have.
    pub(crate) fn gtp_va(&self, base: u64, is_m5: bool) -> [u64; 8] {
        let mut gtp = [0u64; 8];
        gtp[0] = base;
        if is_m5 {
            gtp[1] = base + self.tpc;
            let tail = gtp[1] + M5_SEGMENTS * self.segment;
            for (i, off) in M5_TAIL_SLICES {
                gtp[i] = tail + off;
            }
        }
        gtp
    }

    /// As `gtp_va`, with the clustering metadata (`gtp[4..8]`) at `meta`, one render's own copy
    /// of the tail from `gtp[4]` on, instead of in the shared object, when `meta` is given. The
    /// slices keep their offsets from `gtp[4]`, and `meta` is page aligned, so every slice keeps
    /// its alignment.
    pub(crate) fn gtp_va_with_meta(&self, base: u64, is_m5: bool, meta: Option<u64>) -> [u64; 8] {
        let mut gtp = self.gtp_va(base, is_m5);
        if let (true, Some(meta)) = (is_m5, meta) {
            for (i, off) in M5_TAIL_SLICES {
                if i >= 4 {
                    gtp[i] = meta + (off - META_TAIL_OFF);
                }
            }
        }
        gtp
    }

    /// Whether an object of this geometry holds `layout`'s TPC and segment tile maps.
    pub(crate) fn holds(&self, layout: &SksmTargetLayout, is_m5: bool) -> bool {
        layout.tpc <= self.tpc && (!is_m5 || layout.segment <= self.segment)
    }

    /// Whether `self` strictly grows `current` without shrinking any active dimension.
    /// Checking both `tpc` and `segment` when `has_gtp` is set keeps `self.geometry`
    /// component-wise monotonic even if a caller ever passes a non-dominating plan.
    pub(crate) const fn strictly_covers(&self, current: &Self, has_gtp: bool) -> bool {
        if has_gtp {
            self.tpc >= current.tpc
                && self.segment >= current.segment
                && (self.tpc > current.tpc || self.segment > current.segment)
        } else {
            self.tpc > current.tpc
        }
    }
}

/// M5 compute graphs' default pools, in the canonical range every M5 VM keeps from user binds
/// (`vm.rs`), directly above the compute and render control rings: one slot of
/// `M5_DEFAULT_POOL_SLOT` bytes per compute QID (`qid & 31`) from here (32 * 256 MiB = 8 GiB,
/// `[0x82_0000_0000, 0x84_0000_0000)`). A slot holds stock's eight blocks and the directory over
/// the board's inventory on every board: 40 MiB on the M5 Pro, 80 MiB on the M5 Max and about
/// 160 MiB on the M5 Ultra (16 MiB blocks, a 32 MiB directory).
pub(crate) const M5_DEFAULT_POOLS: u64 = 0x82_0000_0000;
pub(crate) const M5_DEFAULT_POOL_SLOT: u64 = 0x1000_0000;
/// Start of the unified M5/M6 dynamic SKSM pool arena: directly above the default compute pool
/// slots to the canonical reservation's end (`[0x84_0000_0000, 0x90_0000_0000)`, 48 GiB). Render
/// pools allocate bottom-up and grown compute pools allocate top-down so both engines share all
/// 48 GiB dynamically without mixed-size fragmentation.
pub(crate) const M5_POOL_ARENA_START: u64 = M5_DEFAULT_POOLS + 32 * M5_DEFAULT_POOL_SLOT;
pub(crate) const M5_POOL_ARENA: core::ops::Range<u64> =
    M5_POOL_ARENA_START..crate::vm::M5_CANONICAL_RESV_END;
const _: () = {
    assert!(M5_DEFAULT_POOLS == 0x82_0000_0000);
    assert!(M5_POOL_ARENA_START == 0x84_0000_0000);
    assert!(M5_POOL_ARENA.end - M5_POOL_ARENA.start == 48u64 << 30);
};

/// G17P: the window the compute and render pools grown for ray queries share
/// (`SksmComputeGraph::grow_g17p_pool`, `SksmRenderGraph::ensure_g17p_render_pool`), as stock
/// places every compute and render pool in one lower window (`Allocator::lower_pool`, the A18
/// Pro's `WIDE_LOWER`, hw/t8140.rs:204-211): all of Mesa's kernel hole `[0x70_0000_0000,
/// 0x71_0000_0000)` (`vm.rs`) that the graphs' fixed slots leave, its two gaps: between the compute
/// graphs' 32 slots `[0x70_0400_0000, 0x70_4400_0000)` and the render graphs'
/// `[0x70_6000_0000, 0x70_e000_0000)`, and after the latter.
pub(crate) const G17P_POOL_WINDOW: [core::ops::Range<u64>; 2] = [
    0x70_4400_0000..0x70_6000_0000,
    0x70_e000_0000..0x71_0000_0000,
];
/// The largest pool the window can ever place: its larger gap. A pool beyond it is refused
/// (E2BIG) when it is asked for, never waited for.
pub(crate) const G17P_POOL_MAX_BYTES: u64 = 0x2000_0000;
const _: () = {
    assert!(G17P_POOL_WINDOW[0].end - G17P_POOL_WINDOW[0].start <= G17P_POOL_MAX_BYTES);
    assert!(G17P_POOL_WINDOW[1].end - G17P_POOL_WINDOW[1].start == G17P_POOL_MAX_BYTES);
};

/// G17P with more than two clusters (T6041): a render graph keeps only its control block (kick
/// rings and descriptors, under 2 MiB) in its slot of `[0x70_6000_0000, 0x70_6400_0000)`, and
/// every render pool is grown (`PbLayout::wide_render_pool`), so the rest of the render graphs'
/// range joins the second pool window. Stock places the four-cluster pools in one 3.19 GiB lower
/// window (`WIDE_LOWER`, hw/t8140.rs:315); this pair holds about as many.
pub(crate) const G17P_WIDE_RENDER_CTRL_BASE: u64 = 0x70_6000_0000;
pub(crate) const G17P_WIDE_RENDER_CTRL_STRIDE: u64 = 0x20_0000;
pub(crate) const G17P_WIDE_POOL_WINDOW: [core::ops::Range<u64>; 2] = [
    G17P_POOL_WINDOW[0].start..G17P_POOL_WINDOW[0].end,
    G17P_WIDE_RENDER_CTRL_BASE + 32 * G17P_WIDE_RENDER_CTRL_STRIDE..G17P_POOL_WINDOW[1].end,
];
const _: () = {
    assert!(G17P_WIDE_RENDER_CTRL_BASE == G17P_POOL_WINDOW[0].end);
    assert!(G17P_WIDE_POOL_WINDOW[1].start == 0x70_6400_0000);
    assert!(crate::fw::SKSM_RENDER_GRAPH_SLOTS == 32);
};

/// First-fit allocator of GPU VA in `[start, end)` for objects the driver places itself: grown
/// render targets and M5 compute pools. An arena of objects mapped in the firmware's lower
/// table, which every context shares, is device-wide.
pub(crate) struct VaArena {
    start: u64,
    end: u64,
    /// Allocated `(start, end)` ranges, sorted and disjoint.
    used: KVec<(u64, u64)>,
}

impl VaArena {
    pub(crate) const fn new(start: u64, end: u64) -> Self {
        Self {
            start,
            end,
            used: KVec::new(),
        }
    }

    /// Bytes the arena spans.
    #[inline]
    pub(crate) const fn bytes(&self) -> u64 {
        self.end - self.start
    }

    /// Reserve `bytes` (a whole number of pages) at the lowest address aligned to `align` (a
    /// power of two, at least a page) that has room. `ENOMEM` when no free range is large enough.
    pub(crate) fn alloc(&mut self, bytes: u64, align: u64) -> Result<u64> {
        self.try_alloc(bytes, align)?.ok_or(ENOMEM)
    }

    /// Unused slots in the internal range vector before another allocation is needed.
    #[inline]
    pub(crate) fn spare_capacity(&self) -> usize {
        self.used.capacity().saturating_sub(self.used.len())
    }

    /// Replace the internal range vector with a larger pre-allocated buffer (allocated outside
    /// any arena lock) so subsequent inserts do not reclaim under the arena mutex.
    pub(crate) fn grow_used_storage(&mut self, mut buf: KVec<(u64, u64)>) {
        if buf.capacity() > self.used.capacity() {
            for &item in self.used.iter() {
                if buf.push_within_capacity(item).is_err() {
                    return;
                }
            }
            self.used = buf;
        }
    }

    /// Like [`Self::alloc`], but never allocates memory (requires `self.spare_capacity() > 0`).
    pub(crate) fn alloc_within_capacity(&mut self, bytes: u64, align: u64) -> Result<u64> {
        self.try_alloc_inner(bytes, align, false)?.ok_or(ENOMEM)
    }

    /// As `alloc`, `None` when no free range is large enough.
    pub(crate) fn try_alloc(&mut self, bytes: u64, align: u64) -> Result<Option<u64>> {
        self.try_alloc_inner(bytes, align, true)
    }

    fn try_alloc_inner(
        &mut self,
        bytes: u64,
        align: u64,
        allow_grow: bool,
    ) -> Result<Option<u64>> {
        if bytes == 0
            || bytes % PAGE_SIZE as u64 != 0
            || !align.is_power_of_two()
            || align < PAGE_SIZE as u64
        {
            return Err(EINVAL);
        }
        let mut at = align_up(self.start, align);
        let mut idx = self.used.len();
        for (i, &(s, e)) in self.used.iter().enumerate() {
            if s >= at && s - at >= bytes {
                idx = i;
                break;
            }
            at = align_up(e, align);
        }
        if idx == self.used.len() && (at > self.end || self.end - at < bytes) {
            return Ok(None);
        }
        if allow_grow {
            self.used.reserve(1, GFP_KERNEL)?;
        }
        self.used
            .insert_within_capacity(idx, (at, at + bytes))
            .map_err(|_| ENOMEM)?;
        Ok(Some(at))
    }

    /// Reserve `bytes` (a whole number of pages) at the highest address aligned to `align` (a
    /// power of two, at least a page) that has room. `ENOMEM` when no free range is large enough.
    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn alloc_top(&mut self, bytes: u64, align: u64) -> Result<u64> {
        self.try_alloc_top(bytes, align)?.ok_or(ENOMEM)
    }

    /// As `alloc_top`, `None` when no free range is large enough.
    pub(crate) fn try_alloc_top(&mut self, bytes: u64, align: u64) -> Result<Option<u64>> {
        if bytes == 0
            || bytes % PAGE_SIZE as u64 != 0
            || !align.is_power_of_two()
            || align < PAGE_SIZE as u64
        {
            return Err(EINVAL);
        }
        for i in (0..=self.used.len()).rev() {
            let gap_end = if i == self.used.len() {
                self.end
            } else {
                self.used[i].0
            };
            let gap_start = if i == 0 {
                self.start
            } else {
                self.used[i - 1].1
            };
            if gap_end < bytes {
                continue;
            }
            let at = (gap_end - bytes) & !(align - 1);
            if at >= gap_start {
                self.used.reserve(1, GFP_KERNEL)?;
                self.used
                    .insert_within_capacity(i, (at, at + bytes))
                    .map_err(|_| ENOMEM)?;
                return Ok(Some(at));
            }
        }
        Ok(None)
    }

    /// Whether `gva` is in the arena's span.
    pub(crate) fn contains(&self, gva: u64) -> bool {
        (self.start..self.end).contains(&gva)
    }

    /// Give back the range starting at `start`. Never allocates.
    pub(crate) fn free(&mut self, start: u64) {
        if let Some(i) = self.used.iter().position(|&(s, _)| s == start) {
            let _ = self.used.remove(i);
        }
    }

    /// Bytes not allocated.
    pub(crate) fn free_bytes(&self) -> u64 {
        self.bytes().saturating_sub(self.used_bytes())
    }

    /// Bytes placeable by chunked allocations of up to `chunk` bytes aligned to `align`
    /// (`tvb_chunks`): every gap contributes its whole `chunk`-sized slices plus the single
    /// largest sub-chunk remainder across gaps for a tail chunk.
    pub(crate) fn chunk_free_bytes(&self, chunk: u64, align: u64) -> u64 {
        if chunk == 0 || !align.is_power_of_two() || align < PAGE_SIZE as u64 {
            return 0;
        }
        let mut at = self.start;
        let mut whole = 0u64;
        let mut max_rem = 0u64;
        let mut visit = |s: u64, e: u64| {
            let a = align_up(s, align);
            if e > a {
                let avail = e - a;
                let rem = avail % chunk;
                whole = whole.saturating_add(avail - rem);
                max_rem = max_rem.max(rem);
            }
        };
        for &(s, e) in self.used.iter() {
            visit(at, s);
            at = e;
        }
        visit(at, self.end);
        whole.saturating_add(max_rem)
    }

    /// Bytes of the largest free range.
    pub(crate) fn largest_free(&self) -> u64 {
        let mut at = self.start;
        let mut best = 0;
        for &(s, e) in self.used.iter() {
            best = best.max(s - at);
            at = e;
        }
        best.max(self.end - at)
    }

    /// Total allocated bytes in the arena.
    pub(crate) fn used_bytes(&self) -> u64 {
        self.used.iter().map(|&(s, e)| e - s).sum()
    }

    /// Number of active allocations in the arena.
    #[inline]
    pub(crate) fn count(&self) -> usize {
        self.used.len()
    }
}

/// Snapshot of SKSM dynamic pool arena occupancy for `gpu_memory` sysfs and refusal diagnostics.
#[derive(Copy, Clone, Debug, Default, PartialEq, Eq)]
pub(crate) struct PoolArenaStats {
    pub(crate) bytes: u64,
    pub(crate) used: u64,
    pub(crate) largest_free: u64,
    pub(crate) count: usize,
}

impl PoolArenaStats {
    pub(crate) fn from_arenas(arenas: &[&VaArena]) -> Self {
        let mut out = Self::default();
        for a in arenas {
            out.bytes = out.bytes.saturating_add(a.bytes());
            out.used = out.used.saturating_add(a.used_bytes());
            out.largest_free = out.largest_free.max(a.largest_free());
            out.count = out.count.saturating_add(a.count());
        }
        out
    }

    pub(crate) fn write(&self, w: &mut impl core::fmt::Write) -> core::fmt::Result {
        writeln!(w, "pool_arena_bytes {}", self.bytes)?;
        writeln!(w, "pool_arena_used {}", self.used)?;
        writeln!(w, "pool_arena_largest_free {}", self.largest_free)?;
        writeln!(w, "pool_arena_count {}", self.count)
    }
}

/// What a render graph's objects must grow to for one target.
#[derive(Copy, Clone, Debug, Default, PartialEq, Eq)]
pub(crate) struct Growth {
    /// The record stride of a new records object, if the records must grow.
    pub(crate) stride: Option<u64>,
    /// The geometry of a new TPC object, if the TPC object must grow.
    pub(crate) geometry: Option<TpcGeometry>,
}

impl Growth {
    /// Bytes of the objects this growth allocates.
    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn bytes(&self, is_m5: bool) -> u64 {
        self.bytes_with(is_m5, is_m5)
    }

    pub(crate) fn bytes_with(&self, is_m5: bool, has_gtp: bool) -> u64 {
        let rec = self
            .stride
            .map_or(0, |s| sat_mul(s, sksm_render_slots(is_m5) as u64));
        sat_add(rec, self.geometry.map_or(0, |g| g.bytes(has_gtp)))
    }
}

/// The objects `layout` needs beyond a graph's default objects, each as small as holds it.
pub(crate) fn growth_from_default_with(layout: &SksmTargetLayout, has_gtp: bool) -> Growth {
    let default = TpcGeometry::default_for(has_gtp);
    Growth {
        stride: (layout.record > DEFAULT_RECORD_STRIDE).then_some(layout.record_stride()),
        geometry: (!default.holds(layout, has_gtp)).then_some(TpcGeometry {
            tpc: align_up(layout.tpc, PAGE_SIZE as u64),
            segment: if has_gtp { layout.segment } else { 0 },
        }),
    }
}

/// Plan the growth `layout` needs from objects of record stride `stride` and TPC `geometry`.
/// Each object grows on its own, to hold both what it held and what `layout` needs. `E2BIG` when
/// no objects can ever hold `layout`: on G17P above stock's limits, on both when the objects it
/// needs beyond the defaults are larger than the arena (`arena_bytes`).
#[cfg(CONFIG_KUNIT = "y")]
pub(crate) fn plan_growth(
    stride: u64,
    geometry: &TpcGeometry,
    layout: &SksmTargetLayout,
    is_m5: bool,
    arena_bytes: u64,
) -> Result<Growth> {
    plan_growth_with(stride, geometry, layout, is_m5, is_m5, arena_bytes)
}

pub(crate) fn plan_growth_with(
    stride: u64,
    geometry: &TpcGeometry,
    layout: &SksmTargetLayout,
    is_m5: bool,
    has_gtp: bool,
    arena_bytes: u64,
) -> Result<Growth> {
    if !is_m5 && (layout.record_stride() > G17P_RECORD_MAX || layout.tpc > G17P_TPC_MAX) {
        return Err(E2BIG);
    }
    if growth_from_default_with(layout, has_gtp).bytes_with(is_m5, has_gtp) > arena_bytes {
        return Err(E2BIG);
    }
    Ok(Growth {
        stride: (layout.record > stride).then_some(layout.record_stride().max(stride)),
        geometry: (!geometry.holds(layout, has_gtp)).then_some(TpcGeometry {
            tpc: align_up(layout.tpc, PAGE_SIZE as u64).max(geometry.tpc),
            segment: if has_gtp {
                layout.segment.max(geometry.segment)
            } else {
                0
            },
        }),
    })
}

/// Whether a render whose target stamp is `target` has finished, given the stamp firmware last
/// wrote (`current`): stamps are compared modulo 2^32, as `is_drained` does.
#[inline]
pub(crate) fn stamp_passed(current: u32, target: u32, is_m5: bool) -> bool {
    if is_m5 {
        crate::fence::m5_stamp_covers(current, u64::from(target >> 8))
    } else {
        current.wrapping_sub(target) < 0x8000_0000
    }
}

/// How a grown object lies in its GPU VA: whole, on an `align` boundary, or as blocks of `blk`
/// bytes one every `stride` bytes on the 32 KiB compact page.
#[derive(Copy, Clone)]
enum Place {
    Whole { align: u64 },
    Blocks { blk: usize, stride: u64 },
}

/// A grown object in one piece on a page boundary.
const WHOLE: Place = Place::Whole {
    align: PAGE_SIZE as u64,
};

/// The arena a grown object's VA comes from.
#[derive(Copy, Clone, PartialEq, Eq)]
enum VaFrom {
    /// The device's grown-target arena (`Firmware::alloc_target_va`).
    Targets,
    /// The device's unified SKSM dynamic pool arena (`Firmware::alloc_sksm_pool_va`), bottom-up
    /// for render pools and top-down for grown compute pools.
    SksmPool { top_down: bool },
    /// The client VM's own window (`Vm::alloc_window_va`): the object is mapped there only.
    Window,
}

/// GPU VA reserved in the unified SKSM pool arena before charging or allocating backing pages.
/// Dropping an unconsumed guard returns the VA to the arena cleanly.
pub(crate) struct PoolVaGuard {
    fw: Arc<Firmware>,
    gva: u64,
    armed: bool,
}

impl PoolVaGuard {
    pub(crate) fn reserve(
        fw: &Arc<Firmware>,
        bytes: u64,
        align: u64,
        top_down: bool,
    ) -> Result<Self> {
        let gva = fw.alloc_sksm_pool_va(bytes, align, top_down)?.ok_or(ENOSPC)?;
        Ok(Self {
            fw: fw.clone(),
            gva,
            armed: true,
        })
    }

    fn into_va(mut self) -> u64 {
        self.armed = false;
        self.gva
    }
}

impl Drop for PoolVaGuard {
    fn drop(&mut self) {
        if self.armed {
            self.fw.free_sksm_pool_va(self.gva);
        }
    }
}

/// Alignment required for a dynamic SKSM pool in GPU VA on `fw`.
#[inline]
pub(crate) fn sksm_pool_align(fw: &Firmware) -> u64 {
    if fw.spec().is_hal400() {
        crate::hal400::UMA_BLOCK_BYTES as u64
    } else {
        PAGE_SIZE as u64
    }
}

/// A grown records or TPC object (or an M5 compute pool grown for a plan, an M5 render pool, or a
/// G17P tiler heap extension): pinned pages (`PinnedPages`) mapped read-write at `gva` in the
/// owning client's VM and, unless its VA is from that VM's window, in the firmware's lower table,
/// and charged to the device memory budget. `bytes` is the GPU VA it spans. Its owner removes the
/// client mapping, and gives back a VA from the client's window (`GrownObj::discard`); dropping
/// it then removes the lower-table mapping and gives back a device arena's VA, and frees the
/// pages and the charge.
pub(crate) struct GrownObj {
    fw: Arc<Firmware>,
    pub(crate) gva: u64,
    pub(crate) bytes: u64,
    from: VaFrom,
    /// The pages; a records object's with a kernel mapping, which the CPU clears before each
    /// render uses it.
    mem: PinnedPages,
    _charge: gem::MemReservation,
}

#[derive(Copy, Clone, PartialEq, Eq)]
enum GrownAccess {
    /// GPU-only, uncached (`PTE_GPU_SHARED_RW`); safe for multi-cluster shared tilemaps/mesh.
    GpuUncached,
    /// GPU-only SKSM pool split at `table_bytes` (page-aligned): `[0, table_bytes)` uncached
    /// (`PTE_GPU_SHARED_RW`, CPU-seeded directory/freelist) and `[table_bytes, bytes)` GPU L2 +
    /// SLC write-back cached (`PTE_GPU_CACHED_RW`, GPU-only USC scratch & RT traversal blocks).
    PoolSplit { table_bytes: usize },
    /// CPU-mapped (`PinnedPages::new_mapped`) and GPU-uncached (`PTE_GPU_SHARED_RW`).
    CpuUncached,
}

impl GrownObj {
    /// A G17P tiler heap extension: `blocks` blocks of `blk` bytes, one every `stride` bytes of
    /// GPU VA from the grown-target arena, on the 32 KiB compact page, as a render graph places
    /// its own heap blocks (stock `Tvb::map_block`, `g17/buffer.rs:491-519`). The VA after each
    /// block stays unmapped, as its guard.
    pub(crate) fn new_blocks(
        ddev: &AuroraDrmDevice<kernel::drm::Registered>,
        fw: &Arc<Firmware>,
        vm: &Vm,
        blocks: usize,
        blk: usize,
        stride: u64,
    ) -> Result<Self> {
        let bytes = blocks.checked_mul(blk).ok_or(ENOMEM)? as u64;
        Self::alloc(
            ddev,
            fw,
            vm,
            VaFrom::Targets,
            bytes,
            GrownAccess::GpuUncached,
            Place::Blocks { blk, stride },
        )
    }

    /// M5: reserve the guarded extension in this VM's window alongside
    /// mesh storage and grown targets. Only this VM maps the blocks.
    pub(crate) fn new_m5_blocks(
        ddev: &AuroraDrmDevice<kernel::drm::Registered>,
        fw: &Arc<Firmware>,
        vm: &Vm,
        blocks: usize,
        blk: usize,
        stride: u64,
    ) -> Result<Self> {
        let bytes = blocks.checked_mul(blk).ok_or(ENOMEM)? as u64;
        Self::alloc(
            ddev,
            fw,
            vm,
            VaFrom::Window,
            bytes,
            GrownAccess::GpuUncached,
            Place::Blocks { blk, stride },
        )
    }

    /// M5: the TA mesh rendering buffer of a render graph's task-stage renders, `bytes` mapped
    /// read-write in `vm`'s own window on a `MESH_STORAGE_CHUNK` boundary, the unit its register
    /// counts (stock `mesh_storage_register`, g17/queue/render/memory.rs:752-768, which maps it
    /// in the client's compact window, g17/buffer/compact.rs:28-46, 99-128). On failure nothing
    /// stays mapped, reserved or charged.
    pub(crate) fn new_mesh_storage(
        ddev: &AuroraDrmDevice<kernel::drm::Registered>,
        fw: &Arc<Firmware>,
        vm: &Vm,
        bytes: u64,
    ) -> Result<Self> {
        let place = Place::Whole {
            align: MESH_STORAGE_CHUNK,
        };
        Self::alloc(
            ddev,
            fw,
            vm,
            VaFrom::Window,
            bytes,
            GrownAccess::GpuUncached,
            place,
        )
    }

    /// Remove the object from `vm`, the VM it is mapped in, give back its VA there if it is from
    /// `vm`'s window, and free it. Never allocates.
    pub(crate) fn discard(self, vm: &Vm) {
        vm.unmap_internal_ranges(&[(self.gva, self.bytes)]);
        if self.from == VaFrom::Window {
            vm.free_window_va(self.gva);
        }
    }

    /// Allocate, charge and map a dynamic SKSM compute or render pool of `bytes` (page aligned)
    /// using a GPU VA already reserved via [`PoolVaGuard::reserve`] (bottom-up for render pools,
    /// top-down for compute pools). The prefix `[0, table_bytes)` stays uncached
    /// (`PTE_GPU_SHARED_RW`) for CPU-seeded tables and the backing blocks `[table_bytes, bytes)`
    /// map GPU L2 + SLC write-back cached (`PTE_GPU_CACHED_RW`). On failure nothing stays mapped,
    /// reserved or charged.
    #[allow(clippy::too_many_arguments)]
    pub(crate) fn new_sksm_pool_with_va(
        ddev: &AuroraDrmDevice<kernel::drm::Registered>,
        fw: &Arc<Firmware>,
        vm: &Vm,
        va: PoolVaGuard,
        bytes: u64,
        table_bytes: usize,
        render: bool,
    ) -> Result<Self> {
        let place = Place::Whole {
            align: sksm_pool_align(fw),
        };
        Self::alloc_with_va(
            ddev,
            fw,
            vm,
            VaFrom::SksmPool { top_down: !render },
            bytes,
            GrownAccess::PoolSplit { table_bytes },
            place,
            Some(va),
        )
    }

    /// Allocate, charge and map an object of `bytes` (page aligned) at VA from `from`, placed as
    /// `place` says. On failure nothing stays mapped, reserved or charged.
    fn alloc(
        ddev: &AuroraDrmDevice<kernel::drm::Registered>,
        fw: &Arc<Firmware>,
        vm: &Vm,
        from: VaFrom,
        bytes: u64,
        access: GrownAccess,
        place: Place,
    ) -> Result<Self> {
        Self::alloc_with_va(ddev, fw, vm, from, bytes, access, place, None)
    }

    #[allow(clippy::too_many_arguments)]
    fn alloc_with_va(
        ddev: &AuroraDrmDevice<kernel::drm::Registered>,
        fw: &Arc<Firmware>,
        vm: &Vm,
        from: VaFrom,
        bytes: u64,
        access: GrownAccess,
        place: Place,
        reserved_va: Option<PoolVaGuard>,
    ) -> Result<Self> {
        if let GrownAccess::PoolSplit { table_bytes } = access {
            if !matches!(place, Place::Whole { .. })
                || table_bytes % PAGE_SIZE != 0
                || (table_bytes as u64) > bytes
            {
                return Err(EINVAL);
            }
        }
        let (span, align) = match place {
            Place::Blocks { blk, stride } => {
                if blk == 0
                    || blk % PAGE_SIZE != 0
                    || blk as u64 > stride
                    || bytes % blk as u64 != 0
                {
                    return Err(EINVAL);
                }
                (
                    (bytes / blk as u64).checked_mul(stride).ok_or(ENOMEM)?,
                    0x8000,
                )
            }
            Place::Whole { align } => (bytes, align),
        };
        let size = usize::try_from(bytes).map_err(|_| ENOMEM)?;
        /* Reserve GPU VA before charging memory or allocating/zeroing pages for all SKSM pool
         * allocations so VA contention fails immediately with ENOSPC without wasting RAM. */
        let mut pool_va = match from {
            VaFrom::SksmPool { top_down } => Some(match reserved_va {
                Some(va) => va,
                None => PoolVaGuard::reserve(fw, span, align, top_down)?,
            }),
            _ => None,
        };
        let charge = match place {
            /* Blocks of a tile heap: a render can't do without them, or the caller asked
             * `Ledger::growth_fits`. The number of graphs bounds them. */
            Place::Blocks { .. } => {
                ddev.registration_data_with(|reg| gem::MemReservation::kernel(&reg.ledger, bytes))
            }
            Place::Whole { .. } => vm.charge_grown_with_reclaim(ddev, bytes)?,
        };
        let bound_dev: &kernel::device::Device<kernel::device::Bound> = ddev.as_ref().as_ref();
        let mem = if access == GrownAccess::CpuUncached {
            PinnedPages::new_mapped(bound_dev.as_raw(), size)
        } else {
            PinnedPages::new(bound_dev.as_raw(), size)
        }?;
        if mem.size() as u64 != bytes {
            return Err(EINVAL);
        }
        let gva = match from {
            VaFrom::Targets => fw.alloc_target_va(span, align)?,
            VaFrom::Window => vm.alloc_window_va(span, align)?,
            VaFrom::SksmPool { .. } => pool_va.take().ok_or(EINVAL)?.into_va(),
        };
        let obj = Self {
            fw: fw.clone(),
            gva,
            bytes: span,
            from,
            mem,
            _charge: charge,
        };
        let pages = obj.mem.pages();
        let map = |va: u64, pages: &[u64]| match access {
            GrownAccess::PoolSplit { table_bytes } => vm
                .map_internal_split_pool_pages(va, pages, table_bytes)
                .and_then(|()| {
                    if from == VaFrom::Window {
                        return Ok(());
                    }
                    fw.map_lower_split_pool_pages(va, pages, table_bytes)
                }),
            GrownAccess::GpuUncached | GrownAccess::CpuUncached => {
                vm.map_internal_pages(va, pages).and_then(|()| {
                    if from == VaFrom::Window {
                        return Ok(());
                    }
                    fw.map_lower_pages(va, pages)
                })
            }
        };
        let mapped = match place {
            Place::Whole { .. } => map(gva, pages),
            Place::Blocks { blk, stride } => pages
                .chunks(blk / PAGE_SIZE)
                .zip((0u64..).map(|i| gva + i * stride))
                .try_for_each(|(pages, va)| map(va, pages)),
        };
        if let Err(e) = mapped {
            vm.unmap_internal_ranges(&[(gva, span)]);
            if from == VaFrom::Window {
                vm.free_window_va(gva);
            }
            return Err(e);
        }
        if from != VaFrom::Window {
            fw.sync_and_tlbi_fw();
        }
        Ok(obj)
    }

    /// The object's pages.
    #[inline]
    pub(crate) fn mem(&self) -> &PinnedPages {
        &self.mem
    }

    /// Kernel address of the object's first byte, for a records object.
    #[inline]
    fn cpu(&self) -> Option<*mut u8> {
        self.mem.cpu()
    }
}

impl Drop for GrownObj {
    fn drop(&mut self) {
        match self.from {
            VaFrom::Targets => {
                self.fw.unmap_lower_range(self.gva, self.bytes);
                self.fw.free_target_va(self.gva);
            }
            VaFrom::SksmPool { .. } => {
                self.fw.unmap_lower_range(self.gva, self.bytes);
                self.fw.free_sksm_pool_va(self.gva);
            }
            VaFrom::Window => {}
        }
    }
}

/// Why a render's target was refused: the error, the bytes of the objects it needed and the
/// largest range the arena had free.
#[derive(Copy, Clone, Debug)]
pub(crate) struct TargetRefusal {
    pub(crate) err: Error,
    pub(crate) need: u64,
    pub(crate) avail: u64,
}

/// A render graph's target state: the records and TPC object renders use, grown past the
/// graph's default objects when a target needs it, and the grown objects they replaced while a
/// render that used them may still run.
///
/// Grown objects are mapped in the VM the graph is bound to (and on G17P in the lower table),
/// and `release` removes them before the graph leaves it, so the graph goes back to its default
/// objects whenever it is checked in.
pub(crate) struct SksmTargets {
    is_m5: bool,
    has_gtp: bool,
    /// T6041 26B123: each render gets its own zeroed copy of the clustering metadata
    /// (`gtp[4..8]`) in `meta`, as it gets its own record; the TPC and tile maps stay shared.
    per_render_meta: bool,
    stride: u64,
    geometry: TpcGeometry,
    records: Option<GrownObj>,
    tpc: Option<GrownObj>,
    /// One `META_SLOT_BYTES` copy per render slot, with a kernel mapping; allocated before the
    /// graph's first render and kept until `release`.
    meta: Option<GrownObj>,
    /// Replaced objects with the target stamp of the last render that could use them.
    retired: KVec<(GrownObj, u32)>,
}

/// Growth planned under `Queue::inner`, allocated outside it, then installed back under it.
pub(crate) struct TargetGrowthPlan {
    is_m5: bool,
    has_gtp: bool,
    from: VaFrom,
    geometry: Option<TpcGeometry>,
    stride: Option<u64>,
    /// Allocate the per-render metadata copies.
    meta: bool,
    need: u64,
    cur_retired_len: usize,
}

/// Grown target objects allocated outside `Queue::inner` for lockless swap-in under it.
pub(crate) struct TargetGrowthAlloc {
    geometry: Option<TpcGeometry>,
    stride: Option<u64>,
    tpc: Option<GrownObj>,
    records: Option<GrownObj>,
    meta: Option<GrownObj>,
    retired_buf: KVec<(GrownObj, u32)>,
}

impl TargetGrowthPlan {
    /// Allocate and map the planned objects outside `Queue::inner` (`GFP_KERNEL` + `vm.inner`).
    pub(crate) fn allocate(
        &self,
        ddev: &AuroraDrmDevice<kernel::drm::Registered>,
        fw: &Arc<Firmware>,
        vm: &Vm,
    ) -> core::result::Result<TargetGrowthAlloc, TargetRefusal> {
        let refuse = |err: Error| TargetRefusal {
            err,
            need: self.need,
            avail: SksmTargets::arena(self.from, fw, vm).1,
        };
        let retired_buf = KVec::with_capacity(self.cur_retired_len + 2, GFP_KERNEL)
            .map_err(|_| refuse(ENOMEM))?;
        let alloc = |bytes, access| GrownObj::alloc(ddev, fw, vm, self.from, bytes, access, WHOLE);
        let tpc = self
            .geometry
            .map(|g| alloc(g.bytes(self.has_gtp), GrownAccess::GpuUncached))
            .transpose()
            .map_err(refuse)?;
        let records = match self.stride {
            Some(stride) => {
                let bytes = sat_mul(stride, sksm_render_slots(self.is_m5) as u64);
                match alloc(bytes, GrownAccess::CpuUncached) {
                    Ok(obj) => Some(obj),
                    Err(e) => {
                        if let Some(t) = tpc {
                            t.discard(vm);
                        }
                        return Err(refuse(e));
                    }
                }
            }
            None => None,
        };
        let meta = if self.meta {
            let bytes = sat_mul(META_SLOT_BYTES, sksm_render_slots(self.is_m5) as u64);
            match alloc(bytes, GrownAccess::CpuUncached) {
                Ok(obj) => Some(obj),
                Err(e) => {
                    for obj in Iterator::chain(tpc.into_iter(), records) {
                        obj.discard(vm);
                    }
                    return Err(refuse(e));
                }
            }
        } else {
            None
        };
        Ok(TargetGrowthAlloc {
            geometry: self.geometry,
            stride: self.stride,
            tpc,
            records,
            meta,
            retired_buf,
        })
    }
}

impl TargetGrowthAlloc {
    /// Discard unconsumed objects outside `Queue::inner` when the target no longer needs them.
    pub(crate) fn discard(self, vm: &Vm) {
        if let Some(t) = self.tpc {
            t.discard(vm);
        }
        if let Some(r) = self.records {
            r.discard(vm);
        }
        if let Some(m) = self.meta {
            m.discard(vm);
        }
    }
}

impl SksmTargets {
    /// `per_render_meta` only with `has_gtp` on G17P: the metadata lies in the M5-style tail.
    pub(crate) const fn new(is_m5: bool, has_gtp: bool, per_render_meta: bool) -> Self {
        Self {
            is_m5,
            has_gtp,
            per_render_meta: per_render_meta && has_gtp && !is_m5,
            stride: DEFAULT_RECORD_STRIDE,
            geometry: TpcGeometry::default_for(has_gtp),
            records: None,
            tpc: None,
            meta: None,
            retired: KVec::new(),
        }
    }

    /// Record stride of the records object in use.
    #[inline]
    pub(crate) fn stride(&self) -> u64 {
        self.stride
    }

    /// Geometry of the TPC object in use.
    #[inline]
    pub(crate) fn geometry(&self) -> TpcGeometry {
        self.geometry
    }

    /// GPU VA and kernel address of the grown records object, if one is in use.
    #[inline]
    pub(crate) fn records(&self) -> Option<(u64, *mut u8, usize)> {
        let r = self.records.as_ref()?;
        Some((r.gva, r.cpu()?, r.bytes as usize))
    }

    /// GPU VA of the grown TPC object, if one is in use.
    #[inline]
    pub(crate) fn tpc_va(&self) -> Option<u64> {
        self.tpc.as_ref().map(|t| t.gva)
    }

    /// Whether the objects in use hold `layout`, and the per-render metadata copies exist where
    /// renders need them.
    #[inline]
    pub(crate) fn holds(&self, layout: &SksmTargetLayout) -> bool {
        self.objects_hold(layout) && !self.needs_meta()
    }

    #[inline]
    fn objects_hold(&self, layout: &SksmTargetLayout) -> bool {
        layout.record <= self.stride && self.geometry.holds(layout, self.has_gtp)
    }

    #[inline]
    fn needs_meta(&self) -> bool {
        self.per_render_meta && self.meta.is_none()
    }

    /// GPU VA and kernel address of render slot `rslot`'s clustering-metadata copy
    /// (`META_SLOT_BYTES`), `None` where renders use the shared object's. ERANGE when the graph
    /// needs the copies and has none, or `rslot` lies past them.
    pub(crate) fn render_meta(&self, rslot: usize) -> Result<Option<(u64, *mut u8)>> {
        if !self.per_render_meta {
            return Ok(None);
        }
        let meta = self.meta.as_ref().ok_or(ERANGE)?;
        let off = (rslot as u64).checked_mul(META_SLOT_BYTES).ok_or(ERANGE)?;
        if rslot >= sksm_render_slots(self.is_m5) || sat_add(off, META_SLOT_BYTES) > meta.bytes {
            return Err(ERANGE);
        }
        let cpu = meta.cpu().ok_or(ERANGE)?;
        // SAFETY: `off + META_SLOT_BYTES` lies inside the object's kernel mapping.
        Ok(Some((meta.gva + off, unsafe { cpu.add(off as usize) })))
    }

    /// Whether replaced objects are waiting for their renders.
    #[inline]
    pub(crate) fn has_retired(&self) -> bool {
        !self.retired.is_empty()
    }

    /// Where grown objects take VA from.
    #[inline]
    fn va_from(&self) -> VaFrom {
        if self.is_m5 {
            VaFrom::Window
        } else {
            VaFrom::Targets
        }
    }

    /// `(bytes, largest free range)` of the arena grown objects take VA `from`.
    fn arena(from: VaFrom, fw: &Firmware, vm: &Vm) -> (u64, u64) {
        match from {
            VaFrom::Window => (vm.window_bytes(), vm.window_free()),
            _ => (fw.target_arena_bytes(), fw.target_arena_free()),
        }
    }

    /// Collect retired objects whose renders have completed into `out` without acquiring
    /// `vm.inner`; the caller discards them outside `Queue::inner`.
    pub(crate) fn take_retired(&mut self, ta: u32, fs: u32, out: &mut KVec<GrownObj>) {
        let mut i = 0;
        while i < self.retired.len() {
            let stamp = self.retired[i].1;
            let done = stamp_passed(ta, stamp, self.is_m5) && stamp_passed(fs, stamp, self.is_m5);
            if done {
                let (obj, _) = self.retired.swap_remove(i);
                if let Err(PushError(obj)) = out.push_within_capacity(obj) {
                    let _ = self.retired.push_within_capacity((obj, stamp));
                    break;
                }
            } else {
                i += 1;
            }
        }
    }

    /// Plan any target growth required for `layout` without allocating. Returns `Ok(None)` when
    /// the current objects already hold `layout`.
    pub(crate) fn plan_growth_unlocked(
        &self,
        fw: &Firmware,
        vm: &Vm,
        layout: &SksmTargetLayout,
    ) -> core::result::Result<Option<TargetGrowthPlan>, TargetRefusal> {
        if self.holds(layout) {
            return Ok(None);
        }
        let is_m5 = self.is_m5;
        let has_gtp = self.has_gtp;
        let meta = self.needs_meta();
        let meta_bytes = if meta {
            sat_mul(META_SLOT_BYTES, sksm_render_slots(is_m5) as u64)
        } else {
            0
        };
        let from = self.va_from();
        let (arena, avail) = Self::arena(from, fw, vm);
        let refuse = |err| TargetRefusal {
            err,
            need: sat_add(
                growth_from_default_with(layout, has_gtp).bytes_with(is_m5, has_gtp),
                meta_bytes,
            ),
            avail,
        };
        let growth = if self.objects_hold(layout) {
            Growth::default()
        } else {
            plan_growth_with(self.stride, &self.geometry, layout, is_m5, has_gtp, arena)
                .map_err(refuse)?
        };
        if growth == Growth::default() && !meta {
            return Ok(None);
        }
        Ok(Some(TargetGrowthPlan {
            is_m5,
            has_gtp,
            from,
            geometry: growth.geometry,
            stride: growth.stride,
            meta,
            need: sat_add(growth.bytes_with(is_m5, has_gtp), meta_bytes),
            cur_retired_len: self.retired.len(),
        }))
    }

    /// Install objects allocated outside `Queue::inner` with zero allocation. Replaced objects
    /// that can be freed immediately are returned in `discard_out` so `vm.inner` is never locked
    /// under `Queue::inner`.
    pub(crate) fn install_growth(
        &mut self,
        mut alloc: TargetGrowthAlloc,
        busy: Option<u32>,
        discard_out: &mut KVec<GrownObj>,
    ) {
        kernel::warn_on!(busy.is_some() && alloc.retired_buf.capacity() < self.retired.len() + 2);
        kernel::warn_on!(discard_out.capacity().saturating_sub(discard_out.len()) < 3);

        if busy.is_some() && alloc.retired_buf.capacity() >= self.retired.len() + 2 {
            let mut new_retired = core::mem::take(&mut alloc.retired_buf);
            for item in self.retired.drain_all() {
                if let Err(PushError(item)) = new_retired.push_within_capacity(item) {
                    kernel::warn_on!(true);
                    core::mem::forget(item.0);
                }
            }
            self.retired = new_retired;
        }
        if let (Some(geometry), Some(obj)) = (alloc.geometry, alloc.tpc.take()) {
            if geometry.strictly_covers(&self.geometry, self.has_gtp) {
                if let Some(old) = self.tpc.replace(obj) {
                    self.retire_noalloc(old, busy, discard_out);
                }
                self.geometry = geometry;
            } else {
                Self::push_discard_or_forget(discard_out, obj);
            }
        }
        if let (Some(stride), Some(obj)) = (alloc.stride, alloc.records.take()) {
            if stride > self.stride {
                if let Some(old) = self.records.replace(obj) {
                    self.retire_noalloc(old, busy, discard_out);
                }
                self.stride = stride;
            } else {
                Self::push_discard_or_forget(discard_out, obj);
            }
        }
        if let Some(obj) = alloc.meta.take() {
            if self.per_render_meta && self.meta.is_none() {
                self.meta = Some(obj);
            } else {
                Self::push_discard_or_forget(discard_out, obj);
            }
        }
    }

    /// Push an unconsumed or retired `GrownObj` onto `discard_out` for off-lock `discard(vm)`.
    /// If `discard_out` ever lacks capacity, WARN and leak instead of running `GrownObj`'s drop
    /// while its GPU UAT PTEs are still mapped.
    fn push_discard_or_forget(discard_out: &mut KVec<GrownObj>, obj: GrownObj) {
        if let Err(PushError(obj)) = discard_out.push_within_capacity(obj) {
            kernel::warn_on!(true);
            core::mem::forget(obj);
        }
    }

    fn retire_noalloc(
        &mut self,
        old: GrownObj,
        busy: Option<u32>,
        discard_out: &mut KVec<GrownObj>,
    ) {
        match busy {
            Some(st) => {
                if let Err(PushError((obj, _))) = self.retired.push_within_capacity((old, st)) {
                    kernel::warn_on!(true);
                    core::mem::forget(obj);
                }
            }
            None => Self::push_discard_or_forget(discard_out, old),
        }
    }

    /// Remove every grown object from `vm`, the VM the graph is bound to, free them and go back
    /// to the default objects. Only once no render may use them: the graph is drained, killed
    /// or past a GPU recovery. Never allocates.
    pub(crate) fn release(&mut self, vm: &Vm) {
        self.take_all().discard(vm);
    }

    /// Bytes pinned by this graph's grown target objects (records, TPC, meta, retired).
    pub(crate) fn pinned_bytes(&self) -> u64 {
        let mut bytes = 0u64;
        for obj in [self.records.as_ref(), self.tpc.as_ref(), self.meta.as_ref()]
            .into_iter()
            .flatten()
        {
            bytes = bytes.saturating_add(obj.mem.size() as u64);
        }
        for (obj, _) in self.retired.iter() {
            bytes = bytes.saturating_add(obj.mem.size() as u64);
        }
        bytes
    }

    /// Detach all grown target objects without allocating or acquiring `vm.inner`, resetting
    /// the target layout to its defaults. Callers holding `Queue::inner` discard the returned
    /// [`TakenTargets`] outside `Queue::inner`.
    pub(crate) fn take_all(&mut self) -> TakenTargets {
        let taken = TakenTargets {
            records: self.records.take(),
            tpc: self.tpc.take(),
            meta: self.meta.take(),
            retired: core::mem::take(&mut self.retired),
        };
        self.stride = DEFAULT_RECORD_STRIDE;
        self.geometry = TpcGeometry::default_for(self.has_gtp);
        taken
    }
}

/// Grown target objects detached under `Queue::inner` for lock-order-safe discard outside it.
pub(crate) struct TakenTargets {
    records: Option<GrownObj>,
    tpc: Option<GrownObj>,
    meta: Option<GrownObj>,
    retired: KVec<(GrownObj, u32)>,
}

impl TakenTargets {
    pub(crate) fn discard(mut self, vm: &Vm) {
        self.discard_in_place(vm);
    }

    pub(crate) fn discard_in_place(&mut self, vm: &Vm) {
        for obj in [self.records.take(), self.tpc.take(), self.meta.take()].into_iter().flatten() {
            obj.discard(vm);
        }
        while let Some((obj, _)) = self.retired.pop() {
            obj.discard(vm);
        }
    }
}

pub(crate) mod tvb {
    //! SKSM tiler heap growth while firmware owns the page list. A render pair publishes
    //! only the PB and its backing inventory to the event worker. The queue may itself be
    //! waiting for the tiler, so the worker must never acquire its lock.

    use super::{target_arena_end, target_arena_start, GrownObj};
    use crate::cmd;
    use crate::driver::AuroraDrmDevice;
    use crate::fw::{FwObj, SKSM_RENDER_GRAPH_SLOTS};
    use crate::queue::SksmRenderLayout;
    use crate::shim;
    use crate::vm::Vm;
    use core::sync::atomic::{AtomicUsize, Ordering};
    use kernel::alloc::kvec::PushError;
    use kernel::prelude::*;
    use kernel::sync::{Arc, Mutex};

    /// Device-wide accounting for G17P TVB growth in `sksm_target_arena`: tracks both total grown
    /// TVB blocks and the number of render graphs currently holding grown blocks (`counted > 0`),
    /// so ungrown base-sized desktop/compositor graphs do not dilute the fair share of heavy heaps.
    #[derive(Default)]
    pub(crate) struct G17pTvbBudget {
        grown_blocks: AtomicUsize,
        grown_heaps: AtomicUsize,
    }

    impl G17pTvbBudget {
        pub(crate) const fn new() -> Self {
            Self {
                grown_blocks: AtomicUsize::new(0),
                grown_heaps: AtomicUsize::new(0),
            }
        }

        pub(crate) fn snapshot(&self) -> (usize, usize) {
            (
                self.grown_blocks.load(Ordering::Relaxed),
                self.grown_heaps.load(Ordering::Relaxed),
            )
        }
    }

    /// The graph owns all committed extensions, including host promotions, until unbind.
    #[derive(Default)]
    pub(crate) struct Growth {
        pub(crate) exts: KVec<GrownObj>,
        pub(crate) grown: usize,
        /// Device-wide G17P TVB grown-block and grown-heap counters (`None` on M5 and unit tests).
        budget: Option<Arc<G17pTvbBudget>>,
        /// Blocks currently accounted for in `budget`; cleared idempotently on shrink, reclaim,
        /// unbind, quarantine, and `Drop` so no exit path can leak or underflow.
        counted: usize,
    }

    impl Growth {
        pub(crate) fn new(budget: Option<Arc<G17pTvbBudget>>) -> Self {
            Self {
                exts: KVec::new(),
                grown: 0,
                budget,
                counted: 0,
            }
        }

        pub(crate) fn add_grown(&mut self, n: usize) {
            self.grown = self.grown.saturating_add(n);
            if n != 0 {
                if let Some(ref budget) = self.budget {
                    let was_zero = self.counted == 0;
                    self.counted = self.counted.saturating_add(n);
                    budget.grown_blocks.fetch_add(n, Ordering::Relaxed);
                    if was_zero {
                        budget.grown_heaps.fetch_add(1, Ordering::Relaxed);
                    }
                }
            }
        }

        pub(crate) fn release_counted(&mut self) {
            let n = core::mem::take(&mut self.counted);
            if n != 0 {
                if let Some(ref budget) = self.budget {
                    budget.grown_blocks.fetch_sub(n, Ordering::Relaxed);
                    budget.grown_heaps.fetch_sub(1, Ordering::Relaxed);
                }
            }
        }

        pub(crate) fn take_grown(&mut self) -> (usize, KVec<GrownObj>) {
            self.release_counted();
            (core::mem::take(&mut self.grown), core::mem::take(&mut self.exts))
        }
    }

    impl Drop for Growth {
        fn drop(&mut self) {
            self.release_counted();
        }
    }

    /// Taken under the event queue lock. No pointer into a queue or a movable graph.
    #[derive(Clone)]
    pub(crate) struct Owner {
        pub(crate) token: u64,
        pub(crate) asid: u32,
        pub(crate) generation: u8,
        pub(crate) vm: Arc<Vm>,
        pub(crate) pb: Arc<FwObj>,
        pub(crate) pb_layout: cmd::PbLayout,
        pub(crate) growth: Arc<Mutex<Growth>>,
    }

    /// The words of a heap that say how large it is and how far firmware has used it.
    #[derive(Clone, Copy, Default, Debug, PartialEq, Eq)]
    pub(crate) struct HeapWords {
        pub(crate) pages: u32,
        pub(crate) producer: u32,
        pub(crate) consumer: u32,
        pub(crate) last_page: u32,
        pub(crate) total: u32,
        pub(crate) committed: u32,
        pub(crate) read: u32,
        pub(crate) peak_pages: u32,
        pub(crate) reset: u32,
    }

    fn pb_word(pb: &FwObj, off: usize) -> u32 {
        if pb.cpu.is_null() || off % 4 != 0 || off + 4 > pb.size {
            return 0;
        }
        // SAFETY: an aligned word inside the allocation, which `pb` keeps alive.
        unsafe { u32::from_le(core::ptr::read_volatile(pb.cpu.add(off).cast())) }
    }

    impl HeapWords {
        pub(crate) fn read(pb: &FwObj, layout: cmd::PbLayout) -> Self {
            let control = layout.control_off();
            if pb.cpu.is_null() || control + 0x80 > pb.size {
                return Self::default();
            }
            shim::flush_inval_range(pb.cpu, 0xc0);
            // SAFETY: the control words end inside the allocation, checked above.
            shim::flush_inval_range(unsafe { pb.cpu.add(control) }, 0x80);
            let w = |off| pb_word(pb, off);
            Self {
                pages: w(0x34),
                producer: w(0x3c),
                consumer: w(0x40),
                last_page: w(0x54),
                total: w(control),
                committed: w(control + 4),
                read: w(control + 8),
                peak_pages: w(control + 0x40),
                reset: w(control + 0x60),
            }
        }
    }

    #[derive(Clone, Copy, Default, Debug, PartialEq, Eq)]
    pub(crate) enum HeapEventKind {
        #[default]
        Bind,
        FirmwareGrow,
        IdleGrow,
        Shrink,
        Reclaim,
        Close,
    }

    /// One change of a heap. `words` are read after the change, except at `Close`, where they are
    /// what the last owner left. `added` is the number of block table slots written.
    #[derive(Clone, Copy, Default, Debug)]
    pub(crate) struct HeapEvent {
        pub(crate) at_ns: u64,
        pub(crate) took_us: u32,
        pub(crate) pair: u8,
        pub(crate) kind: HeapEventKind,
        pub(crate) blocks: u16,
        pub(crate) added: u16,
        pub(crate) granted: bool,
        pub(crate) words: HeapWords,
    }

    /// The last heap changes of the device, for the report of a GPU page fault.
    pub(crate) struct HeapHistory {
        pub(crate) events: [HeapEvent; Self::LEN],
        pub(crate) next: usize,
    }

    impl HeapHistory {
        pub(crate) const LEN: usize = 64;

        #[cfg_attr(not(test), allow(dead_code))]
        pub(crate) fn new() -> Self {
            Self {
                events: [HeapEvent::default(); Self::LEN],
                next: 0,
            }
        }

        pub(crate) fn push(&mut self, event: HeapEvent) {
            self.events[self.next % Self::LEN] = event;
            self.next = self.next.wrapping_add(1);
        }

        /// Copies the last events of `pair` to `out`, newest first, and returns their number.
        pub(crate) fn last(&self, pair: usize, out: &mut [HeapEvent]) -> usize {
            let mut n = 0;
            for back in 1..=self.next.min(Self::LEN) {
                let event = self.events[(self.next - back) % Self::LEN];
                if n == out.len() {
                    break;
                }
                if usize::from(event.pair) == pair {
                    out[n] = event;
                    n += 1;
                }
            }
            n
        }
    }

    /// The parts of a heap that a page fault report prints besides `HeapWords`.
    pub(crate) struct HeapTables {
        /// Block table slots from two before `read`.
        pub(crate) at_read: [u32; 8],
        /// Block table slots from four before `total`.
        pub(crate) at_total: [u32; 8],
        /// The page list entries of the last block that the header counts.
        pub(crate) last_pages: [u32; 16],
    }

    impl HeapTables {
        pub(crate) fn read(pb: &FwObj, layout: cmd::PbLayout, words: &HeapWords) -> Self {
            let slot = |i: usize| pb_word(pb, layout.blocks_off() + i % layout.slots * 8);
            let from = |at: u32, back: usize| at as usize % layout.slots + layout.slots - back;
            let list = (words.last_page as usize & !15).min(layout.page_bytes / 4 - 16);
            Self {
                at_read: core::array::from_fn(|i| slot(from(words.read, 2) + i)),
                at_total: core::array::from_fn(|i| slot(from(words.total, 4) + i)),
                last_pages: core::array::from_fn(|i| {
                    pb_word(pb, layout.pages_off + (list + i) * 4)
                }),
            }
        }
    }

    /// The first two PB descriptors are reserved. Pair numbers are independent of pool slots.
    pub(crate) fn pair(slot: u32) -> Option<usize> {
        let index = slot.checked_sub(2)? as usize;
        (index < SKSM_RENDER_GRAPH_SLOTS).then_some(index)
    }

    /// The two wire layouts differ in table size, control offset and block geometry.
    #[derive(Clone, Copy)]
    pub(crate) struct Layout {
        m5: bool,
        g17p_compact: bool,
        slots: usize,
        grow_step: usize,
        control: usize,
        table: usize,
        primary: usize,
        bytes: usize,
        stride: u64,
    }

    impl Layout {
        #[cfg(CONFIG_KUNIT = "y")]
        pub(crate) fn new(pb: cmd::PbLayout) -> Self {
            Self::new_for(pb, false)
        }

        pub(crate) fn new_for(pb: cmd::PbLayout, g17p_compact: bool) -> Self {
            let (primary, bytes, stride) =
                SksmRenderLayout::new_for_compact(pb, g17p_compact, pb.m5, 0).tvb_geometry();
            let (control, table) = if pb.m5 {
                (0x300, 0x4000)
            } else {
                (cmd::G17P_PB_CONTROL, cmd::G17P_PB_BLOCK_TABLE)
            };
            Self {
                m5: pb.m5,
                g17p_compact,
                slots: pb.slots,
                grow_step: pb.grow_step,
                control,
                table,
                primary,
                bytes,
                stride,
            }
        }

        /// Stock G17 `firmware_target` keeps one ring slot empty. When `limit != 0`, applies
        /// the speculative 7/8ths headroom cap; firmware-requested growth uses
        /// [`Self::firmware_step`] (`limit == 0`) so active renders are not gated on headroom.
        pub(crate) fn step(self, blocks: usize, used: u64, limit: u64) -> usize {
            let count = (self.slots - 1).saturating_sub(blocks).min(self.grow_step);
            let bytes = (count * self.bytes) as u64;
            if limit != 0 && used.saturating_add(bytes) > limit - limit / 8 {
                0
            } else {
                count
            }
        }

        /// Firmware-requested growth step: up to `grow_step` blocks while keeping one ring slot
        /// empty, without the speculative 7/8ths device headroom refusal.
        pub(crate) fn firmware_step(self, blocks: usize) -> usize {
            self.step(blocks, 0, 0)
        }

        fn fits(self, pb: &FwObj) -> bool {
            !pb.cpu.is_null()
                && pb.cpu.cast::<u32>().is_aligned()
                && pb.size >= self.table + self.slots * 8
        }

        fn cursors(self, pb: &FwObj) -> [usize; 3] {
            // SAFETY: Both graphs have aligned control words in the first control cache line.
            // Only the graph's growth lock holder reads the inventory for a host update.
            unsafe {
                let p = pb.cpu.add(self.control);
                shim::flush_inval_range(p, 64);
                [0, 4, 8]
                    .map(|off| u32::from_le(core::ptr::read_volatile(p.add(off).cast())) as usize)
            }
        }

        /// Only consumption of the previously committed prefix may race preparation
        /// (stock G17 Cursors::permits_capacity). Preflight all writes before taking backing.
        pub(crate) fn plan(
            self,
            before: [usize; 3],
            after: [usize; 3],
            gva: u64,
            n: usize,
        ) -> Option<Append> {
            let [total, committed, read] = before;
            let slots = self.slots;
            if total >= slots
                || committed != total
                || read >= slots
                || after[2] >= slots
                || after[..2] != before[..2]
                || n == 0
                || n > self.grow_step
            {
                return None;
            }
            let retained = (total + slots - read) % slots;
            if retained + n >= slots
                || (after[2] + slots - read) % slots > retained
                || gva < target_arena_start(self.m5, self.g17p_compact)
                || gva % 0x8000 != 0
                || gva.checked_add(n as u64 * self.stride)?
                    > target_arena_end(self.m5, self.g17p_compact)
            {
                return None;
            }
            Some(Append {
                layout: self,
                total,
                n,
                first: ((gva - cmd::COMPACT_USER_BASE) / 0x8000) as u32,
            })
        }
    }

    /// A validated append to a live ring. No mutable slice over firmware-owned state,
    /// the client page list or scenes concurrently filled by queue submission.
    pub(crate) struct Append {
        layout: Layout,
        total: usize,
        n: usize,
        first: u32,
    }

    impl Append {
        /// Keep the mapping in the caller's rollback guard until all validation succeeds.
        pub(crate) fn commit<T>(
            self,
            pb: &FwObj,
            pending: &mut Option<T>,
            extensions: &mut KVec<T>,
        ) -> bool {
            let l = self.layout;
            if !l.fits(pb) {
                return false;
            }
            let Some(ext) = pending.take() else {
                return false;
            };
            if let Err(PushError(ext)) = extensions.push_within_capacity(ext) {
                *pending = Some(ext);
                return false;
            }
            let write = |offset: usize, value: u32| {
                // SAFETY: plan checked the slots. Both PB allocations contain their complete
                // block table and aligned control words. The growth mutex excludes host writers.
                unsafe { core::ptr::write_volatile(pb.cpu.add(offset).cast(), value.to_le()) };
            };
            for i in 0..self.n {
                let off = l.table + (self.total + i) % l.slots * 8;
                write(off, self.first + i as u32 * (l.stride / 0x8000) as u32);
                write(off + 4, 0);
                pb.clean_range(off, 8);
            }
            // Both PB mappings are write-combined: clean_range alone is a no-op there.
            // Order entries, total, committed, then the DevCtl producer.
            let next = ((self.total + self.n) % l.slots) as u32;
            shim::dsb_sy();
            write(l.control, next);
            pb.clean_range(l.control, 64);
            shim::dsb_sy();
            write(l.control + 4, next);
            pb.clean_range(l.control, 64);
            shim::dsb_sy();
            true
        }
    }

    /// A mapped extension belongs to this transaction until the reply has a ring slot.
    pub(crate) struct Prepared<'a> {
        owner: &'a Owner,
        layout: Layout,
        blocks: usize,
        before: [usize; 3],
        n: usize,
        ext: Option<GrownObj>,
    }

    /// Outcome of rechecking the PB block count against the snapshot taken before
    /// off-lock allocation.
    #[derive(Clone, Copy, Debug, PartialEq, Eq)]
    enum CommitAction {
        /// Concurrent host growth already expanded this PB while our allocation was
        /// off-lock: reply `grew = 1` and let `Prepared::drop` discard our redundant
        /// mapping after locks release.
        AlreadyGrew,
        /// Snapshot still matches: install our prepared extension.
        Install,
        /// Count shrank (unbind/reset race): refuse (`grew = 0`).
        Stale,
    }

    fn commit_action(current: usize, snap: usize) -> CommitAction {
        match current.cmp(&snap) {
            core::cmp::Ordering::Greater => CommitAction::AlreadyGrew,
            core::cmp::Ordering::Equal => CommitAction::Install,
            core::cmp::Ordering::Less => CommitAction::Stale,
        }
    }

    impl Owner {
        pub(crate) fn prepare(
            &self,
            ddev: &AuroraDrmDevice<kernel::drm::Registered>,
            current: impl FnOnce() -> bool,
        ) -> Result<Prepared<'_>> {
            let (fw, g17p_compact) =
                ddev.registration_data_with(|reg| (reg.fw.clone(), reg.spec.is_g17p_silicon()));
            let layout = Layout::new_for(self.pb_layout, g17p_compact);
            let (blocks, n, before) = {
                let mut growth = self.growth.lock();
                if !current() || !layout.fits(&self.pb) {
                    return Err(EAGAIN);
                }
                let blocks = layout.primary + growth.grown;
                let n = layout.firmware_step(blocks);
                if n == 0 {
                    return Err(ENOSPC);
                }
                growth.exts.reserve(1, GFP_KERNEL)?;
                (blocks, n, layout.cursors(&self.pb))
            };
            // All page allocation, ledger charging and UAT work is outside driver locks
            // and the kick gate. The VM and its VA reservation stay pinned across recycle.
            // Keep `Prepared` even if allocation fails so `commit()` can still report
            // `grew = 1` if concurrent host growth expanded this PB in the meantime.
            let allocate = if layout.m5 {
                GrownObj::new_m5_blocks
            } else {
                GrownObj::new_blocks
            };
            let ext = allocate(ddev, &fw, &self.vm, n, layout.bytes, layout.stride).ok();
            Ok(Prepared {
                owner: self,
                layout,
                blocks,
                n,
                before,
                ext,
            })
        }
    }

    impl Prepared<'_> {
        /// Blocks before this growth and the number of slots it writes.
        pub(crate) fn step(&self) -> (usize, usize) {
            (self.blocks, self.n)
        }

        /// Called only for the still registered binding, with the growth lock, kick gate
        /// and a reserved DevCtl record. Nothing after the ownership transfer can fail.
        pub(crate) fn commit(&mut self, growth: &mut Growth) -> bool {
            match commit_action(self.layout.primary + growth.grown, self.blocks) {
                CommitAction::AlreadyGrew => return true,
                CommitAction::Stale => return false,
                CommitAction::Install => {}
            }
            let Some(ext) = self.ext.as_ref() else {
                return false;
            };
            let pb = &self.owner.pb;
            let Some(plan) =
                self.layout
                    .plan(self.before, self.layout.cursors(pb), ext.gva, self.n)
            else {
                return false;
            };
            if !plan.commit(pb, &mut self.ext, &mut growth.exts) {
                return false;
            }
            growth.add_grown(self.n);
            true
        }
    }

    impl Drop for Prepared<'_> {
        fn drop(&mut self) {
            if let Some(ext) = self.ext.take() {
                ext.discard(&self.owner.vm);
            }
        }
    }

    #[kernel::macros::kunit_tests(aurora_tvb_grow_race)]
    mod tests {
        use super::*;

        #[test]
        fn test_heap_history_keeps_the_newest_per_pair() {
            let mut history = HeapHistory::new();
            let mut out = [HeapEvent::default(); 4];
            assert_eq!(history.last(0, &mut out), 0);
            for i in 0..HeapHistory::LEN + 10 {
                history.push(HeapEvent {
                    at_ns: i as u64,
                    pair: (i % 3) as u8,
                    ..Default::default()
                });
            }
            let newest = (HeapHistory::LEN + 9) as u64;
            assert_eq!(history.last(newest as usize % 3, &mut out), 4);
            for (i, event) in out.iter().enumerate() {
                assert_eq!(event.at_ns, newest - 3 * i as u64);
            }
            assert_eq!(history.last(7, &mut out), 0);
        }

        #[test]
        fn test_tvb_firmware_step_and_commit_race() {
            for m5 in [true, false] {
                let pb = cmd::PbLayout::new(m5, 24 << 30);
                let layout = Layout::new(pb);
                assert_eq!(layout.firmware_step(48), cmd::G17P_PB_GROW_STEP);
                assert_eq!(layout.firmware_step(pb.slots - 4), 3);
                assert_eq!(layout.firmware_step(pb.slots - 1), 0);
                assert_eq!(layout.firmware_step(pb.slots), 0);
            }
            assert_eq!(commit_action(58, 48), CommitAction::AlreadyGrew);
            assert_eq!(commit_action(48, 48), CommitAction::Install);
            assert_eq!(commit_action(40, 48), CommitAction::Stale);
        }

        #[test]
        fn test_tvb_growth_accounting_leak_free() {
            let budget = Arc::new(G17pTvbBudget::new(), GFP_KERNEL).unwrap();
            {
                let mut g = Growth::new(Some(budget.clone()));
                let mut g2 = Growth::new(Some(budget.clone()));
                // Ungrown graphs contribute 0 blocks and 0 grown heaps.
                assert_eq!(budget.snapshot(), (0, 0));
                g.add_grown(64);
                g.add_grown(32);
                assert_eq!(g.grown, 96);
                assert_eq!(budget.snapshot(), (96, 1));
                g2.add_grown(50);
                assert_eq!(budget.snapshot(), (146, 2));
                // Idempotent release_counted (e.g. shrink or quarantine before Drop).
                g.release_counted();
                assert_eq!(budget.snapshot(), (50, 1));
                g.release_counted();
                assert_eq!(budget.snapshot(), (50, 1));
                // Pooled graph reuse after take_grown keeps budget wired.
                let (was, exts) = g.take_grown();
                assert_eq!(was, 96);
                assert!(exts.is_empty());
                assert_eq!(g.grown, 0);
                g.add_grown(128);
                assert_eq!(budget.snapshot(), (178, 2));
                let (was2, _) = g.take_grown();
                assert_eq!(was2, 128);
                assert_eq!(budget.snapshot(), (50, 1));
                // Active grown blocks still tracked on Drop without prior release.
                g.add_grown(40);
                assert_eq!(budget.snapshot(), (90, 2));
            }
            assert_eq!(budget.snapshot(), (0, 0));
        }
    }
}

#[kernel::macros::kunit_tests(aurora_target_growth)]
mod target_growth_tests {
    use super::*;

    #[test]
    fn test_tpc_geometry_strictly_covers_no_shrink() {
        let base = TpcGeometry {
            tpc: 0x8_0000,
            segment: 0x1_0000,
        };
        let wider_tpc = TpcGeometry {
            tpc: 0x20_0000,
            segment: 0x1_0000,
        };
        let wider_seg = TpcGeometry {
            tpc: 0x8_0000,
            segment: 0x2_0000,
        };
        let both = TpcGeometry {
            tpc: 0x20_0000,
            segment: 0x2_0000,
        };

        assert!(wider_tpc.strictly_covers(&base, true));
        assert!(wider_seg.strictly_covers(&base, true));
        assert!(!base.strictly_covers(&base, true));
        // Total bytes of `wider_seg` exceed `wider_tpc`, but installing `wider_seg` over
        // `wider_tpc` would shrink `tpc` from 2 MiB to 512 KiB.
        assert!(wider_seg.bytes(true) > wider_tpc.bytes(true));
        assert!(!wider_seg.strictly_covers(&wider_tpc, true));
        assert!(!wider_tpc.strictly_covers(&wider_seg, true));
        assert!(both.strictly_covers(&wider_tpc, true));
        assert!(both.strictly_covers(&wider_seg, true));

        // Without GTP (G17P), only `tpc` matters.
        assert!(wider_tpc.strictly_covers(&base, false));
        assert!(!wider_seg.strictly_covers(&base, false));
    }
}
