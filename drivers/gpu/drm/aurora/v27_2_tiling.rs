// SPDX-License-Identifier: GPL-2.0-only OR MIT

//! Tier 3 (G13/G14) firmware 27.2 tiling parameter calculator with no kernel or MMIO
//! dependencies.
//!
//! Computes the tile, macrotile, region-header, TPC, and minimum TVB block geometry required
//! by [`super::v27_2_render::encode_vertex`] and [`super::v27_2_render::encode_fragment`].

use super::v27_2_render::{EncodeError, GpuFamily, TileInfo, TilingParams};

/// Render UAPI flag bits accepted by the Tier 3 tiling validator.
pub(crate) const RENDER_FLAG_VERTEX_SCRATCH: u32 = 1 << 0;
pub(crate) const RENDER_FLAG_PROCESS_EMPTY_TILES: u32 = 1 << 1;
pub(crate) const RENDER_FLAG_NO_VERTEX_CLUSTERING: u32 = 1 << 2;
pub(crate) const RENDER_FLAG_DBIAS_IS_INT: u32 = 1 << 18;
pub(crate) const RENDER_FLAG_FRAGMENT_BARRIERS: u32 = 1 << 19;

const ALLOWED_RENDER_FLAGS: u32 = RENDER_FLAG_VERTEX_SCRATCH
    | RENDER_FLAG_PROCESS_EMPTY_TILES
    | RENDER_FLAG_NO_VERTEX_CLUSTERING
    | RENDER_FLAG_DBIAS_IS_INT
    | RENDER_FLAG_FRAGMENT_BARRIERS;

/// Maximum framebuffer width/height supported by AGX tiler geometry.
pub(crate) const MAX_RENDER_DIM: u16 = 16384;
/// Maximum layered render count supported by AGX tiler geometry.
pub(crate) const MAX_RENDER_LAYERS: u16 = 2048;

/// Minimal render geometry inputs needed to validate and derive tiling parameters.
#[derive(Clone, Copy, Debug, Default, Eq, PartialEq)]
pub(crate) struct TilingInput {
    pub(crate) flags: u32,
    pub(crate) width: u16,
    pub(crate) height: u16,
    pub(crate) layers: u16,
    pub(crate) utile_width: u16,
    pub(crate) utile_height: u16,
    pub(crate) ppp_ctrl: u32,
    pub(crate) vertex_helper_cfg: u32,
}

/// Derived tiling geometry plus scene/buffer allocation sizes.
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub(crate) struct TilingLayout {
    pub(crate) tile: TileInfo,
    pub(crate) tilemap_size: usize,
    pub(crate) meta1_layer_stride: u32,
    pub(crate) layermeta_size: usize,
    pub(crate) min_tvb_blocks: usize,
}

const fn align_up(a: u32, b: u32) -> u32 {
    (a + b - 1) & !(b - 1)
}

/// Computes the effective cluster count for a render submission.
///
/// When `single_cluster_only` is true (as in single-cluster Tier 3 render encoding where
/// `TILECTL_DISABLE_CLUSTERING` and `StartVertex +0x194 = 1` are forced) or the command sets
/// `RENDER_FLAG_NO_VERTEX_CLUSTERING`, returns `1` so tiling geometry, TPC sizing, and
/// `meta1_blocks` match the single-cluster hardware configuration.
pub(crate) const fn effective_clusters(
    hw_clusters: u32,
    flags: u32,
    single_cluster_only: bool,
) -> u32 {
    if single_cluster_only
        || hw_clusters <= 1
        || (flags & RENDER_FLAG_NO_VERTEX_CLUSTERING) != 0
    {
        1
    } else {
        hw_clusters
    }
}

