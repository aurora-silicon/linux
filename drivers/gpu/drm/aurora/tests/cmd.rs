// SPDX-License-Identifier: GPL-2.0-only

//! KUnit tests: Command encoders, templates, ABI descriptors, and parameter buffers.

#[kernel::macros::kunit_tests(aurora_gpu_cmd)]
mod suite {
    use super::super::helpers::*;
    use crate::*;
    use fw::CachedFamily;
    use kernel::prelude::*;
    use kernel::uapi;
    use target::tvb;

    fn pb_graph_enc(dst: &mut [u8], lay: cmd::PbLayout, scratch: u64, blocks: &[u64]) {
        cmd::encode_sksm_pb_graph(dst, lay, 0xffff_fe00_0010_0000, 0x10_0200_0000, scratch,
            0xffff_fe00_0020_0000, blocks, 0x10_0204_0000, 0x10_0206_0000, 3);
    }

    fn wire_buf_u32(n: usize, fill: u32) -> KVVec<u32> {
        let mut v: KVVec<u32> = ok!(KVVec::with_capacity(n, GFP_KERNEL));
        ok!(v.resize(n, fill, GFP_KERNEL)); v
    }

    #[test]
    fn test_sksm_event_consumer() {
        #[repr(align(8))]
        struct Slot(abi::FwEventRecord);
        let words = core::array::from_fn(|i| 0x1234_0000 + i as u32);
        let mut slot = Slot(abi::FwEventRecord {
            tag: abi::EVENT_TAG_FAULT.to_le(), words: words.map(u32::to_le),
        });
        let (mut cons, mut consumer) = (255u32, 255u32.to_le());
        // SAFETY: this test owns the aligned, initialized slot and cursor.
        let ev = ok!(unsafe { fw::take_event(&slot.0, &mut consumer, &mut cons, false, |_| true) });
        eqs!(u32::from_le(consumer) => 0, cons => 0);
        (slot.0.tag, slot.0.words) = (abi::EVENT_TAG_STAMP.to_le(), [0; 17]);
        eqs!(ev => (abi::EVENT_TAG_FAULT, words));
        // SAFETY: the new record is complete and the test still owns both objects.
        let st = ok!(unsafe { fw::take_event(&slot.0, &mut consumer, &mut cons, false, |_| true) });
        eqs!(st => (abi::EVENT_TAG_STAMP, [0; 17]), u32::from_le(consumer) => 1, cons => 1);
        // SAFETY: same initialized test slot and cursor (classic advances locally).
        let cl = ok!(unsafe { fw::take_event(&slot.0, &mut consumer, &mut cons, true, |_| true) });
        eqs!(cl => st, cons => 2, u32::from_le(consumer) => 1);
    }

    #[test]
    fn test_cached_ctx_excludes_descriptors() {
        let mut pool = fw::FwPoolInner::default();
        let d = CachedFamily::Descriptor;
        let c1 = pool.reserve_cached(d, 0xc000);
        pool.stats.allocated(d, c1);
        pool.retain(kunit_fw_obj(d, 0, false));
        let c2 = pool.reserve_cached(d, fw::FW_CACHED_DESC_MAX_BYTES);
        pool.stats.allocated(d, c2);
        checks!(c1, !c2, pool.take_ctx(u64::MAX).is_none());
        eqs!(pool.stats.desc_fresh => 1, pool.stats.desc_uncached => 1,
            pool.stats.desc_retained => 1, pool.stats.ctx_reused => 0,
            pool.stats.ctx_uncached => 0, pool.cached.ctx_count => 0);
    }

    #[test]
    fn test_cmd_encoders() {
        let mut buf = kbuf!(0x1000);
        cmd::encode_classic_compute(&mut buf, None, &cmd::ComputeEncodeParams {
            desc_low_va: 0x70_0000_0000, desc_fw_va: 0xffff_fc20_0010_0000,
            cdm_base_va: 0x10_0000_4000, cdm_end_va: 0x10_0000_8000,
            usc_exec_base: 0x10_0000_0000, preempt_va: 0xffff_fc20_0020_0000,
            stamp_va: 0xffff_fc20_0030_0000, context_id: 5, stamp_val: 0x100,
            event_slot: 15, uma_slot: 1, ..Default::default()
        });
        check_words!(rd32, &buf; 0 => 3, 12 => 5);
    }

    #[test]
    fn test_owner_change_clears_work_slot() {
        let mut rec = [0u8; 0xc0];
        ok!(rec.get_mut(0x38..0x3c)).copy_from_slice(&2u32.to_le_bytes());
        ok!(rec.get_mut(0x10..0x18)).copy_from_slice(&0x1111_0000u64.to_le_bytes());
        cmd::put_sksm_queue_record_new_owner(&mut rec, false, 0x2222_8100, 0x2222_0000);
        check_words!(rd32, &rec; 0x38 => 0);
        check_words!(rd64, &rec; 0x10 => 0x2222_8100, 0x9c => 0x2222_0000);
        let mut m5 = [0u8; 0xc0];
        ok!(m5.get_mut(0x38..0x3c)).copy_from_slice(&2u32.to_le_bytes());
        cmd::put_sksm_queue_record_new_owner(&mut m5, true, 0x2222_8100, 0x2222_0000);
        check_words!(rd32, &m5; 0x38 => 2);
        check_words!(rd64, &m5; 0x70 => 0x2222_0000);
    }

    #[test]
    fn test_sksm_render_owner_change_and_unpublished_reuse() {
        let mut g17 = wire_buf(6 * 0xc0);
        for qid in [2usize, 3, 4] {
            let off = qid * 0xc0;
            abi::put_u64(&mut g17, off + 0x10, 0x1111_8100);
            abi::put_u32(&mut g17, off + 0x38, 7);
            abi::put_u64(&mut g17, off + 0x9c, 0x1111_0000);
        }
        queue::rebind_sksm_render_queue_records(&mut g17, false, [2, 3], 0x2222_8100, 0x2222_0000);
        for qid in [2usize, 3] {
            let off = qid * 0xc0;
            check_words!(rd32, &g17; off + 0x38 => 0);
            check_words!(rd64, &g17; off + 0x10 => 0x2222_8100, off + 0x9c => 0x2222_0000);
        }
        check_words!(rd32, &g17; 4 * 0xc0 + 0x38 => 7);
        check_words!(rd64, &g17; 4 * 0xc0 + 0x10 => 0x1111_8100, 4 * 0xc0 + 0x9c => 0x1111_0000);

        let mut m5 = wire_buf(6 * 0x80);
        for qid in [2usize, 3, 4] {
            let off = qid * 0x80;
            abi::put_u64(&mut m5, off + 0x10, 0x1111_8100);
            abi::put_u32(&mut m5, off + 0x38, 2);
            abi::put_u64(&mut m5, off + 0x70, 0x1111_0000);
        }
        queue::rebind_sksm_render_queue_records(&mut m5, true, [2, 3], 0x2222_8100, 0x2222_0000);
        for qid in [2usize, 3] {
            let off = qid * 0x80;
            check_words!(rd32, &m5; off + 0x38 => 2);
            check_words!(rd64, &m5; off + 0x10 => 0x2222_8100, off + 0x70 => 0x2222_0000);
        }
        check_words!(rd64, &m5; 4 * 0x80 + 0x70 => 0x1111_0000);

        eqs!(
            queue::sksm_owner_published(0, 0, false) => false,
            queue::sksm_owner_published(572_692, 572_692, false) => false,
            queue::sksm_owner_published(572_693, 572_692, false) => true,
            queue::sksm_owner_published(572_692, 572_692, true) => true,
            queue::sksm_owner_published(0, u64::MAX, false) => true,
            queue::sksm_quarantine_releases_bound_ctx(false, true) => false,
            queue::sksm_quarantine_releases_bound_ctx(false, false) => false,
            queue::sksm_quarantine_releases_bound_ctx(true, false) => false,
            queue::sksm_quarantine_releases_bound_ctx(true, true) => true,
        );

        let mut bind = queue::ContextBinding::new(1u32);
        eqs!(bind.rebind(2) => None);
        let pub_owner2 = queue::sksm_owner_published(572_692, 572_692, false);
        checks!(!queue::sksm_quarantine_releases_bound_ctx(pub_owner2, true));
        eqs!(bind.rebind(3) => Some(2));
        let pub_owner3 = queue::sksm_owner_published(572_693, 572_692, false);
        checks!(queue::sksm_quarantine_releases_bound_ctx(pub_owner3, true));
        eqs!(bind.consumed() => Some(1));
    }

    #[test]
    fn test_m5_freelist_and_compute_encoder() {
        let mut fl = [0u8; 0x100];
        for (is_r, e7c, e80) in [(false, 1, 1), (true, 0, 4)] {
            cmd::encode_sksm_freelist_m5(
                &mut fl, 32, 0x11_0410_0000, 0x11_0490_0000, 0xffff_fc20_0040_0000, 8,
                chip::M5_J714.dir_entries(), chip::M5_J714.block_bytes(), chip::PAGE_SIZE, is_r,
            );
            check_words!(rd32, &fl; 0x7c => e7c, 0x80 => e80);
        }
        let (mut d, mut held) = (kbuf!(0x1000), kbuf!(0x1000));
        for (kc, ord, pred, curr) in [(0u32, 1u32, 1u32, 1u32), (1, 2, 1, 2), (2, 3, 2, 3)] {
            let (ch, local, shared) = (kc % 2, u64::from(kc / 2), u64::from(kc));
            eqs!(queue::compute_kick_count(false, shared, local) => kc / 2);
            cmd::encode_sksm_compute_m5(&mut d, &cmd::SksmComputeArgs {
                channel_index: ch, kick_ts: u64::from(kc) + 1,
                kick_count: queue::compute_kick_count(true, shared, local),
                parent_pipelined: kc == 0, stamp_val: (kc + 1) * 0x100, ..compute_args()
            });
            check_words!(rd64, &d; 4 => u64::from(ord), 0xf68 => u64::from(curr));
            check_words!(rd32, &d; 0xf20 => pred, 0xf70 => ord, 0xf58 => ch);
        }
        let reg_val = |d: &[u8], reg: u32| {
            (0..rd32(d, 0x748) as usize).map(|i| 0x40 + i * 12)
                .find(|&o| rd32(d, o) == reg).map(|o| rd64(d, o + 4))
        };
        let margs = cmd::SksmComputeArgs {
            matrix_ops: true, resource_control: 0x94b, resource_policy: 0x200_0040_0020,
            ..compute_args()
        };
        cmd::encode_sksm_compute_m5(&mut d, &margs);
        let op = margs.operand_gva;
        check_words!(rd16, &d; 0x18 => 39, 0x1e => 42);
        check_words!(rd32, &d; 0x748 => 42);
        for (r, v) in [(0x0d4a1, 0x94b), (0x0a599, 0x200_0040_0020),
            (0x0a5c9, op + 0x1e000), (0x140a8, op + 0x3d800)] { eqs!(reg_val(&d, r) => Some(v)); }
        cmd::encode_sksm_compute_m5(&mut d, &cmd::SksmComputeArgs { num_clusters: 4, ..margs });
        for (r, v) in [
            (0x10229, op + 0x78800), (0x140a8, op + 0x7a800), (0x10099, op + 0x3c405),
            (0x10091, op + 0x78400), (0x0a5c1, op + 5), (0x0a5c9, op + 0x3c000),
        ] { eqs!(reg_val(&d, r) => Some(v)); }
        cmd::encode_sksm_compute_m5(&mut d, &margs);
        cmd::encode_sksm_compute_m5(
            &mut held, &cmd::SksmComputeArgs { parent_pipelined: false, ..margs },
        );
        eqs!(reg_val(&d, 0x0a731) => Some(1), reg_val(&held, 0x0a731) => Some(0));
        let mut ke = [0u8; 0x200];
        let kick = |ke: &mut [u8], ts, prev, pipe, deps: &[(u32, u64, u64)],
                    v: (u64, u64, u64), g17d, sig| {
            cmd::encode_sksm_kick_entry(
                ke, 32, 2, ts, prev, pipe, deps, v.0, v.1, v.2, 32, 6, true, g17d, sig, false,
            );
        };
        for (pipe, cls) in [(false, 1u64), (true, 2)] {
            kick(&mut ke, 9, 8, pipe, &[], (0, 0, 0), false, false);
            check_words!(rd64, &ke; 0x180 => cls);
        }
        let vas = (0xffff_fc20_0010_0000, 0x70_0404_0000, 0xffff_fc20_0020_0000);
        kick(&mut ke, 1, 0, true, &[], vas, false, true);
        checks!(rd64(&ke, 0) & (1u64 << 63) != 0);
        eqs!(rd64(&ke, 0x150) >> 43 => 39, rd64(&ke, 0x140) => 0);
        let ultra = cmd::SksmComputeArgs {
            kick_count: 5, num_clusters: 8, matrix_ops: false, g17d: true, ..margs
        };
        cmd::encode_sksm_compute_m5(&mut d, &ultra);
        let pre = ultra.preempt_gva;
        for (r, v) in [
            (0x1a4d0, pre + 0x1480), (0x1a4e8, pre + 0x1498), (0x1a458, 0x10c0_88fc),
            (0x1a540, 0x0000_0001_0000_0001), (0x0a731, 0),
        ] { eqs!(reg_val(&d, r) => Some(v)); }
        check_words!(rd64, &d; 0x004 => 0);
        check_words!(rd32, &d; 0xf70 => 5, 0xf20 => 1);
        kick(&mut ke, 6, 0, true, &[(40, 3, 2)], vas, true, false);
        check_words!(rd64, &ke; 0x138 => 1 << 6, 0x140 => 1 << 62, 0x180 => 2 | (1 << 2));
    }

