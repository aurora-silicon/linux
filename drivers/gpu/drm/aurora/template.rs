// SPDX-License-Identifier: GPL-2.0-only

//! Render descriptor templates for SKSM and Classic G15.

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
enum State { Empty, Pending, Admitted, Rejected }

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

// Classic work slots are firmware-writable. Cache only the immutable register
// layout in host memory, never trust an old slot, and rebuild every header,
// timestamp, stamp, sequence and attachment list for the current submission.
const CLASSIC_ENTRIES: usize = 16;
const CLASSIC_BYTES: usize = cmd::G15_TA_BYTES + cmd::G15_FS_BYTES;

pub(crate) struct ClassicArgs<'a> {
    pub(crate) g15: bool,
    pub(crate) fs_uma_ptc: u64,
    pub(crate) r: &'a cmd::ClassicRenderRefs,
    pub(crate) p: &'a cmd::ClassicPassRefs,
    pub(crate) pkt: &'a uapi::drm_aurora_pkt_render,
    pub(crate) geo: &'a cmd::ClassicGeometry,
    pub(crate) cl: Option<&'a cmd::ClassicClusterLayout>,
    pub(crate) ctx: u32,
    pub(crate) target: u32,
    pub(crate) ray: &'a [crate::rt::StageRay; 2],
}

#[derive(Clone, Copy, PartialEq, Eq)]
struct ClassicKey {
    geo: cmd::ClassicGeometry,
    ctx: u32,
    generation: u8,
    clustered: bool,
    fs_uma_ptc: u64,
    controls: [u64; 3],
    surfaces: [u64; 4],
    pass: [u32; 9],
}

impl ClassicKey {
    fn new(a: &ClassicArgs<'_>) -> Self {
        let ClassicArgs { g15: _, fs_uma_ptc, r, p: _, pkt, geo, cl, ctx, target: _, ray: _ } = *a;
        let uapi::drm_aurora_pkt_render {
            ta_prior_render: _, ta_prior_compute: _, frag_prior_render: _, frag_prior_compute: _,
            vdm_ctrl_stream_base: _, isp_scissor_base: _, isp_dbias_base: _, isp_oclqry_base: _,
            depth_base, depth_comp_base, stencil_base, stencil_comp_base, zls_ctrl, ppp_ctrl,
            ppp_multisamplectl, render_flags: _, width_px, height_px, layers: _, samples: _,
            sample_size_bytes: _, utile_width_px: _, utile_height_px: _, isp_merge_upper_x,
            isp_merge_upper_y, isp_zls_pixels, depth_stride_bytes, depth_comp_stride_bytes,
            stencil_stride_bytes, stencil_comp_stride_bytes, depth_clear_value: _,
            isp_bgobjvals: _, bg: _, eot: _, partial_bg: _, partial_eot: _, sampler_heap: _,
            sampler_count: _, pad_sampler: _,
        } = *pkt;
        Self {
            geo: cmd::ClassicGeometry { layer_metadata: 0, ..*geo },
            ctx, generation: r.binding_generation, clustered: cl.is_some(), fs_uma_ptc,
            controls: [ppp_ctrl, ppp_multisamplectl, zls_ctrl],
            surfaces: [depth_base, depth_comp_base, stencil_base, stencil_comp_base],
            pass: [
                width_px, height_px, isp_merge_upper_x, isp_merge_upper_y, isp_zls_pixels,
                depth_stride_bytes, depth_comp_stride_bytes, stencil_stride_bytes,
                stencil_comp_stride_bytes,
            ],
        }
    }
}

pub(crate) struct ClassicCache {
    keys: KVVec<Option<(ClassicKey, State)>>,
    bytes: KVVec<u8>,
    victim: usize,
}

impl ClassicCache {
    pub(crate) fn new() -> Result<Self> {
        let mut keys = KVVec::new();
        let mut bytes = KVVec::new();
        keys.resize(CLASSIC_ENTRIES, None, GFP_KERNEL)?;
        bytes.resize(CLASSIC_ENTRIES * CLASSIC_BYTES, 0, GFP_KERNEL)?;
        Ok(Self { keys, bytes, victim: 0 })
    }

    pub(crate) fn invalidate(&mut self) {
        self.keys.fill(None);
        self.victim = 0;
    }
}