/// Validates render dimensions/flags and computes the Tier 3 tiling layout.
pub(crate) fn compute_tiling_params(
    input: &TilingInput,
    num_clusters: u32,
    family: GpuFamily,
) -> Result<TilingLayout, EncodeError> {
    if num_clusters == 0 || (input.flags & !ALLOWED_RENDER_FLAGS) != 0 {
        return Err(EncodeError::InvalidInput);
    }
    if input.width == 0
        || input.height == 0
        || input.width > MAX_RENDER_DIM
        || input.height > MAX_RENDER_DIM
    {
        return Err(EncodeError::InvalidInput);
    }
    if input.layers == 0 || input.layers > MAX_RENDER_LAYERS {
        return Err(EncodeError::InvalidInput);
    }

    let width = u32::from(input.width);
    let height = u32::from(input.height);
    let layers = u32::from(input.layers);

    let tile_width = 32u32;
    let tile_height = 32u32;

    let utile_width = u32::from(input.utile_width);
    let utile_height = u32::from(input.utile_height);
    match (utile_width, utile_height) {
        (32, 32) | (32, 16) | (16, 16) => {}
        _ => return Err(EncodeError::InvalidInput),
    }

    let utiles_per_tile_x = tile_width / utile_width;
    let utiles_per_tile_y = tile_height / utile_height;
    let utiles_per_tile = utiles_per_tile_x * utiles_per_tile_y;

    let tiles_x = width.div_ceil(tile_width);
    let tiles_y = height.div_ceil(tile_height);
    let tiles = tiles_x * tiles_y;

    let mtiles_x = 4u32;
    let mtiles_y = 4u32;
    let mtiles = mtiles_x * mtiles_y;

    let tiles_per_mtile_x = align_up(tiles_x.div_ceil(mtiles_x), 4);
    let tiles_per_mtile_y = align_up(tiles_y.div_ceil(mtiles_y), 4);
    let tiles_per_mtile = tiles_per_mtile_x * tiles_per_mtile_y;

    let mtile_x1 = tiles_per_mtile_x;
    let mtile_x2 = 2 * tiles_per_mtile_x;
    let mtile_x3 = 3 * tiles_per_mtile_x;

    let mtile_y1 = tiles_per_mtile_y;
    let mtile_y2 = 2 * tiles_per_mtile_y;
    let mtile_y3 = 3 * tiles_per_mtile_y;

    let rgn_entry_size = 5u32;
    // Macrotile stride in 32-bit words.
    let rgn_size = align_up(rgn_entry_size * tiles_per_mtile * utiles_per_tile, 4) / 4;
    let tilemap_size = (4 * rgn_size * mtiles) as usize * layers as usize;

    let tpc_entry_size = 8u32;
    // TPC stride in 32-bit words.
    let tpc_mtile_stride = tpc_entry_size * utiles_per_tile * tiles_per_mtile / 4;
    let tpc_size =
        (4 * tpc_mtile_stride * mtiles) as usize * layers as usize * num_clusters as usize;

    let meta1_layer_stride = if num_clusters > 1 {
        (align_up(tiles_x, 2) * align_up(tiles_y, 4) * utiles_per_tile).div_ceil(0x1980)
    } else {
        0
    };
    let meta1_blocks = match family {
        GpuFamily::G13 | GpuFamily::G14 => meta1_layer_stride * layers,
        GpuFamily::G14X => meta1_layer_stride,
    };

    let mut min_tvb_blocks = align_up(tiles.div_ceil(128), 8);
    if num_clusters > 1 {
        min_tvb_blocks = min_tvb_blocks.max(7 + 2 * layers);
    }

    let params = TilingParams {
        rgn_size,
        unk_4: 0x88,
        ppp_ctrl: input.ppp_ctrl,
        x_max: (width - 1) as u16,
        y_max: (height - 1) as u16,
        te_screen: ((tiles_y - 1) << 12) | (tiles_x - 1),
        te_mtile1: mtile_x3 | (mtile_x2 << 9) | (mtile_x1 << 18),
        te_mtile2: mtile_y3 | (mtile_y2 << 9) | (mtile_y1 << 18),
        tiles_per_mtile,
        tpc_stride: tpc_mtile_stride,
        unk_24: 0x100,
        unk_28: if layers > 1 {
            0xe000 | (layers - 1)
        } else {
            0x8000
        },
        helper_cfg: input.vertex_helper_cfg,
        pad: [0; 0x70],
    };

    Ok(TilingLayout {
        tile: TileInfo {
            params,
            utile_width,
            utile_height,
            tiles_x,
            tiles_y,
            tiles,
            tiles_per_mtile_x,
            tiles_per_mtile_y,
            utiles_per_mtile_x: tiles_per_mtile_x * utiles_per_tile_x,
            utiles_per_mtile_y: tiles_per_mtile_y * utiles_per_tile_y,
            tpc_size,
            meta1_blocks,
            meta1_layer_stride,
        },
        tilemap_size,
        meta1_layer_stride,
        layermeta_size: if layers > 1 { 0x100 } else { 0 },
        min_tvb_blocks: min_tvb_blocks as usize,
    })
}

#[cfg(test)]
mod tests {
    use super::*;

    fn base_input() -> TilingInput {
        TilingInput {
            flags: RENDER_FLAG_PROCESS_EMPTY_TILES | RENDER_FLAG_DBIAS_IS_INT,
            width: 640,
            height: 480,
            layers: 1,
            utile_width: 32,
            utile_height: 32,
            ppp_ctrl: 0x1234,
            vertex_helper_cfg: 0x55,
        }
    }

