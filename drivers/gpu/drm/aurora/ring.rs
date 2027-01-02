// SPDX-License-Identifier: GPL-2.0-only

//! TOCTOU-safe single-copy shared-memory submission ring reader and
//! zero-dead-byte TLV command packet validator/decoder.
//!
//! Security invariant:
//! Userspace has RW access to the submission ring. Every packet is copied ONCE
//! out of shared memory into a private kernel buffer before ANY header, size,
//! VA, or TLV field is validated or consumed by the hardware encoder.

use kernel::prelude::*;
use kernel::uapi;

use crate::resources::{
    ComputePlan, ComputeStorage, M5Policy, RenderDemand, RenderPlan, RenderProgram,
};
use crate::rt;

pub(crate) const MAX_PKT_BYTES: u32 = uapi::DRM_AURORA_MAX_PKT_BYTES;
pub(crate) const MAX_SAMPLER_COUNT: u32 = 0x10000;
const SAMPLER_BYTES: u64 = 8;
/// Units of a ZLS layer stride: bits 31:14 count them, minus one.
const ZLS_PAGE_BYTES: u64 = 0x4000;
const ZLS_LINE_BYTES: u64 = 0x80;

/// Checks that `QUEUE_CREATE.usc_exec_base` places its 4 GiB USC shader execution window
/// `[base, base + 2^32)` strictly within `[spec.vm_start, spec.vm_end)`.
#[inline]
pub(crate) const fn valid_usc_exec_base(spec: &crate::chip::ChipSpec, base: u64) -> bool {
    if base < spec.vm_start {
        return false;
    }
    match base.checked_add(1u64 << 32) {
        Some(end) => end <= spec.vm_end,
        None => false,
    }
}

const PROCESS_EMPTY_TILES: u32 =
    uapi::drm_aurora_render_flags_DRM_AURORA_RENDER_PROCESS_EMPTY_TILES;
const DBIAS_IS_INT: u32 = uapi::drm_aurora_render_flags_DRM_AURORA_RENDER_DBIAS_IS_INT;
const FEW_PRIMITIVES: u32 = uapi::drm_aurora_render_flags_DRM_AURORA_RENDER_FEW_PRIMITIVES;
const SHADER_WRITES: u32 = uapi::drm_aurora_render_flags_DRM_AURORA_RENDER_SHADER_WRITES;
const VERTEX_SCRATCH: u32 = uapi::drm_aurora_render_flags_DRM_AURORA_RENDER_VERTEX_SCRATCH;
const NO_VERTEX_CLUSTERING: u32 =
    uapi::drm_aurora_render_flags_DRM_AURORA_RENDER_NO_VERTEX_CLUSTERING;
const WHOLE_ATTACHMENTS: u32 = uapi::drm_aurora_render_flags_DRM_AURORA_RENDER_WHOLE_ATTACHMENTS;
const MESH_OUTPUT: u32 = uapi::drm_aurora_render_flags_DRM_AURORA_RENDER_MESH_OUTPUT;
const SPLIT_EMPTY_TILES: u32 = uapi::drm_aurora_render_flags_DRM_AURORA_RENDER_SPLIT_EMPTY_TILES;
/// Render flags every tier takes before capability checks (stock g16/command.rs:573-592,
/// g17/command.rs:65-72).
const BASE_RENDER_FLAGS: u32 = PROCESS_EMPTY_TILES | DBIAS_IS_INT | FEW_PRIMITIVES;
/// Render flags every SKSM tier takes.
const RENDER_FLAGS: u32 = BASE_RENDER_FLAGS | MESH_OUTPUT | SPLIT_EMPTY_TILES;
/// Render flags only the HAL300 command set takes (stock g17/command.rs:69, 842-849).
const M5_RENDER_FLAGS: u32 = SHADER_WRITES | WHOLE_ATTACHMENTS;

const AS_BUILD: u32 = uapi::drm_aurora_compute_flags_DRM_AURORA_COMPUTE_AS_BUILD;
/// Every tier takes it (stock g16/command.rs:687 and 1413, g17/command.rs:999-1013).
const NO_QUERY_ACCESS: u32 = uapi::drm_aurora_compute_flags_DRM_AURORA_COMPUTE_NO_QUERY_ACCESS;
/// Compute flags of the HAL300 command set, which has no AS-build flag (stock
/// g17/command.rs:999-1013).
const M5_COMPUTE_FLAGS: u32 = uapi::drm_aurora_compute_flags_DRM_AURORA_COMPUTE_USES_MATRIX
    | uapi::drm_aurora_compute_flags_DRM_AURORA_COMPUTE_VISIBLE_COMPLETION
    | NO_QUERY_ACCESS;

pub(crate) const COST_AUTO: u32 = uapi::drm_aurora_compute_flags_DRM_AURORA_COMPUTE_COST_AUTO;
pub(crate) const COST_LIGHT: u32 = uapi::drm_aurora_compute_flags_DRM_AURORA_COMPUTE_COST_LIGHT;
pub(crate) const COST_HEAVY: u32 = uapi::drm_aurora_compute_flags_DRM_AURORA_COMPUTE_COST_HEAVY;
pub(crate) const COST_MASK: u32 = COST_AUTO | COST_LIGHT | COST_HEAVY;

const HDR_SIZE: usize = core::mem::size_of::<uapi::drm_aurora_pkt_hdr>();
const SUB_SIZE: usize = core::mem::size_of::<uapi::drm_aurora_sub_hdr>();
const RENDER_SIZE: usize = core::mem::size_of::<uapi::drm_aurora_pkt_render>();
static_assert!(RENDER_SIZE == 256);
static_assert!(core::mem::offset_of!(uapi::drm_aurora_pkt_render, bg) == 176);
const COMPUTE_SIZE: usize = core::mem::size_of::<uapi::drm_aurora_pkt_compute>();
static_assert!(COMPUTE_SIZE == 56);
const PROGRAM_SIZE: usize = core::mem::size_of::<uapi::drm_aurora_compute_program>();
/// Most compute programs one packet can carry within [`MAX_PKT_BYTES`].
pub(crate) const MAX_COMPUTE_PROGRAMS: usize =
    (MAX_PKT_BYTES as usize - HDR_SIZE - COMPUTE_SIZE - SUB_SIZE) / PROGRAM_SIZE;
const RENDER_PROGRAM_SIZE: usize = core::mem::size_of::<uapi::drm_aurora_render_program>();
/// Most render programs one packet can carry within [`MAX_PKT_BYTES`].
/// A render's fragment attachments at most (stock `MAX_ATTACHMENTS`, g17/command.rs:39).
pub(crate) const MAX_ATTACHMENTS: usize = uapi::DRM_AURORA_MAX_ATTACHMENTS as usize;
const ATTACHMENT_SIZE: usize = core::mem::size_of::<uapi::drm_aurora_attachment>();
pub(crate) const MAX_RENDER_PROGRAMS: usize =
    (MAX_PKT_BYTES as usize - HDR_SIZE - RENDER_SIZE - SUB_SIZE) / RENDER_PROGRAM_SIZE;
const RENDER_PROGRAM_V2_SIZE: usize = core::mem::size_of::<uapi::drm_aurora_render_program_v2>();
/// Most version-2 render programs one packet can carry within [`MAX_PKT_BYTES`].
pub(crate) const MAX_RENDER_PROGRAMS_V2: usize =
    (MAX_PKT_BYTES as usize - HDR_SIZE - RENDER_SIZE - SUB_SIZE) / RENDER_PROGRAM_V2_SIZE;
const G18_COMPUTE_RESOURCES_SIZE: usize =
    core::mem::size_of::<uapi::drm_aurora_g18_compute_resources>();
const G18_RENDER_RESOURCES_SIZE: usize =
    core::mem::size_of::<uapi::drm_aurora_g18_render_resources>();

