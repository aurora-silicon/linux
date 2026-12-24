// SPDX-License-Identifier: GPL-2.0-only

//! Render command template cache for M5, G17P, and V25G83 (patching per-render fields into WC ring slots).

use kernel::prelude::*;
use kernel::uapi;

use crate::cmd::{self, KickSlots, SksmRenderArgs};

pub(crate) const TA_BYTES: usize = 0x9a0;
pub(crate) const G17P_TA_BYTES: usize = 0x9c0;
const TA_MAX_BYTES: usize = G17P_TA_BYTES;
pub(crate) const FRAGMENT_BYTES: usize = 0x2240;
pub(crate) const FRAGMENT_OFFSET: usize = 0x4000;
pub(crate) const RING_SLOTS_MAX: usize = 64;
const TEMPLATE_CACHE_ENTRIES: usize = 128;
const TA_PROGRAM: usize = 0x60;
const FRAGMENT_PROGRAMS: [usize; 4] = [0xa0, 0x7c0, 0xee0, 0x1600];
const PROGRAM_AREA: usize = 0x700;
const REGISTER_BYTES: usize = 12;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum Variant {
    M5,
    G17p,
    V25g83 { ta_mode_1: bool },
}

impl Variant {
    #[inline]
    const fn is_m5(self) -> bool {
        matches!(self, Self::M5)
    }

    #[inline]
    const fn is_v25g83(self) -> bool {
        matches!(self, Self::V25g83 { .. })
    }
}

#[derive(Clone, Copy, PartialEq, Eq)]
#[repr(u8)]
enum State { Empty = 0, Pending, Admitted, Rejected }

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum Path { Full, Unmapped, Patched, Verified, Mismatch }

/// Non-per-render inputs; exhaustive destructuring enforces every new field is keyed or patched.
#[derive(Clone, Copy, PartialEq, Eq)]
struct Key {
    usc_exec_base: u64,
    context_id: u32,
    context_generation: u8,
    pb_slot: u32,
    cluster_affinity: u32,
    fl_slot: u32,
    fl_ctrl_va: u64,
    pb_va: u64,
    scene_end_va: u64,
    tpc_va: u64,
    tpc_size: u64,
    gtp_va: [u64; 8],
    ta_qid: u32,
    render_channel: u32,
    fs_qid: u32,
    stamps: [u64; 4],
    sgx: [u32; 2],
    num_clusters: u32,
    stages: [crate::resources::StagePlan; 2],
    g17d: bool,
    j813: bool,
    g17p_regs: bool,
    mesh_class: u8,
    mesh_storage: u64,
    ray: [crate::rt::StageRay; 2],
    surfaces: [u64; 4],
    controls: [u64; 3],
    rsrc_specs: [u64; 4],
    pass: [u32; 10],
    shape: [u16; 3],
    utile: [u8; 2],
}

impl Key {
    #[inline(never)]
    fn new(a: &SksmRenderArgs<'_>, variant: Variant) -> Self {
        let SksmRenderArgs {
            pkt, usc_exec_base, context_id, context_generation, pb_slot, cluster_affinity,
            fl_slot, fl_ctrl_va, kick_record_va: _, pb_va, scene_va: _, scene_end_va,
            pm_scratch: _, pm_metric: _, tilemap_va: _, layermeta_va: _, heapmeta_va: _,
            tpc_va, tpc_size, gtp_va, deflake_va: _, ta_status_va: _, fs_status_va: _,
            fs_status_fw_va: _, aux_fb_va: _, ta_usage_fw_va: _, fs_usage_fw_va: _,
            timestamp_va: _, ta_qid, render_channel, fs_qid, ta_desc_low_va: _, fs_desc_low_va: _,
            ta_stamp_va, ta_aux_stamp_va, fs_stamp_va, fs_aux_stamp_va, ordinal: _,
            ta_kick_ts: _, fs_kick_ts: _, pass_seq: _, stamp_val: _, sgx_2104, sgx_210c,
            num_clusters, fragment_busy: _, fs_aux_control: _, ta_notify: _, work_state_word: _,
            ta_ids: _, fs_ids: _, stages, g17d, j813, g17p_regs, mesh_class, mesh_storage, ray,
            g18_has_resources: _,
        } = *a;
        let gtp_va = if variant.is_v25g83() {
            [gtp_va[0], gtp_va[1], gtp_va[2], gtp_va[3], 0, 0, 0, 0]
        } else {
            gtp_va
        };
        let uapi::drm_aurora_pkt_render {
            ta_prior_render: _, ta_prior_compute: _, frag_prior_render: _, frag_prior_compute: _,
            vdm_ctrl_stream_base: _, isp_scissor_base: _, isp_dbias_base: _, isp_oclqry_base: _,
            depth_base, depth_comp_base, stencil_base, stencil_comp_base, zls_ctrl, ppp_ctrl,
            ppp_multisamplectl, render_flags, width_px, height_px, layers, samples,
            sample_size_bytes, utile_width_px, utile_height_px, isp_merge_upper_x,
            isp_merge_upper_y, isp_zls_pixels, depth_stride_bytes, depth_comp_stride_bytes,
            stencil_stride_bytes, stencil_comp_stride_bytes, depth_clear_value: _,
            isp_bgobjvals: _, bg, eot, partial_bg, partial_eot, sampler_heap: _,
            sampler_count: _, pad_sampler: _,
        } = *pkt;
        Self {
            usc_exec_base, context_id, context_generation, pb_slot, cluster_affinity, fl_slot,
            fl_ctrl_va, pb_va, scene_end_va, tpc_va, tpc_size, gtp_va, ta_qid, render_channel,
            fs_qid, stamps: [ta_stamp_va, ta_aux_stamp_va, fs_stamp_va, fs_aux_stamp_va],
            sgx: [sgx_2104, sgx_210c], num_clusters, stages, g17d, j813, g17p_regs, mesh_class,
            mesh_storage, ray,
            surfaces: [depth_base, depth_comp_base, stencil_base, stencil_comp_base],
            controls: [zls_ctrl, ppp_ctrl, ppp_multisamplectl],
            rsrc_specs: [bg.rsrc_spec, eot.rsrc_spec, partial_bg.rsrc_spec, partial_eot.rsrc_spec],
            pass: [
                render_flags, width_px, height_px, isp_merge_upper_x, isp_merge_upper_y,
                isp_zls_pixels, depth_stride_bytes, depth_comp_stride_bytes, stencil_stride_bytes,
                stencil_comp_stride_bytes,
            ],
            shape: [layers, samples, sample_size_bytes],
            utile: [utile_width_px, utile_height_px],
        }
    }

    fn tag(&self) -> u64 {
        const MUL: u64 = 0x9e37_79b9_7f4a_7c15;
        let mut h = (u64::from(self.pass[1]) << 32) | u64::from(self.pass[2]);
        for v in [
            u64::from(self.pass[0]) | (u64::from(self.shape[0]) << 32),
            self.controls[0],
            self.usc_exec_base,
            self.rsrc_specs[0] ^ self.rsrc_specs[1].rotate_left(32),
            self.surfaces[0],
            self.surfaces[2],
            self.pb_va,
            (u64::from(self.context_id) << 8) | u64::from(self.context_generation),
        ] {
            h = (h ^ v).wrapping_mul(MUL);
        }
        h ^ (h >> 33)
    }
}

#[derive(Clone, Copy, Default)]
struct TaOffsets {
    tilemap: [u16; 2],
    heapmeta: [u16; 2],
    deflake_stream: [u16; 3],
    deflake_aux: [u16; 2],
    deflake: u16,
    vdm: u16,
    layermeta: [u16; 2],
    pm_scratch: [u16; 2],
    pm_metric: u16,
    ids: [u16; 3],
    key: [u16; 3],
    ta_status: u16,
    gtp4: u16,
    gtp5: u16,
    gtp6: [u16; 2],
    gtp7: u16,
}

#[derive(Clone, Copy, Default)]
struct PartialOffsets {
    store_eot_va: u16,
    store_pipeline_2: u16,
    resume_eot_va: u16,
    resume_pipeline_2: u16,
    resume_bg_va: u16,
    resume_stencil: u16,
    load_bg_va: u16,
    load_stencil: u16,
    load_pipeline_2: u16,
}

#[derive(Clone, Copy, Default)]
struct FragOffsets {
    eot_va: u16,
    store_pipeline_2: u16,
    bg_va: u16,
    heapmeta: u16,
    scissor: u16,
    dbias: u16,
    depth_clear: u16,
    stencil_clear: u16,
    occlusion: u16,
    tilemap: u16,
    layermeta: u16,
    aux_fb: [u16; 2],
    ids: [u16; 3],
    pm_scratch: u16,
    aux_control: u16,
    key: [u16; 2],
    frag_status: u16,
    partial: PartialOffsets,
}

fn program(cmd: &[u8], base: usize, is_m5: bool) -> Option<impl Iterator<Item = (u32, u16)> + '_> {
    let raw = cmd.get(base + PROGRAM_AREA + 8..base + PROGRAM_AREA + 12)?;
    let raw = u32::from_le_bytes(raw.try_into().ok()?);
    let count = if is_m5 {
        raw as usize
    } else {
        let n = (raw & 0xffff) as usize;
        if (raw >> 16) as usize != n * REGISTER_BYTES {
            return None;
        }
        n
    };
    if count * REGISTER_BYTES > PROGRAM_AREA {
        return None;
    }
    Some((0..count).filter_map(move |i| {
        let at = base + i * REGISTER_BYTES;
        let reg = u32::from_le_bytes(cmd.get(at..at + 4)?.try_into().ok()?);
        Some((reg, u16::try_from(at + 4).ok()?))
    }))
}

fn find<const N: usize>(cmd: &[u8], base: usize, is_m5: bool, want: [u32; N]) -> Option<[u16; N]> {
    let mut found = [None; N];
    for (reg, at) in program(cmd, base, is_m5)? {
        if let Some(i) = (0..N).find(|&i| want[i] == reg && found[i].is_none()) {
            found[i] = Some(at);
        }
    }
    let mut out = [0u16; N];
    for (o, f) in out.iter_mut().zip(found) {
        *o = f?;
    }
    Some(out)
}

impl TaOffsets {
    /// `0x1c880` appears twice: first VDM stream, then deflake stream.
    fn discover(ta: &[u8], variant: Variant) -> Option<Self> {
        let is_m5 = variant.is_m5();
        let r = find(ta, TA_PROGRAM, is_m5, [
            0x1c039, 0x1c9c8, 0x1c031, 0x1c9c0, 0x10111, 0x1c9b0, 0x1c880, 0x10119, 0x1c9b8,
            0x1c950, 0x1c880, 0x1c079, 0x1c9d8, 0x1ca30, 0x16c39, 0x1c910, 0x1ca10, 0x014a1,
            0x0a349, 0x10209, 0x1c9f0, 0x14320, 0x14318,
        ])?;
        let (gtp4, gtp5, gtp6, gtp7) = if variant.is_v25g83() {
            let g = find(ta, TA_PROGRAM, false, [0x1c948, 0x1c888, 0x16c41, 0x1ca40, 0x1c920])?;
            (g[0], g[1], [g[2], g[3]], g[4])
        } else {
            (0, 0, [0, 0], 0)
        };
        Some(Self {
            tilemap: [r[0], r[1]], heapmeta: [r[2], r[3]], vdm: r[6],
            deflake_stream: [r[4], r[5], r[10]], deflake_aux: [r[7], r[8]], deflake: r[9],
            layermeta: [r[11], r[12]], pm_scratch: [r[13], r[14]], pm_metric: r[15],
            ids: [r[16], r[17], r[18]], key: [r[19], r[20], r[21]], ta_status: r[22],
            gtp4, gtp5, gtp6, gtp7,
        })
    }
}

impl FragOffsets {
    fn discover(fs: &[u8], is_m5: bool, g17p_regs: bool) -> Option<Self> {
        let [main, store, resume, load] = FRAGMENT_PROGRAMS;
        let m = find(fs, main, is_m5, [
            0x15381, 0x15371, 0x16098, 0x15301, 0x15309, 0x15311, 0x16429, 0x16060, 0x16461,
            0x16090, 0x160e0, 0x01499, 0x0a341, 0x1ca28, 0x10211, 0x10420, 0x14080,
        ])?;
        let s = find(fs, store, is_m5, [0x15381])?;
        let r = find(fs, resume, is_m5, [0x15381, 0x15371, 0x15309])?;
        let l = find(fs, load, is_m5, [0x15371, 0x15309])?;
        let (store_pipeline_2, aux_control, scissor, dbias, sp2, rp2, lp2) =
            if is_m5 && !g17p_regs {
                let [sp, aux] = find(fs, main, true, [0x153b9, 0x0a741])?;
                (
                    sp, aux, 0, 0,
                    find(fs, store, true, [0x153b9])?[0],
                    find(fs, resume, true, [0x153b9])?[0],
                    find(fs, load, true, [0x153b9])?[0],
                )
            } else {
                let [sc, db] = find(fs, main, is_m5, [0x15109, 0x15101])?;
                (0, 0, sc, db, 0, 0, 0)
            };
        Some(Self {
            eot_va: m[0], store_pipeline_2, bg_va: m[1], heapmeta: m[2], scissor, dbias,
            depth_clear: m[3], stencil_clear: m[4], occlusion: m[5], tilemap: m[6],
            layermeta: m[7], aux_fb: [m[8], m[9]], ids: [m[10], m[11], m[12]],
            pm_scratch: m[13], aux_control, key: [m[14], m[15]], frag_status: m[16],
            partial: PartialOffsets {
                store_eot_va: s[0], store_pipeline_2: sp2, resume_eot_va: r[0],
                resume_pipeline_2: rp2, resume_bg_va: r[1], resume_stencil: r[2],
                load_bg_va: l[0], load_stencil: l[1], load_pipeline_2: lp2,
            },
        })
    }
}

#[inline(always)]
fn put32(out: &mut [u8], at: usize, value: u32) {
    out[at..at + 4].copy_from_slice(&value.to_le_bytes());
}

#[inline(always)]
fn put64(out: &mut [u8], at: usize, value: u64) {
    out[at..at + 8].copy_from_slice(&value.to_le_bytes());
}

#[inline(always)]
fn put64_all(out: &mut [u8], offs: &[u16], value: u64) {
    for &o in offs {
        put64(out, usize::from(o), value);
    }
}

