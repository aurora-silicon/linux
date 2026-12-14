// SPDX-License-Identifier: GPL-2.0-only OR MIT

//! Tier 3 (G13/G14) firmware 27.2 UAPI-to-wire translation helpers with no kernel or MMIO
//! dependencies.
//!
//! Translates plain-data mirrors of `drm_aurora_pkt_compute`, `drm_aurora_pkt_render`, and
//! `drm_aurora_attachment` into [`super::v27_2_abi::ComputeCommand`],
//! [`super::v27_2_render::RenderParams`], [`super::v27_2_tiling::TilingInput`], and
//! [`super::v27_2_render::Attachments`].

use super::v27_2_abi as abi;
use super::v27_2_render::{
    Attachments, EncodeError, HelperProgram, QueueInfo, RenderParams, UscStage, ZlsBuffer,
};
use super::v27_2_tiling::{
    TilingInput, MAX_RENDER_DIM, MAX_RENDER_LAYERS, RENDER_FLAG_DBIAS_IS_INT,
    RENDER_FLAG_NO_VERTEX_CLUSTERING, RENDER_FLAG_PROCESS_EMPTY_TILES, RENDER_FLAG_VERTEX_SCRATCH,
};

/// Maximum sampler heap entries accepted by G13/G14 firmware 27.2 (`11-bit` hardware field).
pub(crate) const MAX_SAMPLER_COUNT: u32 = 1024;
/// Maximum MCache attachment write ranges per render submission.
pub(crate) const MAX_ATTACHMENTS: usize = 16;

/// `enum drm_aurora_render_flags` bits from `include/uapi/drm/aurora_drm.h`.
pub(crate) const UAPI_RENDER_PROCESS_EMPTY_TILES: u32 = 1 << 0;
pub(crate) const UAPI_RENDER_DBIAS_IS_INT: u32 = 1 << 1;
pub(crate) const UAPI_RENDER_FEW_PRIMITIVES: u32 = 1 << 2;
pub(crate) const UAPI_RENDER_VERTEX_SCRATCH: u32 = 1 << 4;
pub(crate) const UAPI_RENDER_NO_VERTEX_CLUSTERING: u32 = 1 << 5;
pub(crate) const UAPI_RENDER_MESH_OUTPUT: u32 = 1 << 7;

const TIER3_ALLOWED_UAPI_RENDER_FLAGS: u32 = UAPI_RENDER_PROCESS_EMPTY_TILES
    | UAPI_RENDER_DBIAS_IS_INT
    | UAPI_RENDER_FEW_PRIMITIVES
    | UAPI_RENDER_VERTEX_SCRATCH
    | UAPI_RENDER_NO_VERTEX_CLUSTERING
    | UAPI_RENDER_MESH_OUTPUT;

/// `enum drm_aurora_compute_flags` bits accepted on Tier 3.
pub(crate) const UAPI_COMPUTE_AS_BUILD: u32 = 1 << 2;
pub(crate) const UAPI_COMPUTE_NO_QUERY_ACCESS: u32 = 1 << 3;

const TIER3_ALLOWED_UAPI_COMPUTE_FLAGS: u32 =
    UAPI_COMPUTE_AS_BUILD | UAPI_COMPUTE_NO_QUERY_ACCESS;

/// Plain-data mirror of `struct drm_aurora_pkt_compute` + queue context fields.
#[derive(Clone, Copy, Debug, Default, Eq, PartialEq)]
pub(crate) struct V27_2UapiCompute {
    pub(crate) cdm_ctrl_stream_base: u64,
    pub(crate) cdm_ctrl_stream_end: u64,
    pub(crate) compute_flags: u32,
    pub(crate) sampler_heap: u64,
    pub(crate) sampler_count: u32,
    pub(crate) usc_base: u64,
    pub(crate) preempt_va: u64,
    pub(crate) preempt1_size: u64,
    pub(crate) helper: HelperProgram,
    pub(crate) user_timestamps: [u64; 2],
}