const _: () = {
    /* Every packet fits the smallest ring a queue can have. */
    assert!(MAX_PKT_BYTES <= crate::chip::MIN_RING_BYTES);
    assert!(HDR_SIZE == 8);
    assert!(SUB_SIZE == 8);
    assert!(RENDER_SIZE % 8 == 0);
    assert!(COMPUTE_SIZE % 8 == 0);
    assert!(PROGRAM_SIZE % 8 == 0);
    assert!(MAX_COMPUTE_PROGRAMS >= 1 && MAX_COMPUTE_PROGRAMS <= u16::MAX as usize);
    assert!(RENDER_PROGRAM_SIZE % 8 == 0);
    assert!(MAX_RENDER_PROGRAMS >= 1 && MAX_RENDER_PROGRAMS <= u16::MAX as usize);
    assert!(RENDER_PROGRAM_V2_SIZE == RENDER_PROGRAM_SIZE + 8);
    assert!(MAX_RENDER_PROGRAMS_V2 >= 1 && MAX_RENDER_PROGRAMS_V2 <= u16::MAX as usize);
    assert!(ATTACHMENT_SIZE == 24);
    assert!(G18_COMPUTE_RESOURCES_SIZE == 64);
    assert!(G18_RENDER_RESOURCES_SIZE == 80);
};

/// What a render or compute packet may ask of the chip (stock `g17/command.rs:850-880` and
/// `1012-1020` for SKSM, `g16/command.rs:1260-1290` and `1413-1421` for Classic).
#[derive(Clone, Copy)]
pub(crate) struct RenderLimits {
    /// Tile buffer bytes a utile may use: sample size x utile area x samples.
    pub(crate) max_tile_buffer: u32,
    /// Legal user GPU virtual address range `[vm_start, vm_end)` for this chip's UAT width.
    pub(crate) vm_start: u64,
    pub(crate) vm_end: u64,
    /// 8 samples per pixel (M5).
    pub(crate) samples8: bool,
    /// Classic: the ISP scissor base is 4-byte aligned, `ppp_ctrl`, `zls_ctrl` and
    /// `isp_zls_pixels` carry only the bits stock passes, a compute stream spans at most
    /// 2 GiB, and vertex scratch requires Tier 3 helper support.
    pub(crate) classic: bool,
    /// Only Tier 3 wires helper programs into the firmware command.
    pub(crate) scratch_va: Option<(u64, u64)>,
    /// Classic G15/G16 depth-only ZLS control bit 0 (`DRM_AURORA_FEAT_ZLS_DEPTH_ONLY`).
    pub(crate) zls_depth_only: bool,
    /// HAL400: a depth or stencil layer stride with bit 0 clear counts 128-byte lines.
    pub(crate) zls_line_stride: bool,
    /// The render flags the tier takes.
    pub(crate) render_flags: u32,
    /// The compute flags the tier takes.
    pub(crate) compute_flags: u32,
    /// Render packets take `DRM_AURORA_SUB_ATTACHMENTS` (`DRM_AURORA_FEAT_RENDER_ATTACHMENTS`):
    /// M5 orders overlapping passes and Classic forwards the ranges to firmware.
    pub(crate) attachments: bool,
    /// G17P HAL200 compute packets take `DRM_AURORA_SUB_ATTACHMENTS` for the hardware MCache
    /// write table (`DRM_AURORA_FEAT_COMPUTE_ATTACHMENTS`, up to 16 ranges).
    pub(crate) compute_attachments: bool,
    /// Render packets count back to an exact render (`DRM_AURORA_FEAT_EXACT_RENDER_PRIOR`). The
    /// kernel may wait for later renders too. From HAL300 on, one render pair takes 0 and 1 only.
    pub(crate) render_prior: bool,
    /// The command set compute packets' `DRM_AURORA_SUB_RAY_QUERY` is checked for
    /// (`DRM_AURORA_FEAT_COMPUTE_RAY_QUERY`); [`rt::Tier::None`] refuses it.
    pub(crate) ray: rt::Tier,
    /// Render packets take `DRM_AURORA_SUB_RAY_QUERY` (`DRM_AURORA_FEAT_RENDER_RAY_QUERY`, or
    /// `DRM_AURORA_FEAT_RAY_QUERY_RESOURCES` beside their resource list).
    pub(crate) render_ray: bool,
    /// HAL400 compute packets take `DRM_AURORA_SUB_G18_COMPUTE_RESOURCES` sized for this
    /// live shader-core count and SMA directory lane span; 0 on non-HAL400 chips.
    pub(crate) g18_compute_uscs: u32,
    pub(crate) g18_compute_dir_lanes: u32,
    /// HAL400 compute packets may bring ray-query scratch
    /// (`DRM_AURORA_FEAT_G18_COMPUTE_RAY_QUERY`, [`g18_ray_query`]).
    pub(crate) g18_ray_query: bool,
}

impl RenderLimits {
    /// The limits of `spec`'s tier, as stock's: Classic g16/command.rs:550-592 and 687-692
    /// (no vertex clustering flag from generation 16, AS builds from generation 15, which every
    /// Classic GPU here is), HAL200 and HAL300 g17/command.rs:842-849 and 999-1013.
    pub(crate) fn of(spec: &crate::chip::ChipSpec) -> Self {
        let (render_flags, compute_flags) = match spec.cmd_abi {
            crate::chip::CmdAbi::Classic => {
                let clustering = if spec.has_flag(crate::chip::CHIP_F_NO_VERTEX_CLUSTERING) {
                    NO_VERTEX_CLUSTERING
                } else {
                    0
                };
                /* Unify Classic mesh-output admission with advertised max_mesh_workgroups
                 * (linux#5972; g16/hw.rs `supports_mesh_output()`). RT AS builds start at gen 15. */
                let mesh = if spec.gpu_gen >= 15 && spec.max_mesh_workgroups != 0 {
                    MESH_OUTPUT
                } else {
                    0
                };
                let as_build = if spec.gpu_gen >= 15 { AS_BUILD } else { 0 };
                let visible = if spec.compute_visible_completion() {
                    uapi::drm_aurora_compute_flags_DRM_AURORA_COMPUTE_VISIBLE_COMPLETION
                } else {
                    0
                };
                /* Tier 3 has its own render encoder, which doesn't know SPLIT_EMPTY_TILES. */
                let tier = if spec.is_tier3() { VERTEX_SCRATCH } else { SPLIT_EMPTY_TILES };
                (
                    BASE_RENDER_FLAGS | mesh | clustering | tier,
                    as_build | NO_QUERY_ACCESS | visible,
                )
            }
            crate::chip::CmdAbi::SksmHal300 | crate::chip::CmdAbi::SksmHal400 => {
                let hints = if spec.compute_placement() {
                    COST_MASK
                } else {
                    0
                };
                (RENDER_FLAGS | M5_RENDER_FLAGS, M5_COMPUTE_FLAGS | hints)
            }
            crate::chip::CmdAbi::SksmHal200 => (RENDER_FLAGS, AS_BUILD | NO_QUERY_ACCESS),
        };
        Self {
            max_tile_buffer: spec.max_tile_buffer_bytes,
            vm_start: spec.vm_start,
            vm_end: spec.vm_end,
            samples8: spec.has_flag(crate::chip::CHIP_F_SAMPLES8),
            classic: spec.cmd_abi == crate::chip::CmdAbi::Classic,
            scratch_va: spec.is_tier3().then_some((spec.vm_start, spec.vm_end)),
            zls_depth_only: spec.supports_zls_depth_only(),
            zls_line_stride: spec.is_hal400(),
            render_flags,
            compute_flags,
            attachments: spec.has_flag(crate::chip::CHIP_F_RENDER_ATTACHMENTS),
            compute_attachments: spec.has_flag(crate::chip::CHIP_F_COMPUTE_MCACHE),
            render_prior: spec.m5.is_none() || spec.render_pairs() > 1,
            ray: rt_tier(spec),
            render_ray: render_ray(spec),
            g18_compute_uscs: if spec.is_hal400() {
                spec.m5.map_or(0, |b| b.gpu_cores)
            } else {
                0
            },
            g18_compute_dir_lanes: if spec.is_hal400() {
                spec.m5.map_or(0, |b| b.gpu_cores)
            } else {
                0
            },
            g18_ray_query: g18_ray_query(spec, g18_ray_query_param()),
        }
    }