    #[test]
    fn test_m5_render_kick_and_few_primitives() {
        let mut ke = [0u8; 0x200];
        let rkick = |ke: &mut [u8], fs, qid, ts, prev, deps: &[(u32, u64, u64)],
                     progs: [Option<(u64, u8)>; 4], g17d, parent_prev| {
            let (fw, low, ws) = if fs {
                (0xffff_fc20_0010_4000, 0x71_0008_4000, 0xffff_fc20_0020_0080)
            } else { (0xffff_fc20_0010_0000, 0x71_0008_0000, 0xffff_fc20_0020_0000) };
            cmd::encode_sksm_render_kick_entry(
                ke, true, fs, qid, 2, ts, prev, deps, fw, low, ws, 0,
                progs, g17d, parent_prev, false,
            );
        };
        let ta_p = [Some((0x60, 89)), None, None, None];
        let fs_p = [Some((0xa0, 86)), Some((0x7c0, 17)), Some((0xee0, 24)), Some((0x1600, 12))];
        rkick(&mut ke, false, 0, 1, 0, &[], ta_p, false, None);
        check_words!(rd64, &ke; 0x180 => 1, 0x140 => 0);
        rkick(&mut ke, false, 0, 2, 1, &[(1, 1, 2), (2, 7, 2)], ta_p, false, None);
        check_words!(rd64, &ke; 0x180 => 0x1a);
        rkick(&mut ke, true, 1, 1, 0, &[(0, 1, 1)], fs_p, false, Some(4));
        eqs!(rd64(&ke, 0x180) => 0xd, rd64(&ke, 0x020) & 0xffff_ffff => 0b11);
        rkick(&mut ke, true, 1, 6, 5, &[(0, 6, 1)], [None; 4], true, Some(4));
        eqs!(rd64(&ke, 0x180) => 1 | (3 << 2) | (1 << 4), rd64(&ke, 0x020) & 0xffff_ffff => 0b111,
            rd64(&ke, 0x038) => 4 | (1 << 40), rd64(&ke, 0x140) => 0);
        rkick(&mut ke, false, 0, 6, 5, &[], [None; 4], true, None);
        check_words!(rd64, &ke; 0x140 => 1 << 62);

        let (mut ta, mut fs) = (kbuf!(0x1000), kbuf!(0x3000));
        let ta_regs = |ta: &[u8]| descriptor_regs(ta, 0x60, rd32(ta, 0x768) as usize);
        for few in [false, true] {
            let pkt = uapi::drm_aurora_pkt_render {
                width_px: 256, height_px: 256, layers: 1, samples: 1, sample_size_bytes: 8,
                utile_width_px: 32, utile_height_px: 32, vdm_ctrl_stream_base: 0x10_1000_0000,
                render_flags: if few {
                    uapi::drm_aurora_render_flags_DRM_AURORA_RENDER_FEW_PRIMITIVES
                } else { 0 },
                ..Default::default()
            };
            let rargs = cmd::SksmRenderArgs {
                heapmeta_va: 0x10_0210_1000, ta_kick_ts: 1, fs_kick_ts: 1, pass_seq: 1,
                num_clusters: 2, gtp_va: [
                    0x10_0218_0000, 0x10_0238_0000, 0x10_02b8_0000, 0,
                    0x10_02b8_4000, 0x10_02b8_8000, 0x10_02b8_c000, 0x10_02b9_0000,
                ],
                ..render_args(&pkt)
            };
            cmd::encode_sksm_render_m5(&mut ta, &mut fs, &rargs);
            for (class, hint) in [
                (resources::MESH_CLASS_NONE, 0x00c0_c000u64),
                (resources::MESH_CLASS_MESH, 0x010a_c000),
                (resources::MESH_CLASS_TASK, 0x012b_4000),
            ] {
                cmd::encode_sksm_render_m5(
                    &mut ta, &mut fs, &cmd::SksmRenderArgs { mesh_class: class, ..rargs },
                );
                check_words!(rd64, &ta; 0x937 => hint);
            }
            cmd::encode_sksm_render_m5(
                &mut ta, &mut fs,
                &cmd::SksmRenderArgs { render_channel: 1, cluster_affinity: 1, ..rargs },
            );
            check_words!(rd64, &ta; 0x8be => 1, 0x18 => 2 | (1 << 32));
            check_words!(rd64, &fs; 0x2158 => 1);
            cmd::encode_sksm_render_m5(&mut ta, &mut fs, &rargs);
            let plain = ta_regs(&ta);
            checks!(!plain.iter().any(|&(r, _)| r == 0x1ca48));
            let storage = 0x10_8200_0000u64 | (0x200 << 48);
            cmd::encode_sksm_render_m5(&mut ta, &mut fs, &cmd::SksmRenderArgs {
                mesh_class: resources::MESH_CLASS_TASK, mesh_storage: storage, ..rargs
            });
            let bound = ta_regs(&ta);
            let at = ok!(bound.iter().position(|&(r, _)| r == 0x10799));
            eqs!(bound.len() => plain.len() + 1, *ok!(bound.get(at + 1)) => (0x1ca48, storage));
            cmd::encode_sksm_render_m5(&mut ta, &mut fs, &rargs);
            let (mut seg_ctrl, mut gtp1) = (u64::MAX, u64::MAX);
            for &(reg, val) in &ta_regs(&ta) {
                if reg == 0x1c890 { seg_ctrl = val; }
                if reg == 0x1c041 { gtp1 = val; }
            }
            if few { eqs!(seg_ctrl => 1, gtp1 => 0); }
            else { eqs!(seg_ctrl => 0x0020_0440); checks!(gtp1 != 0); }
            let fs_regs = descriptor_regs(&fs, 0xa0, rd32(&fs, 0x7a8) as usize);
            let first_16068 = fs_regs.iter().find(|&&(r, v)| r == 0x16068 && v != 0)
                .map_or(0, |&(_, v)| v);
            checks!(fs_regs.iter().any(|&(r, _)| r == 0x160a8));
            eqs!(fs_regs.len() => 92, first_16068 & 0xffff_ffff => 0x0003_6011,
                (rd64(&fs, 0x1fa8) >> 32) & 0x300 => 0x300);
        }
    }

    /* The first two parts of the main fragment list end behind the same writes on every board,
     * with and without 0x160a8. */
    #[test]
    fn test_m5_render_list_parts() {
        let pkt = uapi::drm_aurora_pkt_render {
            width_px: 1280, height_px: 720, layers: 1, samples: 1, sample_size_bytes: 8,
            utile_width_px: 32, utile_height_px: 32, vdm_ctrl_stream_base: 0x10_1000_0000,
            ..Default::default()
        };
        let (mut ta, mut fs) = (kbuf!(0x1000), kbuf!(0x3000));
        for (j813, g17p_regs, hal400) in [
            (false, false, false), (true, false, false), (true, true, false),
            (false, false, true), (true, false, true),
        ] {
            let args = cmd::SksmRenderArgs {
                num_clusters: 2, j813, g17p_regs, ..render_args(&pkt)
            };
            let (_, slots) = cmd::encode_sksm_render_m5_for(&mut ta, &mut fs, &args, hal400);
            let regs = descriptor_regs(&fs, 0xa0, rd32(&fs, 0x7a8) as usize);
            let [setup, launch, launch2, all] =
                [0x080, 0x082, 0x084, 0x088].map(|o| usize::from(rd16(&fs, o)));
            eqs!(all => regs.len(), launch2 => launch, slots[0] => Some((0x0a0, setup as u8)));
            checks!(setup < launch, launch < all);
            checks!(
                regs[setup - 1] == (if hal400 { 0x8131 } else { 0x01731 }, 1),
                regs[setup..launch] == [(0x0a741, 0), (0x16020, 1)],
                if j813 && !hal400 {
                    regs[launch..] == [(0x16068, 0x4_0000)]
                } else {
                    regs[launch..] == [(0x160a8, 0x20), (0x16068, 0x4_0000)]
                },
            );
        }
    }