/// Plain-data mirror of `struct drm_aurora_pkt_render` + queue helper descriptors.
#[derive(Clone, Copy, Debug, Default, Eq, PartialEq)]
pub(crate) struct V27_2UapiRender {
    pub(crate) vdm_ctrl_stream_base: u64,
    pub(crate) isp_scissor_base: u64,
    pub(crate) isp_dbias_base: u64,
    pub(crate) isp_oclqry_base: u64,
    pub(crate) depth: ZlsBuffer,
    pub(crate) stencil: ZlsBuffer,
    pub(crate) zls_ctrl: u64,
    pub(crate) ppp_ctrl: u64,
    pub(crate) ppp_multisamplectl: u64,
    pub(crate) render_flags: u32,
    pub(crate) width_px: u32,
    pub(crate) height_px: u32,
    pub(crate) layers: u16,
    pub(crate) samples: u16,
    pub(crate) sample_size_bytes: u16,
    pub(crate) utile_width_px: u8,
    pub(crate) utile_height_px: u8,
    pub(crate) isp_merge_upper_x: u32,
    pub(crate) isp_merge_upper_y: u32,
    pub(crate) isp_zls_pixels: u32,
    pub(crate) depth_clear_value: u32,
    pub(crate) isp_bgobjvals: u32,
    pub(crate) bg: UscStage,
    pub(crate) eot: UscStage,
    pub(crate) partial_bg: UscStage,
    pub(crate) partial_eot: UscStage,
    pub(crate) sampler_heap: u64,
    pub(crate) sampler_count: u32,
    pub(crate) vertex_helper: HelperProgram,
    pub(crate) fragment_helper: HelperProgram,
}

/// Validates a sampler heap pair: either both zero, or non-zero heap with `1..=1024` entries.
pub(crate) const fn validate_samplers(heap: u64, count: u32) -> Result<u16, EncodeError> {
    if heap == 0 && count == 0 {
        Ok(0)
    } else if heap != 0 && count >= 1 && count <= MAX_SAMPLER_COUNT {
        Ok(count as u16)
    } else {
        Err(EncodeError::InvalidInput)
    }
}

/// Normalizes one `(address, size)` write range to 128-byte MCache cache-line units within
/// `ias_bits` (39 on G13/G14, 42 on G15+).
pub(crate) fn normalize_attachment_range(
    address: u64,
    size: u64,
    ias_bits: u32,
) -> Result<(u64, u64), EncodeError> {
    if address == 0 || size == 0 || ias_bits == 0 || ias_bits > 48 {
        return Err(EncodeError::InvalidInput);
    }
    let limit = 1u64 << ias_bits;
    let end = address
        .checked_add(size)
        .and_then(|v| v.checked_add(127))
        .ok_or(EncodeError::InvalidInput)?
        & !127;
    let start = address & !127;
    if start == 0 || end > limit || ((end - start) >> 7) > u32::MAX as u64 {
        return Err(EncodeError::InvalidInput);
    }
    Ok((start, end - start))
}

/// Encodes up to [`MAX_ATTACHMENTS`] write ranges into the 0x100-byte MCache attachment table
/// carried in StartVertex (+0x80) and StartFragment (+0xa0).
pub(crate) fn encode_attachments(
    ranges: &[(u64, u64)],
    ias_bits: u32,
) -> Result<Attachments, EncodeError> {
    if ranges.len() > MAX_ATTACHMENTS {
        return Err(EncodeError::InvalidInput);
    }
    let mut out = Attachments::default();
    for (record, &(address, size)) in out.bytes.chunks_exact_mut(16).zip(ranges) {
        let (start, len) = normalize_attachment_range(address, size, ias_bits)?;
        record[0..8].copy_from_slice(&start.to_le_bytes());
        record[8..12].copy_from_slice(&((len >> 7) as u32).to_le_bytes());
        record[12..14].copy_from_slice(&0x18u16.to_le_bytes());
        record[14..16].copy_from_slice(&1u16.to_le_bytes());
    }
    out.count = ranges.len() as u8;
    Ok(out)
}