    pub(crate) fn for_queue(spec: &crate::chip::ChipSpec, pairs: usize) -> Self {
        let mut limits = Self::of(spec);
        if spec.cmd_abi == crate::chip::CmdAbi::SksmHal200 {
            /* Without a second pair nothing tracks a HAL200 render's attachment ranges. */
            limits.attachments &= pairs > 1;
        }
        limits
    }

    pub(crate) fn for_queue_uscs(
        spec: &crate::chip::ChipSpec,
        pairs: usize,
        uscs: u32,
        dir_lanes: u32,
    ) -> Self {
        let mut limits = Self::for_queue(spec, pairs);
        if spec.is_hal400() {
            limits.g18_compute_uscs = uscs;
            limits.g18_compute_dir_lanes = dir_lanes;
        }
        limits
    }

    /// Render packets take `DRM_AURORA_RENDER_SPLIT_EMPTY_TILES`
    /// (`DRM_AURORA_FEAT_SPLIT_EMPTY_TILES`).
    pub(crate) fn takes_split_empty_tiles(&self) -> bool {
        self.render_flags & SPLIT_EMPTY_TILES != 0
    }

    #[inline]
    const fn va_in_user_range(&self, va: u64) -> bool {
        va >= self.vm_start && va < self.vm_end
    }

    #[inline]
    const fn opt_va_in_user_range(&self, va: u64) -> bool {
        va == 0 || self.va_in_user_range(va)
    }

    /// Whether every layer of a depth, stencil or compression metadata surface starts in the user
    /// range. The registers take `base` and `stride` as they are, so a zero `base` is stepped too.
    /// A stride counts 16 KiB pages with bit 0 set. With it clear, it counts 128-byte lines if
    /// `lines`; elsewhere nothing sends that form for an array, and it is bounded as pages.
    /// The last layer's size isn't known here, but the gap from `vm_end` to TTB1 (64 GiB or more)
    /// is larger than any layer.
    #[inline]
    const fn zls_ok(&self, base: u64, stride: u32, layers: u16, lines: bool) -> bool {
        let unit = if lines && stride & 1 == 0 {
            ZLS_LINE_BYTES
        } else {
            ZLS_PAGE_BYTES
        };
        /* At most 2^32 * 2^16. */
        let span = ((stride >> 14) as u64 + 1) * unit * (layers.saturating_sub(1) as u64);
        if stride & 0x3ffe != 0 || !self.opt_va_in_user_range(base) {
            return false;
        }
        match base.checked_add(span) {
            Some(last) => last < self.vm_end,
            None => false,
        }
    }

    #[inline]
    const fn sampler_ok(&self, heap: u64, count: u32) -> bool {
        if (heap == 0) != (count == 0) {
            return false;
        }
        if count == 0 {
            return true;
        }
        if !self.va_in_user_range(heap) {
            return false;
        }
        match heap.checked_add((count as u64) * SAMPLER_BYTES) {
            Some(end) => end <= self.vm_end,
            None => false,
        }
    }

    #[inline]
    fn check_ray_tables(&self, t: &rt::Tables) -> Result {
        if !t.enabled() {
            return Ok(());
        }
        let end = t.pool.checked_add(t.pool_bytes).ok_or(EINVAL)?;
        if t.pool < self.vm_start || end > self.vm_end {
            return Err(EINVAL);
        }
        let code = t.default_program & 0x0000_ffff_ffff_ffff;
        if code != 0 && !self.va_in_user_range(code) {
            return Err(EINVAL);
        }
        Ok(())
    }

    fn check(&self, r: &uapi::drm_aurora_pkt_render) -> Result {
        let samples_ok = matches!(r.samples, 1 | 2 | 4) || (self.samples8 && r.samples == 8);
        let utile_ok = matches!(
            (r.utile_width_px, r.utile_height_px),
            (16, 16) | (32, 16) | (32, 32)
        );
        let tile_buffer = u64::from(r.sample_size_bytes)
            * u64::from(r.utile_width_px)
            * u64::from(r.utile_height_px)
            * u64::from(r.samples);
        /* G18G (HAL400) admits 128 KiB single-sample utiles and 96 KiB 2x/4x MSAA utiles. */
        let max_tile_buffer = if r.samples > 1 {
            self.max_tile_buffer.min(98304)
        } else {
            self.max_tile_buffer
        };
        let scissor_align = if self.classic { 3 } else { 7 };
        let oclqry_align = if self.classic && self.scratch_va.is_none() {
            15
        } else {
            7
        };
        let vdm_compact_bad = self.scratch_va.is_none()
            && crate::cmd::try_compact_va(r.vdm_ctrl_stream_base).is_none();
        if !samples_ok
            || !utile_ok
            || r.layers == 0
            || tile_buffer > u64::from(max_tile_buffer)
            || r.vdm_ctrl_stream_base == 0
            || r.vdm_ctrl_stream_base & 3 != 0
            || !self.va_in_user_range(r.vdm_ctrl_stream_base)
            || vdm_compact_bad
            || r.isp_scissor_base == 0
            || r.isp_scissor_base & scissor_align != 0
            || !self.va_in_user_range(r.isp_scissor_base)
            || r.isp_dbias_base & scissor_align != 0
            || !self.opt_va_in_user_range(r.isp_dbias_base)
            || r.isp_oclqry_base & oclqry_align != 0
            || !self.opt_va_in_user_range(r.isp_oclqry_base)
            || !self.zls_ok(r.depth_base, r.depth_stride_bytes, r.layers, self.zls_line_stride)
            || !self.zls_ok(r.depth_comp_base, r.depth_comp_stride_bytes, r.layers, true)
            || !self.zls_ok(r.stencil_base, r.stencil_stride_bytes, r.layers, self.zls_line_stride)
            || !self.zls_ok(r.stencil_comp_base, r.stencil_comp_stride_bytes, r.layers, true)
            || !self.sampler_ok(r.sampler_heap, r.sampler_count)
        {
            return Err(EINVAL);
        }
        if self.classic {
            const DEPTH_ONLY: u64 = 1;
            const DEPTH_TRANSFER: u64 = (1 << 15) | (1 << 19);
            let z = r.zls_ctrl;
            let bit = |n: u32| (z >> n) & 1;
            if r.ppp_ctrl & !0x203 != 0
                || z & !(0x0000_0000_060c_c1fe | DEPTH_ONLY) != 0
                || (z & DEPTH_ONLY != 0
                    && (!self.zls_depth_only
                        || r.samples != 1
                        || r.sample_size_bytes != 0
                        || r.depth_base == 0
                        || r.stencil_base != 0
                        || z & DEPTH_TRANSFER == 0))
                || r.isp_zls_pixels & 0xc000_0000 != 0
                || !matches!((z >> 25) & 3, 0 | 2)
                || bit(1) != bit(5)
                || bit(2) != bit(6)
                || bit(3) != bit(7)
                || bit(4) != bit(8)
            {
                return Err(EINVAL);
            }
        }
        Ok(())
    }

    /// A compute stream is a 4-byte aligned range, as stock checks it.
    ///
    /// Classic G15/G16 and SKSM encoders pass `end - 4` to firmware and require `end > base`.
    /// Tier 3 (`scratch_va.is_some()`) passes `cdm_ctrl_stream_end` directly without subtracting
    /// 4 (matching `drm/asahi/queue/compute.rs`), so a 0-dispatch AGX1/AGX2 stream whose
    /// `CDM_STREAM_TERMINATE` sits at `base` validly has `end == base`.
    fn check_compute(&self, c: &uapi::drm_aurora_pkt_compute) -> Result {
        let (base, end) = (c.cdm_ctrl_stream_base, c.cdm_ctrl_stream_end);
        let empty_bad = if self.scratch_va.is_some() {
            end < base
        } else {
            end <= base
        };
        if base == 0
            || base & 3 != 0
            || end & 3 != 0
            || empty_bad
            || !self.va_in_user_range(base)
            || end > self.vm_end
            || (self.classic && end - base > 1 << 31)
            || !self.sampler_ok(c.sampler_heap, c.sampler_count)
        {
            return Err(EINVAL);
        }
        Ok(())
    }
}