    #[test]
    fn test_m5_render_template() {
        use template::{Path, FRAGMENT_BYTES, TA_BYTES};
        let st = |usc_offset, rsrc_spec| uapi::drm_aurora_usc_stage {
            usc_offset, rsrc_spec, ..Default::default()
        };
        let pkt = |vdm: u64, clear: u32, usc: u32| uapi::drm_aurora_pkt_render {
            width_px: 1920, height_px: 1080, layers: 1, samples: 1, sample_size_bytes: 8,
            utile_width_px: 32, utile_height_px: 32, vdm_ctrl_stream_base: vdm,
            isp_scissor_base: vdm + 0x100, isp_dbias_base: vdm + 0x200,
            isp_oclqry_base: vdm + 0x300, depth_base: 0x10_0400_0000,
            stencil_base: 0x10_0500_0000, zls_ctrl: 0x8_c000, depth_clear_value: clear,
            isp_bgobjvals: clear >> 24, bg: st(usc, 0x41), eot: st(usc + 0x40, 0x42),
            partial_bg: st(usc + 0x80, 0x43), partial_eot: st(usc + 0xc0, 0x44),
            ..Default::default()
        };
        fn args(p: &uapi::drm_aurora_pkt_render, n: u64, slot: u64) -> cmd::SksmRenderArgs<'_> {
            cmd::SksmRenderArgs {
                kick_record_va: 0xffff_fc20_0031_0000 + n * 0x100,
                scene_va: 0xffff_fc20_0032_0480 + n * 0x40,
                pm_scratch: 0x0204_0040 + n, pm_metric: 0x0202_0041 + n,
                tilemap_va: 0x10_0210_0000 + n * 0x4000,
                layermeta_va: 0x10_0210_1000 + n * 0x4000,
                heapmeta_va: 0x10_0210_2000 + n * 0x4000,
                deflake_va: 0x10_0208_0000 + n * 0x1_0000,
                ta_status_va: 0x10_0208_4000 + n * 0x40, fs_status_va: 0x10_0208_8000 + n * 0x40,
                fs_status_fw_va: 0xffff_fc20_0033_8000 + n * 0x40,
                aux_fb_va: 0x10_0208_c000 + n * 0x100,
                ta_usage_fw_va: 0xffff_fc20_0033_4000 + n * 0x20,
                fs_usage_fw_va: 0xffff_fc20_0033_8000 + n * 0x20,
                timestamp_va: 0xffff_fc20_0034_0000 + n * 0x20,
                ta_desc_low_va: 0x71_0008_0000 + slot * 0x8000,
                fs_desc_low_va: 0x71_0008_4000 + slot * 0x8000,
                ordinal: n, ta_kick_ts: 0x100 + n, fs_kick_ts: 0x100 + n, pass_seq: n as u8,
                stamp_val: 0x100 + n as u32, num_clusters: 2, fragment_busy: n % 2 == 1,
                fs_aux_control: if n % 2 == 1 { 0 } else { 3 },
                work_state_word: 0x40 + n as u32, ta_ids: 0x5_0000_0007 + (n << 32),
                fs_ids: 0x5_0000_0006 + (n << 32), ..render_args(p)
            }
        }
        let slot_mem = |fill: u8| -> KVec<u8> { kbuf!(TA_BYTES + FRAGMENT_BYTES, fill) };
        let encode = |st: &mut KVec<u8>, slot, a: &cmd::SksmRenderArgs<'_>,
                      tpl: &mut template::TemplateSlot| -> Option<Path> {
            let (t, f) = st.as_mut_slice().split_at_mut(TA_BYTES);
            Some(template::encode(ok!(t.try_into()), ok!(f.try_into()), slot, a, tpl).1)
        };
        let full = |a: &cmd::SksmRenderArgs<'_>| -> KVec<u8> {
            let mut st = slot_mem(0);
            let (t, f) = st.as_mut_slice().split_at_mut(TA_BYTES);
            cmd::encode_sksm_render_m5(t, f, a);
            st
        };
        let (p0, p1, p2) = (
            pkt(0x10_1000_0000, 0x3f80_0000, 0x400), pkt(0x10_1100_0000, 0x1200_0000, 0x800),
            pkt(0x10_1200_0000, 0x3f00_0000, 0xc00),
        );
        let mut tpl = ok!(template::TemplateSlot::new());
        let (mut s1, a2) = (slot_mem(0), args(&p2, 2, 1));
        eqs!(encode(&mut slot_mem(0), 0, &args(&p0, 0, 0), &mut tpl) => Some(Path::Full),
            encode(&mut s1, 1, &args(&p1, 1, 1), &mut tpl) => Some(Path::Verified));
        checks!(s1 == full(&args(&p1, 1, 1)));
        eqs!(encode(&mut s1, 1, &a2, &mut tpl) => Some(Path::Patched));
        let want = full(&a2);
        let (mut z, mut f, mut stock) = (slot_mem(0), slot_mem(0xff), slot_mem(0));
        checks!(s1 == want);
        eqs!(encode(&mut z, 1, &a2, &mut tpl) => Some(Path::Patched),
            encode(&mut f, 1, &a2, &mut tpl) => Some(Path::Patched));
        let mut mark = |at, len| { for b in stock.iter_mut().skip(at).take(len) { *b = 1; } };
        for (at, len) in [
            (0x04, 8), (0x10, 8), (0x28, 8), (0x760, 8), (0x7a0, 4), (0x7a4, 4), (0x7a8, 8),
            (0x7b0, 2), (0x7d6, 8), (0x86e, 4), (0x8b6, 4), (0x8be, 4), (0x8c2, 4), (0x8c6, 8),
            (0x8ce, 8), (0x8fe, 8), (0x906, 8), (0x937, 8), (0x93f, 8),
        ] { mark(at, len); }
        for (at, len) in [
            (0x04, 8), (0x20, 8), (0x30, 8), (0x40, 8), (0x90, 1), (0x7a0, 8), (0xec0, 8),
            (0x15e0, 8), (0x1d00, 8), (0x1d20, 8), (0x1d30, 8), (0x1d40, 8),
            (0x1d58 + 18 * 16 + 8, 8), (0x1d58 + 21 * 16 + 8, 8), (0x1f7c, 8), (0x1f9c, 8),
            (0x1fa8, 8), (0x2108, 4), (0x2150, 4), (0x2158, 8), (0x2160, 8), (0x2168, 8),
            (0x2198, 8), (0x21a0, 8), (0x21d9, 8),
        ] { mark(TA_BYTES + at, len); }
        let programs: [(usize, &[u32]); 5] = [
            (0x60, &[
                0x1c039, 0x1c9c8, 0x1c031, 0x1c9c0, 0x10111, 0x1c9b0, 0x1c880, 0x1c880,
                0x10119, 0x1c9b8, 0x1c950, 0x1c079, 0x1c9d8, 0x1ca30, 0x16c39, 0x1c910,
                0x1ca10, 0x014a1, 0x0a349, 0x10209, 0x1c9f0, 0x14320, 0x14318,
            ]),
            (TA_BYTES + 0xa0, &[
                0x15381, 0x153b9, 0x15371, 0x16098, 0x15301, 0x15309, 0x15311, 0x16429,
                0x16060, 0x16461, 0x16090, 0x160e0, 0x01499, 0x0a341, 0x1ca28, 0x0a741,
                0x10211, 0x10420, 0x14080,
            ]),
            (TA_BYTES + 0x7c0, &[0x15381, 0x153b9]),
            (TA_BYTES + 0xee0, &[0x15381, 0x153b9, 0x15371, 0x15309]),
            (TA_BYTES + 0x1600, &[0x15371, 0x15309, 0x153b9]),
        ];
        for (base, regs) in programs {
            let mut taken = [false; 32];
            for i in 0..rd32(&want, base + 0x708) as usize {
                let reg = rd32(&want, base + i * 12);
                if let Some((_, t)) =
                    regs.iter().zip(taken.iter_mut()).find(|(r, t)| **r == reg && !**t)
                { *t = true; mark(base + i * 12 + 4, 8); }
            }
            checks!(taken.iter().take(regs.len()).all(|&t| t));
        }
        checks!(z.iter().zip(f.iter()).map(|(a, b)| u8::from(a == b)).eq(stock.iter().copied()));
        for (forget, slot, a) in [(false, 2, args(&p0, 3, 2)), (true, 1, args(&p1, 4, 1))] {
            if forget { tpl.forget_slots(); }
            let mut s = slot_mem(0xee);
            eqs!(encode(&mut s, slot, &a, &mut tpl) => Some(Path::Patched));
            checks!(s == full(&a));
        }
        let wide = uapi::drm_aurora_pkt_render { width_px: 2560, ..p1 };
        eqs!(encode(&mut s1, 1, &args(&wide, 5, 1), &mut tpl) => Some(Path::Full));
    }

    #[test]
    fn test_m5_tvb_proactive_promotion() {
        use crate::queue::{
            m5_tvb_should_latch as latch, m5_tvb_should_promote as prom,
            M5_TVB_PROMOTE_THRESHOLD_PAGES as THRESH,
        };
        eqs!(THRESH => (cmd::M5_TVB_BLOCKS * cmd::M5_PB_BLOCK_PAGES * 3 / 4) as u32);
        checks!(!latch(THRESH - 1, 1280, 720), latch(THRESH, 64, 64),
            latch(0, 1920, 1080), latch(0, 2560, 1440));
        let (mut drn, mut ndef, mut ndrn) = (0u32, 0u32, 0u32);
        checks!(prom(true, false, 1, 0, || false, || { drn += 1; true }));
        for (l, p, s, i) in [(false, false, 1, 0), (true, true, 1, 0),
            (true, false, 0, 0), (true, false, 1, 1)] {
            checks!(!prom(l, p, s, i, || { ndef += 1; false }, || { ndrn += 1; true }));
        }
        checks!(!prom(true, false, 1, 0, || true, || { ndrn += 1; true }),
            !prom(true, false, 1, 0, || false, || false));
        eqs!(drn => 1, ndef => 0, ndrn => 0);
    }

    /// Compute behind a Classic render waits for its fragment stamp alone, and for its job too
    /// (+0x3c) only around InitBM.
    #[test]
    fn test_classic_fs_compute_barrier_type() {
        let record = |producer_initbm, initbm_live| {
            let mut b = [0xffu8; 0x40];
            let hold = queue::classic_fs_compute_hold(producer_initbm, initbm_live);
            cmd::encode_classic_barrier(&mut b, 0xffff_ff80_0012_3400, 0x500, 1, 0x700, hold);
            b
        };
        let word = |b: &[u8; 0x40], at: usize| {
            u32::from_le_bytes([b[at], b[at + 1], b[at + 2], b[at + 3]])
        };
        let stamp_only = record(false, false);
        eqs!(word(&stamp_only, 0) => 4, word(&stamp_only, 0x14) => 0x500,
             word(&stamp_only, 0x20) => 1, word(&stamp_only, 0x24) => 0x700,
             word(&stamp_only, 0x3c) => 0);
        for (producer_initbm, initbm_live) in [(true, false), (false, true), (true, true)] {
            let held = record(producer_initbm, initbm_live);
            eqs!(word(&held, 0x3c) => 1);
            checks!(held[..0x3c] == stamp_only[..0x3c]);
        }
    }

    #[test]
    fn test_sksm_policy_matches_stock() {
        use uapi::{
            drm_aurora_queue_priority_DRM_AURORA_PRIORITY_HIGH as HIGH,
            drm_aurora_queue_priority_DRM_AURORA_PRIORITY_LOW as LOW,
            drm_aurora_queue_priority_DRM_AURORA_PRIORITY_MEDIUM as MEDIUM,
            drm_aurora_queue_priority_DRM_AURORA_PRIORITY_REALTIME as REALTIME,
        };
        for (p, m5, want) in [
            (HIGH, false, (1, 2, 0x0f, 0x2000)), (MEDIUM, false, (2, 2, 0x0f, 0x2000)),
            (LOW, false, (3, 2, 0x0f, 0x2000)), (HIGH, true, (1, 0, 20, 8192)),
            (MEDIUM, true, (2, 2, 4, 8192)), (LOW, true, (3, 0, 20, 8192)),
        ] {
            let s = ok!(cmd::SksmPolicy::of(p, m5));
            eqs!((s.prio, s.policy, s.qos_class, s.qos_share) => want);
        }
        checks!(cmd::SksmPolicy::of(REALTIME, false).is_err());
        let med = ok!(cmd::SksmPolicy::of(MEDIUM, true));
        let hi = ok!(cmd::SksmPolicy::of(HIGH, true));
        let (mut rec, mut g17p) = ([0u8; 0x80], [0u8; 0xc0]);
        cmd::encode_sksm_queue_record(&mut rec, true, 1, 2, 3, 4, &med, 7);
        check_words!(rd32, &rec; 0x28 => 2, 0x2c => 2, 0x3c => 2);
        eqs!((&rec[0x30..0x36], rd32(&rec, 0x34) >> 16) => (&[0u8; 6][..], 0xffff));
        rec[0x40..0x44].copy_from_slice(&5u32.to_le_bytes());
        cmd::put_sksm_queue_record_policy(&mut rec, true, &med); eqs!(rd32(&rec, 0x40) => 5);
        cmd::put_sksm_queue_record_policy(&mut rec, true, &hi);
        check_words!(rd32, &rec; 0x28 => 1, 0x3c => 0, 0x40 => u32::MAX);
        eqs!(&rec[0x30..0x38] => &[0, 0, 0, 0, 0xff, 0xff, 0xff, 0xff]);
        let low = ok!(cmd::SksmPolicy::of(LOW, false));
        cmd::encode_sksm_queue_record(&mut g17p, false, 1, 2, 3, 4, &low, 7);
        check_words!(rd32, &g17p; 0x28 => 3, 0x40 => 2, 0x48 => 7);
    }

    #[test]
    fn test_classic_qinfo_and_sched_ctx_encoders() {
        let (mut sctx, mut notif, mut qbuf) = ([0u8; 0x38], [0u8; 0x118], kbuf!(0x24c0));
        cmd::encode_classic_sched_ctx(&mut sctx);
        eqs!(sctx[0x00] => 0xff, sctx[0x01] => 0xff, sctx[0x05] => 0x01,
            sctx[0x26] => 0x02, sctx[0x33] => 0xff);
        cmd::encode_classic_notifier(&mut notif, 0xffff_fc20_0000_4000, 7);
        eqs!(rd64(&notif, 0x00) => 0xffff_fc20_0000_4000);
        check_words!(rd32, &notif; 0x24 => 7, 0x114 => 1);
        for (is_g15s, hdr) in [(false, 0x80u64), (true, 0x88u64)] {
            cmd::encode_classic_qinfo(&mut qbuf, is_g15s, 0xffff_fc20_0001_0000,
                0xffff_fc20_0002_0000, 0xffff_fc20_0003_0000, 0xffff_fc20_0004_0000,
                0xffff_fc20_0005_0000);
            check_words!(rd64, &qbuf; 0x18 => 0xffff_fc20_0004_0000 + hdr,
                0x78 => 0xffff_fc20_0005_0000, 0x80 => if is_g15s { 4 } else { 0 });
        }
    }

    #[test]
    fn test_isp_bgobjvals() {
        let mut pkt = uapi::drm_aurora_pkt_render { isp_bgobjvals: 0x5a, ..Default::default() };
        eqs!(cmd::isp_bgobjvals(&pkt) => 0x35a);
        pkt.isp_bgobjvals = 0x0012_345a; eqs!(cmd::isp_bgobjvals(&pkt) => 0x0012_345a);
    }

    #[test]
    fn test_tvb_firmware_step_and_budget() {
        for (m5, slots, bytes) in [
            (true, cmd::PbLayout::new(true, 24 << 30).slots, 0x80000u64),
            (false, cmd::G17P_PB_BLOCK_SLOTS, 0x20000),
        ] {
            let lay = tvb::Layout::new(cmd::PbLayout::new(m5, 24 << 30));
            let (lim, room) = (128u64 << 20, (128u64 << 20) - (128u64 << 20) / 8);
            eqs!(lay.step(48, room - 10 * bytes, lim) => 10,
                lay.step(48, room - 10 * bytes + 1, lim) => 0,
                lay.step(48, u64::MAX, lim) => 0, lay.step(48, 0, 0) => 10,
                lay.step(slots - 4, room - 3 * bytes, lim) => 3,
                lay.step(slots - 1, 0, lim) => 0, lay.step(slots, 0, lim) => 0);
        }
    }

    #[test]
    fn test_tvb_firmware_append() {
        let m5_pb = cmd::PbLayout::new(true, 24 << 30);
        for (m5, size, slots, table, ctl, stride) in [
            (true, m5_pb.bytes(), m5_pb.slots, 0x4000, 0x300, 17u32),
            (false, 0x48000, 0xd1a, 0x40000, 0x20000, 5),
        ] {
            let lay = tvb::Layout::new(cmd::PbLayout::new(m5, 24 << 30));
            let gva = target::target_arena_start(m5, false);
            let first = ((gva - 0x10_0000_0000) / 0x8000) as u32;
            let (mut words, total) = (wire_buf_u32(size / 4, 0xfeed_beef), slots - 3);
            let (before, after) = ([total, total, total - 8], [total, total, total - 2]);
            for (i, &w) in after.iter().enumerate() { *ok!(words.get_mut(ctl / 4 + i)) = w as u32; }
            let pb = fw::FwObj::kunit_view(words.as_mut_ptr().cast(), size, true);
            let (mut exts, mut pend) = (ok!(KVec::with_capacity(1, GFP_KERNEL)), Some(gva));
            let append = ok!(lay.plan(before, after, gva, 10));
            checks!(append.commit(&pb, &mut pend, &mut exts), pend.is_none());
            eqs!(exts.first() => Some(&gva), words[ctl / 4] => 7,
                words[ctl / 4 + 1] => 7, words[ctl / 4 + 2] => after[2] as u32);
            for i in 0..10 {
                let s = (total + i) % slots;
                eqs!(words[table / 4 + s * 2] => first + i as u32 * stride,
                    words[table / 4 + s * 2 + 1] => 0);
            }
            for at in [table + 7 * 8, table + (total - 1) * 8, 0x8000, 0x34, 0x3c, 0x40, 0x54] {
                eqs!(words[at / 4] => 0xfeed_beef);
            }
        }
    }

    #[test]
    fn test_tvb_firmware_request_identity() {
        let mut req = fw::TvbGrowReq { token: 52, vm_slot: 7, buffer_slot: 3, counter: 0x1234,
            subpipe: 2, halt_count: 0x1_0000_0003 };
        checks!(req.current(true, req.halt_count), !req.current(false, req.halt_count),
            !req.current(true, req.halt_count + 1),
            req.matches(52, 7), !req.matches(52, 8), !req.matches(53, 7));
        eqs!(tvb::pair(3) => Some(1));
        for s in [0, 1, 2 + fw::SKSM_RENDER_GRAPH_SLOTS as u32, u32::MAX] {
            checks!(tvb::pair(s).is_none());
        }
        req.vm_slot = -1; checks!(req.matches(52, 8), !req.matches(53, 8));
        for grew in [true, false] {
            let mut reply = [0u8; 64]; req.reply(&mut reply, grew);
            let exp = [abi::DEVCTL_TVB_GROW_REPLY, u32::from(grew), 3, u32::MAX, 0x1234, 2, 3, 1];
            for (i, w) in exp.into_iter().enumerate() { eqs!(rd32(&reply, 4 * i) => w); }
        }
    }

    #[test]
    fn test_tvb_firmware_unknown_and_backpressure() {
        let mut q = ok!(KBox::new(fw::TvbGrowQueue::new(), GFP_KERNEL));
        let mut req = fw::TvbGrowReq { buffer_slot: 2, vm_slot: -1, ..Default::default() };
        checks!(q.owner(req).is_none());
        req.buffer_slot = u32::MAX; checks!(q.owner(req).is_none());
        for c in 0..31 { req.counter = c; checks!(q.enqueue(req), q.enqueue(req)); }
        req.counter = 31;
        #[repr(align(8))]
        struct Slot(abi::FwEventRecord);
        let mut rec = Slot(abi::FwEventRecord {
            tag: abi::EVENT_TAG_TVB_GROW.to_le(), words: [0; 17] });
        rec.0.words[2] = req.counter.to_le();
        let (mut cons, mut consumer) = (255, 255u32.to_le());
        for full in [true, false] {
            // SAFETY: the aligned slot and cursor are private to this test.
            let ev = unsafe {
                fw::take_event(&rec.0, &mut consumer, &mut cons, false, |r| q.enqueue(r))
            };
            eqs!(ev.is_none() => full, cons => if full { 255 } else { 0 },
                u32::from_le(consumer) => cons);
            if full { checks!(q.finish()); }
        }
        checks!(!q.finish());
    }

    #[test]
    fn test_tvb_firmware_race_rollback() {
        for m5 in [true, false] {
            let lay = tvb::Layout::new(cmd::PbLayout::new(m5, 24 << 30));
            let (gva, before) = (target::target_arena_start(m5, false), [48, 48, 40]);
            checks!(lay.plan(before, [48, 48, 48], gva, 10).is_some(),
                lay.plan([1, 1, 2], [1, 1, 2], gva, 1).is_none(),
                lay.plan(before, before, target::target_arena_end(m5, false), 1).is_none());
            for after in [[49, 49, 40], [48, 47, 40], [48, 48, 39], [48, 48, 49]] {
                checks!(lay.plan(before, after, gva, 10).is_none());
            }
            let mut words = wire_buf_u32(0x48000 / 4, 0);
            let pb = fw::FwObj::kunit_view(words.as_mut_ptr().cast(), 0x48000, true);
            let (mut exts, mut pend) = (KVec::new(), Some(gva));
            let append = ok!(lay.plan(before, before, gva, 10));
            checks!(!append.commit(&pb, &mut pend, &mut exts),
                exts.is_empty(), words.iter().all(|&v| v == 0));
            eqs!(pend => Some(gva));
        }
    }

    #[test]
    fn test_pb_growth_matches_stock() {
        use crate::abi::put_u32;
        use cmd::{
            G17P_PB_BLOCK_SLOTS as SLOTS, G17P_PB_BLOCK_TABLE as BT, G17P_PB_CONTROL as CTL,
            SksmPbGrowth,
        };
        let mut blocks: KVec<u64> = ok!(KVec::with_capacity(112, GFP_KERNEL));
        for i in 0..48u64 { ok!(blocks.push(0x10_02e0_0000 + i * 0x28000, GFP_KERNEL)); }
        for i in 0..64u64 { ok!(blocks.push(0x10_4200_8000 + i * 0x28000, GFP_KERNEL)); }
        let lay = cmd::PbLayout::new(false, 24 << 30);
        let graph = |n| {
            let mut out = wire_buf(0x48000);
            pb_graph_enc(&mut out, lay, 0x10_0202_0000, ok!(blocks.get(..n))); out
        };
        let (fresh, add) = (graph(112), ok!(blocks.get(48..)));
        let mut g = graph(48);
        let r = ok!(cmd::encode_sksm_pb_growth(&mut g, 48, add, true));
        eqs!(r => SksmPbGrowth { total: 112, pages: Some(448) });
        for o in [CTL, CTL + 4] { put_u32(&mut g, o, r.total); }
        checks!(g[..] == fresh[..]);
        let (mut g, mut before) = (graph(48), graph(48));
        put_u32(&mut g, CTL + 8, 5); put_u32(&mut before, CTL + 8, 5);
        eqs!(ok!(cmd::encode_sksm_pb_growth(&mut g, 48, add, false)) =>
            SksmPbGrowth { total: 112, pages: None });
        checks!(ok!(g.get(..BT + 48 * 8)) == ok!(before.get(..BT + 48 * 8)),
            ok!(g.get(BT + 48 * 8..BT + 112 * 8)) == ok!(fresh.get(BT + 48 * 8..BT + 112 * 8)),
            ok!(g.get(BT + 112 * 8..)) == ok!(before.get(BT + 112 * 8..)));
        let mut g = graph(48);
        for s in 0xcd0..0xd10usize { put_u32(&mut g, BT + s * 8, 0x10 * s as u32); }
        for (o, v) in [(CTL, 0xd10), (CTL + 4, 0xd10), (CTL + 8, 0xcd0)] { put_u32(&mut g, o, v); }
        let r = ok!(cmd::encode_sksm_pb_growth(&mut g, 64, add, true));
        let fnew = rd32(&fresh, BT + 48 * 8);
        eqs!(r => SksmPbGrowth { total: 0x36, pages: Some(512) });
        check_words!(rd32, &g; BT + 0xd19 * 8 => fnew + 9 * 5, BT => fnew + 10 * 5,
            0x8000 => 0xcd00, 0x8000 + 63 * 16 + 12 => 0x10 * 0xd0f + 3,
            0x8000 + 64 * 16 => fnew, 0x8000 + 127 * 16 + 12 => fnew + 63 * 5 + 3,
            0x34 => 512, 0x3c => 0x36, 0x40 => 0xcd0, 0x54 => 511);
        let oob = 0x0f_ffff_8000u64.wrapping_sub(*ok!(blocks.get(48)));
        for (tot, com, rd, skew, err) in [
            (0xd00, 0xd00, 0, 0, ENOSPC), (48, 47, 0, 0, EINVAL),
            (SLOTS as u32, SLOTS as u32, 0, 0, EINVAL), (48, 48, SLOTS as u32, 0, EINVAL),
            (48, 48, 0, 0x4000, EINVAL), (48, 48, 0, oob, EINVAL),
        ] {
            let (mut g, mut want) = (graph(48), graph(48));
            for (o, v) in [(CTL, tot), (CTL + 4, com), (CTL + 8, rd)] { put_u32(&mut g, o, v); }
            want[..].copy_from_slice(&g);
            let mut added = [0u64; 64];
            for (a, &b) in added.iter_mut().zip(add.iter()) { *a = b.wrapping_add(skew); }
            eqs!(cmd::encode_sksm_pb_growth(&mut g, 48, &added, true) => Err(err));
            checks!(g[..] == want[..]);
        }
    }

    #[test]
    fn test_pb_growth_counts_listed_blocks() {
        const BASE: usize = cmd::G17P_TVB_BLOCKS;
        const CTL: usize = cmd::G17P_PB_CONTROL;
        let lay = cmd::PbLayout::new(false, 24 << 30);
        let base: [u64; BASE] = core::array::from_fn(|i| 0x10_02e0_0000 + i as u64 * 0x28000);
        let added: [u64; 64] = core::array::from_fn(|i| 0x10_4200_8000 + i as u64 * 0x28000);
        /* Firmware took `taken` blocks of the drained heap. Growth accepts that, so the header has
         * to count the blocks in the page list, not the blocks the heap owns. */
        for taken in 0..=BASE as u32 {
            let mut pb = wire_buf(lay.bytes());
            pb_graph_enc(&mut pb, lay, 0x10_0202_0000, &base);
            abi::put_u32(&mut pb, CTL + 8, taken);
            let pages = (BASE as u32 + 64 - taken) * 4;
            eqs!(ok!(cmd::encode_sksm_pb_growth(&mut pb, BASE, &added, true)) =>
                cmd::SksmPbGrowth { total: BASE as u32 + 64, pages: Some(pages) });
            check_words!(rd32, &pb; 0x34 => pages, 0x54 => pages - 1);
            let entry = |i: u32| rd32(&pb, cmd::G17P_PB_PAGE_LIST + i as usize * 4);
            checks!((0..pages).all(|i| entry(i) != 0));
            eqs!(entry(pages - 1) => ((added[63] - 0x10_0000_0000) / 0x8000) as u32 + 3);
        }
    }

    #[test]
    fn test_pb_growth_leaves_out_older_list() {
        const BASE: usize = cmd::G17P_TVB_BLOCKS;
        const CTL: usize = cmd::G17P_PB_CONTROL;
        let lay = cmd::PbLayout::new(false, 24 << 30);
        let base: [u64; BASE] = core::array::from_fn(|i| 0x10_02e0_0000 + i as u64 * 0x28000);
        let first: [u64; 64] = core::array::from_fn(|i| 0x10_4200_8000 + i as u64 * 0x28000);
        let second: [u64; 19] = core::array::from_fn(|i| 0x10_6000_8000 + i as u64 * 0x28000);
        let mut pb = wire_buf(lay.bytes());
        pb_graph_enc(&mut pb, lay, 0x10_0202_0000, &base);
        /* Before the second growth, firmware took 30 of the 96 blocks. Growth adds only 19, so the
         * new page list is shorter than the older one and doesn't overwrite its last entries. */
        for (blocks, added, taken) in [(BASE, &first[..], 0), (BASE + 64, &second[..], 30)] {
            abi::put_u32(&mut pb, CTL + 8, taken);
            let grown = ok!(cmd::encode_sksm_pb_growth(&mut pb, blocks, added, true));
            let entry = |i: u32| rd32(&pb, cmd::G17P_PB_PAGE_LIST + i as usize * 4);
            /* The blocks are in address order, so a page that is listed twice breaks the order. */
            checks!((1..rd32(&pb, 0x34)).all(|i| entry(i) > entry(i - 1)));
            let total = (blocks + added.len()) as u32;
            eqs!(grown => cmd::SksmPbGrowth { total, pages: Some((total - taken) * 4) });
            for o in [CTL, CTL + 4] { abi::put_u32(&mut pb, o, total); }
        }
        checks!(rd32(&pb, cmd::G17P_PB_PAGE_LIST + 85 * 4 * 4) != 0);
    }

    #[test]
    fn test_m5_tvb_initial_size_and_pb_header() {
        let slice = queue::sksm_render_compact_slice(true, false);
        for pair in 0..fw::SKSM_RENDER_GRAPH_SLOTS as u32 {
            let lay = queue::SksmRenderLayout::new(cmd::PbLayout::new(true, 24 << 30), pair);
            let g17 = queue::SksmRenderLayout::new(cmd::PbLayout::new(false, 24 << 30), pair);
            let (va, len) = lay.range(queue::RendObj::Tvb);
            let base = queue::SKSM_RENDER_COMPACT_BASE + u64::from(pair) * slice;
            eqs!(lay.tvb_geometry() => (cmd::M5_TVB_BLOCKS, 0x80000, 0x88000),
                lay.tvb_bytes() => cmd::M5_TVB_BLOCKS * 0x80000,
                va => base + 0x01c0_0000,
                len => (cmd::M5_TVB_BLOCKS as u64 - 1) * 0x88000 + 0x80000,
                g17.tvb_geometry() => (cmd::G17P_TVB_BLOCKS, 0x20000, 0x28000));
            checks!(va + len <= base + slice);
            for &(o, n) in &lay.client_ranges() {
                if n != 0 && (o, n) != (va, len) && (base..base + slice).contains(&o) {
                    checks!(o + n <= va || o >= va + len);
                }
            }
        }
        let lay = cmd::PbLayout::new(true, 24 << 30);
        eqs!((lay.slots, lay.slots / 3) => (2475, 825),
            (lay.pages_off, lay.page_bytes) => (0xc000, 0x28000));
        for (ram, slots) in [(16 << 30, 1650), (u64::MAX, 2673), (0, 66)] {
            eqs!(cmd::PbLayout::new(true, ram).slots => slots);
        }
        let (n, mut blocks) = (cmd::M5_TVB_BLOCKS, [0u64; 48]);
        for (i, b) in blocks.iter_mut().take(n).enumerate() {
            *b = 0x10_03c0_0000 + i as u64 * 0x88000;
        }
        let mut pb = wire_buf_fill(lay.bytes(), 0xee);
        pb_graph_enc(&mut pb, lay, 0x10_0203_0000, ok!(blocks.get(..n)));
        let pages = (n * 16) as u32;
        check_words!(rd32, &pb; 0x30 => 0x28000, 0x34 => pages, 0x38 => 2475, 0x3c => n as u32,
            0x54 => pages - 1, 0x58 => 0x80000, 0x7c => 2475 * 16, 0x80 => 825 * 16,
            0x300 => n as u32, 0x304 => n as u32, 0x308 => 0, 0x360 => 1);
        checks!(rd32(&pb, 0x34) < rd32(&pb, 0x80) && rd32(&pb, 0x80) < rd32(&pb, 0x7c),
            rd32(&pb, 0x7c) as usize * 4 <= rd32(&pb, 0x30) as usize);
        for slot in 0..lay.slots {
            let first = if slot < n {
                ((*ok!(blocks.get(slot)) - 0x10_0000_0000) / 0x8000) as u32
            } else { 0 };
            check_words!(rd32, &pb; 0x4000 + slot * 8 => first, 0x4000 + slot * 8 + 4 => 0);
            for p in 0..16usize {
                let w = if slot < n { first + p as u32 } else { 0 };
                eqs!(rd32(&pb, lay.pages_off + (slot * 16 + p) * 4) => w);
            }
        }
        checks!(pb[lay.pages_off + 2475 * 16 * 4..].iter().all(|&b| b == 0),
            pb[0x4000 + 2475 * 8..lay.pages_off].iter().all(|&b| b == 0));
    }

    #[test]
    fn test_m5_idle_growth() {
        const BASE: usize = cmd::M5_TVB_BLOCKS;
        const N: u32 = BASE as u32;
        const LAYOUT: cmd::PbLayout = cmd::PbLayout::new(true, 24 << 30);
        const SLOTS: u32 = LAYOUT.slots as u32;
        for (peak, cur, want) in [
            (128, BASE, None), (129, BASE, Some(25)), (512, BASE, Some(96)), (768, 96, None),
            (769, 96, Some(145)), (u32::MAX, 145, Some(825)), (u32::MAX, 825, None),
        ] { eqs!(LAYOUT.m5_idle_target(peak, cur) => want); }
        for (inv, b, want) in [
            ([N, N, 0, 0], BASE, true), ([N, N, 1, 0], BASE, true),
            ([1, 1, SLOTS + 1 - 96, 0], 96, true), ([1, 1, SLOTS + 1 - N, 0], BASE, true),
            ([N, N - 1, 0, 0], BASE, false), ([N, N, 0, 1], BASE, false),
            ([N, N, SLOTS - 1, 0], BASE, false), ([N, N, SLOTS, 0], BASE, false),
            ([SLOTS, SLOTS, SLOTS - N, 0], BASE, false),
        ] { eqs!(LAYOUT.m5_idle_inventory(inv, b) => want); }
        let mut pb = wire_buf(LAYOUT.bytes());
        let (h, list) = pb.split_at_mut(LAYOUT.pages_off);
        for (blocks, gva, read, n, total) in [
            (0, 0x10_03c0_0000, 2465, BASE, 6), (BASE, 0x10_8200_0000, 2465, 96, 86),
            (96, 0x10_a000_0000, 2465, 825, 815), (0, 0x10_03c0_0000, 0, BASE, N),
        ] {
            let addrs = (0..n - blocks).map(|i| gva + i as u64 * 0x88000);
            let (cur, pages) = LAYOUT.m5_idle_heap(h, blocks, addrs, read,
                |i, p| abi::put_u32(list, i * 4, p));
            abi::put_u32(h, 0x300, cur); eqs!((cur, pages) => (total, n as u32 * 16));
            check_words!(rd32, h; 0x34 => pages, 0x3c => total,
                0x40 => read as u32, 0x54 => pages - 1);
            for i in 0..LAYOUT.slots {
                let first = if i < BASE { 0x780 + i * 17 } else if i >= n { 0 }
                    else if i < 96 { 0x10400 + (i - BASE) * 17 } else { 0x14000 + (i - 96) * 17 };
                eqs!(rd32(h, 0x4000 + (read + i) % LAYOUT.slots * 8) => first as u32);
                if i < LAYOUT.slots / 3 {
                    for p in 0..16 {
                        let w = if i < n { (first + p) as u32 } else { 0 };
                        eqs!(rd32(list, (i * 16 + p) * 4) => w);
                    }
                }
            }
        }
        let (tot, pages) = LAYOUT.m5_idle_heap(h, BASE, [0x10_8200_0000].into_iter(), 1,
            |i, p| abi::put_u32(list, i * 4, p));
        eqs!((tot, pages) => (N + 1, N * 16));
        check_words!(rd32, list; 0 => 0x780 + 17, (BASE - 1) * 16 * 4 => 0x10400);
    }

    #[test]
    fn test_m5_growth_counts_listed_blocks() {
        const BASE: usize = cmd::M5_TVB_BLOCKS;
        let lay = cmd::PbLayout::new(true, 24 << 30);
        let base: [u64; BASE] = core::array::from_fn(|i| 0x10_03c0_0000 + i as u64 * 0x88000);
        /* Firmware took `taken` blocks of the drained heap. Growth accepts that, so the header has
         * to count the blocks in the page list, not the blocks the heap owns. */
        for taken in 0..=BASE as u32 {
            let mut pb = wire_buf(lay.bytes());
            pb_graph_enc(&mut pb, lay, 0x10_0202_0000, &base);
            let (h, list) = pb.split_at_mut(lay.pages_off);
            for (o, v) in [(0x308, taken), (0x360, 0)] { abi::put_u32(h, o, v); }
            checks!(lay.m5_idle_inventory([0x300, 0x304, 0x308, 0x360].map(|o| rd32(h, o)), BASE));
            eqs!(lay.m5_listed_blocks(rd32(h, 0x300), taken) => BASE - taken as usize);
            let added = (0..61usize).map(|i| 0x10_8200_0000 + i as u64 * 0x88000);
            let (_, pages) = lay.m5_idle_heap(h, BASE, added, taken as usize,
                |i, p| abi::put_u32(list, i * 4, p));
            check_words!(rd32, h; 0x34 => pages, 0x54 => pages - 1);
            checks!((0..pages as usize).all(|i| rd32(list, i * 4) != 0));
            eqs!(pages => (BASE as u32 + 61 - taken) * 16,
                rd32(list, (pages as usize - 1) * 4) => 0x10400 + 60 * 17 + 15);
        }
    }

    #[test]
    fn test_m5_growth_leaves_out_older_list() {
        const BASE: usize = cmd::M5_TVB_BLOCKS;
        let lay = cmd::PbLayout::new(true, 24 << 30);
        let base: [u64; BASE] = core::array::from_fn(|i| 0x10_03c0_0000 + i as u64 * 0x88000);
        let mut pb = wire_buf(lay.bytes());
        pb_graph_enc(&mut pb, lay, 0x10_0202_0000, &base);
        let (h, list) = pb.split_at_mut(lay.pages_off);
        /* Before the second growth, firmware took 30 of the 77 blocks. Growth adds only 19, so the
         * new page list is shorter than the older one and doesn't overwrite its last entries. */
        for (blocks, gva, added, taken) in
            [(BASE, 0x10_8200_0000, 61, 0), (77, 0x10_a000_0000u64, 19usize, 30u32)] {
            for (o, v) in [(0x308, taken), (0x360, 0)] { abi::put_u32(h, o, v); }
            checks!(lay.m5_idle_inventory([0x300, 0x304, 0x308, 0x360].map(|o| rd32(h, o)), blocks));
            let new = (0..added).map(|i| gva + i as u64 * 0x88000);
            let (total, pages) = lay.m5_idle_heap(h, blocks, new, taken as usize,
                |i, p| abi::put_u32(list, i * 4, p));
            for o in [0x300, 0x304] { abi::put_u32(h, o, total); }
            /* The blocks are in address order, so a page that is listed twice breaks the order. */
            checks!((1..rd32(h, 0x34) as usize).all(|i| rd32(list, i * 4) > rd32(list, i * 4 - 4)));
            eqs!(pages => (blocks + added) as u32 * 16 - taken * 16);
        }
        checks!(rd32(list, 66 * 16 * 4) != 0);
    }

    #[test]
    fn test_pb_page_list_reseed() {
        for is_m5 in [false, true] {
            let lay = cmd::PbLayout::new(is_m5, 24 << 30);
            let (n, stride) = if is_m5 {
                (cmd::M5_TVB_BLOCKS, 0x88000u64)
            } else {
                (cmd::G17P_TVB_BLOCKS, 0x28000)
            };
            let mut blocks = [0u64; 48];
            for (i, b) in blocks.iter_mut().take(n).enumerate() {
                *b = 0x10_02e0_0000 + i as u64 * stride;
            }
            let blks = ok!(blocks.get(..n));
            let (mut fresh, mut graph) = (wire_buf(lay.bytes()), wire_buf(lay.bytes()));
            pb_graph_enc(&mut fresh, lay, 0x10_0202_0000, blks);
            graph.copy_from_slice(&fresh);
            ok!(graph.get_mut(lay.pages_off..lay.pages_off + lay.page_bytes)).fill(0xee);
            ok!(cmd::encode_sksm_pb_shrink(&mut graph, lay, blks)); checks!(graph[..] == fresh[..]);
            graph.fill(0xee); pb_graph_enc(&mut graph, lay, 0x10_0202_0000, blks);
            checks!(graph[..] == fresh[..]);
        }
    }

    #[test]
    fn test_sksm_pb_scene_reset_clears_partial_state_and_keeps_pointers() {
        let blks = [0x10_02e0_0000u64, 0x10_02e2_8000u64];
        for (is_m5, table_off) in [(false, 0x38000usize), (true, 0x400usize)] {
            let lay = cmd::PbLayout::new(is_m5, 24 << 30);
            let mut pb = wire_buf(lay.bytes());
            pb_graph_enc(&mut pb, lay, 0x10_0202_0000, &blks);
            let sc_off = table_off + cmd::SKSM_PB_FIRST_SCENE * cmd::SKSM_PB_SCENE_BYTES;
            let mut before = [0u8; cmd::SKSM_PB_SCENE_BYTES];
            before.copy_from_slice(&pb[sc_off..sc_off + cmd::SKSM_PB_SCENE_BYTES]);

            let scene: &mut [u8; cmd::SKSM_PB_SCENE_BYTES] =
                ok!((&mut pb[sc_off..sc_off + cmd::SKSM_PB_SCENE_BYTES]).try_into());
            // Simulate firmware partial-render mutations observed on T6041 (v26b123):
            // +0x10 scene page count, +0x48 used pages, +0x54 bit 3 (0x08) partial flag,
            // plus non-zero bytes across all firmware-mutable ranges.
            scene[0x10..0x28].fill(0xa5);
            scene[0x10..0x14].copy_from_slice(&0x1e8u32.to_le_bytes());
            scene[0x30..0x40].fill(0x5a);
            scene[0x48..0x4c].copy_from_slice(&0x208u32.to_le_bytes());
            scene[0x4c..0x54].copy_from_slice(&99u64.to_le_bytes());
            scene[0x54..0x80].fill(0xcc);
            scene[0x54..0x58].copy_from_slice(&0x08u32.to_le_bytes());

            cmd::reset_sksm_pb_scene(scene, 7);

            // Static host-initialized pointers must remain bit-identical.
            checks!(
                &scene[0x00..0x10] == &before[0x00..0x10],
                &scene[0x28..0x30] == &before[0x28..0x30],
                &scene[0x40..0x48] == &before[0x40..0x48],
                scene[0x10..0x28].iter().all(|&b| b == 0),
                scene[0x30..0x40].iter().all(|&b| b == 0),
                &scene[0x48..0x4c] == &0u32.to_le_bytes(),
                &scene[0x4c..0x54] == &7u64.to_le_bytes(),
                scene[0x54..0x80].iter().all(|&b| b == 0),
            );
        }
    }

    #[test]
    fn test_freelist_reencode_matches_fresh() {
        for is_r in [false, true] {
            let (mut f, mut u) = (([0u8; 0x80], [0u8; 0x40]), ([0xeeu8; 0x80], [0xeeu8; 0x40]));
            for (c, st) in [(&mut f.0, &mut f.1), (&mut u.0, &mut u.1)] {
                cmd::encode_sksm_freelist_g17p(c, st, 130, 0x70_6010_0000, 0x70_6030_0000,
                    0xffff_fe00_0030_0000, 48, is_r);
            }
            checks!(f.0 == u.0 && f.1 == u.1);
            eqs!(rd32(&f.0, 0x60) => if is_r { 3 } else { 2 }, f.1 => [0u8; 0x40]);
            let (mut fm5, mut um5) = ([0u8; 0x100], [0xeeu8; 0x100]);
            for c in [&mut fm5, &mut um5] {
                cmd::encode_sksm_freelist_m5(c, 130, 0x12_0010_0000, 0x12_0011_0000,
                    0xffff_fe00_0030_0000, 16, 2048, 0x80_0000, 0x4000, is_r);
            }
            checks!(fm5 == um5);
        }
    }

    #[test]
    fn test_m5_pool_owner_change_matches_create() {
        let state_va = 0xffff_fe00_0030_0000u64;
        for board in [&chip::M5_J714, &chip::M5_J716C] {
            let dir = board.dir_entries() as usize;
            for is_render in [true, false] {
                let (gva, slot, blocks) = if is_render {
                    (target::M5_POOL_ARENA.start, 131, 18)
                } else { (target::M5_DEFAULT_POOLS, 32, resources::DEFAULT_POOL_BLOCKS) };
                let lay = queue::SksmPoolLayout::m5_with_blocks(board, is_render, gva, blocks);
                eqs!(lay.blk_bytes => board.block_bytes(), (dir * 8) % chip::PAGE_SIZE => 0,
                    lay.table_bytes => dir * 8 + chip::PAGE_SIZE);
                let (fl, first, pages) = (gva + (dir * 8) as u64, gva + lay.table_bytes as u64,
                    lay.blocks * (lay.blk_bytes >> 12));
                let (mut c_ctrl, mut c_row) = ([0u8; 0x100], [0u8; 0x40]);
                lay.encode_m5_freelist(slot, state_va, [0; 8], &mut c_ctrl, &mut c_row);
                for p in [0, 1, pages - 1] {
                    eqs!(lay.table_qword(p) => first + p as u64 * 0x1000);
                }
                for b in 0..lay.blocks {
                    eqs!(lay.table_qword(dir + b) => first + (b * lay.blk_bytes) as u64);
                }
                eqs!(lay.table_qword(pages) => 0, lay.table_qword(dir + lay.blocks) => 0);
                check_words!(rd64, &c_ctrl; 0x14 => gva, 0x30 => fl, 0x6c => state_va);
                check_words!(rd32, &c_ctrl; 0x1c => dir as u32, 0x24 => pages as u32,
                    0x38 => lay.blocks as u32, 0x40 => (lay.blk_bytes >> 12) as u32,
                    0x80 => if is_render { 4 } else { 1 });
                check_words!(rd64, &c_row; 0x00 => gva >> 7, 0x08 => (pages as u64) << 32,
                    0x10 => pages as u64 | ((dir as u64) << 32),
                    0x20 => (fl >> 6) | (((lay.blk_bytes as u64) >> 12) << 44),
                    0x28 => lay.blocks as u64, 0x38 => lay.blocks as u64);
                let (mut u_ctrl, mut u_row) = ([0xeeu8; 0x100], [0xeeu8; 0x40]);
                let sub = 0x1234_5678u64;
                lay.encode_m5_freelist(slot, state_va, sub.to_le_bytes(), &mut u_ctrl, &mut u_row);
                checks!(u_row == c_row,
                    u_ctrl[..0x74] == c_ctrl[..0x74], u_ctrl[0x7c..] == c_ctrl[0x7c..]);
                eqs!(rd64(&u_ctrl, 0x74) => sub);
            }
        }
        let m5_r = queue::SksmRenderLayout::new(cmd::PbLayout::new(true, 24 << 30), 2);
        let g17_r = queue::SksmRenderLayout::new(cmd::PbLayout::new(false, 24 << 30), 2);
        eqs!(m5_r.range(queue::RendObj::Pool) => (0, 0));
        checks!(g17_r.range(queue::RendObj::Pool).1 != 0);
    }

    #[test]
    fn test_g17p_tvb_auto_growth() {
        use queue::{g17p_tvb_auto_target as t, tvb_auto_step as s, TvbStep as T};
        let base = cmd::G17P_PB_NORMAL_BLOCKS;
        let full = cmd::G17P_PB_MAX_BLOCKS;
        eqs!(cmd::g17p_normal_blocks(0) => base,
            cmd::g17p_normal_blocks(8 << 30) => base,
            cmd::g17p_normal_blocks(16 << 30) => 2048,
            cmd::g17p_normal_blocks(24 << 30) => 3072,
            cmd::g17p_normal_blocks(48 << 30) => full,
            cmd::PbLayout::new_for(false, 48 << 30, false).normal_blocks => full,
            t(0, 48, base) => None, t(96, 48, base) => None, t(97, 48, base) => Some(73),
            t(192, 48, base) => Some(144), t(576, 144, base) => Some(432),
            t(2000, 432, base) => Some(base), t(4000, base, base) => None,
            t(4000, base, full) => Some(3000), t(8000, 3000, full) => Some(full),
            t(8000, full, full) => None,
            s(48, 144, true, false, true) => T::Grow { idle: true },
            s(48, 144, false, false, true) => T::Grow { idle: false },
            s(48, 144, true, true, true) => T::Hold, s(48, 144, true, false, false) => T::Defer,
            s(144, 144, true, false, true) => T::Hold);
        /* Automatic growth leaves a quarter of the grown-target arena free (160 KiB stride),
         * respects chunk-usable free space, and caps high-water feedback to its fair share across
         * grown/growing render graphs (matching `drm/asahi` `growth_target`). */
        let (arena, stride) = (0x3e00_0000u64, 0x28000u64);
        let base_tvb = cmd::G17P_TVB_BLOCKS;
        let presize_cap = queue::G17P_SIBLING_PRESIZE_MAX_BLOCKS;
        let r = queue::g17p_tvb_host_room;
        let fair = queue::g17p_tvb_fair_share;
        let used_blks = queue::g17p_tvb_used_blocks;
        let min_h = queue::g17p_tvb_min_heaps;
        let sib = queue::g17p_sibling_tvb_target;
        let starved = queue::g17p_sibling_tvb_starved;
        let full_room = (arena - arena / 4) as usize / stride as usize;
        eqs!(
            base_tvb => 32,
            presize_cap => 512,
            // Used-block conversion always respects `used_blocks <= current_blocks`.
            used_blks(0, base_tvb) => 0,
            used_blks(1, base_tvb) => 1,
            used_blks(4, base_tvb) => 1,
            used_blks(5, base_tvb) => 2,
            used_blks(4240, 2000) => 1060,
            used_blks(4240, base_tvb) => base_tvb,
            // Serialized single-pair stream (`render_pairs = 2`, no sibling/claim/indep demand)
            // keeps `min_heaps = 1` so Pair 0 retains full arena headroom; dual-pair demand
            // reserves half (`min_heaps = 2`).
            min_h(1, false, false, false) => 1,
            min_h(1, true, true, true) => 1,
            min_h(2, false, false, false) => 1,
            min_h(2, true, false, false) => 2,
            min_h(2, false, true, false) => 2,
            min_h(2, false, false, true) => 2,
        );
        // Serialized single-pair (`min_heaps = 1`, `competing_heaps = 1`) keeps full reserve-
        // bounded headroom (covering heavy clustered passes like 2200+ block single-pair scenes).
        eqs!(
            r(1000, base_tvb, base_tvb, arena, arena, arena, stride, 0, 1, 1) => 1000,
            r(base_tvb, base_tvb, base_tvb, arena, 0, 0, stride, 0, 1, 1) => base_tvb,
            r(24, base_tvb, base_tvb, arena, 0, 0, stride, 0, 1, 1) => 24,
            r(1000, base_tvb, base_tvb, arena, arena / 4, arena / 4, stride, 0, 1, 1) => base_tvb,
            r(1000, base_tvb, base_tvb, arena, arena / 4 + 10 * stride, arena / 4 + 10 * stride, stride, 0, 1, 1) => base_tvb + 10,
            r(1000, base_tvb, base_tvb, arena, arena / 4 + 10 * stride - 1, arena / 4 + 10 * stride - 1, stride, 0, 1, 1) => base_tvb + 9,
            r(6000, base_tvb, base_tvb, arena, arena, arena, stride, 0, 1, 1) => base_tvb + full_room,
        );
        // Dual-pair (`min_heaps = 2`): Pair 0 alone caps automatic growth at half of the
        // reserve-bounded pool (`dual_share = 32 + 4761 / 2 = 2412`) so Pair 1 has matching room.
        let dual_share = base_tvb + full_room / 2;
        eqs!(
            fair(base_tvb, arena, arena, stride, 0, 1, 2) => dual_share,
            r(6000, base_tvb, base_tvb, arena, arena, arena, stride, 0, 1, 2) => dual_share,
        );
        // Grow/shrink invariance & bounded synchronous KICK presizing: once Pair 0 has grown to
        // `dual_share`, `free + G*stride` is invariant so `fair_share` stays `dual_share`.
        // Pair 1 presizes to `2x` measured peak capped at `G17P_SIBLING_PRESIZE_MAX_BLOCKS` (512
        // blocks = <= 60 MiB / 8 chunks in one KICK), while verifying arena room for Pair 1's
        // subsequent incremental growth to `min_healthy` (>= 4/3 * peak + 1).
        let p0_grown = dual_share - base_tvb;
        let rem_free = arena - (p0_grown as u64) * stride;
        let frag_chunks = 2 * ((rem_free / 2) / (64 * stride)) * (64 * stride)
            + (rem_free / 2) % (64 * stride);
        eqs!(
            fair(base_tvb, arena, rem_free, stride, p0_grown, 2, 2) => dual_share,
            r(6000, dual_share, base_tvb, arena, rem_free, frag_chunks, stride, p0_grown, 2, 2) => dual_share,
            // Light/medium scene (`peak = 200`): presizes directly to 2x peak (`400 <= 512`).
            sib(dual_share, 200, base_tvb, arena, rem_free, frag_chunks, stride, p0_grown, 2, 2) => Some(400),
            // Heavy scene (`peak = 1000`): bounded to `presize_cap` (512) in the KICK path;
            // subsequent kicks grow Pair 1 incrementally from 512 -> `dual_share` (2412).
            sib(dual_share, 1000, base_tvb, arena, rem_free, frag_chunks, stride, p0_grown, 2, 2) => Some(presize_cap),
            r(3000, presize_cap, base_tvb, arena, rem_free - ((presize_cap - base_tvb) as u64) * stride,
              frag_chunks - ((presize_cap - base_tvb) as u64) * stride, stride,
              p0_grown + (presize_cap - base_tvb), 2, 2) => dual_share,
            // Un-grown Pair 0 needs no presize even in a tight arena.
            sib(base_tvb, 0, base_tvb, arena, arena / 8, 0, stride, 0, 2, 2) => Some(base_tvb),
        );
        // Multi-graph fair-share behavior (`H = 5` and `H = 7` concurrent grown heaps): automatic
        // feedback caps cleanly at `fair5` (984) and `fair7` (712) so competing heaps share the
        // reserve-bounded pool fairly while firmware `reply_tvb` handles any scene spike above it.
        let fair5 = fair(base_tvb, arena, arena, stride, 0, 5, 2);
        let fair7 = fair(base_tvb, arena, arena, stride, 0, 7, 2);
        let peak_pages = 3200usize; // 800 used blocks on a 1024-block heap (`used <= blocks`)
        let peak_target = ok!(t(peak_pages, 1024, full));
        checks!(peak_target == 2400, fair5 == base_tvb + full_room / 5, fair7 == base_tvb + full_room / 7);
        eqs!(
            r(peak_target, base_tvb, base_tvb, arena, arena, arena, stride, 0, 5, 2) => fair5,
            r(peak_target, base_tvb, base_tvb, arena, arena, arena, stride, 0, 7, 2) => fair7,
            // Already above `fair7` (e.g. via firmware `reply_tvb`): host growth holds cleanly.
            r(peak_target, 1024, base_tvb, arena, arena, arena, stride, 0, 7, 2) => 1024,
        );
        // Multi-client claim/drop non-oscillation & 75% starvation hysteresis: when Pair 0 grew to
        // `dual_share` (2412) before a 3rd grown heap arrived (`H = 3`, `fair3 = 1619 < pair0`),
        // Pair 1 presizes (bounded to 512) and grows to `fair3` (1619 >= `min_healthy(1060) = 1414`).
        // With `used = 1060` (65.5%) or `used = 1150` (71.0% < 75%), `g17p_sibling_tvb_starved`
        // returns `false` so transient `Defer`s or `fair_share` jitter NEVER drop a healthy sibling.
        let fair3 = fair(base_tvb, arena, rem_free, stride, p0_grown, 3, 2);
        checks!(fair3 > 1414, fair3 < dual_share);
        eqs!(
            sib(dual_share, 1060, base_tvb, arena, rem_free, rem_free, stride, p0_grown, 3, 2) => Some(presize_cap),
            starved(fair3, base_tvb, dual_share, 1060) => false,
            starved(fair3, base_tvb, dual_share, 1150) => false,
            // Exact 75% boundary hysteresis on a 512-block grown sibling: 383 (74.8%) defers
            // cleanly, while 384 (75.0%) triggers Pressure drop when growth is blocked.
            starved(presize_cap, base_tvb, dual_share, 383) => false,
            starved(presize_cap, base_tvb, dual_share, 384) => true,
            // Base-only sibling (32 blocks) while Pair 0 grew always triggers Pressure drop.
            starved(base_tvb, base_tvb, dual_share, 20) => true,
            // Sibling already at or above Pair 0 is never starved behind Pair 0.
            starved(dual_share, base_tvb, dual_share, dual_share) => false,
        );
        // When Pair 0's measured peak (`1300`) needs `min_healthy = 1734 > fair3 (1619)`,
        // `g17p_sibling_tvb_target` refuses (`None`) up front because Pair 1 at `fair3` would hit
        // >= 75% occupancy (`1300 / 1619 = 80.3%`) and immediately starve.
        eqs!(
            sib(dual_share, 1300, base_tvb, arena, rem_free, rem_free, stride, p0_grown, 3, 2) => None,
            // Refuses too when `fair` covers `min_healthy` (1414) but chunk-usable free space
            // (800 blocks) cannot grow Pair 1 past its initial 512-block presize to `min_healthy`.
            sib(dual_share, 1060, base_tvb, arena, rem_free, 800 * stride, stride, p0_grown, 2, 2) => None,
        );
        // Chunk-fragmentation honesty: when `free_bytes > reserve` but `chunk_free_bytes` cannot
        // place Pair 1's chunks (Swiss-cheese gaps), `g17p_tvb_host_room` and
        // `g17p_sibling_tvb_target` refuse rather than spawning a TVB-starved sibling.
        eqs!(
            r(1000, base_tvb, base_tvb, arena, rem_free, 10 * stride, stride, p0_grown, 2, 2) => base_tvb + 10,
            sib(dual_share, 200, base_tvb, arena, rem_free, 10 * stride, stride, p0_grown, 2, 2) => None,
        );
        // Mandatory/firmware overshoot on Pair 0 leaving insufficient free room refuses a
        // starved sibling (`None`) instead of spawning Pair 1 at 32 blocks.
        let heavy_grown = 4200usize;
        let tight_free = arena - (heavy_grown as u64) * stride;
        eqs!(
            sib(base_tvb + heavy_grown, 3000, base_tvb, arena, tight_free, tight_free, stride, heavy_grown, 2, 2) => None,
            r(6000, base_tvb + heavy_grown, base_tvb, arena, tight_free, tight_free, stride, heavy_grown, 2, 2)
                => base_tvb + heavy_grown,
        );
        // Multi-client fairness (`H = 3`, `H = 4`) and adversarial extreme/zero arithmetic safety.
        eqs!(
            fair(base_tvb, arena, arena, stride, 0, 3, 2) => base_tvb + full_room / 3,
            fair(base_tvb, arena, arena, stride, 0, 4, 2) => base_tvb + full_room / 4,
            fair(base_tvb, arena, 0, stride, 0, 0, 0) => base_tvb,
            fair(base_tvb, u64::MAX, u64::MAX, stride, usize::MAX, 2, 2) => base_tvb + ((u64::MAX - u64::MAX / 4) / stride / 2) as usize,
            fair(base_tvb, arena, arena, 0, 0, 2, 2) => usize::MAX,
            r(500, base_tvb, base_tvb, arena, 0, 0, stride, 0, 2, 2) => base_tvb,
        );
        // TVB pressure backoff doubles from 1 s up to 64 s and saturates cleanly.
        let s = 1_000_000_000u64;
        eqs!(
            queue::g17p_tvb_pressure_backoff(0) => s,
            queue::g17p_tvb_pressure_backoff(1) => 2 * s,
            queue::g17p_tvb_pressure_backoff(2) => 4 * s,
            queue::g17p_tvb_pressure_backoff(6) => 64 * s,
            queue::g17p_tvb_pressure_backoff(255) => 64 * s,
        );
    }

    #[test]
    fn test_hal200_pair_regions() {
        use queue::{RendObj, SksmRenderLayout};
        let fields = [RendObj::TaKickRing, RendObj::FsKickRing, RendObj::Tvb, RendObj::PbScratch,
            RendObj::PbPageList, RendObj::State, RendObj::TargetRec, RendObj::Descriptors,
            RendObj::Tpc, RendObj::Pool];
        for wide_pool in [false, true] {
            let pb = cmd::PbLayout::new_for(false, 0, true).with_wide_render_pool(wide_pool);
            let layout = |i| SksmRenderLayout::new_for_compact_hal(pb, false, true, false, i);
            for i in 0..fw::SKSM_RENDER_GRAPH_SLOTS as u32 {
                let (ta, _) = fw::sksm_render_pair_qids(i);
                eqs!(tvb::pair(2 + fw::sksm_render_pair_of(ta)) => Some(i as usize));
                let a = layout(i);
                if wide_pool {
                    eqs!(
                        a.range(RendObj::TaKickRing).0 => target::G17P_WIDE_RENDER_CTRL_BASE
                            + u64::from(i) * target::G17P_WIDE_RENDER_CTRL_STRIDE,
                        a.range(RendObj::Pool) => (0, 0)
                    );
                }
                for j in 0..i {
                    let b = layout(j);
                    for x in fields {
                        let (start, len) = a.range(x);
                        if len == 0 { continue; }
                        for y in fields {
                            let (other, size) = b.range(y);
                            if size == 0 { continue; }
                            checks!(start + len <= other || other + size <= start);
                        }
                    }
                }
            }
        }
    }

    #[test]
    fn test_compute_ti_spill_launch_profile() {
        for (id, spill) in [(0x8122, true), (0x6030, true), (0x8132, false), (0x8140, false)] {
            let p = abi::select_profile(ok!(chip::lookup_by_id(id)), None);
            eqs!(p.compute_ti_spill_launch => spill);
        }
        checks!(!abi::PROFILE_HAL300_27_0.compute_ti_spill_launch,
            !abi::PROFILE_HAL300_27_2.compute_ti_spill_launch,
            !abi::PROFILE_HAL300_27_3.compute_ti_spill_launch);
    }

    #[test]
    fn test_fixed_profiles_refuse_older_firmware() {
        for spec in &chip::CHIPS {
            if !(spec.is_classic() || spec.is_sksm_v26b123()) {
                continue;
            }
            let prof = abi::select_profile(spec, None);
            checks!([prof.major, prof.minor, prof.patch] == [27, 2, 0]);
            for old in [[26, 6, 2], [26, 5, 2], [0, 0, 0], [27, 1, 9], [27, 0, 0]] {
                checks!(abi::firmware_predates_profile(spec, prof, old));
            }
            for new in [[27, 2, 0], [27, 2, 1], [27, 3, 0], [28, 0, 0]] {
                checks!(!abi::firmware_predates_profile(spec, prof, new));
            }
        }
    }

    #[test]
    fn test_sksm_shrink_keeps_retained_set() {
        use core::sync::atomic::{AtomicU32, Ordering::Relaxed};
        use fw::ShrinkStep::{Shrunk, Wait};
        use kernel::time::{Delta, Instant, Monotonic};
        use queue::{CompObj, RendObj, SKSM_COMPUTE_MAPS as CM, SKSM_RENDER_MAPS as RM};
        for m in CM.iter() { eqs!(m.bulk => m.obj == CompObj::Pool); }
        for m in RM.iter() {
            eqs!(m.bulk => !matches!(m.obj, RendObj::TaKickRing | RendObj::FsKickRing
                | RendObj::Descriptors | RendObj::PbPageList | RendObj::Metrics));
        }
        let check = |lo: &[(u64, u64)], bk: &[(u64, u64)], kt: &[(u64, u64)]| {
            for (i, &(va, n)) in bk.iter().enumerate() {
                if n != 0 { eqs!(*ok!(lo.get(i)) => (va, n)); }
            }
            for &(kva, kn) in kt.iter().filter(|r| r.1 != 0) {
                for &(va, n) in bk.iter().filter(|r| r.1 != 0) {
                    checks!(kva + kn <= va || va + n <= kva);
                }
            }
        };
        for is_m5 in [false, true] {
            for qid in 32..64u32 {
                let lay = ok!(queue::SksmComputeLayout::new_for_spec(
                    is_m5, false, false, 2, 0, 0, qid,
                ));
                let mut k = KVec::new();
                for m in CM.iter().filter(|m| !m.bulk) {
                    ok!(k.push(lay.range(m.obj), GFP_KERNEL));
                }
                eqs!(lay.bulk_lower_ranges() => lay.lower_ranges());
                check(&lay.lower_ranges(), &lay.bulk_lower_ranges(), &k);
            }
            for pair in 0..fw::SKSM_RENDER_GRAPH_SLOTS as u32 {
                let lay = queue::SksmRenderLayout::new(cmd::PbLayout::new(is_m5, 24 << 30), pair);
                let mut k = KVec::new();
                for m in RM.iter().filter(|m| !m.bulk) {
                    ok!(k.push(lay.range(m.obj), GFP_KERNEL));
                }
                check(&lay.lower_ranges(), &lay.bulk_lower_ranges(), &k);
                let pb = lay.range(RendObj::PbPageList);
                checks!(!lay.bulk_lower_ranges().contains(&pb), lay.lower_ranges().contains(&pb));
            }
        }
        /* 4-cluster non-M5 SKSM (T6041) 0x80000 operand state stays disjoint from CompObj::Pool. */
        for qid in 32..64u32 {
            let lay =
                ok!(queue::SksmComputeLayout::new_for_spec(false, true, false, 4, 0, 0, qid));
            let mut k = KVec::new();
            for m in CM.iter().filter(|m| !m.bulk) {
                ok!(k.push(lay.range(m.obj), GFP_KERNEL));
            }
            assert_disjoint_aligned(&lay.client_ranges());
            eqs!(lay.bulk_lower_ranges() => lay.lower_ranges());
            check(&lay.lower_ranges(), &lay.bulk_lower_ranges(), &k);
        }
        let (ms, t0) = (Delta::from_millis, Instant::<Monotonic>::now());
        let (kept, bulks) = (AtomicU32::new(0), AtomicU32::new(0));
        let (mut pool, mut addrs) =
            (fw::IdlePool::<TestGraph<'_>, 4>::new(), [core::ptr::null::<TestRetained<'_>>(); 3]);
        for (i, addr) in addrs.iter_mut().enumerate() {
            let bytes = core::array::from_fn(|k| (i * 64 + k) as u8);
            let g = ok!(TestGraph::new(bytes, &kept, &bulks, true));
            *addr = &*g.retained; pool.put(i, g, t0);
        }
        let (t5, t10) = (t0 + ms(5000), t0 + ms(10_000));
        eqs!(pool.shrink_step(t5, 0) => Shrunk(1), pool.shrink_step(t5, 0) => Shrunk(2),
            pool.shrink_step(t5, 0) => Wait(Some(ms(25_000))),
            bulks.load(Relaxed) => 2, kept.load(Relaxed) => 0);
        for (i, &addr) in addrs.iter().enumerate() {
            let mut g = ok!(pool.take(i));
            eqs!(g.bulk.is_some() => i == 0); checks!(core::ptr::eq(&*g.retained, addr));
            for (k, &b) in g.retained.bytes.iter().enumerate() { eqs!(b => (i * 64 + k) as u8); }
            if g.bulk.is_none() { g.bulk = Some(TestBulk(&bulks)); }
            checks!(core::ptr::eq(&*g.retained, addr)); pool.put(i, g, t5);
        }
        eqs!(pool.warm() => 0b0111, kept.load(Relaxed) => 0,
            pool.shrink_step(t10, 0) => Shrunk(1), pool.shrink_step(t10, 0) => Shrunk(2),
            kept.load(Relaxed) => 0);
        pool.clear(); eqs!(bulks.load(Relaxed) => 5, kept.load(Relaxed) => 3);
    }

    #[test]
    fn test_render_object_ids() {
        let g = ok!(cmd::render_graph_object());
        let ((ta, fs), (ta2, fs2)) =
            (ok!(cmd::render_object_ids(g)), ok!(cmd::render_object_ids(g)));
        eqs!(
            [ta >> 32, fs >> 32, ta2 >> 32] => [u64::from(g); 3],
            ta & 0xffff_ffff => (fs & 0xffff_ffff) + 1, ta2 => fs2 + 1,
        );
        checks!((fs & 0xffff_ffff) > u64::from(g), fs2 > ta, cmd::render_object_ids(0).is_none());
    }

    /// Which parts of a render visit tiles without geometry, as the words the encoders write:
    /// an unsplit render, and the first, middle and last segment of a split one.
    /// `SPLIT_EMPTY_TILES` reaches the first segment always, and only that one.
    /// `PROCESS_EMPTY_TILES` doesn't always reach it in the M5 and M6 formats.
    #[test]
    fn test_split_empty_tiles_flag() {
        const EMPTY: u32 = uapi::drm_aurora_render_flags_DRM_AURORA_RENDER_PROCESS_EMPTY_TILES;
        const SPLIT: u32 = uapi::drm_aurora_render_flags_DRM_AURORA_RENDER_SPLIT_EMPTY_TILES;
        const TILE_MODE_REG: u32 = 0x10039;
        const VISIT: u64 = 1 << 16;
        const Z: u64 = 0x5a_ff00_0000;
        /* Mesa leaves it out if a multisampled render loads a colour. */
        const BG_BIT: u64 = 1 << 6;
        type Encode = fn(&mut [u8], &mut [u8], &cmd::SksmRenderArgs<'_>);
        const NO: [bool; 4] = [false; 4];
        const YES: [bool; 4] = [true; 4];
        const WITH_EMPTY: [bool; 4] = [false, false, true, true];
        const WITH_EITHER: [bool; 4] = [false, true, true, true];
        const WITH_SPLIT: [bool; 4] = [false, true, false, true];

        let hal200: [Encode; 2] = [
            |ta, fs, a| { cmd::encode_sksm_render_g17p(ta, fs, a); },
            |ta, fs, a| { cmd::encode_sksm_render_v25g83(ta, fs, a); },
        ];
        /* The second one is an A18 Pro with 27.2 firmware. */
        let hal300: [Encode; 2] = [
            |ta, fs, a| { cmd::encode_sksm_render_m5_for(ta, fs, a, false); },
            |ta, fs, a| {
                let a = cmd::SksmRenderArgs { g17p_regs: true, ..*a };
                cmd::encode_sksm_render_m5_for(ta, fs, &a, false);
            },
        ];
        let hal400: [Encode; 1] =
            [|ta, fs, a| { cmd::encode_sksm_render_m5_for(ta, fs, a, true); }];

        let check = |encode: Encode, layers: u16, samples: u16, depth_base: u64, bg_spec: u64,
                     segment_mode: u64, first: [bool; 4], last: [bool; 4]| {
            let mut plain_ta = None;
            for (i, render_flags) in [0, SPLIT, EMPTY, EMPTY | SPLIT].into_iter().enumerate() {
                let pkt = uapi::drm_aurora_pkt_render {
                    width_px: 256, height_px: 256, layers, samples, sample_size_bytes: 4,
                    utile_width_px: 32, utile_height_px: 32, render_flags, depth_base,
                    bg: uapi::drm_aurora_usc_stage { rsrc_spec: bg_spec, ..Default::default() },
                    ..Default::default()
                };
                let (mut ta, mut fs) = (kbuf!(0x1000), kbuf!(0x3000));
                encode(&mut ta, &mut fs, &render_args(&pkt));

                let base = 0x280 | u64::from(layers > 1);
                let visit = |on: bool| if on { VISIT } else { 0 };
                let empty = render_flags & EMPTY != 0;
                /* The M5 and M6 formats have more bits for an unsplit render. */
                let unsplit_mode = if segment_mode == 0 {
                    0
                } else {
                    (u64::from(!empty) << 17) | (u64::from(depth_base != 0) << 18)
                };
                for (at, count_at, want) in [
                    (0x0a0, 0x7a8, base | unsplit_mode | visit(empty)),
                    (0x7c0, 0xec8, base | segment_mode | visit(first[i])),
                    (0xee0, 0x15e8, base | segment_mode),
                    (0x1600, 0x1d08, base | segment_mode | visit(last[i])),
                ] {
                    let regs = desc_regs_at(&fs, at, count_at);
                    let mut modes = regs.iter().filter(|r| r.0 == TILE_MODE_REG).map(|r| r.1);
                    eqs!(modes.next() => Some(want), modes.next() => None);
                }
                /* The tiler's commands don't change with the new flag. */
                match render_flags {
                    0 => plain_ta = Some(ta),
                    SPLIT => { checks!(plain_ta.take() == Some(ta)); }
                    _ => (),
                }
            }
        };
        for layers in [1, 3] {
            for (samples, depth_base, bg_spec, first_m5) in [
                (1, 0, 0, WITH_EITHER),
                (1, Z, 0, YES),
                (4, 0, BG_BIT, WITH_EITHER),
                (4, 0, 0, WITH_SPLIT),
                (4, Z, 0, YES),
            ] {
                for encode in hal200 {
                    check(encode, layers, samples, depth_base, bg_spec, 0, WITH_EITHER, YES);
                }
                for encode in hal300 {
                    let last = if samples > 1 { WITH_EMPTY } else { NO };
                    check(encode, layers, samples, depth_base, bg_spec, 0x20_0000, first_m5, last);
                }
                for encode in hal400 {
                    let last = if samples > 1 { YES } else { WITH_EMPTY };
                    check(encode, layers, samples, depth_base, bg_spec, 0x20_0000, first_m5, last);
                }
            }
        }
    }

    #[test]
    fn test_g17p_render_pool_reinstall_and_settle() {
        use queue::{
            compute_quarantine_pool_settled, encode_g17p_reinstall_ctrl, freelist_counters_match,
            g17p_open_compute_pool_vacate_due, sksm_idle_shrink_claimed, sksm_pool_settled,
            sksm_render_pool_rgen_on_kick, sksm_render_pool_settled, OpenComputePoolVacateState,
            OpenPoolVacate,
        };
        /* Fresh wide render pool reinstall carries submitted=0 identically to initial install. */
        let mut fresh_ctrl = [0u8; 0x80];
        let mut init_ctrl = [0u8; 0x80];
        let mut init_state = [0u8; 0x40];
        encode_g17p_reinstall_ctrl(
            &mut fresh_ctrl, 7, 0x70_4400_0000, 0xffff_8000_0010_0000, 96, true, [0; 8],
        );
        cmd::encode_sksm_freelist_g17p(
            &mut init_ctrl, &mut init_state, 7, 0x70_4400_0000,
            0x70_4400_0000 + queue::G17P_POOL_PAGE_LIST_BYTES as u64,
            0xffff_8000_0010_0000, 96, true,
        );
        eqs!(fresh_ctrl => init_ctrl);

        /* Reinstall after vacate/bulk-reclaim/rebind preserves monotonic submitted counter
         * and cleanly re-encodes all control bytes outside 0x54..0x5c. */
        let submitted: u64 = 2 * 572_692;
        let mut reused_ctrl = [0xffu8; 0x80];
        let mut expected_reused = [0u8; 0x80];
        let mut expected_state = [0u8; 0x40];
        encode_g17p_reinstall_ctrl(
            &mut reused_ctrl, 7, 0x70_5000_0000, 0xffff_8000_0010_0000, 96, true,
            submitted.to_le_bytes(),
        );
        cmd::encode_sksm_freelist_g17p(
            &mut expected_reused, &mut expected_state, 7, 0x70_5000_0000,
            0x70_5000_0000 + queue::G17P_POOL_PAGE_LIST_BYTES as u64,
            0xffff_8000_0010_0000, 96, true,
        );
        expected_reused[0x54..0x5c].copy_from_slice(&submitted.to_le_bytes());
        eqs!(reused_ctrl => expected_reused);

        /* Freelist counter settlement rejects lag, ahead, upper-32 mismatch, and torn reads. */
        let s_le = submitted.to_le_bytes();
        let lag_le = (submitted - 2).to_le_bytes();
        let ahead_le = (submitted + 2).to_le_bytes();
        let hi_le = (submitted ^ (1u64 << 32)).to_le_bytes();
        let calls = core::cell::Cell::new(0u32);
        let count_false = || { calls.set(calls.get() + 1); false };
        checks!(
            freelist_counters_match(submitted, s_le, s_le),
            !freelist_counters_match(submitted, lag_le, lag_le),
            !freelist_counters_match(submitted, ahead_le, ahead_le),
            !freelist_counters_match(submitted, hi_le, hi_le),
            !freelist_counters_match(submitted, s_le, lag_le),
            !freelist_counters_match(submitted, lag_le, s_le),
            !freelist_counters_match(submitted, s_le, hi_le),
            /* Short-circuit paths must not invoke the DMA counter readback closure. */
            sksm_pool_settled(false, false, 3, 3, count_false),
            sksm_pool_settled(true, true, 3, 3, count_false),
            sksm_pool_settled(false, true, 4, 3, count_false),
            sksm_render_pool_settled(false, false, 3, 3, count_false),
            sksm_render_pool_settled(true, true, 3, 3, count_false),
            sksm_render_pool_settled(false, true, 4, 3, count_false)
        );
        eqs!(calls.get() => 0);

        checks!(
            sksm_pool_settled(false, true, 3, 3, || true),
            !sksm_pool_settled(false, true, 3, 3, || false),
            /* Same reset generation enforces freelist counter settlement; a GPU recovery
             * (cur_rgen != fl_synced_rgen) must not wedge surviving compute or render graphs
             * whose interrupted kick never advanced fl_ctrl + 0x54. */
            !sksm_render_pool_settled(false, true, 3, 3, || false),
            sksm_render_pool_settled(false, true, 3, 3, || true),
            /* Surviving idle graphs resync fl_synced_rgen on their first post-recovery kick
             * while graphs with lagged counters stay unsynced until reinstall. */
            sksm_render_pool_rgen_on_kick(false, false, 3, 4, count_false) == 4,
            sksm_render_pool_rgen_on_kick(true, true, 3, 4, count_false) == 3,
            sksm_render_pool_rgen_on_kick(false, true, 3, 4, || true) == 4,
            sksm_render_pool_rgen_on_kick(false, true, 3, 4, || false) == 3,
            /* Killed G17P render graph must still require freelist_counters_settled or
             * post-kill restart (cannot short-circuit via stale fl_synced_rgen). */
            !compute_quarantine_pool_settled(false, true, || false, false, false),
            compute_quarantine_pool_settled(false, true, || true, false, false),
            compute_quarantine_pool_settled(false, true, || false, true, false),
            /* Idle shrink checks render_claimed for render graphs and comp_claimed for compute. */
            !sksm_idle_shrink_claimed(false, true, false),
            sksm_idle_shrink_claimed(false, true, true),
            sksm_idle_shrink_claimed(true, false, false),
            !sksm_idle_shrink_claimed(true, false, true)
        );
        eqs!(calls.get() => 0);

        /* Unsettled G17P render pool blocks vacate until completed == submitted. */
        let mut vacate = OpenComputePoolVacateState {
            has_grown_pool: true, open: true, claimed: false, has_backlog: false, drained: true,
            pool_settled: false, killed: false, channel_ack_pending: false,
            traversal_running: false, restart_pending: false,
        };
        eqs!(g17p_open_compute_pool_vacate_due(vacate, 0, 0, false) => OpenPoolVacate::Skip);
        vacate.pool_settled = true;
        eqs!(g17p_open_compute_pool_vacate_due(vacate, 0, 0, false) => OpenPoolVacate::VacateNow);
    }

    #[test]
    fn test_sksm_wide_pool_reinstall_and_diagnostics() {
        /*
         * 1. G17P render pool reinstall rewrites the complete 16 KiB `fl_ctrl` control page
         *    (zeroing stale firmware state beyond 0x80) while preserving the monotonic submitted
         *    counter at +0x54..+0x5c, and preserves firmware-owned `page_pool_desc` word 3
         *    (+0x18). Compute pools zero word 3.
         */
        let va_old = 0x70_9a00_0000u64;
        let va_new = 0x70_a600_0000u64;
        let state_va = 0xffff_8000_0020_0000u64;
        let fw_word3 = 0xdead_beef_cafe_1234u64;
        let pages = 96u64 * 0x100;
        let submitted = 2u64 * 42;

        let mut fl_ctrl = ok!(KVVec::from_elem(0xa5u8, 0x4000, GFP_KERNEL));
        let mut rrow = [0u8; 0x20];
        abi::put_u64(&mut rrow, 0x18, fw_word3);

        /* Initial install on VA_OLD, then vacate -> reinstall on VA_NEW. */
        queue::encode_g17p_reinstall_ctrl(
            &mut fl_ctrl, 129, va_old, state_va, 96, true, [0; 8],
        );
        fw::encode_g17p_page_pool_desc(&mut rrow, va_old, 96, true);
        /* Simulate firmware dirtying tail bytes beyond 0x80 while active. */
        fl_ctrl[0x80] = 0x5a;
        fl_ctrl[0x100] = 0x7e;
        fl_ctrl[0x2000] = 0xee;
        fl_ctrl[0x3ff8] = 0xcc;
        queue::encode_g17p_reinstall_ctrl(
            &mut fl_ctrl, 129, va_new, state_va, 96, true, submitted.to_le_bytes(),
        );
        fw::encode_g17p_page_pool_desc(&mut rrow, va_new, 96, true);

        let mut expected_hdr = [0u8; 0x80];
        let mut expected_state = [0u8; 0x40];
        cmd::encode_sksm_freelist_g17p(
            &mut expected_hdr, &mut expected_state, 129, va_new,
            va_new + queue::G17P_POOL_PAGE_LIST_BYTES as u64, state_va, 96, true,
        );
        expected_hdr[0x54..0x5c].copy_from_slice(&submitted.to_le_bytes());
        eqs!(&fl_ctrl[..0x80] => &expected_hdr[..]);
        checks!(fl_ctrl[0x80..].iter().all(|&b| b == 0));
        check_words!(
            rd64, &rrow;
            0x00 => (0x4_0000u64 << 41) | (va_new >> 7),
            0x08 => pages << 33,
            0x10 => pages,
            0x18 => fw_word3,
        );

        let mut crow = [0u8; 0x20];
        abi::put_u64(&mut crow, 0x18, fw_word3);
        fw::encode_g17p_page_pool_desc(&mut crow, va_new, 96, false);
        check_words!(
            rd64, &crow;
            0x00 => (0x4_0000u64 << 41) | (va_new >> 7),
            0x08 => pages << 33,
            0x10 => pages,
            0x18 => 0,
        );

        /*
         * 2. Wide pool window fault detection + vacated-pool history ring buffer (wrap-around,
         *    newest-first ordering, and fault-VA hit matching).
         */
        checks!(
            fw::fault_va_in_g17p_wide_pool(false, 0x70_5ac7_9b40),
            fw::fault_va_in_g17p_wide_pool(false, 0x70_9a08_9c40),
            fw::fault_va_in_g17p_wide_pool(false, 0x70_a667_a100),
            !fw::fault_va_in_g17p_wide_pool(false, cmd::COMPACT_USER_BASE),
            !fw::fault_va_in_g17p_wide_pool(false, 0x70_6000_0000),
            !fw::fault_va_in_g17p_wide_pool(false, 0x1000),
            !fw::fault_va_in_g17p_wide_pool(true, 0x70_9a08_9c40),
        );
        let mut hist = fw::VacatedPoolHistory::new();
        for i in 0u64..(fw::VACATED_POOL_HISTORY as u64 + 3) {
            hist.push(fw::VacatedPoolRecord {
                gva: 0x70_9a00_0000 + i * 0x0620_0000,
                bytes: 0x0620_0000,
                fl_gen: 10 + i,
                at_ns: 1_000_000 * (i + 1),
                asid: (i as u32) + 1,
                fl_slot: 129,
                kind: fw::VacatedPoolKind::RenderIdleVacate,
            });
        }
        let mut snap = [fw::VacatedPoolRecord::default(); fw::VACATED_POOL_HISTORY];
        let n = hist.snapshot_newest(&mut snap);
        eqs!(
            n => fw::VACATED_POOL_HISTORY,
            snap[0].fl_gen => 10 + fw::VACATED_POOL_HISTORY as u64 + 2,
            snap[n - 1].fl_gen => 13,
        );
        hist.push(fw::VacatedPoolRecord {
            gva: va_old,
            bytes: 0x0620_0000,
            fl_gen: 99,
            at_ns: 50_000_000,
            asid: 7,
            fl_slot: 129,
            kind: fw::VacatedPoolKind::RenderBulkReclaim,
        });
        let n = hist.snapshot_newest(&mut snap);
        checks!(
            n == fw::VACATED_POOL_HISTORY,
            snap[0].contains(0x70_9a08_9c40),
            !snap[0].contains(va_new),
            snap[0].kind == fw::VacatedPoolKind::RenderBulkReclaim,
        );

        /*
         * 3. Sibling vacate requires items_consumed, drained, AND pool_settled.
         */
        for consumed in [false, true] {
            for drained in [false, true] {
                for settled in [false, true] {
                    eqs!(
                        queue::render_sibling_vacatable(consumed, drained, settled)
                            => consumed && drained && settled,
                    );
                }
            }
        }
    }

    #[test]
    fn test_ksm_slot_descriptor_matches_masks_hw_state() {
        eqs!(
            fw::KSM_SLOT_STATE_MASK => 0x1f,
            fw::KSM_SLOT_ADDRESS_MASK & fw::KSM_SLOT_STATE_MASK => 0,
            fw::KSM_SLOT_ADDRESS_MASK | fw::KSM_SLOT_STATE_MASK => 0x0000_07ff_ffff_ffff,
        );

        /* Exact live J616C post-recovery readback on TA qid=6 (dm=0, prio=2). */
        let live_expected = fw::ksm_slot_descriptor(0x70_6060_0000, 0, 2);
        let live_readback = 0x1100_0070_6060_000c;
        eqs!(live_expected => 0x1100_0070_6060_0000);
        /* Negative control: raw equality fails on hardware-owned low-5-bit state 0x0c. */
        checks!(
            live_readback != live_expected,
            fw::ksm_slot_descriptor_matches(live_expected, live_readback),
        );

        /* All low-5-bit hardware slot state values match across all valid (dm, prio, gva). */
        for dm in 0u64..=2 {
            for prio in 0u8..=3 {
                for gva in [0x20u64, 0x70_6060_0000, fw::KSM_SLOT_ADDRESS_MASK] {
                    let expected = fw::ksm_slot_descriptor(gva, dm, prio);
                    eqs!(expected & fw::KSM_SLOT_STATE_MASK => 0);
                    for state in 0u64..=fw::KSM_SLOT_STATE_MASK {
                        checks!(fw::ksm_slot_descriptor_matches(expected, expected | state));
                    }
                }
            }
        }

        /* Every software-defined bit [63:5] (kick_gva, reserved, prio, dm) must match. */
        for state in [0u64, 0x0c, fw::KSM_SLOT_STATE_MASK] {
            for bit in 5u32..64 {
                let flipped = (live_expected | state) ^ (1u64 << bit);
                checks!(!fw::ksm_slot_descriptor_matches(live_expected, flipped));
            }
        }

        /* Cross-dm and cross-prio mismatches must still fail even with low-5-bit state. */
        for dm in 0u64..=2 {
            for prio in 0u8..=3 {
                let other = fw::ksm_slot_descriptor(0x70_6060_0000, dm, prio) | 0x0c;
                eqs!(
                    fw::ksm_slot_descriptor_matches(live_expected, other) => (dm == 0 && prio == 2),
                );
            }
        }

        /* Bus-fault, zero, and misaligned expected values must be rejected. */
        checks!(
            !fw::ksm_slot_descriptor_matches(live_expected, 0),
            !fw::ksm_slot_descriptor_matches(live_expected, 0x0c),
            !fw::ksm_slot_descriptor_matches(live_expected, u64::MAX),
            !fw::ksm_slot_descriptor_matches(live_expected | 1, live_expected | 1),
            !fw::ksm_slot_descriptor_matches(live_expected | 0x0c, live_expected | 0x0c),
        );
    }

    #[test]
    fn test_ksm_program_slot_descriptor_poll_and_fallback() {
        use core::cell::Cell;

        struct MockKsm {
            running: [Cell<u64>; 2],
            clear_hi: Cell<u64>,
            clear_polls_left: Cell<u32>,
            stuck_running: bool,
            mbox_tag: Cell<u64>,
            mbox_takes: bool,
            direct_takes: bool,
            hw_state: u64,
            slot_desc: Cell<u64>,
            select: Cell<u64>,
            direct_writes: Cell<u32>,
            run_sets: Cell<u32>,
            barriers: Cell<u32>,
            delays: Cell<u32>,
            clear_before_mbox: Cell<bool>,
            saw_mbox_write: Cell<bool>,
        }

        impl MockKsm {
            fn new(
                running: [u64; 2], clear_polls_left: u32, stuck_running: bool, mbox_takes: bool,
                direct_takes: bool, hw_state: u64, initial_desc: u64,
            ) -> Self {
                Self {
                    running: [Cell::new(running[0]), Cell::new(running[1])],
                    clear_hi: Cell::new(0),
                    clear_polls_left: Cell::new(clear_polls_left),
                    stuck_running,
                    mbox_tag: Cell::new(0),
                    mbox_takes,
                    direct_takes,
                    hw_state,
                    slot_desc: Cell::new(initial_desc),
                    select: Cell::new(u64::MAX),
                    direct_writes: Cell::new(0),
                    run_sets: Cell::new(0),
                    barriers: Cell::new(0),
                    delays: Cell::new(0),
                    clear_before_mbox: Cell::new(false),
                    saw_mbox_write: Cell::new(false),
                }
            }

            fn run(&self, qid: u32, desc: u64) -> core::result::Result<(), u64> {
                let desc_tag = regs::KSM_SLOT_DESCRIPTOR | regs::KSM_MAILBOX_FLAGS
                    | (u64::from(qid) << 43);
                fw::ksm_program_slot_descriptor(
                    qid,
                    desc,
                    |off| {
                        if off == regs::KSM_RUNNING[0] {
                            self.running[0].get()
                        } else if off == regs::KSM_RUNNING[1] {
                            self.running[1].get()
                        } else if off == regs::KSM_MAILBOX_DATA {
                            if self.mbox_tag.get() == desc_tag {
                                self.slot_desc.get()
                            } else {
                                0
                            }
                        } else if off == regs::KSM_SLOT_DESCRIPTOR as usize {
                            self.slot_desc.get()
                        } else {
                            0
                        }
                    },
                    |off, val| {
                        if off == regs::KSM_RUN_CLEAR + 8 {
                            self.clear_hi.set(val);
                        } else if off == regs::KSM_RUN_CLEAR {
                            if !self.saw_mbox_write.get() {
                                self.clear_before_mbox.set(true);
                            }
                            if !self.stuck_running && self.clear_polls_left.get() == 0 {
                                self.running[0].set(self.running[0].get() & !val);
                                self.running[1].set(self.running[1].get() & !self.clear_hi.get());
                            }
                        } else if off == regs::KSM_MAILBOX_TAG {
                            self.mbox_tag.set(val);
                        } else if off == regs::KSM_MAILBOX_DATA {
                            self.saw_mbox_write.set(true);
                            if self.mbox_tag.get() == desc_tag && self.mbox_takes {
                                self.slot_desc.set(val | self.hw_state);
                            }
                        } else if off == regs::KSM_SELECT {
                            self.select.set(val);
                        } else if off == regs::KSM_SLOT_DESCRIPTOR as usize {
                            self.direct_writes.set(self.direct_writes.get() + 1);
                            if self.direct_takes {
                                self.slot_desc.set(val | self.hw_state);
                            }
                        } else if off == regs::KSM_RUN_SET + 8 {
                            self.running[1].set(self.running[1].get() | val);
                        } else if off == regs::KSM_RUN_SET {
                            self.run_sets.set(self.run_sets.get() + 1);
                            self.running[0].set(self.running[0].get() | val);
                        }
                    },
                    || self.barriers.set(self.barriers.get() + 1),
                    || {
                        self.delays.set(self.delays.get() + 1);
                        let left = self.clear_polls_left.get();
                        if !self.stuck_running && left > 0 {
                            self.clear_polls_left.set(left - 1);
                            if left == 1 {
                                self.running[0].set(0);
                                self.running[1].set(0);
                            }
                        }
                    },
                )
            }
        }

        let desc = fw::ksm_slot_descriptor(0x70_6060_0000, 0, 2);

        /* 1. Running slot stops after 3 us poll; mailbox readback retains 0x0c and succeeds. */
        let m1 = MockKsm::new([1u64 << 6, 0], 3, false, true, true, 0x0c, desc | 0x0c);
        checks!(m1.run(6, desc).is_ok(), m1.clear_before_mbox.get());
        eqs!(
            m1.delays.get() => 3,
            m1.barriers.get() => 2,
            m1.direct_writes.get() => 0,
            m1.run_sets.get() => 1,
            m1.running[0].get() => 1u64 << 6,
        );

        /* 2. Mailbox ignored -> direct KSM_SELECT fallback accepts descriptor | 0x0c. */
        let m2 = MockKsm::new([0, 0], 0, false, false, true, 0x0c, 0);
        checks!(m2.run(6, desc).is_ok());
        eqs!(
            m2.select.get() => 6,
            m2.direct_writes.get() => 1,
            m2.run_sets.get() => 1,
            m2.running[0].get() => 1u64 << 6,
        );

        /* 3. Genuine refusal (upper bits wrong) returns Err(readback) without KSM_RUN_SET. */
        let wrong = (desc ^ (1u64 << 5)) | 0x0c;
        let m3 = MockKsm::new([0, 0], 0, false, false, false, 0x0c, wrong);
        eqs!(m3.run(6, desc) => Err(wrong), m3.direct_writes.get() => 1, m3.run_sets.get() => 0);

        /* 4. High qid >= 64 with stuck KSM_RUNNING bounds poll to KSM_RUN_CLEAR_POLL_US. */
        let m4 = MockKsm::new([0, 1u64 << 6], 0, true, true, true, 0x0c, 0);
        checks!(m4.run(70, desc).is_ok());
        eqs!(
            m4.clear_hi.get() => 1u64 << 6,
            m4.delays.get() => fw::KSM_RUN_CLEAR_POLL_US,
            m4.barriers.get() => 2,
            m4.run_sets.get() => 0,
        );
    }
}
