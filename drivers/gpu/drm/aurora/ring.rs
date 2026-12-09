// SPDX-License-Identifier: GPL-2.0-only

//! TOCTOU-safe single-copy shared-memory submission ring reader and
//! zero-dead-byte TLV command packet validator/decoder.
//!
//! Security invariant:
//! Userspace has RW access to the submission ring. Every packet is copied ONCE
//! out of shared memory into a private kernel buffer before ANY header, size,
//! VA, or TLV field is validated or consumed by the hardware encoder.

#![allow(dead_code)]

use kernel::prelude::*;
use kernel::uapi;

use crate::resources::{ComputePlan, ComputePolicy, ComputeStorage};

pub(crate) const MAX_PKT_BYTES: u32 = uapi::DRM_AURORA_MAX_PKT_BYTES;
pub(crate) const MAX_SAMPLER_COUNT: u32 = 0x10000;
pub(crate) const MAX_ATTACHMENT_SPANS: usize = 16;
pub(crate) const MAX_CROSS_QUEUE_WAITS: usize = 8;

const VALID_RENDER_FLAGS: u32 = uapi::drm_aurora_render_flags_DRM_AURORA_RENDER_VERTEX_SCRATCH
    | uapi::drm_aurora_render_flags_DRM_AURORA_RENDER_PROCESS_EMPTY_TILES
    | uapi::drm_aurora_render_flags_DRM_AURORA_RENDER_NO_VERTEX_CLUSTERING
    | uapi::drm_aurora_render_flags_DRM_AURORA_RENDER_DBIAS_IS_INT
    | uapi::drm_aurora_render_flags_DRM_AURORA_RENDER_FEW_PRIMITIVES
    | uapi::drm_aurora_render_flags_DRM_AURORA_RENDER_SHADER_WRITES
    | uapi::drm_aurora_render_flags_DRM_AURORA_RENDER_WHOLE_ATTACHMENTS
    | uapi::drm_aurora_render_flags_DRM_AURORA_RENDER_MESH_OUTPUT;

const VALID_COMPUTE_FLAGS: u32 = uapi::drm_aurora_compute_flags_DRM_AURORA_COMPUTE_AS_BUILD
    | uapi::drm_aurora_compute_flags_DRM_AURORA_COMPUTE_USES_MATRIX
    | uapi::drm_aurora_compute_flags_DRM_AURORA_COMPUTE_USES_TEXTURE_STATE
    | uapi::drm_aurora_compute_flags_DRM_AURORA_COMPUTE_VISIBLE_COMPLETION;

const HDR_SIZE: usize = core::mem::size_of::<uapi::drm_aurora_pkt_hdr>();
const SUB_SIZE: usize = core::mem::size_of::<uapi::drm_aurora_sub_hdr>();
const RENDER_SIZE: usize = core::mem::size_of::<uapi::drm_aurora_pkt_render>();
/* `isp_bgobjvals` took the place of `stencil_clear_value` and `pad0[3]`: same size and layout. */
static_assert!(RENDER_SIZE == 280);
static_assert!(core::mem::offset_of!(uapi::drm_aurora_pkt_render, isp_bgobjvals) == 188);
static_assert!(core::mem::offset_of!(uapi::drm_aurora_pkt_render, rt_hash) == 192);
const COMPUTE_SIZE: usize = core::mem::size_of::<uapi::drm_aurora_pkt_compute>();
const RESOURCES_SIZE: usize = core::mem::size_of::<uapi::drm_aurora_sub_resources>();
const PROGRAM_SIZE: usize = core::mem::size_of::<uapi::drm_aurora_compute_program>();
/// Most compute programs one packet can carry within [`MAX_PKT_BYTES`].
pub(crate) const MAX_COMPUTE_PROGRAMS: usize =
    (MAX_PKT_BYTES as usize - HDR_SIZE - COMPUTE_SIZE - SUB_SIZE - RESOURCES_SIZE) / PROGRAM_SIZE;

const _: () = {
    assert!(HDR_SIZE == 8);
    assert!(SUB_SIZE == 8);
    assert!(RENDER_SIZE % 8 == 0);
    assert!(COMPUTE_SIZE % 8 == 0);
    assert!(RESOURCES_SIZE % 8 == 0);
    assert!(PROGRAM_SIZE % 8 == 0);
    assert!(MAX_COMPUTE_PROGRAMS >= 1 && MAX_COMPUTE_PROGRAMS <= u16::MAX as usize);
};

/// What a queue can plan from a compute packet's `DRM_AURORA_SUB_RESOURCES`: the device
/// policy and the queue's firmware priority class. `None` refuses the sub-block.
#[derive(Clone, Copy)]
pub(crate) struct ComputeResources<'a> {
    pub(crate) policy: &'a ComputePolicy,
    pub(crate) priority: u8,
}