/// Write per-render fields of `a` into a pair's commands with stores only (WC-safe).
#[inline(never)]
fn patch_pair(
    variant: Variant,
    ta_off: &TaOffsets,
    fs_off: &FragOffsets,
    ta: &mut [u8],
    fs: &mut [u8; FRAGMENT_BYTES],
    a: &SksmRenderArgs<'_>,
) {
    let (is_m5, is_v26b123) = (variant.is_m5(), variant.is_v25g83());
    let v = cmd::SksmRenderDynamic::new(a, is_m5, is_v26b123);
    let p = a.pkt;
    let at = usize::from;

    put64(ta, 0x04, v.ta_sequence);
    put64(ta, 0x10, a.kick_record_va);
    put64(ta, 0x28, a.scene_va);
    if !is_m5 {
        put32(ta, 0x48, v.ta_ordinal_term);
    }
    put64(ta, TA_PROGRAM + PROGRAM_AREA, a.ta_desc_low_va + TA_PROGRAM as u64);
    put64_all(ta, &ta_off.tilemap, v.tilemap);
    put64_all(ta, &ta_off.heapmeta, v.heapmeta);
    put64_all(ta, &ta_off.deflake_stream, v.deflake_stream);
    put64_all(ta, &ta_off.deflake_aux, v.deflake_aux);
    put64(ta, at(ta_off.deflake), v.deflake);
    put64(ta, at(ta_off.vdm), v.vdm);
    if is_v26b123 {
        put64(ta, at(ta_off.gtp4), cmd::compact_va(a.gtp_va[4]));
        put64(ta, at(ta_off.gtp5), cmd::compact_va(a.gtp_va[5]));
        put64_all(ta, &ta_off.gtp6, cmd::compact_va(a.gtp_va[6]) & !127);
        put64(ta, at(ta_off.gtp7), cmd::compact_va(a.gtp_va[7]));
    }
    put64_all(ta, &ta_off.layermeta, v.ta_layermeta);
    put64_all(ta, &ta_off.pm_scratch, a.pm_scratch);
    put64(ta, at(ta_off.pm_metric), a.pm_metric);
    put64_all(ta, &ta_off.ids, a.ta_ids);
    put64_all(ta, &ta_off.key, v.key);
    put64(ta, at(ta_off.ta_status), a.ta_status_va | 1);
    put32(ta, 0x7a0, a.stamp_val);
    put32(ta, 0x7a4, u32::from(!is_v26b123 && a.fragment_busy));
    put64(ta, 0x7a8, a.fs_kick_ts & 0x00ff_ffff_ffff);
    ta[0x7b0] = a.pass_seq;
    ta[0x7b1] = a.pass_seq;
    if is_m5 {
        put64(ta, 0x7d6, v.deflake_stream);
    } else {
        put32(ta, 0x7d6, v.deflake_stream as u32);
    }
    put32(ta, 0x86e, (a.ta_ids >> 32) as u32);
    if !is_m5 {
        put64(ta, 0x87a, p.sampler_heap);
        put32(ta, 0x882, p.sampler_count);
        put32(ta, 0x886, v.sampler_max);
    }
    put32(ta, 0x8b6, a.stamp_val);
    if is_m5 {
        put32(ta, 0x8be, a.render_channel);
        put32(ta, 0x8c2, 0);
    } else {
        put32(ta, 0x8c2, u32::from(a.ta_notify));
    }
    put64(ta, 0x8c6, v.ta_completion);
    put64(ta, 0x8ce, a.ta_ids & 0xffff_ffff);
    if !is_m5 {
        put32(ta, 0x8d6, a.ordinal as u32);
    }
    put64(ta, 0x8fe, a.timestamp_va);
    let tail_shift = if a.j813 { 6 } else { 0 };
    if is_m5 {
        put64(ta, 0x906, a.timestamp_va + 8);
        put64(ta, 0x937 + tail_shift, v.tail_descriptor);
        put64(ta, 0x93f + tail_shift, a.ta_usage_fw_va);
    } else {
        let (b0, b1) = if a.ordinal == 0 { (0xd0, 0x91) } else { (0, 0) };
        ta[0x93e] = b0;
        ta[0x93f] = b1;
        put64(ta, 0x945, a.ta_status_va);
    }

    put64(fs, 0x04, v.fs_sequence);
    put64(fs, 0x20, a.kick_record_va);
    put64(fs, 0x30, a.scene_va);
    put64(fs, 0x40, a.tilemap_va);
    fs[0x90] = a.pass_seq;
    for base in FRAGMENT_PROGRAMS {
        put64(fs, base + PROGRAM_AREA, a.fs_desc_low_va + base as u64);
    }
    put64(fs, at(fs_off.eot_va), v.eot_va);
    if fs_off.store_pipeline_2 != 0 {
        put64(fs, at(fs_off.store_pipeline_2), v.eot_va);
    }
    put64(fs, at(fs_off.bg_va), v.bg_va);
    put64(fs, at(fs_off.heapmeta), a.heapmeta_va);
    if fs_off.scissor != 0 {
        put64(fs, at(fs_off.scissor), p.isp_scissor_base);
    }
    if fs_off.dbias != 0 {
        put64(fs, at(fs_off.dbias), p.isp_dbias_base);
    }
    put64(fs, at(fs_off.depth_clear), u64::from(p.depth_clear_value));
    put64(fs, at(fs_off.stencil_clear), v.stencil_word);
    put64(fs, at(fs_off.occlusion), p.isp_oclqry_base);
    put64(fs, at(fs_off.tilemap), a.tilemap_va);
    put64(fs, at(fs_off.layermeta), v.fs_layermeta);
    put64_all(fs, &fs_off.aux_fb, a.aux_fb_va);
    put64_all(fs, &fs_off.ids, a.fs_ids);
    put64(fs, at(fs_off.pm_scratch), a.pm_scratch);
    if fs_off.aux_control != 0 {
        put64(fs, at(fs_off.aux_control), if a.j813 { 0 } else { a.fs_aux_control });
    }
    put64_all(fs, &fs_off.key, v.key);
    put64(fs, at(fs_off.frag_status), a.fs_status_va | 1);
    let po = &fs_off.partial;
    put64(fs, at(po.store_eot_va), v.peot_va);
    put64(fs, at(po.resume_eot_va), v.peot_va);
    put64(fs, at(po.resume_bg_va), v.pbg_va);
    put64(fs, at(po.resume_stencil), v.stencil_word);
    put64(fs, at(po.load_bg_va), v.pbg_va);
    put64(fs, at(po.load_stencil), v.stencil_word);
    if po.store_pipeline_2 != 0 {
        put64(fs, at(po.store_pipeline_2), v.peot_va);
    }
    if po.resume_pipeline_2 != 0 {
        put64(fs, at(po.resume_pipeline_2), v.peot_va);
    }
    if po.load_pipeline_2 != 0 {
        put64(fs, at(po.load_pipeline_2), v.eot_va);
    }
    put64(fs, 0x1d20, p.isp_dbias_base);
    put64(fs, 0x1d30, p.isp_scissor_base);
    put64(fs, 0x1d40, p.isp_oclqry_base);
    put64(fs, 0x1e80, v.bg_va);
    put64(fs, 0x1eb0, v.pbg_va);
    put64(fs, 0x1f7c, v.eot_va);
    put64(fs, 0x1f9c, v.peot_va);
    if is_m5 {
        put64(fs, 0x1fa8, v.zs_clear);
    } else {
        put32(fs, 0x1fa8, p.depth_clear_value);
    }
    put32(fs, 0x2108, (a.fs_ids >> 32) as u32);
    put32(fs, 0x2150, a.stamp_val);
    if is_m5 {
        put32(fs, 0x2158, a.render_channel);
        put32(fs, 0x215c, 0);
    } else if is_v26b123 {
        put32(fs, 0x215c, u32::from(a.ordinal == 0));
    }
    put64(fs, 0x2160, v.fs_completion);
    put64(fs, 0x2168, a.fs_ids & 0xffff_ffff);
    if is_m5 {
        put64(fs, 0x2198, a.timestamp_va + 16);
        put64(fs, 0x21a0, a.timestamp_va + 24);
        put64(fs, 0x21d9 + tail_shift, a.fs_usage_fw_va);
    } else {
        put32(fs, 0x2170, a.ordinal as u32);
        put64(fs, 0x2198, a.timestamp_va);
        put64(fs, 0x21a0, a.timestamp_va + 8);
        put64(fs, 0x21d7, a.fs_status_va);
        put64(fs, 0x21df, a.fs_status_fw_va);
    }
}

struct TemplateEntry {
    state: State,
    generation: u64,
    last_used: u64,
    key: Key,
    ta_off: TaOffsets,
    fs_off: FragOffsets,
    slots: (KickSlots, KickSlots),
    ta: [u8; TA_MAX_BYTES],
    fs: [u8; FRAGMENT_BYTES],
}

pub(crate) struct TemplateSlot {
    variant: Variant,
    next_generation: u64,
    use_clock: u64,
    last_hit: usize,
    tags: [u64; TEMPLATE_CACHE_ENTRIES],
    occupied: u128,
    slot_gen: [u64; RING_SLOTS_MAX],
    work_ta: [u8; TA_MAX_BYTES],
    work_fs: [u8; FRAGMENT_BYTES],
    verify_ta: [u8; TA_MAX_BYTES],
    verify_fs: [u8; FRAGMENT_BYTES],
    entries: [Option<KVBox<TemplateEntry>>; TEMPLATE_CACHE_ENTRIES],
}

impl TemplateSlot {
    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn new() -> Result<KVBox<Self>> {
        Self::new_for_variant(Variant::M5)
    }

    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn new_for(is_m5: bool) -> Result<KVBox<Self>> {
        Self::new_for_variant(if is_m5 { Variant::M5 } else { Variant::G17p })
    }

    pub(crate) fn new_for_variant(variant: Variant) -> Result<KVBox<Self>> {
        let t = KVBox::<Self>::new_uninit(GFP_KERNEL)?;
        let p = t.as_ptr().cast_mut();
        // SAFETY: all fields except `variant`/`entries` are valid zeroed; both written next.
        unsafe {
            core::ptr::write_bytes(p, 0, 1);
            core::ptr::addr_of_mut!((*p).variant).write(variant);
            core::ptr::addr_of_mut!((*p).entries).write([const { None }; TEMPLATE_CACHE_ENTRIES]);
            Ok(t.assume_init())
        }
    }

    #[inline]
    fn ta_len(&self) -> usize {
        if self.variant.is_m5() { TA_BYTES } else { G17P_TA_BYTES }
    }

    pub(crate) fn forget_slots(&mut self) {
        self.slot_gen = [0; RING_SLOTS_MAX];
    }

    fn lookup(&self, tag: u64, key: &Key) -> Option<usize> {
        let hit = |i: usize| {
            self.occupied & (1u128 << i) != 0
                && self.tags[i] == tag
                && self.entries[i].as_ref().is_some_and(|e| e.key == *key)
        };
        if hit(self.last_hit) {
            return Some(self.last_hit);
        }
        (0..TEMPLATE_CACHE_ENTRIES).find(|&i| hit(i))
    }

    fn victim(&mut self) -> Option<usize> {
        if let Some(i) = (0..TEMPLATE_CACHE_ENTRIES).find(|&i| self.occupied & (1u128 << i) == 0) {
            if self.entries[i].is_none() {
                let e = KVBox::<TemplateEntry>::new_uninit(GFP_KERNEL).ok()?;
                let p = e.as_ptr().cast_mut();
                // SAFETY: all fields except `state`/`slots` are valid zeroed; both written next.
                let e = unsafe {
                    core::ptr::write_bytes(p, 0, 1);
                    core::ptr::addr_of_mut!((*p).state).write(State::Empty);
                    core::ptr::addr_of_mut!((*p).slots).write(([None; 4], [None; 4]));
                    e.assume_init()
                };
                self.entries[i] = Some(e);
            }
            return Some(i);
        }
        (0..TEMPLATE_CACHE_ENTRIES)
            .filter_map(|i| Some((self.entries[i].as_ref()?.last_used, i)))
            .min()
            .map(|(_, i)| i)
    }

    fn clear(&mut self, i: usize) {
        if let Some(e) = self.entries[i].as_deref_mut() {
            e.state = State::Empty;
        }
        self.occupied &= !(1u128 << i);
        self.tags[i] = 0;
    }

    fn bump(counter: &mut u64) -> u64 {
        *counter = counter.wrapping_add(1).max(1);
        *counter
    }

    #[inline(never)]
    fn capture(&mut self, slot: usize, key: Key, tag: u64, slots: (KickSlots, KickSlots)) -> Path {
        let Some(v) = self.victim() else { return Path::Full };
        let ta_len = self.ta_len();
        let offsets = TaOffsets::discover(&self.work_ta[..ta_len], self.variant)
            .zip(FragOffsets::discover(&self.work_fs, self.variant.is_m5(), key.g17p_regs));
        let (Some((ta_off, fs_off)), Some(e)) = (offsets, self.entries[v].as_deref_mut()) else {
            self.clear(v);
            return Path::Unmapped;
        };
        e.ta[..ta_len].copy_from_slice(&self.work_ta[..ta_len]);
        e.fs.copy_from_slice(&self.work_fs);
        e.key = key;
        e.ta_off = ta_off;
        e.fs_off = fs_off;
        e.slots = slots;
        e.generation = Self::bump(&mut self.next_generation);
        e.last_used = Self::bump(&mut self.use_clock);
        e.state = State::Pending;
        self.slot_gen[slot] = e.generation;
        self.tags[v] = tag;
        self.occupied |= 1u128 << v;
        self.last_hit = v;
        Path::Full
    }

    #[inline(never)]
    fn encode_full(&mut self, a: &SksmRenderArgs<'_>) -> (KickSlots, KickSlots) {
        match self.variant {
            Variant::M5 => {
                cmd::encode_sksm_render_m5(&mut self.work_ta[..TA_BYTES], &mut self.work_fs, a)
            }
            Variant::G17p => {
                cmd::encode_sksm_render_g17p(&mut self.work_ta[..G17P_TA_BYTES], &mut self.work_fs, a)
            }
            Variant::V25g83 { ta_mode_1 } => cmd::encode_sksm_render_v25g83_with(
                &mut self.work_ta[..G17P_TA_BYTES],
                &mut self.work_fs,
                a,
                ta_mode_1,
            ),
        }
    }
}

#[inline(never)]
pub(crate) fn encode(
    ta: &mut [u8; TA_BYTES],
    fs: &mut [u8; FRAGMENT_BYTES],
    slot: usize,
    a: &SksmRenderArgs<'_>,
    tpl: &mut TemplateSlot,
) -> ((KickSlots, KickSlots), Path) {
    encode_slice(&mut ta[..], fs, slot, a, tpl)
}

#[inline(never)]
pub(crate) fn encode_g17p(
    ta: &mut [u8; G17P_TA_BYTES],
    fs: &mut [u8; FRAGMENT_BYTES],
    slot: usize,
    a: &SksmRenderArgs<'_>,
    tpl: &mut TemplateSlot,
) -> ((KickSlots, KickSlots), Path) {
    encode_slice(&mut ta[..], fs, slot, a, tpl)
}

fn encode_slice(
    ta: &mut [u8],
    fs: &mut [u8; FRAGMENT_BYTES],
    slot: usize,
    a: &SksmRenderArgs<'_>,
    tpl: &mut TemplateSlot,
) -> ((KickSlots, KickSlots), Path) {
    let (ta_len, variant) = (tpl.ta_len(), tpl.variant);
    let key = Key::new(a, variant);
    let tag = key.tag();
    let Some((i, slot)) = tpl.lookup(tag, &key).zip((slot < RING_SLOTS_MAX).then_some(slot)) else {
        let out = tpl.encode_full(a);
        ta[..ta_len].copy_from_slice(&tpl.work_ta[..ta_len]);
        fs.copy_from_slice(&tpl.work_fs);
        if slot >= RING_SLOTS_MAX {
            return (out, Path::Full);
        }
        tpl.slot_gen[slot] = 0;
        return (out, tpl.capture(slot, key, tag, out));
    };
    tpl.last_hit = i;
    let now = TemplateSlot::bump(&mut tpl.use_clock);
    let Some(e) = tpl.entries[i].as_deref_mut() else {
        return (tpl.encode_full(a), Path::Full);
    };
    e.last_used = now;
    match e.state {
        State::Admitted if tpl.slot_gen[slot] == e.generation => {
            patch_pair(variant, &e.ta_off, &e.fs_off, &mut ta[..ta_len], fs, a);
            (e.slots, Path::Patched)
        }
        State::Admitted => {
            patch_pair(variant, &e.ta_off, &e.fs_off, &mut e.ta[..ta_len], &mut e.fs, a);
            ta[..ta_len].copy_from_slice(&e.ta[..ta_len]);
            fs.copy_from_slice(&e.fs);
            tpl.slot_gen[slot] = e.generation;
            (e.slots, Path::Patched)
        }
        State::Pending => {
            tpl.verify_ta[..ta_len].copy_from_slice(&e.ta[..ta_len]);
            tpl.verify_fs.copy_from_slice(&e.fs);
            let (ta_off, fs_off, generation, seen) = (e.ta_off, e.fs_off, e.generation, e.slots);
            patch_pair(
                variant, &ta_off, &fs_off, &mut tpl.verify_ta[..ta_len], &mut tpl.verify_fs, a,
            );
            let out = tpl.encode_full(a);
            ta[..ta_len].copy_from_slice(&tpl.work_ta[..ta_len]);
            fs.copy_from_slice(&tpl.work_fs);
            let same = tpl.verify_ta[..ta_len] == tpl.work_ta[..ta_len]
                && tpl.verify_fs == tpl.work_fs
                && seen == out;
            let (state, slot_gen, path) = if same {
                (State::Admitted, generation, Path::Verified)
            } else {
                (State::Rejected, 0, Path::Mismatch)
            };
            if let Some(e) = tpl.entries[i].as_deref_mut() {
                e.state = state;
            }
            tpl.slot_gen[slot] = slot_gen;
            (out, path)
        }
        State::Rejected | State::Empty => {
            let out = tpl.encode_full(a);
            ta[..ta_len].copy_from_slice(&tpl.work_ta[..ta_len]);
            fs.copy_from_slice(&tpl.work_fs);
            tpl.slot_gen[slot] = 0;
            (out, Path::Full)
        }
    }
}

pub(crate) const CL_COMP_SLOTS: usize = 64;
pub(crate) const CL_COMP_WORK_BYTES: usize = 0xc00;
pub(crate) const CL_COMP_SEQ_BYTES: usize = 0x300;

pub(crate) const CL_R_SLOTS: usize = crate::vm::CLASSIC_RENDER_SLOTS;
pub(crate) const CL_R_SCENE_BYTES: usize = 0x800;
pub(crate) const CL_R_TA_WORK_BYTES: usize = 0x940;
pub(crate) const CL_R_TA_SEQ_BYTES: usize = 0x300;
pub(crate) const CL_R_FS_WORK_BYTES: usize = 0xca0;
pub(crate) const CL_R_FS_SEQ_BYTES: usize = 0x380;