// These indices address the fixed G15 selector lists. Ray queries insert
// additional selectors and always use the reference encoder.
#[inline(never)]
fn patch_classic(ta: &mut [u8], fs: &mut [u8], a: &ClassicArgs<'_>) {
    use cmd::compact_va as va;
    let (p, r, pkt) = (a.p, a.r, a.pkt);
    let uuid = u64::from(r.uuid);
    let parameter = u64::from(r.parameter_id);
    let layer = a.geo.layer_metadata;
    let mut t = |i: usize, v| crate::abi::put_u64(ta, i * REGISTER_BYTES + 4, v);
    for i in [1, 2] { t(i, va(p.tilemap_gva)); }
    t(5, va(p.tpc_gva));
    for i in [6, 7] { t(i, va(p.heap_gva) | (1 << 63)); }
    for i in [12, 13] { t(i, va(p.pre_gva[0])); }
    for i in [14, 15] { t(i, va(p.pre_gva[1])); }
    t(17, va(p.pre_gva[2]) | (1 << 50));
    t(19, va(pkt.vdm_ctrl_stream_base) & !3);
    for i in [25, 26] { t(i, va(layer)); }
    if let Some(cl) = a.cl {
        for i in [3, 4] { t(i, va(cl.ct)); }
        t(21, va(cl.m2));
        t(22, va(cl.m3));
        t(23, cl.segment_control);
        t(24, cl.segment_index);
        for i in [29, 30] { t(i, va(cl.m4)); }
        t(31, cl.pb_pages);
        t(32, va(cl.m1));
    } else {
        t(31, 4 * u64::from(r.pb_init_blocks));
    }
    for i in [67, 68, 69] { t(i, uuid); }
    t(70, parameter);
    for i in [71, 72] { t(i, va(p.scene_list_gva)); }
    t(73, cmd::classic_scratch_word(p.scene_user_gva));

    let mut f = |i: usize, v| crate::abi::put_u64(fs, i * REGISTER_BYTES + 4, v);
    f(2, pkt.eot.rsrc_spec);
    f(3, r.usc_base.wrapping_add(u64::from(pkt.eot.usc_offset & !7)));
    f(4, pkt.bg.rsrc_spec);
    f(5, r.usc_base.wrapping_add(u64::from(pkt.bg.usc_offset & !7)));
    f(17, p.heap_gva & !63);
    f(18, pkt.isp_scissor_base & !3);
    f(19, pkt.isp_dbias_base & !3);
    f(25, u64::from(pkt.depth_clear_value));
    f(26, u64::from(cmd::isp_bgobjvals(pkt)));
    f(27, pkt.isp_oclqry_base & !15);
    f(51, p.tilemap_gva);
    f(52, layer);
    for i in [59, 60] { f(i, p.aux_gva); }
    f(75, parameter);
    f(76, va(p.scene_list_gva));
    for i in [79, 80, 81] { f(i, uuid); }
}