#[cfg(CONFIG_KUNIT = "y")]
impl RenderLimits {
    /// An M5-like chip, for tests.
    pub(crate) const KUNIT: Self = Self {
        max_tile_buffer: 65536,
        vm_start: crate::chip::VM_START_DEFAULT,
        vm_end: crate::chip::VM_END_42BIT,
        samples8: true,
        classic: false,
        scratch_va: None,
        zls_depth_only: false,
        zls_line_stride: false,
        render_flags: RENDER_FLAGS | M5_RENDER_FLAGS,
        compute_flags: M5_COMPUTE_FLAGS | COST_MASK,
        attachments: true,
        compute_attachments: false,
        render_prior: true,
        ray: rt::Tier::None,
        render_ray: false,
        g18_compute_uscs: 0,
        g18_compute_dir_lanes: 0,
        g18_ray_query: false,
    };
}

/// The `g18_ray_query` module parameter, set only while the module loads.
pub(crate) fn g18_ray_query_param() -> bool {
    crate::module_parameters::g18_ray_query.value() == 1
}

/// Whether `spec` is a HAL400 chip whose compute packets may bring ray-query scratch. The driver
/// side isn't conformant yet, so it takes `param`, the `g18_ray_query` module parameter.
pub(crate) fn g18_ray_query(spec: &crate::chip::ChipSpec, param: bool) -> bool {
    param && spec.is_hal400() && rt_tier(spec) != rt::Tier::None
}

/// The command set `spec`'s compute ray queries are checked and encoded for: stock runs ray
/// traversal on every tier here (`Variant::ray_traversal`, g17/fw/variant.rs:84-85, 180, 224;
/// g16/params.rs:97-104 from generation 15, g16/command.rs:687-714 refusing it before).
pub(crate) fn rt_tier(spec: &crate::chip::ChipSpec) -> rt::Tier {
    spec.rt_tier
}

/// Whether `spec`'s renders take ray-query stages: where their queue reserves the scratch
/// ([`render_scs_reserved`]) or their resource list sizes it ([`rt::Tier::Gen1Resources`], and the
/// T8142 of [`rt::Tier::M5`], the only one of that tier whose render registers were verified).
pub(crate) fn render_ray(spec: &crate::chip::ChipSpec) -> bool {
    match rt_tier(spec) {
        rt::Tier::Gen1Resources => true,
        rt::Tier::M5 => spec.chip_id == 0x8142,
        _ => render_scs_reserved(spec),
    }
}

/// Whether `spec`'s queues reserve their renders' ray-query scratch at creation
/// (`render_scs_layout`): stock's `RENDER_RAY_QUERY` (HAL200, g17/fw/variant.rs:182; Classic where
/// the chip takes render scratch, g16/hw.rs `supports_render_scs`: the T6030 and T8132, 303, 495,
/// every Classic GPU here). HAL300 pools are planned from each render's resource list instead.
pub(crate) fn render_scs_reserved(spec: &crate::chip::ChipSpec) -> bool {
    match rt_tier(spec) {
        rt::Tier::G17p => true,
        rt::Tier::Classic => spec.classic_layout().supports_render_scs,
        rt::Tier::M5 | rt::Tier::Gen1Resources | rt::Tier::None => false,
    }
}

/// The ray-query `feat_compat` bits of `spec`: compute wherever the tier encodes ray state, as
/// stock runs ray traversal on every firmware here (`Variant::ray_traversal`,
/// g16/params.rs:97-104), and renders where their queue reserves the scratch (stock's
/// `RENDER_RAY_QUERY`) or their resource list sizes it (stock's `RAY_QUERY_RESOURCES`,
/// g17/mod.rs:3583-3587), which takes `resource_lists`, the device's planner.
pub(crate) fn ray_query_features(spec: &crate::chip::ChipSpec, resource_lists: bool) -> u64 {
    if rt_tier(spec) == rt::Tier::None {
        return 0;
    }
    let render = if render_scs_reserved(spec) {
        uapi::drm_aurora_feat_compat_flags_DRM_AURORA_FEAT_RENDER_RAY_QUERY
    } else if render_ray(spec) && resource_lists {
        uapi::drm_aurora_feat_compat_flags_DRM_AURORA_FEAT_RAY_QUERY_RESOURCES
    } else {
        0
    };
    u64::from(uapi::drm_aurora_feat_compat_flags_DRM_AURORA_FEAT_COMPUTE_RAY_QUERY)
        | u64::from(render)
}

/// What a queue can plan from a compute or render packet's `DRM_AURORA_SUB_RESOURCES`: the
/// device policy and the queue's firmware priority class. `None` refuses the sub-block.
#[derive(Clone, Copy)]
pub(crate) struct PlanResources<'a> {
    pub(crate) policy: &'a M5Policy,
    pub(crate) priority: u8,
    /// Render packets may carry the sub-block too (`DRM_AURORA_FEAT_RENDER_RESOURCES`).
    pub(crate) render: bool,
    /// Render packets may carry a version-2 list instead
    /// (`DRM_AURORA_FEAT_RENDER_RESOURCES_V2`).
    pub(crate) render_v2: bool,
}

/// A render's `DRM_AURORA_SUB_ATTACHMENTS`: the `[start, end)` ranges its tile stores may write.
#[derive(Clone, Copy)]
pub(crate) struct Attachments {
    pub(crate) ranges: [(u64, u64); MAX_ATTACHMENTS],
    pub(crate) count: usize,
}

/// Most additional end-timestamp copy VAs one packet can carry in
/// `DRM_AURORA_SUB_END_TIMESTAMP_COPIES`.
pub(crate) const MAX_TIMESTAMP_COPIES: usize = uapi::DRM_AURORA_MAX_TIMESTAMP_COPIES as usize;

/// Additional end-timestamp copy VAs decoded from one packet's
/// `DRM_AURORA_SUB_END_TIMESTAMP_COPIES`, kept out of [`DecodedCmd`] so per-command rings and
/// deferred queues do not grow past 1 KiB.
#[derive(Clone)]
pub(crate) struct TimestampCopies {
    pub(crate) count: u8,
    pub(crate) vas: [u64; MAX_TIMESTAMP_COPIES],
}

impl TimestampCopies {
    pub(crate) const fn new() -> Self {
        Self {
            count: 0,
            vas: [0; MAX_TIMESTAMP_COPIES],
        }
    }
}

#[derive(Clone)]
pub(crate) struct DecodedCmd {
    pub(crate) pkt_type: u16,
    pub(crate) flags: u16,
    pub(crate) end_cons: u32,
    pub(crate) render: uapi::drm_aurora_pkt_render,
    pub(crate) compute: uapi::drm_aurora_pkt_compute,
    /// Compute uses slot zero. A render uses vertex then fragment.
    pub(crate) helpers: [crate::v27_2_render::HelperProgram; 2],
    pub(crate) has_timestamps: bool,
    pub(crate) timestamps: uapi::drm_aurora_sub_timestamps,
    pub(crate) has_resources: bool,
    /// Set with `has_resources` on a compute packet: the folded plan of the listed compute
    /// programs.
    pub(crate) compute_plan: ComputePlan,
    /// Set with `has_resources` on a render packet: the plan of the listed render programs.
    pub(crate) render_plan: RenderPlan,
    /// A render's attachments; empty without the sub-block.
    pub(crate) attachments: Attachments,
    /// The packet carried `DRM_AURORA_SUB_RAY_QUERY`.
    pub(crate) has_ray: bool,
    /// A compute packet's ray state; none without the sub-block.
    pub(crate) compute_ray: rt::ComputeRay,
    /// A render packet's vertex and fragment ray state; none without the sub-block.
    pub(crate) render_ray: [rt::StageRay; 2],
    /// The queue's renders in ring order up to this command, counted at its KICK
    /// (`QueueInner::ring_renders`): a render's own number from 1, and for a compute the number of
    /// the renders before it, against which its `prior_render` names the one it waits for
    /// (`render_target`).
    pub(crate) rseq: u64,
    /// The queue's compute commands in ring order up to this command, counted at its KICK
    /// (`QueueInner::ring_computes`): a compute's own number from 1, and for a render the number
    /// of the compute commands before it, against which `ta_prior_compute` and
    /// `frag_prior_compute` name the compute prefix each stage waits for
    /// (`render_compute_targets`).
    pub(crate) cseq: u64,
}

