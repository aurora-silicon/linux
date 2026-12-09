// SPDX-License-Identifier: GPL-2.0-only

//! SKSM (G17P and M5) render targets: the bytes one render's target needs (tile map, target
//! record, TPC and, on M5, the tiler's partial-render tile maps) and where a render graph's TPC
//! object places the tiler's slices.
//!
//! The formulas are stock drm/asahi's: `g17/buffer/target.rs` `Layout::new` and, on M5,
//! `g17/fw/m5/target.rs` `TargetSlices::new` with the 64 segments `m5_render_submission.rs`
//! `m5_slices` gives it.

use kernel::uapi;

use crate::chip::PAGE_SIZE;

/// Target record stride of a render graph's default records object, one record per render slot.
pub(crate) const DEFAULT_RECORD_STRIDE: u64 = 0x2_0000;
/// TPC bytes a render graph's default TPC object holds.
const DEFAULT_TPC_BYTES: u64 = 0x20_0000;
/// Partial-render segments the M5 tiler can split a pass into, each with its own tile map
/// (`gtp[1]`) and layer metadata (`gtp[2]`): stock `m5_slices` passes 64.
pub(crate) const M5_SEGMENTS: u64 = 64;
/// The M5 slices after the segment tile maps, as offsets from where those end: segment layer
/// metadata (`gtp[2]`), cluster state (`gtp[4]`), cluster scratch (`gtp[5]`), parameter-buffer
/// groups (`gtp[6]`) and tiler trailer (`gtp[7]`). The default TPC object has always placed them
/// so; stock sizes them `0x100 * 64`, `groups * 0x300 + 0x680`, `groups * 0x5c0`,
/// `8 * 64 * (pb groups)` and `0x80`, which these slots hold for every cluster count.
const M5_TAIL_SLICES: [(usize, u64); 5] = [(2, 0), (4, 0x4000), (5, 0x8000), (6, 0xc000), (7, 0x1_0000)];
/// Bytes of the M5 slices after the segment tile maps.
const M5_TAIL_BYTES: u64 = 0x4_0000;

#[inline]
fn sat_add(a: u64, b: u64) -> u64 {
    a.checked_add(b).unwrap_or(u64::MAX)
}

#[inline]
fn sat_mul(a: u64, b: u64) -> u64 {
    a.checked_mul(b).unwrap_or(u64::MAX)
}

/// `v` rounded up to the power of two `align`, `u64::MAX` when that overflows.
#[inline]
pub(crate) fn align_up(v: u64, align: u64) -> u64 {
    v.checked_add(align - 1).map_or(u64::MAX, |x| x & !(align - 1))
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
    pub(crate) fn new(pkt: &uapi::drm_aurora_pkt_render, clusters: u32) -> Self {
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
        let few = (pkt.render_flags
            & uapi::drm_aurora_render_flags_DRM_AURORA_RENDER_FEW_PRIMITIVES)
            != 0;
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

    /// Bytes of a record that a render clears before it is used.
    #[inline]
    pub(crate) fn record_span(&self) -> u64 {
        align_up(self.record, 64)
    }
}

/// How a TPC object is laid out: the TPC and, on M5, the tiler's slices after it, placed by the
/// capacity of the TPC and of each segment's tile map.
#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(crate) struct TpcGeometry {
    /// TPC bytes the object holds.
    pub(crate) tpc: u64,
    /// M5: tile-map bytes each of the `M5_SEGMENTS` segments holds; zero on G17P.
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
    pub(crate) fn bytes(&self, is_m5: bool) -> u64 {
        if !is_m5 {
            return align_up(self.tpc, PAGE_SIZE as u64);
        }
        let slices = sat_add(sat_add(self.tpc, sat_mul(M5_SEGMENTS, self.segment)), M5_TAIL_BYTES);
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

    /// Whether an object of this geometry holds `layout`'s TPC and segment tile maps.
    pub(crate) fn holds(&self, layout: &SksmTargetLayout, is_m5: bool) -> bool {
        layout.tpc <= self.tpc && (!is_m5 || layout.segment <= self.segment)
    }
}
