// SPDX-License-Identifier: GPL-2.0-only

//! KUnit tests: Chip tables, board profiles, initdata, and firmware compatibility.

#[kernel::macros::kunit_tests(aurora_gpu_chip_initdata)]
mod suite {
    use super::super::helpers::*;
    use crate::*;
    use kernel::prelude::*;
    use kernel::uapi;
    use t6040_v26b123 as v;

    #[test]
    fn test_chip_table_coverage() {
        /* 8 Tier 3 G13/G14 + 5 Classic G15 + G16G/G16S/G16C + 2 G17P + 3 T6050 + 2 T8142 + G18G. */
        eqs!(chip::CHIPS.len() => 24, ok!(chip::lookup_by_id(0x6050)).gpu_variant => 'S' as u32);
        let ids = [
            0x8103, 0x6000, 0x6001, 0x6002, 0x8112, 0x6020, 0x6021, 0x6022, 0x8122, 0x6030,
            0x6031, 0x6032, 0x6034, 0x8132, 0x6040, 0x6041, 0x8140, 0x6050, 0x8142, 0x8152,
        ];
        checks!(ids.iter().all(|&id| chip::lookup_by_id(id).is_some()),
            chip::lookup_by_id(0xdead).is_none());
        let g15g = ok!(chip::lookup_by_id(0x8122));
        eqs!((g15g.gpu_gen, g15g.gpu_variant, g15g.hal_gen) => (15, 'G' as u32, 100),
            (g15g.max_tile_buffer_bytes, g15g.vm_compute_pipes, g15g.max_mesh_workgroups) => (32768, 2, 128),
            g15g.default_sgx_phys => 0x02_9000_0000);
        checks!(g15g.is_classic(), g15g.is_classic_g15(), !g15g.is_classic_g16(),
            !g15g.is_multicluster_host_block(), !g15g.has_classic_ring_header_tx(),
            g15g.has_flag(chip::CHIP_F_IDLE_POWER_OFF), !g15g.has_flag(chip::CHIP_F_AXI2AF),
            !g15g.has_flag(chip::CHIP_F_PMP_GPU_PREP),
            g15g.has_flag(chip::CHIP_F_ADT_OPPS),
            g15g.has_flag(chip::CHIP_F_NO_VERTEX_CLUSTERING),
            g15g.has_flag(chip::CHIP_F_SOFT_FAULTS_DEFAULT));
        /* Soft faults are on by default on M2, M3, M3 Pro and every part from M4 on. */
        for spec in chip::CHIPS.iter() {
            let on = spec.gpu_gen >= 16 || matches!(spec.chip_id, 0x8112 | 0x8122 | 0x6030);
            eqs!(spec.has_flag(chip::CHIP_F_SOFT_FAULTS_DEFAULT) => on);
        }
        let compute = |s: &chip::ChipSpec| (s.compute_channels(), s.firmware_cross_waits(),
            s.compute_visible_completion(), s.firmware_render_cross_waits(),
            s.compute_placement());
        for (id, cnt, var, board, comp) in [
            (0x0b03_1100, 0x0011_020a, 'S', &chip::M5_J714, (3, true, true, true, true)),
            (0x0b04_1100, 0x0011_040a, 'C', &chip::M5_J716C, (1, true, true, true, true)),
            (0x0b06_1100, 0x0002_040a, 'D', &chip::M5_J775D, (1, true, true, true, false)),
        ] {
            let s = ok!(chip::select_t6050(id, cnt));
            eqs!((s.chip_id, s.gpu_variant) => (0x6050, var as u32), compute(s) => comp);
            checks!(core::ptr::eq(ok!(s.m5), board), var != 'D' || ok!(s.m5).g17d_forms);
        }
        for spec in chip::CHIPS.iter().filter(|s| s.m5.is_none()) {
            let cross = spec.has_flag(chip::CHIP_F_RENDER_CROSS_WAITS);
            let comp = !spec.is_classic_or_tier3() || spec.is_classic();
            eqs!(compute(spec) => (1, comp, false, cross, false));
        }
        checks!([(0x0b06_1100, 0x0001_040a), (0x0b04_1100, 0x0002_040a), (0x0a04_1100, 0x0001_040a)]
            .iter().all(|&(id, cnt)| chip::select_t6050(id, cnt).is_none()),
            ok!(chip::lookup_by_id(0x6030)).vm_start <= 0x1_0000_0000);
    }

    #[test]
    fn test_m5_region_c_freelist_and_canonical_resv() {
        let mut rc = kbuf!(0x1ca0);
        initdata::encode_m5_region_c(&mut rc, 13, 0x1_8244, 3500);
        check_words!(rd32, &rc; 0x0024 => 0xbb8, 0x0030 => 1, 0x0034 => 1, 0x0038 => 1,
            0x0040 => 0x78, 0x0062 => 1, 0x0066 => 1, 0x006a => 3, 0x007c => 1,
            0x0088 => 0x1_8244, 0x008c => 1300, 0x0090 => 1300, 0x009c => 1400, 0x07c8 => 3500,
            0x07e4 => 0x3f19_999a, 0x07f4 => 1, 0x09a0 => 0x28, 0x09c0 => 2, 0x09c4 => 40,
            0x09d4 => 50, 0x09e0 => 50, 0x1c30 => 250, 0x1c80 => 0x300, 0x1c84 => 0x100);
        check_words!(rd16, &rc; 0x0058 => 0xffff, 0x005a => 0x28, 0x005c => 0xffff);
        eqs!(*ok!(rc.get(0x006e)) => 1, *ok!(rc.get(0x1c45)) => 1);
        let mut fl = [0u8; 0x100];
        cmd::encode_sksm_freelist_m5(&mut fl, 1, 0x11_0000_0000, 0x11_0001_0000,
            0xffff_fe00_0000_0000, 8, 8192, 0x40_0000, 0x4000, false);
        check_words!(rd32, &fl; 0x7c => 1, 0x80 => 1);
        cmd::encode_sksm_freelist_m5(&mut fl, 129, 0x12_0000_0000, 0x12_0001_0000,
            0xffff_fe00_0000_0000, 16, 16384, 0x40_0000, 0x4000, true);
        check_words!(rd32, &fl; 0x7c => 0, 0x80 => 4);
        let m5 = ok!(chip::CHIPS.iter().find(|c| c.chip_id == 0x6050));
        let ov = |a, b| vm::Vm::va_overlaps_reserved(m5, 0x10_0000_0000, 0x10_0200_0000, a, b);
        checks!(ov(0x80_0400_0000, 0x80_0440_0000), ov(0x81_0000_0000, 0x81_0004_0000),
            !ov(0x71_0000_0000, 0x71_0004_0000));
    }

    #[test]
    fn test_render_pairs_per_board() {
        use queue::render_depth as rd;
        let pro = ok!(chip::select_t6050(0x0b03_1100, 0x0011_020a));
        let max = ok!(chip::select_t6050(0x0b04_1100, 0x0011_040a));
        eqs!(pro.render_pairs() => 1, max.render_pairs() => 2,
            ok!(chip::lookup_by_id(0x8122)).render_pairs() => 1,
            ok!(chip::lookup_by_id(0x6030)).render_pairs() => 1,
            rd(true, pro.render_pairs()) => 64, rd(true, 1) => queue::sksm_render_slots(true),
            rd(true, max.render_pairs()) => 32,
            rd(false, 1) => queue::sksm_render_slots(false),
            queue::sksm_render_slots(false) => 36, rd(false, 2) => 32);
        checks!(ring::RenderLimits::of(pro).attachments, ring::RenderLimits::of(max).attachments,
            !ring::RenderLimits::of(pro).render_prior, ring::RenderLimits::of(max).render_prior);
        /* Every other command set takes exact counts, M5's and later only on two pairs. */
        for spec in &chip::CHIPS {
            let m5 = matches!(spec.cmd_abi, chip::CmdAbi::SksmHal300 | chip::CmdAbi::SksmHal400);
            let lim = ring::RenderLimits::for_queue(spec, spec.render_pairs());
            eqs!(lim.render_prior => !m5 || spec.render_pairs() > 1);
        }
    }

    #[test]
    fn test_firmware_ownership() {
        for base in chip::CHIPS.iter() {
            for ver in [[26, 6, 2], [27, 0, 0], [27, 1, 9], [27, 2, 0], [27, 3, 0]] {
                let Some((spec, prof)) = abi::select_firmware(base, Some(ver), true) else {
                    checks!(matches!(base.chip_id, 0x8140 | 0x8142), ver == [27, 3, 0]);
                    continue;
                };
                let eligible = driver::should_bind_generation(spec.gpu_gen, true, -1, -1)
                    && !abi::firmware_predates_profile(spec, prof, ver)
                    && !(spec.chip_id == 0x8142 && crate::fw_compat::legacy_m5(false, Some(ver)));
                let expected = match spec.gpu_gen {
                    13 | 14 => false,
                    15 | 16 => ver >= [27, 2, 0],
                    _ if spec.chip_id == 0x8142 => ver >= [27, 0, 0],
                    _ => true,
                };
                eqs!(eligible => expected);
            }
        }
        let old = [26, 6, 2];
        let dual = chip::select_sksm_for_fw(ok!(chip::lookup_by_id(0x8140)), old);
        let prof = abi::select_profile(dual, Some(old));
        checks!([prof.major, prof.minor, prof.patch] == old,
            !abi::firmware_predates_profile(dual, prof, old));
    }

    #[test]
    fn test_fw_version_placeholder_fallback() {
        let zero = [0u8; 12];
        let v27_2 = [0, 0, 0, 27, 0, 0, 0, 2, 0, 0, 0, 0];
        let v26_6_2 = [0, 0, 0, 26, 0, 0, 0, 6, 0, 0, 0, 2];

        /* Unfilled <0 0 0> GPU placeholders fall through to /chosen, then None. */
        eqs!(
            crate::fw_compat::resolve_os_fw_version(Some(&zero), Some(b"27.2\0"), None)
                => Some([27, 2, 0]),
            crate::fw_compat::resolve_os_fw_version(Some(&zero), None, Some(b"27.2\0"))
                => Some([27, 2, 0]),
            crate::fw_compat::resolve_os_fw_version(Some(&zero), Some(b"26.6.2\0"), None)
                => Some([26, 6, 2]),
            crate::fw_compat::resolve_os_fw_version(Some(&zero), None, Some(b"26.6.2\0"))
                => Some([26, 6, 2]),
            crate::fw_compat::resolve_os_fw_version(Some(&zero), None, None)
                => None,
            crate::fw_compat::resolve_os_fw_version(
                Some(&zero), Some(b"0.0.0\0"), Some(b"27.2\0")
            ) => Some([27, 2, 0]),
            crate::fw_compat::resolve_os_fw_version(
                Some(&zero), Some(b"0.0.0\0"), Some(b"0.0\0")
            ) => None,
            /* Non-zero GPU property keeps precedence over /chosen. */
            crate::fw_compat::resolve_os_fw_version(Some(&v27_2), Some(b"26.6.2\0"), None)
                => Some([27, 2, 0]),
            crate::fw_compat::resolve_os_fw_version(Some(&v26_6_2), Some(b"27.2\0"), None)
                => Some([26, 6, 2]),
        );

        /* Verify Classic M3/M4 ownership for placeholder DT cases. */
        for id in [0x8122, 0x6030, 0x6032, 0x8132] {
            let spec = ok!(chip::lookup_by_id(id));
            let prof = abi::select_profile(spec, None);

            let ver_27_2 = crate::fw_compat::resolve_os_fw_version(
                Some(&zero), Some(b"27.2\0"), None,
            );
            eqs!(ver_27_2 => Some([27, 2, 0]));
            checks!(!ver_27_2.is_some_and(|v| abi::firmware_predates_profile(spec, prof, v)));

            let ver_26_6 = crate::fw_compat::resolve_os_fw_version(
                Some(&zero), None, Some(b"26.6.2\0"),
            );
            eqs!(ver_26_6 => Some([26, 6, 2]));
            checks!(ver_26_6.is_some_and(|v| abi::firmware_predates_profile(spec, prof, v)));

            let ver_none = crate::fw_compat::resolve_os_fw_version(Some(&zero), None, None);
            eqs!(ver_none => None);
            checks!(!ver_none.is_some_and(|v| abi::firmware_predates_profile(spec, prof, v)));
        }
    }

    #[test]
    fn test_classic_compute_slot_va_layout() {
        eqs!(
            fw::CL_WORK_SLOTS => 64,
            fw::CL_WORK_TOTAL_BYTES => 64 * fw::CL_WORK_SLOT_STRIDE,
            fw::CLASSIC_MAX_COMP_RING_ENTRIES => 3
        );
        checks!(
            fw::CL_WORK_SLOTS <= fence::STAMP_RING_SIZE,
            fw::CL_WORK_SLOTS * (fw::CLASSIC_MAX_COMP_RING_ENTRIES as usize) < 0x100,
            fw::CL_WORK_SLOT_STRIDE >= 0x30c0,
            fw::CL_QSTATE_OFF + 0x80 <= fw::CL_PIPE_SCRATCH_BYTES,
            initdata::CLASSIC_LOWER_UMA_VA + 0x8000 <= initdata::CLASSIC_LOWER_PARAM_VA,
            initdata::CLASSIC_LOWER_PARAM_VA + 0x8000 <= fw::CL_WORK_BASE_GVA
        );
        let comp_stride = fw::CL_WORK_TOTAL_BYTES as u64;
        for qid in 0..fw::CLASSIC_COMP_MAX_PIPES {
            let base = fw::CL_WORK_BASE_GVA + (qid as u64) * comp_stride;
            checks!(
                base % (chip::PAGE_SIZE as u64) == 0,
                base + comp_stride <= fw::CL_R_WORK_BASE_GVA
            );
            if qid + 1 < fw::CLASSIC_COMP_MAX_PIPES {
                let next = fw::CL_WORK_BASE_GVA + ((qid + 1) as u64) * comp_stride;
                checks!(base + comp_stride <= next);
            }
        }
        let comp_end = fw::CL_WORK_BASE_GVA + (fw::CLASSIC_COMP_MAX_PIPES as u64) * comp_stride;
        let rend_end = fw::CL_R_WORK_BASE_GVA
            + (fw::CLASSIC_RENDER_MAX_PAIRS as u64) * (fw::CL_R_WORK_TOTAL_BYTES as u64);
        checks!(comp_end <= fw::CL_R_WORK_BASE_GVA, rend_end <= 0x70_0400_0000);
        checks!(
            fw::classic_comp_ring_ready(128, 0, 0, true),
            !fw::classic_comp_ring_ready(128, 0, 2, true),
            fw::classic_comp_ring_ready(128, 2, 2, true),
            !fw::classic_comp_ring_ready(128, 2, 4, true),
            fw::classic_comp_ring_ready(10, 140, 138, true),
            fw::classic_comp_ring_ready(10, 140, 140, true),
            !fw::classic_comp_ring_ready(10, 140, 142, true),
            !fw::classic_comp_ring_ready(10, 140, 0, true),
            fw::classic_comp_ring_ready(252, 0, 0, true),
            !fw::classic_comp_ring_ready(253, 0, 0, true),
            !fw::classic_comp_ring_ready(254, 0, 0, true),
            !fw::classic_comp_ring_ready(255, 0, 0, true),
            fw::classic_comp_ring_ready(128, 0, 126, false),
            !fw::classic_comp_ring_ready(253, 0, 0, false)
        );
    }

    #[test]
    fn test_v26b123_telemetry_decoders() {
        use t6040_v26b123::{
            v26b123_next_temp_gen, v26b123_power_mw, v26b123_target_freq_hz, v26b123_temp_step,
            V26B123_MAX_SANE_POWER_MW, V26B123_TEMP_INVALID_SENTINEL,
        };

        /* Filtered GPU power in mW from power_state + 0x05e0. */
        eqs!(
            v26b123_power_mw(0) => Some(0),
            v26b123_power_mw(14_250) => Some(14_250),
            v26b123_power_mw(70_000) => Some(70_000),
            v26b123_power_mw(V26B123_MAX_SANE_POWER_MW) => Some(V26B123_MAX_SANE_POWER_MW),
            v26b123_power_mw(V26B123_MAX_SANE_POWER_MW + 1) => None,
            v26b123_power_mw(u32::MAX) => None,
        );

        /* Arbitrated target operating point (hundredths of a pstate) -> Hz. */
        let mhz = [0, 338, 618, 796, 924, 1056, 1188, 1296, 1398, 1488, 1578];
        eqs!(
            v26b123_target_freq_hz(0, &mhz) => Some(0),
            v26b123_target_freq_hz(50, &mhz) => Some(169_000_000),
            v26b123_target_freq_hz(100, &mhz) => Some(338_000_000),
            v26b123_target_freq_hz(150, &mhz) => Some(478_000_000),
            v26b123_target_freq_hz(525, &mhz) => Some(1_089_000_000),
            v26b123_target_freq_hz(1000, &mhz) => Some(1_578_000_000),
            v26b123_target_freq_hz(1001, &mhz) => None,
            v26b123_target_freq_hz(u32::MAX, &mhz) => None,
            v26b123_target_freq_hz(100, &[0]) => None,
            v26b123_target_freq_hz(100, &[0, 0]) => None,
        );

        /* Temperature generation handshake and epoch freshness. */
        eqs!(
            v26b123_next_temp_gen(0) => 1,
            v26b123_next_temp_gen(1) => 2,
            v26b123_next_temp_gen(u32::MAX) => 1,
            v26b123_temp_step(45, 0, 0, 0) => (None, Some(1), 0),
            v26b123_temp_step(45, 1, 0, 0) => (None, None, 0),
            v26b123_temp_step(45, 1, 1, 0) => (Some(45), Some(2), 1),
            /* Back-to-back read before firmware echoes gen 2 keeps same-epoch value. */
            v26b123_temp_step(45, 2, 1, 1) => (Some(45), None, 1),
            /* New power epoch with cleared epoch_gen rejects stale prior-epoch gen 1. */
            v26b123_temp_step(45, 2, 1, 0) => (None, None, 0),
            /* Invalid sentinel and out-of-range values fail closed but still advance gen. */
            v26b123_temp_step(V26B123_TEMP_INVALID_SENTINEL, 2, 2, 1) => (None, Some(3), 0),
            v26b123_temp_step(0, 3, 3, 0) => (None, Some(4), 0),
            v26b123_temp_step(-5, 4, 4, 0) => (None, Some(5), 0),
            v26b123_temp_step(201, 5, 5, 0) => (None, Some(6), 0),
            /* Wraparound across u32::MAX skips 0. */
            v26b123_temp_step(52, u32::MAX, u32::MAX, 0) => (Some(52), Some(1), u32::MAX),
            v26b123_temp_step(52, 1, u32::MAX, u32::MAX) => (Some(52), None, u32::MAX),
        );
    }