    #[test]
    fn single_cluster_640x480_geometry() {
        let out = compute_tiling_params(&base_input(), 1, GpuFamily::G14).unwrap();
        assert_eq!(out.tile.tiles_x, 20);
        assert_eq!(out.tile.tiles_y, 15);
        assert_eq!(out.tile.tiles, 300);
        assert_eq!(out.tile.tiles_per_mtile_x, 8);
        assert_eq!(out.tile.tiles_per_mtile_y, 4);
        assert_eq!(out.tile.utiles_per_mtile_x, 8);
        assert_eq!(out.tile.utiles_per_mtile_y, 4);
        // 5 * 32 * 1 = 160 bytes = 40 words.
        assert_eq!(out.tile.params.rgn_size, 40);
        assert_eq!(out.tilemap_size, 4 * 40 * 16);
        // 8 * 1 * 32 / 4 = 64 words; 4 * 64 * 16 = 4096 bytes.
        assert_eq!(out.tile.params.tpc_stride, 64);
        assert_eq!(out.tile.tpc_size, 4096);
        assert_eq!(out.tile.meta1_blocks, 0);
        assert_eq!(out.layermeta_size, 0);
        assert_eq!(out.min_tvb_blocks, 8);
        assert_eq!(out.tile.params.x_max, 639);
        assert_eq!(out.tile.params.y_max, 479);
        assert_eq!(out.tile.params.unk_4, 0x88);
        assert_eq!(out.tile.params.unk_24, 0x100);
        assert_eq!(out.tile.params.unk_28, 0x8000);
        assert_eq!(out.tile.params.helper_cfg, 0x55);
        assert_eq!(out.tile.params.te_screen, (14 << 12) | 19);
        assert_eq!(out.tile.params.te_mtile1, 24 | (16 << 9) | (8 << 18));
        assert_eq!(out.tile.params.te_mtile2, 12 | (8 << 9) | (4 << 18));
    }

    #[test]
    fn multi_layer_and_multi_cluster_meta1_differs_g13_vs_g14x() {
        let mut inp = base_input();
        inp.width = 3840;
        inp.height = 2160;
        inp.layers = 4;
        inp.utile_width = 16;
        inp.utile_height = 16;

        let g13 = compute_tiling_params(&inp, 2, GpuFamily::G13).unwrap();
        let g14x = compute_tiling_params(&inp, 2, GpuFamily::G14X).unwrap();
        assert_eq!(g13.layermeta_size, 0x100);
        assert_eq!(g13.tile.params.unk_28, 0xe003);
        assert!(g13.meta1_layer_stride > 0);
        assert_eq!(g13.tile.meta1_blocks, g13.meta1_layer_stride * 4);
        assert_eq!(g14x.tile.meta1_blocks, g14x.meta1_layer_stride);
        assert!(g13.min_tvb_blocks >= 7 + 2 * 4);
        assert_eq!(g13.tile.utiles_per_mtile_x, g13.tile.tiles_per_mtile_x * 2);
        assert_eq!(g13.tile.utiles_per_mtile_y, g13.tile.tiles_per_mtile_y * 2);
    }

    #[test]
    fn effective_clusters_keeps_single_cluster_tier3_consistent() {
        assert_eq!(effective_clusters(2, 0, true), 1);
        assert_eq!(
            effective_clusters(4, RENDER_FLAG_NO_VERTEX_CLUSTERING, false),
            1
        );
        assert_eq!(effective_clusters(2, 0, false), 2);
        assert_eq!(effective_clusters(1, 0, false), 1);
    }

    #[test]
    fn rejects_invalid_inputs() {
        let mut bad = base_input();
        bad.flags = 1 << 31;
        assert_eq!(
            compute_tiling_params(&bad, 1, GpuFamily::G14),
            Err(EncodeError::InvalidInput)
        );

        let mut bad = base_input();
        bad.width = 0;
        assert_eq!(
            compute_tiling_params(&bad, 1, GpuFamily::G14),
            Err(EncodeError::InvalidInput)
        );

        let mut bad = base_input();
        bad.height = MAX_RENDER_DIM + 1;
        assert_eq!(
            compute_tiling_params(&bad, 1, GpuFamily::G14),
            Err(EncodeError::InvalidInput)
        );

        let mut bad = base_input();
        bad.layers = MAX_RENDER_LAYERS + 1;
        assert_eq!(
            compute_tiling_params(&bad, 1, GpuFamily::G14),
            Err(EncodeError::InvalidInput)
        );

        let mut bad = base_input();
        bad.utile_width = 16;
        bad.utile_height = 32;
        assert_eq!(
            compute_tiling_params(&bad, 1, GpuFamily::G14),
            Err(EncodeError::InvalidInput)
        );

        assert_eq!(
            compute_tiling_params(&base_input(), 0, GpuFamily::G14),
            Err(EncodeError::InvalidInput)
        );
    }
}
