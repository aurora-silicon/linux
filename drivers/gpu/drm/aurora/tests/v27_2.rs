// SPDX-License-Identifier: GPL-2.0-only

//! KUnit tests: Firmware 27.2 (G13/G14 and J700) ABI, render, root, RT, and scheduling.

#[kernel::macros::kunit_tests(aurora_gpu_v27_2)]
mod suite {
    use super::super::helpers::*;
    use crate::*;
    use kernel::init::InPlaceInit;
    use kernel::prelude::*;
    use kernel::uapi;

    /* A packet of `body` and `subs`, each sub-block a type, a count and its payload. */
    fn packet_of(buf: &mut [u8], type_: u32, body: &[u8], subs: &[(u32, u16, &[u8])]) -> usize {
        let mut off = core::mem::size_of::<uapi::drm_aurora_pkt_hdr>();
        ok!(buf.get_mut(off..off + body.len())).copy_from_slice(body);
        off += body.len();
        for &(ty, count, payload) in subs {
            let size_bytes = core::mem::size_of::<uapi::drm_aurora_sub_hdr>() + payload.len();
            off = put_pod(buf, off, &uapi::drm_aurora_sub_hdr {
                type_: ty as u16, count, size_bytes: size_bytes as u32,
            });
            ok!(buf.get_mut(off..off + payload.len())).copy_from_slice(payload);
            off += payload.len();
        }
        put_pod(buf, 0, &pkt_hdr(type_ as u16, off));
        off
    }

    #[test]
    fn test_initdata_mmio_regmap_all_chips() {
        let (esz, mut hw) = (core::mem::size_of::<abi::FwRegmapEntry>(), kbuf!(0x2000));
        for spec in &chip::CHIPS {
            hw.fill(0);
            if spec.is_tier3() {
                /* Tier 3 builds its own 60-slot regmap (`v27_2_hw`), not an `MmioProfile`. */
                let cfg = ok!(v27_2_hw::lookup_v27_2_hw(spec.chip_id));
                let _ = ok!(v27_2_hw::populate_v27_2_regmap(
                    cfg, spec.default_sgx_phys, 0x100_0000, None, &mut hw,
                ));
                let s17 = v27_2_hw::V27_2_REGMAP_OFFSET + 17 * esz;
                checks!(rd64(&hw, s17 + 8) >= v27_2_hw::V27_2_MMIO_VA_BASE,
                    rd32(&hw, s17 + 0x10) != 0);
                eqs!(rd64(&hw, s17) => spec.default_sgx_phys);
                continue;
            }
            initdata::populate_mmio_regmap(spec, spec.default_sgx_phys, None, &mut hw);
            let s17 = 0x640 + 17 * esz;
            checks!(rd64(&hw, 0x640) != 0, rd64(&hw, 0x648) >= initdata::FW_MMIO_APERTURE_42BIT,
                rd32(&hw, s17 + 0x10) != 0);
            eqs!(rd64(&hw, s17) => spec.default_sgx_phys);
            if spec.chip_id == 0x6050 {
                let s3 = ok!(spec.mmio.windows.iter().find(|w| w.slot == 3));
                for i in 1..s3.count() { eqs!(s3.instance(i) - s3.instance(i - 1) => 0x200_0000); }
                eqs!(rd32(&hw, 0x640 + 3 * esz + 0x10) => s3.elem_size * s3.count() as u32);
            }
        }
        let ultra = ok!(chip::select_t6050(0x0b06_1100, 0x0002_040a));
        let win = |s: u8| ultra.mmio.windows.iter().find(|w| w.slot == s);
        eqs!((ok!(win(3)).count(), ok!(win(20)).count(), ok!(win(24)).count()) => (8, 12, 8),
            ok!(win(20)).instance(8) => 0x35a_8000, ok!(win(24)).instance(4) => 0x40_00ec_0000,
            (ok!(win(13)).count(), ok!(win(59)).count()) => (1, 4));
        hw.fill(0); initdata::populate_mmio_regmap(ultra, ultra.default_sgx_phys, None, &mut hw);
        for (slot, total) in [(20usize, 12 * 0x40000u32), (24, 8 * 0x10000), (59, 4 * 0x60000)] {
            let o = 0x640 + slot * esz;
            eqs!(rd64(&hw, o) => ultra.default_sgx_phys + ok!(win(slot as u8)).instance(0),
                rd32(&hw, o + 0x10) => total);
        }
    }

    #[test]
    fn test_active_slot_mask() {
        let mask = fw::ActiveSlotMask::new();
        checks!(mask.is_empty(), mask.snapshot().is_empty());
        eqs!(mask.snapshot().iter().count() => 0);

        for slot in [0u32, 63, 64, 127] {
            mask.set(slot);
        }
        // Out-of-range indices must be ignored safely.
        mask.set(chip::MAX_QIDS);
        mask.set(u32::MAX);
        checks!(!mask.is_empty());

        let mut got = [0usize; 4];
        let mut n = 0usize;
        for idx in mask.snapshot().iter() {
            got[n] = idx;
            n += 1;
        }
        eqs!(n => 4, got => [0, 63, 64, 127]);

        // Skip-mask across both 64-bit words.
        let skip = (1u128 << 0) | (1u128 << 64);
        let mut rem = [0usize; 4];
        let mut rn = 0usize;
        for idx in mask.snapshot_without_u128(skip).iter() {
            rem[rn] = idx;
            rn += 1;
        }
        eqs!(rn => 2, rem[..2] => [63, 127]);

        // Clear/wrap/re-set across word boundary and verify empty state.
        for slot in [0u32, 63, 64, 127] {
            mask.clear(slot);
        }
        checks!(mask.is_empty(), mask.snapshot().is_empty());
        mask.set(127);
        mask.set(0);
        mask.clear(127);
        let mut wrapped = [0usize; 2];
        let mut wn = 0usize;
        for idx in mask.snapshot().iter() {
            wrapped[wn] = idx;
            wn += 1;
        }
        eqs!(wn => 1, wrapped[0] => 0);
        mask.clear(0);
        checks!(mask.is_empty());

        // clear_if_idle must leave an already-busy slot set without clearing it,
        // clear an idle slot, and re-arm if a flight appears between the clear and recheck.
        mask.set(v27_2_rt::FS_EVENT_SLOT);
        let calls = core::sync::atomic::AtomicUsize::new(0);
        checks!(
            !mask.clear_if_idle(v27_2_rt::FS_EVENT_SLOT, || {
                calls.fetch_add(1, core::sync::atomic::Ordering::Relaxed);
                1
            }),
            mask.is_set(v27_2_rt::FS_EVENT_SLOT)
        );
        eqs!(calls.load(core::sync::atomic::Ordering::Relaxed) => 1);

        let raced = core::sync::atomic::AtomicUsize::new(0);
        checks!(
            !mask.clear_if_idle(v27_2_rt::FS_EVENT_SLOT, || {
                raced.fetch_add(1, core::sync::atomic::Ordering::Relaxed)
            }),
            mask.is_set(v27_2_rt::FS_EVENT_SLOT)
        );
        eqs!(raced.load(core::sync::atomic::Ordering::Relaxed) => 2);

        checks!(
            mask.clear_if_idle(v27_2_rt::FS_EVENT_SLOT, || 0),
            !mask.is_set(v27_2_rt::FS_EVENT_SLOT)
        );
    }

    #[test]
    fn test_aux_slot_aliases() {
        let aliases = fw::AuxSlotAliases::new();
        let both = (1u128 << 0x70) | (1u128 << 0x71);
        eqs!(
            aliases.resolve(0x70) => 0x70,
            aliases.resolve(0x71) => 0x71,
            aliases.resolve(chip::MAX_QIDS) => chip::MAX_QIDS,
            aliases.resolve_mask(0) => 0,
            aliases.resolve_mask(both) => both
        );

        aliases.set(0x70, 0x71);
        eqs!(
            aliases.resolve(0x70) => 0x71,
            aliases.resolve(0x71) => 0x71,
            aliases.resolve_mask(1u128 << 0x70) => 1u128 << 0x71,
            aliases.resolve_mask(both) => 1u128 << 0x71,
            aliases.resolve_mask((1u128 << 0x10) | both) => (1u128 << 0x10) | (1u128 << 0x71)
        );

        // Out-of-range and self aliases are ignored.
        aliases.set(0x71, 0x71);
        aliases.set(chip::MAX_QIDS, 0x71);
        aliases.set(0x72, chip::MAX_QIDS);
        aliases.set(u32::MAX, 0x71);
        eqs!(aliases.resolve(0x71) => 0x71, aliases.resolve(0x72) => 0x72);

        // Mismatched primary must not clear an active alias.
        aliases.clear_for(0x70, 0x73);
        eqs!(aliases.resolve(0x70) => 0x71);

        // Overwrite with a new primary and clear with the matching primary.
        aliases.set(0x70, 0x73);
        eqs!(
            aliases.resolve(0x70) => 0x73,
            aliases.resolve_mask(1u128 << 0x70) => 1u128 << 0x73
        );
        aliases.clear_for(0x70, 0x73);
        eqs!(
            aliases.resolve(0x70) => 0x70,
            aliases.resolve_mask(1u128 << 0x70) => 1u128 << 0x70
        );
    }

    /* The A18 Pro on 27.2 runs the M5 command layout over G17P's Gen1 register file (#5996):
     * its compute ray registers take the Gen1 table words, scratch size, tail, stack and window
     * (drm/asahi #6127), while every other M5 board keeps the M5 words. */
    #[test]
    fn test_j700_27_2_compute_ray_gen1_registers() {
        let hal200 = ok!(chip::lookup_by_id(0x8140));
        let limits = ring::RenderLimits::of(j700_27_2());
        checks!(limits.ray == rt::Tier::Gen1Resources, limits.render_ray,
                ring::RenderLimits::of(hal200).ray == rt::Tier::G17p);

        /* Both models from one layout: the Gen2 pool envelope stays, the registers take Gen1. */
        let layout = 0x0130_0000_6001_0070;
        let q = mesa_ray_query(layout, 0x10_0040_0000);
        let gen1 = |q: &uapi::drm_aurora_ray_query| {
            rt::ComputeRay::new(q, rt::Tier::Gen1Resources)
        };
        let m5 = ok!(rt::ComputeRay::new(&q, rt::Tier::M5));
        let ray = ok!(gen1(&q));
        checks!(ray.gen1 == ok!(rt::Gen1Scratch::new(layout)), ray.gen2 == m5.gen2,
                ray.tables == m5.tables, ray.scratch() && ray.traces());
        eqs!((ray.gen1.pages(), ray.gen2.pages(), ray.auxiliary) => (989, 0x3f3, 0));

        let mut d = [0u8; 0x1000];
        let args = cmd::SksmComputeArgs {
            num_clusters: 1, j813: true, g17p_regs: true, ray, ..compute_args()
        };
        cmd::encode_sksm_compute_m5(&mut d, &args);
        let rq = desc_regs_at(&d, 0x40, 0x748);
        eqs!(rq.first().copied() => Some((0x17d9, 1)), compute_checkpoints(&d) => [35, 36, 36, 37],
             rq.len() => 37, rt_reg(&rq, 0x1a141) => None);
        check_rt_tbl(&rq, [0x1a089, 0x1a091, 0x1a059, 0x1a061, 0x1a0b9, 0x1a0c1],
                     ray.tables.gen1_words());
        check_rt_regs(&rq, &[
            (0x1a089, 0x10_0040_0080), (0x1a091, 0xc000_3800), (0x1a059, 0x6f_0000_0000),
            (0x1a061, 0x3feff), (0x1a0b9, 0x100_1002_0000), (0x1a0c1, 0x160_0000_0000),
            (0x101d1, 0x403dd), (0x0d479, rt::G17P_TAIL), (0x1a0e9, 0x70), (0x107a1, 0x160_0000),
        ]);

        /* Without scratch: the native disabled words, no SCS bracket. */
        let tables = ok!(gen1(&mesa_ray_query(0, 0x10_0040_0000)));
        checks!(tables.traces() && !tables.scratch());
        let args = cmd::SksmComputeArgs { ray: tables, ..args };
        cmd::encode_sksm_compute_m5(&mut d, &args);
        let plain = desc_regs_at(&d, 0x40, 0x748);
        eqs!(compute_checkpoints(&d) => [34, 35, 35, 36], plain.len() => 36);
        check_rt_regs(&plain, &[
            (0x1a089, 0x10_0040_0080), (0x101d1, 0), (0x0d479, 0), (0x1a0e9, 8),
            (0x107a1, 0xff_0000),
        ]);
        checks!(plain.iter().all(|&(r, _)| r != 0x17d9));

        /* Gen1 owns its tail, so an auxiliary allocation is refused, with scratch or without; so
         * are cliques without a payload, which enable Gen2 storage but no Gen1 scratch. */
        let mut aux_q = q;
        aux_q.auxiliary = 16;
        let mut lone_aux = mesa_ray_query(0, 0x10_0040_0000);
        lone_aux.auxiliary = 16;
        let mut padded = q;
        padded.pad = 1;
        let cliques = mesa_ray_query((1 << 24) | 8, 0x10_0040_0000);
        checks!(ok!(rt::ComputeRay::new(&cliques, rt::Tier::M5)).gen2.enabled());
        for bad in [aux_q, lone_aux, padded, cliques] {
            eqs!(gen1(&bad).err() => Some(EINVAL));
        }

        /* Other M5 boards keep the M5 table words, Gen2 scratch and auxiliary word. */
        let aux = ok!(rt::ComputeRay::new(&aux_q, rt::Tier::M5));
        cmd::encode_sksm_compute_m5(&mut d, &cmd::SksmComputeArgs { ray: aux, ..compute_args() });
        check_rt_regs(&desc_regs_at(&d, 0x40, 0x748), &[
            (0x1a089, 0x8_0010_0040_0080), (0x1a059, 0x10_0040_0000), (0x1a061, 1),
            (0x101d1, 0x403f3), (0x0d479, 16), (0x1a141, 0x13e_c000),
        ]);
    }