    #[test]
    fn test_m5_initdata_abi_profiles() {
        use core::ptr::null_mut as nul;
        let spec = ok!(chip::select_t6050(0x0b04_1100, 0x0011_040a));
        let topo = chip::Topology::discover(spec, nul(), 0, false);
        let mut opp = chip::OppTable::load(nul(), false, 720);
        let mk = |v: &mut KVVec<u8>, gpu_va: u64| initdata::FwBuf {
            cpu: v.as_mut_ptr(), pages_ptr: core::ptr::null(), nr_pages: 0, gpu_va, size: v.len(),
        };
        let empty = initdata::FwBuf::empty;
        let va = |gpu_va| initdata::FwBuf { gpu_va, ..empty() };
        let (bva, pva, ra_va, ks_va) = (
            0xffff_fc20_0013_4000u64, 0xffff_fc20_0020_0000u64,
            0xffff_fc20_0011_0000u64, 0xffff_fc20_0050_0000u64,
        );
        let run = |prof: &'static abi::AbiProfile, opp: &chip::OppTable| {
            let (mut root, mut reg_a, mut bundle, mut priv_c, mut policy) = (
                wire_buf(0xc000), wire_buf(0x4000), wire_buf(0x34000),
                wire_buf(0x180000), wire_buf(0x4000),
            );
            let mut data = initdata::InitData {
                profile: prof, root: mk(&mut root, 0xffff_fc20_0010_8000),
                region_a: mk(&mut reg_a, ra_va), fwctl: va(0xffff_fc20_0011_8000),
                log_buf: empty(), bundle: mk(&mut bundle, bva), sksm_rings: empty(),
                priv_cluster: mk(&mut priv_c, pva),
                hwdata_b: empty(), policy: mk(&mut policy, 0xffff_fc20_0012_0000),
                qos: va(0xffff_fc20_0051_0000), zero_page: va(0xffff_fc20_0052_0000),
                pb_desc: empty(), page_pool_desc: empty(), comp_ring0: va(0xffff_fc20_0060_0000),
                comp_ring1: empty(), lower_uma: va(ks_va), lower_param: empty(),
                pri_ctrl_state: nul(), sec_ctrl_state: nul(), pri_devctl_ring: nul(),
                sec_devctl_ring: nul(), event_state: nul(), event_ring: nul(),
                sec_event_state: nul(), sec_event_ring: nul(), work_states: [nul(); 12],
                work_rings: [nul(); 12], ready_ctrl_word: nul(), pri_devctl_prod: 0,
            };
            initdata::populate_sksm_bundle(spec, &topo, None, opp, &mut data);
            (root, bundle, priv_c)
        };
        let (root0, b0, p0) = run(&abi::PROFILE_HAL300_27_0, &opp);
        check_words!(rd64, &root0;
            0x00 => abi::ROOT_VER_HAL300_27_0, 0x18 => bva + 0x2a380, 0xa8 => pva + 0x00f200,
            0x8018 => bva + 0x2e840, 0x80a8 => pva + 0x0c34c0, 0x80c0 => pva + 0x1777c0,
        );
        check_words!(rd64, &b0;
            0x27dc => ks_va, 0x5380 + 0x8254 => pva + 0x177880, 0x5380 + 0x11a1c => ra_va + 0x2000,
        );
        check_words!(rd32, &p0; 0x00ea80 + 0x774 => 1);
        check_words!(rd64, &p0;
            0x00ea80 + 0x778 => pva + 0x340 + 0xe71c, 0x340 + 0xe720 => pva + 0x00ea80 + 0x774,
        );
        let (root2, b2, p2) = run(&abi::PROFILE_HAL300_27_2, &opp);
        check_words!(rd64, &root2;
            0x00 => abi::ROOT_VER_HAL300_27_2, 0x18 => bva + 0x2a400, 0xa8 => pva + 0x00f240,
            0x8018 => bva + 0x2e8c0, 0x80a8 => pva + 0x0c3500, 0x80c0 => pva + 0x177800,
        );
        check_words!(rd64, &b2;
            0x27dc => ks_va, 0x5380 + 0x8254 => 0, 0x5380 + 0x8284 => pva + 0x1778c0,
            0x5380 + 0x11a1c => 0, 0x5380 + 0x11a4c => ra_va + 0x2000,
            0x2a400 + 0x254 + 3 * 8 => bva + 0x17ac0, 0x2a400 + 0x254 + 4 * 8 => bva + 0x17b40,
            0x2a400 + 0x20 + 9 * 32 + 24 => bva + 0x18400,
            0x2a400 + 0x20 + 12 * 32 + 24 => bva + 0x2a8c0,
            0x2e8c0 + 0x20 + 12 * 32 => pva + 0x1777c0,
            0x2e8c0 + 0x20 + 12 * 32 + 24 => bva + 0x2ed80,
        );
        check_words!(rd32, &b2;
            0x5380 + 0x492c => 5000, 0x5380 + 0x4a14 => 1600,
            0x5380 + 0x11a64 + 0x30 => 3, 0x5380 + 0x121b0 + 0x30 => 0x4524_9000,
        );
        check_words!(rd32, &p2; 0x00ea80 + 0x60c => 5000, 0x00ea80 + 0x784 => 1);
        check_words!(rd64, &p2;
            0x00ea80 + 0x788 => pva + 0x340 + 0xe71c, 0x340 + 0xe720 => pva + 0x00ea80 + 0x784,
        );
        eqs!(
            initdata::m5_submission_history_offs(abi::FwAbiId::V27_0) => (0x73c, 0x74c, 0x750),
            initdata::m5_submission_history_offs(abi::FwAbiId::V27_2) => (0x74c, 0x75c, 0x760),
        );
        let (root3, b3, _) = run(&abi::PROFILE_HAL300_27_3, &opp);
        check_words!(rd64, &root3; 0x00 => abi::ROOT_VER_HAL300_27_2);
        check_words!(rd64, &b3;
            0x5380 + 0x8284 => pva + 0x1778c0, 0x5380 + 0x11a4c => ra_va + 0x2000, 0x27e0 => ks_va,
        );
        check_words!(rd32, &b3; 0x2720 => 5000, 0x2846 => 1, 0x284a => 1);
        // The part's own memory controllers: that one word. All eight is what no mask gives.
        check_words!(rd64, &b2; 0x10a8 => 0xff);
        for mask in [0xffu64, 0x3f] {
            opp.m5_mcc_mask = Some(mask);
            let (root, mut b, p) = run(&abi::PROFILE_HAL300_27_2, &opp);
            check_words!(rd64, &b; 0x10a8 => mask);
            b[0x10a8] = 0xff;
            checks!(root[..] == root2[..], b[..] == b2[..], p[..] == p2[..]);
        }
    }

    #[test]
    fn test_m5_max_memory_controllers() {
        let (max, ultra) = (&chip::M5_J716C, &chip::M5_J775D);
        for mask in [0xffu32, 0x3f, 0xb7, 0x80, 1] {
            eqs!(max.loader_mcc_mask(mask) => Some(u64::from(mask)));
        }
        for word in [0u32, 0x100, 0x1ff, u32::MAX, 0x3f00_0000] {
            eqs!(max.loader_mcc_mask(word) => None);
        }
        eqs!(ultra.loader_mcc_mask(0x3f) => None, chip::M5_J714.loader_mcc_mask(0xf) => None);

        let spec = ok!(chip::select_t6050(0x0b04_1100, 0x0011_040a));
        checks!(spec.m5.is_some_and(|b| core::ptr::eq(b, max)));
        let (esz, phys) = (core::mem::size_of::<abi::FwRegmapEntry>(), spec.default_sgx_phys);
        let (mut full, mut hw) = (kbuf!(0x2000), kbuf!(0x2000));
        initdata::populate_mmio_regmap(spec, phys, None, &mut full);
        let s3 = 0x640 + 3 * esz;
        check_words!(rd64, &full; s3 => 0x22_2010_4000);
        check_words!(rd32, &full; s3 + 0x10 => 8 * 0x18000, s3 + 0x14 => 0x18000);
        // All eight, no mask, and masks without windows: byte for byte the full map.
        for mask in [None, Some(0xff), Some(0), Some(0x1ff)] {
            hw.fill(0);
            initdata::populate_mmio_regmap_mcc(spec, phys, None, mask, &mut hw);
            checks!(hw[..] == full[..]);
        }
        // Fewer: their windows only. Later slots move down, and nothing else changes.
        for (mask, first) in [(0x3fu64, 0u64), (0xfc, 2), (0xb7, 0)] {
            hw.fill(0);
            initdata::populate_mmio_regmap_mcc(spec, phys, None, Some(mask), &mut hw);
            check_words!(rd64, &hw; s3 => 0x22_2010_4000 + first * 0x200_0000,
                s3 + 8 => rd64(&full, s3 + 8));
            check_words!(rd32, &hw; s3 + 0x10 => mask.count_ones() * 0x18000,
                s3 + 0x14 => 0x18000);
            let gone = u64::from(8 - mask.count_ones()) * 0x18000;
            for w in spec.mmio.windows.iter().filter(|w| w.slot > 3) {
                let o = 0x640 + usize::from(w.slot) * esz;
                eqs!(rd64(&hw, o + 8) => rd64(&full, o + 8) - gone,
                    hw[o..o + 8] == full[o..o + 8] => true,
                    hw[o + 16..o + esz] == full[o + 16..o + esz] => true);
            }
        }
    }

    #[test]
    fn test_m5_27_2_g17d_policy_words() {
        let common: &[(usize, u32)] = &[(0x492c, 5000), (0x4a14, 1600)];
        let g17d: &[(usize, u32)] = &[
            (0x4920, 2500), (0x4928, 800), (0x492c, 1100), (0x49e4, 0), (0x4a14, 1600),
        ];
        eqs!(
            initdata::m5_27_2_policy_words(&chip::M5_J775D) => g17d,
            initdata::m5_27_2_policy_words(&chip::M5_J714) => common,
            initdata::m5_27_2_policy_words(&chip::M5_J716C) => common,
        );
    }

    #[test]
    fn test_classic_priv_cluster_layout() {
        use core::ptr::null_mut as nm;
        let spec = ok!(chip::lookup_by_id(0x8132));
        let (prof, opp) = (abi::select_profile(spec, None), chip::OppTable::load(nm(), false, 720));
        let e = initdata::FwBuf::empty;
        let mk = |v: &mut KVVec<u8>, gpu_va| initdata::FwBuf {
            cpu: v.as_mut_ptr(), pages_ptr: core::ptr::null(), nr_pages: 0, gpu_va, size: v.len(),
        };
        let vb = |gpu_va| initdata::FwBuf { gpu_va, ..e() };
        let (mut root, mut bundle) = (wire_buf(prof.initdata_root_size), wire_buf(0x8000));
        let mut priv_c = wire_buf(initdata::CLASSIC_PRIV_CLUSTER_SIZE);
        let (mut hwdata_b, mut policy) = (wire_buf(0x8000), wire_buf(0x4000));
        let (bva, pva) = (fw_va(0x12_c000), fw_va(0x13_8000));
        let log_buf = initdata::FwBuf {
            gpu_va: fw_va(0x11_8000), size: initdata::CLASSIC_LOG_BUF_SIZE, ..e()
        };
        let mut data = initdata::InitData {
            profile: prof, root: mk(&mut root, fw_va(0x10_0000)),
            region_a: vb(fw_va(0x10_8000)), fwctl: vb(fw_va(0x11_0000)), log_buf,
            bundle: mk(&mut bundle, bva), sksm_rings: e(), priv_cluster: mk(&mut priv_c, pva),
            hwdata_b: mk(&mut hwdata_b, fw_va(0x23_c000)),
            policy: mk(&mut policy, fw_va(0x24_8000)),
            qos: e(), zero_page: e(), pb_desc: e(), page_pool_desc: e(), comp_ring0: e(),
            comp_ring1: e(), lower_uma: vb(fw_va(0x25_0000)), lower_param: vb(fw_va(0x25_c000)),
            pri_ctrl_state: nm(), sec_ctrl_state: nm(), pri_devctl_ring: nm(),
            sec_devctl_ring: nm(), event_state: nm(), event_ring: nm(), sec_event_state: nm(),
            sec_event_ring: nm(), work_states: [nm(); 12], work_rings: [nm(); 12],
            ready_ctrl_word: nm(), pri_devctl_prod: 0,
        };
        initdata::populate_classic_bundle(spec, 0, None, &opp, 10, &mut data);
        let off = |va: u64| { assert!(va >= pva); (va - pva) as usize };
        let bo = |o: usize| off(rd64(&bundle, 0x3000 + o));
        /* Classic ABI places KTRACE state/ring at +0x1e0/+0x1e8 and STATISTICS
         * state/ring at +0x1f0/+0x1f8, matching fw.rs stats_state_ptr (+0x00c0)
         * and CLASSIC_STATS_RING_FROM_STATE (0x0a000 - 0x000c0). */
        eqs!(
            bo(0x1e0) => 0x00100, bo(0x1e8) => 0xf4000,
            bo(0x1f0) => 0x000c0, bo(0x1f8) => 0x0a000,
        );
        let regions = [
            (bo(0x1a0), 0x30), (bo(0x1c0), 0x30),
            (off(rd64(&root, core::mem::offset_of!(abi::FwRoot, status_a_va))), 0x20),
            (bo(0x1e0), 0x30), (bo(0x1f0), 0x30), (off(rd64(&hwdata_b, 0x3b98)), 0x4),
            (bo(0x1d0), 0x1b0), (bo(0x20), 12 * 0x40), (bo(0x1b8), 0x4000), (bo(0x1c8), 0x4800),
            (bo(0x1e8), 0x9000),
            (off(rd64(&root, core::mem::offset_of!(abi::FwRoot, status_b_va))), 0xedd0),
            (bo(0x2c8), 0x4000), (bo(0x254), 0xc18), (bo(0x25c), 0x1248), (bo(0x264), 0xe10),
            (bo(0x26c), 0x60), (bo(0x38), 12 * 0x2000), (bo(0x1d8), 0x28800),
            (bo(0x200), 0x79800), (bo(0x1f8), 0x4800),
        ];
        for (i, &(sa, la)) in regions.iter().enumerate() {
            let ea = sa + la;
            assert!(ea <= initdata::CLASSIC_PRIV_CLUSTER_SIZE);
            for &(sb, lb) in &regions[i + 1..] { assert!(ea <= sb || sb + lb <= sa); }
        }
    }

    #[test]
    fn test_t8122_g15g_initdata_and_mmio_invariants() {
        use core::ptr::null_mut as nm;
        let g15g = ok!(chip::lookup_by_id(0x8122));
        let g15s = ok!(chip::lookup_by_id(0x6030));
        let g15c = ok!(chip::lookup_by_id(0x6031));
        let g16g = ok!(chip::lookup_by_id(0x8132));

        /* G15G ClassicHandoff contract matches g16/hw.rs::t8122 (apple,m3-handoff-version v2)
         * and validates 27.2.x structural segment layout (ascending 16 KiB-aligned kernel-half VAs). */
        let h = ok!(g15g.classic_layout().handoff.as_ref());
        let valid_vas = [
            0xffff_fc00_0000_0000,
            0xffff_fc00_0006_4000,
            0xffff_fc00_0011_8000,
        ];
        eqs!(h.property => c"apple,m3-handoff-version",
            g15g.classic_layout().main_core_slots => None,
            g15g.classic_layout().supports_render_scs => true,
            g15g.classic_fs_uma_ptc() => 0x9f_0040_0020);
        checks!(
            abi::validate_classic_handoff(h, 2, [27, 2, 0], valid_vas, [0x1, 0x10, 0x0]),
            abi::validate_classic_handoff(
                h,
                2,
                [27, 2, 1],
                [0xffff_fc00_0000_4000, 0xffff_fc00_0008_0000, 0xffff_fc00_0020_0000],
                h.seg_flags,
            ),
            !abi::validate_classic_handoff(h, 2, [14, 8, 3], valid_vas, h.seg_flags),
            !abi::validate_classic_handoff(h, 1, [27, 2, 0], valid_vas, h.seg_flags),
            !abi::validate_classic_handoff(
                h,
                2,
                [27, 2, 0],
                [valid_vas[0] + 0x1000, valid_vas[1], valid_vas[2]],
                h.seg_flags,
            ),
            !abi::validate_classic_handoff(
                h,
                2,
                [27, 2, 0],
                [valid_vas[1], valid_vas[0], valid_vas[2]],
                h.seg_flags,
            ),
            !abi::validate_classic_handoff(
                h,
                2,
                [27, 2, 0],
                [0x1_0000_0000, valid_vas[1], valid_vas[2]],
                h.seg_flags,
            ),
            !abi::validate_classic_handoff(h, 2, [27, 2, 0], valid_vas, [0x1, 0x20, 0x0]),
        );

        /* MMIO_PROFILE_G15G: 16 windows, zero overlap with empty_rw_mask, exact regmap entries. */
        eqs!(g15g.mmio.windows.len() => 16, g15g.mmio.max_slots => 60);
        let mut seen = 0u64;
        for w in g15g.mmio.windows {
            checks!(w.slot < g15g.mmio.max_slots);
            let bit = 1u64 << w.slot;
            eqs!(seen & bit => 0, g15g.mmio.empty_rw_mask & bit => 0);
            seen |= bit;
        }
        let esz = core::mem::size_of::<abi::FwRegmapEntry>();
        let mut hw = kbuf!(0x2000);
        initdata::populate_mmio_regmap(g15g, g15g.default_sgx_phys, None, &mut hw);
        let s = |slot: usize| 0x640 + slot * esz;
        check_words!(rd64, &hw;
            s(0) => 0x2_d101_4000, s(3) => 0x2_201c_4000, s(12) => 0x3_1145_c000,
            s(17) => 0x2_9000_0000, s(33) => 0x2_90d5_0000, s(40) => 0x2_90e0_0000,
            s(45) => 0x2_90e1_c000,
        );
        check_words!(rd32, &hw;
            s(3) + 0x10 => 0x30000, s(3) + 0x14 => 0x18000,
            s(10) + 0x20 => 0, s(14) + 0x20 => 0, s(33) + 0x20 => 2,
            s(2) + 0x20 => 2, s(5) + 0x20 => 2, s(35) + 0x20 => 2,
            s(38) + 0x20 => 2, s(42) + 0x20 => 2, s(46) + 0x20 => 2, s(48) + 0x20 => 2,
        );

        let build = |spec: &'static chip::ChipSpec| {
            let (prof, opp) =
                (abi::select_profile(spec, None), chip::OppTable::load(nm(), false, 720));
            let e = initdata::FwBuf::empty;
            let mk = |v: &mut KVVec<u8>, gpu_va| initdata::FwBuf {
                cpu: v.as_mut_ptr(), pages_ptr: core::ptr::null(), nr_pages: 0, gpu_va,
                size: v.len(),
            };
            let vb = |gpu_va| initdata::FwBuf { gpu_va, ..e() };
            let (mut root, mut bundle) = (wire_buf(prof.initdata_root_size), wire_buf(0x8000));
            let mut priv_c = wire_buf(initdata::CLASSIC_PRIV_CLUSTER_SIZE);
            let (mut hwdata_b, mut policy) =
                (wire_buf(spec.classic_layout().power_alloc_bytes), wire_buf(0x4000));
            let (bva, pva) = (fw_va(0x12_c000), fw_va(0x13_8000));
            let log_buf = initdata::FwBuf {
                gpu_va: fw_va(0x11_8000), size: initdata::CLASSIC_LOG_BUF_SIZE, ..e()
            };
            let mut data = initdata::InitData {
                profile: prof, root: mk(&mut root, fw_va(0x10_0000)),
                region_a: vb(fw_va(0x10_8000)), fwctl: vb(fw_va(0x11_0000)), log_buf,
                bundle: mk(&mut bundle, bva), sksm_rings: e(), priv_cluster: mk(&mut priv_c, pva),
                hwdata_b: mk(&mut hwdata_b, fw_va(0x23_c000)),
                policy: mk(&mut policy, fw_va(0x24_8000)),
                qos: e(), zero_page: e(), pb_desc: e(), page_pool_desc: e(), comp_ring0: e(),
                comp_ring1: e(), lower_uma: vb(fw_va(0x25_0000)),
                lower_param: vb(fw_va(0x25_c000)),
                pri_ctrl_state: nm(), sec_ctrl_state: nm(), pri_devctl_ring: nm(),
                sec_devctl_ring: nm(), event_state: nm(), event_ring: nm(),
                sec_event_state: nm(), sec_event_ring: nm(), work_states: [nm(); 12],
                work_rings: [nm(); 12], ready_ctrl_word: nm(), pri_devctl_prod: 0,
            };
            initdata::populate_classic_bundle(spec, 0, None, &opp, 10, &mut data);
            (root, bundle, policy, hwdata_b, pva, opp.count as u32)
        };

        /* G15G: G15 root version + globals +5 + G15G power words, StateBlock TX + Standard13. */
        let (root, bundle, glob, pwr, pva, opp_cnt) = build(g15g);
        eqs!(rd64(&root, 0) => abi::ROOT_VER_CLASSIC_G15_27_2);
        let rt = 0x3000usize;
        check_words!(rd64, &bundle;
            rt + 0x008 => 0, rt + 0x018 => initdata::FW_SCRATCH_VA_42BIT,
            rt + 0x020 => pva + 0x400, rt + 0x028 => pva + 0x410,
            rt + 0x030 => pva + 0x420, rt + 0x038 => pva + 0x31000,
            rt + 0x1a0 => pva, rt + 0x1a8 => pva + 0x10,
            rt + 0x1b0 => pva + 0x20, rt + 0x1b8 => pva + 0x1000,
        );
        check_words!(rd32, &bundle; 0x277e => 1, 0x275c => 0, 0x2786 => 0, 0x278a => 0);
        /* G15 globals +5 shift at 0xe28 => 0xe2d = 3; no G15S 0xe31 policy word. Idle power-off:
         * core off after 40 ms, then Fender after 2 ms (stock `set_runtime_idle_delays`). */
        check_words!(rd32, &glob; 0x0e2d => 3, 0x0e31 => 0, 0x09bc => 40, 0x09c0 => 2);
        check_words!(rd32, &pwr; 0x2f34 => 1, 0x6ac8 => 1, 0x62b4 => opp_cnt);
        eqs!(cmd::classic_cluster_meta_capacity(1) => 0);

        /* G15S regression check: RingHeader TX + split scratch + G15S policy, no G15G words. */
        let (root_s, bundle_s, glob_s, pwr_s, pva_s, _) = build(g15s);
        eqs!(rd64(&root_s, 0) => abi::ROOT_VER_CLASSIC_G15_27_2);
        check_words!(rd64, &bundle_s;
            rt + 0x018 => initdata::FW_SCRATCH_VA_42BIT + 0x12068,
            rt + 0x028 => pva_s + 0x408, rt + 0x030 => pva_s + 0x31000,
            rt + 0x038 => pva_s + 0x31008, rt + 0x1a8 => pva_s + 0x08,
        );
        checks!(rd64(&bundle_s, rt + 0x008) != 0);
        check_words!(rd32, &bundle_s; 0x275c => 1, 0x2786 => 1, 0x278a => 1);
        check_words!(rd32, &glob_s; 0x0e2d => 3, 0x0e31 => 1, 0x09bc => 40, 0x09c0 => 2);
        check_words!(rd32, &pwr_s; 0x2f34 => 0, 0x6ac8 => 0, 0x62b4 => 0);

        /* G15C regression check: G15C root version + RingHeader TX + +0x408 shift, no G15G words. */
        let (root_c, bundle_c, glob_c, pwr_c, pva_c, _) = build(g15c);
        eqs!(rd64(&root_c, 0) => abi::ROOT_VER_CLASSIC_G15C_27_2);
        checks!(g15c.has_classic_ring_header_tx());
        check_words!(rd64, &bundle_c; rt + 0x028 => pva_c + 0x408, rt + 0x1a8 => pva_c + 0x08);
        check_words!(rd32, &glob_c; 0x0e2d + 0x408 => 3, 0x0e31 + 0x408 => 1);
        check_words!(rd32, &pwr_c; 0x2f34 => 0, 0x6ac8 => 0, 0x62b4 => 0);

        /* G16G regression check: G16G root version + globals +4, no G15G words. */
        let (root_4, _, glob_4, pwr_4, _, _) = build(g16g);
        eqs!(rd64(&root_4, 0) => abi::ROOT_VER_CLASSIC_G16G_27_2);
        check_words!(rd32, &glob_4; 0x0e2c => 3, 0x0e31 => 0, 0x09bc => 40, 0x09c0 => 2);
        check_words!(rd32, &pwr_4; 0x2f34 => 0, 0x6ac8 => 0, 0x62b4 => 0);
    }

    fn populate_classic_buffers(
        spec: &'static chip::ChipSpec,
    ) -> (KVVec<u8>, KVVec<u8>, KVVec<u8>) {
        use core::ptr::null_mut as nm;
        let prof = abi::select_profile(spec, None);
        let mut opp = chip::OppTable::load(nm(), false, 720);
        /* 11 G16G OPP states: ceiling = (11 - 1).clamp(1, 10) = 10 -> 1000 scaled. */
        opp.count = 11;
        let e = initdata::FwBuf::empty;
        let mk = |v: &mut KVVec<u8>, gpu_va| initdata::FwBuf {
            cpu: v.as_mut_ptr(), pages_ptr: core::ptr::null(), nr_pages: 0, gpu_va,
            size: v.len(),
        };
        let vb = |gpu_va| initdata::FwBuf { gpu_va, ..e() };
        let (mut root, mut bundle) = (wire_buf(prof.initdata_root_size), wire_buf(0x8000));
        let mut priv_c = wire_buf(initdata::CLASSIC_PRIV_CLUSTER_SIZE);
        let (mut hwdata_b, mut policy) =
            (wire_buf(spec.classic_layout().power_alloc_bytes), wire_buf(0x4000));
        let log_buf = initdata::FwBuf {
            gpu_va: fw_va(0x11_8000), size: initdata::CLASSIC_LOG_BUF_SIZE, ..e()
        };
        let mut data = initdata::InitData {
            profile: prof, root: mk(&mut root, fw_va(0x10_0000)),
            region_a: vb(fw_va(0x10_8000)), fwctl: vb(fw_va(0x11_0000)), log_buf,
            bundle: mk(&mut bundle, fw_va(0x12_c000)), sksm_rings: e(),
            priv_cluster: mk(&mut priv_c, fw_va(0x13_8000)),
            hwdata_b: mk(&mut hwdata_b, fw_va(0x23_c000)),
            policy: mk(&mut policy, fw_va(0x24_8000)),
            qos: e(), zero_page: e(), pb_desc: e(), page_pool_desc: e(), comp_ring0: e(),
            comp_ring1: e(), lower_uma: vb(fw_va(0x25_0000)),
            lower_param: vb(fw_va(0x25_c000)),
            pri_ctrl_state: nm(), sec_ctrl_state: nm(), pri_devctl_ring: nm(),
            sec_devctl_ring: nm(), event_state: nm(), event_ring: nm(), sec_event_state: nm(),
            sec_event_ring: nm(), work_states: [nm(); 12], work_rings: [nm(); 12],
            ready_ctrl_word: nm(), pri_devctl_prod: 0,
        };
        initdata::populate_classic_bundle(spec, 0, None, &opp, 10, &mut data);
        (hwdata_b, bundle, policy)
    }

    #[test]
    fn test_classic_t8132_g16g_gpu_telemetry() {
        let t8132 = ok!(chip::lookup_by_id(0x8132));
        let pva = fw_va(0x13_8000);
        let layout = t8132.classic_layout();
        checks!(t8132.is_classic(), layout.gpu_telemetry.is_some());
        let telemetry = ok!(layout.gpu_telemetry);
        checks!(crate::v27_2_abi::sensor_masks_valid(
            telemetry.inventory, telemetry.inventory, 64, false
        ));
        let (hw, bundle, _ra) = populate_classic_buffers(t8132);
        /* 27.2 G16G telemetry writes only the metrology-chain inventory mask and enable
         * words; the fast-die sensor masks, fast-die limiter, controller target, POWER
         * object and clamps stay at their stock values (clamps stay pinned as in stock:
         * 0x22b0/0x22c8 = 0, 0x22c0/0x22c4 = 100 * ceiling = 1000 for an 11-state OPP
         * table). */
        check_words!(rd32, &hw;
            0x3ba0 => 0x0000_6b79, 0x3ba4 => 0,
            0x3ba8 => 1,
            0x2278 => 0, 0x227c => 0, 0x2f28 => 0, 0x2f2c => 0,
            0x2280 => 0, 0x2288 => 0, 0x229c => 0, 0x22a4 => 0, 0x22b4 => 0,
            0x22b0 => 0, 0x22c0 => 1000, 0x22c4 => 1000, 0x22c8 => 0,
            0x22d4 => 0, 0x2f30 => 0, 0x2f34 => 0,
            0x2284 => 0, 0x6398 => 0, 0x6ac8 => 0,
            0x63b0 => 0, 0x63b4 => 0, 0x63b8 => 0, 0x63bc => 0,
            0x7000 => 0);
        eqs!(rd64(&hw, 0x3b98) => pva + 0x140,
             rd64(&hw, 0x6340) => 0,
             rd32(&bundle, 0x3800 + 0xc8) => 0,
             rd32(&bundle, 0x3800 + 0xcc) => 0,
             rd32(&bundle, 0x3800 + 0xd8) => 0,
             rd32(&bundle, 0x3800 + 0xdc) => 0);
    }

    #[test]
    fn test_classic_gpu_telemetry_scope_and_validation() {
        let telemetry = ok!(chip::CLASSIC_LAYOUT_G16G.gpu_telemetry);
        for layout in [
            &chip::CLASSIC_LAYOUT_G15G, &chip::CLASSIC_LAYOUT_G15S,
            &chip::CLASSIC_LAYOUT_G15C, &chip::CLASSIC_LAYOUT_G15D,
        ] {
            checks!(layout.gpu_telemetry.is_none());
        }
        /* Un-opted and shifted layouts refuse the G16G legacy offsets (0x3b60 would
         * relocate into G15C/G15D's two-word inventory mask at 0x4bc0). */
        for layout in [
            &chip::CLASSIC_LAYOUT_G15G, &chip::CLASSIC_LAYOUT_G15S,
            &chip::CLASSIC_LAYOUT_G15C, &chip::CLASSIC_LAYOUT_G15D,
        ] {
            let mut pwr = ok!(KVVec::from_elem(0xa5u8, 0x8000, GFP_KERNEL));
            initdata::classic_apply_gpu_telemetry(layout, telemetry, pwr.as_mut_slice());
            checks!(pwr.iter().all(|&b| b == 0xa5));
        }
        /* Invalid inventory masks are refused before any byte is written: the mask must
         * be non-empty, and die-1 bits are forbidden on this single-die part. */
        for inventory in [[0u64, 0], [0x6b79, 1]] {
            let bad = chip::ClassicGpuTelemetry { inventory };
            let mut pwr = ok!(KVVec::from_elem(0xa5u8, 0x8000, GFP_KERNEL));
            initdata::classic_apply_gpu_telemetry(
                &chip::CLASSIC_LAYOUT_G16G, &bad, pwr.as_mut_slice()
            );
            checks!(pwr.iter().all(|&b| b == 0xa5));
        }
        /* Non-Classic SKSM parts (G16S/T6040, G16C/T6041) never apply the Classic telemetry
         * words. */
        for id in [0x6040u32, 0x6041] {
            let spec = ok!(chip::lookup_by_id(id));
            checks!(!spec.is_classic(), spec.classic.is_none());
            let (hw, bundle, _ra) = populate_classic_buffers(spec);
            check_words!(rd32, &hw;
                0x3ba0 => 0, 0x3ba4 => 0, 0x3ba8 => 0,
                0x2278 => 0, 0x2f28 => 0, 0x22d4 => 0);
            check_words!(rd32, &bundle;
                0x3800 + 0xc8 => 0, 0x3800 + 0xcc => 0,
                0x3800 + 0xd8 => 0, 0x3800 + 0xdc => 0);
        }
    }

    #[test]
    fn test_v26b123_status_b_recovery_offsets() {
        let t6040 = ok!(chip::lookup_by_id(0x6040));
        let t6041 = ok!(chip::lookup_by_id(0x6041));
        let neo = ok!(chip::lookup_by_id(0x8140));
        let m5 = ok!(chip::lookup_by_id(0x6050));
        eqs!(
            t6040_v26b123::STATUS_B_RECOVERY_INFO_OFF => 0x4298,
            t6040_v26b123::STATUS_B_FWCTL_STATE_OFF => 0x4ac0,
            t6040_v26b123::STATUS_B_FWCTL_RING_OFF => 0x4ac8,
            t6040_v26b123::STATUS_B_RECOVERY_EPOCH_OFF => 0x4ad0,
            t6040_v26b123::STATUS_B_RECOVERY_PHASE_OFF => 0x4ae0,
            fw::sksm_recovery_phase_off(t6040) => t6040_v26b123::STATUS_B_OFF + 0x4ae0,
            fw::sksm_recovery_phase_off(t6041) => t6040_v26b123::STATUS_B_OFF + 0x4ae0,
            fw::sksm_recovery_phase_off(neo) => 0x340 + 0x4900,
            fw::sksm_recovery_phase_off(m5) => 0x340 + 0x4ae0,
        );
    }

    #[test]
    fn test_t6031_g15c_initdata_and_regmap() {
        let spec = ok!(chip::lookup_by_id(0x6031));
        assert_eq!(spec.gpu_gen, 15);
        assert_eq!(spec.gpu_variant, 'C' as u32);
        assert!(spec.is_classic());
        assert!(spec.is_classic_g15());
        assert!(spec.is_multicluster_host_block());
        assert_eq!(spec.max_tile_buffer_bytes, 32768);
        assert_eq!(spec.max_mesh_workgroups, 0);
        assert!(!ring::render_ray(spec));
        assert_eq!(spec.classic_compute_seeds(), 32768);
        assert_eq!(spec.classic_compute_ctx_bytes(), 0x80000);
        let prof = abi::select_profile(spec, None);
        assert_eq!(abi::root_version_word(spec, prof), 0x0c8a_836f_0496_04b8);
        assert_eq!(spec.classic_layout().power_alloc_bytes, 0xc000);

        let mut opp = chip::OppTable::load(core::ptr::null_mut(), false, 720);
        opp.count = 9;
        opp.tables = 4;
        for i in 0..9 {
            opp.freq_mhz[i] = if i == 0 { 0 } else { 300 + (i as u32) * 120 };
            opp.main_aux_freq_mhz[i] = opp.freq_mhz[i];
            for t in 0..4 {
                opp.cluster_volt_mv[t][i] = 600 + (i as u32) * 20 + (t as u32) * 5;
                opp.cluster_sram_mv[t][i] = 720 + (i as u32) * 15 + (t as u32) * 3;
            }
            opp.volt_mv[i] = opp.cluster_volt_mv[0][i];
            opp.sram_mv[i] = opp.cluster_sram_mv[0][i];
        }
        opp.cs_dies = 1;
        opp.cs_count = 4;
        opp.cs_sram_floor_mv[0] = 750;
        for i in 0..4 {
            opp.cs_freq_mhz[i] = 400 + (i as u32) * 200;
            opp.cs_volt_mv[0][i] = 650 + (i as u32) * 50;
        }
        opp.afr_dies = 1;
        opp.afr_count = 3;
        opp.afr_sram_floor_mv[0] = 760;
        for i in 0..3 {
            opp.afr_freq_mhz[i] = 500 + (i as u32) * 250;
            opp.afr_volt_mv[0][i] = 700 + (i as u32) * 60;
        }
        opp.memory_controllers = 8;
        /* Non-default machine power-sampling period (10 ms @ 24 MHz, 200 ms TC -> 20 samples). */
        opp.power_sample_clks = 240_000;
        opp.avg_power_filter_tc_ms = 200;

        /* Fabric validation accepts full 4-cluster + CS/AFR + 8-MCC + power sampling ADT and
         * rejects missing/invalid tables, row overflows, or absent/too-short power sampling. */
        assert!(initdata::validate_classic_fabric(spec, &opp, 40));
        let mut check_bad = |mutate: fn(&mut chip::OppTable), restore: fn(&mut chip::OppTable)| {
            mutate(&mut opp);
            assert!(!initdata::validate_classic_fabric(spec, &opp, 40));
            restore(&mut opp);
        };
        check_bad(|o| o.tables = 1, |o| o.tables = 4);
        check_bad(|o| o.count = 12, |o| o.count = 9);
        check_bad(|o| o.cs_count = 0, |o| o.cs_count = 4);
        check_bad(|o| o.memory_controllers = 6, |o| o.memory_controllers = 8);
        check_bad(|o| o.power_sample_clks = 0, |o| o.power_sample_clks = 240_000);
        check_bad(|o| o.avg_power_filter_tc_ms = 0, |o| o.avg_power_filter_tc_ms = 200);
        check_bad(|o| o.avg_power_filter_tc_ms = 10, |o| o.avg_power_filter_tc_ms = 200);

        let rd32 = |b: &[u8], off: usize| -> u32 {
            u32::from_le_bytes([b[off], b[off + 1], b[off + 2], b[off + 3]])
        };
        let rd64 = |b: &[u8], off: usize| -> u64 {
            u64::from_le_bytes([
                b[off],
                b[off + 1],
                b[off + 2],
                b[off + 3],
                b[off + 4],
                b[off + 5],
                b[off + 6],
                b[off + 7],
            ])
        };
        let mk_buf = |v: &mut KVVec<u8>, gpu_va: u64| initdata::FwBuf {
            cpu: v.as_mut_ptr(),
            gpu_va,
            size: v.len(),
            pages_ptr: core::ptr::null(),
            nr_pages: 0,
        };

        let mut root: KVVec<u8> = ok!(KVVec::with_capacity(prof.initdata_root_size, GFP_KERNEL));
        ok!(root.resize(prof.initdata_root_size, 0, GFP_KERNEL));
        let mut bundle: KVVec<u8> = ok!(KVVec::with_capacity(0x8000, GFP_KERNEL));
        ok!(bundle.resize(0x8000, 0, GFP_KERNEL));
        let mut priv_c: KVVec<u8> = ok!(KVVec::with_capacity(
            initdata::CLASSIC_PRIV_CLUSTER_SIZE,
            GFP_KERNEL
        ));
        ok!(priv_c.resize(initdata::CLASSIC_PRIV_CLUSTER_SIZE, 0, GFP_KERNEL));
        let mut hwdata_b: KVVec<u8> = ok!(KVVec::with_capacity(
            spec.classic_layout().power_alloc_bytes,
            GFP_KERNEL
        ));
        ok!(hwdata_b.resize(spec.classic_layout().power_alloc_bytes, 0, GFP_KERNEL));
        let mut policy: KVVec<u8> = ok!(KVVec::with_capacity(0x4000, GFP_KERNEL));
        ok!(policy.resize(0x4000, 0, GFP_KERNEL));

        let bva = 0xffff_fc20_0012_c000u64;
        let pva = 0xffff_fc20_0013_8000u64;
        let mut data = initdata::InitData {
            profile: prof,
            root: mk_buf(&mut root, 0xffff_fc20_0010_0000),
            region_a: initdata::FwBuf {
                gpu_va: 0xffff_fc20_0010_8000,
                ..initdata::FwBuf::empty()
            },
            fwctl: initdata::FwBuf {
                gpu_va: 0xffff_fc20_0011_0000,
                ..initdata::FwBuf::empty()
            },
            log_buf: initdata::FwBuf {
                gpu_va: 0xffff_fc20_0011_8000,
                size: initdata::CLASSIC_LOG_BUF_SIZE,
                ..initdata::FwBuf::empty()
            },
            bundle: mk_buf(&mut bundle, bva),
            sksm_rings: initdata::FwBuf::empty(),
            priv_cluster: mk_buf(&mut priv_c, pva),
            hwdata_b: mk_buf(&mut hwdata_b, 0xffff_fc20_0023_c000),
            policy: mk_buf(&mut policy, 0xffff_fc20_0024_8000),
            qos: initdata::FwBuf::empty(),
            zero_page: initdata::FwBuf::empty(),
            pb_desc: initdata::FwBuf::empty(),
            page_pool_desc: initdata::FwBuf::empty(),
            comp_ring0: initdata::FwBuf::empty(),
            comp_ring1: initdata::FwBuf::empty(),
            lower_uma: initdata::FwBuf {
                gpu_va: 0xffff_fc20_0025_0000,
                ..initdata::FwBuf::empty()
            },
            lower_param: initdata::FwBuf {
                gpu_va: 0xffff_fc20_0025_c000,
                ..initdata::FwBuf::empty()
            },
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

        // SAFETY: `bundle` is exclusively owned by this test.
        initdata::populate_mmio_regmap(spec, 0x04_0800_0000, None, unsafe {
            data.bundle.as_mut_slice()
        });
        initdata::populate_classic_bundle(spec, 0x04_0800_0000, None, &opp, 40, &mut data);

        /* Verify ROOT version word. */
        assert_eq!(rd64(&root, 0x00), 0x0c8a_836f_0496_04b8);

        /* Verify MMIO regmap: slot 3 (8 MCC banks = 0xc0000 / 0x18000), slot 18 (AFR), slot 45 (0xe1c000),
         * and empty RW slots 20 and 48. */
        let esz = core::mem::size_of::<abi::FwRegmapEntry>();
        assert_eq!(rd64(&bundle, 0x640 + 3 * esz), 0x2_201c_4000);
        assert_eq!(rd32(&bundle, 0x640 + 3 * esz + 0x10), 8 * 0x18000);
        assert_eq!(rd32(&bundle, 0x640 + 3 * esz + 0x14), 0x18000);
        assert_eq!(rd64(&bundle, 0x640 + 18 * esz), 0x04_08eb_4000);
        assert_eq!(rd64(&bundle, 0x640 + 22 * esz), 0x04_0900_0000);
        assert_eq!(rd64(&bundle, 0x640 + 45 * esz), 0x04_08e1_c000);
        assert_eq!(rd32(&bundle, 0x640 + 20 * esz + 0x20), 2);
        assert_eq!(rd32(&bundle, 0x640 + 48 * esz + 0x20), 2);

        /* Verify MAIN: 40 core slots at 0x0fc0+0x11c, power-up topology at 0x0f88+0x11c = 0x10a4,
         * 4-lane voltages (lanes 0..3 distinct, lane 4 falls back to lane 0), CS @ 0x1b64, AFR @ 0x1cac. */
        assert_eq!(rd32(&bundle, 0x0fc0 + 0x11c), 40);
        assert_eq!(rd32(&bundle, 0x10a4), 40);
        assert_eq!(rd64(&bundle, 0x10a8), 0xff);
        for lane in 0..4usize {
            assert_eq!(
                rd32(&bundle, 0x1008 + 0x11c + (2 * 16 + lane) * 4),
                opp.cluster_volt_mv[lane][2]
            );
            assert_eq!(
                rd32(&bundle, 0x1408 + 0x11c + (2 * 16 + lane) * 4),
                opp.cluster_sram_mv[lane][2]
            );
        }
        assert_eq!(
            rd32(&bundle, 0x1008 + 0x11c + (2 * 16 + 4) * 4),
            opp.cluster_volt_mv[0][2]
        );
        /* CS table at 0x1b64: top = 3, state 0 = 400 MHz, 650 mV, SRAM max(650, 750) = 750 mV. */
        assert_eq!(rd32(&bundle, 0x1b64), 3);
        assert_eq!(rd32(&bundle, 0x1b64 + 4), 3);
        assert_eq!(rd32(&bundle, 0x1b64 + 0x08), 400);
        assert_eq!(rd32(&bundle, 0x1b64 + 0x48), 650);
        assert_eq!(rd32(&bundle, 0x1b64 + 0xc8), 750);
        /* AFR table at 0x1cac: top = 2, state 2 = 1000 MHz, 820 mV, SRAM max(820, 760) = 820 mV. */
        assert_eq!(rd32(&bundle, 0x1cac), 2);
        assert_eq!(rd32(&bundle, 0x1cac + 0x08 + 2 * 4), 1000);
        assert_eq!(rd32(&bundle, 0x1cac + 0x48 + 2 * 8), 820);
        assert_eq!(rd32(&bundle, 0x1cac + 0xc8 + 2 * 8), 820);

        /* Verify GLOBALS tail shifted by +0x408 (0xe28+5+0x408 = 0x1235; policy 0xe31+0x408 = 0x1239). */
        assert_eq!(rd32(&policy, 0x0e28 + 5 + 0x408), 3);
        assert_eq!(rd32(&policy, 0x0e31 + 0x408), 1);
        assert_eq!(rd32(&policy, 0x0e31), 0);

        /* Verify POWER_PERFORMANCE: temp pointer at 0x3b50+0x48+0x1018 = 0x4bb0, ceiling behind
         * sensor mask (0x22b0+0x18), controller ceiling (0x2870+0x10+0x408, 0x2c88+0x28+0x408),
         * sampling words shifted by +0x408, and 0x279e untouched. */
        assert_eq!(rd64(&hwdata_b, 0x4bb0), pva + 0x140);
        assert_eq!(rd64(&hwdata_b, 0x3b98), 0);
        assert_eq!(rd32(&hwdata_b, 0x22b0 + 0x18), 800);
        assert_eq!(rd32(&hwdata_b, 0x2870 + 0x10 + 0x408), 800);
        assert_eq!(rd32(&hwdata_b, 0x2c88 + 0x28 + 0x408), 800);
        assert_eq!(rd32(&hwdata_b, 0x279e + 0x10), 0);
        assert_eq!(rd32(&hwdata_b, 0x04), 240_000);
        assert_eq!(rd32(&hwdata_b, 0x08), 240_000);
        assert_eq!(rd32(&hwdata_b, 0x2b48 + 0x408), 10_000);
        assert_eq!(rd32(&hwdata_b, 0x2c10 + 0x408), 10_000);
        assert_eq!(rd32(&hwdata_b, 0x2bbc + 0x408), initdata::f32_bits(10_000, 1));
        assert_eq!(rd32(&hwdata_b, 0x29e4 + 0x408), 20 * 4);
        assert_eq!(rd32(&hwdata_b, 0x29f0 + 0x408), initdata::f32_bits(19, 20));
        assert_eq!(rd32(&hwdata_b, 0x29f8 + 0x408), initdata::f32_bits(1, 20));
    }

    #[test]
    fn test_t6031_g15c_commands_and_handoff() {
        let spec = ok!(chip::lookup_by_id(0x6031));
        let cl = spec.classic_layout();

        /* Handoff contract accepts 27.2.x G15C with ascending 16 KiB-aligned kernel-half VAs
         * and rejects pre-27.2, wrong version, misaligned/non-ascending/low VAs, or wrong flags. */
        let h = ok!(cl.handoff.as_ref());
        let valid_vas = [
            0xffff_fc00_0000_0000,
            0xffff_fc00_0006_0000,
            0xffff_fc00_0018_c000,
        ];
        assert_eq!(h.property, c"apple,g16-handoff-version");
        assert!(abi::validate_classic_handoff(h, 2, [27, 2, 0], valid_vas, [0x1, 0x10, 0x0]));
        assert!(abi::validate_classic_handoff(
            h,
            2,
            [27, 2, 1],
            [0xffff_fc00_0000_4000, 0xffff_fc00_0008_0000, 0xffff_fc00_0020_0000],
            h.seg_flags
        ));
        assert!(!abi::validate_classic_handoff(h, 2, [14, 8, 3], valid_vas, h.seg_flags));
        assert!(!abi::validate_classic_handoff(h, 1, [27, 2, 0], valid_vas, h.seg_flags));
        assert!(!abi::validate_classic_handoff(
            h,
            2,
            [27, 2, 0],
            [valid_vas[0] + 0x1000, valid_vas[1], valid_vas[2]],
            h.seg_flags
        ));
        assert!(!abi::validate_classic_handoff(
            h,
            2,
            [27, 2, 0],
            [valid_vas[1], valid_vas[0], valid_vas[2]],
            h.seg_flags
        ));
        assert!(!abi::validate_classic_handoff(
            h,
            2,
            [27, 2, 0],
            [0x1_0000_0000, valid_vas[1], valid_vas[2]],
            h.seg_flags
        ));
        assert!(!abi::validate_classic_handoff(h, 2, [27, 2, 0], valid_vas, [0x1, 0x20, 0x0]));

        /* Compute command encoding uses G15C preempt tail (0x2980), 512 KiB context-store offsets,
         * PTC (0x60_0040_0020), and DUPM (0x3c0_0000_0140). */
        let mut buf = ok!(KVVec::with_capacity(0x1000, GFP_KERNEL));
        ok!(buf.resize(0x1000, 0, GFP_KERNEL));
        let p = cmd::ComputeEncodeParams {
            desc_low_va: 0x70_0100_0000,
            desc_fw_va: 0xffff_fc20_0050_0000,
            preempt_va: 0x70_0603_0000,
            context_store_gva: 0x70_0608_0000,
            is_g15s: true,
            classic: spec.classic,
            ..Default::default()
        };
        cmd::encode_classic_compute(&mut buf, None, &p);
        let reg_val = |reg: u32| -> Option<u64> {
            let count = u16::from_le_bytes([buf[0x728], buf[0x729]]) as usize;
            for i in 0..count {
                let off = 0x020 + i * 12;
                let r = u32::from_le_bytes([buf[off], buf[off + 1], buf[off + 2], buf[off + 3]]);
                if r == reg {
                    return Some(u64::from_le_bytes([
                        buf[off + 4],
                        buf[off + 5],
                        buf[off + 6],
                        buf[off + 7],
                        buf[off + 8],
                        buf[off + 9],
                        buf[off + 10],
                        buf[off + 11],
                    ]));
                }
            }
            None
        };
        assert_eq!(reg_val(0x1a4d0), Some(p.preempt_va + 0x2980));
        assert_eq!(reg_val(0x0a599), Some(0x60_0040_0020));
        assert_eq!(reg_val(0x0d411), Some(0x3c0_0000_0140));
        /* Context-store four offsets at StartCompute (seq @ 0x900) +0x188..+0x1a0. */
        let rd64 = |off: usize| -> u64 {
            u64::from_le_bytes([
                buf[off],
                buf[off + 1],
                buf[off + 2],
                buf[off + 3],
                buf[off + 4],
                buf[off + 5],
                buf[off + 6],
                buf[off + 7],
            ])
        };
        assert_eq!(rd64(0x900 + 0x188), p.context_store_gva);
        assert_eq!(rd64(0x900 + 0x190), p.context_store_gva + 0x3c400);
        assert_eq!(rd64(0x900 + 0x198), p.context_store_gva + 0x78800);
        assert_eq!(rd64(0x900 + 0x1a0), p.context_store_gva + 0x7a800);

        /* Base compute VA ranges carry 128 MiB pool + 4 MiB freelist + 512 KiB context store
         * below R_POOL_GVA (0x70_1000_0000); SCS context store carries 512 KiB. */
        let cr = vm::classic_compute_client_ranges(
            spec.classic_compute_seeds(),
            spec.classic_compute_preempt_bytes(),
            spec.classic_compute_ctx_bytes(),
        );
        assert_eq!(cr[0], (0x70_0400_0000, 0x0800_0000));
        assert_eq!(cr[1], (0x70_0c00_0000, 0x0040_0000));
        assert_eq!(cr[4].1, 0x8_0000);
        assert!(cr[4].0 + cr[4].1 <= 0x70_1000_0000);
        let r = vm::classic_scs_ranges_with_ctx(0, 8192, spec.classic_compute_ctx_bytes());
        assert_eq!(r[4], (0x70_b808_0000, 0x8_0000));
        assert_eq!(spec.classic_fs_uma_ptc(), 0x60_0040_0020);
        assert_eq!(
            ok!(chip::lookup_by_id(0x6030)).classic_fs_uma_ptc(),
            0x9f_0040_0020
        );
    }

    #[test]
    fn test_t6034_g15c_six_mcc_initdata() {
        let spec = ok!(chip::lookup_by_id(0x6034));
        assert_eq!(spec.gpu_gen, 15);
        assert_eq!(spec.gpu_variant, 'C' as u32);
        assert!(spec.is_classic());
        assert!(spec.is_classic_g15());
        assert!(spec.is_multicluster_host_block());
        assert_eq!(spec.max_tile_buffer_bytes, 32768);
        assert_eq!(spec.max_mesh_workgroups, 0);
        assert_eq!(spec.classic_compute_seeds(), 32768);
        assert_eq!(spec.classic_compute_ctx_bytes(), 0x80000);
        let prof = abi::select_profile(spec, None);
        assert_eq!(abi::root_version_word(spec, prof), 0x0c8a_836f_0496_04b8);
        let h = ok!(spec.classic_layout().handoff.as_ref());
        assert_eq!(h.property, c"apple,g16-handoff-version");
        assert_eq!(h.compat, Some([27, 2]));

        let mut opp = chip::OppTable::load(core::ptr::null_mut(), false, 720);
        opp.count = 9;
        opp.tables = 4;
        for i in 0..9 {
            opp.freq_mhz[i] = if i == 0 { 0 } else { 300 + (i as u32) * 120 };
            opp.main_aux_freq_mhz[i] = opp.freq_mhz[i];
            for t in 0..4 {
                opp.cluster_volt_mv[t][i] = 600 + (i as u32) * 20 + (t as u32) * 5;
                opp.cluster_sram_mv[t][i] = 720 + (i as u32) * 15 + (t as u32) * 3;
            }
            opp.volt_mv[i] = opp.cluster_volt_mv[0][i];
            opp.sram_mv[i] = opp.cluster_sram_mv[0][i];
        }
        opp.cs_dies = 1;
        opp.cs_count = 4;
        opp.cs_sram_floor_mv[0] = 750;
        for i in 0..4 {
            opp.cs_freq_mhz[i] = 400 + (i as u32) * 200;
            opp.cs_volt_mv[0][i] = 650 + (i as u32) * 50;
        }
        opp.afr_dies = 1;
        opp.afr_count = 3;
        opp.afr_sram_floor_mv[0] = 760;
        for i in 0..3 {
            opp.afr_freq_mhz[i] = 500 + (i as u32) * 250;
            opp.afr_volt_mv[0][i] = 700 + (i as u32) * 60;
        }
        opp.memory_controllers = 6;
        opp.power_sample_clks = 240_000;
        opp.avg_power_filter_tc_ms = 200;

        /* Six-channel G15C accepts 6 MCCs and refuses T6031's 8 MCCs. */
        assert!(initdata::validate_classic_fabric(spec, &opp, 30));
        let saved_mccs = opp.memory_controllers;
        opp.memory_controllers = 8;
        assert!(!initdata::validate_classic_fabric(spec, &opp, 30));
        opp.memory_controllers = 0;
        assert!(!initdata::validate_classic_fabric(spec, &opp, 30));
        opp.memory_controllers = saved_mccs;

        let rd32 = |b: &[u8], off: usize| -> u32 {
            u32::from_le_bytes([b[off], b[off + 1], b[off + 2], b[off + 3]])
        };
        let rd64 = |b: &[u8], off: usize| -> u64 {
            u64::from_le_bytes([
                b[off],
                b[off + 1],
                b[off + 2],
                b[off + 3],
                b[off + 4],
                b[off + 5],
                b[off + 6],
                b[off + 7],
            ])
        };
        let mk_buf = |v: &mut KVVec<u8>, gpu_va: u64| initdata::FwBuf {
            cpu: v.as_mut_ptr(),
            gpu_va,
            size: v.len(),
            pages_ptr: core::ptr::null(),
            nr_pages: 0,
        };

        let mut root: KVVec<u8> = ok!(KVVec::with_capacity(prof.initdata_root_size, GFP_KERNEL));
        ok!(root.resize(prof.initdata_root_size, 0, GFP_KERNEL));
        let mut bundle: KVVec<u8> = ok!(KVVec::with_capacity(0x8000, GFP_KERNEL));
        ok!(bundle.resize(0x8000, 0, GFP_KERNEL));
        let mut priv_c: KVVec<u8> = ok!(KVVec::with_capacity(
            initdata::CLASSIC_PRIV_CLUSTER_SIZE,
            GFP_KERNEL
        ));
        ok!(priv_c.resize(initdata::CLASSIC_PRIV_CLUSTER_SIZE, 0, GFP_KERNEL));
        let mut hwdata_b: KVVec<u8> = ok!(KVVec::with_capacity(
            spec.classic_layout().power_alloc_bytes,
            GFP_KERNEL
        ));
        ok!(hwdata_b.resize(spec.classic_layout().power_alloc_bytes, 0, GFP_KERNEL));
        let mut policy: KVVec<u8> = ok!(KVVec::with_capacity(0x4000, GFP_KERNEL));
        ok!(policy.resize(0x4000, 0, GFP_KERNEL));

        let mut data = initdata::InitData {
            profile: prof,
            root: mk_buf(&mut root, 0xffff_fc20_0010_0000),
            region_a: initdata::FwBuf {
                gpu_va: 0xffff_fc20_0010_8000,
                ..initdata::FwBuf::empty()
            },
            fwctl: initdata::FwBuf {
                gpu_va: 0xffff_fc20_0011_0000,
                ..initdata::FwBuf::empty()
            },
            log_buf: initdata::FwBuf {
                gpu_va: 0xffff_fc20_0011_8000,
                size: initdata::CLASSIC_LOG_BUF_SIZE,
                ..initdata::FwBuf::empty()
            },
            bundle: mk_buf(&mut bundle, 0xffff_fc20_0012_c000),
            sksm_rings: initdata::FwBuf::empty(),
            priv_cluster: mk_buf(&mut priv_c, 0xffff_fc20_0013_8000),
            hwdata_b: mk_buf(&mut hwdata_b, 0xffff_fc20_0023_c000),
            policy: mk_buf(&mut policy, 0xffff_fc20_0024_8000),
            qos: initdata::FwBuf::empty(),
            zero_page: initdata::FwBuf::empty(),
            pb_desc: initdata::FwBuf::empty(),
            page_pool_desc: initdata::FwBuf::empty(),
            comp_ring0: initdata::FwBuf::empty(),
            comp_ring1: initdata::FwBuf::empty(),
            lower_uma: initdata::FwBuf {
                gpu_va: 0xffff_fc20_0025_0000,
                ..initdata::FwBuf::empty()
            },
            lower_param: initdata::FwBuf {
                gpu_va: 0xffff_fc20_0025_c000,
                ..initdata::FwBuf::empty()
            },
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

        // SAFETY: `bundle` is exclusively owned by this test.
        initdata::populate_mmio_regmap(spec, 0x04_0800_0000, None, unsafe {
            data.bundle.as_mut_slice()
        });
        initdata::populate_classic_bundle(spec, 0x04_0800_0000, None, &opp, 30, &mut data);

        /* Slot 3 maps 6 contiguous MCC banks (6 * 0x18000 = 0x90000); MAIN keeps 40 physical
         * core slots while power-up topology carries 30 enabled cores and 0x3f active MCC mask. */
        let esz = core::mem::size_of::<abi::FwRegmapEntry>();
        assert_eq!(rd64(&bundle, 0x640 + 3 * esz), 0x2_201c_4000);
        assert_eq!(rd32(&bundle, 0x640 + 3 * esz + 0x10), 6 * 0x18000);
        assert_eq!(rd32(&bundle, 0x640 + 3 * esz + 0x14), 0x18000);
        assert_eq!(rd32(&bundle, 0x0fc0 + 0x11c), 40);
        assert_eq!(rd32(&bundle, 0x10a4), 30);
        assert_eq!(rd64(&bundle, 0x10a8), 0x3f);
    }

    #[test]
    fn test_t6032_g15d_dual_die_initdata_and_commands() {
        let spec = ok!(chip::lookup_by_id(0x6032));
        assert_eq!(spec.gpu_gen, 15);
        assert_eq!(spec.gpu_variant, 'D' as u32);
        assert!(spec.is_classic());
        assert!(spec.is_classic_g15());
        assert!(spec.is_multicluster_host_block());
        assert_eq!(spec.max_tile_buffer_bytes, 32768);
        assert_eq!(spec.max_mesh_workgroups, 0);
        assert!(!ring::render_ray(spec));
        assert_eq!(spec.classic_compute_seeds(), 32768);
        assert_eq!(spec.classic_compute_preempt_bytes(), 0x8000);
        assert_eq!(spec.classic_compute_ctx_bytes(), 0x10_0000);
        let prof = abi::select_profile(spec, None);
        assert_eq!(abi::root_version_word(spec, prof), 0x0c8a_836f_0496_04b8);

        /* G15D shares the Classic handoff contract even when the segment sizes differ. */
        let h = ok!(spec.classic_layout().handoff.as_ref());
        assert_eq!(h.property, c"apple,g16-handoff-version");
        let base = 0xffff_fc00_0000_0000;
        let vas = [base, base + 0x64000, base + 0x18c000];
        let flags = [0x1, 0x10, 0x0];
        assert!(abi::validate_classic_handoff(h, 2, [27, 2, 0], vas, flags));
        assert!(abi::validate_classic_handoff(
            h,
            2,
            [27, 2, 1],
            [base, base + 0x60000, vas[2]],
            flags
        ));
        assert!(!abi::validate_classic_handoff(
            h,
            2,
            [27, 2, 0],
            [base, vas[1], vas[1]],
            flags
        ));
        assert!(!abi::validate_classic_handoff(h, 2, [27, 1, 0], vas, flags));

        let mut opp = chip::OppTable::load(core::ptr::null_mut(), false, 720);
        opp.count = 9;
        opp.tables = 8;
        for i in 0..9 {
            opp.freq_mhz[i] = if i == 0 { 0 } else { 300 + (i as u32) * 120 };
            opp.main_aux_freq_mhz[i] = opp.freq_mhz[i];
            for t in 0..8 {
                opp.cluster_volt_mv[t][i] = 600 + (i as u32) * 20 + (t as u32) * 4;
                opp.cluster_sram_mv[t][i] = 720 + (i as u32) * 15 + (t as u32) * 3;
            }
            opp.volt_mv[i] = opp.cluster_volt_mv[0][i];
            opp.sram_mv[i] = opp.cluster_sram_mv[0][i];
        }
        opp.cs_dies = 2;
        opp.cs_count = 4;
        opp.cs_sram_floor_mv = [750, 770];
        for i in 0..4 {
            opp.cs_freq_mhz[i] = 400 + (i as u32) * 200;
            opp.cs_volt_mv[0][i] = 650 + (i as u32) * 50;
            opp.cs_volt_mv[1][i] = 665 + (i as u32) * 50;
        }
        opp.afr_dies = 2;
        opp.afr_count = 3;
        opp.afr_sram_floor_mv = [760, 785];
        for i in 0..3 {
            opp.afr_freq_mhz[i] = 500 + (i as u32) * 250;
            opp.afr_volt_mv[0][i] = 700 + (i as u32) * 60;
            opp.afr_volt_mv[1][i] = 715 + (i as u32) * 60;
        }
        opp.memory_controllers = 16;
        opp.power_sample_clks = 240_000;
        opp.avg_power_filter_tc_ms = 200;

        /* Dual-die fabric requires 8 voltage tables, 2-die CS/AFR tables, and 16 MCCs. */
        assert!(initdata::validate_classic_fabric(spec, &opp, 80));
        assert!(initdata::validate_classic_fabric(spec, &opp, 60));
        let mut check_bad = |mutate: fn(&mut chip::OppTable), restore: fn(&mut chip::OppTable)| {
            mutate(&mut opp);
            assert!(!initdata::validate_classic_fabric(spec, &opp, 80));
            restore(&mut opp);
        };
        check_bad(|o| o.tables = 4, |o| o.tables = 8);
        check_bad(|o| o.cs_dies = 1, |o| o.cs_dies = 2);
        check_bad(|o| o.afr_dies = 1, |o| o.afr_dies = 2);
        check_bad(|o| o.memory_controllers = 8, |o| o.memory_controllers = 16);

        /* Verify dual-die MMIO instances on slots 1, 3, 13, and 18. */
        let find_win = |slot: u8| {
            spec.mmio
                .windows
                .iter()
                .find(|w| w.slot == slot)
                .copied()
        };
        let w1 = ok!(find_win(1));
        assert_eq!(w1.count(), 2);
        assert!(!w1.rw);
        assert_eq!(w1.instance(0), 0x2_9044_4000);
        assert_eq!(w1.instance(1), 0x22_9044_4000);
        let w3 = ok!(find_win(3));
        assert_eq!(w3.count(), 16);
        assert_eq!(w3.instance(0), 0x2_201c_4000);
        assert_eq!(w3.instance(7), 0x2_2e1c_4000);
        assert_eq!(w3.instance(8), 0x22_201c_4000);
        assert_eq!(w3.instance(15), 0x22_2e1c_4000);
        let w13 = ok!(find_win(13));
        assert_eq!(w13.count(), 1);
        assert!(w13.rw);
        assert_eq!(w13.instance(0), 0x23_c945_c000);
        let w18 = ok!(find_win(18));
        assert_eq!(w18.count(), 2);
        assert!(w18.sgx_rel);
        assert_eq!(w18.instance(0), 0x00eb_4000);
        assert_eq!(w18.instance(1), 0x20_00eb_4000);

        let rd32 = |b: &[u8], off: usize| -> u32 {
            u32::from_le_bytes([b[off], b[off + 1], b[off + 2], b[off + 3]])
        };
        let rd64 = |b: &[u8], off: usize| -> u64 {
            u64::from_le_bytes([
                b[off],
                b[off + 1],
                b[off + 2],
                b[off + 3],
                b[off + 4],
                b[off + 5],
                b[off + 6],
                b[off + 7],
            ])
        };
        let mk_buf = |v: &mut KVVec<u8>, gpu_va: u64| initdata::FwBuf {
            cpu: v.as_mut_ptr(),
            gpu_va,
            size: v.len(),
            pages_ptr: core::ptr::null(),
            nr_pages: 0,
        };

        let mut root: KVVec<u8> = ok!(KVVec::with_capacity(prof.initdata_root_size, GFP_KERNEL));
        ok!(root.resize(prof.initdata_root_size, 0, GFP_KERNEL));
        let mut bundle: KVVec<u8> = ok!(KVVec::with_capacity(0x8000, GFP_KERNEL));
        ok!(bundle.resize(0x8000, 0, GFP_KERNEL));
        let mut priv_c: KVVec<u8> = ok!(KVVec::with_capacity(
            initdata::CLASSIC_PRIV_CLUSTER_SIZE,
            GFP_KERNEL
        ));
        ok!(priv_c.resize(initdata::CLASSIC_PRIV_CLUSTER_SIZE, 0, GFP_KERNEL));
        let mut hwdata_b: KVVec<u8> = ok!(KVVec::with_capacity(
            spec.classic_layout().power_alloc_bytes,
            GFP_KERNEL
        ));
        ok!(hwdata_b.resize(spec.classic_layout().power_alloc_bytes, 0, GFP_KERNEL));
        let mut policy: KVVec<u8> = ok!(KVVec::with_capacity(0x4000, GFP_KERNEL));
        ok!(policy.resize(0x4000, 0, GFP_KERNEL));

        let mut data = initdata::InitData {
            profile: prof,
            root: mk_buf(&mut root, 0xffff_fc20_0010_0000),
            region_a: initdata::FwBuf {
                gpu_va: 0xffff_fc20_0010_8000,
                ..initdata::FwBuf::empty()
            },
            fwctl: initdata::FwBuf {
                gpu_va: 0xffff_fc20_0011_0000,
                ..initdata::FwBuf::empty()
            },
            log_buf: initdata::FwBuf {
                gpu_va: 0xffff_fc20_0011_8000,
                size: initdata::CLASSIC_LOG_BUF_SIZE,
                ..initdata::FwBuf::empty()
            },
            bundle: mk_buf(&mut bundle, 0xffff_fc20_0012_c000),
            sksm_rings: initdata::FwBuf::empty(),
            priv_cluster: mk_buf(&mut priv_c, 0xffff_fc20_0013_8000),
            hwdata_b: mk_buf(&mut hwdata_b, 0xffff_fc20_0023_c000),
            policy: mk_buf(&mut policy, 0xffff_fc20_0024_8000),
            qos: initdata::FwBuf::empty(),
            zero_page: initdata::FwBuf::empty(),
            pb_desc: initdata::FwBuf::empty(),
            page_pool_desc: initdata::FwBuf::empty(),
            comp_ring0: initdata::FwBuf::empty(),
            comp_ring1: initdata::FwBuf::empty(),
            lower_uma: initdata::FwBuf {
                gpu_va: 0xffff_fc20_0025_0000,
                ..initdata::FwBuf::empty()
            },
            lower_param: initdata::FwBuf {
                gpu_va: 0xffff_fc20_0025_c000,
                ..initdata::FwBuf::empty()
            },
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

        // SAFETY: `bundle` is exclusively owned by this test.
        initdata::populate_mmio_regmap(spec, 0x04_0800_0000, None, unsafe {
            data.bundle.as_mut_slice()
        });
        initdata::populate_classic_bundle(spec, 0x04_0800_0000, None, &opp, 80, &mut data);

        /* Verify regmap entries for slots 1, 3, 13, 18. */
        let esz = core::mem::size_of::<abi::FwRegmapEntry>();
        assert_eq!(rd64(&bundle, 0x640 + 1 * esz), 0x2_9044_4000);
        assert_eq!(rd32(&bundle, 0x640 + 1 * esz + 0x10), 2 * 0x4000);
        assert_eq!(rd32(&bundle, 0x640 + 1 * esz + 0x14), 0x4000);
        assert_eq!(rd64(&bundle, 0x640 + 3 * esz), 0x2_201c_4000);
        assert_eq!(rd32(&bundle, 0x640 + 3 * esz + 0x10), 16 * 0x18000);
        assert_eq!(rd32(&bundle, 0x640 + 3 * esz + 0x14), 0x18000);
        assert_eq!(rd64(&bundle, 0x640 + 13 * esz), 0x23_c945_c000);
        assert_eq!(rd32(&bundle, 0x640 + 13 * esz + 0x10), 0x4000);
        assert_eq!(rd64(&bundle, 0x640 + 18 * esz), 0x04_08eb_4000);
        assert_eq!(rd32(&bundle, 0x640 + 18 * esz + 0x10), 2 * 0x4000);

        /* Verify MAIN: 80 core slots, topology 80 / 0xffff, 8 voltage lanes + lane 8 fallback,
         * and dual-die CS/AFR lanes 0 & 1. */
        assert_eq!(rd32(&bundle, 0x0fc0 + 0x11c), 80);
        assert_eq!(rd32(&bundle, 0x10a4), 80);
        assert_eq!(rd64(&bundle, 0x10a8), 0xffff);
        for lane in 0..8usize {
            assert_eq!(
                rd32(&bundle, 0x1008 + 0x11c + (2 * 16 + lane) * 4),
                opp.cluster_volt_mv[lane][2]
            );
            assert_eq!(
                rd32(&bundle, 0x1408 + 0x11c + (2 * 16 + lane) * 4),
                opp.cluster_sram_mv[lane][2]
            );
        }
        assert_eq!(
            rd32(&bundle, 0x1008 + 0x11c + (2 * 16 + 8) * 4),
            opp.cluster_volt_mv[0][2]
        );
        /* CS @ 0x1b64: state 0 (650/750, 665/770), state 3 (800/800, 815/815). */
        assert_eq!(rd32(&bundle, 0x1b64 + 0x48), 650);
        assert_eq!(rd32(&bundle, 0x1b64 + 0x4c), 665);
        assert_eq!(rd32(&bundle, 0x1b64 + 0xc8), 750);
        assert_eq!(rd32(&bundle, 0x1b64 + 0xcc), 770);
        assert_eq!(rd32(&bundle, 0x1b64 + 0x48 + 3 * 8), 800);
        assert_eq!(rd32(&bundle, 0x1b64 + 0x4c + 3 * 8), 815);
        assert_eq!(rd32(&bundle, 0x1b64 + 0xc8 + 3 * 8), 800);
        assert_eq!(rd32(&bundle, 0x1b64 + 0xcc + 3 * 8), 815);
        /* AFR @ 0x1cac: state 0 (700/760, 715/785), state 2 (820/820, 835/835). */
        assert_eq!(rd32(&bundle, 0x1cac + 0x48), 700);
        assert_eq!(rd32(&bundle, 0x1cac + 0x4c), 715);
        assert_eq!(rd32(&bundle, 0x1cac + 0xc8), 760);
        assert_eq!(rd32(&bundle, 0x1cac + 0xcc), 785);
        assert_eq!(rd32(&bundle, 0x1cac + 0x48 + 2 * 8), 820);
        assert_eq!(rd32(&bundle, 0x1cac + 0x4c + 2 * 8), 835);
        assert_eq!(rd32(&bundle, 0x1cac + 0xc8 + 2 * 8), 820);
        assert_eq!(rd32(&bundle, 0x1cac + 0xcc + 2 * 8), 835);

        /* Compute command encoding uses G15D preempt tail (0x4580), 1 MiB context-store offsets,
         * and 32 KiB preempt + 1 MiB context-store VM ranges below R_POOL_GVA. */
        let mut buf = ok!(KVVec::with_capacity(0x1000, GFP_KERNEL));
        ok!(buf.resize(0x1000, 0, GFP_KERNEL));
        let p = cmd::ComputeEncodeParams {
            desc_low_va: 0x70_0100_0000,
            desc_fw_va: 0xffff_fc20_0050_0000,
            preempt_va: 0x70_0603_0000,
            context_store_gva: 0x70_0608_0000,
            is_g15s: true,
            classic: spec.classic,
            ..Default::default()
        };
        cmd::encode_classic_compute(&mut buf, None, &p);
        let reg_val = |reg: u32| -> Option<u64> {
            let count = u16::from_le_bytes([buf[0x728], buf[0x729]]) as usize;
            for i in 0..count {
                let off = 0x020 + i * 12;
                let r = u32::from_le_bytes([buf[off], buf[off + 1], buf[off + 2], buf[off + 3]]);
                if r == reg {
                    return Some(u64::from_le_bytes([
                        buf[off + 4],
                        buf[off + 5],
                        buf[off + 6],
                        buf[off + 7],
                        buf[off + 8],
                        buf[off + 9],
                        buf[off + 10],
                        buf[off + 11],
                    ]));
                }
            }
            None
        };
        assert_eq!(reg_val(0x1a4d0), Some(p.preempt_va + 0x4580));
        assert_eq!(rd64(&buf, 0x900 + 0x188), p.context_store_gva);
        assert_eq!(rd64(&buf, 0x900 + 0x190), p.context_store_gva + 0x78400);
        assert_eq!(rd64(&buf, 0x900 + 0x198), p.context_store_gva + 0xf0800);
        assert_eq!(rd64(&buf, 0x900 + 0x1a0), p.context_store_gva + 0xf4800);

        let cr = vm::classic_compute_client_ranges(
            spec.classic_compute_seeds(),
            spec.classic_compute_preempt_bytes(),
            spec.classic_compute_ctx_bytes(),
        );
        assert_eq!(cr[3].1, 0x8000);
        assert!(cr[3].0 + cr[3].1 <= cr[5].0);
        assert_eq!(cr[4].1, 0x10_0000);
        assert!(cr[4].0 + cr[4].1 <= 0x70_1000_0000);
        let sr = vm::classic_scs_ranges_with_sizes(
            0,
            8192,
            spec.classic_compute_preempt_bytes(),
            spec.classic_compute_ctx_bytes(),
        );
        assert_eq!(sr[3], (0x70_b803_0000, 0x8000));
        assert_eq!(sr[4], (0x70_b808_0000, 0x10_0000));
    }

    #[test]
    fn test_v26b123_register_table_and_remap() {
        let (mut hw, wins) = (wire_buf(v::V26B123_HWDATA_ALLOC_SIZE), &v::T6040_REGISTER_WINDOWS);
        let (mut mapped, mut saw41) = (0usize, false);
        ok!(v::populate_v26b123_register_table(&mut hw, wins, 0, |va, phys, span, _| {
            mapped += 1;
            saw41 |= (phys, va, span) == (0x2_88e1_c000, 0xffff_fc21_8046_8000, 0x8000);
            Ok(())
        }));
        assert_eq!(mapped, 31); checks!(saw41);
        for slot in [2, 5, 6, 7, 8, 25, 26, 27, 32, 35, 43, 47, 52, 53, 54, 55, 58] {
            let off = register_off(slot);
            eqs!(rd64(&hw, off) => 0, rd32(&hw, off + 0x20) => 2);
        }
        let (gptbat, last) = (register_off(37), register_off(48));
        check_words!(rd64, &hw; register_off(4) => 0x5_0244_c000, gptbat => v::GPTBAT_PHYS,
                     gptbat + 8 => 0xffff_fc21_8041_0000, gptbat + 0x18 => 0xd6_0000,
                     last => 0x2_88e6_0000, last + 0x18 => 0xe6_0000);
        check_words!(rd32, &hw; register_off(4) + 0x20 => 0, gptbat + 0x10 => 0x2_0000,
                     gptbat + 0x14 => 0x2_0000, gptbat + 0x20 => 2, last + 0x10 => 0x58);
        let e = v::populate_v26b123_register_table(&mut hw, &wins[..24], 0, |_, _, _, _| Ok(()));
        checks!(e.is_err());
        eqs!(v::v26b123_register_slot(25) => None, v::v26b123_register_slot(43) => Some(48));
    }

    /// The rules the probe holds the loader's core mask and operating points to.
    #[test]
    fn test_v26b123_loader_calibration_rules() {
        checks!(
            v::v26b123_check_cores(0xfffff, &[0x3ff, 0x3ff]).is_ok(),
            v::v26b123_check_cores(0xfffff, &[0x3ff, 0x1ff]).is_err(),
            v::v26b123_check_cores(0xf6_fdbf_6fdb, &[0x3db; 4]).is_ok(),
            v::v26b123_check_cores(0x3_fdbf_6fdb, &[0x3db; 4]).is_err()
        );

        /* Operating point `i` runs at `i` * 100 MHz. The map leaves out 5, 7, 9, 11 and 13. */
        let map = [0, 1, 2, 3, 4, 6, 8, 10, 12, 14, 15];
        let mut hz: [u64; v::V26B123_RAW_OPPS] = core::array::from_fn(|i| i as u64 * 100_000_000);
        let mut uv: [[u32; chip::M5_PERF_TABLES]; v::V26B123_RAW_OPPS] =
            core::array::from_fn(|i| [600_000 + i as u32 * 25_000; chip::M5_PERF_TABLES]);
        checks!(v::v26b123_check_states(&map, &hz, &uv, 2).is_ok());
        /* Only selected points count, and only the clusters that exist. */
        hz[5] = 0;
        uv[5] = [0; chip::M5_PERF_TABLES];
        uv[1][2] = 0;
        checks!(
            v::v26b123_check_states(&map, &hz, &uv, 2).is_ok(),
            v::v26b123_check_states(&map, &hz, &uv, 4).is_err()
        );
        uv[1][0] = 400_000;
        uv[15][1] = 1_300_000;
        checks!(v::v26b123_check_states(&map, &hz, &uv, 2).is_ok());
        uv[1][0] = 399_999;
        checks!(v::v26b123_check_states(&map, &hz, &uv, 2).is_err());
        uv[1][0] = 400_000;
        uv[15][1] = 1_300_001;
        checks!(v::v26b123_check_states(&map, &hz, &uv, 2).is_err());
        uv[15][1] = 1_300_000;
        hz[6] = hz[4];
        checks!(v::v26b123_check_states(&map, &hz, &uv, 2).is_err());

        let mut relative = [0, 0, 7, 14, 21, 35, 50, 64, 78, 92, 100];
        let mhz: [u32; v::V26B123_RAW_OPPS] = core::array::from_fn(|i| i as u32 * 100);
        checks!(
            v::v26b123_check_relative(&map, &relative, &mhz).is_ok(),
            v::v26b123_check_relative(&map, &relative, &[100; v::V26B123_RAW_OPPS]).is_err()
        );
        relative[5] = 36;
        checks!(v::v26b123_check_relative(&map, &relative, &mhz).is_err());
    }

    #[test]
    fn test_t6040_v26b123_protocol_and_layout() {
        let spec = ok!(chip::lookup_by_id(0x6040));
        let prof = abi::select_profile(spec, None);
        checks!(spec.is_sksm_v26b123(), spec.has_sksm_gtp_slices(), !spec.is_m5_family(),
                !spec.is_classic(), spec.has_flag(chip::CHIP_F_CLEAN_TABLES),
                spec.has_flag(chip::CHIP_F_PAGE_TLBI),
                spec.has_flag(chip::CHIP_F_NATIVE_GPU_PERMS),
                spec.has_flag(chip::CHIP_F_RENDER_CROSS_WAITS),
                spec.firmware_render_cross_waits(),
                spec.firmware_cross_waits());
        let rw = uat::to_native_gpu_pte(uat::PTE_GPU_SHARED_RW);
        let ro = uat::to_native_gpu_pte(uat::PTE_GPU_SHARED_RO);
        eqs!(spec.max_tile_buffer_bytes => 49152, spec.max_mesh_workgroups => 256,
             abi::root_version_word(spec, prof) => abi::ROOT_VER_SKSM_26B123,
             rw & (3u64 << 6) => 0, ro & (3u64 << 6) => 0, ro & (1u64 << 54) => 0,
             uat::to_native_gpu_pte(uat::PTE_FW_SHARED_RW) => uat::PTE_FW_SHARED_RW,
             cmd::sksm_pointer_prod_off(true) => 0x50, cmd::sksm_pointer_prod_off(false) => 0x40);
        checks!(rw & (1u64 << 53) != 0, rw & (1u64 << 54) != 0, ro & (1u64 << 53) != 0,
                (uat::PTE_GPU_FW_SHARED_RW | uat::PTE_NG) & uat::PTE_NG != 0);
        let mut pb = [0xffu8; 0x80];
        cmd::encode_sksm_pointer_block_v25g83(&mut pb);
        check_words!(rd32, &pb; 0x40 => 0, 0x50 => 0, 0x60 => cmd::SKSM_ITEM_RING_ENTRIES);
        let clay = ok!(queue::SksmComputeLayout::new_for_spec(false, true, false, 2, 0, 0, 32));
        let ((op_va, op_sz), (cpool_va, _)) =
            (clay.range(queue::CompObj::Operand), clay.range(queue::CompObj::Pool));
        let rlay = queue::SksmRenderLayout::new_for(cmd::PbLayout::new(false, 24 << 30), true, 0);
        let ((tr_v, tr_s), (tp_v, tp_s), (tv_v, tv_s)) = (
            rlay.range(queue::RendObj::TargetRec), rlay.range(queue::RendObj::Tpc),
            rlay.range(queue::RendObj::Tvb),
        );
        let rend_end =
            queue::SKSM_RENDER_COMPACT_BASE + queue::sksm_render_compact_slice(false, false);
        eqs!(op_sz => 0x44000, tp_s => 0x004c_0000);
        checks!(op_va + op_sz <= cpool_va, tr_v + tr_s <= tp_v,
                tp_v + tp_s <= tv_v, tv_v + tv_s <= rend_end);
        let (mut cdesc, mut ke) = (kbuf!(0x1000), [0u8; 0x200]);
        cmd::encode_sksm_compute_v25f84(&mut cdesc, &cmd::SksmComputeArgs {
            preempt_gva: 0x70_0418_0000, operand_gva: 0x70_041a_0000, usage_gva: 0x70_0419_0000,
            usage_fw_va: fw_va(0x2100_0000), cdm_base_va: 0x10_1000_0000,
            cdm_end_va: 0x10_1000_1000, sampler_heap_va: 0x10_1000_2000, sampler_count: 1,
            usc_exec_base: 0x10_0000_0000, work_state_va: fw_va(0x2200_4000), work_state_word: 1,
            free_list_slot: 33, free_list_control_va: fw_va(0x2400_0000),
            stamp_va: fw_va(0x1000_0300), aux_stamp_va: fw_va(0x1000_0308),
            status_va: [fw_va(0x2000_0000), fw_va(0x2000_4000)],
            ts_start_va: fw_va(0x2300_1000), ts_end_va: fw_va(0x2300_1008),
            context_id: 5, ..compute_args()
        });
        check_words!(rd16, &cdesc; 0x018 => 34, 0x01a => 35, 0x01c => 35, 0x01e => 36);
        check_words!(rd32, &cdesc; 0x748 => ((36 * 12) << 16) | 36,
                     0x0fba => 0x6c00_0001, 0x0fbe => 6);
        cmd::encode_sksm_kick_entry_v25f84(
            &mut ke, 32, 2, 1, 0, &[], fw_va(0x3000_0000), 0x70_0404_0000,
            fw_va(0x3100_0000), 0, 5, false,
        );
        eqs!(cdesc[0x0fc5] => 0x5f, cdesc[0x0fc6] => 4, rd64(&ke, 0x150) >> 43 => 34);
        let (mut ta_desc, mut fs_desc) = (kbuf!(0x1000), kbuf!(0x3000));
        let rpkt = uapi::drm_aurora_pkt_render {
            width_px: 1920, height_px: 1080, layers: 1, samples: 1,
            utile_width_px: 32, utile_height_px: 32, sample_size_bytes: 16, ..Default::default()
        };
        let gtp_va = target::TpcGeometry::default_for(true).gtp_va(0x10_02c0_0000, true);
        let rargs = cmd::SksmRenderArgs {
            usc_exec_base: 0x10_0000_0000, context_id: 5, ta_desc_low_va: 0x70_6008_0000,
            fs_desc_low_va: 0x70_6008_4000, ta_stamp_va: fw_va(0x4000_0300),
            ta_aux_stamp_va: fw_va(0x4000_0308), fs_stamp_va: fw_va(0x4001_0300),
            fs_aux_stamp_va: fw_va(0x4001_0308), ta_kick_ts: 1, fs_kick_ts: 1, pass_seq: 1,
            pb_va: fw_va(0x4100_0000), scene_va: fw_va(0x4103_8000),
            scene_end_va: fw_va(0x4103_9c00), pm_scratch: 0x10_0204_0000,
            pm_metric: 0x10_0202_0000, fl_ctrl_va: fw_va(0x4200_0000),
            kick_record_va: fw_va(0x4300_4000), tilemap_va: 0x10_0280_0000,
            heapmeta_va: 0x10_0280_0400, layermeta_va: 0x10_0280_0200, tpc_va: 0x10_02c0_0000,
            tpc_size: 0x20000, gtp_va, ta_usage_fw_va: fw_va(0x4400_4000),
            fs_status_fw_va: fw_va(0x4400_8000), fs_usage_fw_va: fw_va(0x4400_8000),
            timestamp_va: fw_va(0x4500_1000), sgx_2104: 0x100, sgx_210c: 0x200, num_clusters: 2,
            fragment_busy: true, ta_notify: false, work_state_word: 1, ta_ids: 1, fs_ids: 2,
            ..render_args(&rpkt)
        };
        let (ta_rce, fs_rce) = cmd::encode_sksm_render_v25g83(&mut ta_desc, &mut fs_desc, &rargs);
        eqs!(ta_rce[0] => Some((0x060, 81)), fs_rce[0] => Some((0x0a0, 87)),
             rd32(&ta_desc, 0x060 + 0x708) => ((83 * 12) << 16) | 83,
             rd32(&fs_desc, 0x0a0 + 0x708) => ((91 * 12) << 16) | 91,
             rd32(&ta_desc, 0x0892) => 0, ta_desc[0x0932] => 79, fs_desc[0x21cc] => 84);
    }

    /// The A18 Pro runs the M5 firmware protocol from 27.2 on, but its GPU stalls at effort 0.
    #[test]
    fn test_demand_effort_chips() {
        let base = ok!(chip::lookup_by_id(0x8140));
        for ver in [[26, 6, 2], [27, 2, 0]] {
            let spec = chip::select_sksm_for_fw(base, ver);
            assert!(!spec.has_demand_effort());
            assert!(!spec.has_split_effort_hold());
        }
        for id in [0x6050, 0x8142, 0x8152] {
            let spec = ok!(chip::lookup_by_id(id));
            assert!(spec.has_demand_effort());
            assert!(spec.has_split_effort_hold());
        }
        for id in [0x6040, 0x6041] {
            let spec = ok!(chip::lookup_by_id(id));
            assert!(!spec.has_demand_effort());
            assert!(spec.has_split_effort_hold());
        }
        for id in [0x8132, 0x8103] {
            let spec = ok!(chip::lookup_by_id(id));
            assert!(!spec.has_demand_effort());
            assert!(!spec.has_split_effort_hold());
        }
    }

    #[test]
    fn test_uat_geometry_39bit_and_42bit() {
        let g16g = ok!(chip::lookup_by_id(0x8132));
        assert_eq!(g16g.uat_ias_bits, 42);
        assert_eq!(g16g.uat_oas_bits, 42);
        assert_eq!(g16g.uat_l1_entries(), 64);
        assert_eq!(g16g.uat_pa_mask(), 0x0000_03ff_ffff_c000);
        assert_eq!(g16g.fw_mmio_aperture_va(), initdata::FW_MMIO_APERTURE_42BIT);
        assert_eq!(g16g.fw_scratch_va(), initdata::FW_SCRATCH_VA_42BIT);

        /* Invalid L1 counts (non-power-of-two, < 4, or > 64) are rejected. */
        for bad in [0usize, 2, 3, 7, 12, 128] {
            assert!(uat::PgTable::new_with_l1(core::ptr::null_mut(), bad).is_err());
        }

        /* 39-bit IAS / 40-bit OAS geometry: 8 L1 entries, 40-bit PA mask, 39-bit TTB1 base. */
        let mut pt39 = ok!(uat::PgTable::new_with_l1(core::ptr::null_mut(), 8));
        assert_eq!(pt39.l1_count, 8);
        assert!(pt39.prealloc_l2(7).is_ok());
        assert!(pt39.prealloc_l2(8).is_err());

        let va = 7u64 << uat::L1_SHIFT;
        let phys = 0x80_0000_4000u64;
        let pte = uat::encode_fw_pte(phys, uat::PTE_FW_SHARED_RW);
        assert!(pt39
            .map_fw_range(va, phys, chip::PAGE_SIZE as u64, uat::PTE_FW_SHARED_RW)
            .is_ok());
        assert_eq!(pt39.lookup(va), pte);
        pt39.unmap_range(va, chip::PAGE_SIZE as u64);
        assert_eq!(pt39.lookup(va), 0);

        /* FwRoot encodes the chip's actual L1 entry count, VA mask, and OAS PA mask. */
        let spec39 = chip::ChipSpec {
            uat_ias_bits: 39,
            uat_oas_bits: 40,
            ttb1_base: 0xffff_ff80_0000_0000,
            ..*g16g
        };
        assert_eq!(spec39.uat_l1_entries(), 8);
        assert_eq!(spec39.uat_pa_mask(), 0x0000_00ff_ffff_c000);
        let prof = abi::select_profile(&spec39, None);
        let mut root_buf = [0u8; 0x100];
        initdata::fill_fw_root(
            &mut root_buf,
            &spec39,
            prof,
            0x1000,
            0x2000,
            0x3000,
            0x4000,
            0x5000,
            0x6000,
            0x7000,
            0,
        );
        /* FwRoot.levels[0] starts at offset 0x34: config([u8;4]), entries(u16), page_size(u16),
         * unk_08(u64), pa_mask(u64), va_mask(u64). */
        let l1_entries = u16::from_le_bytes([root_buf[0x38], root_buf[0x39]]);
        let pa_mask = u64::from_le_bytes(root_buf[0x44..0x4c].try_into().unwrap());
        let va_mask = u64::from_le_bytes(root_buf[0x4c..0x54].try_into().unwrap());
        assert_eq!(l1_entries, 8);
        assert_eq!(pa_mask, 0x0000_00ff_ffff_c000);
        assert_eq!(va_mask, 7u64 << 36);
    }

    #[test]
    fn test_t6041_m4max_v26b123_and_4cluster_features() {
        let spec = ok!(chip::lookup_by_id(0x6041));
        eqs!(
            spec.gpu_gen => 16,
            spec.gpu_variant => 'C' as u32,
            spec.hal_gen => 200,
            spec.render_pairs() => 1,
            spec.max_tile_buffer_bytes => 49152
        );
        checks!(
            spec.is_sksm_v26b123(),
            fw::sksm_v26b123_defer_eps(spec),
            fw::sksm_v26b123_defer_eps(ok!(chip::lookup_by_id(0x6040))),
            !fw::sksm_v26b123_defer_eps(ok!(chip::lookup_by_id(0x8140))),
            !fw::sksm_v26b123_defer_eps(ok!(chip::lookup_by_id(0x6050))),
            v::PM_METRICS_VA == 0x10_0008_0000,
            v::PM_METRICS_SIZE == 0x8000,
            spec.has_flag(chip::CHIP_F_T6040_CAL),
            spec.firmware_render_cross_waits(),
            spec.firmware_cross_waits()
        );
        /* 4-cluster v26b123 profile, MCC 8->6 shift, and AON table key validation. */
        let prof = ok!(v::v26b123_profile(4));
        eqs!(prof.aon_sensors.len() => 5, prof.power_overlay.len() => 4);
        let mut wins = *prof.windows;
        eqs!(wins[1].instances => 8, wins[2].va => v::V26B123_MMIO_APERTURE + 0x2c_c000);
        let cal = v::V26b123Calibration {
            states_a: [0, 1, 2, 3, 4, 6, 8, 10, 12, 14, 15],
            states_b: [0, 1, 2, 3, 4, 6, 7, 9, 11, 13, 15],
            relative_a: [0, 10, 18, 25, 31, 40, 50, 62, 70, 78, 100],
            relative_b: [0, 0, 22, 36, 47, 57, 68, 78, 84, 91, 100],
            sram_min_mv: 810,
            leakage: [0; 56],
            max_power_mw: 129_702,
            active_mcc_mask: Some(0x3f),
            aon_table: None,
            clusters: 4,
        };
        ok!(cal.apply_mcc(&mut wins, v::T6040_DEFAULT_SGX_PHYS));
        eqs!(wins[1].instances => 6, wins[2].va => v::V26B123_MMIO_APERTURE + 0x29_c000);

        let mut aon_tbl = [0u32; 15];
        for (i, &k) in v::T6041_AON_KEYS.iter().enumerate() {
            aon_tbl[i * 3] = k;
            aon_tbl[i * 3 + 1] = 0x00c2_0001 + i as u32;
            aon_tbl[i * 3 + 2] = 0x1401;
        }
        checks!(v::v26b123_check_aon_keys(&aon_tbl));
        let rows = v::v26b123_aon_sensors_from_table(&aon_tbl);
        eqs!(rows[0].key => *b"g0TR", rows[4].key => *b"r0TR");
        aon_tbl[6] = 0;
        checks!(!v::v26b123_check_aon_keys(&aon_tbl));

        /* 4-cluster compute operand layout (0x80000) stays disjoint from Pool and next slot. */
        let layout =
            |qid| queue::SksmComputeLayout::new_for_spec(false, true, false, 4, 0, 0, qid);
        let (clay, clay_next) = (ok!(layout(32)), ok!(layout(33)));
        let (op_va, op_sz) = clay.range(queue::CompObj::Operand);
        let (pool_va, pool_sz) = clay.range(queue::CompObj::Pool);
        let (next_va, _) = clay_next.range(queue::CompObj::KickRing);
        eqs!(op_sz => 0x80000);
        checks!(op_va + op_sz <= pool_va, pool_va + pool_sz <= next_va);
        assert_disjoint_aligned(&clay.client_ranges());
        let mut cdesc = kbuf!(0x1000);
        let op = 0x70_041a_0000u64;
        cmd::encode_sksm_compute_v25f84(&mut cdesc, &cmd::SksmComputeArgs {
            operand_gva: op, num_clusters: 4, ..compute_args()
        });
        let find_reg = |buf: &[u8], reg: u32| -> Option<u64> {
            let n = usize::from(rd16(buf, 0x01e));
            for i in 0..n {
                let off = 0x040 + i * 12;
                if rd32(buf, off) == reg {
                    return Some(rd64(buf, off + 4));
                }
            }
            None
        };
        eqs!(find_reg(&cdesc, 0x0a5c9) => Some(op + 0x3c000),
             find_reg(&cdesc, 0x140a8) => Some(op + 0x7a800));

        /* 4-cluster V25G83 deflake offsets, clustered vs ta_mode_1 TA words, and 32-block TVB step. */
        eqs!(
            cmd::v25g83_deflake_offsets(4) => (0x140, 0xfc0),
            cmd::v25g83_deflake_offsets(2) => (0xa0, 0x820),
            cmd::v25g83_ta_segment_words(4, false) => (0x28_0540, 4, 0x5c),
            cmd::v25g83_ta_segment_words(4, true) => (1, 0, 0x3c),
            cmd::v25g83_ta_segment_words(2, false) => (0x20_0440, 4, 0x3c)
        );
        let pb4 = cmd::PbLayout::new_for(false, 64 << 30, true);
        let tvb4 = target::tvb::Layout::new(pb4);
        eqs!(
            pb4.normal_blocks => cmd::G17P_PB_MAX_BLOCKS,
            pb4.normal_blocks + 1 => cmd::G17P_PB_BLOCK_SLOTS,
            pb4.grow_step => cmd::G17P_PB_GROW_FOUR_CLUSTERS,
            tvb4.firmware_step(48) => 32
        );
    }

    #[test]
    fn test_t8142_g17g_j813_j704() {
        let j813 = ok!(chip::select_t8142_for_opp_count(13));
        let j704 = ok!(chip::select_t8142_for_opp_count(14));
        for unsupported in [0, 1, 12, 15, 16] {
            assert!(chip::select_t8142_for_opp_count(unsupported).is_none());
        }
        let by_id = ok!(chip::lookup_by_id(0x8142));
        checks!(
            core::ptr::eq(by_id, j813),
            j813.is_m5_family(), j704.is_m5_family(),
            j813.is_j813_forms(), j704.is_j813_forms(),
            queue::sksm_ta_waits_all_queue_compute(j813),
            queue::sksm_ta_waits_all_queue_compute(j704),
            !queue::sksm_ta_waits_all_queue_compute(ok!(chip::lookup_by_id(0x6050))),
            !queue::sksm_ta_waits_all_queue_compute(ok!(chip::lookup_by_id(0x8140))),
            !j813.has_sksm_gtp_slices(), !j704.has_sksm_gtp_slices(),
            j813.firmware_cross_waits(), j813.firmware_render_cross_waits(),
            j704.firmware_cross_waits(), j704.firmware_render_cross_waits(),
            !ok!(chip::lookup_by_id(0x6050)).is_j813_forms(),
            !ok!(chip::lookup_by_id(0x8140)).is_j813_forms(),
            core::ptr::eq(ok!(j813.m5), &chip::M5_J813),
            core::ptr::eq(ok!(j704.m5), &chip::M5_J704),
        );
        eqs!(
            (j813.chip_id, j813.gpu_variant, j813.max_power_budget, j813.aon_ptd_records.len())
                => (0x8142, 'G' as u32, 24_240, 1),
            (j704.chip_id, j704.gpu_variant, j704.max_power_budget, j704.aon_ptd_records.len())
                => (0x8142, 'G' as u32, 38_110, 4),
            (j813.render_pairs(), j813.compute_channels()) => (1, 1),
            chip::m5_operand(1) => chip::M5Operand { bank: 0xf000, tail: 0x1f000, size: 0x20000 },
            abi::root_version_word(j813, &abi::PROFILE_HAL300_27_0) => abi::ROOT_VER_COMMON26_27_0,
            abi::root_version_word(j704, &abi::PROFILE_HAL300_27_2) => abi::ROOT_VER_COMMON26_27_2,
            abi::root_version_word(ok!(chip::lookup_by_id(0x6050)), &abi::PROFILE_HAL300_27_0)
                => abi::ROOT_VER_HAL300_27_0,
            abi::root_version_word(ok!(chip::lookup_by_id(0x8140)), &abi::PROFILE_HAL300_27_0)
                => abi::ROOT_VER_HAL200_26_6,
        );

        /* Pool geometry (2 MiB blocks, 0x8_0000 dir entries, 0x40 freelist stride) & 1x10 policy. */
        for b in [&chip::M5_J813, &chip::M5_J704] {
            eqs!(b.block_bytes() => 0x20_0000, b.dir_entries() => 0x8_0000);
            let geo = ok!(resources::PoolGeometry::g17s(b, 8));
            let lay = queue::SksmPoolLayout::m5_with_blocks(b, false, 0x70_0410_0000, 8);
            eqs!(lay.total => ok!(geo.backing_bytes()), lay.blocks => 8, lay.blk_bytes => 0x20_0000);
            checks!(resources::M5Policy::new(b, &[0x3ff], 10).is_ok());
        }
        let mut fl = [0u8; 0x100];
        cmd::encode_sksm_freelist_j813(
            &mut fl, 1, 0x10_0200_0000, 0x10_0210_0000, 0x10_0220_0000, 8, 0x8_0000, 0x20_0000,
            false,
        );
        check_words!(rd32, &fl;
            0x00 => 3, 0x08 => 1, 0x10 => 1, 0x1c => 0x8_0000, 0x24 => 0x1000, 0x2c => 0x1000,
            0x48 => 64, 0x54 => 0, 0x5c => 1, 0x60 => 1,
        );
        check_words!(rd64, &fl;
            0x14 => 0x10_0200_0000, 0x30 => 0x10_0210_0000, 0x4c => 0x10_0220_0000,
        );
        cmd::encode_sksm_freelist_j813(
            &mut fl, 2, 0x10_0200_0000, 0x10_0210_0000, 0x10_0220_0000, 8, 0x8_0000, 0x20_0000,
            true,
        );
        check_words!(rd32, &fl; 0x00 => 1, 0x08 => 2, 0x5c => 0, 0x60 => 2);

        /* Loader OPP validation: 13 rows on J813 (12 active), 14 rows on J704 (13 active). */
        let j813_tbl = ok!(chip::M5_J813.perf_states);
        let (mut hz13, mut core13, mut sram13) = (
            [0u64; 13], [[0u32; chip::M5_PERF_TABLES]; 13], [[0u32; chip::M5_PERF_TABLES]; 13],
        );
        for i in 0..13 {
            hz13[i] = u64::from(j813_tbl[i].0) * 1_000_000;
            core13[i][0] = j813_tbl[i].1[0] * 1000;
            sram13[i][0] = j813_tbl[i].2[0] * 1000;
        }
        core13[5][0] += 5_000;
        let cells13 = [1u32; 13];
        eqs!(
            ok!(m5_board_rows(&chip::M5_J813, 0, &hz13, &core13, &sram13, &cells13, None)).loader
                => Ok(1),
            ok!(m5_board_rows(&chip::M5_J704, 0, &hz13, &core13, &sram13, &cells13, None)).loader
                => Err(chip::LoaderOppError::Shape),
        );

        /* Common26 initdata bundle (27.0 & 27.2) on both J813 and J704. */
        let (bva, pva, ra_va, ks_va) = (
            0xffff_fc20_0020_0000u64, 0xffff_fc20_0030_0000u64,
            0xffff_fc20_0010_0000u64, 0xffff_fc20_0050_0000u64,
        );
        use core::ptr::null_mut as nul;
        let opp = chip::OppTable::load(nul(), false, 720);
        let mk = |v: &mut KVVec<u8>, gpu_va: u64| initdata::FwBuf {
            cpu: v.as_mut_ptr(), pages_ptr: core::ptr::null(), nr_pages: 0, gpu_va, size: v.len(),
        };
        let empty = initdata::FwBuf::empty;
        let va = |gpu_va| initdata::FwBuf { gpu_va, ..empty() };
        let run_bundle = |spec: &'static chip::ChipSpec, prof: &'static abi::AbiProfile| {
            let topo = chip::Topology::discover(spec, nul(), 0, false);
            let (mut root, mut reg_a, mut bundle, mut priv_c, mut policy) = (
                wire_buf(0xc000), wire_buf(0x4000), wire_buf(0x34000),
                wire_buf(0x180000), wire_buf(0x4000),
            );
            let mut data = initdata::InitData {
                profile: prof, root: mk(&mut root, 0xffff_fc20_0000_0000),
                region_a: mk(&mut reg_a, ra_va), fwctl: va(0xffff_fc20_0011_8000),
                log_buf: empty(), bundle: mk(&mut bundle, bva), sksm_rings: empty(),
                priv_cluster: mk(&mut priv_c, pva),
                hwdata_b: empty(), policy: mk(&mut policy, 0xffff_fc20_0012_0000),
                qos: va(0xffff_fc20_0051_0000), zero_page: va(0xffff_fc20_0052_0000),
                pb_desc: empty(), page_pool_desc: empty(), comp_ring0: va(0xffff_fc20_0060_0000),
                comp_ring1: empty(), lower_uma: va(ks_va), lower_param: empty(),
                pri_ctrl_state: nul(), sec_ctrl_state: nul(), pri_devctl_ring: nul(),
                sec_devctl_ring: nul(), event_state: nul(), event_ring: nul(),
                sec_event_state: nul(), sec_event_ring: nul(), work_states: [nul(); 12],
                work_rings: [nul(); 12], ready_ctrl_word: nul(), pri_devctl_prod: 0,
            };
            initdata::populate_sksm_bundle(spec, &topo, None, &opp, &mut data);
            (root, bundle, priv_c, policy, reg_a)
        };
        let (r0, b0, p0, c0, a0) = run_bundle(j813, &abi::PROFILE_HAL300_27_0);
        check_words!(rd64, &r0;
            0x00 => abi::ROOT_VER_COMMON26_27_0,
            0x18 => bva + 0x1f4c0, 0xa8 => pva + 0x00f180,
            0x8018 => bva + 0x23980, 0x80a8 => pva + 0x0c3440,
            0x80b8 => pva + 0x00ea80, 0x80c0 => pva + 0x177740,
        );
        check_words!(rd32, &b0;
            0x2684 => 8, 0x26a8 => 0x18_0000, 0x2714 => 0x96, 0x2728 => 1, 0x2730 => 256,
            0x5380 + 0x64e0 => j813.aon_ptd_records[0][0],
        );
        check_words!(rd64, &b0;
            0x2734 => 0x72_0184_8000,
            0x27d4 => ks_va,
            0x5380 + 0x3d30 => pva + 0x1777c0,
            0x5380 + 0x64d8 => ra_va + 0x2000,
        );
        check_words!(rd32, &p0; 0x00ea80 + 0x6c4 => 1);
        check_words!(rd32, &c0; 0x038 => 1, 0x9b0 => 0x200, 0x9dc => 50, 0xe0c => 250);
        check_words!(rd32, &a0; 0x2000 => j813.aon_ptd_records[0][0]);

        let (r2, b2, p2, c2, a2) = run_bundle(j704, &abi::PROFILE_HAL300_27_2);
        check_words!(rd64, &r2; 0x00 => abi::ROOT_VER_COMMON26_27_2);
        check_words!(rd32, &b2;
            0x5380 + 0x2f28 => 5000, 0x5380 + 0x22b0 => 0x44a2_8000, 0x5380 + 0x22b4 => 1620,
            0x5380 + 0x64f8 => j704.aon_ptd_records[0][0],
        );
        check_words!(rd64, &b2;
            0x5380 + 0x3d30 => 0, 0x5380 + 0x3d48 => pva + 0x1777c0,
            0x5380 + 0x64d8 => 0, 0x5380 + 0x64f0 => ra_va + 0x2000,
        );
        check_words!(rd32, &p2; 0x00ea80 + 0x5b8 => 5000, 0x00ea80 + 0x6cc => 1);
        check_words!(rd32, &c2;
            0x088 => 38_110, 0x08c => 1300, 0x090 => 1300, 0x09c => 1300,
            0x9dc => 50, 0xe0c => 250,
        );
        check_words!(rd32, &a2; 0x2000 => j704.aon_ptd_records[0][0]);

        /* J813 compute descriptor + kick entry. */
        let mut cd = kbuf!(0x1000);
        let cargs = cmd::SksmComputeArgs {
            num_clusters: 1, kick_count: 3, j813: true,
            resource_control: 0x0104_054b, ..compute_args()
        };
        cmd::encode_sksm_compute_m5(&mut cd, &cargs);
        let reg_val = |d: &[u8], reg: u32| {
            (0..rd32(d, 0x748) as usize).map(|i| 0x40 + i * 12)
                .find(|&o| rd32(d, o) == reg).map(|o| rd64(d, o + 4))
        };
        let (pre, op) = (cargs.preempt_gva, cargs.operand_gva);
        for (r, v) in [
            (0x1a4d0, pre + 0x1480), (0x1a458, 0x14c0_8a60), (0x1a540, 0x0000_0001_0000_0001),
            (0x0a5c9, op + 0xf000), (0x140a8, op + 0x1f000), (0x0d4a1, 0x0104_054b),
        ] { eqs!(reg_val(&cd, r) => Some(v)); }
        check_words!(rd64, &cd;
            0x004 => 4, 0xfb2 => cargs.free_list_control_va,
            0xfcb => cargs.usage_fw_va, 0xfd3 => 0x0400_0000_0000_0002,
        );
        check_words!(rd32, &cd; 0xf70 => 3, 0xf20 => 1);
        eqs!(cd[0xfbd] => 0x55, cd[0xfbe] => 0x01, cd[0xfc5] => 0x85);
        let mut ke = [0u8; 0x200];
        cmd::encode_sksm_kick_entry_for(
            &mut ke, 32, 2, 9, 8, true, &[], 0xffff_fc20_0010_0000, 0x70_0404_0000,
            0xffff_fc20_0020_0000, 32, 6, true, false, true, false, false, false,
        );
        check_words!(rd64, &ke; 0x130 => 1u64 << 6, 0x180 => 1);

        /* J813 render descriptor (TA 0x1748/0x1740, no GTP/0x160a8, common26 +6 tail) & template. */
        let rpkt = uapi::drm_aurora_pkt_render {
            width_px: 1280, height_px: 720, layers: 1, samples: 1,
            utile_width_px: 32, utile_height_px: 32, sample_size_bytes: 16,
            vdm_ctrl_stream_base: 0x10_1000_0000, isp_scissor_base: 0x10_1000_1000,
            ..Default::default()
        };
        let (mut ta, mut fs) = (kbuf!(template::TA_BYTES), kbuf!(template::FRAGMENT_BYTES));
        let rargs = cmd::SksmRenderArgs {
            num_clusters: 1, j813: true, fs_aux_control: 3, ..render_args(&rpkt)
        };
        cmd::encode_sksm_render_m5(&mut ta, &mut fs, &rargs);
        let ta_regs = descriptor_regs(&ta, 0x60, rd32(&ta, 0x768) as usize);
        let fs_regs = descriptor_regs(&fs, 0xa0, rd32(&fs, 0x7a8) as usize);
        checks!(
            ta_regs.first() == Some(&(0x1748, 1)),
            ta_regs.iter().any(|&(r, v)| r == 0x1740 && v == 1),
            ta_regs.iter().all(|&(r, _)| r != 0x1c041 && r != 0x1c890),
            fs_regs.iter().all(|&(r, _)| r != 0x160a8),
            fs_regs.iter().all(|&(r, v)| r != 0x0a741 || v == 0),
            ta[0x92e..0x934] == [0; 6],
            fs[0x21c8..0x21ce] == [0; 6],
        );
        check_words!(rd64, &ta; 0x934 => rargs.fl_ctrl_va, 0x945 => rargs.ta_usage_fw_va);
        check_words!(rd64, &fs; 0x21ce => rargs.fl_ctrl_va, 0x21df => rargs.fs_usage_fw_va);
        let mut tpl = ok!(template::TemplateSlot::new());
        let (mut ta_t, mut fs_t) = (kbuf!(template::TA_BYTES), kbuf!(template::FRAGMENT_BYTES));
        let _ = template::encode(
            ok!(ta_t.as_mut_slice().try_into()), ok!(fs_t.as_mut_slice().try_into()), 0, &rargs,
            &mut tpl,
        );
        let rargs2 = cmd::SksmRenderArgs {
            ordinal: 1, ta_kick_ts: 0x101, fs_kick_ts: 0x101, stamp_val: 0x101, ..rargs
        };
        let (mut ta_f2, mut fs_f2) = (kbuf!(template::TA_BYTES), kbuf!(template::FRAGMENT_BYTES));
        cmd::encode_sksm_render_m5(&mut ta_f2, &mut fs_f2, &rargs2);
        let (mut ta_t2, mut fs_t2) = (kbuf!(template::TA_BYTES), kbuf!(template::FRAGMENT_BYTES));
        let (_, path) = template::encode(
            ok!(ta_t2.as_mut_slice().try_into()), ok!(fs_t2.as_mut_slice().try_into()), 1, &rargs2,
            &mut tpl,
        );
        eqs!(path => template::Path::Verified);
        checks!(ta_t2[..] == ta_f2[..], fs_t2[..] == fs_f2[..]);

        /* /chosen/asahi,os-fw-version fallback parsing + HAL300 profile mapping. */
        eqs!(
            crate::fw_compat::parse_os_fw_version(b"27.2") => Some([27, 2, 0]),
            crate::fw_compat::parse_os_fw_version(b"27.2\0trailing") => Some([27, 2, 0]),
            crate::fw_compat::parse_os_fw_version(b"27.0") => Some([27, 0, 0]),
            crate::fw_compat::parse_os_fw_version(b"27.3.1") => Some([27, 3, 1]),
            crate::fw_compat::parse_os_fw_version(b"26.6.2\0") => Some([26, 6, 2]),
            crate::fw_compat::parse_os_fw_version(b"") => None,
            crate::fw_compat::parse_os_fw_version(b"\0") => None,
            crate::fw_compat::parse_os_fw_version(b"27") => None,
            crate::fw_compat::parse_os_fw_version(b"27.") => None,
            crate::fw_compat::parse_os_fw_version(b".2") => None,
            crate::fw_compat::parse_os_fw_version(b"27..2") => None,
            crate::fw_compat::parse_os_fw_version(b"27.2.0.1") => None,
            crate::fw_compat::parse_os_fw_version(b"27.2a") => None,
            crate::fw_compat::parse_os_fw_version(b"12345.0") => None,
            crate::fw_compat::parse_os_fw_version(b"0.0") => None,
            crate::fw_compat::parse_os_fw_version(b"0.0.0\0") => None,
        );
        eqs!(
            abi::hal300_profile_for_version([27, 0, 0]).abi_id => abi::FwAbiId::V27_0,
            abi::hal300_profile_for_version([27, 1, 0]).abi_id => abi::FwAbiId::V27_0,
            abi::hal300_profile_for_version([27, 2, 0]).abi_id => abi::FwAbiId::V27_2,
            abi::hal300_profile_for_version([27, 3, 0]).abi_id => abi::FwAbiId::V27_3,
            abi::hal300_profile_for_version([28, 0, 0]).abi_id => abi::FwAbiId::V27_3,
        );

        /* T8142 defers EP_FIRMWARE/EP_DOORBELL start until after EP_CRASHLOG buffer publication. */
        checks!(
            fw::sksm_j813_defer_eps(j813),
            fw::sksm_j813_defer_eps(j704),
            !fw::sksm_j813_defer_eps(ok!(chip::lookup_by_id(0x6050))),
            !fw::sksm_j813_defer_eps(ok!(chip::lookup_by_id(0x8140))),
        );

        /* T8142/J813 renders share the M5 work ring, ring pipe 0, and omit steady config reloads. */
        checks!(
            queue::sksm_render_uses_shared_work_ring(true),
            !queue::sksm_render_uses_shared_work_ring(false),
            queue::sksm_render_cfg_identity_update(true, false),
            queue::sksm_render_cfg_identity_update(false, true),
            !queue::sksm_render_cfg_identity_update(false, false),
        );
        eqs!(
            queue::sksm_render_doorbell_dm(true, true) => 0,
            queue::sksm_render_doorbell_dm(true, false) => 2,
            queue::sksm_render_doorbell_dm(false, false) => 0,
        );
        let mut cfg_first = [0u8; 0xc0];
        cmd::encode_sksm_queue_config(
            &mut cfg_first, 0x70_0400_0000, 0xffff_fc20_0001_0000, 32, true, 0, 1, 0, 2,
            0xffff_fc20_0002_0000, 1, 0, 0xffff_fc20_0003_0000, 0, true, 1234, 0, u64::MAX,
            u32::MAX, u32::MAX, Some(0x01_0000_0000_0042), true,
        );
        let mut cfg_steady = [0u8; 0xc0];
        cmd::encode_sksm_queue_config(
            &mut cfg_steady, 0x70_0400_0000, 0xffff_fc20_0001_0000, 32, false, 0, 1, 0, 2,
            0xffff_fc20_0002_0000, 1, 0, 0xffff_fc20_0003_0000, 0, false, 1234, 0, u64::MAX,
            u32::MAX, u32::MAX, None, false,
        );
        check_words!(rd16, &cfg_first; 0x1a => 1, 0x62 => 1);
        check_words!(rd32, &cfg_first; 0x26 => 1, 0x52 => 1);
        check_words!(rd64, &cfg_first; 0x2a => 0x01_0000_0000_0042);
        check_words!(rd16, &cfg_steady; 0x1a => 0, 0x62 => 0);
        check_words!(rd32, &cfg_steady; 0x26 => 0, 0x52 => 0);
        check_words!(rd64, &cfg_steady; 0x2a => 0);
    }

    #[test]
    fn test_unknown_firmware_is_refused() {
        use abi::FwAbiId::{V26_6_2, V27_0, V27_2, V27_3};

        /* What the boot loader writes for a release without a layout is not a version. */
        eqs!(
            crate::fw_compat::parse_os_fw_version(b"unknown\0") => None,
            crate::fw_compat::parse_os_fw_version(b"27.3 beta\0") => None,
        );
        /* Chip, parsed release, whether anything was reported, and the layout (None: refused). */
        for (id, ver, reported, want) in [
            /* Unknown, or a beta that is only named in text. */
            (0x6050, None, true, None),
            (0x8140, None, true, None),
            (0x8142, None, true, None),
            /* The 27.3 beta by number: runs on T6050 with the 27.2 layout. */
            (0x6050, Some([27, 2, 98]), true, Some(V27_2)),
            /* 27.3 has a layout on T6050 only. */
            (0x6050, Some([27, 3, 0]), true, Some(V27_3)),
            (0x8140, Some([27, 3, 0]), true, None),
            (0x8142, Some([27, 3, 0]), true, None),
            /* The releases in use. */
            (0x6050, Some([27, 0, 0]), true, Some(V27_0)),
            (0x6050, Some([27, 2, 0]), true, Some(V27_2)),
            (0x6050, Some([27, 2, 1]), true, Some(V27_2)),
            (0x8140, Some([26, 6, 2]), true, Some(V26_6_2)),
            (0x8140, Some([27, 0, 0]), true, Some(V26_6_2)),
            (0x8140, Some([27, 1, 0]), true, Some(V26_6_2)),
            (0x8140, Some([27, 2, 0]), true, Some(V27_2)),
            (0x8142, Some([27, 0, 0]), true, Some(V27_0)),
            (0x8142, Some([27, 2, 0]), true, Some(V27_2)),
            /* No version property at all keeps the default. */
            (0x6050, None, false, Some(V27_0)),
            (0x8140, None, false, Some(V26_6_2)),
            (0x8142, None, false, Some(V27_0)),
            /* Fixed layouts and T8152 do not depend on it. */
            (0x8132, None, true, Some(V27_2)),
            (0x6041, None, true, Some(V27_2)),
            (0x8152, None, true, Some(V27_2)),
        ] {
            let got = abi::select_firmware(ok!(chip::lookup_by_id(id)), ver, reported);
            eqs!(got.map(|(_, prof)| prof.abi_id) => want);
        }
    }

    #[test]
    fn test_coexistence_default_binding_policy() {
        let mut g13_g14 = 0usize;
        let mut g15_plus = 0usize;
        for spec in chip::CHIPS.iter() {
            if spec.gpu_gen < 15 {
                g13_g14 += 1;
                checks!(
                    /* Coexistence default: drm/asahi owns M1/M2 (G13/G14). */
                    !driver::should_bind_generation(spec.gpu_gen, true, -1, -1),
                    !driver::should_bind_generation(spec.gpu_gen, true, -2, -1),
                    /* Coexistence explicit opt-in via drm_aurora.g13_g14_support=1. */
                    driver::should_bind_generation(spec.gpu_gen, true, 1, -1),
                    driver::should_bind_generation(spec.gpu_gen, true, 2, 0),
                    /* Standalone CONFIG_DRM_AURORA=m, CONFIG_DRM_ASAHI=n binds G13/G14. */
                    driver::should_bind_generation(spec.gpu_gen, false, -1, -1),
                    /* Explicit disable overrides standalone default. */
                    !driver::should_bind_generation(spec.gpu_gen, false, 0, -1),
                );
            } else {
                g15_plus += 1;
                checks!(
                    /* Coexistence and standalone default: drm/aurora owns M3+ (G15-G18). */
                    driver::should_bind_generation(spec.gpu_gen, true, -1, -1),
                    driver::should_bind_generation(spec.gpu_gen, true, -1, -2),
                    driver::should_bind_generation(spec.gpu_gen, false, -1, -1),
                    /* Coexistence explicit opt-out via drm_aurora.g15_plus_support=0. */
                    !driver::should_bind_generation(spec.gpu_gen, true, -1, 0),
                    !driver::should_bind_generation(spec.gpu_gen, false, 1, 0),
                    /* Explicit enable works in both modes. */
                    driver::should_bind_generation(spec.gpu_gen, true, 0, 1),
                );
            }
        }
        eqs!(g13_g14 => 8, g15_plus => 16);
    }
}