const _: () = assert!(core::mem::size_of::<DecodedCmd>() <= 1024);

impl DecodedCmd {
    /// The command traces rays: tables or scratch in its dispatch or either render stage (stock
    /// `Validated::traces_rays`, g17/command.rs:744-757).
    pub(crate) fn traces_rays(&self) -> bool {
        self.compute_ray.traces() || self.render_ray.iter().any(rt::StageRay::enabled)
    }

    #[inline(never)]
    pub(crate) fn new_boxed() -> Result<KBox<Self>> {
        KBox::new(Self::zeroed(), GFP_KERNEL).map_err(Into::into)
    }

    #[inline(never)]
    pub(crate) fn push_into_capacity(dst: &mut KVVec<Self>, src: &Self) -> Result {
        dst.push_within_capacity(src.clone()).map_err(|_| ENOMEM)
    }

    #[inline(never)]
    pub(crate) fn push_growing(dst: &mut KVVec<Self>, src: &Self) -> Result {
        dst.reserve(1, GFP_KERNEL)?;
        dst.push_within_capacity(src.clone()).map_err(|_| ENOMEM)
    }

    pub(crate) fn clear(&mut self) {
        // SAFETY: all UAPI structs, `ComputePlan` and the remaining fields are plain-old-data
        // integers and booleans, for which zero is valid.
        unsafe { core::ptr::write_bytes(self, 0, 1) }
    }

    pub(crate) fn zeroed() -> Self {
        // SAFETY: all UAPI structs, `ComputePlan` and the remaining fields are plain-old-data
        // integers and booleans, for which zero is valid.
        unsafe { core::mem::zeroed() }
    }
}

#[inline]
fn read_pod<T: Copy>(buf: &[u8], off: usize) -> Option<T> {
    let sz = core::mem::size_of::<T>();
    if off.checked_add(sz)? > buf.len() {
        return None;
    }
    // SAFETY: `T` is a plain-old-data UAPI struct and bounds were checked above.
    Some(unsafe { core::ptr::read_unaligned(buf.as_ptr().add(off).cast::<T>()) })
}

#[inline]
fn volatile_copy_chunk(dst: &mut [u8], src: *const u8) {
    let n = dst.len();
    let mut off = 0usize;
    if ((src as usize) & 7) == 0 && n >= 8 {
        let words = n / 8;
        let dp = dst.as_mut_ptr();
        for w in 0..words {
            // SAFETY: `src` is 8-byte aligned and `w * 8 + 8 <= n <= ring_data.len()`.
            let v = unsafe { core::ptr::read_volatile(src.add(w * 8).cast::<u64>()) };
            // SAFETY: `dp` covers `n` bytes; `write_unaligned` handles arbitrary dst alignment.
            unsafe { core::ptr::write_unaligned(dp.add(w * 8).cast::<u64>(), v) };
        }
        off = words * 8;
    }
    while off < n {
        // SAFETY: `off < n <= ring_data.len()`.
        dst[off] = unsafe { core::ptr::read_volatile(src.add(off)) };
        off += 1;
    }
}

/// Raw pointer view of a shared ring buffer; avoids creating `&[u8]` over
/// memory userspace may mutate concurrently.
#[derive(Clone, Copy)]
pub(crate) struct RingView {
    ptr: *const u8,
    len: usize,
}

impl RingView {
    /// Create a view over `len` bytes starting at `ptr`.
    ///
    /// # Safety
    ///
    /// `ptr` must remain valid for volatile reads of `len` bytes for the lifetime
    /// of this `RingView`.
    #[inline]
    pub(crate) unsafe fn from_raw(ptr: *const u8, len: usize) -> Self {
        Self { ptr, len }
    }

    #[cfg(CONFIG_KUNIT = "y")]
    #[inline]
    pub(crate) fn from_slice(data: &[u8]) -> Self {
        Self {
            ptr: data.as_ptr(),
            len: data.len(),
        }
    }
}

#[inline]
fn copy_from_ring(dst: &mut [u8], ring_data: RingView, ring_mask: u32, offset: u32) {
    let ring_size = (ring_mask as usize) + 1;
    let pos = (offset & ring_mask) as usize;
    let first = dst.len().min(ring_size - pos);
    /* Single-copy volatile read so compiler never elides or reloads shared user memory */
    // SAFETY: `read_next` verified `!ring_data.ptr.is_null()` and `ring_size <= ring_data.len`,
    // so `pos + first <= ring_size <= ring_data.len`.
    volatile_copy_chunk(&mut dst[..first], unsafe { ring_data.ptr.add(pos) });
    if dst.len() > first {
        volatile_copy_chunk(&mut dst[first..], ring_data.ptr);
    }
}

/// Decode one render packet's `DRM_AURORA_SUB_ATTACHMENTS` payload, `count` attachments in
/// `pay_len` bytes at `pay_off`. On M5 a range is only the host's ordering hint, so it need not
/// be mapped, but it must be a range (stock `Attachments::validate_hint`,
/// g17/command.rs:143-155), and its pad and flags are zero (`parse_into`, :116-135).
fn decode_attachments(
    pkt: &[u8],
    pay_off: usize,
    pay_len: usize,
    count: u16,
) -> Result<Attachments> {
    let count = usize::from(count);
    if count == 0 || count > MAX_ATTACHMENTS || pay_len != count * ATTACHMENT_SIZE {
        return Err(EINVAL);
    }
    let mut out = Attachments {
        ranges: [(0, 0); MAX_ATTACHMENTS],
        count,
    };
    for (i, range) in out.ranges[..count].iter_mut().enumerate() {
        let a: uapi::drm_aurora_attachment =
            read_pod(pkt, pay_off + i * ATTACHMENT_SIZE).ok_or(EINVAL)?;
        let end = a.pointer.checked_add(a.size).ok_or(EINVAL)?;
        if a.pad != 0 || a.flags != 0 || a.size == 0 {
            return Err(EINVAL);
        }
        *range = (a.pointer, end);
    }
    Ok(out)
}

/// Validate one compute packet's `DRM_AURORA_SUB_RESOURCES` payload, `count` compute programs
/// (stock's bare program array), and fold them into a plan. Every field is checked before use;
/// arithmetic on them is checked.
fn decode_compute_resources(
    pkt: &[u8],
    pay_off: usize,
    pay_len: usize,
    count: u16,
    res: &PlanResources<'_>,
) -> Result<RenderDemand> {
    let n = usize::from(count);
    if n == 0 || n > MAX_COMPUTE_PROGRAMS || pay_len != n * PROGRAM_SIZE {
        return Err(EINVAL);
    }
    let mut demand = res.policy.demand();
    for i in 0..n {
        let entry: uapi::drm_aurora_compute_program =
            read_pod(pkt, pay_off + i * PROGRAM_SIZE).ok_or(EINVAL)?;
        demand.include_compute(ComputeStorage::from_uapi(&entry)?)?;
    }
    Ok(demand)
}

/// Validate one render packet's `DRM_AURORA_SUB_RESOURCES` payload, `count` render programs
/// (stock's `SET_RENDER_RESOURCES` array), and plan the render from them with `scs_pages` of
/// ray-query scratch per core.
fn decode_render_resources(
    pkt: &[u8],
    pay_off: usize,
    pay_len: usize,
    count: u16,
    res: &PlanResources<'_>,
    scs_pages: u16,
) -> Result<RenderPlan> {
    let n = usize::from(count);
    if n == 0 || n > MAX_RENDER_PROGRAMS || pay_len != n * RENDER_PROGRAM_SIZE {
        return Err(EINVAL);
    }
    let programs = (0..n).map(|i| {
        let entry: uapi::drm_aurora_render_program =
            read_pod(pkt, pay_off + i * RENDER_PROGRAM_SIZE).ok_or(EINVAL)?;
        RenderProgram::from_uapi(&entry)
    });
    res.policy.plan_render(programs, res.priority, scs_pages)
}