    /* The A18 Pro's render stages on 27.2 (drm/asahi #6127, `build_ta_registers_len_into`,
     * `build_fragment_registers_into`): Gen1 words in the M5 register arrays, bracketed by
     * 0x17e1 and 0x17d9, and bit 61 of each traced stage's kick. */
    #[test]
    fn test_j700_27_2_render_ray_gen1_registers() {
        use cmd::SksmRenderArgs as RA;
        use template::Path as TP;
        const TA_TBL: [u32; 6] = [0x1a099, 0x1a0a1, 0x1a069, 0x1a071, 0x1a0c9, 0x1a0d1];
        const FS_TBL: [u32; 6] = [0x1a0a9, 0x1a0b1, 0x1a079, 0x1a081, 0x1a0d9, 0x1a0e1];
        let pkt = uapi::drm_aurora_pkt_render {
            vdm_ctrl_stream_base: 0x5a_fd00_0000, isp_scissor_base: 0x5a_fe00_0000,
            width_px: 256, height_px: 256, layers: 1, samples: 1, sample_size_bytes: 4,
            utile_width_px: 32, utile_height_px: 32, ..Default::default()
        };
        let stage = ok!(rt::StageRay::new(
            &mesa_ray_query(0x0130_0000_6001_0070, 0x10_0040_0000), rt::Tier::Gen1Resources));
        let none = rt::StageRay::default();
        let base = RA { j813: true, g17p_regs: true, ..render_args(&pkt) };
        let (mut ta, mut fs) = (kbuf!(template::TA_BYTES), kbuf!(template::FRAGMENT_BYTES));
        let (ta0, fs0) = cmd::encode_sksm_render_m5(&mut ta, &mut fs, &base);
        let (ta_plain, fs_plain) = (desc_regs_at(&ta, 0x60, 0x768), desc_regs_at(&fs, 0xa0, 0x7a8));
        check_rt_tbl(&ta_plain, TA_TBL, [0; 6]);
        check_rt_tbl(&fs_plain, FS_TBL, [0; 6]);
        check_rt_regs(&ta_plain, &[
            (0x101c9, 0), (0x0d471, 0), (0x1a0f1, 8), (0x1a149, 0), (0x10799, 0xff_0000)]);
        check_rt_regs(&fs_plain, &[
            (0x101c1, 0), (0x0d469, 0), (0x1a0f9, 8), (0x1a151, 0), (0x10791, 0xff_0200)]);

        /* Each stage is encoded on its own: the other one's array does not change. */
        for (vertex, fragment) in [(true, true), (true, false), (false, true)] {
            let ray = [if vertex { stage } else { none }, if fragment { stage } else { none }];
            let (ta1, fs1) = cmd::encode_sksm_render_m5(&mut ta, &mut fs, &RA { ray, ..base });
            let ta_rq = desc_regs_at(&ta, 0x60, 0x768);
            let fs_rq = desc_regs_at(&fs, 0xa0, 0x7a8);
            let (v, f) = (usize::from(vertex), usize::from(fragment));
            eqs!((ta_rq.len(), fs_rq.len()) => (ta_plain.len() + 2 * v, fs_plain.len() + 2 * f),
                 [0x38, 0x3a, 0x3c].map(|o| usize::from(rd16(&ta, o)))
                     => [ta_rq.len() - 3, ta_rq.len(), ta_rq.len()],
                 [0x80, 0x82, 0x84, 0x88].map(|o| usize::from(rd16(&fs, o)))
                     => [fs_rq.len() - 4, fs_rq.len() - 2, fs_rq.len() - 2, fs_rq.len()],
                 (ta1[0], fs1[0]) => (
                     ta0[0].map(|(o, n)| (o, n + 2 * v as u8)),
                     fs0[0].map(|(o, n)| (o, n + 2 * f as u8)),
                 ),
                 fs1[1..] => fs0[1..]);
            let at = |regs: &KVec<(u32, u64)>, r: u32| regs.iter().position(|&(x, _)| x == r);
            /* The brackets, and no register but them moves. */
            for (rq, plain, on, open, close) in [
                (&ta_rq, &ta_plain, vertex, 0, 0x1740), (&fs_rq, &fs_plain, fragment, 1, 0x1731),
            ] {
                let (enter, leave) = (at(rq, 0x17e1), at(rq, 0x17d9));
                let edge = ok!(at(rq, close));
                eqs!(enter => on.then_some(open),
                     leave => on.then_some(if close == 0x1740 { edge - 1 } else { edge + 1 }));
                checks!(rq.iter().map(|r| r.0).filter(|r| !matches!(r, 0x17e1 | 0x17d9))
                            .eq(plain.iter().map(|r| r.0)),
                        on || rq.iter().eq(plain.iter()));
            }
            eqs!(at(&ta_rq, 0x1748) => Some(v), at(&fs_rq, 0x1739) => Some(0));
            if vertex {
                check_rt_tbl(&ta_rq, TA_TBL, stage.tables.gen1_words());
                check_rt_regs(&ta_rq, &[
                    (0x1a099, 0x10_0040_0080), (0x1a0a1, 0xc000_3800), (0x1a069, 0x6f_0000_0000),
                    (0x1a071, 0x3feff), (0x1a0c9, 0x100_1002_0000), (0x1a0d1, 0x160_0000_0000),
                    (0x101c9, 0x403dd), (0x0d471, 8), (0x1a0f1, 0x70), (0x1a149, 0),
                    (0x10799, 0x160_0000), (0x17e1, 1), (0x17d9, 1),
                ]);
            }
            if fragment {
                check_rt_tbl(&fs_rq, FS_TBL, stage.tables.gen1_words());
                check_rt_regs(&fs_rq, &[
                    (0x101c1, 0x403dd), (0x0d469, 8), (0x1a0f9, 0x70), (0x1a151, 0),
                    (0x10791, 0x160_0200), (0x17e1, 1), (0x17d9, 1),
                ]);
            }
        }

        /* The mesh rendering buffer keeps its place after the window. */
        let mesh = RA { ray: [stage, none], mesh_storage: 0x10_0250_0001, ..base };
        cmd::encode_sksm_render_m5(&mut ta, &mut fs, &mesh);
        let regs = desc_regs_at(&ta, 0x60, 0x768);
        let window = ok!(regs.iter().position(|&(r, _)| r == 0x10799));
        eqs!(regs.get(window + 1).copied() => Some((0x1ca48, 0x10_0250_0001)));

        /* An M5 board's renders encode no ray state, whatever they carry. */
        let m5 = RA { j813: true, ..render_args(&pkt) };
        let (mut ta2, mut fs2) = (kbuf!(template::TA_BYTES), kbuf!(template::FRAGMENT_BYTES));
        cmd::encode_sksm_render_m5(&mut ta, &mut fs, &m5);
        cmd::encode_sksm_render_m5(&mut ta2, &mut fs2, &RA { ray: [stage, stage], ..m5 });
        checks!(ta.as_slice() == ta2.as_slice(), fs.as_slice() == fs2.as_slice());

        /* Both kicks carry the scratch bit, and name the array ends above. */
        let (ta1, fs1) =
            cmd::encode_sksm_render_m5(&mut ta, &mut fs, &RA { ray: [stage, stage], ..base });
        let mut ke = [0u8; 0x200];
        for (is_frag, rce) in [(false, ta1), (true, fs1)] {
            for scs in [false, true] {
                cmd::encode_sksm_render_kick_entry(
                    &mut ke, true, is_frag, 1, 2, 1, 0, &[], fw_va(0x10_0000), 0x70_0404_0000,
                    fw_va(0x20_0000), 32, rce, false, None, scs,
                );
                eqs!(rd64(&ke, 0) >> 61 & 1 => u64::from(scs),
                     rd64(&ke, 0x150) >> 43 => u64::from(ok!(rce[0]).1));
            }
        }

        /* Traced renders take templates of their own, which patch to the full encoding. */
        let mut tpl = ok!(template::TemplateSlot::new_for(true));
        let traced = RA { ray: [stage, stage], ..base };
        let mut enc = |args: &RA<'_>, ta: &mut KVec<u8>, fs: &mut KVec<u8>| {
            Some(template::encode(
                ta.as_mut_slice().try_into().ok()?, fs.as_mut_slice().try_into().ok()?, 0, args,
                &mut tpl,
            ))
        };
        for (n, args, want) in [
            (0u64, &base, TP::Full), (1, &traced, TP::Full), (2, &traced, TP::Verified),
            (3, &traced, TP::Patched), (4, &base, TP::Verified), (5, &traced, TP::Patched),
        ] {
            let args = RA {
                ordinal: n, stamp_val: 0x100 * (n as u32 + 1), pass_seq: n as u8,
                ta_kick_ts: 0x100 + n, fs_kick_ts: 0x100 + n,
                tilemap_va: 0x10_0210_0000 + 0x4000 * n, ..*args
            };
            let (rce, path) = ok!(enc(&args, &mut ta, &mut fs));
            let full = cmd::encode_sksm_render_m5(&mut ta2, &mut fs2, &args);
            eqs!(path => want, rce => full);
            checks!(ta.as_slice() == ta2.as_slice(), fs.as_slice() == fs2.as_slice());
        }
    }

    #[test]
    fn test_j700_27_2_ray_resources_decode() {
        use core::mem::size_of;
        use uapi::drm_aurora_sub_type_DRM_AURORA_SUB_RAY_QUERY as RAY;
        use uapi::drm_aurora_sub_type_DRM_AURORA_SUB_RENDER_PROGRAMS_V2 as V2;
        use uapi::drm_aurora_sub_type_DRM_AURORA_SUB_RESOURCES as V1;
        const RENDER: u32 = uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER;
        const COMPUTE: u32 = uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE;
        const RQ: usize = rt::RAY_QUERY_SIZE;
        let board = &chip::M5_J700_26B123;
        let policy = ok!(resources::M5Policy::new(board, &[0x1f], 6));
        let res = ring::PlanResources {
            policy: &policy, priority: 2, render: true, render_v2: true,
        };
        let limits = ring::RenderLimits::of(j700_27_2());
        let mut buf = kbuf!(uapi::DRM_AURORA_MAX_PKT_BYTES as usize);
        let layout = 0x0130_0000_6001_0070;
        let (small, zero) = ((1u64 << 32) | (1 << 24) | 8, uapi::drm_aurora_ray_query::default());
        let q = mesa_ray_query(layout, 0x10_0040_0000);
        let stages = |v: &uapi::drm_aurora_ray_query, f: &uapi::drm_aurora_ray_query| {
            let mut b = [0u8; 2 * RQ];
            put_pod(&mut b, 0, v);
            put_pod(&mut b, RQ, f);
            b
        };

        /* Renders: the program list plans the pool with the larger stage's Gen2 envelope,
         * whichever sub-block comes first. */
        let mut render = [0u8; size_of::<uapi::drm_aurora_pkt_render>()];
        put_pod(&mut render, 0, &uapi::drm_aurora_pkt_render {
            width_px: 64, height_px: 64, layers: 1, samples: 1, sample_size_bytes: 8,
            utile_width_px: 32, utile_height_px: 32,
            vdm_ctrl_stream_base: 0x10_1000_0000, isp_scissor_base: 0x10_1000_1000,
            ..Default::default()
        });
        let entries = [rprog(0, 512, 0, 0, 0, 0), rprog(1, 256, 2, 0, 128, 0)];
        const V1_SZ: usize = size_of::<uapi::drm_aurora_render_program>();
        const V2_SZ: usize = size_of::<uapi::drm_aurora_render_program_v2>();
        let (mut v1, mut v2) = ([0u8; 2 * V1_SZ], [0u8; 2 * V2_SZ]);
        for (i, legacy) in entries.iter().enumerate() {
            put_pod(&mut v1, i * V1_SZ, legacy);
            put_pod(&mut v2, i * V2_SZ, &uapi::drm_aurora_render_program_v2 {
                legacy: *legacy, threads: 0, usage_flags: 0,
            });
        }
        let plan = |pages| policy.plan_render(
            entries.iter().map(resources::RenderProgram::from_uapi), 2, pages);
        let (plain, traced) = (ok!(plan(0)), ok!(plan(0x3f3)));
        checks!(traced.ideal_bytes > plain.ideal_bytes, traced.stages == plain.stages);
        /* Stock's sizing: (pages + inventory) of scratch and twelve pages of spill state on each
         * of the five cores, then whole blocks. */
        let extra = (0x3f3 + 0x3f3u64.div_ceil(256) + 12) * 5 * 4096;
        let block = board.block_bytes() as u64;
        checks!((traced.ideal_bytes - plain.ideal_bytes).abs_diff(extra) < block);

        let both = stages(&q, &q);
        let mixed = stages(&mesa_ray_query(small, 0x10_0040_0000), &q);
        for (subs, want, fragment_only) in [
            (&[(V2, 2, &v2[..]), (RAY, 2, &both[..])][..], traced, false),
            (&[(RAY, 2, &both[..]), (V2, 2, &v2[..])][..], traced, false),
            (&[(RAY, 2, &both[..]), (V1, 2, &v1[..])][..], traced, false),
            (&[(V2, 2, &v2[..]), (RAY, 2, &mixed[..])][..], traced, false),
            (&[(V2, 2, &v2[..]), (RAY, 2, &stages(&zero, &q)[..])][..], traced, true),
            (&[(V2, 2, &v2[..]), (RAY, 2, &stages(&zero, &zero)[..])][..], plain, true),
            (&[(V2, 2, &v2[..])][..], plain, true),
        ] {
            let n = packet_of(&mut buf, RENDER, &render, subs);
            let cmd = ok!(ring::decode_packet(ok!(buf.get(..n)), &limits, Some(&res)));
            eqs!(cmd.render_plan => want, cmd.render_ray[0].enabled() => !fragment_only,
                 cmd.traces_rays() => cmd.render_ray[1].enabled());
        }
        let n = packet_of(&mut buf, RENDER, &render, &[(V2, 2, &v2), (RAY, 2, &both)]);
        /* Pools only: M5's own registers have no render-stage form, and HAL200 plans no list. */
        for id in [0x6050, 0x8142, 0x8152] {
            let m5 = ring::RenderLimits::of(ok!(chip::lookup_by_id(id)));
            eqs!(ring::decode_packet(ok!(buf.get(..n)), &m5, Some(&res)).err()
                     => Some(EOPNOTSUPP));
        }

        /* Malformed: scratch without a program list, on one stage only, two of the sub-block, a
         * wrong count, an auxiliary allocation, and cliques without a payload. */
        let one = |f: &dyn Fn(&mut uapi::drm_aurora_ray_query)| {
            let mut b = q; f(&mut b); (stages(&b, &zero), stages(&zero, &b))
        };
        let (aux, empty) = (one(&|b| b.auxiliary = 8), one(&|b| b.scs_layout = (1 << 24) | 8));
        for subs in [
            &[(RAY, 2, &both[..])][..],
            &[(V2, 2, &v2[..]), (RAY, 2, &both[..]), (RAY, 2, &both[..])][..],
            &[(V2, 2, &v2[..]), (RAY, 1, &both[..RQ])][..],
            &[(V2, 2, &v2[..]), (RAY, 2, &aux.0[..])][..],
            &[(V2, 2, &v2[..]), (RAY, 2, &aux.1[..])][..],
            &[(V2, 2, &v2[..]), (RAY, 2, &empty.0[..])][..],
            &[(V2, 2, &v2[..]), (RAY, 2, &empty.1[..])][..],
        ] {
            let n = packet_of(&mut buf, RENDER, &render, subs);
            eqs!(ring::decode_packet(ok!(buf.get(..n)), &limits, Some(&res)).err()
                     => Some(EINVAL));
        }

        /* Dispatches: the Gen2 envelope with compute's eight-page tail. */
        let mut compute = [0u8; size_of::<uapi::drm_aurora_pkt_compute>()];
        put_pod(&mut compute, 0, &uapi::drm_aurora_pkt_compute {
            cdm_ctrl_stream_base: 0x40_0000_4000, cdm_ctrl_stream_end: 0x40_0000_8000,
            ..Default::default()
        });
        let mut prog = [0u8; size_of::<uapi::drm_aurora_compute_program>()];
        put_pod(&mut prog, 0, &program(512, 0, 0, 0, 0, 64));
        let (mut cq, mut bad) = ([0u8; RQ], [0u8; RQ]);
        put_pod(&mut cq, 0, &q);
        put_pod(&mut bad, 0, &uapi::drm_aurora_ray_query { auxiliary: 8, ..q });
        let mut demand = policy.demand();
        ok!(demand.include_compute(
            ok!(resources::ComputeStorage::from_uapi(&program(512, 0, 0, 0, 0, 64)))));
        let want = ok!(policy.plan(&demand, 2, 0x3f3, 0));
        for subs in [[(V1, 1, &prog[..]), (RAY, 1, &cq[..])],
                     [(RAY, 1, &cq[..]), (V1, 1, &prog[..])]] {
            let n = packet_of(&mut buf, COMPUTE, &compute, &subs);
            let cmd = ok!(ring::decode_packet(ok!(buf.get(..n)), &limits, Some(&res)));
            eqs!(cmd.compute_plan => want, cmd.compute_ray.gen1.pages() => 989);
        }
        checks!(want.ideal_bytes > ok!(policy.plan(&demand, 2, 0, 0)).ideal_bytes);
        for subs in [&[(RAY, 1, &cq[..])][..], &[(V1, 1, &prog[..]), (RAY, 1, &bad[..])][..]] {
            let n = packet_of(&mut buf, COMPUTE, &compute, subs);
            eqs!(ring::decode_packet(ok!(buf.get(..n)), &limits, Some(&res)).err()
                     => Some(EINVAL));
        }
    }

    #[test]
    fn test_tier3_compute_partial_wakeup_recheck() {
        let mut g = ok!(v27_2_rt::Tier3CursorGate::new_boxed(1, 0));
        checks!(!g.compute_outstanding());
        // Two commands in one submission: stamps 2 and 3, cursor ordinals 2 and 3.
        g.push_compute(0, 2, 2);
        g.push_compute(0, 3, 3);
        checks!(g.compute_outstanding());
        // The only wakeup sees the first command retired and the second stamp absent.
        // Nothing is pending an epilogue, so only the outstanding flight asks for a recheck.
        eqs!(g.completed_compute_q(0, 2, 2) => (2, false));
        checks!(g.compute_outstanding());
        // The stamp arrives without a notification, then the cursor.
        eqs!(g.completed_compute_q(0, 2, 3) => (2, true));
        checks!(g.compute_outstanding());
        eqs!(g.completed_compute_q(0, 3, 3) => (3, false));
        checks!(!g.compute_outstanding());
        // A later batch that retires in one pass leaves nothing to recheck.
        g.push_compute(0, 4, 4);
        g.push_compute(0, 5, 5);
        eqs!(g.completed_compute_q(0, 5, 5) => (5, false));
        checks!(!g.compute_outstanding());

        // Pipelined render passes share FS_EVENT_SLOT too: a partial wakeup
        // keeps render_outstanding() true until the remaining render retires.
        checks!(!g.render_outstanding());
        g.push_render(1, 2, 2);
        g.push_render(2, 3, 4);
        checks!(g.render_outstanding());
        eqs!(g.completed_render(2, 2, 1) => (1, false));
        checks!(g.render_outstanding());
        eqs!(g.completed_render(3, 4, 2) => (2, false));
        checks!(!g.render_outstanding());

        // The recheck is armed only while healthy, outstanding and inside the
        // hang window of the last progress.
        let ms = 1_000_000u64;
        checks!(
            v27_2_rt::tier3_recheck_due(true, true, Some(100 * ms), 105 * ms, 10_000 * ms),
            !v27_2_rt::tier3_recheck_due(true, false, Some(100 * ms), 105 * ms, 10_000 * ms),
            !v27_2_rt::tier3_recheck_due(false, true, Some(100 * ms), 105 * ms, 10_000 * ms),
            !v27_2_rt::tier3_recheck_due(true, true, None, 105 * ms, 10_000 * ms),
            !v27_2_rt::tier3_recheck_due(true, true, Some(100 * ms), 10_100 * ms, 10_000 * ms),
            v27_2_rt::tier3_recheck_due(true, true, Some(100 * ms), 10_099 * ms, 10_000 * ms),
            v27_2_rt::tier3_recheck_due(true, true, Some(200 * ms), 100 * ms, 10_000 * ms)
        );
        // Adaptive hrtimer backoff resets on progress, doubles on idle ticks, and stops when idle.
        eqs!(
            v27_2_rt::TIER3_EPILOGUE_RECHECK_NS => 10_000,
            v27_2_rt::tier3_recheck_next(false, false, 4) => (None, 0),
            v27_2_rt::tier3_recheck_next(false, true, 4) => (None, 0),
            v27_2_rt::tier3_recheck_next(true, true, 5) => (Some(20_000), 0),
            v27_2_rt::tier3_recheck_next(true, false, 0) => (Some(40_000), 1),
            v27_2_rt::tier3_recheck_next(true, false, 1) => (Some(80_000), 2),
            v27_2_rt::tier3_recheck_next(true, false, 8) => (Some(10_000_000), 9),
            v27_2_rt::tier3_recheck_next(true, false, 9) => (Some(10_000_000), 9)
        );
        // Epilogue fast polls are capped at TIER3_EPILOGUE_MAX_TRIES (~240 us), then transition
        // to exponential backoff even if another engine reports progress.
        let ep_max = v27_2_rt::TIER3_EPILOGUE_MAX_TRIES;
        eqs!(
            ep_max => 24,
            v27_2_rt::tier3_recheck_next_epilogue(false, false, true, 3, 5) => (None, 0, 0),
            v27_2_rt::tier3_recheck_next_epilogue(true, false, false, 0, 5) => (Some(40_000), 1, 0),
            v27_2_rt::tier3_recheck_next_epilogue(true, true, false, 4, 5) => (Some(20_000), 0, 0),
            v27_2_rt::tier3_recheck_next_epilogue(true, false, true, 2, 0) => (Some(10_000), 0, 1),
            v27_2_rt::tier3_recheck_next_epilogue(true, false, true, 0, ep_max - 1) => (Some(10_000), 0, ep_max),
            v27_2_rt::tier3_recheck_next_epilogue(true, false, true, 0, ep_max) => (Some(40_000), 1, ep_max),
            v27_2_rt::tier3_recheck_next_epilogue(true, true, true, 1, ep_max) => (Some(80_000), 2, ep_max),
            v27_2_rt::tier3_recheck_next_epilogue(true, true, true, 9, ep_max) => (Some(10_000_000), 9, ep_max)
        );
        // Verify full sequence from 0 consecutive epilogue polls through backoff.
        let (mut step, mut ep_tries) = (0u8, 0u8);
        for _ in 0..ep_max {
            let (ns, ns_step, next_ep) =
                v27_2_rt::tier3_recheck_next_epilogue(true, false, true, step, ep_tries);
            eqs!(ns => Some(v27_2_rt::TIER3_EPILOGUE_RECHECK_NS), ns_step => 0);
            step = ns_step;
            ep_tries = next_ep;
        }
        let (after_ns, after_step, after_ep) =
            v27_2_rt::tier3_recheck_next_epilogue(true, false, true, step, ep_tries);
        eqs!(after_ns => Some(40_000), after_step => 1, after_ep => ep_max);
        // Telemetry drain watermark triggers at threshold across wrap-around without overflowing.
        let t = v27_2_rt::TIER3_TELEM_DRAIN_THRESHOLD;
        checks!(
            !v27_2_rt::telemetry_ring_needs_drain(0, 0, 256, t),
            !v27_2_rt::telemetry_ring_needs_drain(t - 1, 0, 256, t),
            v27_2_rt::telemetry_ring_needs_drain(t, 0, 256, t),
            !v27_2_rt::telemetry_ring_needs_drain(9, 250, 256, t),
            v27_2_rt::telemetry_ring_needs_drain(10, 250, 256, t),
            v27_2_rt::telemetry_ring_needs_drain(10, 506, 512, t),
            !v27_2_rt::telemetry_ring_needs_drain(256, 0, 256, t),
            !v27_2_rt::telemetry_ring_needs_drain(0, 256, 256, t),
            !v27_2_rt::telemetry_ring_needs_drain(0, 0, 0, t)
        );
    }

    #[test]
    fn test_g13_g14_v27_2_hw_tables_and_regmap() {
        use v27_2_hw::{
            lookup_v27_2_hw, populate_v27_2_regmap, V27_2_HW_CONFIGS, V27_2_MMIO_VA_BASE,
            V27_2_REGMAP_OFFSET, V27_2_REGMAP_SLOTS, V27_2_SGX_SRAM_PTR_OFFSET,
        };

        /* All eight G13/G14 SoCs are present with 39-bit IAS and 40/42-bit OAS geometry. */
        assert_eq!(V27_2_HW_CONFIGS.len(), 8);
        for (id, gen, var, oas) in [
            (0x8103u32, 13u32, b'G' as u32, 40u32),
            (0x6000, 13, b'S' as u32, 42),
            (0x6001, 13, b'C' as u32, 42),
            (0x6002, 13, b'D' as u32, 42),
            (0x8112, 14, b'G' as u32, 40),
            (0x6020, 14, b'S' as u32, 42),
            (0x6021, 14, b'C' as u32, 42),
            (0x6022, 14, b'D' as u32, 42),
        ] {
            let cfg = ok!(lookup_v27_2_hw(id));
            assert_eq!((cfg.gpu_gen, cfg.gpu_variant), (gen, var));
            assert_eq!((cfg.uat_ias_bits, cfg.uat_oas_bits), (39, oas));
            assert!(!cfg.registers.is_empty());
            for r in cfg.registers {
                assert!(r.slot < V27_2_REGMAP_SLOTS);
                assert!(r.size > 0);
            }
        }
        assert!(lookup_v27_2_hw(0x8132).is_none());

        /* Writable bitmasks: slot 1 is RO everywhere; slot 9 is RW on T8112/T600x/T602x
         * and RO on T8103; slots 11 & 18 are RW only on T602x; slot 13 (ANE1) is RW only
         * on dual-die T6002 and T6022. */
        let t8103 = ok!(lookup_v27_2_hw(0x8103));
        let t6002 = ok!(lookup_v27_2_hw(0x6002));
        let t8112 = ok!(lookup_v27_2_hw(0x8112));
        let t6020 = ok!(lookup_v27_2_hw(0x6020));
        let t6022 = ok!(lookup_v27_2_hw(0x6022));
        assert_eq!(t8103.writable & (1u64 << 1), 0);
        assert_eq!(t8103.writable & (1u64 << 9), 0);
        assert_ne!(t8112.writable & (1u64 << 9), 0);
        assert_eq!(t8112.writable & (1u64 << 11), 0);
        assert_eq!(t8112.writable & (1u64 << 13), 0);
        assert_ne!(t6002.writable & (1u64 << 13), 0);
        assert_eq!(t6002.writable & (1u64 << 18), 0);
        assert_ne!(t6020.writable & (1u64 << 11), 0);
        assert_ne!(t6020.writable & (1u64 << 18), 0);
        assert_eq!(t6020.writable & (1u64 << 13), 0);
        assert_ne!(t6022.writable & (1u64 << 13), 0);
        assert_ne!(t6022.writable & (1u64 << 18), 0);

        /* Populate T8112 (M2) 60-slot regmap without live UAT and verify wire encoding. */
        let entry_sz = core::mem::size_of::<abi::FwRegmapEntry>();
        assert_eq!(entry_sz, 0x28);
        let mut hw: KVec<u8> = ok!(KVec::with_capacity(0x1000, GFP_KERNEL));
        ok!(hw.resize(0x1000, 0, GFP_KERNEL));
        let sgx_pa = 0x2_0400_0000u64;
        let next_va = ok!(populate_v27_2_regmap(
            t8112,
            sgx_pa,
            0x0200_0000,
            None,
            &mut hw
        ));
        assert!(next_va > V27_2_MMIO_VA_BASE);

        let read_u64 = |buf: &[u8], off: usize| -> u64 {
            u64::from_le_bytes(buf[off..off + 8].try_into().unwrap())
        };
        let read_u32 = |buf: &[u8], off: usize| -> u32 {
            u32::from_le_bytes(buf[off..off + 4].try_into().unwrap())
        };

        /* Slot 0 has install: None on T8112 -> unmapped (va == 0), mode == 2 (writable). */
        let s0 = V27_2_REGMAP_OFFSET;
        assert_eq!(read_u64(&hw, s0), 0);
        assert_eq!(read_u64(&hw, s0 + 0x08), 0);
        assert_eq!(read_u32(&hw, s0 + 0x20), 2);

        /* Slot 1 (Physical 0x23b2c0000, 0x1000, RO) gets the first sequential MMIO VA. */
        let s1 = V27_2_REGMAP_OFFSET + entry_sz;
        assert_eq!(read_u64(&hw, s1), 0x2_3b2c_0000);
        assert_eq!(read_u64(&hw, s1 + 0x08), V27_2_MMIO_VA_BASE);
        assert_eq!(read_u32(&hw, s1 + 0x10), 0x1000);
        assert_eq!(read_u32(&hw, s1 + 0x20), 0);

        /* Slot 9 (fixed offset 0x10_0000, RW) lands at V27_2_MMIO_VA_BASE + 0x10_0000. */
        let s9 = V27_2_REGMAP_OFFSET + 9 * entry_sz;
        assert_eq!(read_u64(&hw, s9), 0x2_3b3d_0000);
        assert_eq!(read_u64(&hw, s9 + 0x08), V27_2_MMIO_VA_BASE + 0x10_0000);
        assert_eq!(read_u32(&hw, s9 + 0x20), 2);

        /* Slot 31 (Sgx + 0xd04000, relative 0xd04000) resolves against sgx_pa. */
        let s31 = V27_2_REGMAP_OFFSET + 31 * entry_sz;
        assert_eq!(read_u64(&hw, s31), sgx_pa + 0xd0_4000);
        assert_eq!(read_u64(&hw, s31 + 0x18), 0xd0_4000);
        assert_eq!(read_u32(&hw, s31 + 0x20), 2);

        /* T6020 maps Fender SRAM at sgx_sram_ptr (+0xfa0) and rejects too-small sgx_size. */
        assert!(populate_v27_2_regmap(t6020, sgx_pa, 0x00d7_0000, None, &mut hw).is_err());
        let next_t6020 = ok!(populate_v27_2_regmap(
            t6020,
            sgx_pa,
            0x0200_0000,
            None,
            &mut hw
        ));
        let sram_va = read_u64(&hw, V27_2_SGX_SRAM_PTR_OFFSET);
        assert!(sram_va >= V27_2_MMIO_VA_BASE);
        assert_eq!(next_t6020, sram_va + 0x2_0000);

        /* Dual-die T6002 encodes slot 1 (temp sensor) as total=0x8000 / range=0x4000,
         * maps die-1 NIA idle in slot 7, and leaves slot 13 (ANE1) unmapped RW. */
        let next_t6002 = ok!(populate_v27_2_regmap(
            t6002,
            0x4_0400_0000,
            0x0200_0000,
            None,
            &mut hw
        ));
        assert!(next_t6002 > V27_2_MMIO_VA_BASE);
        assert_eq!(read_u64(&hw, s1), 0x2_8e49_4000);
        assert_eq!(read_u32(&hw, s1 + 0x10), 0x8000);
        assert_eq!(read_u32(&hw, s1 + 0x14), 0x4000);
        let s7 = V27_2_REGMAP_OFFSET + 7 * entry_sz;
        assert_eq!(read_u64(&hw, s7), 0x22_643c_4000);
        assert_ne!(read_u64(&hw, s7 + 0x08), 0);
        let s13 = V27_2_REGMAP_OFFSET + 13 * entry_sz;
        assert_eq!(read_u64(&hw, s13 + 0x08), 0);
        assert_eq!(read_u32(&hw, s13 + 0x20), 2);

        /* Dual-die T6022 encodes both slot 1 (temp) and slot 18 (AFR) as dual-die
         * 0x8000 / 0x4000 windows, plus Fender SRAM at +0xfa0. */
        let next_t6022 = ok!(populate_v27_2_regmap(
            t6022,
            0x4_0400_0000,
            0x0200_0000,
            None,
            &mut hw
        ));
        assert_eq!(read_u64(&hw, s1), 0x2_8e47_8000);
        assert_eq!(read_u32(&hw, s1 + 0x10), 0x8000);
        assert_eq!(read_u32(&hw, s1 + 0x14), 0x4000);
        let s18 = V27_2_REGMAP_OFFSET + 18 * entry_sz;
        assert_eq!(read_u64(&hw, s18), 0x4_04ea_c000);
        assert_eq!(read_u32(&hw, s18 + 0x10), 0x8000);
        assert_eq!(read_u32(&hw, s18 + 0x14), 0x4000);
        assert_eq!(read_u32(&hw, s18 + 0x20), 2);
        assert_eq!(read_u64(&hw, s13 + 0x08), 0);
        assert_eq!(read_u32(&hw, s13 + 0x20), 2);
        let sram_va_t6022 = read_u64(&hw, V27_2_SGX_SRAM_PTR_OFFSET);
        assert_eq!(next_t6022, sram_va_t6022 + 0x2_0000);
    }

    #[test]
    fn test_v27_2_soft_f32_and_channels() {
        use v27_2_root::{
            encode_v27_2_submission_entry, init_v27_2_scheduler_context, put_v27_2_queue_header,
            v27_2_channel_alloc_size, write_v27_2_channels, write_v27_2_flush_ring, SoftF32,
            V27_2_CHANNEL_COUNT, V27_2_DIRECTORY_BYTES,
        };

        /* Exact IEEE-754 binary32 results with pure integer arithmetic (zero FPU). */
        assert_eq!(SoftF32::from_u32(0).to_bits(), 0);
        assert_eq!(SoftF32::from_u32(1).to_bits(), 0x3f80_0000);
        assert_eq!(SoftF32::from_u32(100).to_bits(), 0x42c8_0000);
        assert_eq!(SoftF32::from_u32(1000).to_bits(), 0x447a_0000);
        assert_eq!(SoftF32::from_u32(65536).to_bits(), 0x4780_0000);
        assert_eq!(SoftF32::from_i32(-220).to_bits(), 0xc35c_0000);
        assert_eq!(
            SoftF32::ONE
                .sub(SoftF32::ONE.div(SoftF32::from_u32(4)))
                .to_bits(),
            0x3f40_0000 /* 0.75 */
        );
        assert_eq!(
            SoftF32::from_u32(50)
                .mul(SoftF32::HUNDRED)
                .div(SoftF32::from_u32(200))
                .to_bits(),
            0x41c8_0000 /* 25.0 */
        );
        assert_eq!(
            SoftF32::from_u32(10)
                .div(SoftF32::THOUSAND)
                .mul(SoftF32::from_u32(100))
                .to_bits(),
            0x3f80_0000 /* 1.0 */
        );

        /* Channel directory sizing and 13 TX + 4 RX encoding. */
        let mut addrs = [0u64; V27_2_CHANNEL_COUNT];
        for (i, slot) in addrs.iter_mut().enumerate() {
            assert!(v27_2_channel_alloc_size(i).is_some());
            *slot = 0xffff_ff80_1000_0000 + (i as u64) * 0x1_0000;
        }
        assert!(v27_2_channel_alloc_size(V27_2_CHANNEL_COUNT).is_none());

        let mut dir = [0u8; V27_2_DIRECTORY_BYTES];
        assert!(write_v27_2_channels(&mut dir, &addrs).is_ok());
        let rd64 = |b: &[u8], o: usize| u64::from_le_bytes(b[o..o + 8].try_into().unwrap());
        let rd32 = |b: &[u8], o: usize| u32::from_le_bytes(b[o..o + 4].try_into().unwrap());
        assert_eq!(rd64(&dir, 0x20), addrs[0]);
        assert_eq!(rd64(&dir, 0x28), addrs[0] + 0x10);
        assert_eq!(rd64(&dir, 0x30), addrs[0] + 0x20);
        assert_eq!(rd64(&dir, 0x38), addrs[1]);
        assert_eq!(rd64(&dir, 0x1c0), addrs[26]);
        assert_eq!(rd64(&dir, 0x1f8), addrs[33]);

        /* Submission entry, flush ring, scheduler context, and queue header. */
        let sub = ok!(encode_v27_2_submission_entry(2, 0xffff_ff80_2000_0000, 1, 7, true));
        assert_eq!(rd64(&sub, 8), 0xffff_ff80_2000_0000);
        assert_eq!(rd32(&sub, 16), 2);
        assert_eq!(sub[20], 1);
        assert_eq!(sub[22], 7);
        assert_eq!(sub[23], 1);
        assert!(encode_v27_2_submission_entry(3, 0x1000, 1, 0, true).is_err());

        let mut ctrl = [0u8; 0x100];
        assert!(write_v27_2_flush_ring(&mut ctrl, 0x40, 0x4000, 0x4040).is_ok());
        assert!(write_v27_2_flush_ring(&mut ctrl, 0x40, 0x4010, 0x4040).is_err());

        let mut sctx = [0u8; 0x40];
        assert!(init_v27_2_scheduler_context(&mut sctx, &v27_2_abi::LAYOUT_G14G).is_ok());
        assert_eq!(sctx[v27_2_abi::LAYOUT_G14G.scheduler_marker], 0xff);
        let mut qhdr = [0u8; 0x90];
        assert!(put_v27_2_queue_header(
            &mut qhdr,
            &v27_2_abi::LAYOUT_G14X,
            [0x1000, 0x2000, 0x3000, 0x4000, 0x5000],
            2
        )
        .is_ok());
        assert_eq!(rd64(&qhdr, v27_2_abi::LAYOUT_G14X.queue_scheduler), 0x5000);
        assert_eq!(rd32(&qhdr, 0x30), 2);
    }

    #[test]
    fn test_v27_2_root_builders_g13_g14g_g14x() {
        use v27_2_root::{
            lookup_v27_2_soc, populate_v27_2_control, populate_v27_2_controller,
            populate_v27_2_directory, populate_v27_2_globals, populate_v27_2_hwdata,
            populate_v27_2_power, populate_v27_2_root, SoftF32, V27_2BoardInput,
            V27_2DirectoryAddrs, V27_2PState, V27_2PowerParams, V27_2RootAddrs,
            V27_2_CHANNEL_COUNT, V27_2_DIRECTORY_BYTES, V27_2_POWER_BYTES,
        };

        let states = [
            V27_2PState {
                freq_hz: 396_000_000,
                pwr_mw: 1000,
                volt_mv: [600, 600, 0, 0, 0, 0, 0, 0],
                volt_count: 2,
                sram_mv: [750, 750, 0, 0, 0, 0, 0, 0],
            },
            V27_2PState {
                freq_hz: 660_000_000,
                pwr_mw: 3000,
                volt_mv: [680, 680, 0, 0, 0, 0, 0, 0],
                volt_count: 2,
                sram_mv: [750, 750, 0, 0, 0, 0, 0, 0],
            },
            V27_2PState {
                freq_hz: 1_398_000_000,
                pwr_mw: 11000,
                volt_mv: [980, 980, 0, 0, 0, 0, 0, 0],
                volt_count: 2,
                sram_mv: [980, 980, 0, 0, 0, 0, 0, 0],
            },
        ];
        let pwr = V27_2PowerParams {
            perf_states: &states,
            perf_base_pstate: 1,
            perf_max_pstate: 2,
            min_sram_microvolt: 750_000,
            max_power_mw: 11000,
            max_freq_mhz: 1398,
            power_sample_period: 1,
            pwr_sample_period_aic_clks: 24_000,
            pwr_controller_from_dt: true,
            pwr_filter_time_constant: 20,
            pwr_integral_gain: SoftF32::from_bits(0x3ca5_9586),
            pwr_integral_min_clamp: -100,
            pwr_proportional_gain: SoftF32::from_bits(0x40a9_0fdb),
            pwr_min_duty_cycle: 40,
            ppm_filter_time_constant_ms: 10,
            ppm_ki: SoftF32::from_bits(0x3f00_0000),
            ppm_kp: SoftF32::from_bits(0x3f80_0000),
            perf_tgt_utilization: 80,
            perf_boost_min_util: 90,
            perf_boost_ce_step: 10,
            perf_reset_iters: 4,
            perf_filter_drop_threshold: 50,
            perf_filter_time_constant: 8,
            perf_filter_time_constant2: 16,
            perf_integral_gain: SoftF32::from_bits(0x3f00_0000),
            perf_integral_gain2: SoftF32::from_bits(0x3e80_0000),
            perf_integral_min_clamp: -50,
            perf_proportional_gain: SoftF32::from_bits(0x3f80_0000),
            perf_proportional_gain2: SoftF32::from_bits(0x3f40_0000),
            fast_die0_release_temp_cc: 8000,
            fast_die0_integral_gain: SoftF32::from_bits(0x3f00_0000),
            fast_die0_proportional_gain: SoftF32::from_bits(0x4000_0000),
            avg_power_target_filter_tc: 4,
            avg_power_filter_tc_ms: 10,
            avg_power_ki_only: SoftF32::from_bits(0x3f00_0000),
            avg_power_kp: SoftF32::from_bits(0x3f80_0000),
            avg_power_min_duty_cycle: 40,
            se_filter_time_constant: 4,
            se_filter_time_constant_1: 8,
            se_ki: SoftF32::from_bits(0x3f00_0000),
            se_ki_1: SoftF32::from_bits(0x3e80_0000),
            se_kp: SoftF32::from_bits(0x3f80_0000),
            se_kp_1: SoftF32::from_bits(0x3f40_0000),
            se_reset_criteria: 2,
            power_zones: &[],
            aux_cs: Some(&states),
            aux_afr: Some(&states),
        };

        let rd32 = |b: &[u8], o: usize| u32::from_le_bytes(b[o..o + 4].try_into().unwrap());
        let rd64 = |b: &[u8], o: usize| u64::from_le_bytes(b[o..o + 8].try_into().unwrap());

        /* Verify full 27.2 wire layout builders across ALL eight M1/M2 SoCs. */
        assert_eq!(v27_2_root::V27_2_SOC_PARAMS.len(), 8);
        for (chip_id, dies, clusters, cores, wide, id18, id_cl, expected_oas_mask) in [
            (0x8103u32, 1u32, 1u32, 8u32, 0xffu128, 0u32, 0u32, 0x0000_00ff_ffff_c000u64),
            (0x6000, 1, 2, 16, 0xffffu128, 0x0132_0200, 0x0020_2311, 0x0000_03ff_ffff_c000),
            (0x6001, 1, 4, 32, 0xffff_ffffu128, 0x0132_0200, 0x0040_2311, 0x0000_03ff_ffff_c000),
            (
                0x6002,
                2,
                8,
                64,
                0xffff_ffff_ffff_ffffu128,
                0x0264_0200,
                0x0080_2311,
                0x0000_03ff_ffff_c000,
            ),
            (0x8112, 1, 1, 10, 0x3ffu128, 0, 0, 0x0000_00ff_ffff_c000),
            (0x6020, 1, 2, 19, 0x7_ffffu128, 0x0112_2412, 0, 0x0000_03ff_ffff_c000),
            (0x6021, 1, 4, 38, 0x3f_ffff_ffffu128, 0x0112_2412, 0, 0x0000_03ff_ffff_c000),
            (
                0x6022,
                2,
                8,
                76,
                0x0fff_ffff_ffff_ffff_ffffu128,
                0x0224_2412,
                0,
                0x0000_03ff_ffff_c000,
            ),
        ] {
            let soc = ok!(lookup_v27_2_soc(chip_id));
            let hw_cfg = ok!(v27_2_hw::lookup_v27_2_hw(chip_id));
            assert_eq!(soc.num_dies, dies);
            assert_eq!(soc.max_num_clusters, clusters);
            assert_eq!(soc.clustering.is_some(), clusters > 1);
            assert!(soc.compute_preempt1 >= 0x7f80);
            assert_ne!(soc.tiling_control, 0);
            let layout = soc.layout;
            let board = V27_2BoardInput {
                soc,
                hw_cfg,
                sgx_base_pa: if expected_oas_mask > 0xff_ffff_c000 {
                    0x4_0400_0000
                } else {
                    0x2_0400_0000
                },
                sgx_size: 0x0200_0000,
                uat_ttb_base: 0x8_0000_0000,
                gpu_rev_id: v27_2_root::GPU_REV_B1,
                num_clusters: clusters,
                num_frags: soc.max_num_cores,
                total_active_cores: cores,
                core_mask_wide: wide,
                id_unk18: id18,
                id_clusters: id_cl,
                copy_bytes: 0x10000,
                has_sram_table: !soc.is_g13,
                pwr: &pwr,
            };

            let mut hw: KVec<u8> = ok!(KVec::with_capacity(layout.hardware_bytes, GFP_KERNEL));
            ok!(hw.resize(layout.hardware_bytes, 0, GFP_KERNEL));
            assert!(populate_v27_2_hwdata(&board, None, &mut hw).is_ok());
            assert_eq!(rd32(&hw, v27_2_root::HW_CHIP_ID_OFF), chip_id);
            assert_eq!(rd32(&hw, 0x10d4), soc.gpu_core_id);
            assert_eq!(rd32(&hw, 0x10dc), cores);
            assert_eq!(rd32(&hw, 0x10e0), 2);
            if chip_id == 0x6002 {
                /* Dual-die G13D kick masks (4 TA, 6 3D, 6 CL) and 16-MCC mask. */
                assert_eq!(
                    (rd32(&hw, 0x2668), rd32(&hw, 0x266c), rd32(&hw, 0x2670)),
                    (0xf, 0x3f, 0x3f)
                );
                assert_eq!(rd64(&hw, 0x10a8), 0xffff);
                assert_eq!(rd64(&hw, 0x267c), wide as u64);
            }
            if chip_id == 0x6022 {
                /* Dual-die G14D wide 128-bit core mask, 16-MCC mask, and core ID 18. */
                assert_eq!(rd64(&hw, 0x267c), wide as u64);
                assert_eq!(rd64(&hw, 0x2684), (wide >> 64) as u64);
                assert_eq!(rd64(&hw, ok!(layout.hardware_at(0x10a8))), 0xffff);
            }
            /* T602x B1 normalizes to B0; G13/G14G keep B1. */
            if layout.wide_core_mask {
                assert_eq!(rd32(&hw, 0x10d8), v27_2_root::GPU_REV_B0);
            } else {
                assert_eq!(rd32(&hw, 0x10d8), v27_2_root::GPU_REV_B1);
            }
            /* #6047 progress monitor word enabled on G14G/G14X. */
            if !soc.is_g13 {
                assert_eq!(rd32(&hw, ok!(layout.hardware_at(0x277e))), 1);
            }

            let mut ctrl_buf: KVec<u8> =
                ok!(KVec::with_capacity(layout.controller_bytes, GFP_KERNEL));
            ok!(ctrl_buf.resize(layout.controller_bytes, 0, GFP_KERNEL));
            assert!(populate_v27_2_controller(&board, 0xffff_ff80_0100_0080, &mut ctrl_buf).is_ok());
            if let Some([fast1, alarm1, inv1]) = layout.die1_words {
                assert_eq!(rd64(&ctrl_buf, fast1), soc.fast_sensor_mask[1]);
                assert_eq!(rd64(&ctrl_buf, alarm1), soc.fast_sensor_mask[1]);
                assert_eq!(rd64(&ctrl_buf, inv1), soc.fast_sensor_mask_alt[1]);
            }

            let mut glob: KVec<u8> = ok!(KVec::with_capacity(layout.globals_bytes, GFP_KERNEL));
            ok!(glob.resize(layout.globals_bytes, 0, GFP_KERNEL));
            assert!(populate_v27_2_globals(&board, &mut glob).is_ok());
            /* The compute limits are in ms on every chip. */
            assert_eq!(rd32(&glob, ok!(layout.globals_at(0x9c8))), 2500);
            assert_eq!(rd32(&glob, ok!(layout.globals_at(0x9cc))), v27_2_abi::COMPUTE_KILL_MS);

            let mut power_buf: KVec<u8> =
                ok!(KVec::with_capacity(V27_2_POWER_BYTES, GFP_KERNEL));
            ok!(power_buf.resize(V27_2_POWER_BYTES, 0, GFP_KERNEL));
            assert!(populate_v27_2_power(&board, &ctrl_buf, &mut power_buf).is_ok());
            assert_eq!(rd32(&power_buf, 0x12c), pwr.max_power_mw);

            let mut fw_ctrl: KVec<u8> = ok!(KVec::with_capacity(layout.control_bytes, GFP_KERNEL));
            ok!(fw_ctrl.resize(layout.control_bytes, 0, GFP_KERNEL));
            assert!(populate_v27_2_control(
                layout,
                0xffff_ff80_0200_0000,
                0xffff_ff80_0200_0040,
                &mut fw_ctrl
            )
            .is_ok());
            assert_eq!(rd32(&fw_ctrl, layout.install_request), 1);

            let mut chans = [0u64; V27_2_CHANNEL_COUNT];
            for (i, c) in chans.iter_mut().enumerate() {
                *c = 0xffff_ff80_0300_0000 + (i as u64) * 0x1_0000;
            }
            let mut dir = [0u8; V27_2_DIRECTORY_BYTES];
            let daddrs = V27_2DirectoryAddrs {
                channels: chans,
                hardware_va: 0xffff_ff80_0400_0000,
                record_vas: [
                    0xffff_ff80_0410_0000,
                    0xffff_ff80_0420_0000,
                    0xffff_ff80_0430_0000,
                    0xffff_ff80_0440_0000,
                    0xffff_ff80_0450_0000,
                ],
                controller_va: 0xffff_ff80_0460_0000,
                ids_va: 0xffff_ff80_0470_0000,
                pb_descriptor_va: 0xffff_ff80_0480_0000,
                buffer_mgr_ctl_low_va: 0x70_0000_0000,
                buffer_mgr_ctl_high_va: 0xffff_ff80_0490_0000,
                log_payloads_va: 0xffff_ff80_04a0_0000,
            };
            assert!(populate_v27_2_directory(layout, &daddrs, &mut dir).is_ok());
            assert_eq!(dir[layout.directory_marker], 0xff);
            assert_eq!(rd64(&dir, layout.controller_pointer), daddrs.controller_va);

            let mut root = [0u8; 0x100];
            let raddrs = V27_2RootAddrs {
                boot_page_va: 0xffff_ff80_0500_0000,
                directory_va: 0xffff_ff80_0510_0000,
                globals_va: 0xffff_ff80_0520_0000,
                status_va: 0xffff_ff80_0530_0000,
                control_va: 0xffff_ff80_0540_0000,
                power_va: 0xffff_ff80_0550_0000,
                extra_va: 0xffff_ff80_0560_0000,
            };
            assert!(populate_v27_2_root(hw_cfg, layout, &raddrs, &mut root).is_ok());
            assert_eq!(rd64(&root, 0), layout.firmware_word);
            assert_eq!(u16::from_le_bytes([root[0x38], root[0x39]]), 8);
            assert_eq!(rd64(&root, 0x44), expected_oas_mask);
            assert_eq!(rd64(&root, 0xa8), raddrs.status_va);
            assert_eq!(rd64(&root, 0xc0), raddrs.extra_va);
        }
    }

    #[test]
    fn test_tier3_chip_specs_and_dt_sram() {
        for (id, oas) in [
            (0x8103u32, 40u32),
            (0x6000, 42),
            (0x6001, 42),
            (0x6002, 42),
            (0x8112, 40),
            (0x6020, 42),
            (0x6021, 42),
            (0x6022, 42),
        ] {
            let spec = ok!(chip::lookup_by_id(id));
            assert!(spec.is_tier3());
            assert!(!spec.is_classic());
            assert!(spec.is_classic_or_tier3());
            assert_eq!((spec.uat_ias_bits, spec.uat_oas_bits), (39, oas));
            assert_eq!(spec.uat_l1_entries(), 8);
            assert_eq!(spec.hal_gen, 100);
            assert_eq!(spec.max_tile_buffer_bytes, 32768);
            let lim = ring::RenderLimits::of(spec);
            assert!(lim.classic);
            assert!(!lim.samples8);
            assert_eq!(lim.ray, rt::Tier::None);
            assert!(!lim.render_ray);
        }

        /* Verify loader adt-perf-states-sram parsing and validation. */
        let mut states = [
            v27_2_root::V27_2PState {
                freq_hz: 396_000_000,
                pwr_mw: 1000,
                volt_mv: [600, 0, 0, 0, 0, 0, 0, 0],
                volt_count: 1,
                sram_mv: [0; v27_2_root::V27_2_MAX_VOLT_RAILS],
            },
            v27_2_root::V27_2PState {
                freq_hz: 1_398_000_000,
                pwr_mw: 11000,
                volt_mv: [980, 0, 0, 0, 0, 0, 0, 0],
                volt_count: 1,
                sram_mv: [0; v27_2_root::V27_2_MAX_VOLT_RAILS],
            },
        ];
        let mut raw = [0u8; 16];
        raw[0..4].copy_from_slice(&396_000_000u32.to_le_bytes());
        raw[4..8].copy_from_slice(&780u32.to_le_bytes());
        raw[8..12].copy_from_slice(&1_398_000_000u32.to_le_bytes());
        raw[12..16].copy_from_slice(&990u32.to_le_bytes());
        assert_eq!(
            ok!(v27_2_dt::apply_adt_sram_table(&raw, &mut states, 750)),
            true
        );
        assert_eq!(states[0].sram_mv[0], 780);
        assert_eq!(states[1].sram_mv[0], 990);
        /* Frequency mismatch rejects table. */
        raw[0..4].copy_from_slice(&400_000_000u32.to_le_bytes());
        assert!(v27_2_dt::apply_adt_sram_table(&raw, &mut states, 750).is_err());
    }

    #[test]
    fn test_tier3_opp_table_takes_8_rails() {
        use v27_2_root::V27_2_MAX_VOLT_RAILS;

        /* As `aurora_shim_of_read_v27_2_opps`: refuse a row wider than `max_cells`. */
        let table = |rails: usize| {
            v27_2_dt::read_opp_table(4, move |hz, pwr_mw, volt_mv, cells, max_cells| {
                if rails > max_cells || volt_mv.len() < hz.len() * max_cells {
                    return -22;
                }
                for i in 0..2 {
                    hz[i] = 396_000_000 * (i as u64 + 1);
                    pwr_mw[i] = 1000 * (i as u32 + 1);
                    cells[i] = rails as u32;
                    for rail in 0..rails {
                        volt_mv[i * max_cells + rail] = (600 + 100 * i + rail) as u32;
                    }
                }
                2
            })
        };
        for rails in [1, 4, 8] {
            let states = ok!(table(rails));
            assert_eq!(states.len(), 2);
            for (i, st) in states.iter().enumerate() {
                assert_eq!(st.volt_count, rails);
                for rail in 0..V27_2_MAX_VOLT_RAILS {
                    let want = if rail < rails { (600 + 100 * i + rail) as u32 } else { 0 };
                    assert_eq!(st.volt_mv[rail], want);
                }
            }
        }
        assert!(table(V27_2_MAX_VOLT_RAILS + 1).is_err());
    }

    #[test]
    fn test_tier3_ultra_8_rail_voltage_and_sram() {
        use v27_2_root::{
            lookup_v27_2_soc, populate_v27_2_hwdata, put_shared2, SoftF32, V27_2BoardInput,
            V27_2PState, V27_2PowerParams, HW_PERF_CORE_VOLTAGE_OFF, HW_PERF_LANES,
            HW_PERF_ROW_STRIDE, HW_PERF_SRAM_VOLTAGE_OFF, SHARED2_BYTES, V27_2_MAX_VOLT_RAILS,
        };

        assert_eq!(V27_2_MAX_VOLT_RAILS, 8);
        let freqs = [396_000_000u32, 660_000_000, 1_398_000_000];
        let mut states = [
            V27_2PState {
                freq_hz: freqs[0],
                pwr_mw: 1000,
                volt_mv: [600, 604, 608, 612, 620, 624, 628, 636],
                volt_count: V27_2_MAX_VOLT_RAILS,
                sram_mv: [0; V27_2_MAX_VOLT_RAILS],
            },
            V27_2PState {
                freq_hz: freqs[1],
                pwr_mw: 4000,
                volt_mv: [680, 684, 688, 692, 700, 704, 708, 720],
                volt_count: V27_2_MAX_VOLT_RAILS,
                sram_mv: [0; V27_2_MAX_VOLT_RAILS],
            },
            V27_2PState {
                freq_hz: freqs[2],
                pwr_mw: 20000,
                volt_mv: [940, 945, 950, 955, 965, 970, 975, 995],
                volt_count: V27_2_MAX_VOLT_RAILS,
                sram_mv: [0; V27_2_MAX_VOLT_RAILS],
            },
        ];

        /* Die-1 rail 7 carries the highest voltage and must drive max_volt_mv() and Shared2. */
        assert_eq!(states[0].max_volt_mv(), 636);
        assert_eq!(states[1].max_volt_mv(), 720);
        assert_eq!(states[2].max_volt_mv(), 995);

        /* Build an 8-rail ADT SRAM table with distinct die-0 (0..4) and die-1 (4..8) values. */
        let mut raw = [0u8; V27_2_MAX_VOLT_RAILS * 3 * 8];
        for rail in 0..V27_2_MAX_VOLT_RAILS {
            for (i, st) in states.iter().enumerate() {
                let at = (rail * states.len() + i) * 8;
                let sram_mv = st.volt_mv[rail] + 40 + (rail as u32) * 5;
                raw[at..at + 4].copy_from_slice(&st.freq_hz.to_le_bytes());
                raw[at + 4..at + 8].copy_from_slice(&sram_mv.to_le_bytes());
            }
        }
        assert_eq!(
            ok!(v27_2_dt::apply_adt_sram_table(&raw, &mut states, 750)),
            true
        );
        for st in &states {
            for rail in 0..V27_2_MAX_VOLT_RAILS {
                let expected = st.volt_mv[rail] + 40 + (rail as u32) * 5;
                assert_eq!(st.sram_mv[rail], expected);
            }
        }

        let pwr = V27_2PowerParams {
            perf_states: &states,
            perf_base_pstate: 1,
            perf_max_pstate: 2,
            min_sram_microvolt: 750_000,
            max_power_mw: 20000,
            max_freq_mhz: 1398,
            power_sample_period: 1,
            pwr_sample_period_aic_clks: 24_000,
            pwr_controller_from_dt: true,
            pwr_filter_time_constant: 20,
            pwr_integral_gain: SoftF32::from_bits(0x3ca5_9586),
            pwr_integral_min_clamp: -100,
            pwr_proportional_gain: SoftF32::from_bits(0x40a9_0fdb),
            pwr_min_duty_cycle: 40,
            ppm_filter_time_constant_ms: 10,
            ppm_ki: SoftF32::from_bits(0x3f00_0000),
            ppm_kp: SoftF32::from_bits(0x3f80_0000),
            perf_tgt_utilization: 80,
            perf_boost_min_util: 90,
            perf_boost_ce_step: 10,
            perf_reset_iters: 4,
            perf_filter_drop_threshold: 50,
            perf_filter_time_constant: 8,
            perf_filter_time_constant2: 16,
            perf_integral_gain: SoftF32::from_bits(0x3f00_0000),
            perf_integral_gain2: SoftF32::from_bits(0x3e80_0000),
            perf_integral_min_clamp: -50,
            perf_proportional_gain: SoftF32::from_bits(0x3f80_0000),
            perf_proportional_gain2: SoftF32::from_bits(0x3f40_0000),
            fast_die0_release_temp_cc: 8000,
            fast_die0_integral_gain: SoftF32::from_bits(0x3f00_0000),
            fast_die0_proportional_gain: SoftF32::from_bits(0x4000_0000),
            avg_power_target_filter_tc: 4,
            avg_power_filter_tc_ms: 10,
            avg_power_ki_only: SoftF32::from_bits(0x3f00_0000),
            avg_power_kp: SoftF32::from_bits(0x3f80_0000),
            avg_power_min_duty_cycle: 40,
            se_filter_time_constant: 4,
            se_filter_time_constant_1: 8,
            se_ki: SoftF32::from_bits(0x3f00_0000),
            se_ki_1: SoftF32::from_bits(0x3e80_0000),
            se_kp: SoftF32::from_bits(0x3f80_0000),
            se_kp_1: SoftF32::from_bits(0x3f40_0000),
            se_reset_criteria: 2,
            power_zones: &[],
            aux_cs: None,
            aux_afr: None,
        };
        let rd32 = |b: &[u8], o: usize| u32::from_le_bytes(b[o..o + 4].try_into().unwrap());

        for (chip_id, cores, wide, id18, id_cl) in [
            (0x6002u32, 64u32, 0xffff_ffff_ffff_ffffu128, 0x0264_0200u32, 0x0080_2311u32),
            (0x6022, 76, 0x0fff_ffff_ffff_ffff_ffffu128, 0x0224_2412, 0),
        ] {
            let soc = ok!(lookup_v27_2_soc(chip_id));
            let hw_cfg = ok!(v27_2_hw::lookup_v27_2_hw(chip_id));
            let board = V27_2BoardInput {
                soc,
                hw_cfg,
                sgx_base_pa: 0x4_0400_0000,
                sgx_size: 0x0200_0000,
                uat_ttb_base: 0x8_0000_0000,
                gpu_rev_id: v27_2_root::GPU_REV_B1,
                num_clusters: 8,
                num_frags: soc.max_num_cores,
                total_active_cores: cores,
                core_mask_wide: wide,
                id_unk18: id18,
                id_clusters: id_cl,
                copy_bytes: 0x10000,
                has_sram_table: true,
                pwr: &pwr,
            };
            let mut hw: KVec<u8> =
                ok!(KVec::with_capacity(soc.layout.hardware_bytes, GFP_KERNEL));
            ok!(hw.resize(soc.layout.hardware_bytes, 0, GFP_KERNEL));
            assert!(populate_v27_2_hwdata(&board, None, &mut hw).is_ok());

            for (i, st) in states.iter().enumerate() {
                for lane in 0..HW_PERF_LANES {
                    let row = i * HW_PERF_ROW_STRIDE + lane * 4;
                    let src = if lane < V27_2_MAX_VOLT_RAILS { lane } else { 0 };
                    assert_eq!(
                        rd32(&hw, HW_PERF_CORE_VOLTAGE_OFF + row),
                        st.volt_mv[src]
                    );
                    assert_eq!(
                        rd32(&hw, HW_PERF_SRAM_VOLTAGE_OFF + row),
                        st.sram_mv[src]
                    );
                }
            }

            if chip_id == 0x6022 {
                let mut s2: KVec<u8> = ok!(KVec::with_capacity(SHARED2_BYTES, GFP_KERNEL));
                ok!(s2.resize(SHARED2_BYTES, 0, GFP_KERNEL));
                let t1 = ok!(put_shared2(&mut s2, 0, soc, &states));
                let curve_cfg = soc.shared2_curves.unwrap();
                let exp_t1_top = 1_000_000_000u64 * u64::from(curve_cfg.t1_coef)
                    / (u64::from(states[2].freq_hz / 1000) * u64::from(states[2].volt_mv[7]));
                assert_eq!(t1[2], exp_t1_top as u16);
            }
        }

        /* Reject out-of-range rail counts instead of silently truncating. */
        let mut bad_states = states;
        bad_states[0].volt_count = V27_2_MAX_VOLT_RAILS + 1;
        assert!(v27_2_dt::apply_adt_sram_table(&raw, &mut bad_states, 750).is_err());

        let bad_pwr = V27_2PowerParams {
            perf_states: &bad_states,
            ..pwr
        };
        let soc = ok!(lookup_v27_2_soc(0x6022));
        let hw_cfg = ok!(v27_2_hw::lookup_v27_2_hw(0x6022));
        let bad_board = V27_2BoardInput {
            soc,
            hw_cfg,
            sgx_base_pa: 0x4_0400_0000,
            sgx_size: 0x0200_0000,
            uat_ttb_base: 0x8_0000_0000,
            gpu_rev_id: v27_2_root::GPU_REV_B1,
            num_clusters: 8,
            num_frags: soc.max_num_cores,
            total_active_cores: 76,
            core_mask_wide: 0x0fff_ffff_ffff_ffff_ffffu128,
            id_unk18: 0x0224_2412,
            id_clusters: 0,
            copy_bytes: 0x10000,
            has_sram_table: true,
            pwr: &bad_pwr,
        };
        let mut hw: KVec<u8> = ok!(KVec::with_capacity(soc.layout.hardware_bytes, GFP_KERNEL));
        ok!(hw.resize(soc.layout.hardware_bytes, 0, GFP_KERNEL));
        assert!(populate_v27_2_hwdata(&bad_board, None, &mut hw).is_err());
    }

    #[test]
    fn test_tier3_queue_drop_and_shutdown_guards() {
        /* Tier 3 has no deferred backlog; publish_backlog() must observe Next::Idle so
         * Queue::drop terminates. */
        assert!(queue::tier3_empty_backlog_terminates());

        /* Shutdown must never touch G17-only SGX_G17_GATING_CTRL on Tier 3, Classic, or M5. */
        for id in [
            0x8103u32, 0x6000, 0x6001, 0x6002, 0x8112, 0x6020, 0x6021, 0x6022, 0x6030, 0x8132,
            0x6040, 0x6050,
        ] {
            let spec = ok!(chip::lookup_by_id(id));
            assert!(!fw::shutdown_writes_g17_gating(spec));
        }
        let g17p = ok!(chip::lookup_by_id(0x8140));
        assert!(fw::shutdown_writes_g17_gating(g17p));
        assert!(fw::shutdown_writes_g17_gating(chip::select_sksm_for_fw(g17p, [27, 2, 0])));

        /* Atomic 2-command push (barrier+fragment or initbuf+vertex) rejects when only
         * 1 slot is free. */
        assert_eq!(
            v27_2_abi::queue_head(128, 126, 0, 2),
            Err(v27_2_abi::QueueError::Full)
        );
        assert_eq!(v27_2_abi::queue_head(128, 125, 0, 2), Ok(127));
        assert_eq!(v27_2_abi::queue_head(128, 127, 2, 2), Ok(1));
    }

    #[test]
    fn test_tier3_lower_ttb0_and_isolation() {
        /* Compute preempt, pipelined render slot client buffers, and on-demand large render
         * buffers must sit in lower 39-bit TTB0 L1[7] above the full TVB block range
         * (`PB_MAX_BLOCKS * PB_BLOCK_SIZE`), non-overlapping, and with hardware flag bits
         * 50 & 63 clear. */
        let tvb_max_end = v27_2_rt::TIER3_TVB_LOWER_BASE
            + (v27_2_buffer::PB_MAX_BLOCKS as u64) * (v27_2_buffer::PB_BLOCK_SIZE as u64);
        assert!(tvb_max_end <= v27_2_rt::TIER3_COMP_PREEMPT_LOWER_BASE);
        let mut ranges: [(u64, u64); 3 + 6 * v27_2_rt::RENDER_PASS_SLOTS] =
            [(0, 0); 3 + 6 * v27_2_rt::RENDER_PASS_SLOTS];
        ranges[0] = (v27_2_rt::TIER3_COMP_PREEMPT_LOWER_BASE, 0x20_0000);
        for s in 0..v27_2_rt::RENDER_PASS_SLOTS {
            let off = (s as u64) * v27_2_rt::TIER3_RENDER_SLOT_STRIDE;
            ranges[1 + 6 * s] = (v27_2_rt::TIER3_RENDER_SCENE_SCRATCH_VA + off, 0x20_0000);
            ranges[1 + 6 * s + 1] = (v27_2_rt::TIER3_RENDER_TPC_VA + off, 0x10_0000);
            ranges[1 + 6 * s + 2] = (v27_2_rt::TIER3_RENDER_TILEMAP_VA + off, 0x40_0000);
            ranges[1 + 6 * s + 3] = (v27_2_rt::TIER3_RENDER_AUX_FB_VA + off, 0x8000);
            ranges[1 + 6 * s + 4] = (v27_2_rt::TIER3_RENDER_CLUSTER_TILEMAPS_VA + off, 0x40_0000);
            ranges[1 + 6 * s + 5] = (v27_2_rt::TIER3_RENDER_CLUSTER_META_VA + off, 0x4_0000);
        }
        ranges[1 + 6 * v27_2_rt::RENDER_PASS_SLOTS] = (
            v27_2_rt::TIER3_RENDER_LARGE_TPC_VA,
            v27_2_rt::RENDER_LARGE_TPC_MAX_BYTES as u64,
        );
        ranges[2 + 6 * v27_2_rt::RENDER_PASS_SLOTS] = (
            v27_2_rt::TIER3_RENDER_LARGE_TILEMAP_VA,
            v27_2_rt::RENDER_LARGE_TILEMAP_MAX_BYTES as u64,
        );
        for &(base, size) in &ranges {
            assert!(base >= tvb_max_end);
            assert!(base + size < 0x80_0000_0000);
            assert_eq!(base & (1u64 << 63), 0);
            assert_eq!(base & (1u64 << 50), 0);
        }
        for i in 0..ranges.len() {
            for j in (i + 1)..ranges.len() {
                assert!(
                    ranges[i].0 + ranges[i].1 <= ranges[j].0
                        || ranges[j].0 + ranges[j].1 <= ranges[i].0
                );
            }
        }
        /* Maximum-dimension 16384x16384 renders (both 32x32 1x and 16x16 4x MSAA utiles)
         * exceed fixed per-slot TPC (1 MiB) and old 1024-block TVB cap, and must fit inside
         * the on-demand large render scratch and `PB_MAX_BLOCKS` limits. */
        for (uw, uh) in [(32u16, 32u16), (16u16, 16u16)] {
            let tin = v27_2_tiling::TilingInput {
                flags: v27_2_tiling::RENDER_FLAG_PROCESS_EMPTY_TILES,
                width: 16384,
                height: 16384,
                layers: 1,
                utile_width: uw,
                utile_height: uh,
                ppp_ctrl: 0,
                vertex_helper_cfg: 0,
            };
            let tout = ok!(v27_2_tiling::compute_tiling_params(
                &tin,
                1,
                v27_2_render::GpuFamily::G14,
            ));
            let layout = ok!(v27_2_buffer::SceneScratchLayout::compute(
                &tout,
                1,
                [0x540, 0x280, 0x20],
                None,
            ));
            assert!(layout.tpc_bytes > v27_2_rt::RENDER_TPC_BYTES);
            assert!(layout.tpc_bytes <= v27_2_rt::RENDER_LARGE_TPC_MAX_BYTES);
            assert!(layout.tvb_tilemap_bytes <= v27_2_rt::RENDER_LARGE_TILEMAP_MAX_BYTES);
            assert!(tout.min_tvb_blocks > 1024);
            assert!(tout.min_tvb_blocks <= v27_2_buffer::PB_MAX_BLOCKS);
        }

        /* Tier 3 async StampSlot retirement: compute starts at base 1 (after BootJob),
         * retires in order via wire stamp >> 8, and aborts remaining fences on recovery. */
        use kernel::dma_fence::RawDmaFence;
        let comp_slot = ok!(kernel::sync::Arc::pin_init(
            fence::StampSlot::new_with_base(v27_2_rt::COMPUTE_EVENT_SLOT, 1, core::ptr::null_mut()),
            GFP_KERNEL,
        ));
        let mut comp_ts = [0u8; 16];
        comp_ts[0..8].copy_from_slice(&24_000_000u64.to_le_bytes());
        comp_ts[8..16].copy_from_slice(&24_002_400u64.to_le_bytes());
        let mut p1 = ok!(comp_slot.prepare(true));
        let (f1, s1) = ok!(comp_slot.push_full(
            &mut p1,
            None,
            fence::FwTimes::Tier3Compute(comp_ts.as_ptr()),
        ));
        let mut p2 = ok!(comp_slot.prepare(true));
        let (f2, s2) = ok!(comp_slot.push_full(
            &mut p2,
            None,
            fence::FwTimes::Tier3Compute(comp_ts.as_ptr()),
        ));
        eqs!(s1 => 2, s2 => 3, comp_slot.in_flight() => 2);
        assert!(!shim::fence_is_signaled(f1.raw()));
        assert!(!shim::fence_is_signaled(f2.raw()));
        eqs!(comp_slot.retire_hardirq(u64::from(((s1 as u32) << 8) >> 8), 24_005_000) => 1);
        assert!(shim::fence_is_signaled(f1.raw()));
        eqs!(shim::fence_error(f1.raw()) => 0);
        assert!(!shim::fence_is_signaled(f2.raw()));
        comp_slot.abort_all(EIO);
        assert!(shim::fence_is_signaled(f2.raw()));
        eqs!(shim::fence_error(f2.raw()) => EIO.to_errno());
        eqs!(comp_slot.in_flight() => 0);

        // Only Classic G15/G16 leave user TTB1 empty. Check every board variant.
        for spec in &chip::CHIPS {
            assert_eq!(spec.shares_kernel_ttb1(), !spec.is_classic());
        }
    }

    #[test]
    fn test_tier3_tracking_pair_reap_semantics() {
        let mut trk = [0u8; v27_2_abi::TRACKING_STRIDE];
        let mut cur = [0u8; v27_2_abi::CURSOR_STRIDE];
        let cur_va: u64 = 0xffff_ffae_1234_5600;
        trk[..8].copy_from_slice(&cur_va.to_le_bytes());
        /* Fill non-header bytes with noise to verify reset_tier3_tracking clears them. */
        trk[8..].fill(0x5a);
        cur.fill(0xa5);

        v27_2_rt::reset_tier3_tracking(&mut trk, &mut cur);
        eqs!(
            u64::from_le_bytes(trk[..8].try_into().unwrap()) => cur_va,
            u32::from_le_bytes(trk[0x08..0x0c].try_into().unwrap()) => 0,
            u32::from_le_bytes(trk[0x0c..0x10].try_into().unwrap()) => 0,
            u32::from_le_bytes(trk[0x10..0x14].try_into().unwrap()) => 0,
            u32::from_le_bytes(trk[0x24..0x28].try_into().unwrap()) => 0,
            u32::from_le_bytes(trk[0x94..0x98].try_into().unwrap()) => 0,
            u64::from_le_bytes(cur[..8].try_into().unwrap()) => 0
        );
        checks!(
            trk[8..].iter().all(|&b| b == 0),
            cur.iter().all(|&b| b == 0)
        );

        /* seq == 0 must not be treated as acknowledged; cursor remains 0. */
        assert!(!v27_2_rt::Tier3Runtime::try_reap_tracking_pair(
            trk.as_mut_ptr(),
            cur.as_mut_ptr(),
        ));
        eqs!(u32::from_le_bytes([cur[0], cur[1], cur[2], cur[3]]) => 0);

        /* Single-command completion writes +0x0c = 1; cursor advances 0 -> 1. */
        trk[0x0c..0x10].copy_from_slice(&1u32.to_le_bytes());
        assert!(v27_2_rt::Tier3Runtime::try_reap_tracking_pair(
            trk.as_mut_ptr(),
            cur.as_mut_ptr(),
        ));
        eqs!(u32::from_le_bytes([cur[0], cur[1], cur[2], cur[3]]) => 1);

        /* If firmware advances +0x0c past 1 while still linked, cursor catches up. */
        trk[0x0c..0x10].copy_from_slice(&3u32.to_le_bytes());
        trk[0x94..0x98].copy_from_slice(&1u32.to_le_bytes());
        assert!(v27_2_rt::Tier3Runtime::try_reap_tracking_pair(
            trk.as_mut_ptr(),
            cur.as_mut_ptr(),
        ));
        eqs!(u32::from_le_bytes([cur[0], cur[1], cur[2], cur[3]]) => 3);

        /* Render slot reuse requires both published and spare buffers unlinked (+0x94 == 0). */
        checks!(
            v27_2_rt::tier3_render_slot_unlinked(0, 0, 0, 0),
            !v27_2_rt::tier3_render_slot_unlinked(1, 0, 0, 0),
            !v27_2_rt::tier3_render_slot_unlinked(0, 1, 0, 0),
            !v27_2_rt::tier3_render_slot_unlinked(0, 0, 1, 0),
            !v27_2_rt::tier3_render_slot_unlinked(0, 0, 0, 1)
        );
    }

    #[test]
    fn test_tier3_render_needs_fs_barrier() {
        /* Independent renders (frag_prior_render == 0) never emit a prior-FS barrier. */
        checks!(
            !v27_2_rt::tier3_render_needs_fs_barrier(0, 0, None),
            !v27_2_rt::tier3_render_needs_fs_barrier(0, 1, Some(0x100)),
            !v27_2_rt::tier3_render_needs_fs_barrier(0, 2, Some(0x200))
        );
        /* Dependent renders require an in-flight prior render with a recorded stamp (including 0 on wrap). */
        checks!(
            !v27_2_rt::tier3_render_needs_fs_barrier(1, 0, None),
            !v27_2_rt::tier3_render_needs_fs_barrier(1, 0, Some(0x100)),
            !v27_2_rt::tier3_render_needs_fs_barrier(1, 1, None),
            v27_2_rt::tier3_render_needs_fs_barrier(1, 1, Some(0)),
            v27_2_rt::tier3_render_needs_fs_barrier(1, 1, Some(0x100)),
            v27_2_rt::tier3_render_needs_fs_barrier(3, 2, Some(0x200))
        );
        checks!(
            v27_2_render::FS_BARRIER_AT >= v27_2_render::OWN_BARRIER_AT + v27_2_render::OWN_BARRIER_SIZE,
            v27_2_render::FS_BARRIER_AT + v27_2_render::OWN_BARRIER_SIZE
                <= v27_2_abi::COMMAND_STRIDE
        );
    }

    #[test]
    fn test_tier3_render_shares_compute_priority_group() {
        /* Render (TA/FS) and compute must share normal priority group 2 so
         * sustained render queues do not starve concurrent compute queues. */
        eqs!(
            v27_2_rt::RENDER_GROUP => 2,
            v27_2_rt::TA_SUBMISSION_RING => 6,
            v27_2_rt::FS_SUBMISSION_RING => 7,
            v27_2_root::V27_2_CHAN_COMPUTE_PRIO2 => 8,
            v27_2_rt::TA_DOORBELL => v27_2_root::V27_2_MSG_TX_DOORBELL | 8,
            v27_2_rt::FS_DOORBELL => v27_2_root::V27_2_MSG_TX_DOORBELL | 9,
            v27_2_root::V27_2_COMPUTE_KICK_PRIO2 => v27_2_root::V27_2_MSG_TX_DOORBELL | 10
        );
    }

    #[test]
    fn test_tier3_pool_admission_prevents_all_linked_stall() {
        use v27_2_abi::{pool_admission, PoolAdmission, POOL_SLOTS};

        eqs!(
            pool_admission(0, 1, false) => PoolAdmission::Unlink,
            pool_admission(0, 1, true) => PoolAdmission::Unlink,
            pool_admission(1, 2, false) => PoolAdmission::Unlink,
            pool_admission(1, 1, true) => PoolAdmission::Settle,
            pool_admission(2, 2, true) => PoolAdmission::Settle,
            pool_admission(1, 1, false) => PoolAdmission::Take,
            pool_admission(2, 1, true) => PoolAdmission::Take,
            pool_admission(2, 1, false) => PoolAdmission::Take
        );

        let mut pstate = v27_2_pool::PoolState::new();
        eqs!(pstate.next_slot() => 0);
        let s3 = ok!(pstate.allocate_slot(3));
        eqs!(s3.slot => 3, pstate.next_slot() => 4);
        assert!(pstate.allocate_slot(3).is_none());
        pstate.retire(3, true);
        assert!(pstate.allocate_slot(3).is_none());
        pstate.ack(3);
        let s3_again = ok!(pstate.allocate_slot(3));
        eqs!(s3_again.slot => 3, pstate.next_slot() => 4);

        /* Adversarial 48-slot firmware retirement-scan model across 64 interleavings:
         * naive admission (taking the last free slot while others are unsettled) wedges
         * all 64/64 runs; pool_admission wedges 0/64 and continues retiring commands. */
        struct PoolModel {
            linked: u64,
            busy: u64,
            finished: u64,
            recorded: u64,
            unacked: u64,
            order: [usize; 64],
            head: usize,
            tail: usize,
            next_slot: usize,
        }

        impl PoolModel {
            fn new() -> Self {
                Self {
                    linked: 0,
                    busy: 0,
                    finished: 0,
                    recorded: 0,
                    unacked: 0,
                    order: [0; 64],
                    head: 0,
                    tail: 0,
                    next_slot: 0,
                }
            }

            fn inflight(&self) -> usize {
                self.tail - self.head
            }

            fn fw_finish(&mut self) -> bool {
                if self.head == self.tail {
                    return false;
                }
                let slot = self.order[self.head % 64];
                self.head += 1;
                let settled = self.linked & !self.busy & !self.unacked & !self.finished;
                self.linked &= !(settled & !(1u64 << slot));
                self.finished |= 1u64 << slot;
                true
            }

            fn fw_record(&mut self, pick: usize) -> bool {
                let waiting = (self.finished | self.unacked) & !self.recorded & self.linked;
                if waiting == 0 {
                    return false;
                }
                let mut bits = waiting;
                for _ in 0..(pick % waiting.count_ones() as usize) {
                    bits &= bits - 1;
                }
                self.recorded |= 1u64 << bits.trailing_zeros();
                true
            }

            fn host_service(&mut self, fixed: bool) {
                let done = self.busy & self.finished;
                self.busy &= !done;
                self.finished &= !done;
                self.unacked |= done;
                let acked = self.unacked & self.recorded;
                self.unacked &= !acked;

                while self.inflight() < POOL_SLOTS - 1 {
                    let blocked = self.busy | self.unacked;
                    let mut chosen = None;
                    let mut free = 0usize;
                    for k in 0..POOL_SLOTS {
                        let slot = (self.next_slot + k) % POOL_SLOTS;
                        if ((blocked | self.linked) & (1u64 << slot)) != 0 {
                            continue;
                        }
                        if chosen.is_none() {
                            chosen = Some(slot);
                        }
                        free += 1;
                        if free > 1 {
                            break;
                        }
                    }
                    let take = if fixed {
                        pool_admission(free, 1, blocked != 0) == PoolAdmission::Take
                    } else {
                        free >= 1
                    };
                    if !take {
                        break;
                    }
                    let Some(slot) = chosen else { break };
                    self.busy |= 1u64 << slot;
                    self.linked |= 1u64 << slot;
                    self.recorded &= !(1u64 << slot);
                    self.order[self.tail % 64] = slot;
                    self.tail += 1;
                    self.next_slot = (slot + 1) % POOL_SLOTS;
                }
            }

            fn wedged(&self) -> bool {
                let all = (1u64 << POOL_SLOTS) - 1;
                self.linked == all && self.busy == 0 && self.unacked == 0 && self.inflight() == 0
            }
        }

        let mut old_wedges = 0usize;
        let mut new_wedges = 0usize;
        let mut new_completed = 0usize;
        for seed in 0..64u64 {
            for fixed in [false, true] {
                let mut m = PoolModel::new();
                let mut rng = seed.wrapping_mul(0x9e37_79b9_7f4a_7c15) ^ 0xa5a5_5a5a_1234_5678;
                m.host_service(fixed);
                for _ in 0..2000 {
                    rng = rng.wrapping_mul(6364136223846793005).wrapping_add(1442695040888963407);
                    let r = (rng >> 33) as usize;
                    match r % 5 {
                        0 | 1 => {
                            m.fw_finish();
                        }
                        2 => {
                            m.fw_record(r >> 3);
                        }
                        _ => {
                            m.host_service(fixed);
                        }
                    }
                    if m.wedged() {
                        if fixed {
                            new_wedges += 1;
                        } else {
                            old_wedges += 1;
                        }
                        break;
                    }
                }
                if fixed {
                    new_completed += m.head;
                }
            }
        }
        eqs!(old_wedges => 64, new_wedges => 0);
        assert!(new_completed > 10000);
    }

    #[test]
    fn test_tier3_fw_stamp_retires_when_user_stamp_lags() {
        use kernel::dma_fence::RawDmaFence;
        let slot = ok!(kernel::sync::Arc::pin_init(
            fence::StampSlot::new_with_base(v27_2_rt::FS_EVENT_SLOT, 0, core::ptr::null_mut()),
            GFP_KERNEL,
        ));
        let mut p1 = ok!(slot.prepare(false));
        let (f1, s1) = ok!(slot.push_full(&mut p1, None, fence::FwTimes::None));
        let mut p2 = ok!(slot.prepare(false));
        let (f2, _s2) = ok!(slot.push_full(&mut p2, None, fence::FwTimes::None));
        let mut p3 = ok!(slot.prepare(false));
        let (f3, s3) = ok!(slot.push_full(&mut p3, None, fence::FwTimes::None));
        /* Simulate user_stamp lagging at s1 while fw_stamp already reached s3. */
        let raw_user = (s1 as u32) << 8;
        let raw_fw = (s3 as u32) << 8;
        eqs!(slot.flight_snapshot() => (3, s3, 0));
        eqs!(slot.retire_hardirq(v27_2_rt::Tier3Runtime::decode_tier3_stamp(raw_user), 100) => 1);
        eqs!(slot.flight_snapshot() => (2, s3, s1));
        checks!(
            shim::fence_is_signaled(f1.raw()),
            !shim::fence_is_signaled(f2.raw()),
            !shim::fence_is_signaled(f3.raw())
        );
        eqs!(slot.retire_hardirq(v27_2_rt::Tier3Runtime::decode_tier3_stamp(raw_fw), 200) => 2);
        checks!(
            shim::fence_is_signaled(f2.raw()),
            shim::fence_is_signaled(f3.raw())
        );
        eqs!(slot.flight_snapshot() => (0, s3, s3));
    }

    #[test]
    fn test_tier3_cursor_gate() {
        let mut g = ok!(v27_2_rt::Tier3CursorGate::new_boxed(1, 0));
        // BootJob retired cursor 1 on queue 0; first user compute is stamp 2, ordinal 2.
        eqs!(g.completed_compute_q(0, 1, 1) => (1, false));
        g.push_compute(0, 2, 2);
        // Independent queue 1 starts at stamp 0 and retires independently of queue 0.
        g.push_compute(1, 1, 1);
        eqs!(g.completed_compute_q(1, 0, 1) => (0, true));
        eqs!(g.completed_compute_q(1, 1, 1) => (1, false));
        // fw_stamp advances BEFORE positions[0x00]: do NOT retire yet, flag epilogue pending.
        eqs!(g.completed_compute_q(0, 1, 2) => (1, true));
        // Once firmware advances positions[0x00] to 2, compute retires cleanly.
        eqs!(g.completed_compute_q(0, 2, 2) => (2, false));

        // Render flight 1: TA pushed 2 (INITBUF + TA), FS pushed 2 (BARRIER + FS).
        g.push_render(1, 2, 2);
        // FS fw_stamp advances before TA/FS retired_cursor: MUST NOT signal dma_fence yet.
        eqs!(g.completed_render(0, 0, 1) => (0, true));
        eqs!(g.completed_render(2, 1, 1) => (0, true));
        // Once BOTH TA and FS retired_cursor catch up, render 1 retires cleanly.
        eqs!(g.completed_render(2, 2, 1) => (1, false));
        // Render flight 2: FS finishes before TA cursor advances: still gated until TA catches up.
        g.push_render(2, 3, 4);
        eqs!(g.completed_render(2, 4, 2) => (1, true));
        eqs!(g.completed_render(3, 4, 2) => (2, false));

        // Wrap-around across QUEUE_CAPACITY (0x500): advance to 0x4ff then wrap to 1.
        let cap = v27_2_rt::QUEUE_CAPACITY;
        eqs!(g.completed_compute_q(0, cap - 1, 2) => (2, false));
        g.push_compute(0, 3, u64::from(cap) + 1);
        eqs!(g.completed_compute_q(0, cap - 1, 3) => (2, true));
        eqs!(g.completed_compute_q(0, 0, 3) => (2, true));
        eqs!(g.completed_compute_q(0, 1, 3) => (3, false));

        // Recovery abort clears in-flight rings and preserves monotonic retired stamps.
        g.push_render(3, 4, 6);
        let mut raw_fs = [0u32; v27_2_rt::FS_QUEUES];
        raw_fs[0] = 6;
        g.reset_after_abort([1, 1, 0, 0], 4, raw_fs, [3, 1, 0, 0], 3);
        eqs!(g.completed_render(4, 6, 3) => (3, false));
        g.push_render(4, 5, 8);
        eqs!(g.completed_render(4, 6, 4) => (3, true));
        eqs!(g.completed_render(5, 8, 4) => (4, false));

        // Multi-queue FS gating: each pass slot uses its own 3D DM queue at depth <= 1 and
        // MUST NOT retire when fw_stamp + positions advance ahead of user_stamp.
        let mut mg = ok!(v27_2_rt::Tier3CursorGate::new_boxed(1, 0));
        mg.push_render_q(1, 1, 0, 1, 1, 2);
        mg.push_render_q(2, 2, 1, 1, 2, 3);
        let mut rfs = [0u32; v27_2_rt::FS_QUEUES];
        let mut ffw = [0u64; v27_2_rt::FS_QUEUES];
        let mut fusr = [0u64; v27_2_rt::FS_QUEUES];
        rfs[0] = 2;
        ffw[0] = 1;
        // fw_stamp + positions ready on queue 0, but user_stamp still 0: wait with epilogue=true.
        let mut retired_q = [(0usize, 0u64); 4];
        let mut nret = 0usize;
        eqs!(
            mg.completed_render_q(
                2,
                |qi| (rfs[qi], ffw[qi], fusr[qi]),
                |qi, qs| {
                    retired_q[nret] = (qi, qs);
                    nret += 1;
                },
            ) => (0, true)
        );
        eqs!(nret => 0);
        // Queue 1 finishes before queue 0's user_stamp: in-order retirement holds flight 2.
        rfs[1] = 3;
        ffw[1] = 1;
        fusr[1] = 1;
        eqs!(
            mg.completed_render_q(
                2,
                |qi| (rfs[qi], ffw[qi], fusr[qi]),
                |qi, qs| {
                    retired_q[nret] = (qi, qs);
                    nret += 1;
                },
            ) => (0, true)
        );
        eqs!(nret => 0);
        // Queue 0's user_stamp arrives: both flights retire in order and report per-queue q_stamps.
        fusr[0] = 1;
        eqs!(
            mg.completed_render_q(
                2,
                |qi| (rfs[qi], ffw[qi], fusr[qi]),
                |qi, qs| {
                    retired_q[nret] = (qi, qs);
                    nret += 1;
                },
            ) => (2, false)
        );
        eqs!(nret => 2, retired_q[0] => (0, 1), retired_q[1] => (1, 1));

        // ChannelError on a 3D queue marks only the matching flight failed and allows retirement
        // on cursor advance even when firmware does not advance user_stamp/fw_stamp.
        mg.push_render_q(3, 3, 2, 1, 3, 2);
        mg.push_render_q(4, 4, 3, 1, 4, 2);
        eqs!(mg.mark_render_flight_failed(2, 99) => None);
        eqs!(mg.mark_render_flight_failed(2, 1) => Some(3));
        rfs[2] = 2;
        rfs[3] = 2;
        ffw[3] = 1;
        fusr[3] = 1;
        nret = 0;
        eqs!(
            mg.completed_render_q(
                4,
                |qi| (rfs[qi], ffw[qi], fusr[qi]),
                |qi, qs| {
                    retired_q[nret] = (qi, qs);
                    nret += 1;
                },
            ) => (4, false)
        );
        eqs!(nret => 2, retired_q[0] => (2, 1), retired_q[1] => (3, 1));

        // Uncovered prior-FS barrier planning: pure dependent chains add 0 extra barriers;
        // mixed independent + dependent streams cover every other active 3D queue.
        let mut ext = [v27_2_rt::Tier3HwWait { event_slot: 0, stamp: 0 }; v27_2_rt::TIER3_MAX_EXT_BARRIERS];
        let mut n_ext = 0usize;
        checks!(
            v27_2_rt::tier3_collect_uncovered_fs_waits(1, true, &[(0, 5), (1, 6)], &mut ext, &mut n_ext).is_ok()
        );
        eqs!(n_ext => 0);
        checks!(
            v27_2_rt::tier3_collect_uncovered_fs_waits(1, false, &[(0, 5), (1, 6), (2, 3)], &mut ext, &mut n_ext).is_ok()
        );
        eqs!(
            n_ext => 2,
            ext[0] => v27_2_rt::Tier3HwWait { event_slot: v27_2_rt::FS_EVENT_SLOTS[0], stamp: 5 },
            ext[1] => v27_2_rt::Tier3HwWait { event_slot: v27_2_rt::FS_EVENT_SLOTS[2], stamp: 3 }
        );
        // Overflow (> TIER3_MAX_EXT_BARRIERS) returns Err so submit_render waits on oldest_pending.
        let mut n_full = v27_2_rt::TIER3_MAX_EXT_BARRIERS;
        checks!(
            v27_2_rt::tier3_collect_uncovered_fs_waits(1, false, &[(4, 9)], &mut ext, &mut n_full).is_err()
        );
        // Per-queue aborted stamp check: retired stamps and post-abort stamps are not aborted.
        checks!(
            !v27_2_rt::tier3_fs_q_stamp_aborted(4, 4, 5),
            v27_2_rt::tier3_fs_q_stamp_aborted(5, 4, 5),
            !v27_2_rt::tier3_fs_q_stamp_aborted(6, 4, 5)
        );
    }

    #[test]
    fn test_tier3_compute_slot_of() {
        let (queues, stamps) = ([0u8, 1, 1, 3, 0], [7u64, 7, 9, 7, 0]);
        let slot = |qi, stamp| v27_2_rt::tier3_compute_slot_of(&queues, &stamps, qi, stamp);
        /* The queues count for themselves: the same stamp is another command on each. */
        eqs!(slot(0, 7) => Some(0), slot(1, 7) => Some(1), slot(3, 7) => Some(3));
        /* No such command, and a free slot, whose stamp is 0. */
        eqs!(slot(2, 7) => None, slot(0, 9) => None, slot(0, 0) => None);
    }

    #[test]
    fn test_tier3_tiling_error_after_failed_submit() {
        use kernel::dma_fence::RawDmaFence;
        let slot = stamp_slot!(v27_2_rt::FS_EVENT_SLOT);
        let mut g = ok!(v27_2_rt::Tier3CursorGate::new_boxed(1, 0));

        // Render 1 is submitted while both counters still agree.
        let (f1, s1) = ok!(slot.push(false));
        g.push_render_q(s1, 1, 0, 1, 1, 1);
        eqs!(s1 => 1, g.render_stamp_of_ta(1) => Some(1));

        // Two submissions fail. The first one fails before it has a flight, the second one after
        // its TA command got into the queue. Each gives back its render stamp but not its TA stamp.
        let (_, s) = ok!(slot.push(false));
        checks!(slot.rollback(s, EINVAL));
        let (_, s) = ok!(slot.push(false));
        g.push_render_q(s, 3, 1, 1, 2, 1);
        g.pop_back_render();
        checks!(slot.rollback(s, EBUSY));

        // The next renders carry TA stamps 4 to 6, with render stamps 2 to 4.
        let (f2, s2) = ok!(slot.push(false));
        g.push_render_q(s2, 4, 1, 2, 3, 2);
        let (f3, s3) = ok!(slot.push(false));
        g.push_render_q(s3, 5, 2, 1, 4, 1);
        let (f4, s4) = ok!(slot.push(false));
        g.push_render_q(s4, 6, 3, 1, 5, 1);
        eqs!((s2, s3, s4) => (2, 3, 4));

        // TA stamp 4 is render 2, and not render 4, which has that number as its render stamp.
        let failed = g.render_stamp_of_ta(4);
        eqs!(failed => Some(s2));
        checks!(slot.mark_entry_failed(ok!(failed), EIO));

        // A TA command of a failed submission belongs to no render.
        eqs!(g.render_stamp_of_ta(2) => None, g.render_stamp_of_ta(3) => None);

        // The flight of the failed render still waits for its 3D stamp, and retiring s1
        // must not retire s2 before firmware advances its cursor.
        let mut fs = [(1u32, 1u64, 1u64); 4];
        fs[1].0 = 2;
        eqs!(g.completed_render_q(5, |qi| fs[qi], |_, _| {}) => (s1, false));
        eqs!(slot.retire_hardirq(s1, 1) => 1);
        checks!(
            shim::fence_is_signaled(f1.raw()),
            !shim::fence_is_signaled(f2.raw()),
            !shim::fence_is_signaled(f3.raw()),
            !shim::fence_is_signaled(f4.raw())
        );
        fs[1] = (2, 2, 2);
        eqs!(g.completed_render_q(5, |qi| fs[qi], |_, _| {}) => (s4, false));
        eqs!(slot.retire_hardirq(s4, 1) => 3);
        eqs!(
            c4_fence_err(&f1) => 0,
            c4_fence_err(&f2) => EIO.to_errno(),
            c4_fence_err(&f3) => 0,
            c4_fence_err(&f4) => 0
        );
        // Retired renders are no longer found.
        eqs!(g.render_stamp_of_ta(6) => None);

        // An event has only the low 24 bits of the TA stamp.
        let wrap = 1u64 << 24;
        g.push_render_q(5, wrap - 1, 0, 2, 6, 2);
        g.push_render_q(6, wrap + 1, 1, 3, 7, 3);
        eqs!(
            g.render_stamp_of_ta(wrap - 1) => Some(5),
            g.render_stamp_of_ta(0) => None,
            g.render_stamp_of_ta(1) => Some(6)
        );
    }

    #[test]
    fn test_mark_entry_failed_waits_for_hw_retire() {
        use kernel::dma_fence::RawDmaFence;
        use shim::fence_is_signaled as is_sig;
        let slot = stamp_slot!(v27_2_rt::COMP_EVENT_SLOTS[0], 0);
        let ((f1, s1), (f2, s2), (f3, s3)) =
            (ok!(slot.push(true)), ok!(slot.push(true)), ok!(slot.push(true)));

        // Marking the head entry failed via mark_entry_failed must NOT retire early.
        checks!(slot.mark_entry_failed(s1, EIO));
        eqs!(slot.retire_hardirq(0, 1) => 0, slot.in_flight() => 3, slot.retired_lockless() => 0);
        checks!(!is_sig(f1.raw()), !is_sig(f2.raw()), !is_sig(f3.raw()));

        // Marking s2 with a distinct error still waits for s2 to retire in hardware.
        checks!(slot.mark_entry_failed(s2, ETIMEDOUT));
        eqs!(slot.retire_hardirq(s1, 1) => 1, slot.in_flight() => 2, slot.retired_lockless() => s1);
        checks!(is_sig(f1.raw()), !is_sig(f2.raw()), !is_sig(f3.raw()));
        eqs!(c4_fence_err(&f1) => EIO.to_errno());

        // Contrast with fail_entry: once s2 retires in hardware, s3 (fail_entry) retires too.
        checks!(slot.fail_entry(s3, EIO));
        checks!(!is_sig(f2.raw()), !is_sig(f3.raw()));
        eqs!(slot.retire_hardirq(s2, 1) => 2, slot.in_flight() => 0);
        checks!(is_sig(f2.raw()), is_sig(f3.raw()));
        eqs!(c4_fence_err(&f2) => ETIMEDOUT.to_errno(), c4_fence_err(&f3) => EIO.to_errno());

        // Full abort preserves the more specific pending error set by mark_entry_failed.
        let (f4, s4) = ok!(slot.push(true));
        checks!(slot.mark_entry_failed(s4, ETIMEDOUT));
        eqs!(slot.retire_hardirq(s3, 1) => 0);
        checks!(!is_sig(f4.raw()));
        slot.abort_all(EIO);
        checks!(is_sig(f4.raw()));
        eqs!(c4_fence_err(&f4) => ETIMEDOUT.to_errno(), slot.in_flight() => 0);
    }

    #[test]
    fn test_tier3_compute_flight_failed_retires_on_cursor() {
        let mut g = ok!(v27_2_rt::Tier3CursorGate::new_boxed(1, 0));
        g.push_compute(1, 1, 1);
        g.push_compute(1, 2, 2);
        eqs!(g.mark_compute_flight_failed(1, 1) => Some(1));
        eqs!(g.mark_compute_flight_failed(1, 99) => None);

        // Before the DM retired cursor advances, the failed flight stays pending with epilogue set.
        eqs!(g.completed_compute_q(1, 0, 0) => (0, true));
        checks!(g.compute_outstanding());

        // Once the DM cursor advances past the failed flight, it retires even if fw_stamp stayed 0.
        eqs!(g.completed_compute_q(1, 1, 0) => (1, false));
        // The following non-failed flight still waits for both fw_stamp and cursor.
        eqs!(g.completed_compute_q(1, 2, 0) => (1, false));
        eqs!(g.completed_compute_q(1, 2, 2) => (2, false));
        checks!(!g.compute_outstanding());

        // 24-bit wire wrap matching.
        let wrap = 1u64 << 24;
        g.push_compute(1, wrap + 2, 3);
        eqs!(g.mark_compute_flight_failed(1, 2) => Some(wrap + 2));
        eqs!(g.completed_compute_q(1, 3, 0) => (wrap + 2, false));
    }

    #[test]
    fn test_tier3_recovery_gate_and_abort_invariants() {
        use kernel::dma_fence::RawDmaFence;
        use shim::fence_is_signaled as is_sig;
        use v27_2_rt::{tier3_submit_gate, Tier3SubmitGate as Gate};

        // Submission/doorbell gate rejects unhealthy devices and defers while recovering.
        eqs!(
            tier3_submit_gate(true, false) => Gate::Allow,
            tier3_submit_gate(true, true) => Gate::Retry,
            tier3_submit_gate(false, false) => Gate::Unhealthy,
            tier3_submit_gate(false, true) => Gate::Unhealthy
        );

        // Abort followed by cursor-gate reset leaves zero in-flight entries and lets
        // post-recovery submissions retire cleanly without stranding fences.
        let cslot = stamp_slot!(v27_2_rt::COMP_EVENT_SLOTS[0], 1);
        let rslot = stamp_slot!(v27_2_rt::FS_EVENT_SLOT, 0);
        let mut g = ok!(v27_2_rt::Tier3CursorGate::new_boxed(1, 0));

        let (fc1, sc1) = ok!(cslot.push(true));
        g.push_compute(0, sc1, 1);
        let (fr1, sr1) = ok!(rslot.push(false));
        g.push_render_q(sr1, 1, 0, 1, 1, 1);

        cslot.abort_all(EIO);
        rslot.abort_all(EIO);
        g.reset_after_abort(
            [1, 0, 0, 0],
            1,
            [1, 0, 0, 0, 0, 0, 0, 0],
            [cslot.retired_lockless(), 0, 0, 0],
            rslot.retired_lockless(),
        );
        checks!(
            is_sig(fc1.raw()),
            is_sig(fr1.raw()),
            !g.compute_outstanding(),
            !g.render_outstanding()
        );
        eqs!(
            c4_fence_err(&fc1) => EIO.to_errno(),
            c4_fence_err(&fr1) => EIO.to_errno(),
            cslot.in_flight() => 0,
            rslot.in_flight() => 0
        );

        let (fc2, sc2) = ok!(cslot.push(true));
        g.push_compute(0, sc2, 2);
        let (fr2, sr2) = ok!(rslot.push(false));
        g.push_render_q(sr2, 2, 0, 2, 2, 2);
        eqs!(g.completed_compute_q(0, 2, sc2) => (sc2, false));
        eqs!(cslot.retire_hardirq(sc2, 1) => 1);
        eqs!(
            g.completed_render_q(2, |qi| if qi == 0 { (2, 2, 2) } else { (0, 0, 0) }, |_, _| {})
                => (sr2, false)
        );
        eqs!(rslot.retire_hardirq(sr2, 1) => 1);
        checks!(is_sig(fc2.raw()), is_sig(fr2.raw()));
        eqs!(c4_fence_err(&fc2) => 0, c4_fence_err(&fr2) => 0);
    }

    #[test]
    fn test_tier3_failed_space_wait_spares_peer() {
        use kernel::dma_fence::RawDmaFence;
        use queue::{next_wait_gated, pending_gate};
        use v27_2_rt::{Tier3Submit, COMP_EVENT_SLOTS, FS_EVENT_SLOT};

        // Another VM owns the last render slot. Its fence is only a wakeup.
        let render = stamp_slot!(FS_EVENT_SLOT);
        let (owner, _) = ok!(render.push(false));
        let Tier3Submit::Wait(space) = Tier3Submit::wait_for_space(owner.clone()) else {
            checks!(false);
            return;
        };
        let mut gate = Some(space.fence);
        let mut failed = false;
        eqs!(
            pending_gate(&mut gate, space.gate_fails, &mut failed).map(|f| f.raw())
                => Some(owner.raw())
        );
        render.abort_all(EIO);
        checks!(
            pending_gate(&mut gate, space.gate_fails, &mut failed).is_none(),
            gate.is_none(),
            !failed
        );

        // An explicit input still fails even if it also supplied the wakeup.
        let mut inputs = KVec::new();
        ok!(inputs.push(owner.clone(), GFP_KERNEL));
        gate = Some(owner);
        checks!(next_wait_gated(&mut gate, space.gate_fails, &mut inputs, &mut failed).is_none());
        checks!(failed, inputs.is_empty());

        // If a retry needs an actual producer, propagate its error.
        let compute = stamp_slot!(COMP_EVENT_SLOTS[0]);
        let (producer, _) = ok!(compute.push(true));
        let Tier3Submit::Wait(dep) = Tier3Submit::wait_for_dependency(producer) else {
            checks!(false);
            return;
        };
        gate = Some(dep.fence);
        failed = false;
        checks!(pending_gate(&mut gate, dep.gate_fails, &mut failed).is_some());
        compute.abort_all(ETIMEDOUT);
        checks!(pending_gate(&mut gate, dep.gate_fails, &mut failed).is_none(), failed);
    }

    #[test]
    fn test_tier3_recovery_compute_bystander() {
        use kernel::dma_fence::RawDmaFence;
        use shim::fence_is_signaled as signaled;
        use v27_2_rt::{
            tier3_snapshot_failure as failure, Tier3CursorGate, COMP_EVENT_SLOTS, TIER3_DM_FS,
        };
        use vm::tier3_failure_status as status;

        // A blamed fragment and an unfinished compute peer, as seen together on M2.
        eqs!(
            failure(0x27, 1, |_| 0) => Some((TIER3_DM_FS, EIO)),
            failure(0x05, 1, |_| 0) => Some((0, ENODEV)),
            failure(0x45, 1, |_| 0) => Some((2, ENODEV)),
            failure(0x55, 1, |_| 0) => Some((3, ENODEV)),
            failure(0x07, 1, |_| 0) => Some((0, EIO)),
            failure(0x05, 1, |_| 1) => None,
            failure(0x05, 0x00ff_ffff, |_| 0) => None,
            failure(0x25, 1, |_| 0) => None,
            failure(0x19, 1, |_| 0) => None,
            failure(0x7f5, 1, |_| 0) => None,
            failure(0, 1, |_| 0) => None
        );
        let fault = uapi::drm_aurora_vm_status_code_DRM_AURORA_VM_STATUS_FAULT;
        let lost = uapi::drm_aurora_vm_status_code_DRM_AURORA_VM_STATUS_LOST;
        eqs!(
            status(ENODEV, true) => Some(lost),
            status(ENODEV, false) => None,
            status(EIO, false) => Some(fault),
            status(ETIMEDOUT, true) => Some(fault)
        );

        // A successful stamp after recovery must still deliver loss to just the named job.
        let mut gate = ok!(Tier3CursorGate::new_boxed(0, 0));
        let comp = stamp_slot!(COMP_EVENT_SLOTS[0]);
        let peer = stamp_slot!(COMP_EVENT_SLOTS[1]);
        let (a, sa) = ok!(comp.push(true));
        let (b, sb) = ok!(peer.push(true));
        let (c, sc) = ok!(comp.push(true));
        gate.push_compute(0, sa, 1);
        gate.push_compute(1, sb, 1);
        gate.push_compute(0, sc, 2);
        let (dm, err) = ok!(failure(0x05, sa, |_| 0));
        let stamp = ok!(gate.compute_bystander_stamp(dm, sa));
        checks!(comp.mark_entry_failed(stamp, err));
        eqs!(
            sa => sb,
            gate.compute_bystander_stamp(dm, 3) => None,
            gate.completed_compute_q(dm, 1, 0) => (0, false)
        );
        checks!(!signaled(a.raw()));
        let (done, _) = gate.completed_compute_q(dm, 2, sc);
        eqs!(comp.retire_hardirq(done, 1) => 2);
        let (done, _) = gate.completed_compute_q(1, 1, sb);
        eqs!(
            peer.retire_hardirq(done, 1) => 1,
            c4_fence_err(&a) => ENODEV.to_errno(),
            c4_fence_err(&b) => 0,
            c4_fence_err(&c) => 0,
            gate.compute_bystander_stamp(dm, sa) => None
        );
        let wrapped = (1 << 24) + 1;
        gate.push_compute(0, wrapped, 3);
        eqs!(
            gate.compute_bystander_stamp(0, 1) => Some(wrapped),
            gate.mark_compute_flight_failed(0, 1) => Some(wrapped),
            gate.compute_bystander_stamp(0, 1) => None
        );
    }

    #[test]
    fn test_tier3_recovery_waits_for_peer_stamps() {
        use kernel::dma_fence::RawDmaFence;
        use shim::fence_is_signaled as signaled;
        use v27_2_rt::{
            tier3_pending_stamps, Tier3DrainSample, Tier3DrainWatch, Tier3RecoveryDrainOutcome,
            COMP_EVENT_SLOTS, FS_EVENT_SLOT, TIER3_DM_QUEUES,
        };

        let compute = [stamp_slot!(COMP_EVENT_SLOTS[0]), stamp_slot!(COMP_EVENT_SLOTS[1])];
        let render = stamp_slot!(FS_EVENT_SLOT);
        let mut gate = ok!(v27_2_rt::Tier3CursorGate::new_boxed(0, 0));
        let (bad, a) = ok!(compute[0].push(true));
        let (peer, b) = ok!(compute[1].push(true));
        eqs!(tier3_pending_stamps(true, &compute, &render) => Some(2));
        let (frame, c) = ok!(render.push(false));
        gate.push_compute(0, a, 1);
        gate.push_compute(1, b, 1);
        gate.push_render(c, 1, 1);

        // Only the first compute command stopped. All three stamps have the same value.
        let kill_ms = v27_2_abi::COMPUTE_KILL_MS;
        let mut watch = Tier3DrainWatch::new(kill_ms, [0; TIER3_DM_QUEUES]);
        watch.blame(0, 0, 0);
        watch.begin_drain(0);
        eqs!(a => b, a => c, gate.mark_compute_flight_failed(0, a) => Some(a));
        checks!(compute[0].mark_entry_failed(a, ETIMEDOUT));

        // All cursors caught up, but only the failed command can retire without its stamp.
        let sample = || Tier3DrainSample {
            cursors: [1; TIER3_DM_QUEUES],
            pending_stamps: tier3_pending_stamps(true, &compute, &render),
            reopened: false,
            live: true,
        };
        let (done, _) = gate.completed_compute_q(0, 1, 0);
        eqs!(compute[0].retire_hardirq(done, 1) => 1);
        let (done, _) = gate.completed_compute_q(1, 1, 0);
        eqs!(compute[1].retire_hardirq(done, 1) => 0);
        let (done, _) = gate.completed_render_q(1, |_| (1, c, 0), |_, _| {});
        eqs!(render.retire_hardirq(done, 1) => 0);
        // As in recovery cleanup, a drained verdict aborts any remaining fences.
        if watch.step(1, &sample()) == Some(Tier3RecoveryDrainOutcome::Drained) {
            compute[1].abort_all(EIO);
            render.abort_all(EIO);
        }
        eqs!((c4_fence_err(&peer), c4_fence_err(&frame)) => (0, 0));
        checks!(signaled(bad.raw()), !signaled(peer.raw()), !signaled(frame.raw()));
        eqs!(c4_fence_err(&bad) => ETIMEDOUT.to_errno());

        // The render still needs its user stamp even after the other compute queue retires.
        let (done, _) = gate.completed_compute_q(1, 1, b);
        eqs!(compute[1].retire_hardirq(done, 2) => 1, watch.step(2, &sample()) => None);
        checks!(signaled(peer.raw()), !signaled(frame.raw()));
        let (done, _) = gate.completed_render_q(1, |_| (1, c, c), |_, _| {});
        eqs!(
            render.retire_hardirq(done, 3) => 1,
            watch.step(3, &sample()) => Some(Tier3RecoveryDrainOutcome::Drained),
            c4_fence_err(&peer) => 0,
            c4_fence_err(&frame) => 0
        );
        checks!(signaled(frame.raw()));
        eqs!(tier3_pending_stamps(false, &compute, &render) => None);
    }

    #[test]
    fn test_tier3_recovery_missing_stamp() {
        use kernel::dma_fence::RawDmaFence;
        use shim::fence_is_signaled as signaled;
        use v27_2_rt::{
            tier3_pending_stamps, Tier3DrainSample as Sample, Tier3DrainWatch as Watch,
            Tier3RecoveryDrainOutcome as Drain, COMP_EVENT_SLOTS, FS_EVENT_SLOT, TIER3_DM_QUEUES,
        };

        let compute = [stamp_slot!(COMP_EVENT_SLOTS[0])];
        let render = stamp_slot!(FS_EVENT_SLOT);
        let (peer, stamp) = ok!(compute[0].push(true));
        let (lost, missing) = ok!(render.push(false));
        let cursors = [1; TIER3_DM_QUEUES];
        let sample = || Sample {
            cursors,
            pending_stamps: tier3_pending_stamps(true, &compute, &render),
            reopened: false,
            live: true,
        };
        let mut w = Watch::new(1000, cursors);
        w.begin_drain(0);
        // Even at the queue idle deadline, an empty queue only waits for late stamps.
        eqs!(w.step(59_900, &sample()) => None, w.step(60_399, &sample()) => None);
        eqs!(compute[0].retire_hardirq(stamp, 1) => 1);
        eqs!(
            w.step(60_400, &sample()) => None,
            w.step(60_899, &sample()) => None,
            w.step(60_900, &sample()) => Some(Drain::Drained)
        );
        // Only the owner of the missing stamp must hear about the abort, before its fence.
        let mut notices = 0;
        let mut notice = None;
        compute[0].abort_all_with(EIO, |_| notices += 1);
        render.abort_all_with(EIO, |value| {
            notices += 1;
            notice = Some((value, signaled(lost.raw())));
        });
        eqs!(notices => 1, notice => Some((missing, false)));
        checks!(signaled(peer.raw()), signaled(lost.raw()));
        eqs!(c4_fence_err(&peer) => 0, c4_fence_err(&lost) => EIO.to_errno());
    }

    #[test]
    fn test_tier3_recovery_drain_watch() {
        use v27_2_rt::{
            tier3_dm_queue_for_slot, Tier3DrainSample as Sample, Tier3DrainWatch as Watch,
            Tier3RecoveryDrainOutcome as Drain, COMP_EVENT_SLOTS, FS_EVENT_SLOTS, FS_QUEUES,
            TA_EVENT_SLOT, TIER3_DM_FS, TIER3_DM_QUEUES, TIER3_DM_TA,
        };
        let at = |cursors| Sample {
            cursors, pending_stamps: None, reopened: false, live: true,
        };
        let start = [7u32; TIER3_DM_QUEUES];
        let moved = |dm: usize, by: u32| {
            let mut cursors = start;
            cursors[dm] += by;
            cursors
        };
        let idle = at(start);

        let kill = v27_2_abi::COMPUTE_KILL_MS;
        let kill_ms = i64::from(kill);

        // A long command that nothing was blamed on is not stuck, on any queue.
        let mut w = Watch::new(kill, start);
        w.begin_drain(0);
        for t in (0..59_000).step_by(1000) {
            eqs!(w.step(t, &idle) => None);
        }
        let empty = Sample { pending_stamps: Some(0), ..idle };
        eqs!(w.step(59_000, &empty) => Some(Drain::Drained));

        // It is not aborted for running long after the stopped command left either.
        let mut w = Watch::new(kill, start);
        w.blame(0, TIER3_DM_TA, start[TIER3_DM_TA]);
        w.begin_drain(100);
        eqs!(
            w.step(kill_ms, &idle) => None,
            w.step(kill_ms + 1, &at(moved(TIER3_DM_TA, 1))) => None,
            w.step(10 * kill_ms, &at(moved(TIER3_DM_TA, 1))) => None
        );

        // A stopped command that does not leave is stuck, whatever the other queues do.
        let mut w = Watch::new(kill, start);
        w.blame(0, 1, start[1]);
        w.begin_drain(2000);
        eqs!(
            w.step(2000 + kill_ms, &at(moved(0, 1))) => None,
            w.step(2000 + 2 * kill_ms, &at(moved(0, 2))) => Some(Drain::TimedOutUnhealthy)
        );

        // So is one that a ChannelError stopped during the drain, from then on.
        let mut w = Watch::new(kill, start);
        w.begin_drain(0);
        eqs!(w.step(3 * kill_ms, &idle) => None);
        w.blame(3 * kill_ms, 2, start[2]);
        eqs!(
            w.step(4 * kill_ms, &idle) => None,
            w.step(5 * kill_ms, &idle) => Some(Drain::TimedOutUnhealthy)
        );

        // Work that goes on moving is never cut off. Silence is, and a new round does not
        // restart that clock.
        let mut w = Watch::new(3000, start);
        for i in 1..=48u32 {
            let t = i64::from(i) * 50_000;
            eqs!(w.step(t, &at(moved(0, i))) => None);
        }
        let last = moved(0, 48);
        checks!(w.begin_round(last));
        w.begin_drain(48 * 50_000 + 59_000);
        eqs!(
            w.step(48 * 50_000 + 59_000, &at(last)) => None,
            w.step(48 * 50_000 + 60_000, &at(last)) => Some(Drain::TimedOutUnhealthy)
        );

        // Faults with progress between them never use up the rounds. A fifth without does.
        let mut w = Watch::new(3000, start);
        for i in 0..20 {
            checks!(w.begin_round(moved(3, i)));
        }
        for _ in 0..3 {
            checks!(w.begin_round(moved(3, 19)));
        }
        checks!(!w.begin_round(moved(3, 19)));

        // A new round wins over everything, a drained queue over a stopped device.
        let mut w = Watch::new(3000, start);
        let drained = Sample { pending_stamps: Some(0), ..idle };
        eqs!(
            w.step(0, &Sample { reopened: true, ..drained }) => Some(Drain::Reopened),
            w.step(0, &Sample { live: false, ..drained }) => Some(Drain::Drained),
            w.step(0, &Sample { live: false, ..idle }) => Some(Drain::Stopped),
            w.step(99_999, &drained) => Some(Drain::Drained)
        );

        // Every event slot names its own queue.
        for (qi, &slot) in COMP_EVENT_SLOTS.iter().enumerate() {
            eqs!(tier3_dm_queue_for_slot(slot) => Some(qi));
        }
        for qi in 0..FS_QUEUES {
            eqs!(tier3_dm_queue_for_slot(FS_EVENT_SLOTS[qi]) => Some(TIER3_DM_FS + qi));
        }
        eqs!(
            tier3_dm_queue_for_slot(TA_EVENT_SLOT) => Some(TIER3_DM_TA),
            tier3_dm_queue_for_slot(0x7f) => None
        );
    }

    #[test]
    fn test_tier3_stamp_wrap() {
        let wrap = 1u64 << 24;
        let mut g = ok!(v27_2_rt::Tier3CursorGate::new_boxed(wrap - 2, wrap - 1));

        // A single wrapped firmware update covers both sides of the boundary.
        g.push_compute(0, wrap - 1, 1);
        g.push_compute(0, wrap, 2);
        eqs!(g.completed_compute_q(0, 1, 0) => (wrap - 1, true));
        eqs!(g.completed_compute_q(0, 2, 0) => (wrap, false));

        // A stale pre-wrap stamp cannot release a new flight, even with both
        // cursors ready. A later stamp still has to wait for the 3D cursor.
        g.push_render(wrap, 1, 2);
        g.push_render(wrap + 1, 2, 4);
        eqs!(g.completed_render(1, 2, wrap - 1) => (wrap - 1, false));
        eqs!(g.completed_render(2, 2, 1) => (wrap, true));
        eqs!(g.completed_render(2, 4, 1) => (wrap + 1, false));
    }

    #[test]
    fn test_tier3_comp_queue_selection() {
        // Sticky queue affinity preserves strict per-queue FIFO ordering while in flight.
        eqs!(
            v27_2_rt::tier3_pick_comp_queue(1, Some(2), &[0, 0, 4, 0], false) => 2,
            v27_2_rt::tier3_pick_comp_queue(7, Some(99), &[0, 0, 0, 0], false) =>
                v27_2_rt::COMP_QUEUES - 1
        );
        // Idle queue 0 is always picked first for single-queue locality.
        eqs!(v27_2_rt::tier3_pick_comp_queue(5, None, &[0, 0, 0, 0], false) => 0);
        // When queue 0 is busy, concurrent queues spread to the least-loaded queue in 1..4.
        eqs!(
            v27_2_rt::tier3_pick_comp_queue(0, None, &[1, 0, 0, 0], false) => 1,
            v27_2_rt::tier3_pick_comp_queue(1, None, &[1, 0, 0, 0], false) => 2,
            v27_2_rt::tier3_pick_comp_queue(2, None, &[1, 0, 0, 0], false) => 3,
            v27_2_rt::tier3_pick_comp_queue(0, None, &[2, 3, 1, 2], false) => 2
        );
        // With one compute queue, only another VM's unfinished compute holds a render back.
        let foreign = |flights: &[(u64, u64, u64)]| {
            v27_2_rt::tier3_foreign_compute(7, flights.iter().copied())
        };
        checks!(
            !foreign(&[]),
            !foreign(&[(7, 5, 4), (7, 6, 4)]),
            !foreign(&[(7, 6, 5), (8, 5, 5)]),
            foreign(&[(7, 6, 4), (8, 5, 4)]),
            foreign(&[(8, 0, 4)])
        );
        // M1 Pro uses queue 0 whatever is in flight.
        eqs!(
            v27_2_rt::tier3_pick_comp_queue(1, None, &[9, 0, 0, 0], true) => 0,
            v27_2_rt::tier3_pick_comp_queue(1, Some(3), &[0, 0, 0, 1], true) => 0
        );
        for (id, single) in [
            (0x8103u32, false),
            (0x6000, true),
            (0x6001, false),
            (0x6002, false),
            (0x8112, false),
            (0x6020, false),
            (0x6021, false),
            (0x6022, false),
        ] {
            assert_eq!(ok!(v27_2_root::lookup_v27_2_soc(id)).single_compute_queue(), single);
        }
    }

    #[test]
    fn test_tier3_render_double_buffer_spare_side() {
        let mut pub_side = [0usize; v27_2_rt::RENDER_CMD_SLOTS];
        checks!(v27_2_rt::RENDER_CMD_SLOTS > v27_2_rt::RENDER_PASS_SLOTS);
        for s in 0..v27_2_rt::RENDER_CMD_SLOTS {
            let spare0 = v27_2_rt::render_spare_side(pub_side[s]);
            eqs!(spare0 => 1);
            assert_ne!(spare0, pub_side[s]);
            /* Simulated publish flips pub_side; next encode targets side 0. */
            pub_side[s] = spare0;
            let spare1 = v27_2_rt::render_spare_side(pub_side[s]);
            eqs!(spare1 => 0);
            assert_ne!(spare1, pub_side[s]);
        }

        /* Verify packed Tier3RenderCmdPool geometry, alignment, bounds, and TA/FS separation. */
        checks!(
            v27_2_rt::render_cmd_offsets(v27_2_rt::RENDER_CMD_SLOTS, 0).is_none(),
            v27_2_rt::render_cmd_offsets(0, v27_2_rt::RENDER_CMD_BUFFERS).is_none(),
            v27_2_render::INITBUF_AT + 0x40 <= v27_2_abi::COMMAND_STRIDE,
            v27_2_render::OWN_BARRIER_AT + v27_2_render::OWN_BARRIER_SIZE
                <= v27_2_abi::COMMAND_STRIDE,
            v27_2_abi::VERTEX_STREAM_BYTES <= v27_2_abi::STREAM_STRIDE,
            v27_2_abi::FRAGMENT_STREAM_BYTES <= v27_2_abi::STREAM_STRIDE,
            v27_2_abi::LAYOUT_G14G.render.scene_bytes <= v27_2_rt::RENDER_SCENE_STRIDE,
            v27_2_abi::LAYOUT_G14X.render.scene_bytes <= v27_2_rt::RENDER_SCENE_STRIDE
        );
        for s in 0..v27_2_rt::RENDER_CMD_SLOTS {
            for b in 0..v27_2_rt::RENDER_CMD_BUFFERS {
                let off = v27_2_rt::render_cmd_offsets(s, b).unwrap();
                checks!(
                    off.ta_cmd + v27_2_abi::COMMAND_STRIDE
                        <= v27_2_rt::RENDER_CMD_POOL_COMMANDS_BYTES,
                    off.fs_cmd + v27_2_abi::COMMAND_STRIDE
                        <= v27_2_rt::RENDER_CMD_POOL_COMMANDS_BYTES,
                    off.ta_stream + v27_2_abi::STREAM_STRIDE
                        <= v27_2_rt::RENDER_CMD_POOL_STREAMS_BYTES,
                    off.fs_stream + v27_2_abi::STREAM_STRIDE
                        <= v27_2_rt::RENDER_CMD_POOL_STREAMS_BYTES,
                    off.ta_tracking + v27_2_abi::TRACKING_STRIDE
                        <= v27_2_rt::RENDER_CMD_POOL_TRACKING_BYTES,
                    off.fs_tracking + v27_2_abi::TRACKING_STRIDE
                        <= v27_2_rt::RENDER_CMD_POOL_TRACKING_BYTES,
                    off.ta_cursor + v27_2_abi::CURSOR_STRIDE
                        <= v27_2_rt::RENDER_CMD_POOL_CURSORS_BYTES,
                    off.fs_cursor + v27_2_abi::CURSOR_STRIDE
                        <= v27_2_rt::RENDER_CMD_POOL_CURSORS_BYTES,
                    off.ta_stamps + v27_2_abi::STAMPS_STRIDE
                        <= v27_2_rt::RENDER_CMD_POOL_STAMPS_BYTES,
                    off.fs_stamps + v27_2_abi::STAMPS_STRIDE
                        <= v27_2_rt::RENDER_CMD_POOL_STAMPS_BYTES,
                    off.scene + v27_2_rt::RENDER_SCENE_STRIDE
                        <= v27_2_rt::RENDER_CMD_POOL_SCENES_BYTES,
                    off.control_word + v27_2_rt::RENDER_CTL_STRIDE
                        <= v27_2_rt::RENDER_CMD_POOL_CTLS_BYTES,
                    off.ta_cmd + v27_2_abi::COMMAND_STRIDE == off.fs_cmd,
                    off.ta_tracking + v27_2_abi::TRACKING_STRIDE == off.fs_tracking,
                    off.ta_cursor + v27_2_abi::CURSOR_STRIDE == off.fs_cursor,
                    off.scene % 0x80 == 0,
                    off.control_word % 0x80 == 0
                );
            }
        }
    }

    #[test]
    fn test_tier3_fence_wait_uninterruptible() {
        use kernel::dma_fence::RawDmaFence;
        let slot = ok!(kernel::sync::Arc::pin_init(
            fence::StampSlot::new_with_base(v27_2_rt::COMPUTE_EVENT_SLOT, 1, core::ptr::null_mut()),
            GFP_KERNEL,
        ));
        let mut p = ok!(slot.prepare(true));
        let (f, s) = ok!(slot.push_full(&mut p, None, fence::FwTimes::None));
        /* Unsignaled fence times out cleanly with EAGAIN (triggering VM quarantine). */
        assert_eq!(shim::fence_wait_uninterruptible(f.raw(), 1), Err(EAGAIN));
        /* Once retired, uninterruptible wait succeeds immediately. */
        eqs!(slot.retire_hardirq(s, 100) => 1);
        assert!(shim::fence_wait_uninterruptible(f.raw(), 50).is_ok());
    }

    #[test]
    fn test_tier3_compute_turns() {
        use v27_2_rt::{Tier3ComputeTurns, TIER3_COMPUTE_SHARED_NS, TIER3_HANDOVER_GRACE_NS};

        // 20 ms at 24 MHz. A record without a start or an end is not a long job.
        let is_long = v27_2_rt::tier3_long_compute;
        checks!(is_long(100, 480_100), !is_long(100, 480_099));
        checks!(!is_long(0, 480_100), !is_long(100, 0), !is_long(100, 99));

        let (long, draw, other) = (1u64, 2u64, 3u64);
        let mut t = Tier3ComputeTurns::default();
        checks!(!t.holds(long, 0, 0));

        // The render waits for stamp 5. Only other VMs' long jobs make room for it.
        t.note_waiting(draw, 5);
        t.note_waiting(other, 9);
        checks!(t.holds(long, 4, 0), t.holds(long, 4, TIER3_HANDOVER_GRACE_NS * 9));
        checks!(!t.holds(draw, 4, 0), t.holds(long, 5, 100));

        // One render, then one long job, even if the next render already waits again.
        t.rendered(other);
        checks!(t.holds(long, 5, 200));
        t.rendered(draw);
        t.note_waiting(draw, 6);
        checks!(!t.holds(long, 5, 300));
        t.computed(draw, false, 300);
        checks!(!t.holds(long, 5, 300));
        t.computed(long, true, 300);
        checks!(t.holds(long, 5, 300));

        // A render that never comes loses its turn after the grace time.
        checks!(
            t.holds(long, 6, 400),
            t.holds(long, 6, 399 + TIER3_HANDOVER_GRACE_NS),
            !t.holds(long, 6, 400 + TIER3_HANDOVER_GRACE_NS),
            !t.holds(long, 6, 400)
        );
        t.note_waiting(draw, 7);
        t.remove(draw);
        checks!(!t.holds(long, 6, 500));

        // One VM alone never shares the queue. Two do, until one of them is gone for a while.
        let mut t = Tier3ComputeTurns::default();
        t.computed(long, true, 10);
        t.computed(long, true, 20);
        checks!(!t.shared(20));
        t.computed(draw, false, 30);
        t.computed(long, true, 40);
        checks!(t.shared(40), t.shared(39 + TIER3_COMPUTE_SHARED_NS));
        checks!(!t.shared(40 + TIER3_COMPUTE_SHARED_NS));
    }

    #[test]
    fn test_tier3_render_handover_fairness() {
        use v27_2_rt::{Tier3RenderHandover, TIER3_HANDOVER_GRACE_NS};

        let mut ho = Tier3RenderHandover::new();
        let t0 = 10_000_000u64;

        /* Single-VM fast path: empty queue never yields. */
        checks!(
            ho.is_empty(),
            ho.head().is_none(),
            !ho.should_yield(1, false, t0),
            !ho.should_yield(1, true, t0)
        );

        /* VM 2 blocked behind VM 1's active renders: VM 1 must yield even across a long
         * in-flight frame (> grace), because the grace timer only runs once the pipe is idle. */
        ho.note_waiting(2);
        ho.note_waiting(2);
        ho.note_waiting(0);
        eqs!(ho.head() => Some(2));
        checks!(
            !ho.is_empty(),
            ho.should_yield(1, false, t0),
            ho.should_yield(1, false, t0 + TIER3_HANDOVER_GRACE_NS * 4)
        );

        /* Pipe drains (idle = true): VM 1 starts VM 2's grace window and yields throughout it,
         * while VM 2 enters immediately and clears its reservation on commit. */
        let t_idle = t0 + TIER3_HANDOVER_GRACE_NS * 5;
        checks!(
            ho.should_yield(1, true, t_idle),
            ho.should_yield(1, true, t_idle + TIER3_HANDOVER_GRACE_NS - 1),
            !ho.should_yield(2, true, t_idle + TIER3_HANDOVER_GRACE_NS - 1)
        );
        ho.remove(2);
        checks!(ho.is_empty(), !ho.should_yield(2, false, t_idle + TIER3_HANDOVER_GRACE_NS));

        /* 3-VM FIFO order: VM 2 and VM 3 queue; VM 3 yields to VM 2 while idle. */
        ho.note_waiting(2);
        ho.note_waiting(3);
        ho.note_waiting(2);
        eqs!(ho.head() => Some(2));
        checks!(
            ho.should_yield(1, true, t_idle),
            ho.should_yield(3, true, t_idle + 1_000),
            !ho.should_yield(2, true, t_idle + 2_000)
        );
        /* VM 2 commits -> head advances to VM 3 with a fresh idle grace window. */
        ho.remove(2);
        eqs!(ho.head() => Some(3));
        checks!(
            ho.should_yield(2, false, t_idle + 3_000),
            ho.should_yield(2, true, t_idle + 4_000),
            !ho.should_yield(3, true, t_idle + 5_000)
        );
        ho.remove(3);
        checks!(ho.is_empty());

        /* Abandoned head waiter expires after TIER3_HANDOVER_GRACE_NS while idle and advances
         * to the next waiter with a fresh grace window, then clears when that also expires. */
        ho.note_waiting(4);
        ho.note_waiting(5);
        checks!(
            ho.should_yield(1, true, t0),
            ho.should_yield(1, true, t0 + TIER3_HANDOVER_GRACE_NS - 1),
            ho.should_yield(1, true, t0 + TIER3_HANDOVER_GRACE_NS)
        );
        eqs!(ho.head() => Some(5));
        checks!(
            ho.should_yield(1, true, t0 + TIER3_HANDOVER_GRACE_NS * 2 - 1),
            !ho.should_yield(1, true, t0 + TIER3_HANDOVER_GRACE_NS * 2),
            ho.is_empty()
        );

        /* Queue teardown (drain_vm) and abort_in_flight clear waiting entries immediately. */
        ho.note_waiting(6);
        ho.note_waiting(7);
        ho.remove(6);
        eqs!(ho.head() => Some(7));
        ho.clear();
        checks!(ho.is_empty(), ho.head().is_none());
    }

    #[test]
    fn test_tier3_vm_switch_and_drain_cursor_gate() {
        /* Same VM pipelines freely even with active flights or undrained DM cursor. */
        checks!(
            !v27_2_rt::tier3_vm_switch_blocked(7, 7, 2, false),
            !v27_2_rt::tier3_vm_switch_blocked(7, 7, 0, false)
        );
        /* Cross-VM switch must wait when active == 0 if retired_cursor != head. */
        checks!(
            v27_2_rt::tier3_vm_switch_blocked(7, 8, 1, true),
            v27_2_rt::tier3_vm_switch_blocked(7, 8, 0, false),
            !v27_2_rt::tier3_vm_switch_blocked(7, 8, 0, true)
        );
        /* The parameter buffer is rebuilt for another VM, and for the same one under a new ASID. */
        checks!(
            !v27_2_rt::tier3_render_binding_changed((7, 3), (7, 3)),
            v27_2_rt::tier3_render_binding_changed((7, 3), (8, 3)),
            v27_2_rt::tier3_render_binding_changed((7, 3), (7, 4))
        );
        /* ASID teardown drain stays busy for the last VM until retired_cursor == head. */
        checks!(
            v27_2_rt::tier3_vm_busy(true, 9, 7, true),
            v27_2_rt::tier3_vm_busy(false, 7, 7, false),
            !v27_2_rt::tier3_vm_busy(false, 7, 7, true),
            !v27_2_rt::tier3_vm_busy(false, 9, 7, false)
        );
        /* Per-VM private Tier 3 render scratch layout is page-aligned and produces
         * exact non-overlapping unmap ranges for single- and multi-cluster SoCs. */
        let pg = chip::PAGE_SIZE;
        eqs!(
            v27_2_rt::RENDER_SCRATCH_TPC_OFF % pg => 0,
            v27_2_rt::RENDER_SCRATCH_TILEMAP_OFF % pg => 0,
            v27_2_rt::RENDER_SCRATCH_AUX_FB_OFF % pg => 0,
            v27_2_rt::RENDER_SCRATCH_SINGLE_SLOT_BYTES % pg => 0,
            v27_2_rt::RENDER_SCRATCH_CL_TILEMAPS_OFF % pg => 0,
            v27_2_rt::RENDER_SCRATCH_CL_META_OFF % pg => 0,
            v27_2_rt::RENDER_SCRATCH_MULTI_SLOT_BYTES % pg => 0
        );
        let mut ranges = [(0u64, 0u64); v27_2_rt::RENDER_PASS_SLOTS * 6];
        let base_slots = v27_2_rt::RENDER_PASS_SLOTS_BASE;
        eqs!(base_slots => 4, v27_2_rt::RENDER_PASS_SLOTS => 8);

        let n_single_base =
            v27_2_rt::tier3_render_scratch_unmap_ranges(false, base_slots, &mut ranges);
        eqs!(n_single_base => base_slots * 4);
        let mut single_base_bytes = 0u64;
        for &(va, sz) in &ranges[..n_single_base] {
            assert!(va >= v27_2_rt::TIER3_RENDER_SCENE_SCRATCH_VA);
            single_base_bytes += sz;
        }
        eqs!(
            single_base_bytes =>
                v27_2_rt::tier3_render_scratch_slots_bytes(false, base_slots) as u64
        );

        let n_single = v27_2_rt::tier3_render_scratch_unmap_ranges(
            false,
            v27_2_rt::RENDER_PASS_SLOTS,
            &mut ranges,
        );
        eqs!(n_single => v27_2_rt::RENDER_PASS_SLOTS * 4);
        let mut single_bytes = 0u64;
        for &(va, sz) in &ranges[..n_single] {
            assert!(va >= v27_2_rt::TIER3_RENDER_SCENE_SCRATCH_VA);
            single_bytes += sz;
        }
        eqs!(single_bytes => v27_2_rt::tier3_render_scratch_total_bytes(false) as u64);

        let n_multi_base =
            v27_2_rt::tier3_render_scratch_unmap_ranges(true, base_slots, &mut ranges);
        eqs!(n_multi_base => base_slots * 6);
        let mut multi_base_bytes = 0u64;
        for &(va, sz) in &ranges[..n_multi_base] {
            assert!(va >= v27_2_rt::TIER3_RENDER_SCENE_SCRATCH_VA);
            multi_base_bytes += sz;
        }
        eqs!(
            multi_base_bytes =>
                v27_2_rt::tier3_render_scratch_slots_bytes(true, base_slots) as u64
        );

        let n_multi = v27_2_rt::tier3_render_scratch_unmap_ranges(
            true,
            v27_2_rt::RENDER_PASS_SLOTS,
            &mut ranges,
        );
        eqs!(n_multi => v27_2_rt::RENDER_PASS_SLOTS * 6);
        let mut multi_bytes = 0u64;
        for &(va, sz) in &ranges[..n_multi] {
            assert!(va >= v27_2_rt::TIER3_RENDER_SCENE_SCRATCH_VA);
            multi_bytes += sz;
        }
        eqs!(multi_bytes => v27_2_rt::tier3_render_scratch_total_bytes(true) as u64);

        // Out-of-bounds mapped_slots clamps safely to RENDER_PASS_SLOTS.
        eqs!(
            v27_2_rt::tier3_render_scratch_unmap_ranges(
                true,
                v27_2_rt::RENDER_PASS_SLOTS + 3,
                &mut ranges,
            ) => v27_2_rt::RENDER_PASS_SLOTS * 6
        );
    }

    #[test]
    fn test_tier3_fw_private_pte_policy() {
        let priv_pte = v27_2_rt::tier3_fw_pte(v27_2_rt::Tier3FwPteKind::Private);
        let shared_pte = v27_2_rt::tier3_fw_pte(v27_2_rt::Tier3FwPteKind::Shared);
        eqs!(
            priv_pte => uat::PTE_FW_CACHED_RW,
            shared_pte => uat::PTE_FW_SHARED_RW
        );
        /* Private firmware structures must be ASC-cached (attr index 0) so ARM64
         * atomics on controller/private state do not fault with DFSC 0x35. */
        assert_ne!(priv_pte, shared_pte);
        eqs!((priv_pte >> 2) & 0x7 => 0);
        eqs!((shared_pte >> 2) & 0x7 => 2);
        /* Tier 3 GPU+FW cached page_list and ASID-scoped tpc_buf PTEs use attr index 0. */
        eqs!((uat::PTE_GPU_FW_CACHED_RW >> 2) & 0x7 => 0);
        eqs!((uat::PTE_GPU_FW_USER_RW >> 2) & 0x7 => 0);
        eqs!(uat::PTE_GPU_FW_USER_RW & uat::PTE_NG => uat::PTE_NG);
        eqs!(uat::PTE_GPU_FW_CACHED_RW & uat::PTE_NG => 0);
    }

    #[test]
    fn test_tier3_hw_barriers_layout_and_waits() {
        let base = v27_2_rt::TIER3_EXT_BARRIER_BASE;
        let max_n = v27_2_rt::TIER3_MAX_EXT_BARRIERS;
        let rec_sz = v27_2_render::OWN_BARRIER_SIZE;
        eqs!(base => 0xd80, max_n => 5, rec_sz => 0x40);
        checks!(
            base >= v27_2_abi::COMPUTE_G14G.command_buffer_bytes(),
            base >= v27_2_abi::COMPUTE_G14X.command_buffer_bytes(),
            base >= v27_2_abi::RENDER_G14G.vertex.bytes,
            base >= v27_2_abi::RENDER_G14G.fragment.bytes,
            base >= v27_2_abi::RENDER_G14X.vertex.bytes,
            base >= v27_2_abi::RENDER_G14X.fragment.bytes,
            base + max_n * rec_sz <= v27_2_render::INITBUF_AT,
            v27_2_render::INITBUF_AT + 0x40 <= v27_2_render::OWN_BARRIER_AT,
            v27_2_render::OWN_BARRIER_AT + rec_sz <= v27_2_render::FS_BARRIER_AT,
            v27_2_render::FS_BARRIER_AT + rec_sz <= v27_2_abi::COMMAND_STRIDE,
            // Max FS queue push count: up to max_n external barriers + optional FS_BARRIER_AT
            // + OWN_BARRIER_AT + fs_cmd_va.
            (max_n + 3) as u32 <= v27_2_rt::QUEUE_CAPACITY
        );

        let mut short = [0u8; v27_2_render::OWN_BARRIER_SIZE - 1];
        checks!(v27_2_render::encode_barrier(&mut short, 0x1000, 0x200, 3, 0x400).is_err());

        let mut rec = [0u8; v27_2_render::OWN_BARRIER_SIZE];
        let stamp_va = 0xffff_fc00_1234_5600u64;
        checks!(v27_2_render::encode_barrier(&mut rec, stamp_va, 0x500, 4, 0x900).is_ok());
        let rd32 = |off: usize| u32::from_le_bytes([rec[off], rec[off + 1], rec[off + 2], rec[off + 3]]);
        let rd64 = |off: usize| {
            u64::from_le_bytes([
                rec[off], rec[off + 1], rec[off + 2], rec[off + 3],
                rec[off + 4], rec[off + 5], rec[off + 6], rec[off + 7],
            ])
        };
        eqs!(
            rd32(0x00) => 4,
            rd64(0x04) => stamp_va,
            rd64(0x0c) => stamp_va,
            rd32(0x14) => 0x500,
            rd32(0x20) => 4,
            rd32(0x24) => 0x900
        );
        checks!(rec[0x18..0x20].iter().all(|&b| b == 0));
        checks!(rec[0x28..0x40].iter().all(|&b| b == 0));

        let gen = v27_2_rt::TIER3_SOURCE_GEN_TAG | 7;
        let mk = |qid: u32, ts: u64, render: bool, vm: u32, g: u64, has_host_ts: bool| {
            fence::FwSource { qid, ts, render, vm, gen: g, has_host_ts }
        };
        let mut waits = v27_2_rt::Tier3HwWaits::new(gen);
        checks!(waits.is_empty());
        // Reject wrong vm, wrong gen, untagged gen, internal TA slot, render mismatch, ts == 0,
        // and FS_EVENT_SLOT when allow_render_wait is false.
        checks!(
            !waits.merge_source(mk(0, 2, false, 99, gen, false), 42, false, true),
            !waits.merge_source(mk(0, 2, false, 42, gen + 1, false), 42, false, true),
            !waits.merge_source(mk(0, 2, false, 42, 7, false), 42, false, true),
            !waits.merge_source(mk(v27_2_rt::TA_EVENT_SLOT, 2, false, 42, gen, false), 42, false, true),
            !waits.merge_source(mk(v27_2_rt::FS_EVENT_SLOT, 2, false, 42, gen, false), 42, false, true),
            !waits.merge_source(mk(v27_2_rt::FS_EVENT_SLOT, 2, true, 42, gen, false), 42, false, false),
            !waits.merge_source(mk(0, 2, true, 42, gen, false), 42, false, true),
            !waits.merge_source(mk(0, 0, false, 42, gen, false), 42, false, true),
            !waits.merge_source(mk(0, 2, false, 42, gen, true), 42, false, true)
        );
        checks!(waits.is_empty());
        // allow_render_wait = false still admits COMP_EVENT_SLOTS while rejecting FS_EVENT_SLOT.
        let mut comp_only = v27_2_rt::Tier3HwWaits::new(gen);
        checks!(
            comp_only.merge_source(mk(v27_2_rt::COMP_EVENT_SLOTS[0], 2, false, 42, gen, false), 42, false, false),
            comp_only.merge_source(mk(v27_2_rt::COMP_EVENT_SLOTS[1], 3, false, 42, gen, false), 42, false, false),
            !comp_only.merge_source(mk(v27_2_rt::FS_EVENT_SLOT, 4, true, 42, gen, false), 42, false, false)
        );
        eqs!(comp_only.len() => 2);
        // Allow host_ts producer when consumer declares no_query_access.
        checks!(waits.merge_source(mk(0, 3, false, 42, gen, true), 42, true, true));
        // Deduplicate same slot keeping max stamp.
        checks!(
            waits.merge_source(mk(0, 2, false, 42, gen, false), 42, false, false),
            waits.merge_source(mk(0, 9, false, 42, gen, false), 42, false, false)
        );
        eqs!(waits.len() => 1, waits.as_slice()[0].stamp => 9);
        // Fill the remaining 4 public Tier 3 slots (comp 1..3 + render FS) with allow_render_wait = true.
        checks!(
            waits.merge_source(mk(v27_2_rt::COMP_EVENT_SLOTS[1], 4, false, 42, gen, false), 42, false, true),
            waits.merge_source(mk(v27_2_rt::COMP_EVENT_SLOTS[2], 5, false, 42, gen, false), 42, false, true),
            waits.merge_source(mk(v27_2_rt::COMP_EVENT_SLOTS[3], 6, false, 42, gen, false), 42, false, true),
            waits.merge_source(mk(v27_2_rt::FS_EVENT_SLOT, 7, true, 42, gen, false), 42, false, true)
        );
        eqs!(waits.len() => 5);
        // Duplicate on full set still merges cleanly.
        checks!(waits.merge_source(mk(v27_2_rt::FS_EVENT_SLOT, 11, true, 42, gen, false), 42, false, true));
        eqs!(waits.as_slice()[4].stamp => 11);

        // filter_tier3_hw_waits skips self slot and already-retired stamps.
        let (kept, n_kept) = v27_2_rt::filter_tier3_hw_waits(
            waits.as_slice(),
            v27_2_rt::COMP_EVENT_SLOTS[0],
            |ev, st| ev == v27_2_rt::COMP_EVENT_SLOTS[1] && st <= 4,
        );
        eqs!(n_kept => 3);
        eqs!(
            kept[0] => v27_2_rt::Tier3HwWait { event_slot: v27_2_rt::COMP_EVENT_SLOTS[2], stamp: 5 },
            kept[1] => v27_2_rt::Tier3HwWait { event_slot: v27_2_rt::COMP_EVENT_SLOTS[3], stamp: 6 },
            kept[2] => v27_2_rt::Tier3HwWait { event_slot: v27_2_rt::FS_EVENT_SLOT, stamp: 11 }
        );

        // push_commands ordinal tracking with multiple prepended barriers and ring wrap-around.
        let cap = v27_2_rt::QUEUE_CAPACITY;
        let (h1, ord1) = ok!(v27_2_rt::tier3_push_advance(cap, 10, 0, 100, 4));
        eqs!(h1 => 14, ord1 => 104);
        let (h2, ord2) = ok!(v27_2_rt::tier3_push_advance(cap, cap - 2, 10, 500, 5));
        eqs!(h2 => 3, ord2 => 505);
        eqs!(v27_2_rt::tier3_push_advance(cap, 5, 6, 505, 1) => Err(EBUSY));
        eqs!(ok!(v27_2_rt::tier3_push_advance(cap, 5, 6, 505, 0)) => (5, 505));

        // Aborted stamp detection (`retired < stamp <= settled_unfinished`) vs normal retirement.
        use kernel::dma_fence::{Fence, RawDmaFence};
        let slot_a = ok!(KBox::pin_init(
            fence::StampSlot::new_with_base(v27_2_rt::COMP_EVENT_SLOTS[0], 0, core::ptr::null_mut()),
            GFP_KERNEL,
        ));
        let slot_b = ok!(KBox::pin_init(
            fence::StampSlot::new_with_base(v27_2_rt::COMP_EVENT_SLOTS[1], 0, core::ptr::null_mut()),
            GFP_KERNEL,
        ));
        let (fa1, st_a1) = ok!(slot_a.push(true));
        let (fa2, st_a2) = ok!(slot_a.push(true));
        checks!(
            !v27_2_rt::tier3_stamp_aborted(&slot_a, st_a1),
            !v27_2_rt::tier3_stamp_aborted(&slot_a, st_a2)
        );
        // Retire st_a1 normally, then abort st_a2: only st_a2 is reported aborted.
        slot_a.retire_hardirq(st_a1, 0);
        slot_a.abort_all(EIO);
        checks!(
            !v27_2_rt::tier3_stamp_aborted(&slot_a, st_a1),
            v27_2_rt::tier3_stamp_aborted(&slot_a, st_a2),
            shim::fence_is_signaled(fa1.raw()),
            shim::fence_is_signaled(fa2.raw()),
            shim::fence_error(fa2.raw()) < 0
        );
        // A fresh post-abort stamp on slot_a is not treated as aborted.
        let (fa3, st_a3) = ok!(slot_a.push(true));
        fence::export_source(
            &fa3,
            fence::FwSource {
                qid: v27_2_rt::COMP_EVENT_SLOTS[0],
                ts: st_a3,
                render: false,
                vm: 42,
                gen: gen + 1,
                has_host_ts: false,
            },
        );
        checks!(!v27_2_rt::tier3_stamp_aborted(&slot_a, st_a3));

        // Cross-queue OutFence composition: consumer fence on slot_b must stay unsignaled
        // until adopted external producer fence on slot_a finishes its cursor-gated retire,
        // while same-slot waits deduplicate to a single fence.
        let (fb1, st_b1) = ok!(slot_b.push(true));
        fence::export_source(
            &fb1,
            fence::FwSource {
                qid: v27_2_rt::COMP_EVENT_SLOTS[1],
                ts: st_b1,
                render: false,
                vm: 42,
                gen: gen + 1,
                has_host_ts: false,
            },
        );
        let mut adopted = v27_2_rt::Tier3HwWaits::new(gen + 1);
        let mut ext_fences: [Option<Fence>; v27_2_rt::TIER3_MAX_EXT_BARRIERS] =
            [const { None }; v27_2_rt::TIER3_MAX_EXT_BARRIERS];
        checks!(adopted.adopt_fence_with_fences(&fa3, 42, false, true, Some(&mut ext_fences)));
        eqs!(adopted.len() => 1);
        checks!(ext_fences[0].is_some());

        let (merged, n_merged) =
            queue::Queue::tier3_merge_out_fences(&[&Some(fb1.clone())], &ext_fences, None);
        eqs!(n_merged => 2);
        checks!(merged[0].is_some(), merged[1].is_some());
        if let (Some(m0), Some(m1)) = (&merged[0], &merged[1]) {
            let out_b = ok!(shim::OutFence::new()).arm(&[m0.raw(), m1.raw()], None);
            // Consumer finishes before producer: transitive OutFence must remain unsignaled.
            slot_b.retire_hardirq(st_b1, 0);
            checks!(
                shim::fence_is_signaled(fb1.raw()),
                !shim::fence_is_signaled(out_b.raw())
            );
            // Same-slot later stamp deduplicates away the earlier stamp even when
            // dma_fence seqnos are inverted relative to stamp order (prepare before lock).
            let mut prep_lo = ok!(slot_a.prepare_with_flags(true, GFP_KERNEL));
            let mut prep_hi = ok!(slot_a.prepare_with_flags(true, GFP_KERNEL));
            let (fa_early, st_early) =
                ok!(slot_a.push_full(&mut prep_hi, None, fence::FwTimes::None));
            fence::export_source(
                &fa_early,
                fence::FwSource {
                    qid: v27_2_rt::COMP_EVENT_SLOTS[0],
                    ts: st_early,
                    render: false,
                    vm: 42,
                    gen: gen + 1,
                    has_host_ts: false,
                },
            );
            let (fa_late, st_late) =
                ok!(slot_a.push_full(&mut prep_lo, None, fence::FwTimes::None));
            fence::export_source(
                &fa_late,
                fence::FwSource {
                    qid: v27_2_rt::COMP_EVENT_SLOTS[0],
                    ts: st_late,
                    render: false,
                    vm: 42,
                    gen: gen + 1,
                    has_host_ts: false,
                },
            );
            checks!(st_late > st_early);
            let (same_merged, n_same) = queue::Queue::tier3_merge_out_fences(
                &[&Some(fa_early.clone())],
                &[Some(fa_late.clone())],
                None,
            );
            eqs!(n_same => 1);
            checks!(same_merged[0].is_some());
            // Retiring only st_early must leave the merged fence (st_late) unsignaled.
            slot_a.retire_hardirq(st_early, 0);
            checks!(
                shim::fence_is_signaled(fa_early.raw()),
                shim::fence_is_signaled(fa3.raw()),
                shim::fence_is_signaled(out_b.raw()),
                !shim::fence_is_signaled(same_merged[0].as_ref().map_or(core::ptr::null_mut(), |f| f.raw()))
            );
            // Retiring st_late signals the merged fence cleanly.
            slot_a.retire_hardirq(st_late, 0);
            checks!(
                shim::fence_is_signaled(fa_late.raw()),
                shim::fence_is_signaled(same_merged[0].as_ref().map_or(core::ptr::null_mut(), |f| f.raw()))
            );
        }
    }
}