const CL_MAX_ATT: usize = 16;

fn find_classic_reg<const N: usize>(
    w: &[u8], base: usize, count_off: usize, want: [u32; N],
) -> Option<[u16; N]> {
    let count = u16::from_le_bytes(w.get(count_off..count_off + 2)?.try_into().ok()?) as usize;
    if base + count * REGISTER_BYTES > w.len() {
        return None;
    }
    let mut found = [None; N];
    for i in 0..count {
        let at = base + i * REGISTER_BYTES;
        let reg = u32::from_le_bytes(w.get(at..at + 4)?.try_into().ok()?);
        if let Some(j) = (0..N).find(|&j| want[j] == reg && found[j].is_none()) {
            found[j] = Some(u16::try_from(at + 4).ok()?);
        }
    }
    let mut out = [0u16; N];
    for (o, f) in out.iter_mut().zip(found) {
        *o = f?;
    }
    Some(out)
}

#[derive(Clone, Copy, PartialEq, Eq)]
struct ClassicCompKey {
    desc_low_va: u64,
    desc_fw_va: u64,
    seq_fw_va: u64,
    qinfo_fw_va: u64,
    notifier_fw_va: u64,
    fw_stamp_va: u64,
    stats_fw_va: u64,
    descriptor_fw_va: u64,
    counter_fw_va: u64,
    its_fw_va: u64,
    aux_fw_va: u64,
    aux_gva: u64,
    context_store_gva: u64,
    pool_state_gva: u64,
    page_list_gva: u64,
    usc_exec_base: u64,
    preempt_va: u64,
    stamp_va: u64,
    ts_start_va: u64,
    ts_end_va: u64,
    context_id: u32,
    event_slot: u32,
    uma_slot: u32,
    is_g15s: bool,
    classic_ptr: usize,
    ray: crate::rt::ComputeRay,
}

impl ClassicCompKey {
    fn new(p: &cmd::ComputeEncodeParams) -> Option<Self> {
        let cmd::ComputeEncodeParams {
            desc_low_va, desc_fw_va, seq_fw_va, qinfo_fw_va, notifier_fw_va, fw_stamp_va,
            stats_fw_va, descriptor_fw_va, counter_fw_va, its_fw_va, aux_fw_va, aux_gva,
            context_store_gva, pool_state_gva, page_list_gva, cdm_base_va: _, cdm_end_va: _,
            sampler_heap_va: _, sampler_count: _, usc_exec_base, preempt_va, stamp_va,
            ts_start_va, ts_end_va, context_id, stamp_val: _, event_slot, uma_slot,
            compute_index: _, binding_generation: _, is_g15s, classic, ray,
        } = *p;
        if notifier_fw_va == 0 || descriptor_fw_va == 0 || seq_fw_va == 0
            || fw_stamp_va == 0 || its_fw_va == 0
        {
            return None;
        }
        Some(Self {
            desc_low_va, desc_fw_va, seq_fw_va, qinfo_fw_va, notifier_fw_va, fw_stamp_va,
            stats_fw_va, descriptor_fw_va, counter_fw_va, its_fw_va, aux_fw_va, aux_gva,
            context_store_gva, pool_state_gva, page_list_gva, usc_exec_base, preempt_va,
            stamp_va, ts_start_va, ts_end_va, context_id, event_slot, uma_slot, is_g15s,
            classic_ptr: classic.map_or(0, |c| c as *const _ as usize),
            ray,
        })
    }
}

/// Per-slot self-verifying template cache for Classic 27.2 compute work + microsequence buffers.
pub(crate) struct ClassicComputeTemplate {
    states: [State; CL_COMP_SLOTS],
    keys: [ClassicCompKey; CL_COMP_SLOTS],
    cdm_off: [u16; CL_COMP_SLOTS],
    verify_w: [u8; CL_COMP_WORK_BYTES],
    verify_s: [u8; CL_COMP_SEQ_BYTES],
}

impl ClassicComputeTemplate {
    pub(crate) fn new() -> Result<KVBox<Self>> {
        let t = KVBox::<Self>::new_uninit(GFP_KERNEL)?;
        let p = t.as_ptr().cast_mut();
        // SAFETY: `State::Empty == 0`; all key/offset/verify fields are valid when zeroed.
        unsafe {
            core::ptr::write_bytes(p, 0, 1);
            Ok(t.assume_init())
        }
    }

    #[inline]
    pub(crate) fn invalidate_all(&mut self) {
        self.states = [State::Empty; CL_COMP_SLOTS];
    }

    #[inline]
    fn patch_compute(w: &mut [u8], s: &mut [u8], cdm_off: usize, p: &cmd::ComputeEncodeParams) {
        let cmd_id = (u64::from(p.compute_index) << 32) | 1;
        let sampler_n1 = if p.sampler_count == 0 { 0 } else { p.sampler_count.saturating_add(1) };
        put64(w, cdm_off, p.cdm_base_va);
        // Zero full firmware-writable spans inside the already-dirty ranges.
        w[0x76c..0x798].fill(0);
        w[0x7dc..0x7e8].fill(0);
        put64(w, 0x7ec, p.sampler_heap_va);
        put32(w, 0x7f4, p.sampler_count);
        put32(w, 0x7f8, sampler_n1);
        put64(w, 0x7a0, p.cdm_end_va.saturating_sub(4));
        put32(w, 0x810, p.stamp_val);
        put64(w, 0x820, cmd_id);
        w[0x82c..0x834].fill(0);
        put64(w, 0x834, p.its_fw_va);
        put64(w, 0x83c, p.its_fw_va + 8);
        put64(w, 0x88b, u64::from(p.binding_generation));
        w[0x893..0x8c0].fill(0);
        put32(w, 0x900 + 0x038, p.compute_index);
        put32(w, 0x900 + 0x28c, p.stamp_val);
        put32(s, 0x038, p.compute_index);
        put32(s, 0x28c, p.stamp_val);
    }

    #[inline(never)]
    pub(crate) fn encode(
        &mut self,
        slot: usize,
        w: &mut [u8],
        s: &mut [u8],
        p: &cmd::ComputeEncodeParams,
        mut clean_w: impl FnMut(usize, usize),
        mut clean_s: impl FnMut(usize, usize),
    ) -> Path {
        let Some(key) = (slot < CL_COMP_SLOTS).then(|| ClassicCompKey::new(p)).flatten() else {
            cmd::encode_classic_compute(w, Some(s), p);
            clean_w(0, CL_COMP_WORK_BYTES);
            clean_s(0, CL_COMP_SEQ_BYTES);
            return Path::Full;
        };
        if self.keys[slot] != key || self.states[slot] == State::Empty {
            cmd::encode_classic_compute(w, Some(s), p);
            clean_w(0, CL_COMP_WORK_BYTES);
            clean_s(0, CL_COMP_SEQ_BYTES);
            if let Some([cdm_off]) = find_classic_reg(w, 0x020, 0x728, [0x1a420]) {
                self.keys[slot] = key;
                self.cdm_off[slot] = cdm_off;
                self.states[slot] = State::Pending;
            } else {
                self.states[slot] = State::Rejected;
            }
            return Path::Full;
        }
        match self.states[slot] {
            State::Admitted => {
                let cdm_off = self.cdm_off[slot] as usize;
                Self::patch_compute(w, s, cdm_off, p);
                clean_w(cdm_off, 8);
                clean_w(0x76c, 0x90);
                clean_w(0x800, 0xc0);
                clean_w(0x938, 4);
                clean_w(0xb8c, 4);
                clean_s(0x038, 4);
                clean_s(0x28c, 4);
                Path::Patched
            }
            State::Pending => {
                let cdm_off = self.cdm_off[slot] as usize;
                Self::patch_compute(w, s, cdm_off, p);
                cmd::encode_classic_compute(&mut self.verify_w, Some(&mut self.verify_s), p);
                let ok = w[..CL_COMP_WORK_BYTES] == self.verify_w[..]
                    && s[..CL_COMP_SEQ_BYTES] == self.verify_s[..];
                if ok {
                    self.states[slot] = State::Admitted;
                    clean_w(0, CL_COMP_WORK_BYTES);
                    clean_s(0, CL_COMP_SEQ_BYTES);
                    Path::Verified
                } else {
                    w[..CL_COMP_WORK_BYTES].copy_from_slice(&self.verify_w);
                    s[..CL_COMP_SEQ_BYTES].copy_from_slice(&self.verify_s);
                    clean_w(0, CL_COMP_WORK_BYTES);
                    clean_s(0, CL_COMP_SEQ_BYTES);
                    self.states[slot] = State::Rejected;
                    Path::Mismatch
                }
            }
            State::Rejected | State::Empty => {
                cmd::encode_classic_compute(w, Some(s), p);
                clean_w(0, CL_COMP_WORK_BYTES);
                clean_s(0, CL_COMP_SEQ_BYTES);
                Path::Full
            }
        }
    }
}

#[derive(Clone, Copy, PartialEq, Eq)]
struct ClassicRenderStaticRefs {
    ta_notifier: u64,
    fs_notifier: u64,
    qinfo: [u64; 2],
    user_stamp: [u64; 2],
    fw_stamp: [u64; 2],
    uma_mgr: u64,
    uma_aux: [u64; 2],
    uma_gpu: u64,
    pb_mgr: u64,
    pb_init_blocks: u32,
    parameter_id: u32,
    activity: [u64; 2],
    usc_base: u64,
    event: [u32; 2],
}

#[derive(Clone, Copy, PartialEq, Eq)]
struct ClassicRenderKey {
    is_g15s: bool,
    fs_uma_ptc: u64,
    asid: u32,
    rrefs: ClassicRenderStaticRefs,
    prefs: cmd::ClassicPassRefs,
    geo: cmd::ClassicGeometry,
    cl: Option<cmd::ClassicClusterLayout>,
    ray: [crate::rt::StageRay; 2],
    surfaces: [u64; 4],
    controls: [u64; 3],
    pass: [u32; 10],
    shape: [u16; 3],
    utile: [u8; 2],
    shader_specs: [u64; 4],
    shader_offs: [u32; 4],
    att_count: u8,
    atts: [(u64, u64); CL_MAX_ATT],
}

impl ClassicRenderKey {
    #[allow(clippy::too_many_arguments)]
    #[inline(never)]
    fn write_into(
        &mut self,
        is_g15s: bool,
        fs_uma_ptc: u64,
        asid: u32,
        r: &cmd::ClassicRenderRefs,
        prefs: &cmd::ClassicPassRefs,
        pkt: &uapi::drm_aurora_pkt_render,
        geo: &cmd::ClassicGeometry,
        cl: Option<&cmd::ClassicClusterLayout>,
        ray: &[crate::rt::StageRay; 2],
        atts_in: &[(u64, u64)],
    ) {
        let cmd::ClassicRenderRefs {
            ta_notifier, fs_notifier, qinfo, user_stamp, fw_stamp, uma_mgr, uma_aux, uma_gpu,
            pb_mgr, pb_init_blocks, parameter_id, activity, counter: _, uma_submitted: _,
            uuid: _, usc_base, event, binding_generation: _,
        } = *r;
        let uapi::drm_aurora_pkt_render {
            ta_prior_render: _, ta_prior_compute: _, frag_prior_render: _, frag_prior_compute: _,
            vdm_ctrl_stream_base: _, isp_scissor_base: _, isp_dbias_base: _, isp_oclqry_base: _,
            depth_base, depth_comp_base, stencil_base, stencil_comp_base, zls_ctrl, ppp_ctrl,
            ppp_multisamplectl, render_flags, width_px, height_px, layers, samples,
            sample_size_bytes, utile_width_px, utile_height_px, isp_merge_upper_x,
            isp_merge_upper_y, isp_zls_pixels, depth_stride_bytes, depth_comp_stride_bytes,
            stencil_stride_bytes, stencil_comp_stride_bytes, depth_clear_value: _,
            isp_bgobjvals: _, bg, eot, partial_bg, partial_eot, sampler_heap: _,
            sampler_count: _, pad_sampler: _,
        } = *pkt;
        self.is_g15s = is_g15s;
        self.fs_uma_ptc = fs_uma_ptc;
        self.asid = asid;
        self.rrefs = ClassicRenderStaticRefs {
            ta_notifier, fs_notifier, qinfo, user_stamp, fw_stamp, uma_mgr, uma_aux, uma_gpu,
            pb_mgr, pb_init_blocks, parameter_id, activity, usc_base, event,
        };
        self.prefs = *prefs;
        self.geo = *geo;
        // `cl.ct` rotates across slices of the shared CT buffer per pass; patch it in place
        // instead of keying on it so clustered passes hit the template cache.
        self.cl = cl.map(|c| cmd::ClassicClusterLayout { ct: 0, ..*c });
        self.ray = *ray;
        self.surfaces = [depth_base, depth_comp_base, stencil_base, stencil_comp_base];
        self.controls = [zls_ctrl, ppp_ctrl, ppp_multisamplectl];
        self.pass = [
            render_flags, width_px, height_px, isp_merge_upper_x, isp_merge_upper_y,
            isp_zls_pixels, depth_stride_bytes, depth_comp_stride_bytes, stencil_stride_bytes,
            stencil_comp_stride_bytes,
        ];
        self.shape = [layers, samples, sample_size_bytes];
        self.utile = [utile_width_px, utile_height_px];
        self.shader_specs = [bg.rsrc_spec, eot.rsrc_spec, partial_bg.rsrc_spec, partial_eot.rsrc_spec];
        self.shader_offs = [bg.usc_offset, eot.usc_offset, partial_bg.usc_offset, partial_eot.usc_offset];
        let n = atts_in.len().min(CL_MAX_ATT);
        self.att_count = n as u8;
        self.atts[..n].copy_from_slice(&atts_in[..n]);
        self.atts[n..].fill((0, 0));
    }
}

#[derive(Clone, Copy, Default)]
struct ClassicRenderOffsets {
    ta_ct: [u16; 2],
    ta_ct_min: u16,
    ta_ct_len: u16,
    ta_vdm: u16,
    ta_uuid: [u16; 3],
    ta_uuid_min: u16,
    ta_uuid_len: u16,
    fs_sc: u16,
    fs_db: u16,
    fs_dclear: u16,
    fs_bgobj: u16,
    fs_oc: u16,
    fs_dyn_min: u16,
    fs_dyn_len: u16,
    fs_uuid: [u16; 3],
    fs_uuid_min: u16,
    fs_uuid_len: u16,
}

impl ClassicRenderOffsets {
    fn discover(ta_w: &[u8], fs_w: &[u8]) -> Option<Self> {
        let [ta_vdm, tu0, tu1, tu2] =
            find_classic_reg(ta_w, 0x40, 0x748, [0x1c880, 0x1ca10, 0x14a1, 0xa349])?;
        let (ta_ct, ta_ct_min, ta_ct_len) =
            match find_classic_reg(ta_w, 0x40, 0x748, [0x1c041, 0x1c9d0]) {
                Some([c0, c1]) => {
                    let lo = c0.min(c1);
                    let hi = c0.max(c1) + 8;
                    ([c0, c1], lo, hi - lo)
                }
                None => ([0, 0], 0, 0),
            };
        let [fs_sc, fs_db, fs_dclear, fs_bgobj, fs_oc, fu0, fu1, fu2] = find_classic_reg(
            fs_w,
            0x80,
            0x788,
            [0x15109, 0x15101, 0x15301, 0x15309, 0x15311, 0x160e0, 0x1499, 0xa341],
        )?;
        let span3 = |a: [u16; 3]| (a[0].min(a[1]).min(a[2]), a[0].max(a[1]).max(a[2]) + 8);
        let (ta_uuid_min, ta_uuid_end) = span3([tu0, tu1, tu2]);
        let (fs_uuid_min, fs_uuid_end) = span3([fu0, fu1, fu2]);
        let fs_dyn_min = fs_sc.min(fs_db).min(fs_dclear).min(fs_bgobj).min(fs_oc);
        let fs_dyn_end = fs_sc.max(fs_db).max(fs_dclear).max(fs_bgobj).max(fs_oc) + 8;
        Some(Self {
            ta_ct,
            ta_ct_min,
            ta_ct_len,
            ta_vdm,
            ta_uuid: [tu0, tu1, tu2],
            ta_uuid_min,
            ta_uuid_len: ta_uuid_end - ta_uuid_min,
            fs_sc,
            fs_db,
            fs_dclear,
            fs_bgobj,
            fs_oc,
            fs_dyn_min,
            fs_dyn_len: fs_dyn_end - fs_dyn_min,
            fs_uuid: [fu0, fu1, fu2],
            fs_uuid_min,
            fs_uuid_len: fs_uuid_end - fs_uuid_min,
        })
    }
}