/// Validate one render packet's `DRM_AURORA_SUB_RENDER_PROGRAMS_V2` payload, `count` version-2
/// render programs (stock's `SET_RENDER_RESOURCES_V2` array, `Programs::parse_v2`), and plan the
/// render from them, `scs_pages` of ray-query scratch per core included, with its mesh class: a
/// task stage, else a mesh stage, else none.
fn decode_render_resources_v2(
    pkt: &[u8],
    pay_off: usize,
    pay_len: usize,
    count: u16,
    res: &PlanResources<'_>,
    scs_pages: u16,
) -> Result<RenderPlan> {
    let n = usize::from(count);
    if n == 0 || n > MAX_RENDER_PROGRAMS_V2 || pay_len != n * RENDER_PROGRAM_V2_SIZE {
        return Err(EINVAL);
    }
    let mut mesh_class = crate::resources::MESH_CLASS_NONE;
    let programs = (0..n).map(|i| {
        let entry: uapi::drm_aurora_render_program_v2 =
            read_pod(pkt, pay_off + i * RENDER_PROGRAM_V2_SIZE).ok_or(EINVAL)?;
        let (program, class) = RenderProgram::from_uapi_v2(&entry)?;
        mesh_class = mesh_class.max(class);
        Ok(program)
    });
    let plan = res.policy.plan_render(programs, res.priority, scs_pages)?;
    Ok(RenderPlan { mesh_class, ..plan })
}

/// A render packet's program list, by where its payload is.
#[derive(Clone, Copy)]
struct RenderList {
    off: usize,
    len: usize,
    count: u16,
    v2: bool,
}