#[derive(Clone)]
pub(crate) struct DecodedCmd {
    pub(crate) pkt_type: u16,
    pub(crate) flags: u16,
    pub(crate) seq: u64,
    pub(crate) end_cons: u32,
    pub(crate) render: uapi::drm_aurora_pkt_render,
    pub(crate) compute: uapi::drm_aurora_pkt_compute,
    pub(crate) has_timestamps: bool,
    pub(crate) timestamps: uapi::drm_aurora_sub_timestamps,
    pub(crate) has_ray_query: bool,
    pub(crate) ray_query: uapi::drm_aurora_sub_ray_query,
    pub(crate) has_resources: bool,
    pub(crate) resources: uapi::drm_aurora_sub_resources,
    /// Set with `has_resources`: the folded plan of the listed compute programs.
    pub(crate) compute_plan: ComputePlan,
    pub(crate) num_attachments: usize,
    pub(crate) attachments: [uapi::drm_aurora_attachment_span; MAX_ATTACHMENT_SPANS],
    pub(crate) num_cross_waits: usize,
    pub(crate) cross_waits: [uapi::drm_aurora_cross_queue_wait; MAX_CROSS_QUEUE_WAITS],
}

impl DecodedCmd {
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

#[inline]
fn copy_from_ring(dst: &mut [u8], ring_data: &[u8], ring_mask: u32, offset: u32) {
    let ring_size = (ring_mask as usize) + 1;
    let pos = (offset & ring_mask) as usize;
    let first = dst.len().min(ring_size - pos);
    /* Single-copy volatile read so compiler never elides or reloads shared user memory */
    // SAFETY: `pos + first <= ring_size <= ring_data.len()`.
    volatile_copy_chunk(&mut dst[..first], unsafe { ring_data.as_ptr().add(pos) });
    if dst.len() > first {
        volatile_copy_chunk(&mut dst[first..], ring_data.as_ptr());
    }
}

/// Validate one compute packet's `DRM_AURORA_SUB_RESOURCES` payload and fold its programs
/// into a plan. Every field is checked before use; arithmetic on them is checked.
fn decode_compute_resources(
    pkt: &[u8],
    pay_off: usize,
    pay_len: usize,
    count: u16,
    res: &ComputeResources<'_>,
) -> Result<(uapi::drm_aurora_sub_resources, ComputePlan)> {
    let hdr: uapi::drm_aurora_sub_resources = read_pod(pkt, pay_off).ok_or(EINVAL)?;
    if hdr.sma_units != 0
        || hdr.mesh_storage_bytes != 0
        || hdr.task_storage_bytes != 0
        || hdr.scratch_bytes != 0
        || hdr.program_count == 0
        || hdr.program_count > MAX_COMPUTE_PROGRAMS as u64
        || u64::from(count) != hdr.program_count
    {
        return Err(EINVAL);
    }
    let n = hdr.program_count as usize;
    let want = n
        .checked_mul(PROGRAM_SIZE)
        .and_then(|b| b.checked_add(RESOURCES_SIZE))
        .ok_or(EINVAL)?;
    if pay_len != want {
        return Err(EINVAL);
    }
    let mut demand = res.policy.demand();
    for i in 0..n {
        let entry: uapi::drm_aurora_compute_program =
            read_pod(pkt, pay_off + RESOURCES_SIZE + i * PROGRAM_SIZE).ok_or(EINVAL)?;
        demand.include(ComputeStorage::from_uapi(&entry)?)?;
    }
    Ok((hdr, res.policy.plan(&demand, res.priority)?))
}

/// Validate and decode a private kernel-copied command packet. `resources` is the queue's
/// compute planner when the device implements `DRM_AURORA_FEAT_COMPUTE_RESOURCES`.
pub(crate) fn decode_packet(
    pkt: &[u8],
    resources: Option<&ComputeResources<'_>>,
) -> Result<DecodedCmd> {
    if pkt.len() < HDR_SIZE || (pkt.len() & 7) != 0 {
        return Err(EINVAL);
    }

    let hdr: uapi::drm_aurora_pkt_hdr = read_pod(pkt, 0).ok_or(EINVAL)?;
    if hdr.size_bytes as usize != pkt.len() || hdr.flags != 0 {
        return Err(EINVAL);
    }

    let mut out = DecodedCmd::zeroed();
    out.pkt_type = hdr.type_;
    out.flags = hdr.flags;
    let mut off = HDR_SIZE;

    match hdr.type_ as u32 {
        uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_NOP => return Ok(out),
        uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER => {
            const MAX_FB_DIM: u32 = 16384;
            const MAX_FB_LAYERS: u16 = 2048;
            let r: uapi::drm_aurora_pkt_render = read_pod(pkt, off).ok_or(EINVAL)?;
            if r.seq == 0
                || r.width_px == 0
                || r.height_px == 0
                || r.width_px > MAX_FB_DIM
                || r.height_px > MAX_FB_DIM
                || r.layers > MAX_FB_LAYERS
                || !matches!(r.samples, 0 | 1 | 2 | 4)
                || (r.render_flags & !VALID_RENDER_FLAGS) != 0
                || r.sampler_count > MAX_SAMPLER_COUNT
                || r.pad_sampler != 0
                || r.bg.pad != 0
                || r.eot.pad != 0
                || r.partial_bg.pad != 0
                || r.partial_eot.pad != 0
            {
                return Err(EINVAL);
            }
            out.seq = r.seq;
            out.render = r;
            off += RENDER_SIZE;
        }
        uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE => {
            let c: uapi::drm_aurora_pkt_compute = read_pod(pkt, off).ok_or(EINVAL)?;
            if c.seq == 0
                || c.cdm_ctrl_stream_base == 0
                || (c.compute_flags & !VALID_COMPUTE_FLAGS) != 0
                || c.pad != 0
                || c.pad1 != 0
                || c.sampler_count > MAX_SAMPLER_COUNT
            {
                return Err(EINVAL);
            }
            out.seq = c.seq;
            out.compute = c;
            off += COMPUTE_SIZE;
        }
        _ => return Err(EINVAL),
    }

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

        match sub.type_ as u32 {
            uapi::drm_aurora_sub_type_DRM_AURORA_SUB_TIMESTAMPS => {
                if sub.count > 1
                    || pay_len != core::mem::size_of::<uapi::drm_aurora_sub_timestamps>()
                {
                    return Err(EINVAL);
                }
                out.timestamps = read_pod(pkt, pay_off).ok_or(EINVAL)?;
                out.has_timestamps = true;
            }
            uapi::drm_aurora_sub_type_DRM_AURORA_SUB_RESOURCES => {
                let res = match resources {
                    Some(res)
                        if hdr.type_ as u32 == uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE =>
                    {
                        res
                    }
                    _ => return Err(EOPNOTSUPP),
                };
                if out.has_resources {
                    return Err(EINVAL);
                }
                let (rh, plan) = decode_compute_resources(pkt, pay_off, pay_len, sub.count, res)?;
                out.resources = rh;
                out.compute_plan = plan;
                out.has_resources = true;
            }
            uapi::drm_aurora_sub_type_DRM_AURORA_SUB_RAY_QUERY
            | uapi::drm_aurora_sub_type_DRM_AURORA_SUB_ATTACHMENTS
            | uapi::drm_aurora_sub_type_DRM_AURORA_SUB_CROSS_QUEUE_WAIT => {
                return Err(EOPNOTSUPP);
            }
            _ => return Err(EINVAL),
        }

        off += sub_sz;
    }