/// Translates a [`V27_2UapiCompute`] packet and slot/queue addresses into an
/// [`abi::ComputeCommand`] ready for [`abi::encode_compute`].
#[allow(clippy::too_many_arguments)]
pub(crate) fn translate_compute(
    u: &V27_2UapiCompute,
    cmd_va: u64,
    stream_va: u64,
    tracking: u64,
    timestamps: u64,
    q: &QueueInfo,
    compute_state: u64,
    context: u32,
    sequence: u64,
    stamp_value: u32,
) -> Result<abi::ComputeCommand, EncodeError> {
    if (u.compute_flags & !TIER3_ALLOWED_UAPI_COMPUTE_FLAGS) != 0 {
        return Err(EncodeError::InvalidInput);
    }
    if u.cdm_ctrl_stream_base == 0 || u.cdm_ctrl_stream_end < u.cdm_ctrl_stream_base {
        return Err(EncodeError::InvalidInput);
    }
    let sampler_count = validate_samplers(u.sampler_heap, u.sampler_count)?;
    Ok(abi::ComputeCommand {
        cmd_va,
        stream_va,
        tracking,
        timestamps,
        queue: q.queue,
        slot: q.slot,
        stamp: q.stamp,
        fw_stamp: q.fw_stamp,
        compute_state,
        stamp_value,
        context,
        sequence,
        cdm_base: u.cdm_ctrl_stream_base,
        cdm_end: u.cdm_ctrl_stream_end,
        usc_base: u.usc_base,
        preempt: u.preempt_va,
        preempt1: u.preempt1_size,
        user_timestamps: u.user_timestamps,
        helper_binary: u.helper.binary,
        helper_data: u.helper.data,
        helper_config: u.helper.config,
        sampler_heap: u.sampler_heap,
        sampler_count: u32::from(sampler_count),
    })
}

/// Translates `drm_aurora_render_flags` (`include/uapi/drm/aurora_drm.h`) into the Tier 3
/// `v27_2_tiling::RENDER_FLAG_*` bitspace expected by `compute_tiling_params` and `RenderParams`.
pub(crate) fn map_render_flags(
    uapi_flags: u32,
    has_vertex_helper: bool,
) -> Result<u32, EncodeError> {
    if (uapi_flags & !TIER3_ALLOWED_UAPI_RENDER_FLAGS) != 0 {
        return Err(EncodeError::InvalidInput);
    }
    let mut wire_flags = 0u32;
    if (uapi_flags & UAPI_RENDER_VERTEX_SCRATCH) != 0 {
        if !has_vertex_helper {
            return Err(EncodeError::InvalidInput);
        }
        wire_flags |= RENDER_FLAG_VERTEX_SCRATCH;
    }
    if (uapi_flags & UAPI_RENDER_PROCESS_EMPTY_TILES) != 0 {
        wire_flags |= RENDER_FLAG_PROCESS_EMPTY_TILES;
    }
    if (uapi_flags & UAPI_RENDER_NO_VERTEX_CLUSTERING) != 0 {
        wire_flags |= RENDER_FLAG_NO_VERTEX_CLUSTERING;
    }
    if (uapi_flags & UAPI_RENDER_DBIAS_IS_INT) != 0 {
        wire_flags |= RENDER_FLAG_DBIAS_IS_INT;
    }
    Ok(wire_flags)
}