/// Per-slot self-verifying template cache for Classic 27.2 render (scene + TA + FS).
pub(crate) struct ClassicRenderTemplate {
    states: [State; CL_R_SLOTS],
    keys: [ClassicRenderKey; CL_R_SLOTS],
    scratch_key: ClassicRenderKey,
    offs: [ClassicRenderOffsets; CL_R_SLOTS],
    verify_sc: [u8; CL_R_SCENE_BYTES],
    verify_ta_w: [u8; CL_R_TA_WORK_BYTES],
    verify_ta_s: [u8; CL_R_TA_SEQ_BYTES],
    verify_fs_w: [u8; CL_R_FS_WORK_BYTES],
    verify_fs_s: [u8; CL_R_FS_SEQ_BYTES],
}

impl ClassicRenderTemplate {
    pub(crate) fn new() -> Result<KVBox<Self>> {
        let t = KVBox::<Self>::new_uninit(GFP_KERNEL)?;
        let p = t.as_ptr().cast_mut();
        // SAFETY: `State::Empty == 0`; all key/offset/verify fields are valid when zeroed.
        unsafe {
            core::ptr::write_bytes(p, 0, 1);
            Ok(t.assume_init())
        }
    }

    #[inline]
    pub(crate) fn invalidate_all(&mut self) {
        self.states = [State::Empty; CL_R_SLOTS];
    }

    #[inline]
    pub(crate) fn invalidate_from(&mut self, start: usize) {
        if start < CL_R_SLOTS {
            self.states[start..].fill(State::Empty);
        }
    }

    #[allow(clippy::too_many_arguments)]
    #[inline]
    fn patch_render(
        sc: &mut [u8],
        ta_w: &mut [u8],
        ta_s: &mut [u8],
        fs_w: &mut [u8],
        fs_s: &mut [u8],
        o: &ClassicRenderOffsets,
        is_g15s: bool,
        r: &cmd::ClassicRenderRefs,
        prefs: &cmd::ClassicPassRefs,
        pkt: &uapi::drm_aurora_pkt_render,
        cl: Option<&cmd::ClassicClusterLayout>,
        target: u32,
    ) {
        let uuid64 = u64::from(r.uuid);
        let bgobjvals = u64::from(cmd::isp_bgobjvals(pkt));
        let ts_start: usize = if is_g15s { 0x1e4 } else { 0x1ec };
        let f: usize = if is_g15s { 0x280 } else { 0x288 };

        // Scrub full firmware-writable spans; `sc[0x300..0x340]` is already zero because
        // `init_buffer` resets the slot to `State::Empty` and runs `encode_full`.
        sc[0x048..0x300].fill(0);
        cmd::encode_classic_barrier(
            &mut sc[0x340..0x380], r.fw_stamp[0], target, r.event[0], target, false,
        );
        put64(sc, 0x500, r.uma_submitted);
        sc[0x600..0x640].fill(0);

        put64(ta_w, 0x04, r.counter[0]);
        if o.ta_ct_len != 0 {
            let ct_word = cl.map_or(0, |c| cmd::compact_va(c.ct));
            for &at in &o.ta_ct {
                put64(ta_w, at as usize, ct_word);
            }
        }
        put64(ta_w, o.ta_vdm as usize, cmd::compact_va(pkt.vdm_ctrl_stream_base) & !3);
        for &at in &o.ta_uuid {
            put64(ta_w, at as usize, uuid64);
        }
        put32(ta_w, 0x780, target);
        ta_w[0x784..0x7a8].fill(0);
        ta_w[0x7b0..0x878].fill(0);
        put32(ta_w, 0x878 + 0x10, target);
        put32(ta_w, 0x878 + 0x20, r.uuid);
        ta_w[0x8a8..0x8c8].fill(0);
        put64(ta_w, 0x8c8, prefs.scene + 0x600);
        put64(ta_w, 0x8d0, prefs.scene + 0x608);
        put64(ta_w, 0x917, u64::from(r.binding_generation));
        ta_w[0x91f..0x940].fill(0);

        put32(ta_s, 0x07c, r.uuid);
        put64(ta_s, 0x190 + 0x28, r.counter[0]);
        put64(ta_s, 0x1cc + 0x44, uuid64);
        put64(ta_s, 0x1cc + 0x50 + 0x44, uuid64);
        put32(ta_s, 0x268 + 0x40, r.uuid);
        put32(ta_s, 0x268 + 0x50, target);

        put64(fs_w, 0x04, r.counter[1]);
        put64(fs_w, o.fs_sc as usize, pkt.isp_scissor_base & !3);
        put64(fs_w, o.fs_db as usize, pkt.isp_dbias_base & !3);
        put64(fs_w, o.fs_dclear as usize, u64::from(pkt.depth_clear_value));
        put64(fs_w, o.fs_bgobj as usize, bgobjvals);
        put64(fs_w, o.fs_oc as usize, pkt.isp_oclqry_base & !15);
        for &at in &o.fs_uuid {
            put64(fs_w, at as usize, uuid64);
        }
        put64(fs_w, 0x7a0, pkt.isp_dbias_base);
        put64(fs_w, 0x7b0, pkt.isp_scissor_base);
        put64(fs_w, 0x7c0, pkt.isp_oclqry_base);
        put64(fs_w, 0xa28, (bgobjvals << 32) | u64::from(pkt.depth_clear_value));
        fs_w[0xa58..0xbc0].fill(0);
        cmd::classic_put_segment_empty_tiles(fs_w, pkt);
        put32(fs_w, 0xbc0 + 0x10, target);
        put32(fs_w, 0xbc0 + 0x20, r.uuid);
        fs_w[0xbf0..0xc10].fill(0);
        put64(fs_w, 0xc10, prefs.scene + 0x620);
        put64(fs_w, 0xc18, prefs.scene + 0x628);
        put64(fs_w, 0xc5f, u64::from(r.binding_generation));
        fs_w[0xc67..0xc8b].fill(0);
        fs_w[0xc8c..0xca0].fill(0);

        put32(fs_s, 0x0a0, r.uuid);
        put64(fs_s, 0x1b0 + 0x28, r.counter[1]);
        put64(fs_s, ts_start + 0x44, uuid64);
        put64(fs_s, ts_start + 0x50 + 0x44, uuid64);
        put32(fs_s, f + 0x04, r.uuid);
        put32(fs_s, f + 0x14, target);
    }

    #[allow(clippy::too_many_arguments)]
    #[inline(never)]
    fn encode_full(
        sc: &mut [u8],
        ta_w: &mut [u8],
        ta_s: &mut [u8],
        fs_w: &mut [u8],
        fs_s: &mut [u8],
        is_g15s: bool,
        fs_uma_ptc: u64,
        r: &cmd::ClassicRenderRefs,
        prefs: &cmd::ClassicPassRefs,
        pkt: &uapi::drm_aurora_pkt_render,
        geo: &cmd::ClassicGeometry,
        cl: Option<&cmd::ClassicClusterLayout>,
        asid: u32,
        target: u32,
        init_buffer: bool,
        ray: &[crate::rt::StageRay; 2],
        atts: &[(u64, u64)],
    ) {
        cmd::encode_classic_scene(sc, r, prefs, asid, target, init_buffer);
        cmd::encode_classic_ta_v26(ta_w, ta_s, is_g15s, r, prefs, pkt, geo, cl, asid, target, &ray[0]);
        cmd::encode_classic_fs_v26_for(
            fs_w, fs_s, is_g15s, fs_uma_ptc, r, prefs, pkt, geo, asid, target, &ray[1],
        );
        cmd::encode_classic_fs_attachments(fs_s, is_g15s, atts);
    }

    #[allow(clippy::too_many_arguments)]
    #[inline(never)]
    fn encode_cold(
        &mut self,
        slot: usize,
        sc: &mut [u8],
        ta_w: &mut [u8],
        ta_s: &mut [u8],
        fs_w: &mut [u8],
        fs_s: &mut [u8],
        fs_seq_bytes: usize,
        is_g15s: bool,
        fs_uma_ptc: u64,
        r: &cmd::ClassicRenderRefs,
        prefs: &cmd::ClassicPassRefs,
        pkt: &uapi::drm_aurora_pkt_render,
        geo: &cmd::ClassicGeometry,
        cl: Option<&cmd::ClassicClusterLayout>,
        asid: u32,
        target: u32,
        init_buffer: bool,
        ray: &[crate::rt::StageRay; 2],
        atts: &[(u64, u64)],
        clean_ta_w: &mut dyn FnMut(usize, usize),
        clean_ta_s: &mut dyn FnMut(usize, usize),
        clean_fs_w: &mut dyn FnMut(usize, usize),
        clean_fs_s: &mut dyn FnMut(usize, usize),
    ) -> Path {
        if slot >= CL_R_SLOTS || init_buffer {
            Self::encode_full(
                sc, ta_w, ta_s, fs_w, fs_s, is_g15s, fs_uma_ptc, r, prefs, pkt, geo, cl, asid,
                target, init_buffer, ray, atts,
            );
            if slot < CL_R_SLOTS {
                self.states[slot] = State::Empty;
            }
            clean_ta_w(0, CL_R_TA_WORK_BYTES);
            clean_ta_s(0, CL_R_TA_SEQ_BYTES);
            clean_fs_w(0, CL_R_FS_WORK_BYTES);
            clean_fs_s(0, fs_seq_bytes);
            return Path::Full;
        }
        if self.keys[slot] != self.scratch_key || self.states[slot] == State::Empty {
            Self::encode_full(
                sc, ta_w, ta_s, fs_w, fs_s, is_g15s, fs_uma_ptc, r, prefs, pkt, geo, cl, asid,
                target, init_buffer, ray, atts,
            );
            clean_ta_w(0, CL_R_TA_WORK_BYTES);
            clean_ta_s(0, CL_R_TA_SEQ_BYTES);
            clean_fs_w(0, CL_R_FS_WORK_BYTES);
            clean_fs_s(0, fs_seq_bytes);
            if let Some(o) = ClassicRenderOffsets::discover(ta_w, fs_w) {
                self.keys[slot] = self.scratch_key;
                self.offs[slot] = o;
                self.states[slot] = State::Pending;
            } else {
                self.states[slot] = State::Rejected;
            }
            return Path::Full;
        }
        match self.states[slot] {
            State::Pending => {
                let o = self.offs[slot];
                Self::patch_render(
                    sc, ta_w, ta_s, fs_w, fs_s, &o, is_g15s, r, prefs, pkt, cl, target,
                );
                Self::encode_full(
                    &mut self.verify_sc, &mut self.verify_ta_w, &mut self.verify_ta_s,
                    &mut self.verify_fs_w, &mut self.verify_fs_s, is_g15s, fs_uma_ptc, r, prefs,
                    pkt, geo, cl, asid, target, init_buffer, ray, atts,
                );
                let ok = sc[..CL_R_SCENE_BYTES] == self.verify_sc[..]
                    && ta_w[..CL_R_TA_WORK_BYTES] == self.verify_ta_w[..]
                    && ta_s[..CL_R_TA_SEQ_BYTES] == self.verify_ta_s[..]
                    && fs_w[..CL_R_FS_WORK_BYTES] == self.verify_fs_w[..]
                    && fs_s[..fs_seq_bytes] == self.verify_fs_s[..fs_seq_bytes];
                if ok {
                    self.states[slot] = State::Admitted;
                    clean_ta_w(0, CL_R_TA_WORK_BYTES);
                    clean_ta_s(0, CL_R_TA_SEQ_BYTES);
                    clean_fs_w(0, CL_R_FS_WORK_BYTES);
                    clean_fs_s(0, fs_seq_bytes);
                    Path::Verified
                } else {
                    sc[..CL_R_SCENE_BYTES].copy_from_slice(&self.verify_sc);
                    ta_w[..CL_R_TA_WORK_BYTES].copy_from_slice(&self.verify_ta_w);
                    ta_s[..CL_R_TA_SEQ_BYTES].copy_from_slice(&self.verify_ta_s);
                    fs_w[..CL_R_FS_WORK_BYTES].copy_from_slice(&self.verify_fs_w);
                    fs_s[..fs_seq_bytes].copy_from_slice(&self.verify_fs_s[..fs_seq_bytes]);
                    clean_ta_w(0, CL_R_TA_WORK_BYTES);
                    clean_ta_s(0, CL_R_TA_SEQ_BYTES);
                    clean_fs_w(0, CL_R_FS_WORK_BYTES);
                    clean_fs_s(0, fs_seq_bytes);
                    self.states[slot] = State::Rejected;
                    Path::Mismatch
                }
            }
            State::Rejected | State::Empty | State::Admitted => {
                Self::encode_full(
                    sc, ta_w, ta_s, fs_w, fs_s, is_g15s, fs_uma_ptc, r, prefs, pkt, geo, cl, asid,
                    target, init_buffer, ray, atts,
                );
                clean_ta_w(0, CL_R_TA_WORK_BYTES);
                clean_ta_s(0, CL_R_TA_SEQ_BYTES);
                clean_fs_w(0, CL_R_FS_WORK_BYTES);
                clean_fs_s(0, fs_seq_bytes);
                Path::Full
            }
        }
    }

    #[allow(clippy::too_many_arguments)]
    #[inline(never)]
    pub(crate) fn encode(
        &mut self,
        slot: usize,
        sc: &mut [u8],
        ta_w: &mut [u8],
        ta_s: &mut [u8],
        fs_w: &mut [u8],
        fs_s: &mut [u8],
        is_g15s: bool,
        fs_uma_ptc: u64,
        r: &cmd::ClassicRenderRefs,
        prefs: &cmd::ClassicPassRefs,
        pkt: &uapi::drm_aurora_pkt_render,
        geo: &cmd::ClassicGeometry,
        cl: Option<&cmd::ClassicClusterLayout>,
        asid: u32,
        target: u32,
        init_buffer: bool,
        ray: &[crate::rt::StageRay; 2],
        atts: &[(u64, u64)],
        mut clean_ta_w: impl FnMut(usize, usize),
        mut clean_ta_s: impl FnMut(usize, usize),
        mut clean_fs_w: impl FnMut(usize, usize),
        mut clean_fs_s: impl FnMut(usize, usize),
    ) -> Path {
        let fs_seq_bytes = if is_g15s { 0x340 } else { CL_R_FS_SEQ_BYTES };
        if slot < CL_R_SLOTS && !init_buffer {
            self.scratch_key
                .write_into(is_g15s, fs_uma_ptc, asid, r, prefs, pkt, geo, cl, ray, atts);
            if self.states[slot] == State::Admitted && self.keys[slot] == self.scratch_key {
                let o = self.offs[slot];
                Self::patch_render(
                    sc, ta_w, ta_s, fs_w, fs_s, &o, is_g15s, r, prefs, pkt, cl, target,
                );
                let ts_start: usize = if is_g15s { 0x1e4 } else { 0x1ec };
                let f: usize = if is_g15s { 0x280 } else { 0x288 };
                clean_ta_w(0x04, 8);
                if o.ta_ct_len != 0 {
                    clean_ta_w(o.ta_ct_min as usize, o.ta_ct_len as usize);
                }
                clean_ta_w(o.ta_vdm as usize, 8);
                clean_ta_w(o.ta_uuid_min as usize, o.ta_uuid_len as usize);
                clean_ta_w(0x780, 0x1c0);
                clean_ta_s(0x07c, 4);
                clean_ta_s(0x1b8, 8);
                clean_ta_s(0x210, 0xac);
                clean_fs_w(0x04, 8);
                clean_fs_w(o.fs_dyn_min as usize, o.fs_dyn_len as usize);
                clean_fs_w(o.fs_uuid_min as usize, o.fs_uuid_len as usize);
                clean_fs_w(0x7a0, 0x28);
                clean_fs_w(0xa28, 0x278);
                clean_fs_s(0x0a0, 4);
                clean_fs_s(0x1d8, 8);
                clean_fs_s(ts_start + 0x44, f + 0x18 - (ts_start + 0x44));
                return Path::Patched;
            }
        }
        self.encode_cold(
            slot, sc, ta_w, ta_s, fs_w, fs_s, fs_seq_bytes, is_g15s, fs_uma_ptc, r, prefs, pkt, geo,
            cl, asid, target, init_buffer, ray, atts, &mut clean_ta_w, &mut clean_ta_s,
            &mut clean_fs_w, &mut clean_fs_s,
        )
    }
}

#[kernel::macros::kunit_tests(aurora_template)]
mod tests {
    use super::*;
    use crate::resources::RENDER_DEFAULT_STAGES;
    use crate::rt::StageRay;

    fn alloc_buf(len: usize, fill: u8) -> Result<KVec<u8>> {
        let mut v = KVec::new();
        v.resize(len, fill, GFP_KERNEL)?;
        Ok(v)
    }