#[inline(never)]
pub(crate) fn encode_classic(
    ta: &mut [u8], ts: &mut [u8], fs: &mut [u8], qs: &mut [u8],
    cache: Option<&mut ClassicCache>, a: &ClassicArgs<'_>,
) -> Path {
    let encode = |ta: &mut [u8], ts: &mut [u8], fs: &mut [u8], qs: &mut [u8],
                  t: Option<&[u8]>, f: Option<&[u8]>| {
        cmd::encode_classic_ta_v26(
            ta, ts, a.g15, a.r, a.p, a.pkt, a.geo, a.cl, a.ctx, a.target, &a.ray[0], t,
        );
        cmd::encode_classic_fs_v26_for(
            fs, qs, a.g15, a.fs_uma_ptc, a.r, a.p, a.pkt, a.geo, a.ctx, a.target, &a.ray[1], f,
        );
    };
    let Some(cache) = cache.filter(|_| a.g15 && !a.ray.iter().any(|s| s.enabled())) else {
        encode(ta, ts, fs, qs, None, None);
        return Path::Full;
    };
    let key = ClassicKey::new(a);
    let hit = cache.keys.iter().position(|e| e.as_ref().is_some_and(|(k, _)| *k == key));
    let i = hit.unwrap_or(cache.victim);
    let state = hit.and_then(|_| cache.keys[i].as_ref().map(|e| e.1)).unwrap_or(State::Empty);
    let (t, f) = cache.bytes[i * CLASSIC_BYTES..(i + 1) * CLASSIC_BYTES]
        .split_at_mut(cmd::G15_TA_BYTES);
    if matches!(state, State::Admitted | State::Pending) {
        patch_classic(t, f, a);
        if state == State::Admitted {
            encode(ta, ts, fs, qs, Some(t), Some(f));
            return Path::Patched;
        }
    }
    encode(ta, ts, fs, qs, None, None);
    let reference_ta = &ta[0x40..0x40 + cmd::G15_TA_BYTES];
    let reference_fs = &fs[0x80..0x80 + cmd::G15_FS_BYTES];
    match state {
        State::Empty => {
            t.copy_from_slice(reference_ta);
            f.copy_from_slice(reference_fs);
            cache.keys[i] = Some((key, State::Pending));
            cache.victim = (i + 1) % CLASSIC_ENTRIES;
            Path::Full
        }
        State::Pending => {
            let same = t == reference_ta && f == reference_fs;
            cache.keys[i] = Some((key, if same { State::Admitted } else { State::Rejected }));
            if same { Path::Verified } else { Path::Mismatch }
        }
        State::Rejected | State::Admitted => Path::Full,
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

    #[test]
    fn classic_programs_match_reference() -> Result {
        let mut cache = ClassicCache::new()?;
        let mut work = alloc_buf(0x2000, 0xa5)?;
        let mut reference = alloc_buf(0x2000, 0x5a)?;
        let encode = |dst: &mut [u8], c: Option<&mut ClassicCache>, a: &ClassicArgs<'_>| {
            let (ta, rest) = dst.split_at_mut(0x940);
            let (ts, rest) = rest.split_at_mut(0x300);
            let (fs, qs) = rest.split_at_mut(0xca0);
            encode_classic(ta, ts, fs, qs, c, a)
        };
        for clustered in [false, true] {
            cache.invalidate();
            for i in 0..8u64 {
                let b = 0x10_0100_0000 + i * 0x10000;
                let mut pkt = base_pkt();
                pkt.vdm_ctrl_stream_base = b;
                pkt.isp_scissor_base = b + 0x100;
                pkt.isp_dbias_base = b + 0x200;
                pkt.isp_oclqry_base = b + 0x300;
                pkt.depth_clear_value = i as u32;
                pkt.isp_bgobjvals = i as u32 * 0x100;
                pkt.bg.rsrc_spec = i;
                pkt.eot.rsrc_spec = 2 * i;
                pkt.bg.usc_offset = (i * 8) as u32;
                pkt.eot.usc_offset = (i * 16) as u32;
                if i == 3 { pkt.depth_base = b; }
                let r = cmd::ClassicRenderRefs {
                    uuid: i as u32, parameter_id: i as u32 + 1, pb_init_blocks: i as u32,
                    usc_base: b, counter: [i + 1, i], binding_generation: u8::from(i >= 4),
                    ..Default::default()
                };
                let p = cmd::ClassicPassRefs {
                    ta_work: b, fs_work: b + 0x4000, ta_seq: b + 1, fs_seq: b + 2,
                    scene: b + 3, tpc_gva: b + 4, tilemap_gva: b + 5, heap_gva: b + 0x400,
                    pre_gva: [b + 7, b + 8, b + 9], scene_list_gva: b + 10,
                    scene_user_gva: b | ((i & 1) << 42), aux_gva: b + 12, ..Default::default()
                };
                let cl = cmd::ClassicClusterLayout {
                    ct: b, m1: b + 1, m2: b + 2, m3: b + 3, m4: b + 4,
                    segment_control: i, segment_index: i + 1, pb_pages: i + 2,
                    ..Default::default()
                };
                let geo = cmd::ClassicGeometry::new(&pkt, p.heap_gva, 2, 15);
                let a = ClassicArgs {
                    g15: true, fs_uma_ptc: 123, r: &r, p: &p, pkt: &pkt, geo: &geo,
                    cl: clustered.then_some(&cl), ctx: 3, target: i as u32 * 256,
                    ray: &[StageRay::default(); 2],
                };
                if i == 5 {
                    // Poison a selector in the pending generation. Reject it
                    // and always publish the reference bytes for this key.
                    cache.bytes[2 * CLASSIC_BYTES] ^= 1;
                }
                let expected = match i {
                    1 => Path::Verified, 2 => Path::Patched, 5 => Path::Mismatch,
                    _ => Path::Full,
                };
                assert_eq!(encode(&mut work, Some(&mut cache), &a), expected);
                assert_eq!(encode(&mut reference, None, &a), Path::Full);
                assert!(work[..0x1c20] == reference[..0x1c20]);
            }
        }
        Ok(())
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
}