/// Translates a [`V27_2UapiRender`] packet into `(RenderParams, TilingInput)` ready for
/// [`super::v27_2_tiling::compute_tiling_params`] and [`super::v27_2_render::encode_vertex`]
/// / [`super::v27_2_render::encode_fragment`].
pub(crate) fn translate_render(
    u: &V27_2UapiRender,
) -> Result<(RenderParams, TilingInput), EncodeError> {
    if u.width_px == 0
        || u.height_px == 0
        || u.width_px > u32::from(MAX_RENDER_DIM)
        || u.height_px > u32::from(MAX_RENDER_DIM)
        || u.layers == 0
        || u.layers > MAX_RENDER_LAYERS
        || !matches!(u.samples, 1 | 2 | 4)
        || u.sample_size_bytes == 0
        || u.sample_size_bytes > u16::from(u8::MAX)
    {
        return Err(EncodeError::InvalidInput);
    }
    let ppp_ctrl = u32::try_from(u.ppp_ctrl).map_err(|_| EncodeError::InvalidInput)?;
    let sampler_count = validate_samplers(u.sampler_heap, u.sampler_count)?;
    let wire_flags = map_render_flags(u.render_flags, u.vertex_helper.binary != 0)?;

    // Per aurora_drm.h: if bits 31:8 of isp_bgobjvals are 0, default to 0x300 | bits 7:0.
    let stencil_clear = if (u.isp_bgobjvals & !0xff) == 0 {
        0x300 | (u.isp_bgobjvals & 0xff)
    } else {
        u.isp_bgobjvals
    };

    let render = RenderParams {
        width: u.width_px as u16,
        height: u.height_px as u16,
        layers: u.layers,
        samples: u.samples as u8,
        sample_size: u.sample_size_bytes as u8,
        utile_width: u16::from(u.utile_width_px),
        utile_height: u16::from(u.utile_height_px),
        flags: wire_flags,
        vdm_base: u.vdm_ctrl_stream_base,
        multisample_control: u.ppp_multisamplectl,
        scissor_base: u.isp_scissor_base,
        depth_bias_base: u.isp_dbias_base,
        occlusion_query_base: u.isp_oclqry_base,
        zls_control: u.zls_ctrl,
        depth_dimensions: u.isp_zls_pixels,
        depth_clear: u.depth_clear_value,
        stencil_clear,
        merge_upper_x: u.isp_merge_upper_x,
        merge_upper_y: u.isp_merge_upper_y,
        sampler_heap: u.sampler_heap,
        sampler_count,
        vertex_helper: u.vertex_helper,
        fragment_helper: u.fragment_helper,
        background: u.bg,
        end_of_tile: u.eot,
        partial_background: u.partial_bg,
        partial_end_of_tile: u.partial_eot,
        depth: u.depth,
        stencil: u.stencil,
    };

    let tiling = TilingInput {
        flags: wire_flags,
        width: u.width_px as u16,
        height: u.height_px as u16,
        layers: u.layers,
        utile_width: u16::from(u.utile_width_px),
        utile_height: u16::from(u.utile_height_px),
        ppp_ctrl,
        vertex_helper_cfg: u.vertex_helper.config,
    };

    Ok((render, tiling))
}

#[cfg(test)]
mod tests {
    use super::*;
    use super::super::v27_2_buffer::SceneScratchLayout;
    use super::super::v27_2_render::{
        encode_fragment, encode_vertex, Common, GpuFamily, RenderPrep, TILECTL_DISABLE_CLUSTERING,
    };
    use super::super::v27_2_tiling::{compute_tiling_params, effective_clusters};

    #[test]
    fn attachments_respect_39bit_ias_and_cacheline_alignment() {
        // Covers partial start + end cachelines (0x100007f, len 2 -> 0x1000000, 2 lines).
        let att = encode_attachments(&[(0x100_007f, 2)], 39).unwrap();
        assert_eq!(att.count, 1);
        assert_eq!(u64::from_le_bytes(att.bytes[0..8].try_into().unwrap()), 0x100_0000);
        assert_eq!(u32::from_le_bytes(att.bytes[8..12].try_into().unwrap()), 2);
        assert_eq!(&att.bytes[12..16], &[0x18, 0, 1, 0]);

        // Range crossing 39-bit IAS limit is rejected on Tier 3 (but accepted on 42-bit).
        assert_eq!(
            encode_attachments(&[((1u64 << 39) - 128, 129)], 39),
            Err(EncodeError::InvalidInput)
        );
        assert!(encode_attachments(&[((1u64 << 39) - 128, 129)], 42).is_ok());
        assert_eq!(
            encode_attachments(&[(0x1000, 128); MAX_ATTACHMENTS + 1], 39),
            Err(EncodeError::InvalidInput)
        );
    }