    fn base_pkt() -> uapi::drm_aurora_pkt_render {
        let mut p = uapi::drm_aurora_pkt_render {
            vdm_ctrl_stream_base: 0x5a_fd00_0000,
            isp_scissor_base: 0x5a_fe00_0000,
            isp_dbias_base: 0x5a_fe10_0000,
            isp_oclqry_base: 0x5a_fe20_0000,
            depth_clear_value: 0x3f80_0000,
            isp_bgobjvals: 0x1234_5678,
            width_px: 1920,
            height_px: 1080,
            layers: 1,
            samples: 1,
            sample_size_bytes: 4,
            utile_width_px: 32,
            utile_height_px: 32,
            sampler_heap: 0x5a_ff00_0000,
            sampler_count: 4,
            ..Default::default()
        };
        p.bg.usc_offset = 0x100;
        p.eot.usc_offset = 0x200;
        p.partial_bg.usc_offset = 0x300;
        p.partial_eot.usc_offset = 0x400;
        p
    }

    fn base_args<'a>(pkt: &'a uapi::drm_aurora_pkt_render, num_clusters: u32) -> SksmRenderArgs<'a> {
        SksmRenderArgs {
            pkt,
            usc_exec_base: 0x10_0000_0000,
            context_id: 3,
            context_generation: 2,
            pb_slot: 2,
            cluster_affinity: 0,
            fl_slot: 129,
            fl_ctrl_va: 0x70_0001_0000,
            kick_record_va: 0x70_0002_0000,
            pb_va: 0x70_0010_0000,
            scene_va: 0x70_0020_0000,
            scene_end_va: 0x70_0030_0000,
            pm_scratch: 0x70_0040_0000,
            pm_metric: 0x70_0041_0000,
            tilemap_va: 0x70_0050_0000,
            layermeta_va: 0x70_0060_0000,
            heapmeta_va: 0x70_0070_0000,
            tpc_va: 0x70_0100_0000,
            tpc_size: 0x0008_0000,
            gtp_va: [
                0x70_0100_0000,
                0x70_0108_0000,
                0x70_0110_0000,
                0x70_0118_0000,
                0x70_0200_0000,
                0x70_0200_4000,
                0x70_0200_8040,
                0x70_0200_c000,
            ],
            deflake_va: 0x70_0300_0000,
            ta_status_va: 0x70_0400_0000,
            fs_status_va: 0x70_0400_1000,
            fs_status_fw_va: 0x70_0400_2000,
            aux_fb_va: 0x70_0400_4000,
            ta_usage_fw_va: 0x70_0400_8000,
            fs_usage_fw_va: 0x70_0400_c000,
            timestamp_va: 0x70_0401_0000,
            ta_qid: 4,
            render_channel: 0,
            fs_qid: 5,
            ta_desc_low_va: 0x70_0500_0000,
            fs_desc_low_va: 0x70_0500_4000,
            ta_stamp_va: 0x70_0600_0000,
            ta_aux_stamp_va: 0x70_0600_0008,
            fs_stamp_va: 0x70_0600_1000,
            fs_aux_stamp_va: 0x70_0600_1008,
            ordinal: 0,
            ta_kick_ts: 0x100,
            fs_kick_ts: 0x100,
            pass_seq: 0,
            stamp_val: 1,
            sgx_2104: 0x11,
            sgx_210c: 0x22,
            num_clusters,
            fragment_busy: false,
            fs_aux_control: 0,
            ta_notify: true,
            work_state_word: 0x40,
            ta_ids: 0x5_0000_0001,
            fs_ids: 0x5_0000_0002,
            stages: RENDER_DEFAULT_STAGES,
            g17d: false,
            j813: false,
            g17p_regs: false,
            mesh_class: 0,
            mesh_storage: 0,
            ray: [StageRay::default(); 2],
            g18_has_resources: false,
        }
    }

    #[inline(never)]
    fn check_v25g83_case(num_clusters: u32, ta_mode_1: bool) -> Result {
        let mut tpl = TemplateSlot::new_for_variant(Variant::V25g83 { ta_mode_1 })?;
        let mut s0t = alloc_buf(G17P_TA_BYTES, 0xa5)?;
        let mut s0f = alloc_buf(FRAGMENT_BYTES, 0x5a)?;
        let mut s1t = alloc_buf(G17P_TA_BYTES, 0x3c)?;
        let mut s1f = alloc_buf(FRAGMENT_BYTES, 0xc3)?;
        let mut s2t = alloc_buf(G17P_TA_BYTES, 0x69)?;
        let mut s2f = alloc_buf(FRAGMENT_BYTES, 0x96)?;
        let mut ref_ta = alloc_buf(G17P_TA_BYTES, 0xee)?;
        let mut ref_fs = alloc_buf(FRAGMENT_BYTES, 0xdd)?;

        let p0 = base_pkt();
        let mut p1 = uapi::drm_aurora_pkt_render {
            vdm_ctrl_stream_base: 0x61_0000_0000,
            isp_scissor_base: 0x61_0010_0000,
            isp_dbias_base: 0x61_0020_0000,
            isp_oclqry_base: 0x61_0030_0000,
            depth_clear_value: 0x3f00_0000,
            isp_bgobjvals: 0xdead_beef,
            sampler_heap: 0x61_0040_0000,
            sampler_count: 11,
            ..p0
        };
        p1.bg.usc_offset = 0x500;
        p1.eot.usc_offset = 0x600;
        p1.partial_bg.usc_offset = 0x700;
        p1.partial_eot.usc_offset = 0x800;

        let a0 = base_args(&p0, num_clusters);
        let mut a1 = SksmRenderArgs {
            pkt: &p1,
            kick_record_va: 0x70_0002_8000,
            scene_va: 0x70_0020_4000,
            pm_scratch: 0x70_0040_1000,
            pm_metric: 0x70_0041_1000,
            tilemap_va: 0x70_0051_0000,
            layermeta_va: 0x70_0061_0000,
            heapmeta_va: 0x70_0071_0000,
            deflake_va: 0x70_0301_0000,
            ta_status_va: 0x70_0400_0100,
            fs_status_va: 0x70_0400_1100,
            fs_status_fw_va: 0x70_0400_2100,
            aux_fb_va: 0x70_0400_4100,
            timestamp_va: 0x70_0401_0100,
            ta_desc_low_va: 0x70_0500_8000,
            fs_desc_low_va: 0x70_0500_c000,
            ordinal: 1,
            ta_kick_ts: 0x201,
            fs_kick_ts: 0x202,
            pass_seq: 1,
            stamp_val: 2,
            fragment_busy: true,
            ta_notify: false,
            work_state_word: 0x41,
            ta_ids: 0x6_0000_0003,
            fs_ids: 0x6_0000_0004,
            ..a0
        };
        // Rotate per-render clustering metadata gtp_va[4..8] for rslot 1 (including low bits on [6]).
        a1.gtp_va[4] = 0x70_0210_0000;
        a1.gtp_va[5] = 0x70_0210_4000;
        a1.gtp_va[6] = 0x70_0210_807f;
        a1.gtp_va[7] = 0x70_0210_c000;

        let mut a2 = SksmRenderArgs {
            ordinal: 2,
            ta_kick_ts: 0x301,
            fs_kick_ts: 0x302,
            pass_seq: 2,
            stamp_val: 3,
            fragment_busy: false,
            ta_notify: true,
            work_state_word: 0x42,
            ta_ids: 0x7_0000_0005,
            fs_ids: 0x7_0000_0006,
            ta_desc_low_va: 0x70_0500_0000,
            fs_desc_low_va: 0x70_0500_4000,
            ..a1
        };
        a2.gtp_va[4] = 0x70_0220_0000;
        a2.gtp_va[5] = 0x70_0220_4000;
        a2.gtp_va[6] = 0x70_0220_8055;
        a2.gtp_va[7] = 0x70_0220_c000;

        // Re-check ordinal == 0 on a fresh rslot (copy-and-patch path) with fragment_busy == true.
        let mut a3 = SksmRenderArgs {
            ordinal: 0,
            fragment_busy: true,
            ta_notify: false,
            pass_seq: 3,
            stamp_val: 4,
            ta_desc_low_va: 0x70_0501_0000,
            fs_desc_low_va: 0x70_0501_4000,
            ..a0
        };
        a3.gtp_va[4] = 0x70_0230_0000;
        a3.gtp_va[5] = 0x70_0230_4000;
        a3.gtp_va[6] = 0x70_0230_8020;
        a3.gtp_va[7] = 0x70_0230_c000;

        let mut run_enc =
            |tb: &mut [u8], fb: &mut [u8], slot: usize, a: &SksmRenderArgs<'_>|
             -> Result<((KickSlots, KickSlots), Path)> {
                let ta: &mut [u8; G17P_TA_BYTES] = tb.try_into().map_err(|_| EINVAL)?;
                let fs: &mut [u8; FRAGMENT_BYTES] = fb.try_into().map_err(|_| EINVAL)?;
                Ok(encode_g17p(ta, fs, slot, a, &mut tpl))
            };

        let (rce0, path0) = run_enc(&mut s0t, &mut s0f, 0, &a0)?;
        assert_eq!(path0, Path::Full);
        let exp0 = cmd::encode_sksm_render_v25g83_with(&mut ref_ta, &mut ref_fs, &a0, ta_mode_1);
        assert_eq!(rce0, exp0);
        assert_eq!(s0t.as_slice(), ref_ta.as_slice());
        assert_eq!(s0f.as_slice(), ref_fs.as_slice());

        let (rce1, path1) = run_enc(&mut s1t, &mut s1f, 1, &a1)?;
        assert_eq!(path1, Path::Verified);
        let exp1 = cmd::encode_sksm_render_v25g83_with(&mut ref_ta, &mut ref_fs, &a1, ta_mode_1);
        assert_eq!(rce1, exp1);
        assert_eq!(s1t.as_slice(), ref_ta.as_slice());
        assert_eq!(s1f.as_slice(), ref_fs.as_slice());

        // Same slot 0 (in-place patch into previously populated slot) with different gtp_va[4..8].
        let (rce2, path2) = run_enc(&mut s0t, &mut s0f, 0, &a2)?;
        assert_eq!(path2, Path::Patched);
        let exp2 = cmd::encode_sksm_render_v25g83_with(&mut ref_ta, &mut ref_fs, &a2, ta_mode_1);
        assert_eq!(rce2, exp2);
        assert_eq!(s0t.as_slice(), ref_ta.as_slice());
        assert_eq!(s0f.as_slice(), ref_fs.as_slice());

        // Cold slot 2 (template copy + patch) with ordinal == 0 and fragment_busy == true.
        let (rce3, path3) = run_enc(&mut s2t, &mut s2f, 2, &a3)?;
        assert_eq!(path3, Path::Patched);
        let exp3 = cmd::encode_sksm_render_v25g83_with(&mut ref_ta, &mut ref_fs, &a3, ta_mode_1);
        assert_eq!(rce3, exp3);
        assert_eq!(s2t.as_slice(), ref_ta.as_slice());
        assert_eq!(s2f.as_slice(), ref_fs.as_slice());
        // Verify V25G83-specific tail words: ta[0x7a4] stays 0 even when fragment_busy is true,
        // and fs[0x215c] tracks ordinal == 0 (0 for a2, 1 for a3).
        assert_eq!(u32::from_le_bytes(s2t[0x7a4..0x7a8].try_into().map_err(|_| EINVAL)?), 0);
        assert_eq!(u32::from_le_bytes(s0f[0x215c..0x2160].try_into().map_err(|_| EINVAL)?), 0);
        assert_eq!(u32::from_le_bytes(s2f[0x215c..0x2160].try_into().map_err(|_| EINVAL)?), 1);

        // Changing keyed gtp_va[1] must miss the cache rather than silently patching.
        let mut a4 = a2;
        a4.gtp_va[1] = 0x70_0199_0000;
        let (rce4, path4) = run_enc(&mut s0t, &mut s0f, 0, &a4)?;
        assert_eq!(path4, Path::Full);
        let exp4 = cmd::encode_sksm_render_v25g83_with(&mut ref_ta, &mut ref_fs, &a4, ta_mode_1);
        assert_eq!(rce4, exp4);
        assert_eq!(s0t.as_slice(), ref_ta.as_slice());
        assert_eq!(s0f.as_slice(), ref_fs.as_slice());
        Ok(())
    }

    #[test]
    fn v25g83_t6041_template_verifies_and_patches() -> Result {
        check_v25g83_case(4, false)?;
        check_v25g83_case(4, true)?;
        check_v25g83_case(2, false)
    }

    #[test]
    fn classic_compute_template_verifies_and_patches() -> Result {
        use crate::cmd::ComputeEncodeParams;
        for is_g15s in [false, true] {
            let mut tpl = ClassicComputeTemplate::new()?;
            let mut w = KVBox::new([0u8; CL_COMP_WORK_BYTES], GFP_KERNEL)?;
            let mut s = KVBox::new([0u8; CL_COMP_SEQ_BYTES], GFP_KERNEL)?;
            let mut ref_w = KVBox::new([0u8; CL_COMP_WORK_BYTES], GFP_KERNEL)?;
            let mut ref_s = KVBox::new([0u8; CL_COMP_SEQ_BYTES], GFP_KERNEL)?;
            let base = ComputeEncodeParams {
                desc_low_va: 0x70_0800_0000,
                desc_fw_va: 0xffff_fc20_0000_0000,
                seq_fw_va: 0xffff_fc20_0000_2000,
                qinfo_fw_va: 0xffff_fc20_0001_0000,
                notifier_fw_va: 0xffff_fc20_0002_0000,
                fw_stamp_va: 0xffff_fc20_0003_0000,
                stats_fw_va: 0xffff_fc20_0004_0000,
                descriptor_fw_va: 0xffff_fc20_0005_0000,
                counter_fw_va: 0xffff_fc20_0006_0000,
                its_fw_va: 0xffff_fc20_0007_0000,
                aux_fw_va: 0xffff_fc20_0008_0000,
                aux_gva: 0x70_0900_0000,
                context_store_gva: 0x70_0a00_0000,
                pool_state_gva: 0x70_0b00_0000,
                page_list_gva: 0x70_0c00_0000,
                cdm_base_va: 0x10_1000_0000,
                cdm_end_va: 0x10_1000_1000,
                sampler_heap_va: 0,
                sampler_count: 0,
                usc_exec_base: 0x10_2000_0000,
                preempt_va: 0x70_0d00_0000,
                stamp_va: 0xffff_fc20_0009_0000,
                ts_start_va: 0,
                ts_end_va: 0,
                context_id: 3,
                stamp_val: 0x100,
                event_slot: 15,
                uma_slot: 1,
                compute_index: 1,
                binding_generation: 7,
                is_g15s,
                classic: if is_g15s {
                    Some(&crate::chip::CLASSIC_LAYOUT_G15S)
                } else {
                    Some(&crate::chip::CLASSIC_LAYOUT_G16G)
                },
                ray: crate::rt::ComputeRay::default(),
            };
            let p0 = ComputeEncodeParams { ..base };
            let (mut cf0, mut cf1) = (0usize, 0usize);
            let path0 = tpl.encode(
                0, &mut *w, &mut *s, &p0,
                |_, n| cf0 += n, |_, n| cf1 += n,
            );
            let cleaned_full = cf0 + cf1;
            assert_eq!(path0, Path::Full);
            assert_eq!(cleaned_full, CL_COMP_WORK_BYTES + CL_COMP_SEQ_BYTES);
            cmd::encode_classic_compute(&mut *ref_w, Some(&mut *ref_s), &p0);
            assert_eq!(w.as_slice(), ref_w.as_slice());
            assert_eq!(s.as_slice(), ref_s.as_slice());

            // Simulate firmware-mutated scratch/tick fields before reuse.
            w[0x76c..0x774].fill(0xaa);
            w[0x7dc..0x7e4].fill(0xbb);
            w[0x7ec..0x7fc].fill(0xcc);
            w[0x82c..0x834].fill(0xdd);
            w[0x893..0x89b].fill(0xee);
            w[0x8a3..0x8ab].fill(0xee);
            w[0x8b3..0x8bb].fill(0xee);

            let p1 = ComputeEncodeParams {
                cdm_base_va: 0x10_1000_2000,
                cdm_end_va: 0x10_1000_3400,
                sampler_heap_va: 0x10_3000_0000,
                sampler_count: 4,
                stamp_val: 0x200,
                compute_index: 2,
                binding_generation: 8,
                ..base
            };
            let path1 = tpl.encode(0, &mut *w, &mut *s, &p1, |_, _| {}, |_, _| {});
            assert_eq!(path1, Path::Verified);
            cmd::encode_classic_compute(&mut *ref_w, Some(&mut *ref_s), &p1);
            assert_eq!(w.as_slice(), ref_w.as_slice());
            assert_eq!(s.as_slice(), ref_s.as_slice());

            // Third kick on same slot hits Path::Patched and cleans strictly fewer bytes.
            w[0x7ec..0x7fc].fill(0x55);
            let p2 = ComputeEncodeParams {
                cdm_base_va: 0x10_1000_4000,
                cdm_end_va: 0x10_1000_5800,
                sampler_heap_va: 0,
                sampler_count: 0,
                stamp_val: 0x300,
                compute_index: 3,
                binding_generation: 9,
                ..base
            };
            let (mut cp0, mut cp1) = (0usize, 0usize);
            let path2 = tpl.encode(
                0, &mut *w, &mut *s, &p2,
                |_, n| cp0 += n, |_, n| cp1 += n,
            );
            let cleaned_patched = cp0 + cp1;
            assert_eq!(path2, Path::Patched);
            assert!(cleaned_patched < cleaned_full / 2);
            cmd::encode_classic_compute(&mut *ref_w, Some(&mut *ref_s), &p2);
            assert_eq!(w.as_slice(), ref_w.as_slice());
            assert_eq!(s.as_slice(), ref_s.as_slice());

            // Key change (context_id) forces Path::Full.
            let p3 = ComputeEncodeParams { context_id: 4, ..p2 };
            let path3 = tpl.encode(0, &mut *w, &mut *s, &p3, |_, _| {}, |_, _| {});
            assert_eq!(path3, Path::Full);
        }
        Ok(())
    }

    fn ranges_cover(ranges: &[(usize, usize)], start: usize, end: usize) -> bool {
        (start..end).all(|off| ranges.iter().any(|&(a, len)| off >= a && off < a + len))
    }

    #[test]
    fn classic_compute_template_scrubs_dirty_fw_spans() -> Result {
        use crate::cmd::ComputeEncodeParams;
        const DIRTY_SPANS: [(usize, usize); 4] = [
            (0x76c, 0x798),
            (0x7dc, 0x7e8),
            (0x82c, 0x834),
            (0x893, 0x8c0),
        ];
        for is_g15s in [false, true] {
            let mut tpl = ClassicComputeTemplate::new()?;
            let mut w = KVBox::new([0u8; CL_COMP_WORK_BYTES], GFP_KERNEL)?;
            let mut s = KVBox::new([0u8; CL_COMP_SEQ_BYTES], GFP_KERNEL)?;
            let mut ref_w = KVBox::new([0u8; CL_COMP_WORK_BYTES], GFP_KERNEL)?;
            let mut ref_s = KVBox::new([0u8; CL_COMP_SEQ_BYTES], GFP_KERNEL)?;
            let base = ComputeEncodeParams {
                desc_low_va: 0x70_0800_0000,
                desc_fw_va: 0xffff_fc20_0000_0000,
                seq_fw_va: 0xffff_fc20_0000_2000,
                qinfo_fw_va: 0xffff_fc20_0001_0000,
                notifier_fw_va: 0xffff_fc20_0002_0000,
                fw_stamp_va: 0xffff_fc20_0003_0000,
                stats_fw_va: 0xffff_fc20_0004_0000,
                descriptor_fw_va: 0xffff_fc20_0005_0000,
                counter_fw_va: 0xffff_fc20_0006_0000,
                its_fw_va: 0xffff_fc20_0007_0000,
                aux_fw_va: 0xffff_fc20_0008_0000,
                aux_gva: 0x70_0900_0000,
                context_store_gva: 0x70_0a00_0000,
                pool_state_gva: 0x70_0b00_0000,
                page_list_gva: 0x70_0c00_0000,
                cdm_base_va: 0x10_1000_0000,
                cdm_end_va: 0x10_1000_1000,
                sampler_heap_va: 0,
                sampler_count: 0,
                usc_exec_base: 0x10_2000_0000,
                preempt_va: 0x70_0d00_0000,
                stamp_va: 0xffff_fc20_0009_0000,
                ts_start_va: 0,
                ts_end_va: 0,
                context_id: 3,
                stamp_val: 0x100,
                event_slot: 15,
                uma_slot: 1,
                compute_index: 1,
                binding_generation: 7,
                is_g15s,
                classic: if is_g15s {
                    Some(&crate::chip::CLASSIC_LAYOUT_G15S)
                } else {
                    Some(&crate::chip::CLASSIC_LAYOUT_G16G)
                },
                ray: crate::rt::ComputeRay::default(),
            };
            assert_eq!(tpl.encode(0, &mut *w, &mut *s, &base, |_, _| {}, |_, _| {}), Path::Full);
            let p1 = ComputeEncodeParams { stamp_val: 0x200, compute_index: 2, ..base };
            assert_eq!(tpl.encode(0, &mut *w, &mut *s, &p1, |_, _| {}, |_, _| {}), Path::Verified);

            for &(a, b) in &DIRTY_SPANS {
                w[a..b].fill(0xde);
            }
            let p2 = ComputeEncodeParams {
                cdm_base_va: 0x10_1000_4000,
                cdm_end_va: 0x10_1000_5800,
                stamp_val: 0x300,
                compute_index: 3,
                binding_generation: 9,
                ..base
            };
            let mut w_cleans = KVec::new();
            let path = tpl.encode(
                0, &mut *w, &mut *s, &p2,
                |off, len| { let _ = w_cleans.push((off, len), GFP_KERNEL); },
                |_, _| {},
            );
            assert_eq!(path, Path::Patched);
            cmd::encode_classic_compute(&mut *ref_w, Some(&mut *ref_s), &p2);
            assert_eq!(w.as_slice(), ref_w.as_slice());
            assert_eq!(s.as_slice(), ref_s.as_slice());
            for &(a, b) in &DIRTY_SPANS {
                assert!(ranges_cover(&w_cleans, a, b));
            }
        }
        Ok(())
    }

    #[test]
    fn classic_render_template_scrubs_dirty_fw_spans() -> Result {
        const SC_DIRTY: [(usize, usize); 3] = [(0x048, 0x300), (0x340, 0x380), (0x600, 0x640)];
        const TA_DIRTY: [(usize, usize); 4] = [
            (0x784, 0x7a8),
            (0x7b0, 0x878),
            (0x8a8, 0x8c8),
            (0x91f, 0x940),
        ];
        const FS_DIRTY: [(usize, usize); 4] = [
            (0xa58, 0xbc0),
            (0xbf0, 0xc10),
            (0xc67, 0xc8b),
            (0xc8c, 0xca0),
        ];
        const EMPTY: u32 = uapi::drm_aurora_render_flags_DRM_AURORA_RENDER_PROCESS_EMPTY_TILES;
        const SPLIT: u32 = uapi::drm_aurora_render_flags_DRM_AURORA_RENDER_SPLIT_EMPTY_TILES;
        // The words for the first and the last segment of a split pass.
        let segments = |flags: u32| {
            [flags & (EMPTY | SPLIT) != 0, flags & EMPTY != 0].map(|on| u32::from(on).to_ne_bytes())
        };
        for (is_g15s, render_flags) in [
            (false, 0), (false, SPLIT), (false, EMPTY), (false, EMPTY | SPLIT),
            (true, 0), (true, SPLIT), (true, EMPTY), (true, EMPTY | SPLIT),
        ] {
            let mut tpl = ClassicRenderTemplate::new()?;
            let mut sc = KVBox::new([0u8; CL_R_SCENE_BYTES], GFP_KERNEL)?;
            let mut ta_w = KVBox::new([0u8; CL_R_TA_WORK_BYTES], GFP_KERNEL)?;
            let mut ta_s = KVBox::new([0u8; CL_R_TA_SEQ_BYTES], GFP_KERNEL)?;
            let mut fs_w = KVBox::new([0u8; CL_R_FS_WORK_BYTES], GFP_KERNEL)?;
            let mut fs_s = KVBox::new([0u8; CL_R_FS_SEQ_BYTES], GFP_KERNEL)?;
            let mut ref_sc = KVBox::new([0u8; CL_R_SCENE_BYTES], GFP_KERNEL)?;
            let mut ref_ta_w = KVBox::new([0u8; CL_R_TA_WORK_BYTES], GFP_KERNEL)?;
            let mut ref_ta_s = KVBox::new([0u8; CL_R_TA_SEQ_BYTES], GFP_KERNEL)?;
            let mut ref_fs_w = KVBox::new([0u8; CL_R_FS_WORK_BYTES], GFP_KERNEL)?;
            let mut ref_fs_s = KVBox::new([0u8; CL_R_FS_SEQ_BYTES], GFP_KERNEL)?;
            let fs_uma_ptc = if is_g15s {
                crate::chip::CLASSIC_LAYOUT_G15S.fs_uma_ptc
            } else {
                crate::chip::CLASSIC_LAYOUT_G16G.fs_uma_ptc
            };
            let r0 = cmd::ClassicRenderRefs {
                ta_notifier: 0xffff_fc20_0010_0000,
                fs_notifier: 0xffff_fc20_0011_0000,
                qinfo: [0xffff_fc20_0012_0000, 0xffff_fc20_0013_0000],
                user_stamp: [0xffff_fc20_0014_0000, 0xffff_fc20_0015_0000],
                fw_stamp: [0xffff_fc20_0016_0000, 0xffff_fc20_0017_0000],
                uma_mgr: 0xffff_fc20_0018_0000,
                uma_aux: [0xffff_fc20_0019_0000, 0xffff_fc20_001a_0000],
                uma_gpu: 0x70_0400_0000,
                pb_mgr: 0xffff_fc20_001b_0000,
                pb_init_blocks: 512,
                parameter_id: 1,
                activity: [0xffff_fc20_001c_0000, 0xffff_fc20_001d_0000],
                counter: [2, 1],
                uma_submitted: 2,
                uuid: 100,
                usc_base: 0x10_2000_0000,
                event: [0x70, 0x71],
                binding_generation: 3,
            };
            let prefs = cmd::ClassicPassRefs {
                ta_work: 0xffff_fc20_0020_0000,
                ta_work_gva: 0x70_0500_0000,
                fs_work: 0xffff_fc20_0020_4000,
                fs_work_gva: 0x70_0500_4000,
                ta_seq: 0xffff_fc20_0020_2000,
                fs_seq: 0xffff_fc20_0020_6000,
                scene: 0xffff_fc20_0030_0000,
                tpc_gva: 0x70_0600_0000,
                tpc_fw: 0xffff_fc20_0040_0000,
                tilemap_gva: 0x70_0700_0000,
                heap_gva: 0x70_0800_0000,
                scene_user_gva: 0x70_0900_0000,
                scene_list_gva: 0x70_0a00_0000,
                scratch_fw: 0xffff_fc20_0050_0000,
                pre_gva: [0x70_0b00_0000, 0x70_0b01_0000, 0x70_0b02_0000],
                aux_gva: 0x70_0c00_0000,
            };
            let pkt0 = uapi::drm_aurora_pkt_render {
                vdm_ctrl_stream_base: 0x10_1100_0000,
                isp_scissor_base: 0x10_1200_0000,
                isp_dbias_base: 0x10_1300_0000,
                isp_oclqry_base: 0x10_1400_0000,
                depth_clear_value: 0x3f80_0000,
                isp_bgobjvals: 0x3ff,
                width_px: 1920,
                height_px: 1080,
                layers: 1,
                samples: 1,
                sample_size_bytes: 16,
                render_flags,
                utile_width_px: 32,
                utile_height_px: 32,
                ..uapi::drm_aurora_pkt_render::default()
            };
            let geo = cmd::ClassicGeometry::new(&pkt0, prefs.heap_gva, 1, 16);
            let ray = [crate::rt::StageRay::default(); 2];
            let atts: &[(u64, u64)] = &[(0x10_5000_0000, 0x10_5001_0000)];
            assert_eq!(
                tpl.encode(
                    0, &mut *sc, &mut *ta_w, &mut *ta_s, &mut *fs_w, &mut *fs_s,
                    is_g15s, fs_uma_ptc, &r0, &prefs, &pkt0, &geo, None, 5, 0x100, false, &ray,
                    atts, |_, _| {}, |_, _| {}, |_, _| {}, |_, _| {},
                ),
                Path::Full
            );
            let r1 = cmd::ClassicRenderRefs {
                counter: [4, 3],
                uma_submitted: 4,
                uuid: 101,
                binding_generation: 4,
                ..r0
            };
            assert_eq!(
                tpl.encode(
                    0, &mut *sc, &mut *ta_w, &mut *ta_s, &mut *fs_w, &mut *fs_s,
                    is_g15s, fs_uma_ptc, &r1, &prefs, &pkt0, &geo, None, 5, 0x200, false, &ray,
                    atts, |_, _| {}, |_, _| {}, |_, _| {}, |_, _| {},
                ),
                Path::Verified
            );

            for &(a, b) in &SC_DIRTY {
                sc[a..b].fill(0xa5);
            }
            for &(a, b) in &TA_DIRTY {
                ta_w[a..b].fill(0x5a);
            }
            for &(a, b) in &FS_DIRTY {
                fs_w[a..b].fill(0x3c);
            }
            let r2 = cmd::ClassicRenderRefs {
                counter: [6, 5],
                uma_submitted: 6,
                uuid: 102,
                binding_generation: 5,
                ..r0
            };
            let pkt2 = uapi::drm_aurora_pkt_render {
                vdm_ctrl_stream_base: 0x10_1100_4000,
                isp_scissor_base: 0x10_1200_2000,
                isp_dbias_base: 0x10_1300_2000,
                isp_oclqry_base: 0x10_1400_2000,
                depth_clear_value: 0x3f00_0000,
                isp_bgobjvals: 0x311,
                ..pkt0
            };
            let mut ta_cleans = KVec::new();
            let mut fs_cleans = KVec::new();
            let p2 = tpl.encode(
                0, &mut *sc, &mut *ta_w, &mut *ta_s, &mut *fs_w, &mut *fs_s,
                is_g15s, fs_uma_ptc, &r2, &prefs, &pkt2, &geo, None, 5, 0x300, false, &ray, atts,
                |off, len| { let _ = ta_cleans.push((off, len), GFP_KERNEL); },
                |_, _| {},
                |off, len| { let _ = fs_cleans.push((off, len), GFP_KERNEL); },
                |_, _| {},
            );
            assert_eq!(p2, Path::Patched);
            cmd::encode_classic_scene(&mut *ref_sc, &r2, &prefs, 5, 0x300, false);
            cmd::encode_classic_ta_v26(
                &mut *ref_ta_w, &mut *ref_ta_s, is_g15s, &r2, &prefs, &pkt2, &geo, None, 5, 0x300,
                &ray[0],
            );
            cmd::encode_classic_fs_v26_for(
                &mut *ref_fs_w, &mut *ref_fs_s, is_g15s, fs_uma_ptc, &r2, &prefs, &pkt2, &geo, 5,
                0x300, &ray[1],
            );
            cmd::encode_classic_fs_attachments(&mut *ref_fs_s, is_g15s, atts);
            assert_eq!(sc.as_slice(), ref_sc.as_slice());
            assert_eq!(ta_w.as_slice(), ref_ta_w.as_slice());
            assert_eq!(ta_s.as_slice(), ref_ta_s.as_slice());
            assert_eq!(fs_w.as_slice(), ref_fs_w.as_slice());
            // The scrubbed span holds the empty-tile words of a split pass: they must be back.
            let [first, last] = segments(render_flags);
            assert_eq!(&fs_w[0xba8..0xbac], &first[..]);
            assert_eq!(&fs_w[0xbac..0xbb0], &last[..]);
            assert_eq!(fs_s.as_slice(), ref_fs_s.as_slice());
            for &(a, b) in &TA_DIRTY {
                assert!(ranges_cover(&ta_cleans, a, b));
            }
            for &(a, b) in &FS_DIRTY {
                assert!(ranges_cover(&fs_cleans, a, b));
            }

            // Other flags in the same slot are another template, not a patch of this one.
            for (uuid, change) in [(103, SPLIT), (104, EMPTY), (105, EMPTY | SPLIT)] {
                let render_flags = render_flags ^ change;
                let pkt3 = uapi::drm_aurora_pkt_render { render_flags, ..pkt2 };
                let geo3 = cmd::ClassicGeometry::new(&pkt3, prefs.heap_gva, 1, 16);
                let r3 = cmd::ClassicRenderRefs { uuid, ..r2 };
                assert_eq!(
                    tpl.encode(
                        0, &mut *sc, &mut *ta_w, &mut *ta_s, &mut *fs_w, &mut *fs_s,
                        is_g15s, fs_uma_ptc, &r3, &prefs, &pkt3, &geo3, None, 5, 0x400, false,
                        &ray, atts, |_, _| {}, |_, _| {}, |_, _| {}, |_, _| {},
                    ),
                    Path::Full
                );
                let [first, last] = segments(render_flags);
                assert_eq!(&fs_w[0xba8..0xbac], &first[..]);
                assert_eq!(&fs_w[0xbac..0xbb0], &last[..]);
            }
        }
        Ok(())
    }

    #[test]
    fn classic_render_template_verifies_and_patches() -> Result {
        for is_g15s in [false, true] {
            let mut tpl = ClassicRenderTemplate::new()?;
            let mut sc = KVBox::new([0u8; CL_R_SCENE_BYTES], GFP_KERNEL)?;
            let mut ta_w = KVBox::new([0u8; CL_R_TA_WORK_BYTES], GFP_KERNEL)?;
            let mut ta_s = KVBox::new([0u8; CL_R_TA_SEQ_BYTES], GFP_KERNEL)?;
            let mut fs_w = KVBox::new([0u8; CL_R_FS_WORK_BYTES], GFP_KERNEL)?;
            let mut fs_s = KVBox::new([0u8; CL_R_FS_SEQ_BYTES], GFP_KERNEL)?;
            let mut ref_sc = KVBox::new([0u8; CL_R_SCENE_BYTES], GFP_KERNEL)?;
            let mut ref_ta_w = KVBox::new([0u8; CL_R_TA_WORK_BYTES], GFP_KERNEL)?;
            let mut ref_ta_s = KVBox::new([0u8; CL_R_TA_SEQ_BYTES], GFP_KERNEL)?;
            let mut ref_fs_w = KVBox::new([0u8; CL_R_FS_WORK_BYTES], GFP_KERNEL)?;
            let mut ref_fs_s = KVBox::new([0u8; CL_R_FS_SEQ_BYTES], GFP_KERNEL)?;
            let fs_uma_ptc = if is_g15s {
                crate::chip::CLASSIC_LAYOUT_G15S.fs_uma_ptc
            } else {
                crate::chip::CLASSIC_LAYOUT_G16G.fs_uma_ptc
            };
            let r0 = cmd::ClassicRenderRefs {
                ta_notifier: 0xffff_fc20_0010_0000,
                fs_notifier: 0xffff_fc20_0011_0000,
                qinfo: [0xffff_fc20_0012_0000, 0xffff_fc20_0013_0000],
                user_stamp: [0xffff_fc20_0014_0000, 0xffff_fc20_0015_0000],
                fw_stamp: [0xffff_fc20_0016_0000, 0xffff_fc20_0017_0000],
                uma_mgr: 0xffff_fc20_0018_0000,
                uma_aux: [0xffff_fc20_0019_0000, 0xffff_fc20_001a_0000],
                uma_gpu: 0x70_0400_0000,
                pb_mgr: 0xffff_fc20_001b_0000,
                pb_init_blocks: 512,
                parameter_id: 1,
                activity: [0xffff_fc20_001c_0000, 0xffff_fc20_001d_0000],
                counter: [2, 1],
                uma_submitted: 2,
                uuid: 100,
                usc_base: 0x10_2000_0000,
                event: [0x70, 0x71],
                binding_generation: 3,
            };
            let prefs = cmd::ClassicPassRefs {
                ta_work: 0xffff_fc20_0020_0000,
                ta_work_gva: 0x70_0500_0000,
                fs_work: 0xffff_fc20_0020_4000,
                fs_work_gva: 0x70_0500_4000,
                ta_seq: 0xffff_fc20_0020_2000,
                fs_seq: 0xffff_fc20_0020_6000,
                scene: 0xffff_fc20_0030_0000,
                tpc_gva: 0x70_0600_0000,
                tpc_fw: 0xffff_fc20_0040_0000,
                tilemap_gva: 0x70_0700_0000,
                heap_gva: 0x70_0800_0000,
                scene_user_gva: 0x70_0900_0000,
                scene_list_gva: 0x70_0a00_0000,
                scratch_fw: 0xffff_fc20_0050_0000,
                pre_gva: [0x70_0b00_0000, 0x70_0b01_0000, 0x70_0b02_0000],
                aux_gva: 0x70_0c00_0000,
            };
            let pkt0 = uapi::drm_aurora_pkt_render {
                vdm_ctrl_stream_base: 0x10_1100_0000,
                isp_scissor_base: 0x10_1200_0000,
                isp_dbias_base: 0x10_1300_0000,
                isp_oclqry_base: 0x10_1400_0000,
                depth_clear_value: 0x3f80_0000,
                isp_bgobjvals: 0x3ff,
                width_px: 1920,
                height_px: 1080,
                layers: 1,
                samples: 1,
                sample_size_bytes: 16,
                utile_width_px: 32,
                utile_height_px: 32,
                ..uapi::drm_aurora_pkt_render::default()
            };
            let geo = cmd::ClassicGeometry::new(&pkt0, prefs.heap_gva, 1, 16);
            let ray = [crate::rt::StageRay::default(); 2];
            let atts: &[(u64, u64)] = &[(0x10_5000_0000, 0x10_5001_0000)];
            let full_ref = |sc: &mut [u8], tw: &mut [u8], ts: &mut [u8], fw: &mut [u8], fs: &mut [u8],
                            r: &cmd::ClassicRenderRefs, pkt: &uapi::drm_aurora_pkt_render, target: u32| {
                cmd::encode_classic_scene(sc, r, &prefs, 5, target, false);
                cmd::encode_classic_ta_v26(tw, ts, is_g15s, r, &prefs, pkt, &geo, None, 5, target, &ray[0]);
                cmd::encode_classic_fs_v26_for(fw, fs, is_g15s, fs_uma_ptc, r, &prefs, pkt, &geo, 5, target, &ray[1]);
                cmd::encode_classic_fs_attachments(fs, is_g15s, atts);
            };
            let (mut fc0, mut fc1, mut fc2, mut fc3) = (0usize, 0usize, 0usize, 0usize);
            let p0 = tpl.encode(
                0, &mut *sc, &mut *ta_w, &mut *ta_s, &mut *fs_w, &mut *fs_s,
                is_g15s, fs_uma_ptc, &r0, &prefs, &pkt0, &geo, None, 5, 0x100, false, &ray, atts,
                |_, n| fc0 += n, |_, n| fc1 += n,
                |_, n| fc2 += n, |_, n| fc3 += n,
            );
            let full_clean = fc0 + fc1 + fc2 + fc3;
            assert_eq!(p0, Path::Full);
            full_ref(&mut *ref_sc, &mut *ref_ta_w, &mut *ref_ta_s, &mut *ref_fs_w, &mut *ref_fs_s, &r0, &pkt0, 0x100);
            assert_eq!(sc.as_slice(), ref_sc.as_slice());
            assert_eq!(ta_w.as_slice(), ref_ta_w.as_slice());
            assert_eq!(ta_s.as_slice(), ref_ta_s.as_slice());
            assert_eq!(fs_w.as_slice(), ref_fs_w.as_slice());
            assert_eq!(fs_s.as_slice(), ref_fs_s.as_slice());

            let r1 = cmd::ClassicRenderRefs { counter: [4, 3], uma_submitted: 4, uuid: 101, binding_generation: 4, ..r0 };
            let pkt1 = uapi::drm_aurora_pkt_render {
                vdm_ctrl_stream_base: 0x10_1100_2000,
                isp_scissor_base: 0x10_1200_1000,
                isp_dbias_base: 0x10_1300_1000,
                isp_oclqry_base: 0x10_1400_1000,
                depth_clear_value: 0,
                isp_bgobjvals: 0x355,
                ..pkt0
            };
            let p1 = tpl.encode(
                0, &mut *sc, &mut *ta_w, &mut *ta_s, &mut *fs_w, &mut *fs_s,
                is_g15s, fs_uma_ptc, &r1, &prefs, &pkt1, &geo, None, 5, 0x200, false, &ray, atts,
                |_, _| {}, |_, _| {}, |_, _| {}, |_, _| {},
            );
            assert_eq!(p1, Path::Verified);
            full_ref(&mut *ref_sc, &mut *ref_ta_w, &mut *ref_ta_s, &mut *ref_fs_w, &mut *ref_fs_s, &r1, &pkt1, 0x200);
            assert_eq!(sc.as_slice(), ref_sc.as_slice());
            assert_eq!(ta_w.as_slice(), ref_ta_w.as_slice());
            assert_eq!(ta_s.as_slice(), ref_ta_s.as_slice());
            assert_eq!(fs_w.as_slice(), ref_fs_w.as_slice());
            assert_eq!(fs_s.as_slice(), ref_fs_s.as_slice());

            let r2 = cmd::ClassicRenderRefs { counter: [6, 5], uma_submitted: 6, uuid: 102, binding_generation: 5, ..r0 };
            let pkt2 = uapi::drm_aurora_pkt_render {
                vdm_ctrl_stream_base: 0x10_1100_4000,
                isp_scissor_base: 0x10_1200_2000,
                isp_dbias_base: 0x10_1300_2000,
                isp_oclqry_base: 0x10_1400_2000,
                depth_clear_value: 0x3f00_0000,
                isp_bgobjvals: 0x311,
                ..pkt0
            };
            let (mut pc0, mut pc1, mut pc2, mut pc3) = (0usize, 0usize, 0usize, 0usize);
            let p2 = tpl.encode(
                0, &mut *sc, &mut *ta_w, &mut *ta_s, &mut *fs_w, &mut *fs_s,
                is_g15s, fs_uma_ptc, &r2, &prefs, &pkt2, &geo, None, 5, 0x300, false, &ray, atts,
                |_, n| pc0 += n, |_, n| pc1 += n,
                |_, n| pc2 += n, |_, n| pc3 += n,
            );
            let patched_clean = pc0 + pc1 + pc2 + pc3;
            assert_eq!(p2, Path::Patched);
            assert!(patched_clean < full_clean / 2);
            full_ref(&mut *ref_sc, &mut *ref_ta_w, &mut *ref_ta_s, &mut *ref_fs_w, &mut *ref_fs_s, &r2, &pkt2, 0x300);
            assert_eq!(sc.as_slice(), ref_sc.as_slice());
            assert_eq!(ta_w.as_slice(), ref_ta_w.as_slice());
            assert_eq!(ta_s.as_slice(), ref_ta_s.as_slice());
            assert_eq!(fs_w.as_slice(), ref_fs_w.as_slice());
            assert_eq!(fs_s.as_slice(), ref_fs_s.as_slice());

            // Attachment change invalidates template cleanly.
            let atts2: &[(u64, u64)] = &[(0x10_5002_0000, 0x10_5003_0000)];
            let p3 = tpl.encode(
                0, &mut *sc, &mut *ta_w, &mut *ta_s, &mut *fs_w, &mut *fs_s,
                is_g15s, fs_uma_ptc, &r2, &prefs, &pkt2, &geo, None, 5, 0x400, false, &ray, atts2,
                |_, _| {}, |_, _| {}, |_, _| {}, |_, _| {},
            );
            assert_eq!(p3, Path::Full);
        }
        Ok(())
    }

    #[test]
    fn classic_compute_template_cleans_after_pending_mismatch() -> Result {
        use crate::cmd::ComputeEncodeParams;
        for is_g15s in [false, true] {
            let mut tpl = ClassicComputeTemplate::new()?;
            let mut w = KVBox::new([0u8; CL_COMP_WORK_BYTES], GFP_KERNEL)?;
            let mut s = KVBox::new([0u8; CL_COMP_SEQ_BYTES], GFP_KERNEL)?;
            let mut ref_w = KVBox::new([0u8; CL_COMP_WORK_BYTES], GFP_KERNEL)?;
            let mut ref_s = KVBox::new([0u8; CL_COMP_SEQ_BYTES], GFP_KERNEL)?;
            let base = ComputeEncodeParams {
                desc_low_va: 0x70_0800_0000,
                desc_fw_va: 0xffff_fc20_0000_0000,
                seq_fw_va: 0xffff_fc20_0000_2000,
                qinfo_fw_va: 0xffff_fc20_0001_0000,
                notifier_fw_va: 0xffff_fc20_0002_0000,
                fw_stamp_va: 0xffff_fc20_0003_0000,
                stats_fw_va: 0xffff_fc20_0004_0000,
                descriptor_fw_va: 0xffff_fc20_0005_0000,
                counter_fw_va: 0xffff_fc20_0006_0000,
                its_fw_va: 0xffff_fc20_0007_0000,
                aux_fw_va: 0xffff_fc20_0008_0000,
                aux_gva: 0x70_0900_0000,
                context_store_gva: 0x70_0a00_0000,
                pool_state_gva: 0x70_0b00_0000,
                page_list_gva: 0x70_0c00_0000,
                cdm_base_va: 0x10_1000_0000,
                cdm_end_va: 0x10_1000_1000,
                sampler_heap_va: 0,
                sampler_count: 0,
                usc_exec_base: 0x10_2000_0000,
                preempt_va: 0x70_0d00_0000,
                stamp_va: 0xffff_fc20_0009_0000,
                ts_start_va: 0,
                ts_end_va: 0,
                context_id: 3,
                stamp_val: 0x100,
                event_slot: 15,
                uma_slot: 1,
                compute_index: 1,
                binding_generation: 7,
                is_g15s,
                classic: if is_g15s {
                    Some(&crate::chip::CLASSIC_LAYOUT_G15S)
                } else {
                    Some(&crate::chip::CLASSIC_LAYOUT_G16G)
                },
                ray: crate::rt::ComputeRay::default(),
            };
            assert_eq!(tpl.encode(0, &mut *w, &mut *s, &base, |_, _| {}, |_, _| {}), Path::Full);

            let p1 = ComputeEncodeParams { stamp_val: 0x200, compute_index: 2, ..base };
            cmd::encode_classic_compute(&mut *ref_w, Some(&mut *ref_s), &p1);
            // Corrupt unpatched bytes so State::Pending detects a mismatch and restores verify_*.
            w[0] ^= 0xff;
            s[0] ^= 0xff;
            let w_ptr = w.as_ptr();
            let s_ptr = s.as_ptr();
            let mut w_clean_saw_fallback = false;
            let mut s_clean_saw_fallback = false;
            let path = tpl.encode(
                0, &mut *w, &mut *s, &p1,
                |off, len| {
                    assert_eq!((off, len), (0, CL_COMP_WORK_BYTES));
                    // SAFETY: `encode` does not mutate `w` while invoking `clean_w`.
                    let snap = unsafe { core::slice::from_raw_parts(w_ptr, CL_COMP_WORK_BYTES) };
                    assert_eq!(snap, ref_w.as_slice());
                    w_clean_saw_fallback = true;
                },
                |off, len| {
                    assert_eq!((off, len), (0, CL_COMP_SEQ_BYTES));
                    // SAFETY: `encode` does not mutate `s` while invoking `clean_s`.
                    let snap = unsafe { core::slice::from_raw_parts(s_ptr, CL_COMP_SEQ_BYTES) };
                    assert_eq!(snap, ref_s.as_slice());
                    s_clean_saw_fallback = true;
                },
            );
            assert_eq!(path, Path::Mismatch);
            assert!(w_clean_saw_fallback);
            assert!(s_clean_saw_fallback);
            assert_eq!(tpl.encode(0, &mut *w, &mut *s, &p1, |_, _| {}, |_, _| {}), Path::Full);
        }
        Ok(())
    }

    #[test]
    fn classic_render_template_cleans_after_pending_mismatch() -> Result {
        for is_g15s in [false, true] {
            let mut tpl = ClassicRenderTemplate::new()?;
            let mut sc = KVBox::new([0u8; CL_R_SCENE_BYTES], GFP_KERNEL)?;
            let mut ta_w = KVBox::new([0u8; CL_R_TA_WORK_BYTES], GFP_KERNEL)?;
            let mut ta_s = KVBox::new([0u8; CL_R_TA_SEQ_BYTES], GFP_KERNEL)?;
            let mut fs_w = KVBox::new([0u8; CL_R_FS_WORK_BYTES], GFP_KERNEL)?;
            let mut fs_s = KVBox::new([0u8; CL_R_FS_SEQ_BYTES], GFP_KERNEL)?;
            let mut ref_sc = KVBox::new([0u8; CL_R_SCENE_BYTES], GFP_KERNEL)?;
            let mut ref_ta_w = KVBox::new([0u8; CL_R_TA_WORK_BYTES], GFP_KERNEL)?;
            let mut ref_ta_s = KVBox::new([0u8; CL_R_TA_SEQ_BYTES], GFP_KERNEL)?;
            let mut ref_fs_w = KVBox::new([0u8; CL_R_FS_WORK_BYTES], GFP_KERNEL)?;
            let mut ref_fs_s = KVBox::new([0u8; CL_R_FS_SEQ_BYTES], GFP_KERNEL)?;
            let fs_seq_bytes = if is_g15s { 0x340 } else { CL_R_FS_SEQ_BYTES };
            let fs_uma_ptc = if is_g15s {
                crate::chip::CLASSIC_LAYOUT_G15S.fs_uma_ptc
            } else {
                crate::chip::CLASSIC_LAYOUT_G16G.fs_uma_ptc
            };
            let r0 = cmd::ClassicRenderRefs {
                ta_notifier: 0xffff_fc20_0010_0000,
                fs_notifier: 0xffff_fc20_0011_0000,
                qinfo: [0xffff_fc20_0012_0000, 0xffff_fc20_0013_0000],
                user_stamp: [0xffff_fc20_0014_0000, 0xffff_fc20_0015_0000],
                fw_stamp: [0xffff_fc20_0016_0000, 0xffff_fc20_0017_0000],
                uma_mgr: 0xffff_fc20_0018_0000,
                uma_aux: [0xffff_fc20_0019_0000, 0xffff_fc20_001a_0000],
                uma_gpu: 0x70_0400_0000,
                pb_mgr: 0xffff_fc20_001b_0000,
                pb_init_blocks: 512,
                parameter_id: 1,
                activity: [0xffff_fc20_001c_0000, 0xffff_fc20_001d_0000],
                counter: [2, 1],
                uma_submitted: 2,
                uuid: 100,
                usc_base: 0x10_2000_0000,
                event: [0x70, 0x71],
                binding_generation: 3,
            };
            let prefs = cmd::ClassicPassRefs {
                ta_work: 0xffff_fc20_0020_0000,
                ta_work_gva: 0x70_0500_0000,
                fs_work: 0xffff_fc20_0020_4000,
                fs_work_gva: 0x70_0500_4000,
                ta_seq: 0xffff_fc20_0020_2000,
                fs_seq: 0xffff_fc20_0020_6000,
                scene: 0xffff_fc20_0030_0000,
                tpc_gva: 0x70_0600_0000,
                tpc_fw: 0xffff_fc20_0040_0000,
                tilemap_gva: 0x70_0700_0000,
                heap_gva: 0x70_0800_0000,
                scene_user_gva: 0x70_0900_0000,
                scene_list_gva: 0x70_0a00_0000,
                scratch_fw: 0xffff_fc20_0050_0000,
                pre_gva: [0x70_0b00_0000, 0x70_0b01_0000, 0x70_0b02_0000],
                aux_gva: 0x70_0c00_0000,
            };
            let pkt0 = uapi::drm_aurora_pkt_render {
                vdm_ctrl_stream_base: 0x10_1100_0000,
                isp_scissor_base: 0x10_1200_0000,
                isp_dbias_base: 0x10_1300_0000,
                isp_oclqry_base: 0x10_1400_0000,
                depth_clear_value: 0x3f80_0000,
                isp_bgobjvals: 0x3ff,
                width_px: 1920,
                height_px: 1080,
                layers: 1,
                samples: 1,
                sample_size_bytes: 16,
                utile_width_px: 32,
                utile_height_px: 32,
                ..uapi::drm_aurora_pkt_render::default()
            };
            let geo = cmd::ClassicGeometry::new(&pkt0, prefs.heap_gva, 1, 16);
            let ray = [crate::rt::StageRay::default(); 2];
            let atts: &[(u64, u64)] = &[(0x10_5000_0000, 0x10_5001_0000)];
            assert_eq!(
                tpl.encode(
                    0, &mut *sc, &mut *ta_w, &mut *ta_s, &mut *fs_w, &mut *fs_s,
                    is_g15s, fs_uma_ptc, &r0, &prefs, &pkt0, &geo, None, 5, 0x100, false, &ray,
                    atts, |_, _| {}, |_, _| {}, |_, _| {}, |_, _| {},
                ),
                Path::Full
            );

            let r1 = cmd::ClassicRenderRefs {
                counter: [4, 3],
                uma_submitted: 4,
                uuid: 101,
                binding_generation: 4,
                ..r0
            };
            cmd::encode_classic_scene(&mut *ref_sc, &r1, &prefs, 5, 0x200, false);
            cmd::encode_classic_ta_v26(
                &mut *ref_ta_w, &mut *ref_ta_s, is_g15s, &r1, &prefs, &pkt0, &geo, None, 5, 0x200,
                &ray[0],
            );
            cmd::encode_classic_fs_v26_for(
                &mut *ref_fs_w, &mut *ref_fs_s, is_g15s, fs_uma_ptc, &r1, &prefs, &pkt0, &geo, 5,
                0x200, &ray[1],
            );
            cmd::encode_classic_fs_attachments(&mut *ref_fs_s, is_g15s, atts);

            // Corrupt unpatched bytes so State::Pending detects a mismatch and restores verify_*.
            sc[0] ^= 0xff;
            ta_w[0] ^= 0xff;
            ta_s[0] ^= 0xff;
            fs_w[0] ^= 0xff;
            fs_s[0] ^= 0xff;
            let ta_w_ptr = ta_w.as_ptr();
            let ta_s_ptr = ta_s.as_ptr();
            let fs_w_ptr = fs_w.as_ptr();
            let fs_s_ptr = fs_s.as_ptr();
            let (mut saw_ta_w, mut saw_ta_s, mut saw_fs_w, mut saw_fs_s) =
                (false, false, false, false);
            let p1 = tpl.encode(
                0, &mut *sc, &mut *ta_w, &mut *ta_s, &mut *fs_w, &mut *fs_s,
                is_g15s, fs_uma_ptc, &r1, &prefs, &pkt0, &geo, None, 5, 0x200, false, &ray, atts,
                |off, len| {
                    assert_eq!((off, len), (0, CL_R_TA_WORK_BYTES));
                    // SAFETY: `encode_cold` does not mutate `ta_w` while invoking `clean_ta_w`.
                    let snap = unsafe { core::slice::from_raw_parts(ta_w_ptr, CL_R_TA_WORK_BYTES) };
                    assert_eq!(snap, ref_ta_w.as_slice());
                    saw_ta_w = true;
                },
                |off, len| {
                    assert_eq!((off, len), (0, CL_R_TA_SEQ_BYTES));
                    // SAFETY: `encode_cold` does not mutate `ta_s` while invoking `clean_ta_s`.
                    let snap = unsafe { core::slice::from_raw_parts(ta_s_ptr, CL_R_TA_SEQ_BYTES) };
                    assert_eq!(snap, ref_ta_s.as_slice());
                    saw_ta_s = true;
                },
                |off, len| {
                    assert_eq!((off, len), (0, CL_R_FS_WORK_BYTES));
                    // SAFETY: `encode_cold` does not mutate `fs_w` while invoking `clean_fs_w`.
                    let snap = unsafe { core::slice::from_raw_parts(fs_w_ptr, CL_R_FS_WORK_BYTES) };
                    assert_eq!(snap, ref_fs_w.as_slice());
                    saw_fs_w = true;
                },
                |off, len| {
                    assert_eq!((off, len), (0, fs_seq_bytes));
                    // SAFETY: `encode_cold` does not mutate `fs_s` while invoking `clean_fs_s`.
                    let snap = unsafe { core::slice::from_raw_parts(fs_s_ptr, fs_seq_bytes) };
                    assert_eq!(snap, &ref_fs_s[..fs_seq_bytes]);
                    saw_fs_s = true;
                },
            );
            assert_eq!(p1, Path::Mismatch);
            assert!(saw_ta_w && saw_ta_s && saw_fs_w && saw_fs_s);
            assert_eq!(sc.as_slice(), ref_sc.as_slice());
            assert_eq!(
                tpl.encode(
                    0, &mut *sc, &mut *ta_w, &mut *ta_s, &mut *fs_w, &mut *fs_s,
                    is_g15s, fs_uma_ptc, &r1, &prefs, &pkt0, &geo, None, 5, 0x200, false, &ray,
                    atts, |_, _| {}, |_, _| {}, |_, _| {}, |_, _| {},
                ),
                Path::Full
            );
        }
        Ok(())
    }

    #[test]
    fn classic_render_template_patches_rotating_ct_slice() -> Result {
        let mut tpl = ClassicRenderTemplate::new()?;
        let mut sc = KVBox::new([0u8; CL_R_SCENE_BYTES], GFP_KERNEL)?;
        let mut ta_w = KVBox::new([0u8; CL_R_TA_WORK_BYTES], GFP_KERNEL)?;
        let mut ta_s = KVBox::new([0u8; CL_R_TA_SEQ_BYTES], GFP_KERNEL)?;
        let mut fs_w = KVBox::new([0u8; CL_R_FS_WORK_BYTES], GFP_KERNEL)?;
        let mut fs_s = KVBox::new([0u8; CL_R_FS_SEQ_BYTES], GFP_KERNEL)?;
        let mut ref_sc = KVBox::new([0u8; CL_R_SCENE_BYTES], GFP_KERNEL)?;
        let mut ref_ta_w = KVBox::new([0u8; CL_R_TA_WORK_BYTES], GFP_KERNEL)?;
        let mut ref_ta_s = KVBox::new([0u8; CL_R_TA_SEQ_BYTES], GFP_KERNEL)?;
        let mut ref_fs_w = KVBox::new([0u8; CL_R_FS_WORK_BYTES], GFP_KERNEL)?;
        let mut ref_fs_s = KVBox::new([0u8; CL_R_FS_SEQ_BYTES], GFP_KERNEL)?;
        let fs_uma_ptc = crate::chip::CLASSIC_LAYOUT_G15C.fs_uma_ptc;
        let r0 = cmd::ClassicRenderRefs {
            ta_notifier: 0xffff_fc20_0010_0000,
            fs_notifier: 0xffff_fc20_0011_0000,
            qinfo: [0xffff_fc20_0012_0000, 0xffff_fc20_0013_0000],
            user_stamp: [0xffff_fc20_0014_0000, 0xffff_fc20_0015_0000],
            fw_stamp: [0xffff_fc20_0016_0000, 0xffff_fc20_0017_0000],
            uma_mgr: 0xffff_fc20_0018_0000,
            uma_aux: [0xffff_fc20_0019_0000, 0xffff_fc20_001a_0000],
            uma_gpu: 0x70_0400_0000,
            pb_mgr: 0xffff_fc20_001b_0000,
            pb_init_blocks: 2048,
            parameter_id: 1,
            activity: [0xffff_fc20_001c_0000, 0xffff_fc20_001d_0000],
            counter: [2, 1],
            uma_submitted: 2,
            uuid: 200,
            usc_base: 0x10_2000_0000,
            event: [0x70, 0x71],
            binding_generation: 3,
        };
        let prefs = cmd::ClassicPassRefs {
            ta_work: 0xffff_fc20_0020_0000,
            ta_work_gva: 0x70_0500_0000,
            fs_work: 0xffff_fc20_0020_4000,
            fs_work_gva: 0x70_0500_4000,
            ta_seq: 0xffff_fc20_0020_2000,
            fs_seq: 0xffff_fc20_0020_6000,
            scene: 0xffff_fc20_0030_0000,
            tpc_gva: 0x70_0600_0000,
            tpc_fw: 0,
            tilemap_gva: 0x70_0700_0000,
            heap_gva: 0x70_0800_0000,
            scene_user_gva: 0x70_0900_0000,
            scene_list_gva: 0x70_0a00_0000,
            scratch_fw: 0xffff_fc20_0050_0000,
            pre_gva: [0x70_0b00_0000, 0x70_0b01_0000, 0x70_0b02_0000],
            aux_gva: 0x70_0c00_0000,
        };
        let pkt = uapi::drm_aurora_pkt_render {
            vdm_ctrl_stream_base: 0x10_1100_0000,
            isp_scissor_base: 0x10_1200_0000,
            isp_dbias_base: 0x10_1300_0000,
            isp_oclqry_base: 0x10_1400_0000,
            depth_clear_value: 0x3f80_0000,
            isp_bgobjvals: 0x3ff,
            width_px: 1920,
            height_px: 1200,
            layers: 1,
            samples: 1,
            sample_size_bytes: 40,
            utile_width_px: 32,
            utile_height_px: 32,
            ..uapi::drm_aurora_pkt_render::default()
        };
        let geo = cmd::ClassicGeometry::new(&pkt, prefs.heap_gva, 4, 15);
        let ray = [crate::rt::StageRay::default(); 2];
        let atts: &[(u64, u64)] = &[(0x10_5000_0000, 0x10_5001_0000)];
        let cl0 = cmd::ClassicClusterLayout::new_for(
            &geo, 0x70_8000_0000, 0x70_2006_0000, 4, crate::vm::PB_HEAP_MAX_BYTES as u64,
        )
        .ok_or(EINVAL)?;
        let cl1 = cmd::ClassicClusterLayout { ct: cl0.ct + 0xf_0000, ..cl0 };
        let cl2 = cmd::ClassicClusterLayout { ct: cl0.ct + 0x1e_0000, ..cl0 };

        assert_eq!(
            tpl.encode(
                0, &mut *sc, &mut *ta_w, &mut *ta_s, &mut *fs_w, &mut *fs_s,
                true, fs_uma_ptc, &r0, &prefs, &pkt, &geo, Some(&cl0), 5, 0x100, false, &ray,
                atts, |_, _| {}, |_, _| {}, |_, _| {}, |_, _| {},
            ),
            Path::Full
        );
        let r1 = cmd::ClassicRenderRefs { counter: [4, 3], uma_submitted: 4, uuid: 201, ..r0 };
        assert_eq!(
            tpl.encode(
                0, &mut *sc, &mut *ta_w, &mut *ta_s, &mut *fs_w, &mut *fs_s,
                true, fs_uma_ptc, &r1, &prefs, &pkt, &geo, Some(&cl1), 5, 0x200, false, &ray,
                atts, |_, _| {}, |_, _| {}, |_, _| {}, |_, _| {},
            ),
            Path::Verified
        );
        let r2 = cmd::ClassicRenderRefs { counter: [6, 5], uma_submitted: 6, uuid: 202, ..r0 };
        let ct_min = tpl.offs[0].ta_ct_min as usize;
        let ct_len = tpl.offs[0].ta_ct_len as usize;
        assert!(ct_len > 0);
        let mut saw_ct_clean = false;
        assert_eq!(
            tpl.encode(
                0, &mut *sc, &mut *ta_w, &mut *ta_s, &mut *fs_w, &mut *fs_s,
                true, fs_uma_ptc, &r2, &prefs, &pkt, &geo, Some(&cl2), 5, 0x300, false, &ray,
                atts,
                |off, len| {
                    if off == ct_min && len == ct_len {
                        saw_ct_clean = true;
                    }
                },
                |_, _| {}, |_, _| {}, |_, _| {},
            ),
            Path::Patched
        );
        assert!(saw_ct_clean);
        cmd::encode_classic_scene(&mut *ref_sc, &r2, &prefs, 5, 0x300, false);
        cmd::encode_classic_ta_v26(
            &mut *ref_ta_w, &mut *ref_ta_s, true, &r2, &prefs, &pkt, &geo, Some(&cl2), 5, 0x300,
            &ray[0],
        );
        cmd::encode_classic_fs_v26_for(
            &mut *ref_fs_w, &mut *ref_fs_s, true, fs_uma_ptc, &r2, &prefs, &pkt, &geo, 5, 0x300,
            &ray[1],
        );
        cmd::encode_classic_fs_attachments(&mut *ref_fs_s, true, atts);
        assert_eq!(sc.as_slice(), ref_sc.as_slice());
        assert_eq!(ta_w.as_slice(), ref_ta_w.as_slice());
        assert_eq!(ta_s.as_slice(), ref_ta_s.as_slice());
        assert_eq!(fs_w.as_slice(), ref_fs_w.as_slice());
        assert_eq!(&fs_s[..0x340], &ref_fs_s[..0x340]);

        // Switching from clustered to unclustered on the same slot must miss the key and match
        // a full unclustered encode (0x1c041 and 0x1c9d0 cleared to 0).
        let r3 = cmd::ClassicRenderRefs { counter: [8, 7], uma_submitted: 8, uuid: 203, ..r0 };
        assert_eq!(
            tpl.encode(
                0, &mut *sc, &mut *ta_w, &mut *ta_s, &mut *fs_w, &mut *fs_s,
                true, fs_uma_ptc, &r3, &prefs, &pkt, &geo, None, 5, 0x400, false, &ray, atts,
                |_, _| {}, |_, _| {}, |_, _| {}, |_, _| {},
            ),
            Path::Full
        );
        cmd::encode_classic_ta_v26(
            &mut *ref_ta_w, &mut *ref_ta_s, true, &r3, &prefs, &pkt, &geo, None, 5, 0x400, &ray[0],
        );
        assert_eq!(ta_w.as_slice(), ref_ta_w.as_slice());
        assert_eq!(ta_s.as_slice(), ref_ta_s.as_slice());
        Ok(())
    }
}