    Ok(out)
}

/// Read the next packet from the shared ring with a single TOCTOU-safe copy.
/// Returns `Ok(None)` when ring is empty, `Ok(Some((cmd, is_nop)))` on packet.
pub(crate) fn read_next(
    ring_data: &[u8],
    ring_mask: u32,
    cons: &mut u32,
    prod: u32,
    resources: Option<&ComputeResources<'_>>,
) -> Result<Option<(DecodedCmd, bool)>> {
    if (prod & 7) != 0 || (*cons & 7) != 0 {
        return Err(EINVAL);
    }
    let avail = prod.wrapping_sub(*cons);
    if avail == 0 {
        return Ok(None);
    }
    if avail > ring_mask.wrapping_add(1) || avail < HDR_SIZE as u32 || (avail & 7) != 0 {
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

    let sz = pkt_size as usize;
    let mut cmd = if sz <= 512 {
        let mut stack_buf = [0u8; 512];
        copy_from_ring(&mut stack_buf[..sz], ring_data, ring_mask, *cons);
        let hdr2: uapi::drm_aurora_pkt_hdr = read_pod(&stack_buf[..sz], 0).ok_or(EINVAL)?;
        if hdr2.size_bytes != pkt_size {
            return Err(EINVAL);
        }
        decode_packet(&stack_buf[..sz], resources)?
    } else {
        let mut heap_buf = KVec::with_capacity(sz, GFP_KERNEL)?;
        heap_buf.resize(sz, 0, GFP_KERNEL)?;
        copy_from_ring(&mut heap_buf[..sz], ring_data, ring_mask, *cons);
        let hdr2: uapi::drm_aurora_pkt_hdr = read_pod(&heap_buf[..sz], 0).ok_or(EINVAL)?;
        if hdr2.size_bytes != pkt_size {
            return Err(EINVAL);
        }
        decode_packet(&heap_buf[..sz], resources)?
    };

    *cons = cons.wrapping_add(pkt_size);
    cmd.end_cons = *cons;
    let is_nop = cmd.pkt_type as u32 == uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_NOP;
    Ok(Some((cmd, is_nop)))
}