/// Validate and decode a private kernel-copied command packet into `out`. `resources` is the
/// queue's planner when the device implements `DRM_AURORA_FEAT_COMPUTE_RESOURCES` and
/// `DRM_AURORA_FEAT_RENDER_RESOURCES`.
#[inline(never)]
pub(crate) fn decode_packet_into_with_copies(
    pkt: &[u8],
    limits: &RenderLimits,
    resources: Option<&PlanResources<'_>>,
    out: &mut DecodedCmd,
    mut ts_copies: Option<&mut TimestampCopies>,
) -> Result {
    if let Some(tc) = ts_copies.as_deref_mut() {
        tc.count = 0;
    }
    if pkt.len() < HDR_SIZE || (pkt.len() & 7) != 0 {
        return Err(EINVAL);
    }

    let hdr: uapi::drm_aurora_pkt_hdr = read_pod(pkt, 0).ok_or(EINVAL)?;
    if hdr.size_bytes as usize != pkt.len() || hdr.flags != 0 {
        return Err(EINVAL);
    }

    out.clear();
    out.pkt_type = hdr.type_;
    out.flags = hdr.flags;
    let mut off = HDR_SIZE;

    match u32::from(hdr.type_) {
        uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_NOP => return Ok(()),
        uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER => {
            const MAX_FB_DIM: u32 = 16384;
            const MAX_FB_LAYERS: u16 = 2048;
            let r: uapi::drm_aurora_pkt_render = read_pod(pkt, off).ok_or(EINVAL)?;
            if r.render_flags & VERTEX_SCRATCH != 0
                && limits.classic
                && limits.scratch_va.is_none()
            {
                return Err(EOPNOTSUPP);
            }
            if r.width_px == 0
                || r.height_px == 0
                || r.width_px > MAX_FB_DIM
                || r.height_px > MAX_FB_DIM
                || r.layers > MAX_FB_LAYERS
                || (r.render_flags & !limits.render_flags) != 0
                || r.sampler_count > MAX_SAMPLER_COUNT
                || r.ta_prior_compute.max(r.frag_prior_compute) > u64::from(u32::MAX)
                || r.ta_prior_render.max(r.frag_prior_render)
                    > if limits.render_prior {
                        u64::from(u32::MAX)
                    } else {
                        1
                    }
                || r.pad_sampler != 0
                || r.bg.pad != 0
                || r.eot.pad != 0
                || r.partial_bg.pad != 0
                || r.partial_eot.pad != 0
            {
                return Err(EINVAL);
            }
            limits.check(&r)?;
            out.render = r;
            off += RENDER_SIZE;
        }
        uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE => {
            let c: uapi::drm_aurora_pkt_compute = read_pod(pkt, off).ok_or(EINVAL)?;
            let cost = c.compute_flags & COST_MASK;
            if (c.compute_flags & !limits.compute_flags) != 0
                || c.prior_render > u64::from(u32::MAX)
                || cost.count_ones() > 1
                || c.prior_compute > u64::from(u32::MAX)
                || (cost == 0 && c.prior_compute > 1)
                || c.pad != 0
                || c.pad1 != 0
                || c.sampler_count > MAX_SAMPLER_COUNT
            {
                return Err(EINVAL);
            }
            limits.check_compute(&c)?;
            out.compute = c;
            off += COMPUTE_SIZE;
        }
        _ => return Err(EINVAL),
    }

    /* A compute packet's program storage, planned once every sub-block is read: the plan holds
     * its ray-query scratch whichever comes first (stock `plan_compute_scs`). */
    let mut compute_demand: Option<RenderDemand> = None;
    /* A render packet's, for the same reason. */
    let mut render_list: Option<RenderList> = None;
    let mut seen_ts_copies = false;
    while off < pkt.len() {
        let rem = pkt.len() - off;
        if rem < SUB_SIZE {
            return Err(EINVAL);
        }
        let sub: uapi::drm_aurora_sub_hdr = read_pod(pkt, off).ok_or(EINVAL)?;
        let sub_sz = sub.size_bytes as usize;
        if sub_sz < SUB_SIZE || (sub_sz & 7) != 0 || sub_sz > rem {
            return Err(EINVAL);
        }
        let pay_off = off + SUB_SIZE;
        let pay_len = sub_sz - SUB_SIZE;

        match u32::from(sub.type_) {
            uapi::drm_aurora_sub_type_DRM_AURORA_SUB_TIMESTAMPS => {
                if sub.count > 1
                    || pay_len != core::mem::size_of::<uapi::drm_aurora_sub_timestamps>()
                {
                    return Err(EINVAL);
                }
                out.timestamps = read_pod(pkt, pay_off).ok_or(EINVAL)?;
                out.has_timestamps = true;
            }
            uapi::drm_aurora_sub_type_DRM_AURORA_SUB_END_TIMESTAMP_COPIES => {
                if seen_ts_copies {
                    return Err(EINVAL);
                }
                let count = usize::from(sub.count);
                if count == 0
                    || count > MAX_TIMESTAMP_COPIES
                    || pay_len != count * core::mem::size_of::<u64>()
                {
                    return Err(EINVAL);
                }
                for i in 0..count {
                    let va: u64 = read_pod(pkt, pay_off + i * core::mem::size_of::<u64>())
                        .ok_or(EINVAL)?;
                    if va == 0 || (va & 7) != 0 || va.checked_add(8).is_none() {
                        return Err(EINVAL);
                    }
                    if let Some(tc) = ts_copies.as_deref_mut() {
                        tc.vas[i] = va;
                    }
                }
                if let Some(tc) = ts_copies.as_deref_mut() {
                    tc.count = count as u8;
                }
                seen_ts_copies = true;
                out.has_timestamps = true;
            }
            uapi::drm_aurora_sub_type_DRM_AURORA_SUB_RESOURCES => {
                let res = resources.ok_or(EOPNOTSUPP)?;
                if out.has_resources {
                    return Err(EINVAL);
                }
                if u32::from(hdr.type_) == uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE {
                    compute_demand = Some(decode_compute_resources(
                        pkt, pay_off, pay_len, sub.count, res,
                    )?);
                } else if res.render {
                    render_list = Some(RenderList {
                        off: pay_off,
                        len: pay_len,
                        count: sub.count,
                        v2: false,
                    });
                } else {
                    return Err(EOPNOTSUPP);
                }
                out.has_resources = true;
            }
            uapi::drm_aurora_sub_type_DRM_AURORA_SUB_RENDER_PROGRAMS_V2 => {
                let res = resources.ok_or(EOPNOTSUPP)?;
                if u32::from(hdr.type_) != uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER
                    || !res.render_v2
                {
                    return Err(EOPNOTSUPP);
                }
                if out.has_resources {
                    return Err(EINVAL);
                }
                render_list = Some(RenderList {
                    off: pay_off,
                    len: pay_len,
                    count: sub.count,
                    v2: true,
                });
                out.has_resources = true;
            }
            uapi::drm_aurora_sub_type_DRM_AURORA_SUB_ATTACHMENTS => {
                let is_compute =
                    u32::from(hdr.type_) == uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE;
                let allowed = if is_compute {
                    limits.compute_attachments
                } else {
                    limits.attachments
                };
                if !allowed {
                    return Err(EOPNOTSUPP);
                }
                if out.attachments.count != 0 {
                    return Err(EINVAL);
                }
                if is_compute && usize::from(sub.count) > crate::cmd::G17P_MCACHE_MAX_RANGES {
                    return Err(EINVAL);
                }
                out.attachments = decode_attachments(pkt, pay_off, pay_len, sub.count)?;
                let hw_forwarded = is_compute || limits.classic;
                for &(start, end) in &out.attachments.ranges[..out.attachments.count] {
                    if end > limits.vm_end || (hw_forwarded && start < limits.vm_start) {
                        return Err(EINVAL);
                    }
                    if is_compute {
                        let sl = start / 0x80;
                        let el = end.div_ceil(0x80);
                        if el >= (1u64 << 41) || el - sl > u64::from(u32::MAX) {
                            return Err(EINVAL);
                        }
                    }
                }
            }
            uapi::drm_aurora_sub_type_DRM_AURORA_SUB_SCRATCH_HELPERS => {
                let (start, end) = limits.scratch_va.ok_or(EOPNOTSUPP)?;
                let render =
                    u32::from(hdr.type_) == uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER;
                let count = if render { 2 } else { 1 };
                let size = core::mem::size_of::<uapi::drm_aurora_scratch_helper>();
                if usize::from(sub.count) != count
                    || pay_len != count * size
                    || out.helpers.iter().any(|h| h.binary != 0)
                {
                    return Err(EINVAL);
                }
                for (i, dst) in out.helpers.iter_mut().take(count).enumerate() {
                    let h: uapi::drm_aurora_scratch_helper =
                        read_pod(pkt, pay_off + i * size).ok_or(EINVAL)?;
                    if h.binary == 0 && h.config == 0 && h.data == 0 {
                        continue;
                    }
                    if h.binary & 1 == 0
                        || h.config & !(1 << 16) != 0
                        || !(start..end).contains(&h.data)
                        || h.data & !crate::chip::PAGE_MASK != 0
                    {
                        return Err(EINVAL);
                    }
                    *dst = crate::v27_2_render::HelperProgram {
                        binary: h.binary,
                        config: h.config,
                        data: h.data,
                    };
                }
                if out.helpers.iter().all(|h| h.binary == 0) {
                    return Err(EINVAL);
                }
            }
            uapi::drm_aurora_sub_type_DRM_AURORA_SUB_RAY_QUERY => {
                let compute =
                    u32::from(hdr.type_) == uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE;
                if limits.ray == rt::Tier::None || (!compute && !limits.render_ray) {
                    return Err(EOPNOTSUPP);
                }
                if out.has_ray {
                    return Err(EINVAL);
                }
                let count = if compute { 1 } else { 2 };
                if usize::from(sub.count) != count || pay_len != count * rt::RAY_QUERY_SIZE {
                    return Err(EINVAL);
                }
                let entry = |i: usize| -> Result<uapi::drm_aurora_ray_query> {
                    read_pod(pkt, pay_off + i * rt::RAY_QUERY_SIZE).ok_or(EINVAL)
                };
                if compute {
                    let ray = rt::ComputeRay::new(&entry(0)?, limits.ray)?;
                    limits.check_ray_tables(&ray.tables)?;
                    out.compute_ray = ray;
                } else {
                    let vtx = rt::StageRay::new(&entry(0)?, limits.ray)?;
                    let frag = rt::StageRay::new(&entry(1)?, limits.ray)?;
                    limits.check_ray_tables(&vtx.tables)?;
                    limits.check_ray_tables(&frag.tables)?;
                    out.render_ray = [vtx, frag];
                }
                out.has_ray = true;
            }
            uapi::drm_aurora_sub_type_DRM_AURORA_SUB_G18_COMPUTE_RESOURCES => {
                if limits.g18_compute_uscs == 0
                    || u32::from(hdr.type_) != uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE
                {
                    return Err(EOPNOTSUPP);
                }
                if out.has_resources
                    || sub.count != 1
                    || pay_len != G18_COMPUTE_RESOURCES_SIZE
                {
                    return Err(EINVAL);
                }
                let raw: uapi::drm_aurora_g18_compute_resources =
                    read_pod(pkt, pay_off).ok_or(EINVAL)?;
                out.compute_plan = crate::hal400::plan_compute_uapi(
                    &raw,
                    limits.g18_compute_uscs,
                    limits.g18_compute_dir_lanes,
                )?;
                out.has_resources = true;
            }
            uapi::drm_aurora_sub_type_DRM_AURORA_SUB_G18_RENDER_RESOURCES => {
                if limits.g18_compute_uscs == 0
                    || u32::from(hdr.type_) != uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER
                {
                    return Err(EOPNOTSUPP);
                }
                if out.has_resources
                    || sub.count != 1
                    || pay_len != G18_RENDER_RESOURCES_SIZE
                {
                    return Err(EINVAL);
                }
                let raw: uapi::drm_aurora_g18_render_resources =
                    read_pod(pkt, pay_off).ok_or(EINVAL)?;
                out.render_plan = crate::hal400::plan_render_scratch_uapi(
                    &raw,
                    &out.render,
                    limits.g18_compute_uscs,
                )?;
                out.has_resources = true;
            }
            _ => return Err(EINVAL),
        }

        off += sub_sz;
    }

    if u32::from(hdr.type_) == uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER
        && (out.render.render_flags & VERTEX_SCRATCH != 0) != (out.helpers[0].binary != 0)
    {
        return Err(EINVAL);
    }

    /* M5: the pool is sized for the dispatch's scratch and its auxiliary allocation, from the
     * dispatch's storage declarations; scratch without them is refused (stock `prepare_command`,
     * g17/runtime/backend.rs:670-680). */
    if let Some(demand) = compute_demand {
        let res = resources.ok_or(EOPNOTSUPP)?;
        let ray = &out.compute_ray;
        out.compute_plan =
            res.policy
                .plan(&demand, res.priority, ray.gen2.pages(), ray.auxiliary)?;
    } else if out.compute_ray.gen2.enabled() {
        if limits.g18_ray_query && limits.g18_compute_uscs != 0 && out.has_resources {
            crate::hal400::add_compute_scs_to_plan(
                &mut out.compute_plan,
                out.compute_ray.gen2.pages(),
                out.compute_ray.auxiliary,
                limits.g18_compute_uscs,
                limits.g18_compute_dir_lanes,
            )?;
        } else {
            return Err(EINVAL);
        }
    }

    /* A resource-list tier plans the render's pool for the larger scratch of its two stages (stock
     * `plan_from_demands`, g17/render_resources.rs:460-470), from the render's list: scratch
     * without one is refused, as a dispatch's is. */
    let scs_pages = out.render_ray[0].pool_pages.max(out.render_ray[1].pool_pages);
    if let Some(list) = render_list {
        let res = resources.ok_or(EOPNOTSUPP)?;
        let decode = if list.v2 {
            decode_render_resources_v2
        } else {
            decode_render_resources
        };
        out.render_plan = decode(pkt, list.off, list.len, list.count, res, scs_pages)?;
    } else if scs_pages != 0 {
        return Err(EINVAL);
    }

    if u32::from(hdr.type_) == uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER && !out.has_resources
    {
        if let Some(res) = resources {
            if res.policy.board().default_render_resources {
                out.render_plan = res
                    .policy
                    .plan_render_pass_floor(&out.render, res.priority)?;
                out.has_resources = true;
            }
        }
    }

    Ok(())
}

