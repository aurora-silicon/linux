// SPDX-License-Identifier: GPL-2.0-only

//! KUnit tests: Ray tracing, ray queries, and RT register/SCS tables.

#[kernel::macros::kunit_tests(aurora_gpu_rt)]
mod suite {
    use super::super::helpers::*;
    use crate::*;
    use fw::CachedFamily;
    use kernel::init::InPlaceInit;
    use kernel::prelude::*;
    use kernel::uapi;

    #[allow(dead_code)]
    fn fw_src(
        qid: u32, ts: u64, render: bool, vm: u32, gen: u64, has_host_ts: bool,
    ) -> fence::FwSource {
        fence::FwSource { qid, ts, render, vm, gen, has_host_ts }
    }

    #[test] fn test_backlog_worker_rt_unbound() {
        let (cpus, policy, prio, online) = ok!(shim::backlog_selftest());
        eqs!(cpus => online, policy => 1, prio => 1); // SCHED_FIFO == 1
        checks!(cpus >= 1);
    }

    #[test]
    fn test_classic_uma_seed_pinned() {
        use vm::{classic_uma_seed_qword as q, COMPUTE_LIST_BYTES as LB};
        const GVA: u64 = 0x70_0400_0000;
        const SB: usize = 0x2_0000;
        let state = ok!(shim::PinnedPages::new_mapped(core::ptr::null_mut(), SB));
        let list = ok!(shim::PinnedPages::new_mapped(core::ptr::null_mut(), LB));
        checks!(vm::Vm::seed_uma_pool(&state, &list, GVA, rt::classic::BASE_SEEDS).is_ok());
        let (sp, lp) = (ok!(state.cpu()), ok!(list.cpu()));
        // SAFETY: both objects are mapped whole at `sp` and `lp` while they live.
        let qw = |p: *mut u8, i: usize| unsafe {
            core::ptr::read_volatile(p.add(i * 8).cast::<u64>())
        };
        for i in [0, 1, 8191, 8192, SB / 8 - 1] { eqs!(qw(sp, i) => q(false, i, GVA)); }
        for i in [0, 1, 8, 15 * 8, 16 * 8, LB / 8 - 1] { eqs!(qw(lp, i) => q(true, i, GVA)); }
    }

    #[test]
    fn test_rt_gen1_scratch_matches_stock() {
        for (layout, pages, size, window, stack) in [
            (0x0028_0000_6000_0070u64, 791u16, 0x40317u64, 0x160_0000u64, 0x70u64),
            (0x0058_0000_6001_0070, 827, 0x4033b, 0x160_0000, 0x70),
            (0x0130_0000_6001_0070, 989, 0x403dd, 0x160_0000, 0x70),
            ((1 << 32) | (1 << 24) | 8, 90, 0x1005a, 0x101_0000, 8),
        ] {
            let s = ok!(rt::Gen1Scratch::new(layout));
            checks!(s.enabled());
            eqs!(s.pages() => pages, s.size_word() => size, s.window_word() => window,
                 s.stack_word() => stack, s.tail_word(rt::G17P_TAIL) => 8);
        }
        let n = ok!(rt::Gen1Scratch::new(0x6000_0070));
        checks!(!n.enabled(), rt::Gen1Scratch::new(0xffff_ffff_ffff_ffff).is_err());
        eqs!(n.size_word() => 0, n.window_word() => 0xff_0000,
             n.stack_word() => 8, n.tail_word(8) => 0);
    }

    #[test]
    fn test_rt_g17p_compute_blocks_match_stock() {
        for (cores, pages, want) in [
            (5, 0, Ok(21)), (16, 0, Ok(48)), (20, 791, Ok(60 + 63)), (5, 791, Ok(21 + 16)),
            (400, 0, Err(E2BIG)), (0, 0, Err(EINVAL)), (5, 989, Ok(41)), (6, 989, Ok(45)),
        ] { assert_eq!(rt::g17p_compute_blocks(cores, pages), want); }
    }

    #[test]
    fn test_rt_tables_and_ray_rules() {
        let q = mesa_ray_query(0x0130_0000_6001_0070, 0x10_0040_0000);
        let (c, none) = (ok!(rt::ComputeRay::new(&q, rt::Tier::G17p)), rt::ComputeRay::default());
        checks!(c.traces() && c.scratch(), !none.traces() && none.tables.gen1_words() == [0; 6]);
        eqs!(
            c.tables.gen1_words() => [
                0x10_0040_0080, 0xc000_3800, 0x6f_0000_0000,
                0x3feff, 0x100_1002_0000, 0x160_0000_0000,
            ],
            rt::ComputeRay::new(&q, rt::Tier::None).err() => Some(EOPNOTSUPP),
        );
        let edits: [&dyn Fn(&mut uapi::drm_aurora_ray_query); 8] = [
            &|b| b.intersection_pool += 0x1000, &|b| b.intersection_count = 0,
            &|b| b.intersection_count = 128, &|b| b.intersection_default_control = 0,
            &|b| b.pad = 1, &|b| b.auxiliary = 8, &|b| b.auxiliary = 4,
            &|b| { b.intersection_pool = 0; b.intersection_pool_bytes = 0; },
        ];
        for edit in edits {
            let mut b = q; edit(&mut b);
            assert_eq!(rt::ComputeRay::new(&b, rt::Tier::G17p).err(), Some(EINVAL));
        }
        let (mut aux, mut lone, zero) = (q, q, uapi::drm_aurora_ray_query::default());
        aux.auxiliary = 32; lone.scs_layout = 0;
        for tier in [rt::Tier::G17p, rt::Tier::Classic] {
            let stage = ok!(rt::StageRay::new(&q, tier));
            checks!(stage.enabled(), rt::StageRay::new(&aux, tier).is_ok(),
                    !ok!(rt::StageRay::new(&zero, tier)).enabled());
            eqs!(stage.pool_pages => 0,
                 rt::StageRay::new(&lone, tier).err() => Some(EINVAL));
        }
    }

    #[test]
    fn test_g17p_compute_ray_words_and_kick() {
        let mut d = [0u8; 0x1000];
        let mut args = cmd::SksmComputeArgs {
            preempt_gva: 0x70_0410_0000, operand_gva: 0x70_0412_0000, usage_gva: 0x70_0411_0000,
            free_list_slot: 1, qid: 1, num_clusters: 1, ..compute_args()
        };
        cmd::encode_sksm_compute_g17p(&mut d, &args);
        let plain = desc_regs_at(&d, 0x40, 0x748);
        eqs!(compute_checkpoints(&d) => [39, 40, 40, 41], plain.len() => 41);
        checks!(plain.iter().all(|&(r, _)| r != 0x017d9));
        args.ray = ok!(rt::ComputeRay::new(
            &mesa_ray_query(0x0130_0000_6001_0070, 0x10_0040_0000), rt::Tier::G17p));
        cmd::encode_sksm_compute_g17p(&mut d, &args);
        let rq = desc_regs_at(&d, 0x40, 0x748);
        eqs!(compute_checkpoints(&d) => [40, 41, 41, 42], rq.len() => 42,
             rq.first().copied() => Some((0x017d9, 1)));
        check_rt_regs(&rq, &[
            (0x1a089, 0x10_0040_0080), (0x1a091, 0xc000_3800), (0x1a059, 0x6f_0000_0000),
            (0x1a061, 0x3feff), (0x1a0b9, 0x100_1002_0000), (0x1a0c1, 0x160_0000_0000),
            (0x101d1, 0x403dd), (0x0d479, 8), (0x1a0e9, 0x70), (0x1a141, 0),
            (0x107a1, 0x160_0000),
        ]);
        let mut aux_args = args;
        aux_args.ray.auxiliary = 0x1234_5678;
        cmd::encode_sksm_compute_g17p(&mut d, &aux_args);
        assert_eq!(rt_reg(&desc_regs_at(&d, 0x40, 0x748), 0x0d479), Some(0x1234_5678));
        checks!(rq.iter().skip(1).zip(plain.iter()).all(|(&(a, _), &(b, _))| a == b));
        let mut ke = [0u8; 0x200];
        for scs in [false, true] {
            cmd::encode_sksm_kick_entry(
                &mut ke, 33, 2, 1, 0, true, &[], fw_va(0x10_0000), 0x70_0404_0000,
                fw_va(0x20_0000), 32, 6, false, false, false, scs,
            );
            let s = u64::from(scs);
            eqs!(rd64(&ke, 0) >> 61 & 1 => s, rd64(&ke, 0x150) >> 43 => 39 + s);
        }
    }

    #[test]
    fn test_rt_gen2_scratch_matches_stock() {
        for (layout, pages, size, window, stack, driver) in [
            (0x0080_0000_2801_00e8u64, 0x2d8u16, 0x302d8u64, 0x128_0000u64, 0xe8u64, 0x12d_4000u64),
            ((1 << 32) | (1 << 24) | 8, 0x6a, 0x1006a, 0x101_0000, 8, 0x6_8800),
            (0x0102_0008, 0x6a, 0x1006a, 0x101_0000, 8, 0x306_8800),
            (0x0130_0000_6001_0070, 0x3f3, 0x403f3, 0x160_0000, 0x70, 0x13e_c000),
            (0x6000_0070, 0x309, 0x40309, 0x160_0000, 0x70, 0x30_8000),
            (0x0001_0101_0400, 0xaa, 0x100aa, 0x101_0000, 0x400, 0x10a_8000),
        ] {
            let s = ok!(rt::Gen2Scratch::new(layout));
            checks!(s.enabled());
            eqs!(s.pages() => pages, s.size_word() => size, s.window_word() => window,
                 s.stack_word() => stack, s.driver_word() => driver);
        }
        let n = ok!(rt::Gen2Scratch::new(0x0001_0000_00ff_ffff));
        checks!(!n.enabled());
        eqs!(n.pages() => 0, n.size_word() => 0, n.window_word() => 0xff_0000,
             n.stack_word() => 8, n.driver_word() => 0,
             rt::Gen2Scratch::new(0x0100_ffff).err() => Some(EINVAL),
             rt::Gen2Scratch::new(0xffff_ff00_0000).err() => Some(EINVAL));
    }

    #[test]
    fn test_rt_m5_compute_ray_rules() {
        let mut q = mesa_ray_query(0x0080_0000_2801_00e8, 0x10_0040_0000);
        q.auxiliary = 16;
        let c = ok!(rt::ComputeRay::new(&q, rt::Tier::M5));
        checks!(c.traces() && c.scratch() && !c.gen1.enabled());
        eqs!((c.gen2.pages(), c.auxiliary) => (0x2d8, 16),
             c.tables.m5_words() => [
                 0x8_0010_0040_0080, 0xc000_3800, 0x10_0040_0000,
                 1, 0x100_1002_0000, 0x160_0000_0000,
             ]);
        let edit = |f: &dyn Fn(&mut uapi::drm_aurora_ray_query)| {
            let mut b = q; f(&mut b); rt::ComputeRay::new(&b, rt::Tier::M5)
        };
        checks!(edit(&|b| b.auxiliary = 0x1000).is_ok());
        eqs!(edit(&|b| b.pad = 1).err() => Some(EINVAL),
             edit(&|b| b.scs_layout = 0x0100_ffff).err() => Some(EINVAL),
             edit(&|b| b.scs_layout = 0).err() => Some(EINVAL),
             edit(&|b| b.intersection_count = 0).err() => Some(EINVAL));
        let tables = ok!(edit(&|b| { b.scs_layout = 0; b.auxiliary = 0; }));
        let lone = ok!(edit(&|b| {
            b.intersection_pool = 0; b.intersection_pool_bytes = 0; b.intersection_first = 0;
            b.intersection_count = 0; b.intersection_default_program = 0;
            b.intersection_default_control = 0;
        }));
        checks!(tables.traces() && !tables.scratch(), lone.scratch() && !lone.tables.enabled());
        assert_eq!(lone.tables.m5_words(), [0; 6]);
        let mut tiers = [0; 2];
        for s in crate::chip::CHIPS.iter().filter(|s| s.is_m5_family()) {
            let gen1 = s.is_g17p_silicon();
            let want = if gen1 { rt::Tier::Gen1Resources } else { rt::Tier::M5 };
            let render = gen1 || s.chip_id == 0x8142;
            eqs!(ring::rt_tier(s) => want, ring::render_ray(s) => render);
            tiers[usize::from(gen1)] += 1;
        }
        assert_eq!(tiers, [6, 1]);
    }

    /// A render stage of M5 gets the values that a dispatch writes for the same query, and
    /// without a query those of the Gen1 model, which every render wrote before.
    #[test]
    fn test_rt_m5_render_stage_words() {
        let mut q = mesa_ray_query(0x0080_0000_2801_00e8, 0x10_0040_0000);
        q.auxiliary = 16;
        let c = ok!(rt::ComputeRay::new(&q, rt::Tier::M5));
        let s = ok!(rt::StageRay::new(&q, rt::Tier::M5));
        let w = s.words(false);
        checks!(s.enabled() && s.scratch() && w.scs && !s.scratch.enabled());
        eqs!(w.ift => c.tables.m5_words(), s.pool_pages => 0x2d8 + 16,
             (w.size, w.auxiliary, w.stack) => (0x302d8, 16, 0xe8),
             (w.driver, w.window) => (0x12d_4000, 0x128_0000));
        let none = rt::StageRay::default();
        let (m5, gen1) = (none.words(false), none.words(true));
        checks!(!none.scratch() && !m5.scs && !gen1.scs);
        eqs!(m5.ift => gen1.ift, m5.size => gen1.size, m5.auxiliary => gen1.auxiliary,
             m5.stack => gen1.stack, m5.driver => gen1.driver, m5.window => gen1.window);
        let edit = |f: &dyn Fn(&mut uapi::drm_aurora_ray_query)| {
            let mut b = q; f(&mut b); rt::StageRay::new(&b, rt::Tier::M5)
        };
        eqs!(ok!(edit(&|b| b.auxiliary = 0)).pool_pages => 0x2d8 + 8,
             edit(&|b| b.pad = 1).err() => Some(EINVAL),
             edit(&|b| b.scs_layout = 0).err() => Some(EINVAL),
             edit(&|b| b.intersection_count = 0).err() => Some(EINVAL),
             edit(&|b| b.auxiliary = 32).is_ok() => true,
             edit(&|b| b.auxiliary = 7).err() => Some(EINVAL),
             edit(&|b| b.auxiliary = 33).err() => Some(EINVAL));
    }

    /// The render encoder puts these words into the stage's own registers, between the brackets
    /// 0x17e1 and 0x17d9. The fragment stage's closing one is right before 0x01731, the last
    /// write of the list's first part; no other register moves, and the other stage does not change.
    #[test]
    fn test_m5_render_ray_words_and_order() {
        const TA_TBL: [u32; 6] = [0x1a099, 0x1a0a1, 0x1a069, 0x1a071, 0x1a0c9, 0x1a0d1];
        const FS_TBL: [u32; 6] = [0x1a0a9, 0x1a0b1, 0x1a079, 0x1a081, 0x1a0d9, 0x1a0e1];
        let pkt = uapi::drm_aurora_pkt_render {
            vdm_ctrl_stream_base: 0x5a_fd00_0000, isp_scissor_base: 0x5a_fe00_0000,
            width_px: 256, height_px: 256, layers: 1, samples: 1, sample_size_bytes: 4,
            utile_width_px: 32, utile_height_px: 32, ..Default::default()
        };
        let mut q = mesa_ray_query(0x0080_0000_2801_00e8, 0x10_0040_0000);
        q.auxiliary = 16;
        let (stage, none) = (ok!(rt::StageRay::new(&q, rt::Tier::M5)), rt::StageRay::default());
        let base = cmd::SksmRenderArgs { j813: true, ..render_args(&pkt) };
        let (mut ta, mut fs) = (kbuf!(template::TA_BYTES), kbuf!(template::FRAGMENT_BYTES));
        cmd::encode_sksm_render_m5(&mut ta, &mut fs, &base);
        let (ta_plain, fs_plain) = (desc_regs_at(&ta, 0x60, 0x768), desc_regs_at(&fs, 0xa0, 0x7a8));
        for (vertex, fragment) in [(true, true), (true, false), (false, true)] {
            let ray = [if vertex { stage } else { none }, if fragment { stage } else { none }];
            cmd::encode_sksm_render_m5(&mut ta, &mut fs, &cmd::SksmRenderArgs { ray, ..base });
            let ta_rq = desc_regs_at(&ta, 0x60, 0x768);
            let fs_rq = desc_regs_at(&fs, 0xa0, 0x7a8);
            let at = |regs: &KVec<(u32, u64)>, r: u32| regs.iter().position(|&(x, _)| x == r);
            for (rq, plain, on, open, close) in [
                (&ta_rq, &ta_plain, vertex, 0, 0x1740), (&fs_rq, &fs_plain, fragment, 1, 0x1731),
            ] {
                let edge = ok!(at(rq, close));
                eqs!(at(rq, 0x17e1) => on.then_some(open), at(rq, 0x17d9) => on.then_some(edge - 1),
                     rq.len() => plain.len() + 2 * usize::from(on));
                checks!(rq.iter().map(|r| r.0).filter(|r| !matches!(r, 0x17e1 | 0x17d9))
                            .eq(plain.iter().map(|r| r.0)),
                        on || rq.iter().eq(plain.iter()));
            }
            eqs!(at(&fs_rq, 0x1731).map(|i| i + 1) => Some(usize::from(rd16(&fs, 0x80))));
            if vertex {
                check_rt_tbl(&ta_rq, TA_TBL, stage.tables.m5_words());
                check_rt_regs(&ta_rq, &[
                    (0x101c9, 0x302d8), (0x0d471, 16), (0x1a0f1, 0xe8), (0x1a149, 0x12d_4000),
                    (0x10799, 0x128_0000), (0x17e1, 1), (0x17d9, 1),
                ]);
            }
            if fragment {
                check_rt_tbl(&fs_rq, FS_TBL, stage.tables.m5_words());
                check_rt_regs(&fs_rq, &[
                    (0x101c1, 0x302d8), (0x0d469, 16), (0x1a0f9, 0xe8), (0x1a151, 0x12d_4000),
                    (0x10791, 0x2000_0128_0200), (0x17e1, 1), (0x17d9, 1),
                ]);
            }
        }
    }

    #[test]
    fn test_m5_compute_ray_words_and_kick() {
        let mut d = [0u8; 0x1000];
        let mut q = mesa_ray_query(0x0080_0000_2801_00e8, 0x10_0040_0000);
        q.auxiliary = 16;
        let ray = ok!(rt::ComputeRay::new(&q, rt::Tier::M5));
        for matrix_ops in [false, true] {
            let m = u16::from(matrix_ops);
            let mut args = cmd::SksmComputeArgs { matrix_ops, ..compute_args() };
            cmd::encode_sksm_compute_m5(&mut d, &args);
            let plain = desc_regs_at(&d, 0x40, 0x748);
            assert_eq!(compute_checkpoints(&d), [37 + 2 * m, 39 + 2 * m, 39 + 2 * m, 40 + 2 * m]);
            check_rt_regs(&plain, &[
                (0x1a089, 0), (0x101d1, 0), (0x0d479, 0), (0x1a0e9, 8), (0x1a141, 0),
                (0x107a1, 0xff_0000 | (u64::from(m) << 25)),
            ]);
            checks!(plain.iter().all(|&(r, _)| r != 0x17e1 && r != 0x17d9));
            args.ray = ray;
            cmd::encode_sksm_compute_m5(&mut d, &args);
            let rq = desc_regs_at(&d, 0x40, 0x748);
            let at = |r: u32| rq.iter().position(|&(x, _)| x == r);
            let last = ok!(at(0x10099));
            eqs!(compute_checkpoints(&d) => [39 + 2 * m, 41 + 2 * m, 41 + 2 * m, 42 + 2 * m],
                 rq.len() => plain.len() + 2, rq.first().copied() => Some((0x17e1, 1)),
                 at(0x17d9) => Some(last - 1 - usize::from(matrix_ops)));
            if matrix_ops {
                eqs!(rq.get(1).copied() => Some((0x17f1, 1)), at(0x17e9) => Some(last - 1));
            }
            check_rt_regs(&rq, &[
                (0x17d9, 1), (0x1a089, 0x8_0010_0040_0080), (0x1a091, 0xc000_3800),
                (0x1a059, 0x10_0040_0000), (0x1a061, 1), (0x1a0b9, 0x100_1002_0000),
                (0x1a0c1, 0x160_0000_0000), (0x101d1, 0x302d8), (0x0d479, 16), (0x1a0e9, 0xe8),
                (0x1a141, 0x12d_4000), (0x107a1, 0x128_0000 | (u64::from(m) << 25)),
            ]);
            let mut rest = rq.iter().filter(|&&(r, _)| r != 0x17e1 && r != 0x17d9);
            checks!(plain.iter().all(|&(a, _)| rest.next().map(|&(b, _)| b) == Some(a)));
            let mut ke = [0u8; 0x200];
            for scs in [false, true] {
                cmd::encode_sksm_kick_entry(
                    &mut ke, 32, 2, 1, 0, true, &[], fw_va(0x10_0000), 0x70_0404_0000,
                    fw_va(0x20_0000), 32, 6, true, false, matrix_ops, scs,
                );
                let (h, s, mu) = (rd64(&ke, 0), u64::from(scs), u64::from(matrix_ops));
                eqs!(h >> 61 & 1 => s, h >> 63 => mu, rd64(&ke, 0x150) >> 43 => 37 + 2 * (s + mu));
            }
        }
    }

    #[test]
    fn test_m5_compute_scs_plan_matches_stock() {
        let policy = ok!(j714s_policy());
        let p16 = ok!(resources::M5Policy::new(&chip::M5_J714, &[0xff, 0xff], 10));
        let mesa = ok!(rt::Gen2Scratch::new(0x0080_0000_2801_00e8)).pages();
        let fix = ok!(rt::Gen2Scratch::new((1 << 32) | (1 << 24) | 8)).pages();
        let (p0, p1) = ([0, 0, 0, 0, 0, 64], [2048, 0, 0, 0, 0, 1024]);
        let p2 = [0, 0, 0, 0, 32768, 1024];
        #[allow(clippy::type_complexity)]
        let cases: [(bool, [u32; 6], u8, u16, u32, u64, u64, usize, u64, u32); 16] = [
            (false, p0, 2, 0, 0, 0x180_0000, 0x380_0000, 14, 0x54b, 0xf5),
            (false, p0, 2, mesa, 0, 0x540_0000, 0x740_0000, 29, 0x54b, 0xf5),
            (false, p0, 2, mesa, 16, 0x540_0000, 0x740_0000, 29, 0x54b, 0xf5),
            (false, p0, 2, fix, 300, 0x3c0_0000, 0x580_0000, 22, 0x54b, 0xf5),
            (false, p0, 0, mesa, 16, 0x5c0_0000, 0x7c0_0000, 31, 0x54b, 0xa3),
            (false, p0, 0, fix, 300, 0x440_0000, 0x600_0000, 24, 0x54b, 0xa3),
            (false, p1, 2, mesa, 0, 0x840_0000, 0xec0_0000, 59, 0x94b, 0x200),
            (false, p1, 2, mesa, 16, 0x880_0000, 0xec0_0000, 59, 0x94b, 0x200),
            (false, p1, 0, mesa, 16, 0x900_0000, 0xf40_0000, 61, 0x94b, 0x200),
            (false, p1, 2, fix, 300, 0x6c0_0000, 0xd00_0000, 52, 0x94b, 0x200),
            (false, p2, 2, mesa, 16, 0x5c0_0000, 0x740_0000, 29, 0x40054b, 0x102),
            (true, p0, 2, mesa, 16, 0x440_0000, 0x5c0_0000, 23, 0x54b, 0xf5),
            (true, p1, 0, mesa, 16, 0x740_0000, 0xc40_0000, 49, 0x94b, 0x200),
            (true, p2, 2, mesa, 0, 0x4c0_0000, 0x5c0_0000, 23, 0x40054b, 0x102),
            (true, p2, 2, mesa, 16, 0x4c0_0000, 0x600_0000, 24, 0x40054b, 0x102),
            (true, p2, 0, mesa, 16, 0x540_0000, 0x640_0000, 25, 0x40054b, 0xac),
        ];
        for (small, p, prio, pages, aux, min_b, ideal, blks, flags, press) in cases {
            let pol = if small { &p16 } else { &policy };
            let mut demand = pol.demand();
            ok!(demand.include_compute(resources::ComputeStorage {
                primary_bytes: p[0], secondary_bytes: p[1], linked_bytes: p[2],
                minimum_primary_bytes: p[3], threadgroup_bytes: p[4], threads: p[5],
            }));
            let pl = ok!(pol.plan(&demand, prio, pages, aux));
            eqs!(pl.minimum_bytes => min_b, pl.ideal_bytes => ideal, pl.geometry.blocks => blks,
                 pl.resource_control() => flags, pl.pressure => press);
        }
    }

    #[test]
    fn test_rt_g17p_render_blocks_match_stock() {
        for (c, cl) in [(5, 1), (6, 1), (8, 1), (10, 1), (16, 2), (20, 2)] {
            assert_eq!(rt::g17p_render_blocks(c, cl, [0, 0], 1), Ok(44));
        }
        for (c, cl, scs, d, want) in [
            (32, 4, [0, 0], 1, Ok(96)), (40, 4, [0, 0], 1, Ok(120)), (8, 4, [0, 0], 1, Ok(44)),
            (64, 8, [0, 0], 2, Ok(192)), (80, 8, [0, 0], 2, Ok(240)),
            (20, 2, [64, 64], 1, Ok(44 + 12)), (32, 4, [64, 64], 1, Ok(96 + 19)),
            (40, 4, [64, 64], 1, Ok(120 + 23)), (0, 4, [0, 0], 1, Err(EINVAL)),
            (32, 0, [0, 0], 1, Err(EINVAL)), (400, 4, [0, 0], 1, Err(E2BIG)),
            (5, 1, [989, 989], 1, Ok(84)), (6, 1, [989, 989], 1, Ok(91)),
        ] { assert_eq!(rt::g17p_render_blocks(c, cl, scs, d), want); }
    }

    #[test]
    fn test_g17p_pool_window() {
        use target::{VaArena, G17P_POOL_MAX_BYTES, G17P_POOL_WINDOW};
        let [lo, hi] = G17P_POOL_WINDOW;
        let bytes = |blocks| queue::SksmPoolLayout::g17p_with_blocks(true, 0, blocks).total as u64;
        let (pool, pg) = (bytes(91), chip::PAGE_SIZE as u64);
        eqs!((lo.start, lo.end) => (0x70_4400_0000, 0x70_6000_0000),
             (hi.start, hi.end) => (0x70_e000_0000, 0x71_0000_0000),
             pool => 0x21_0000 + 91 * 0x10_0000);
        checks!(lo.start >= 0x70_4400_0000 && lo.end <= 0x70_6000_0000,
                hi.start >= 0x70_e000_0000 && hi.end <= 0x71_0000_0000);
        let (mut a, mut b) = (VaArena::new(lo.start, lo.end), VaArena::new(hi.start, hi.end));
        for i in 0..4 { assert_eq!(a.try_alloc(pool, pg), Ok(Some(lo.start + i * pool))); }
        assert_eq!(a.try_alloc(pool, pg), Ok(None));
        checks!(a.contains(lo.start + pool) && !a.contains(lo.end),
                bytes(509) <= G17P_POOL_MAX_BYTES && bytes(510) > G17P_POOL_MAX_BYTES);
        a.free(lo.start + pool);
        let a18 = ok!(chip::CHIPS.iter().find(|c| c.chip_id == 0x8140));
        eqs!(a.try_alloc(pool, pg) => Ok(Some(lo.start + pool)), a.alloc(pool, pg) => Err(ENOMEM),
             queue::g17p_pool_fits(509) => Ok(()), queue::g17p_pool_fits(510) => Err(E2BIG),
             queue::g17p_pool_fits(rt::G17P_MAX_BLOCKS) => Err(E2BIG),
             b.try_alloc(bytes(509), pg) => Ok(Some(hi.start)),
             queue::render_scs_pages(a18, 6, 1, [0x0130_0000_6001_0070; 2]) => Ok([989, 989]));
    }

    #[test]
    fn test_rt_classic_seeds_match_stock() {
        use rt::classic::*;
        let a = Seeds { needed: 52 * 512, pool: 87 * 512 };
        let b = Seeds { needed: 90 * 512, pool: 0 };
        eqs!(MAX_SCS_SEEDS => 126 * 512, window_bytes(MAX_SCS_SEEDS) => POOL_WINDOW,
             freelist_records(BASE_SEEDS) => 16384, freelist_records(BASE_SEEDS + 512) => 0x80000,
             freelist_bytes(BASE_SEEDS) => 0x2_0000, freelist_bytes(BASE_SEEDS + 512) => 0x40_0000,
             (row_words(BASE_SEEDS), row_words(95 * 512)) => (128, 760),
             required_seeds(20, &[989, 989]) => Ok(95 * 512), 95 * 512 * SEED_BYTES => 190 << 20,
             required_seeds(18, &[989]) => Ok(52 * 512), pool_seeds(18, [989, 0]) => Ok(87 * 512),
             pool_seeds(10, [989, 0]) => Ok(56 * 512), Seeds::compute(18, 989) => Ok(a),
             Seeds::compute(18, 0) => Ok(Seeds::default()),
             required_seeds(20, &[]) => Ok(BASE_SEEDS), required_seeds(20, &[0]) => Ok(BASE_SEEDS),
             required_seeds(20, &[0xffff]) => Err(E2BIG), Seeds::compute(20, 0xffff) => Err(E2BIG),
             required_seeds(0, &[1]) => Err(EINVAL), pool_seeds(20, [1400, 0]) => Ok(72 * 512),
             Seeds::default().fold(a).fold(b) => Seeds { needed: 90 * 512, pool: 90 * 512 });
    }

    #[test]
    fn test_classic_scs_units() {
        let seeds = 95 * 512;
        let r = vm::classic_scs_ranges(0, seeds);
        let r1 = vm::classic_scs_ranges(1, rt::classic::MAX_SCS_SEEDS);
        let (pool, q) = (r[0].0, |l, i| vm::classic_uma_qword(l, i, r[0].0, seeds));
        eqs!(r[0] => (0x70_6000_0000, 190 << 20), r[1] => (0x70_6000_0000 + (190 << 20), 0x40_0000),
             r[2] => (0x70_b802_0000, 0x4000), r[3] => (0x70_b803_0000, 0x4000),
             r[4] => (0x70_b808_0000, 0x4_0000), r[5] => (0x70_b804_0000, 0x4000),
             (r1[0].0, r1[2].0) => (0x70_7000_0000, 0x70_bc02_0000),
             r1[1].0 + r1[1].1 => 0x70_8000_0000,
             (q(false, 0), q(false, 1)) => (pool, pool + 0x1000),
             q(false, seeds as usize - 1) => pool + (u64::from(seeds) - 1) * 0x1000,
             q(false, seeds as usize) => 0, (q(true, 0), q(true, 1)) => ((1 << 61) | pool, 0),
             q(true, 8 * 94) => (1 << 61) | (pool + 94 * 0x20_0000), q(true, 8 * 95) => 0);
        for i in [0, 8191, 8192, 8, 15 * 8, 16 * 8] {
            let l = i % 8 == 0 && i < 16 * 8;
            eqs!(vm::classic_uma_seed_qword(l, i, pool) => vm::classic_uma_qword(l, i, pool, 8192));
        }
        let mut d = [0xffu8; 0xa0];
        vm::encode_classic_compute_uma_manager(
            &mut d, fw_va(0x40_0000), 2, r[1].0, r[2].0, fw_va(0x40_0100), seeds,
            rt::classic::freelist_records(seeds),
        );
        check_words!(rd64, &d; 0x00 => fw_va(0x40_0000), 0x14 => r[1].0,
                     0x30 => r[2].0, 0x4c => fw_va(0x40_0100), 0x54 => 0);
        check_words!(rd32, &d; 0x08 => 2, 0x10 => 2, 0x1c => 0x80000, 0x24 => seeds, 0x2c => seeds,
                     0x40 => 4, 0x48 => 760, 0x5c => 1, 0x84 => 1, 0x94 => 2);
    }

    #[test]
    fn test_classic_compute_ray_words() {
        let mut buf = kbuf!(0x1000);
        let base = cmd::ComputeEncodeParams {
            desc_low_va: 0x70_0000_0000, desc_fw_va: fw_va(0x10_0000), cdm_base_va: 0x10_0000_4000,
            cdm_end_va: 0x10_0000_8000, usc_exec_base: 0x10_0000_0000, preempt_va: fw_va(0x20_0000),
            stamp_va: fw_va(0x30_0000), context_id: 5, stamp_val: 0x100, event_slot: 15,
            uma_slot: 1, ..Default::default()
        };
        cmd::encode_classic_compute(&mut buf, None, &base);
        let plain = desc_regs_at(&buf, 0x20, 0x728);
        eqs!(plain.len() => 25, ok!(plain.first()).0 => 0x1a510,
             rt_reg(&plain, 0x017d9) => None, *ok!(buf.get(0x940)) => 0);
        check_rt_regs(&plain, &[
            (0x1a089, 0), (0x101d1, 0), (0x0d479, 0), (0x1a0e9, 8), (0x107a1, 0xff_0000),
        ]);
        let q = mesa_ray_query(0x0130_0000_6001_0070, 0x10_0040_0000);
        let ray = ok!(rt::ComputeRay::new(&q, rt::Tier::Classic));
        cmd::encode_classic_compute(&mut buf, None, &cmd::ComputeEncodeParams { ray, ..base });
        let (v, tables) = (desc_regs_at(&buf, 0x20, 0x728), ray.tables.gen1_words());
        check_rt_tbl(&v, [0x1a089, 0x1a091, 0x1a059, 0x1a061, 0x1a0b9, 0x1a0c1], tables);
        check_rt_regs(&v, &[
            (0x101d1, 0x403dd), (0x0d479, 0x2c), (0x1a0e9, 0x70), (0x107a1, 0x160_0000),
        ]);
        eqs!(v.len() => 27, *ok!(v.first()) => (0x017e1, 1), *ok!(v.last()) => (0x017d9, 1),
             ok!(v.get(25)).0 => 0x10071, tables[0] => 0x10_0040_0080, *ok!(buf.get(0x940)) => 1);
        let (mut t, mut aux) = (q, q);
        t.scs_layout = 0; aux.auxiliary = 8;
        let pt = cmd::ComputeEncodeParams {
            ray: ok!(rt::ComputeRay::new(&t, rt::Tier::Classic)), ..base
        };
        cmd::encode_classic_compute(&mut buf, None, &pt);
        let v = desc_regs_at(&buf, 0x20, 0x728);
        eqs!((v.len(), ok!(v.first()).0) => (25, 0x1a510), *ok!(buf.get(0x940)) => 0,
             rt_reg(&v, 0x1a089) => Some(0x10_0040_0080), rt_reg(&v, 0x0d479) => Some(0),
             rt::ComputeRay::new(&aux, rt::Tier::Classic).err() => Some(EINVAL));
        for s in crate::chip::CHIPS.iter().filter(|s| s.is_classic()) {
            assert_eq!(ring::rt_tier(s), rt::Tier::Classic);
        }
    }

    #[test]
    fn test_classic_g15s_vertex_clustering() {
        let mut pkt = ring::DecodedCmd::zeroed().render;
        pkt.width_px = 1920;
        pkt.height_px = 1080;
        pkt.layers = 1;
        pkt.samples = 1;
        pkt.utile_width_px = 32;
        pkt.utile_height_px = 32;
        let geo = cmd::ClassicGeometry::new(&pkt, 0x70_2001_0000, 2, 15);
        assert!(cmd::classic_cluster_eligible(&pkt, &geo, true, 2, 1));
        assert!(cmd::classic_cluster_eligible(&pkt, &geo, true, 4, 1));
        assert!(cmd::classic_cluster_eligible(&pkt, &geo, true, 8, 1));
        assert!(!cmd::classic_cluster_eligible(&pkt, &geo, true, 2, 0));
        assert!(!cmd::classic_cluster_eligible(&pkt, &geo, true, 1, 1));
        assert!(!cmd::classic_cluster_eligible(&pkt, &geo, false, 2, 1));

        let mut pkt_16 = pkt;
        pkt_16.utile_width_px = 16;
        let geo_16 = cmd::ClassicGeometry::new(&pkt_16, 0x70_2001_0000, 2, 15);
        assert!(!cmd::classic_cluster_eligible(&pkt_16, &geo_16, true, 2, 1));
        assert!(cmd::classic_cluster_eligible(&pkt_16, &geo_16, true, 2, 2));

        let mut pkt_msaa = pkt;
        pkt_msaa.samples = 4;
        let geo_msaa = cmd::ClassicGeometry::new(&pkt_msaa, 0x70_2001_0000, 2, 15);
        assert!(!cmd::classic_cluster_eligible(&pkt_msaa, &geo_msaa, true, 2, 2));
        assert!(cmd::classic_cluster_eligible(&pkt_msaa, &geo_msaa, true, 2, 3));

        let mut pkt_few = pkt;
        pkt_few.render_flags = uapi::drm_aurora_render_flags_DRM_AURORA_RENDER_FEW_PRIMITIVES;
        assert!(!cmd::classic_cluster_eligible(&pkt_few, &geo, true, 2, 3));

        let mut pkt_nocl = pkt;
        pkt_nocl.render_flags =
            uapi::drm_aurora_render_flags_DRM_AURORA_RENDER_NO_VERTEX_CLUSTERING;
        assert!(!cmd::classic_cluster_eligible(&pkt_nocl, &geo, true, 2, 3));
        assert!(!cmd::classic_cluster_eligible(&pkt_nocl, &geo, true, 8, 3));

        let g15s = ok!(chip::lookup_by_id(0x6030));
        let g15c = ok!(chip::lookup_by_id(0x6031));
        let g15c_30 = ok!(chip::lookup_by_id(0x6034));
        let g15d = ok!(chip::lookup_by_id(0x6032));
        eqs!(
            g15s.classic_vertex_clustering_mode(-1) => 1,
            g15s.classic_vertex_clustering_mode(0) => 0,
            g15s.classic_vertex_clustering_mode(2) => 2,
            g15c.classic_vertex_clustering_mode(-1) => 0,
            g15c.classic_vertex_clustering_mode(1) => 1,
            g15c_30.classic_vertex_clustering_mode(-1) => 0,
            g15d.classic_vertex_clustering_mode(-1) => 0
        );
        assert!(cmd::classic_cluster_eligible(
            &pkt, &geo, true, 2, g15s.classic_vertex_clustering_mode(-1),
        ));
        assert!(!cmd::classic_cluster_eligible(
            &pkt, &geo, true, 4, g15c.classic_vertex_clustering_mode(-1),
        ));
        assert!(cmd::classic_cluster_eligible(
            &pkt, &geo, true, 4, g15c.classic_vertex_clustering_mode(1),
        ));

        let cl = ok!(cmd::ClassicClusterLayout::new_for(
            &geo,
            0x70_8000_0000,
            0x70_2006_0000,
            2,
            vm::PB_HEAP_BYTES as u64,
        )
        .ok_or(EINVAL));
        eqs!(
            cl.segment_control => 0x0020_0440,
            cl.segment_index => 4,
            cl.pb_pages => 0x3c,
            cl.m1 - cl.m4 => 0x1c00,
            vm::CLASSIC_CT_PTE => uat::PTE_GPU_SHARED_RW
        );
        assert!(cl.ct_bytes <= vm::CLASSIC_CT_BYTES as u64);
        assert!(cl.meta_bytes <= cmd::CLASSIC_CT_META_2C_BYTES as u64);
        // A 1080p pass needs 960 KiB. Four in flight must not depend on
        // one another just because they came from the same render pool.
        let mut ct = queue::ClassicTilemaps::new();
        assert_eq!(cl.ct_bytes, 0xf0000);
        for i in 0..4 {
            assert_eq!(ct.reserve(i, i, cl.ct_bytes), (i as u64 * cl.ct_bytes, None));
        }

        let cl4 = ok!(cmd::ClassicClusterLayout::new_for(
            &geo,
            0x70_8000_0000,
            0x70_2006_0000,
            4,
            vm::PB_HEAP_BYTES as u64,
        )
        .ok_or(EINVAL));
        eqs!(cl4.segment_control => 0x0028_0540, cl4.segment_index => 4, cl4.pb_pages => 0x5c);
        assert!(cl4.meta_bytes <= cmd::CLASSIC_CT_META_4C_BYTES as u64);

        /* Grown Classic G15 PB heaps (128 MiB / 256 MiB) must stay within 2C and 4C meta caps. */
        for blocks in [vm::PB_HEAP_TIER1_BLOCKS, vm::PB_HEAP_MAX_BLOCKS] {
            let pb_bytes = u64::from(blocks) * vm::PB_HEAP_BLOCK_BYTES as u64;
            let cl2_grown = ok!(cmd::ClassicClusterLayout::new_for(
                &geo, 0x70_8000_0000, 0x70_2006_0000, 2, pb_bytes,
            )
            .ok_or(EINVAL));
            eqs!(cl2_grown.pb_pages => 0x3c, cl2_grown.m1 - cl2_grown.m4 => 0x1c00);
            assert!(cl2_grown.ct_bytes <= vm::CLASSIC_CT_BYTES as u64);
            assert!(cl2_grown.meta_bytes <= cmd::CLASSIC_CT_META_2C_BYTES as u64);

            let cl4_grown = ok!(cmd::ClassicClusterLayout::new_for(
                &geo, 0x70_8000_0000, 0x70_2006_0000, 4, pb_bytes,
            )
            .ok_or(EINVAL));
            eqs!(cl4_grown.pb_pages => 0x5c);
            assert!(cl4_grown.meta_bytes <= cmd::CLASSIC_CT_META_4C_BYTES as u64);
        }

        let (mut w, mut q) = (kbuf!(0xca0), kbuf!(0x380));
        let (r, p) = (cmd::ClassicRenderRefs::default(), cmd::ClassicPassRefs::default());
        let none = rt::StageRay::default();
        cmd::encode_classic_ta_v26(&mut w, &mut q, true, &r, &p, &pkt, &geo, Some(&cl), 5, 0x100, &none);
        let v = desc_regs_at(&w, 0x40, 0x748);
        eqs!(
            rt_reg(&v, 0x1c041) => Some(cl.ct - cmd::COMPACT_USER_BASE),
            rt_reg(&v, 0x1c9d0) => Some(cl.ct - cmd::COMPACT_USER_BASE),
            rt_reg(&v, 0x1c948) => Some(cl.m2 - cmd::COMPACT_USER_BASE),
            rt_reg(&v, 0x1c888) => Some(cl.m3 - cmd::COMPACT_USER_BASE),
            rt_reg(&v, 0x1c890) => Some(0x0020_0440),
            rt_reg(&v, 0x1c918) => Some(4),
            rt_reg(&v, 0x16c41) => Some(cl.m4 - cmd::COMPACT_USER_BASE),
            rt_reg(&v, 0x1ca40) => Some(cl.m4 - cmd::COMPACT_USER_BASE),
            rt_reg(&v, 0x1c9a8) => Some(0x3c),
            rt_reg(&v, 0x1c920) => Some(cl.m1 - cmd::COMPACT_USER_BASE)
        );
    }

    #[test]
    fn test_classic_render_ray_words() {
        let (mut w, mut q) = (kbuf!(0xca0), kbuf!(0x380));
        let (r, p, geo) = (cmd::ClassicRenderRefs::default(), cmd::ClassicPassRefs::default(),
                           cmd::ClassicGeometry::default());
        let pkt = ring::DecodedCmd::zeroed().render;
        let ray = ok!(rt::StageRay::new(
            &mesa_ray_query(0x0130_0000_6001_0070, 0x10_0040_0000), rt::Tier::Classic));
        let (none, tbl) = (rt::StageRay::default(), ray.tables.gen1_words());
        for g15s in [false, true] {
            let base_n = if g15s { 74 } else { 66 };
            cmd::encode_classic_ta_v26(&mut w, &mut q, g15s, &r, &p, &pkt, &geo, None, 5, 0x100, &none);
            let v = desc_regs_at(&w, 0x40, 0x748);
            eqs!(v.len() => base_n, rt_reg(&v, 0x017d9) => None, rd32(&q, 0x60) => 0);
            check_rt_regs(&v, &[(0x1a099, 0), (0x0d471, 0), (0x1a0f1, 8), (0x10799, 0xff_0000)]);
            cmd::encode_classic_ta_v26(&mut w, &mut q, g15s, &r, &p, &pkt, &geo, None, 5, 0x100, &ray);
            let v = desc_regs_at(&w, 0x40, 0x748);
            check_rt_tbl(&v, [0x1a099, 0x1a0a1, 0x1a069, 0x1a071, 0x1a0c9, 0x1a0d1], tbl);
            check_rt_regs(&v, &[
                (0x101c9, 0x403dd), (0x0d471, 0x2c), (0x1a0f1, 0x70), (0x10799, 0x160_0000),
            ]);
            eqs!(v.len() => base_n + 2, *ok!(v.first()) => (0x017e1, 1),
                 *ok!(v.last()) => (0x017d9, 1), rd32(&q, 0x60) => 1);
            cmd::encode_classic_fs_v26(&mut w, &mut q, g15s, &r, &p, &pkt, &geo, 5, 0x100, &none);
            let v = desc_regs_at(&w, 0x80, 0x788);
            eqs!(v.len() => 82, rd32(&q, 0x78) => 0);
            check_rt_regs(&v, &[(0x10791, 0xff_0200), (0x1a0f9, 8)]);
            cmd::encode_classic_fs_v26(&mut w, &mut q, g15s, &r, &p, &pkt, &geo, 5, 0x100, &ray);
            let v = desc_regs_at(&w, 0x80, 0x788);
            check_rt_tbl(&v, [0x1a0a9, 0x1a0b1, 0x1a079, 0x1a081, 0x1a0d9, 0x1a0e1], tbl);
            check_rt_regs(&v, &[
                (0x101c1, 0x403dd), (0x0d469, 0x2c), (0x1a0f9, 0x70), (0x10791, 0x160_0200),
            ]);
            eqs!(v.len() => 84, *ok!(v.first()) => (0x1739, 1), *ok!(v.get(1)) => (0x017e1, 1),
                 *ok!(v.last()) => (0x017d9, 1), rd32(&q, 0x78) => 1);
        }
    }

    /// Which segments of a split pass visit tiles without geometry on M3 and M4, for each
    /// combination of the two empty-tile flags. Nothing else in the fragment work changes with
    /// them, and in the tiler's work `SPLIT_EMPTY_TILES` changes only `layer_mode` bit 12 to
    /// bit 13 for multi-layer passes (`layers > 1`).
    #[test]
    fn test_classic_render_segment_empty_tiles() {
        const EMPTY: u32 = uapi::drm_aurora_render_flags_DRM_AURORA_RENDER_PROCESS_EMPTY_TILES;
        const SPLIT: u32 = uapi::drm_aurora_render_flags_DRM_AURORA_RENDER_SPLIT_EMPTY_TILES;
        const TILE_MODE_REG: u32 = 0x10039;
        const LAYER_MODE_REG: u32 = 0x10169;
        let (r, p) = (cmd::ClassicRenderRefs::default(), cmd::ClassicPassRefs::default());
        let none = rt::StageRay::default();
        let check = |g15s: bool, layers: u16, samples: u16| {
            let (mut plain_w, mut plain_q) = (kbuf!(0xca0), kbuf!(0x380));
            let (mut plain_ta_w, mut plain_ta_q) = (kbuf!(0xca0), kbuf!(0x380));
            for (flags, unsplit, first, last) in [
                (0, false, false, false),
                (SPLIT, false, true, false),
                (EMPTY, true, true, true),
                (EMPTY | SPLIT, true, true, true),
            ] {
                let pkt = uapi::drm_aurora_pkt_render {
                    width_px: 256, height_px: 256, layers, samples, sample_size_bytes: 8,
                    utile_width_px: 32, utile_height_px: 32, render_flags: flags,
                    ..Default::default()
                };
                let geo = cmd::ClassicGeometry::new(&pkt, 0, 1, if g15s { 15 } else { 16 });
                let (mut w, mut q) = (kbuf!(0xca0, 0xa5u8), kbuf!(0x380));
                cmd::encode_classic_fs_v26(
                    &mut w, &mut q, g15s, &r, &p, &pkt, &geo, 5, 0x100, &none,
                );
                let mode = 0x280 | u64::from(layers > 1) | (u64::from(unsplit) << 16);
                let v = desc_regs_at(&w, 0x80, 0x788);
                eqs!(
                    // Pass that isn't split, and the copy the segments start from.
                    rt_reg(&v, TILE_MODE_REG) => Some(mode), rd64(&w, 0x9d8) => mode,
                    // First and last segment. The word before them is left at zero, its
                    // meaning is unknown.
                    rd32(&w, 0xba4) => 0, rd32(&w, 0xba8) => u32::from(first),
                    rd32(&w, 0xbac) => u32::from(last)
                );

                if flags == 0 {
                    plain_w.copy_from_slice(&w);
                    plain_q.copy_from_slice(&q);
                }
                // One bit each in the register list, its copy and the two words.
                let reg = ok!(v.iter().position(|x| x.0 == TILE_MODE_REG).ok_or(EINVAL));
                let mut want = KVec::new();
                for (on, at) in [
                    (unsplit, 0x80 + 12 * reg + 4 + 2), (unsplit, 0x9d8 + 2), (first, 0xba8),
                    (last, 0xbac),
                ] {
                    if on {
                        ok!(want.push((at, 1u8), GFP_KERNEL));
                    }
                }
                let mut diffs = KVec::new();
                for (at, (a, b)) in w.iter().zip(plain_w.iter()).enumerate() {
                    if a != b {
                        ok!(diffs.push((at, a ^ b), GFP_KERNEL));
                    }
                }
                checks!(diffs[..] == want[..], q[..] == plain_q[..]);

                let (mut ta_w, mut ta_q) = (kbuf!(0xca0), kbuf!(0x380));
                cmd::encode_classic_ta_v26(
                    &mut ta_w, &mut ta_q, g15s, &r, &p, &pkt, &geo, None, 5, 0x100, &none,
                );
                let ta_v = desc_regs_at(&ta_w, 0x40, 0x748);
                let want_layer_mode = if layers == 1 {
                    0x8000
                } else {
                    0xc000 | (if first { 0x2000 } else { 0x1000 }) | u64::from(layers - 1)
                };
                eqs!(rt_reg(&ta_v, LAYER_MODE_REG) => Some(want_layer_mode));
                if flags == 0 {
                    plain_ta_w.copy_from_slice(&ta_w);
                    plain_ta_q.copy_from_slice(&ta_q);
                } else {
                    let ta_reg = ok!(ta_v.iter().position(|x| x.0 == LAYER_MODE_REG).ok_or(EINVAL));
                    let mut ta_want = KVec::new();
                    if layers > 1 {
                        // Bit 12 (0x1000) -> bit 13 (0x2000) flips byte 1 by 0x30.
                        ok!(ta_want.push((0x40 + 12 * ta_reg + 4 + 1, 0x30u8), GFP_KERNEL));
                    }
                    let mut ta_diffs = KVec::new();
                    for (at, (a, b)) in ta_w.iter().zip(plain_ta_w.iter()).enumerate() {
                        if a != b {
                            ok!(ta_diffs.push((at, a ^ b), GFP_KERNEL));
                        }
                    }
                    checks!(ta_diffs[..] == ta_want[..], ta_q[..] == plain_ta_q[..]);
                }
            }
        };
        for g15s in [false, true] {
            for (layers, samples) in [(1, 1), (1, 4), (4, 1), (4, 4)] {
                check(g15s, layers, samples);
            }
        }
    }

    #[test]
    fn test_classic_render_scs() {
        use rt::classic::Seeds;
        let layout = 0x0130_0000_6001_0070;
        for spec in crate::chip::CHIPS.iter().filter(|s| s.is_classic()) {
            let supported = spec.classic_layout().supports_render_scs;
            eqs!(ring::render_ray(spec) => supported, ring::render_scs_reserved(spec) => supported);
            if supported {
                assert_eq!(
                    queue::render_scs_pages(spec, 18, 3, [layout, layout]),
                    Ok([989, 989])
                );
                assert_eq!(
                    queue::render_scs_pages(spec, 18, 3, [0x1460_0000_6000_0000, 0]).err(),
                    Some(E2BIG)
                );
            } else {
                assert_eq!(
                    queue::render_scs_pages(spec, 18, 3, [layout, layout]).err(),
                    Some(EOPNOTSUPP)
                );
            }
        }
        let r = vm::classic_scs_render_ranges(95 * 512);
        let max = vm::classic_scs_render_ranges(rt::classic::MAX_SCS_SEEDS);
        let wide_max = vm::classic_scs_render_ranges(rt::classic::MAX_WIDE_RENDER_SEEDS);
        let mk = |n: u32, p: u32| Ok(Seeds { needed: n * 512, pool: p * 512 });
        eqs!(Seeds::render(20, 2, [989, 989], [989, 989]) => mk(95, 95),
             Seeds::render(18, 2, [989, 0], [989, 989]) => mk(52, 87),
             Seeds::render(18, 2, [989, 989], [989, 0]) => Err(EINVAL),
             Seeds::render(18, 2, [1, 0], [0, 0]) => Err(EINVAL),
             Seeds::render(18, 2, [0, 0], [0, 0]) => Ok(Seeds::default()),
             /* Wide 512 MiB render SCS on >=4-cluster Classic GPUs (40-core G15C: 173 rows);
              * <=2-cluster parts and compute pools keep the 256 MiB (126-row) cap. */
             rt::classic::render_max_seeds(2) => rt::classic::MAX_SCS_SEEDS,
             rt::classic::render_max_seeds(4) => rt::classic::MAX_WIDE_RENDER_SEEDS,
             Seeds::render(40, 2, [989, 989], [989, 989]) => Err(E2BIG),
             Seeds::render(40, 4, [989, 989], [989, 989]) => mk(173, 173),
             Seeds::render(40, 4, [989, 0], [989, 989]) => mk(95, 173),
             Seeds::render(40, 4, [1525, 1525], [1525, 1525]) => Err(E2BIG),
             Seeds::compute(40, 1500) => Err(E2BIG),
             r[0] => (0x70_d000_0000, 190 << 20), r[1] => (0x70_d000_0000 + (190 << 20), 0x40_0000),
             r[2] => (0x70_1852_0000, 0x4000), r[3] => (0x70_1853_0000, 0x4000),
             max[1].0 + max[1].1 => 0x70_e000_0000,
             wide_max[1].0 + wide_max[1].1 => 0x70_f000_0000);
    }

    #[test]
    fn test_classic_build_overlap() {
        use kernel::dma_fence::RawDmaFence;

        let mut build = ok!(ring::DecodedCmd::new_boxed());
        build.pkt_type = uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE as u16;
        build.compute.compute_flags = uapi::drm_aurora_compute_flags_DRM_AURORA_COMPUTE_AS_BUILD;
        let plain = rt::classic::Seeds::default();
        let isolated = queue::classic_compute_isolated(&build, plain);
        checks!(!isolated);
        let scs = ok!(rt::classic::Seeds::compute(16, 90));
        checks!(queue::classic_compute_isolated(&build, scs));
        build.compute_ray = ok!(rt::ComputeRay::new(
            &mesa_ray_query(0, 0x10_0040_0000), rt::Tier::Classic,
        ));
        checks!(queue::classic_compute_isolated(&build, plain));

        let mut tr = ok!(fw::ClassicEngineTrack::new());
        let (render, a, b, c) = (stamp_slot!(2), stamp_slot!(5), stamp_slot!(6), stamp_slot!(7));
        let (fr, sr) = ok!(render.push(false));
        let (fb, sb) = ok!(b.push(true));
        ok!(tr.note_render_for_test(1, fr.clone(), false, false));
        ok!(tr.note_compute_for_test(1, fb.clone(), false));
        let (pa, pc) = (a.fence_context(), c.fence_context());
        let now = 1_000_000;

        // Two builds and their ordinary suffix share one FIFO beside live render and compute.
        checks!(tr.compute_local_blocker(1, pa, true, 1, now).is_some());
        checks!(tr.compute_local_blocker(1, pa, isolated, 2, now).is_none());
        let (fa, sa) = ok!(a.push(true));
        ok!(tr.note_compute_for_test(1, fa, isolated));
        let (fa2, sa2) = ok!(a.push(true));
        ok!(tr.note_compute_for_test(1, fa2, isolated));
        checks!(tr.compute_local_blocker(1, pa, false, 2, now).is_none());
        let (suffix, last) = ok!(a.push(true));
        ok!(tr.note_compute_for_test(1, suffix.clone(), false));
        let mut wait = None;
        checks!(!tr.render_blockers(1, false, &mut wait), wait.is_none());
        checks!(!shim::fence_is_signaled(fr.raw()), !shim::fence_is_signaled(fb.raw()));

        // A third queue cannot steal either pipe. Mode-change wait picks the newest conflicting
        // fence so earlier stamps on its pipe do not spuriously re-wake the worker.
        checks!(tr.compute_local_blocker(1, pc, false, 2, now).is_some());
        eqs!(a.retire_hardirq(sa, 1) => 1);
        let blocker = ok!(ok!(tr.compute_local_blocker(1, pc, true, 1, now)));
        eqs!(blocker.raw() => suffix.raw());
        eqs!(a.retire_hardirq(sa2, 1) => 1);
        checks!(tr.compute_local_blocker(1, pc, false, 2, now).is_some());
        eqs!(a.retire_hardirq(last, 1) => 1);
        checks!(tr.compute_local_blocker(1, pc, false, 2, now).is_none());
        checks!(tr.compute_local_blocker(1, pc, true, 1, now).is_some());
        let (fc, _) = ok!(c.push(true));
        ok!(tr.note_compute_for_test(1, fc, false));
        checks!(tr.compute_local_blocker(1, pa, false, 2, now).is_some());
        c.abort_all(ECANCELED);
        checks!(tr.compute_local_blocker(1, pa, false, 2, now).is_none());
        eqs!(b.retire_hardirq(sb, 1) => 1, render.retire_hardirq(sr, 1) => 1);
        checks!(tr.compute_local_blocker(1, pc, true, 1, now).is_none());
    }

    #[test]
    fn test_classic_rt_compute_rules() {
        use kernel::dma_fence::RawDmaFence;
        let (a, b) = (stamp_slot!(8), stamp_slot!(9));
        let ((plain, _), (traced, _)) = (ok!(a.push(true)), ok!(b.push(true)));
        let (mut active, mut active_rt) = (KVec::new(), KVec::new());
        ok!(active.push((1u32, plain.clone()), GFP_KERNEL));
        ok!(active.push((1u32, traced.clone()), GFP_KERNEL));
        ok!(active_rt.push((1u32, traced.clone()), GFP_KERNEL));
        let raw = |f: Option<kernel::dma_fence::Fence>| f.map(|f| f.raw());
        let only_rt = [(1u32, traced.clone())];
        eqs!(raw(fw::rt_compute_blocker(&active, &active_rt, 1, true)) => Some(plain.raw()),
             raw(fw::rt_compute_blocker(&active, &active_rt, 1, false)) => Some(traced.raw()),
             fw::classic_long_deadline_ms(0) => 0, fw::classic_long_deadline_ms(5000) => 10_000,
             fw::classic_long_deadline_ms(10_000) => 10_000,
             fw::classic_long_deadline_ms(30_000) => 30_000);
        checks!(fw::rt_compute_blocker(&active, &active_rt, 2, true).is_none(),
                fw::rt_compute_blocker(&only_rt, &active_rt, 1, true).is_none());
    }

    #[test]
    fn test_g17p_render_ray_words_and_kick() {
        use cmd::SksmRenderArgs as RA;
        use kernel::dma_fence::{FenceChain, RawDmaFence};
        use kernel::drm::syncobj::SyncObj;
        use template::Path as TP;
        use CachedFamily::{Context as Ctx, Descriptor as Desc};
        let pkt = uapi::drm_aurora_pkt_render {
            vdm_ctrl_stream_base: 0x5a_fd00_0000, isp_scissor_base: 0x5a_fe00_0000,
            width_px: 256, height_px: 256, layers: 1, samples: 1, sample_size_bytes: 4,
            utile_width_px: 32, utile_height_px: 32, ..Default::default()
        };
        let stage = ok!(rt::StageRay::new(
            &mesa_ray_query(0x0130_0000_6001_0070, 0x10_0040_0000), rt::Tier::G17p));
        let (mut ta, mut fs, base) = (kbuf!(0x9c0), kbuf!(0x2240), render_args(&pkt));
        let (ta0, fs0) = cmd::encode_sksm_render_g17p(&mut ta, &mut fs, &base);
        let (ta_plain, fs_plain) = (desc_regs_at(&ta, 0x60, 0x768), desc_regs_at(&fs, 0xa0, 0x7a8));
        let (ta1, fs1) = cmd::encode_sksm_render_g17p(
            &mut ta, &mut fs, &RA { ray: [stage, stage], ..base });
        let (ta_rq, fs_rq) = (desc_regs_at(&ta, 0x60, 0x768), desc_regs_at(&fs, 0xa0, 0x7a8));
        eqs!((ta_plain.len(), fs_plain.len()) => (73, 89),
             (ta0[0], fs0[0]) => (Some((0x060, 71)), Some((0x0a0, 86))),
             (ta_rq.len(), fs_rq.len()) => (74, 90),
             (ta1[0], fs1[0]) => (Some((0x060, 72)), Some((0x0a0, 87))),
             [0x38, 0x3a, 0x3c].map(|o| rd16(&ta, o)) => [72, 74, 74],
             [0x80, 0x82, 0x84, 0x88].map(|o| rd16(&fs, o)) => [87, 88, 88, 90],
             ta_rq.get(1).copied() => Some((0x017d9, 1)),
             fs_rq.get(1).copied() => Some((0x017d9, 1)), rd32(&ta, 0x8c2) => 1);
        cmd::encode_sksm_render_g17p(&mut ta, &mut fs, &RA { ta_notify: false, ..base });
        assert_eq!(rd32(&ta, 0x8c2), 0);
        for (a, b, c, d, e, w) in [
            (0, 0, 1, 0, 32, true), (5, 0, 1, 0, 32, true), (5, 15, 1, 0, 32, false),
            (8, 16, 16, 0, 32, false), (8, 16, 17, 0, 32, true),
            (9, 16, 17, 0, 32, false), (9, 31, 17, 0, 32, true),
            (8, 18, 18, 0, 36, false), (8, 18, 19, 0, 36, true),
            (9, 18, 19, 0, 36, false), (9, 35, 19, 0, 36, true),
        ] { assert_eq!(cmd::ta_notify_for_depth(a, b, c, d, e), w); }
        let mut tpl = ok!(template::TemplateSlot::new_for(false));
        let (ts, fsz) = (template::G17P_TA_BYTES, template::FRAGMENT_BYTES);
        let (mut s0t, mut s0f) = (kbuf!(ts, 0xa5), kbuf!(fsz, 0x5a));
        let (mut s1t, mut s1f) = (kbuf!(ts, 0x3c), kbuf!(fsz, 0xc3));
        let (mut ft, mut ff) = (kbuf!(ts), kbuf!(fsz));
        let mut p1 = uapi::drm_aurora_pkt_render {
            vdm_ctrl_stream_base: 0x10_2200_0000, isp_scissor_base: 0x2201_0000,
            isp_dbias_base: 0x2202_0000, isp_oclqry_base: 0x2203_0000,
            depth_clear_value: 0x3f80_0000, isp_bgobjvals: 0x1234_5678,
            sampler_heap: 0x2300_0000, sampler_count: 7, ..pkt
        };
        p1.bg.usc_offset = 0x100; p1.eot.usc_offset = 0x200;
        p1.partial_bg.usc_offset = 0x300; p1.partial_eot.usc_offset = 0x400;
        let a0 = RA { ordinal: 0, ta_notify: true, ..base };
        let a1 = RA {
            pkt: &p1, ordinal: 1, ta_notify: false, fragment_busy: true, ta_kick_ts: 0x101,
            fs_kick_ts: 0x101, pass_seq: 1, stamp_val: 0x101, work_state_word: 0x41,
            ta_ids: 0x6_0000_0009, fs_ids: 0x6_0000_0008,
            ta_desc_low_va: 0x71_0008_8000, fs_desc_low_va: 0x71_0008_c000, ..base
        };
        let a2 = RA {
            pkt: &p1, ordinal: 2, ta_notify: false, fragment_busy: false, ta_kick_ts: 0x102,
            fs_kick_ts: 0x102, pass_seq: 2, stamp_val: 0x102, work_state_word: 0x42,
            ta_ids: 0x7_0000_000b, fs_ids: 0x7_0000_000a, ..base
        };
        let a3 = RA { ordinal: 3, ray: [stage, stage], ..a2 };
        let a4 = RA { ordinal: 4, ta_notify: true, ..a3 };
        let mut enc = |tb: &mut KVec<u8>, fb: &mut KVec<u8>, slot, args: &RA<'_>| {
            Some(template::encode_g17p(
                tb.as_mut_slice().try_into().ok()?, fb.as_mut_slice().try_into().ok()?,
                slot, args, &mut tpl,
            ))
        };
        let ((_, p0), (_, p1p), (rce2, p2)) = (
            ok!(enc(&mut s0t, &mut s0f, 0, &a0)), ok!(enc(&mut s1t, &mut s1f, 1, &a1)),
            ok!(enc(&mut s0t, &mut s0f, 0, &a2)),
        );
        let full_rce2 = cmd::encode_sksm_render_g17p(&mut ft, &mut ff, &a2);
        eqs!(p0 => TP::Full, p1p => TP::Verified, p2 => TP::Patched, rce2 => full_rce2,
             s0t.as_slice() => ft.as_slice(), s0f.as_slice() => ff.as_slice(),
             ok!(enc(&mut s0t, &mut s0f, 0, &a3)).1 => TP::Full,
             ok!(enc(&mut s1t, &mut s1f, 1, &a4)).1 => TP::Verified);
        let feed = |fd: &fw::FeedDetector, id, n, dur, dt, dn, t: &mut u64, now: &mut u64| {
            for _ in 0..n { fd.note(id, *t, *t + dur, *now); *t += dt; *now += dn; }
        };
        let d = fw::FeedDetector::new_gated(fence::COMMAND_TIMESTAMP_HZ);
        let (mut t, mut now) = (24_000, 1_000_000_000);
        feed(&d, 1, 12, 1_200, 240_000, 10_000_000, &mut t, &mut now);
        checks!(!d.wanted(now), !d.bound(now), !d.take_pending());
        feed(&d, 1, 10, 1_200, 3_600, 150_000, &mut t, &mut now);
        checks!(!d.wanted(now));
        feed(&d, 1, 50, 1_200, 3_600, 150_000, &mut t, &mut now);
        checks!(d.wanted(now), d.take_pending(), !d.take_pending());
        let d2 = fw::FeedDetector::new_gated(fence::COMMAND_TIMESTAMP_HZ);
        let (mut t2, mut now2) = (24_000, 2_000_000_000);
        feed(&d2, 2, 10, 240_000, 240_240, 10_010_000, &mut t2, &mut now2);
        checks!(!d2.wanted(now2), d2.gpu_bound(now2));
        d2.begin_shutdown();
        checks!(!d2.bound(now2));
        let exp = |f: &kernel::dma_fence::Fence, qid, ts, gen| {
            fence::export_source(f, fw_src(qid, ts, false, 7, gen, false))
        };
        let arm = |fs: &[*mut _], e| shim::OutFence::new().map(|o| o.arm(fs, e));
        let reject_adopt = |f: &kernel::dma_fence::Fence| {
            let mut w = queue::FwWaits::new();
            checks!(!w.adopt(f, 7, false), !w.has_pending());
        };
        let settle1 = |f: kernel::dma_fence::Fence, own, gen| {
            let (mut ins, mut ws) = (KVec::new(), KVec::new());
            let (mut fail, mut fw) = (false, queue::FwWaits::new());
            checks!(ins.push(f, GFP_KERNEL).is_ok());
            queue::settle_inputs_max(
                &mut ins, &mut ws, &mut fail, 1, own, false, &mut fw, 7, gen);
            checks!(ins.is_empty(), !fw.has_pending(), !fail);
            assert_eq!(ws.len(), 1);
        };
        let (s1, s2) = (stamp_slot!(10), stamp_slot!(11));
        let ((f1, _), (f2, _)) = (ok!(s1.push(true)), ok!(s2.push(true)));
        exp(&f1, 10, 1, 0); exp(&f2, 11, 2, 0);
        checks!(queue::g17p_fw_wait_representable(0, true),
                queue::g17p_fw_wait_representable(1, false),
                !queue::g17p_fw_wait_representable(2, false),
                !queue::g17p_fw_wait_representable(1, true));
        let mut fw_m = queue::FwWaits::new();
        checks!(fw_m.adopt(&f1, 7, false)); assert_eq!(fw_m.live_count(), 1);
        checks!(fw_m.adopt(&f2, 7, false)); assert_eq!(fw_m.live_count(), 2);
        checks!(!queue::g17p_fw_wait_representable(fw_m.live_count(), false));
        let agg_live = ok!(arm(&[f1.raw(), f2.raw()], None));
        settle1(agg_live.clone(), None, 0);
        reject_adopt(&ok!(arm(&[f1.raw()], Some(EIO))));
        let (anchor, user_tl) = (ok!(SyncObj::new_kunit()), ok!(SyncObj::new_kunit()));
        let (sa, mut latest_f) = (stamp_slot!(12), None);
        for pt in 1..=6u64 {
            let (cf, _) = ok!(sa.push(true));
            exp(&cf, 12, 0x200 + pt, 0);
            let prev = anchor.fence_get();
            anchor.add_point(ok!(FenceChain::new()), &cf, pt);
            let ex = match prev {
                Some(p) => ok!(arm(&[p.raw(), cf.raw()], None)),
                None => cf.clone(),
            };
            user_tl.add_point(ok!(FenceChain::new()), &ex, pt);
            latest_f = Some(cf);
        }
        let pt6 = ok!(ok!(ok!(user_tl.fence_get()).chain_find_seqno(6)));
        let (mut lbuf, mut fw_sc) = ([const { None }; 8], queue::FwWaits::new());
        eqs!(shim::fence_leaves(&pt6, &mut lbuf) => Some(1),
             lbuf[0].as_ref().map(|f| f.raw()) => latest_f.as_ref().map(|f| f.raw()));
        checks!(fw_sc.adopt(&pt6, 7, false)); assert_eq!(fw_sc.live_foreign_count(None), 1);
        let (s_err, tl_err) = (stamp_slot!(13), ok!(SyncObj::new_kunit()));
        let (fe, _) = ok!(s_err.push(true));
        tl_err.add_point(ok!(FenceChain::new()), &fe, 1);
        let scope_err = ok!(arm(&[ok!(tl_err.fence_get()).raw(), f1.raw()], None));
        s_err.abort_all(ENODATA);
        reject_adopt(&scope_err);
        sa.abort_all(EIO);
        let (s_own, s_old, s_cons) = (stamp_slot!(20), stamp_slot!(20), stamp_slot!(20));
        let ((f_own, _), (f_f1, _), (f_f2, _)) =
            (ok!(s_own.push(true)), ok!(s1.push(true)), ok!(s2.push(true)));
        exp(&f_own, 20, 5, 3); exp(&f_f1, 10, 6, 3); exp(&f_f2, 11, 7, 3);
        let (mut fw_own1, mut deps) = (queue::FwWaits::new(), [(0u32, 0u64, 0u64); 4]);
        checks!(fw_own1.adopt(&f_own, 7, false), fw_own1.adopt(&f_f1, 7, false),
                fw_own1.settled(true, 0, 3),
                queue::g17p_fw_wait_representable(fw_own1.live_foreign_count(Some(20)), false));
        eqs!(fw_own1.live_foreign_count(Some(20)) => 1,
             fw_own1.own_fence(20).map(|f| f.raw()) => Some(f_own.raw()),
             fw_own1.first_foreign_fence(Some(20)).map(|f| f.raw()) => Some(f_f1.raw()),
             fw_own1.take_for_qid(true, 0, Some(20), &mut deps) => 1, deps[0].0 => 10);
        settle1(ok!(arm(&[f_own.raw(), f_f1.raw(), f_f2.raw()], None)), Some(20), 3);
        let (f_old, _) = ok!(s_old.push(true));
        exp(&f_old, 20, 1, 2);
        let (mut fw_old, mut fw_oe) = (queue::FwWaits::new(), queue::FwWaits::new());
        checks!(fw_old.adopt(&f_old, 7, false), !fw_old.settled(true, 0, 3));
        let (f_cons, st_cons) = ok!(s_cons.push(true));
        s_cons.set_producer(st_cons, &f_f1); s_cons.set_producer(st_cons, &f_own);
        checks!(fw_oe.adopt(&f_own, 7, false));
        s_own.abort_all(ENODATA);
        checks!(!fw_oe.settled(true, 0, 3));
        eqs!(s_cons.retire_hardirq(st_cons, 1) => 1,
             shim::fence_error(f_cons.raw()) => ECANCELED.to_errno());
        s_old.abort_all(EIO);
        let mut fw_err = queue::FwWaits::new();
        checks!(fw_err.adopt(&f1, 7, false), fw_err.adopt(&f2, 7, false));
        s2.abort_all(ENODATA);
        checks!(!fw_err.settled(true, 0, 0), fw_err.has_pending());
        reject_adopt(&agg_live);
        s1.abort_all(EIO);
        let mut b = fw::FwCachedBudget::default();
        for _ in 0..fw::FW_CACHED_CTX_MAX {
            checks!(b.can_reserve(Ctx, 0xc000)); b.commit_reserve(Ctx, 0xc000);
        }
        checks!(!b.can_reserve(Ctx, 0xc000));
        let (chunk, mut dn) = (512 * 1024, 0usize);
        while b.can_reserve(Desc, chunk) { b.commit_reserve(Desc, chunk); dn += 1; }
        checks!(dn > 0, b.desc_bytes <= fw::FW_CACHED_DESC_MAX_BYTES,
                b.total_objs <= fw::FW_CACHED_MAX_OBJS, !b.can_reserve(Desc, chunk));
        b.rollback_reserve(Desc, chunk); checks!(b.can_reserve(Desc, chunk));
        b.mark_released();
        checks!(b.is_released(), !b.can_reserve(Ctx, 0xc000), !b.can_reserve(Desc, chunk));
        b.reset(); checks!(!b.is_released(), b.can_reserve(Ctx, 0xc000));
        let (mut cdesc, mut ke) = (kbuf!(0x1000), [0u8; 0x200]);
        let mcnt = ok!(cmd::write_sksm_compute_mcache_g17p(
            &mut cdesc, 6, &[(0x10_0000_0000, 0x10_0400_0000)]));
        let mva = 0x71_0008_0000u64 + cmd::G17P_MCACHE_OFFSET as u64;
        cmd::set_sksm_kick_entry_mcache(&mut ke, mva, mcnt);
        eqs!(mcnt => 1, rd64(&ke, 0) & (1u64 << 58) => 1u64 << 58, rd64(&ke, 8) => (mva >> 5) << 6,
             rd64(&cdesc, cmd::G17P_MCACHE_OFFSET)
                 => (0x10_0000_0000u64 / 0x80) | (6u64 << 41) | (0x118u64 << 47),
             rd64(&cdesc, cmd::G17P_MCACHE_OFFSET + 8)
                 => (0x10_0400_0000u64 / 0x80) | (1u64 << 41) | (1u64 << 43));
        let tbl = stage.tables.gen1_words();
        check_rt_tbl(&ta_rq, [0x1a099, 0x1a0a1, 0x1a069, 0x1a071, 0x1a0c9, 0x1a0d1], tbl);
        check_rt_regs(&ta_rq, &[
            (0x101c9, 0x403dd), (0x0d471, 8), (0x1a0f1, 0x70), (0x10799, 0x160_0000),
        ]);
        check_rt_tbl(&fs_rq, [0x1a0a9, 0x1a0b1, 0x1a079, 0x1a081, 0x1a0d9, 0x1a0e1], tbl);
        check_rt_regs(&fs_rq, &[
            (0x101c1, 0x403dd), (0x0d469, 8), (0x1a0f9, 0x70), (0x10791, 0x160_0200),
        ]);
        let others = |v: &[(u32, u64)]| v.iter().filter(|&&(r, _)| r != 0x017d9).count();
        eqs!(rt_reg(&fs_plain, 0x10791) => Some(0xff_0200),
             (others(&ta_rq), others(&fs_rq)) => (73, 89));
        checks!(ta_rq.iter().filter(|&&(r, _)| r != 0x017d9).zip(ta_plain.iter())
                .all(|(&(a, _), &(b, _))| a == b));
        let mut ke = [0u8; 0x200];
        for scs in [false, true] {
            cmd::encode_sksm_render_kick_entry(
                &mut ke, false, true, 7, 2, 1, 0, &[], 0, 0x70_6400_0000,
                0, 32, fs1, false, None, scs,
            );
            assert_eq!(rd64(&ke, 0) >> 61 & 1, u64::from(scs));
        }
    }

    #[test]
    fn test_j700_26b123_profile_initdata_pools_and_commands() {
        fn rd32(b: &[u8], off: usize) -> u32 {
            u32::from_le_bytes(ok!((*ok!(b.get(off..off + 4))).try_into()))
        }
        fn rd64(b: &[u8], off: usize) -> u64 {
            u64::from_le_bytes(ok!((*ok!(b.get(off..off + 8))).try_into()))
        }

        #[inline(never)]
        fn check_loader_opps(board: &chip::M5Board, out: &mut Option<KVBox<chip::M5PerfRows>>) {
            let table = ok!(board.perf_states);
            let pick = ok!(board.loader_rows);
            assert_eq!(pick.len(), 11);
            let mut hz = [0u64; 16];
            let mut core = [[0u32; chip::M5_PERF_TABLES]; 16];
            let mut sram = [[0u32; chip::M5_PERF_TABLES]; 16];
            let cells = [1u32; 16];
            let mut sram_cells = [1u32; 16];
            {
                let empty = chip::M5PerfRows::with_loader_voltages(
                    board,
                    table,
                    chip::LoaderOpps {
                        hz: &hz,
                        core_uv: &core,
                        sram_uv: &sram,
                        cells: &cells,
                        sram_cells: &sram_cells,
                    },
                    None,
                );
                assert_eq!(empty.loader, Err(chip::LoaderOppError::NotFilled));
            }
            /* The loader fills one core and one SRAM cell a state, the SRAM voltage being the
             * board's 765 mV SRAM floor or the core voltage above it. */
            for (state, &src) in pick.iter().enumerate() {
                hz[src] = u64::from(table[state].0) * 1_000_000;
                let delta = if state > 0 { 5 } else { 0 };
                core[src][0] = (table[state].1[0] + delta) * 1000;
                sram[src][0] = core[src][0].max(765_000);
            }
            check_loader_refusals(board, &hz, &mut core, &mut sram, &cells, &mut sram_cells);
            {
                let short_rows = chip::M5PerfRows::with_loader_voltages(
                    board,
                    table,
                    chip::LoaderOpps {
                        hz: &hz[..15],
                        core_uv: &core[..15],
                        sram_uv: &sram[..15],
                        cells: &cells[..15],
                        sram_cells: &sram_cells[..15],
                    },
                    None,
                );
                assert!(short_rows.loader.is_err());
            }
            let rows = chip::M5PerfRows::with_loader_voltages(
                board,
                table,
                chip::LoaderOpps {
                    hz: &hz,
                    core_uv: &core,
                    sram_uv: &sram,
                    cells: &cells,
                    sram_cells: &sram_cells,
                },
                None,
            );
            assert_eq!(rows.loader, Ok(10));
            assert_eq!(
                chip::m5_operand_for(1, true),
                chip::M5Operand { bank: 0x9000, tail: 0x13000, size: 0x14000 }
            );
            assert_eq!(rows.states[0].1[0], 125);
            assert_eq!(rows.states[0].2[0], 765);
            assert_eq!(rows.states[1].1[0], 610);
            assert_eq!(rows.states[1].2[0], 765);
            assert_eq!(rows.states[6].1[0], 805);
            assert_eq!(rows.states[6].2[0], 805);
            *out = Some(ok!(KVBox::new(rows, GFP_KERNEL)));
        }

        #[inline(never)]
        fn loader_of(
            board: &chip::M5Board,
            hz: &[u64],
            core: &[[u32; chip::M5_PERF_TABLES]],
            sram: &[[u32; chip::M5_PERF_TABLES]],
            cells: &[u32],
            sram_cells: &[u32],
        ) -> Result<usize, chip::LoaderOppError> {
            let opps = chip::LoaderOpps { hz, core_uv: core, sram_uv: sram, cells, sram_cells };
            let table = board.perf_states.ok_or(chip::LoaderOppError::Shape)?;
            chip::M5PerfRows::with_loader_voltages(board, table, opps, None).loader
        }

        /* A loader-required board starts only on the machine's own voltages: no SRAM floor
         * stands in for SRAM cells the DT lacks or the loader left at zero, and a voltage may
         * lie 100 mV (not 50) from the board's table. Every case is undone before the next. */
        #[inline(never)]
        fn check_loader_refusals(
            board: &chip::M5Board,
            hz: &[u64; 16],
            core: &mut [[u32; chip::M5_PERF_TABLES]; 16],
            sram: &mut [[u32; chip::M5_PERF_TABLES]; 16],
            cells: &[u32; 16],
            sram_cells: &mut [u32; 16],
        ) {
            use chip::LoaderOppError as E;
            let pick = ok!(board.loader_rows);
            assert!(board.loader_required);
            assert_eq!(loader_of(board, hz, core, sram, cells, sram_cells), Ok(10));
            /* A device tree without SRAM cells. */
            sram_cells[pick[3]] = 0;
            assert_eq!(loader_of(board, hz, core, sram, cells, sram_cells), Err(E::Shape));
            sram_cells[pick[3]] = 1;
            /* SRAM cells no loader filled, under core voltages it did. */
            let saved = *sram;
            *sram = [[0; chip::M5_PERF_TABLES]; 16];
            assert_eq!(loader_of(board, hz, core, sram, cells, sram_cells), Err(E::Voltage(0)));
            sram[pick[0]][0] = saved[pick[0]][0];
            assert_eq!(loader_of(board, hz, core, sram, cells, sram_cells), Err(E::Voltage(1)));
            *sram = saved;
            /* Another part's bin 75 mV from the board's table is taken, 115 mV is not. */
            core[pick[5]][0] -= 80_000;
            assert_eq!(loader_of(board, hz, core, sram, cells, sram_cells), Ok(10));
            core[pick[5]][0] -= 40_000;
            assert_eq!(loader_of(board, hz, core, sram, cells, sram_cells), Err(E::Voltage(5)));
            core[pick[5]][0] += 120_000;
            /* The same slack on the SRAM voltage. */
            sram[pick[7]][0] += 95_000;
            assert_eq!(loader_of(board, hz, core, sram, cells, sram_cells), Ok(10));
            sram[pick[7]][0] += 10_000;
            assert_eq!(loader_of(board, hz, core, sram, cells, sram_cells), Err(E::Voltage(7)));
            sram[pick[7]][0] -= 105_000;
            assert_eq!(loader_of(board, hz, core, sram, cells, sram_cells), Ok(10));
        }

        #[inline(never)]
        fn check_initdata(
            j700: &'static chip::ChipSpec,
            prof: &'static abi::AbiProfile,
            rows: KVBox<chip::M5PerfRows>,
        ) {
            let mut root = kbuf!(0xc000);
            let mut region_a = kbuf!(0x4000);
            let mut bundle = kbuf!(0x30000);
            let mut priv_cluster = kbuf!(0x180000);
            let mut policy = kbuf!(0x4000);
            let mut qos = kbuf!(0x4000);
            let mut zero_page = kbuf!(0x4000);
            let mut log_buf = kbuf!(0x4000);
            let mut fwctl = kbuf!(0x4000);
            let mut pb_desc = kbuf!(0x4000);
            let mut pp_desc = kbuf!(0x4000);
            let mut comp_ring0 = kbuf!(0xa0000);
            let mut comp_ring1 = kbuf!(0x4000);
            let buf = |v: &mut KVec<u8>, gpu_va: u64| initdata::FwBuf {
                cpu: v.as_mut_ptr(),
                pages_ptr: core::ptr::null(),
                nr_pages: 0,
                gpu_va,
                size: v.len(),
            };
            let mut idata = initdata::InitData {
                profile: prof,
                root: buf(&mut root, 0xffff_fc20_0010_0000),
                region_a: buf(&mut region_a, 0xffff_fc20_0011_0000),
                fwctl: buf(&mut fwctl, 0xffff_fc20_0012_0000),
                log_buf: buf(&mut log_buf, 0xffff_fc20_0013_0000),
                bundle: buf(&mut bundle, 0xffff_fc20_0014_0000),
                sksm_rings: initdata::FwBuf::empty(),
                priv_cluster: buf(&mut priv_cluster, 0xffff_fc20_0020_0000),
                hwdata_b: initdata::FwBuf::empty(),
                policy: buf(&mut policy, 0xffff_fc20_0040_0000),
                qos: buf(&mut qos, 0xffff_fc20_0041_0000),
                zero_page: buf(&mut zero_page, 0xffff_fc20_0042_0000),
                pb_desc: buf(&mut pb_desc, 0xffff_fc20_0043_0000),
                page_pool_desc: buf(&mut pp_desc, 0xffff_fc20_0044_0000),
                comp_ring0: buf(&mut comp_ring0, 0xffff_fc20_0050_0000),
                comp_ring1: buf(&mut comp_ring1, 0xffff_fc20_0060_0000),
                lower_uma: initdata::FwBuf::empty(),
                lower_param: initdata::FwBuf::empty(),
                pri_ctrl_state: core::ptr::null_mut(),
                sec_ctrl_state: core::ptr::null_mut(),
                pri_devctl_ring: core::ptr::null_mut(),
                sec_devctl_ring: core::ptr::null_mut(),
                event_state: core::ptr::null_mut(),
                event_ring: core::ptr::null_mut(),
                sec_event_state: core::ptr::null_mut(),
                sec_event_ring: core::ptr::null_mut(),
                work_states: [core::ptr::null_mut(); 12],
                work_rings: [core::ptr::null_mut(); 12],
                ready_ctrl_word: core::ptr::null_mut(),
                pri_devctl_prod: 0,
            };
            let topo = chip::Topology::discover(j700, core::ptr::null_mut(), 0, false);
            let mut opp = chip::OppTable::load(core::ptr::null_mut(), false, 765);
            opp.count = 10;
            opp.lanes = 1;
            opp.m5_rows = KBox::new(*rows, GFP_KERNEL).ok();
            for i in 0..10usize {
                opp.freq_mhz[i] = chip::J700_STATE_MHZ[i + 1];
                opp.volt_mv[i] = 650 + (i as u32) * 35;
                opp.sram_mv[i] = (740 + (i as u32) * 20).max(765);
            }
            initdata::populate_sksm_bundle(j700, &topo, None, &opp, &mut idata);
            assert_eq!(rd64(&root, 0x00), abi::ROOT_VER_SKSM_26B123);
            assert_eq!(rd64(&root, 0x18), 0xffff_fc20_0014_0000 + 0x1f540);
            assert_eq!(rd32(&root, 0x8000 + 0x28), 1);
            assert_eq!(rd64(&root, 0x8000 + 0x18), 0xffff_fc20_0014_0000 + 0x23a00);
            assert_eq!(rd32(&bundle, 0x23a00 + 0x300), 4);
            assert_eq!(rd64(&bundle, 0x2728), 1);
            assert_eq!(rd32(&bundle, 0x2730), 256);
            assert_eq!(rd32(&bundle, 0x2660), 4);
            assert_eq!(rd32(&bundle, 0x2684), 5);
        }

        #[inline(never)]
        fn check_compute() {
            let mut cd = kbuf!(0x1000);
            let cargs = cmd::SksmComputeArgs {
                desc_low_va: 0x70_0404_0000,
                preempt_gva: 0x11_0400_0000,
                operand_gva: 0x11_0401_0000,
                usage_gva: 0x11_0402_0000,
                usage_fw_va: 0xffff_fc20_0080_0000,
                cdm_base_va: 0x40_0010_0000,
                cdm_end_va: 0x40_0010_0100,
                sampler_heap_va: 0,
                sampler_count: 0,
                usc_exec_base: 0x100_0000_0000,
                work_state_va: 0x80_0001_0000,
                work_state_word: 0x2a,
                free_list_slot: 32,
                free_list_control_va: 0xffff_fc20_0081_0000,
                stamp_va: 0x80_0002_0000,
                aux_stamp_va: 0x80_0002_0008,
                status_va: [0x80_0003_0000, 0x80_0003_0008],
                ts_start_va: 0x80_0004_0000,
                ts_end_va: 0x80_0004_0008,
                qid: 32,
                context_id: 6,
                context_generation: 1,
                kick_ts: 1,
                kick_count: 3,
                parent_pipelined: true,
                stamp_val: 0x100,
                num_clusters: 1,
                matrix_ops: false,
                resource_control: resources::J813_DEFAULT_RESOURCE_CONTROL,
                resource_policy: resources::G17P_DEFAULT_RESOURCE_POLICY,
                g18_resource_word: 0,
                g18_sma_units: 0,
                channel_index: 0,
                g17d: false,
                j813: true,
                g17p_regs: true,
                ray: rt::ComputeRay::default(),
            };
            cmd::encode_sksm_compute_m5(&mut cd, &cargs);
            assert_eq!(rd32(&cd, 0x748), 36);
            assert_eq!(rd64(&cd, 0xfb2), cargs.free_list_control_va);
            assert_eq!(rd64(&cd, 0xfb2 + 0x21), 0x0400_0000_0000_0002);
            let mut ke = [0u8; 0x200];
            cmd::encode_sksm_kick_entry_for(
                &mut ke, 32, 2, 1, 0, true, &[], 0xffff_fc20_0010_0000, 0x70_0404_0000,
                0xffff_fc20_0020_0000, 32, 6, true, false, true, true, false, false,
            );
            assert_eq!(rd64(&ke, 0x130), 1 << 6);
            assert_eq!(rd64(&ke, 0x138), 0);
            assert_eq!(rd64(&ke, 0x150) >> 43, 34);
            assert_eq!(rd64(&ke, 0x180), 1);
        }

        #[inline(never)]
        fn check_render_templates() {
            let (mut ta, mut fs) = (kbuf!(template::TA_BYTES), kbuf!(template::FRAGMENT_BYTES));
            let pkt = uapi::drm_aurora_pkt_render {
                vdm_ctrl_stream_base: 0x40_0010_0000,
                isp_scissor_base: 0x40_0020_0000,
                width_px: 640,
                height_px: 480,
                layers: 1,
                samples: 1,
                utile_width_px: 32,
                utile_height_px: 32,
                sample_size_bytes: 4,
                ..Default::default()
            };
            let mut rargs = cmd::SksmRenderArgs {
                pkt: &pkt,
                usc_exec_base: 0x100_0000_0000,
                context_id: 6,
                context_generation: 1,
                pb_slot: 2,
                cluster_affinity: 0,
                fl_slot: 129,
                fl_ctrl_va: 0xffff_fc20_0081_0000,
                kick_record_va: 0xffff_fc20_0082_0000,
                pb_va: 0x10_0200_0000,
                scene_va: 0x10_0208_0000,
                scene_end_va: 0x10_0208_4000,
                pm_scratch: 0x10_0204_0000,
                pm_metric: 0x10_0202_0000,
                tilemap_va: 0x10_0210_0000,
                layermeta_va: 0x10_0211_0000,
                heapmeta_va: 0x10_0212_0000,
                tpc_va: 0x10_0220_0000,
                tpc_size: 0x10000,
                gtp_va: [0; 8],
                deflake_va: 0x10_0230_0000,
                ta_status_va: 0x80_0003_0000,
                fs_status_va: 0x80_0003_0040,
                fs_status_fw_va: 0xffff_fc20_0083_0000,
                aux_fb_va: 0x10_0240_0000,
                ta_usage_fw_va: 0xffff_fc20_0084_0000,
                fs_usage_fw_va: 0xffff_fc20_0085_0000,
                timestamp_va: 0x80_0004_0000,
                ta_qid: 1,
                fs_qid: 2,
                ta_desc_low_va: 0x70_0404_0000,
                fs_desc_low_va: 0x70_0404_4000,
                ta_stamp_va: 0x80_0002_0000,
                ta_aux_stamp_va: 0x80_0002_0008,
                fs_stamp_va: 0x80_0002_0010,
                fs_aux_stamp_va: 0x80_0002_0018,
                ordinal: 0,
                ta_kick_ts: 1,
                fs_kick_ts: 1,
                pass_seq: 1,
                stamp_val: 0x100,
                sgx_2104: 0,
                sgx_210c: 0,
                num_clusters: 1,
                fragment_busy: false,
                ta_notify: true,
                work_state_word: 0x40,
                ta_ids: 0x5_0000_0007,
                fs_ids: 0x5_0000_0006,
                stages: resources::RENDER_DEFAULT_STAGES,
                render_channel: 0,
                fs_aux_control: 3,
                g17d: false,
                j813: true,
                g17p_regs: true,
                mesh_class: resources::MESH_CLASS_NONE,
                mesh_storage: 0,
                ray: [rt::StageRay::default(); 2],
                g18_has_resources: false,
                g18_usc_required: hal400::RENDER_USC_REQUIRED,
            };
            let mut tpl = ok!(template::TemplateSlot::new_for(true));
            let ((ta_rce, fs_rce), p0) = template::encode(
                ok!(ta.as_mut_slice().try_into()), ok!(fs.as_mut_slice().try_into()), 0, &rargs,
                &mut tpl,
            );
            assert!(ta_rce[0].is_some() && fs_rce[0].is_some());
            assert_eq!(p0, template::Path::Full);
            assert_eq!(rd64(&ta[..], 0x934), rargs.fl_ctrl_va);
            assert_eq!(rd64(&fs[..], 0x21ce), rargs.fl_ctrl_va);
            rargs.ordinal = 1;
            rargs.stamp_val = 0x200;
            let ((_, _), p1) = template::encode(
                ok!(ta.as_mut_slice().try_into()), ok!(fs.as_mut_slice().try_into()), 0, &rargs,
                &mut tpl,
            );
            assert_eq!(p1, template::Path::Verified);
            rargs.ordinal = 2;
            rargs.stamp_val = 0x300;
            let ((_, _), p2) = template::encode(
                ok!(ta.as_mut_slice().try_into()), ok!(fs.as_mut_slice().try_into()), 0, &rargs,
                &mut tpl,
            );
            assert_eq!(p2, template::Path::Patched);
        }

        /* 1. Firmware-version selection: 26.6.2 / < 27.2 keeps HAL200; >= 27.2 picks Common 26B123. */
        let hal200 = ok!(chip::lookup_by_id(0x8140));
        assert!(!hal200.is_m5_family() && !hal200.is_g17p_silicon() && !hal200.is_common26_graph());
        assert!(core::ptr::eq(chip::select_sksm_for_fw(hal200, [0, 0, 0]), hal200));
        assert!(core::ptr::eq(chip::select_sksm_for_fw(hal200, [26, 6, 2]), hal200));
        assert!(core::ptr::eq(chip::select_sksm_for_fw(hal200, [27, 1, 9]), hal200));
        let j700 = chip::select_sksm_for_fw(hal200, [27, 2, 0]);
        assert!(j700.is_m5_family() && j700.is_g17p_silicon() && j700.is_common26_graph());
        assert_eq!(j700.max_tile_buffer_bytes, 49152);
        assert!(j700.has_flag(chip::CHIP_F_FABRIC_BRIDGE));
        assert!(!j700.has_flag(chip::CHIP_F_M5_FW_PREP));
        let limits = ring::RenderLimits::of(j700);
        assert!(!limits.samples8);
        assert_eq!(limits.max_tile_buffer, 49152);
        let prof = abi::select_profile(j700, None);
        assert_eq!(prof.abi_id, abi::PROFILE_HAL300_27_2.abi_id);
        assert_eq!(abi::root_version_word(j700, prof), abi::ROOT_VER_SKSM_26B123);
        assert!(sleep::supported(j700) && sleep::live_clients_supported(j700));

        /* 2. Loader OPP rows: 16 DT rows of core and SRAM cells, picked at J700_LOADER_ROWS. */
        let board = ok!(j700.m5);
        assert!(
            board.loader_required
                && board.j813_forms
                && board.g17p_regs
                && board.common26_graph
        );
        let mut rows = None;
        check_loader_opps(board, &mut rows);
        let rows = ok!(rows);

        /* 3. Compact render layout (54 MiB slices, Metrics mapped in kernel-lower VM) & target arena. */
        let rlay = queue::SksmRenderLayout::new_for_compact(
            cmd::PbLayout::new(true, 8 << 30),
            true,
            true,
            0,
        );
        assert_eq!(rlay.range(queue::RendObj::Metrics), (0x10_0203_0000, 0x4000));
        assert!(rlay.lower_ranges().contains(&rlay.range(queue::RendObj::Metrics)));
        assert_eq!(
            (target::target_arena_start(true, true), target::target_arena_end(true, true)),
            (0x10_6e00_0000, 0x10_8000_0000)
        );

        /* 4. J813 0x40-byte run-list pools and 24-byte G17P page-pool descriptor (word 3 preserved). */
        let play = queue::SksmPoolLayout::m5_with_blocks(board, false, 0x84_0000_0000, 8);
        assert_eq!(play.blk_bytes, 0x10_0000);
        let run_base = board.dir_entries() as usize;
        let first_blk = 0x84_0000_0000u64 + play.table_bytes as u64;
        assert_eq!(play.table_qword(run_base), first_blk | ((0x10_0000u64 >> 12) << 52));
        assert_eq!(
            play.table_qword(run_base + 8),
            (first_blk + 0x10_0000) | ((0x10_0000u64 >> 12) << 52)
        );
        let (mut fl_ctrl, mut fl_row) = ([0u8; 0x100], [0u8; 0x40]);
        play.encode_m5_freelist(32, 0xffff_fe00_0030_0000, [0; 8], &mut fl_ctrl, &mut fl_row);
        assert_eq!(rd32(&fl_ctrl, 0x00), 3);
        assert_eq!(rd32(&fl_ctrl, 0x08), 32);
        assert_eq!(rd64(&fl_ctrl, 0x14), 0x84_0000_0000);
        assert_eq!(rd32(&fl_ctrl, 0x48), 8 * 8);
        assert_eq!(
            rd64(&fl_row, 0x00),
            (u64::from(board.dir_entries()) << 41) | (0x84_0000_0000u64 >> 7)
        );
        assert_eq!(rd64(&fl_row, 0x18), 0);

        /* 5–7. Common 26B123 InitData graph, compute descriptors, and render templates. */
        check_initdata(j700, prof, rows);
        check_compute();
        check_render_templates();
    }

    /* Ray-query features follow the tier: one bit set for each model, never both render bits, and
     * the resource-list bit only while the planner sizes the pools. */
    #[test]
    fn test_ray_query_features_follow_the_tier() {
        const C: u64 = uapi::drm_aurora_feat_compat_flags_DRM_AURORA_FEAT_COMPUTE_RAY_QUERY as u64;
        const R: u64 = uapi::drm_aurora_feat_compat_flags_DRM_AURORA_FEAT_RENDER_RAY_QUERY as u64;
        const L: u64 =
            uapi::drm_aurora_feat_compat_flags_DRM_AURORA_FEAT_RAY_QUERY_RESOURCES as u64;
        eqs!((C, R, L) => (1 << 9, 1 << 10, 1 << 28));
        let mut lists = 0;
        for s in chip::CHIPS.iter() {
            let (want, bare) = match ring::rt_tier(s) {
                rt::Tier::None => (0, 0),
                rt::Tier::G17p => (C | R, C | R),
                rt::Tier::Classic if s.classic_layout().supports_render_scs => (C | R, C | R),
                /* Both profiles of the T8142, no other M5. */
                rt::Tier::M5 if s.chip_id == 0x8142 => { lists += 1; (C | L, C) }
                rt::Tier::Classic | rt::Tier::M5 => (C, C),
                rt::Tier::Gen1Resources => { lists += 1; (C | L, C) }
            };
            eqs!(ring::ray_query_features(s, true) => want,
                 ring::ray_query_features(s, false) => bare);
        }
        eqs!(lists => 3, ring::ray_query_features(j700_27_2(), true) => C | L);
    }

    #[test]
    fn test_rt_gen1_resources_stage_rules() {
        let new = |q: &uapi::drm_aurora_ray_query| rt::StageRay::new(q, rt::Tier::Gen1Resources);
        let q = mesa_ray_query(0x0130_0000_6001_0070, 0x10_0040_0000);
        let stage = ok!(new(&q));
        /* The registers take the Gen1 scratch of HAL200's stages, the pool the Gen2 envelope. */
        let hal200 = ok!(rt::StageRay::new(&q, rt::Tier::G17p));
        checks!(stage.enabled(), stage.scratch == hal200.scratch, stage.tables == hal200.tables,
                !ok!(new(&uapi::drm_aurora_ray_query::default())).enabled());
        eqs!((stage.scratch.pages(), stage.pool_pages, hal200.pool_pages) => (989, 0x3f3, 0));
        let edits: [&dyn Fn(&mut uapi::drm_aurora_ray_query); 9] = [
            &|b| b.auxiliary = 8, &|b| b.auxiliary = 4, &|b| b.pad = 1,
            /* Tables without scratch, scratch without tables. */
            &|b| b.scs_layout = 0,
            &|b| *b = uapi::drm_aurora_ray_query { scs_layout: b.scs_layout, ..Default::default() },
            /* Cliques without a payload; a layout without cliques; one no pool holds. */
            &|b| b.scs_layout = (1 << 24) | 8,
            &|b| *b = uapi::drm_aurora_ray_query { scs_layout: 0x1_0070, ..Default::default() },
            &|b| b.scs_layout = 0x0001_0000_0100_ffff,
            &|b| b.intersection_count = 0,
        ];
        for edit in edits {
            let mut b = q; edit(&mut b);
            eqs!(new(&b).err() => Some(EINVAL));
        }
        /* The envelope holds every enabled layout's Gen1 region and its tail. */
        for layout in [0x0130_0000_6001_0070, (1 << 32) | (1 << 24) | 8, 0x0028_0000_6000_0070,
                       0x0080_0000_2801_00e8, 0x0058_0000_6001_0070] {
            let s = ok!(new(&mesa_ray_query(layout, 0x10_0040_0000)));
            checks!(u64::from(s.pool_pages)
                        >= u64::from(s.scratch.pages()) + rt::GEN2_ENVELOPE_PAGES,
                    rt::GEN2_ENVELOPE_PAGES >= rt::G17P_TAIL);
        }
    }

    #[test]
    fn test_classic_t6031_128m_render_uma_pool() {
        let g15g = ok!(chip::lookup_by_id(0x8122));
        let g15s = ok!(chip::lookup_by_id(0x6030));
        let g16g = ok!(chip::lookup_by_id(0x8132));
        let g15c = ok!(chip::lookup_by_id(0x6031));
        let g15d = ok!(chip::lookup_by_id(0x6032));
        eqs!(
            g15g.classic_render_seeds() => 8192,
            g15s.classic_render_seeds() => 8192,
            g16g.classic_render_seeds() => 8192,
            g15c.classic_render_seeds() => 32768,
            g15d.classic_render_seeds() => 32768,
            vm::classic_render_client_ranges(8192) => vm::CLASSIC_RENDER_CLIENT_RANGES,
            vm::classic_render_base_bytes(8192) => vm::CLASSIC_RENDER_BASE_BYTES,
            vm::classic_render_pool_bytes(8192) => vm::CLASSIC_RENDER_POOL_BYTES,
        );
        let r128 = vm::classic_render_client_ranges(32768);
        eqs!(
            r128[1] => (0x70_1000_0000, 0x0800_0000),
            r128[2] => (0x70_1800_0000, 0x0040_0000),
            r128[3] => (0x70_1840_0000, 0x0000_4000),
            r128[4] => (0x70_1841_0000, 0x0000_4000),
            r128[5] => (0x70_1842_0000, 0x0000_8000),
            vm::classic_render_base_bytes(32768) =>
                vm::CLASSIC_RENDER_BASE_BYTES + (96 << 20) + (4096 - 128) * 1024,
            vm::classic_render_pool_bytes(32768) =>
                vm::CLASSIC_RENDER_POOL_BYTES + (96 << 20) + (4096 - 128) * 1024,
        );
        let mut desc = [0u8; 0xa0];
        vm::Vm::encode_classic_uma_manager_sized(
            &mut desc,
            0xffff_fc20_0010_0000,
            33,
            r128[2].0,
            r128[3].0,
            0xffff_fc20_0010_4000,
            32768,
            rt::classic::freelist_records(32768),
        );
        check_words!(rd64, &desc; 0x14 => r128[2].0, 0x30 => r128[3].0);
        check_words!(rd32, &desc;
            0x1c => rt::classic::SCS_FREELIST_RECORDS,
            0x24 => 32768,
            0x2c => 32768,
            0x48 => 512,
        );
    }
}