    #[test]
    fn translate_compute_validates_samplers_and_encodes_g14g() {
        let q = QueueInfo {
            queue: 0xfa00_1000,
            stamp: 0xfa00_2000,
            fw_stamp: 0xfa00_3000,
            slot: 2,
        };
        let mut u = V27_2UapiCompute {
            cdm_ctrl_stream_base: 0x2000_0000,
            cdm_ctrl_stream_end: 0x2000_0040,
            compute_flags: UAPI_COMPUTE_NO_QUERY_ACCESS,
            sampler_heap: 0x3000_0000,
            sampler_count: 8,
            usc_base: 0x10_0000_0000,
            preempt_va: 0x4000_0000,
            preempt1_size: 0x10000,
            helper: HelperProgram::default(),
            user_timestamps: [0, 0],
        };
        let cmd_desc = translate_compute(
            &u,
            0xfa01_0000,
            0xfa02_0000,
            0xfa03_0000,
            0xfa04_0000,
            &q,
            0xfa05_0000,
            3,
            99,
            0x200,
        )
        .unwrap();
        let mut cmd = [0u8; 0x400];
        let mut stream = [0u8; 0x400];
        assert!(abi::encode_compute(&abi::COMPUTE_G14G, &mut cmd, &mut stream, &cmd_desc));
        assert_eq!(
            u32::from_le_bytes(cmd[abi::COMPUTE_SAMPLER_MAX..abi::COMPUTE_SAMPLER_MAX + 4].try_into().unwrap()),
            9
        );

        // Reject non-zero count with null heap or count > 1024.
        u.sampler_heap = 0;
        assert!(translate_compute(&u, 0, 0, 0, 0, &q, 0, 0, 0, 0).is_err());
        u.sampler_heap = 0x3000_0000;
        u.sampler_count = MAX_SAMPLER_COUNT + 1;
        assert!(translate_compute(&u, 0, 0, 0, 0, &q, 0, 0, 0, 0).is_err());
    }

    #[test]
    fn end_to_end_uapi_render_to_vertex_and_fragment_wire() {
        let u = V27_2UapiRender {
            vdm_ctrl_stream_base: 0x1000_0000,
            render_flags: UAPI_RENDER_PROCESS_EMPTY_TILES | UAPI_RENDER_DBIAS_IS_INT,
            width_px: 1280,
            height_px: 720,
            layers: 1,
            samples: 1,
            sample_size_bytes: 4,
            utile_width_px: 32,
            utile_height_px: 32,
            isp_bgobjvals: 0x55, // bits 31:8 == 0 -> defaults to 0x355
            sampler_heap: 0x2000_0000,
            sampler_count: 3,
            ..Default::default()
        };
        let (render, tiling_in) = translate_render(&u).unwrap();
        assert_eq!(render.stencil_clear, 0x355);
        assert_eq!(render.flags, RENDER_FLAG_PROCESS_EMPTY_TILES | RENDER_FLAG_DBIAS_IS_INT);

        let clusters = effective_clusters(2, tiling_in.flags, true);
        let tiling = compute_tiling_params(&tiling_in, clusters, GpuFamily::G14).unwrap();
        let scratch = SceneScratchLayout::compute(&tiling, clusters as usize, [0x1000; 3], None)
            .unwrap();
        let scene = scratch.build_scene_refs(
            1, 0xfa00_1000, 0xfa00_2000, 0xfa00_3000, 0xfa00_4000, 0xfa00_5000, 0xfa00_6000,
            0xfa01_0000, 0, 0,
        );
        let att = encode_attachments(&[(0x1000_0000, 0x4000)], 39).unwrap();
        let prep = RenderPrep {
            scene,
            tile: tiling.tile,
            scene27_va: 0xfa02_0000,
            control_word_va: None,
            info_va: 0xfa03_0000,
            aux_fb_va: 0xfa04_0000,
            usc_base: 0x10_0000_0000,
            family: GpuFamily::G14,
            layout: &abi::RENDER_G14G,
            tiling_control: TILECTL_DISABLE_CLUSTERING,
            core_masks: [0xff, 0],
        };
        let common = Common {
            cmd_va: 0xfa10_0000,
            stream_va: 0xfa11_0000,
            tracking: 0xfa12_0000,
            timestamps: 0xfa13_0000,
            context: 1,
            sequence: 7,
            stamp_value: 0x100,
        };
        let q = QueueInfo {
            queue: 0xfa20_0000,
            stamp: 0xfa21_0000,
            fw_stamp: 0xfa22_0000,
            slot: 4,
        };
        let mut cmd = [0u8; 0x1000];
        let mut stream = [0u8; abi::FRAGMENT_STREAM_BYTES];
        encode_vertex(&mut cmd, &mut stream, &common, &q, 0xfa30_0000, &render, &prep, 0x200, 5, [0, 0], &att).unwrap();
        cmd.fill(0);
        stream.fill(0);
        encode_fragment(&mut cmd, &mut stream, &common, &q, 0xfa40_0000, &render, &prep, [0, 0], &att).unwrap();
        // Verify end-to-end PR #6136 statistics +8 and PR #6079 sampler_max = 4.
        assert_eq!(u64::from_le_bytes(stream[0x1c..0x24].try_into().unwrap()), 0xfa40_0008);
        assert_eq!(u32::from_le_bytes(cmd[0x8c8..0x8cc].try_into().unwrap()), 4);
        assert_eq!(u32::from_le_bytes(cmd[0x3fc..0x400].try_into().unwrap()), 0x355);
    }