#[cfg(CONFIG_KUNIT = "y")]
pub(crate) fn decode_packet_with_copies(
    pkt: &[u8],
    limits: &RenderLimits,
    resources: Option<&PlanResources<'_>>,
) -> Result<(DecodedCmd, TimestampCopies)> {
    let mut out = DecodedCmd::zeroed();
    let mut copies = TimestampCopies::new();
    decode_packet_into_with_copies(pkt, limits, resources, &mut out, Some(&mut copies))?;
    Ok((out, copies))
}

#[cfg(CONFIG_KUNIT = "y")]
pub(crate) fn decode_packet(
    pkt: &[u8],
    limits: &RenderLimits,
    resources: Option<&PlanResources<'_>>,
) -> Result<DecodedCmd> {
    let mut out = DecodedCmd::zeroed();
    decode_packet_into_with_copies(pkt, limits, resources, &mut out, None)?;
    Ok(out)
}

/// The render a compute command of `cmd` waits for through its `prior_render`, by its number in
/// the queue's ring order (`DecodedCmd::rseq`): `prior_render` renders back from the compute, 1
/// for the render just before it, and with it every render before that one, as stock's barrier
/// is a prefix of the queue's renders (`Order::new`, g17/job.rs:56-107, g16/command.rs:98-139).
/// None for a compute without one, one naming more renders than the queue has had, and a render.
pub(crate) fn render_target(cmd: &DecodedCmd) -> Option<u64> {
    if cmd.pkt_type != uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE as u16 {
        return None;
    }
    let back = cmd.compute.prior_render;
    (back != 0 && back <= cmd.rseq).then(|| cmd.rseq + 1 - back)
}

/// The compute command numbered by count-back distance `back` from a render at compute sequence
/// `cseq` (`DecodedCmd::cseq`): 1 names the compute just before it, `n` names the n-th compute
/// before it, 0 or a count past the queue's first compute waits for none.
pub(crate) const fn compute_target(back: u64, cseq: u64) -> Option<u64> {
    if back != 0 && back <= cseq {
        Some(cseq + 1 - back)
    } else {
        None
    }
}

/// The compute commands a render's TA and fragment stages wait through (`ta_prior_compute`,
/// `frag_prior_compute`). `(None, None)` for a compute command.
pub(crate) fn render_compute_targets(cmd: &DecodedCmd) -> (Option<u64>, Option<u64>) {
    if cmd.pkt_type != uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER as u16 {
        return (None, None);
    }
    (
        compute_target(cmd.render.ta_prior_compute, cmd.cseq),
        compute_target(cmd.render.frag_prior_compute, cmd.cseq),
    )
}

/// Number `cmd` in the queue's ring order (`DecodedCmd::rseq`, `DecodedCmd::cseq`), `renders`
/// and `computes` being the renders and computes before it.
pub(crate) fn number(cmd: &mut DecodedCmd, renders: &mut u64, computes: &mut u64) {
    if cmd.pkt_type == uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER as u16 {
        *renders += 1;
    } else if cmd.pkt_type == uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE as u16 {
        *computes += 1;
    }
    cmd.rseq = *renders;
    cmd.cseq = *computes;
}

/// Read the next packet from the shared ring with a single TOCTOU-safe copy.
/// Returns `Ok(None)` when ring is empty, `Ok(Some((cmd, is_nop)))` on packet.
/// A decoded command's barriers on earlier work of its queue, as `aurora_publish` reports them:
/// bit 0 on its renders, bit 1 on its compute (a compute's `prior_render` and `prior_compute`, or
/// those of any stage of a render); bits 2-3 a render's tiling stage's and bits 4-5 its
/// fragment stage's, each as render (1) and compute (2).
pub(crate) fn barrier_bits(cmd: &DecodedCmd) -> u8 {
    let b = |v: u64| u8::from(v != 0);
    if cmd.pkt_type == uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE as u16 {
        return b(cmd.compute.prior_render) | b(cmd.compute.prior_compute) << 1;
    }
    let r = &cmd.render;
    let ta = b(r.ta_prior_render) | b(r.ta_prior_compute) << 1;
    let frag = b(r.frag_prior_render) | b(r.frag_prior_compute) << 1;
    (ta | frag) | ta << 2 | frag << 4
}

#[inline(never)]
#[allow(clippy::too_many_arguments)]
pub(crate) fn read_next_into_with_copies(
    ring_data: RingView,
    ring_mask: u32,
    cons: &mut u32,
    prod: u32,
    pkt_buf: &mut [u8],
    limits: &RenderLimits,
    resources: Option<&PlanResources<'_>>,
    out: &mut DecodedCmd,
    ts_copies: Option<&mut TimestampCopies>,
) -> Result<Option<bool>> {
    let ring_size = ring_mask.wrapping_add(1);
    if ring_data.ptr.is_null() || ring_size == 0 || (ring_size as usize) > ring_data.len {
        return Err(EINVAL);
    }
    if (prod & 7) != 0 || (*cons & 7) != 0 {
        return Err(EINVAL);
    }
    let avail = prod.wrapping_sub(*cons);
    if avail == 0 {
        return Ok(None);
    }
    if avail > ring_size || avail < HDR_SIZE as u32 || (avail & 7) != 0 {
        return Err(EINVAL);
    }

    let mut hdr_bytes = [0u8; HDR_SIZE];
    copy_from_ring(&mut hdr_bytes, ring_data, ring_mask, *cons);
    let hdr: uapi::drm_aurora_pkt_hdr = read_pod(&hdr_bytes, 0).ok_or(EINVAL)?;
    let pkt_size = hdr.size_bytes;

    if pkt_size < HDR_SIZE as u32
        || pkt_size > avail
        || pkt_size > MAX_PKT_BYTES
        || (pkt_size & 7) != 0
    {
        return Err(EINVAL);
    }

    /* Decode a private copy: userspace can rewrite the shared ring at any time. */
    let pkt = pkt_buf.get_mut(..pkt_size as usize).ok_or(EINVAL)?;
    copy_from_ring(pkt, ring_data, ring_mask, *cons);
    let hdr2: uapi::drm_aurora_pkt_hdr = read_pod(pkt, 0).ok_or(EINVAL)?;
    if hdr2.size_bytes != pkt_size {
        return Err(EINVAL);
    }
    decode_packet_into_with_copies(pkt, limits, resources, out, ts_copies)?;

    *cons = cons.wrapping_add(pkt_size);
    out.end_cons = *cons;
    let is_nop = u32::from(out.pkt_type) == uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_NOP;
    Ok(Some(is_nop))
}

#[inline(never)]
pub(crate) fn read_next_into(
    ring_data: RingView,
    ring_mask: u32,
    cons: &mut u32,
    prod: u32,
    pkt_buf: &mut [u8],
    limits: &RenderLimits,
    resources: Option<&PlanResources<'_>>,
    out: &mut DecodedCmd,
) -> Result<Option<bool>> {
    read_next_into_with_copies(
        ring_data, ring_mask, cons, prod, pkt_buf, limits, resources, out, None,
    )
}

#[cfg(CONFIG_KUNIT = "y")]
#[inline(never)]
pub(crate) fn read_next(
    ring_data: RingView,
    ring_mask: u32,
    cons: &mut u32,
    prod: u32,
    pkt_buf: &mut [u8],
    limits: &RenderLimits,
    resources: Option<&PlanResources<'_>>,
) -> Result<Option<(DecodedCmd, bool)>> {
    let mut cmd = DecodedCmd::zeroed();
    match read_next_into(ring_data, ring_mask, cons, prod, pkt_buf, limits, resources, &mut cmd)? {
        Some(is_nop) => Ok(Some((cmd, is_nop))),
        None => Ok(None),
    }
}