    #[test]
    fn map_render_flags_translates_aurora_uapi_bits_without_aliasing() {
        assert_eq!(map_render_flags(0, false), Ok(0));
        assert_eq!(
            map_render_flags(UAPI_RENDER_PROCESS_EMPTY_TILES, false),
            Ok(RENDER_FLAG_PROCESS_EMPTY_TILES)
        );
        assert_eq!(
            map_render_flags(UAPI_RENDER_DBIAS_IS_INT, false),
            Ok(RENDER_FLAG_DBIAS_IS_INT)
        );
        assert_eq!(
            map_render_flags(UAPI_RENDER_NO_VERTEX_CLUSTERING, false),
            Ok(RENDER_FLAG_NO_VERTEX_CLUSTERING)
        );
        // FEW_PRIMITIVES and MESH_OUTPUT are accepted UAPI flags that do not set tiling bits.
        assert_eq!(map_render_flags(UAPI_RENDER_FEW_PRIMITIVES | UAPI_RENDER_MESH_OUTPUT, false), Ok(0));
        // VERTEX_SCRATCH requires a vertex helper binary.
        assert_eq!(map_render_flags(UAPI_RENDER_VERTEX_SCRATCH, false), Err(EncodeError::InvalidInput));
        assert_eq!(
            map_render_flags(UAPI_RENDER_VERTEX_SCRATCH, true),
            Ok(RENDER_FLAG_VERTEX_SCRATCH)
        );
        // Combined Mesa render flags translate cleanly and pass compute_tiling_params.
        let combined = map_render_flags(
            UAPI_RENDER_PROCESS_EMPTY_TILES
                | UAPI_RENDER_DBIAS_IS_INT
                | UAPI_RENDER_NO_VERTEX_CLUSTERING
                | UAPI_RENDER_FEW_PRIMITIVES,
            false,
        )
        .unwrap();
        assert_eq!(
            combined,
            RENDER_FLAG_PROCESS_EMPTY_TILES
                | RENDER_FLAG_DBIAS_IS_INT
                | RENDER_FLAG_NO_VERTEX_CLUSTERING
        );
        // Unknown UAPI bits are rejected.
        assert_eq!(map_render_flags(1 << 31, false), Err(EncodeError::InvalidInput));
    }
}
