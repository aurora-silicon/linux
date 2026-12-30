// SPDX-License-Identifier: GPL-2.0-only

//! KUnit tests: G18 / T8152 HAL400 execution, resources, and scratch.

#[kernel::macros::kunit_tests(aurora_gpu_hal400)]
mod suite {
    use super::super::helpers::*;
    use crate::*;
    use kernel::prelude::*;
    use kernel::uapi;

    #[test]
    fn test_hal400_private_heap() {
        use kernel::sync::Arc;

        let spec = ok!(chip::lookup_by_id(0x8152));
        eqs!(spec.cmd_abi => chip::CmdAbi::SksmHal400);
        let topo = chip::Topology::discover(spec, core::ptr::null_mut(), 0, false);
        let ledger = ok!(Arc::new(topo.memory_ledger(spec), GFP_KERNEL));
        let ram = topo.total_system_ram;
        let capacity = ram - ram / 8;
        let client = capacity - ram / 32;
        // Nonzero capacity registers the shrinker, VM candidates and gpu_memory.
        eqs!(ledger.capacity => capacity, ledger.client_capacity() => client);
        let mut buf = kbuf!(512);
        ok!(ledger.snapshot(&mut kernel::str::Formatter::new(&mut buf)));
        let snapshot = ok!(core::str::from_utf8(&buf));
        let field = |key: &str| {
            snapshot.lines().find_map(|line| line.strip_prefix(key))?.parse::<u64>().ok()
        };
        eqs!(
            field("limit ") => Some(capacity),
            field("client_limit ") => Some(client),
            field("held_limit ") => Some(ram / 2),
            field("unreclaimable_limit ") => Some(gem::pct_of(ram, 67)),
        );

        // Private commitments may exceed the fixed pin limit. Only resident
        // pages contribute to the shrinker and IdleVms::reclaim scan target.
        let file = ok!(Arc::new(gem::FileMem::new(), GFP_KERNEL));
        let page = chip::PAGE_SIZE as u64;
        let private = ok!(gem::MemReservation::private(&ledger, client, &file, 1));
        eqs!(gem::MemReservation::private(&ledger, page, &file, 1).err() => Some(ENOMEM),
            ledger.scan_target(client) => 0);
        private.update_held(ram / 2);
        eqs!(ledger.held_bytes() => ram / 2, ledger.scan_target(0) => 0,
            ledger.scan_target(page) => page);
        private.set_madv_locked(1);
        eqs!(file.purgeable() => ram / 2);
        private.update_held(0);
        eqs!(file.bytes() => (client, 0), ledger.held_bytes() => 0, file.purgeable() => 0);
    }

    #[test]
    fn test_t8152_g18g_spec_and_27_2_initdata() {
        let g18 = ok!(chip::lookup_by_id(0x8152));
        checks!(
            g18.is_hal400(), g18.is_m5_family(), g18.is_j813_forms(),
            g18.has_flag(chip::CHIP_F_PSD_POWER),
            g18.firmware_cross_waits(), g18.firmware_render_cross_waits(),
            fw::sksm_j813_defer_eps(g18),
            !fw::sksm_idle_render_freelist_release(g18),
            !queue::sksm_ta_waits_all_queue_compute(g18),
            core::ptr::eq(ok!(g18.m5), &chip::M5_J873),
        );
        eqs!(
            (g18.chip_id, g18.gpu_variant, g18.hal_gen) => (0x8152, 0x47, 400),
            (g18.render_pairs(), g18.compute_channels()) => (1, 1),
            chip::M5_J873.operand.bank => 0x18400,
            chip::M5_J873.operand.tail => 0x31800,
            chip::M5_J873.operand.size => 0x34000,
            chip::J873_STATE_MHZ[1] => 502,
            chip::J873_STATE_MHZ[13] => 1735,
            abi::root_version_word(g18, &abi::PROFILE_HAL300_27_0) => abi::ROOT_VER_COMMON26_27_0,
            abi::root_version_word(g18, &abi::PROFILE_HAL300_27_2) => abi::ROOT_VER_COMMON26_27_2,
            fw::sksm_power_assert_tally_off_for(g18) => 0x0e75,
            fw::sksm_gating_clear_stage(g18) => fw::SksmGatingClear::None,
            abi::parse_g18g_firmware_profile(b"G18G-RTKit-3514.41.1.release\0")
                .map(|p| p.abi_id) => Some(abi::FwAbiId::V27_2),
            abi::parse_g18g_firmware_profile(b"G18G-RTKit-3514.0.15.release")
                .map(|p| p.abi_id) => Some(abi::FwAbiId::V27_0),
            abi::parse_g18g_firmware_profile(b"G18G-RTKit-9999.0.0.release")
                .map(|p| p.abi_id) => None,
            abi::parse_g18g_firmware_profile(b"").map(|p| p.abi_id) => None,
        );

        use core::ptr::null_mut as nul;
        let opp = chip::OppTable::load(nul(), false, 720);
        let mut topo = chip::Topology::discover(g18, nul(), 0, true);
        topo.num_clusters_total = 2;
        topo.num_cores_per_cluster = 6;
        topo.num_cores_total = 12;
        topo.core_masks[0] = 0x3f;
        topo.core_masks[1] = 0x3f;
        let (bva, pva, ra_va, ks_va) = (
            0xffff_fc20_0100_0000u64, 0xffff_fc20_0200_0000u64,
            0xffff_fc20_0300_0000u64, 0xffff_fc20_0400_0000u64,
        );
        let mk = |v: &mut KVVec<u8>, gpu_va: u64| initdata::FwBuf {
            cpu: v.as_mut_ptr(), pages_ptr: core::ptr::null(), nr_pages: 0, gpu_va, size: v.len(),
        };
        let empty = initdata::FwBuf::empty;
        let va = |gpu_va| initdata::FwBuf { gpu_va, ..empty() };
        let run_bundle = |prof: &'static abi::AbiProfile| {
            let (mut root, mut reg_a, mut bundle, mut priv_c, mut policy) = (
                wire_buf(0xc000), wire_buf(0x4000), wire_buf(0x3_4000),
                wire_buf(0x18_0000), wire_buf(0x4000),
            );
            initdata::populate_mmio_regmap(g18, 0x5_8000_0000, None, &mut bundle);
            let mut data = initdata::InitData {
                profile: prof, root: mk(&mut root, 0xffff_fc20_0000_0000),
                region_a: mk(&mut reg_a, ra_va), fwctl: va(0xffff_fc20_0011_8000),
                log_buf: empty(), bundle: mk(&mut bundle, bva), sksm_rings: empty(),
                priv_cluster: mk(&mut priv_c, pva),
                hwdata_b: empty(), policy: mk(&mut policy, 0xffff_fc20_0500_0000),
                qos: va(0xffff_fc20_0051_0000), zero_page: va(0xffff_fc20_0052_0000),
                pb_desc: empty(), page_pool_desc: empty(), comp_ring0: va(0xffff_fc20_0600_0000),
                comp_ring1: empty(), lower_uma: va(ks_va), lower_param: empty(),
                pri_ctrl_state: nul(), sec_ctrl_state: nul(), pri_devctl_ring: nul(),
                sec_devctl_ring: nul(), event_state: nul(), event_ring: nul(),
                sec_event_state: nul(), sec_event_ring: nul(), work_states: [nul(); 12],
                work_rings: [nul(); 12], ready_ctrl_word: nul(), pri_devctl_prod: 0,
            };
            initdata::populate_sksm_bundle(g18, &topo, None, &opp, &mut data);
            (root, bundle, priv_c, policy)
        };
        let (r2, b2, p2, c2) = run_bundle(&abi::PROFILE_HAL300_27_2);
        check_words!(rd64, &r2;
            0x00 => abi::ROOT_VER_COMMON26_27_2,
            0x18 => bva + 0x1f540, 0xa8 => pva + 0x00f180,
            0x8018 => bva + 0x23a00, 0x80a8 => pva + 0x0c3440,
            0x80b8 => pva + 0x00ea80, 0x80c0 => pva + 0x177740,
        );
        let regmap_off = 0x640usize;
        let reg_stride = 0x28usize;
        check_words!(rd64, &b2;
            regmap_off => 0x3_0101_4000,
            regmap_off + 3 * reg_stride => 0x2_2010_4000,
            regmap_off + 17 * reg_stride => 0x5_8000_0000,
            regmap_off + 41 * reg_stride => 0,
            regmap_off + 41 * reg_stride + 0x10 => 0,
            0x2734 => 0x70_0184_8000,
            0x27d4 => 0,
        );
        check_words!(rd32, &b2;
            regmap_off + 2 * reg_stride + 0x20 => 2,
            0x10a8 => 1,
            0x19e8 => chip::J873_RELATIVE_POWER[0][1],
            0x1a2c => chip::J873_PERF_RELATIVE_B[2],
            0x2714 => 0x96,
            0x2724 => 0,
            0x5380 + 0x2f28 => 0,
            0x5380 + 0x22b4 => 1735,
        );
        check_words!(rd16, &b2; 0x281c => 1, 0x281e => 1);
        check_words!(rd32, &p2; 0x00ea80 + 0x5b8 => 0, 0x00ea80 + 0x6cc => 1);
        check_words!(rd32, &c2; 0x030 => 1, 0x9a4 => 1000, 0x9ac => 0x232);
        let (r0, b0, p0, _) = run_bundle(&abi::PROFILE_HAL300_27_0);
        check_words!(rd64, &r0;
            0x00 => abi::ROOT_VER_COMMON26_27_0,
            0x18 => bva + 0x1f4c0, 0x8018 => bva + 0x23980,
        );
        check_words!(rd32, &b0; 0x2724 => 0, 0x5380 + 0x22b4 => 1735);
        check_words!(rd32, &p0; 0x00ea80 + 0x6c4 => 1);
    }

    #[test]
    fn test_t8152_hal400_execution_and_uma() {
        let g18 = ok!(chip::lookup_by_id(0x8152));
        checks!(g18.has_sksm_gtp_slices());
        eqs!(queue::sksm_render_doorbell_dm(true, !g18.is_hal400()) => 2);

        /* HAL400 UMA plan: sparse multi-cluster SMA lanes + single-cluster + strict EINVAL. */
        let sma = hal400::sma_masks_from_topology(&[0x3f, 0x3f], 2, 6);
        let sma_5 = hal400::sma_masks_from_topology(&[0x1f, 0x1f], 2, 5);
        let sma_4x10 = hal400::sma_masks_from_topology(&[0x3ff; 4], 4, 10);
        eqs!(
            hal400::sma_dir_lanes(sma) => 22,
            hal400::sma_dir_lanes(sma_5) => 21,
            hal400::sma_dir_lanes(sma_4x10) => 58,
            hal400::sma_dir_lanes([0x3ff, 0, 0, 0]) => 10,
            hal400::sma_dir_lanes([0; 4]) => 0,
        );

        let plan = ok!(hal400::UmaPlan::for_topology(12, 22));
        eqs!(
            plan.dir_stride => 0x15_8000,
            plan.dir_bytes => 0x1d9_0000,
            plan.dir_resv => 0x1d9_4000,
            plan.dir_gpu_off => 0x3c00,
            plan.block_count => 2048,
            plan.block_list_off => 0x1d9_4000,
            plan.table_bytes => 0x1e0_0000,
        );
        /* Cluster-1 SMA lanes (bits 16..21) must stay strictly below block_list_off. */
        checks!(
            plan.dir_gpu_off + 21 * plan.dir_stride + plan.dir_stride
                <= plan.block_list_off as u64,
        );
        let single_plan = ok!(hal400::UmaPlan::for_topology(12, 12));
        eqs!(
            single_plan.dir_bytes => 0x102_0000,
            single_plan.dir_resv => 0x102_4000,
            single_plan.table_bytes => 0x110_0000,
        );
        checks!(
            hal400::UmaPlan::for_topology(0, 0).is_err(),
            hal400::UmaPlan::for_topology(129, 129).is_err(),
            hal400::UmaPlan::for_topology(12, 11).is_err(),
            hal400::UmaPlan::for_topology(12, 257).is_err(),
            queue::SksmPoolLayout::g18_with_blocks(true, 0x82_0000_0000, 24, 0, 0).is_err(),
            queue::SksmPoolLayout::g18_with_blocks(true, 0x82_0000_0000, 24, 129, 129).is_err(),
            queue::SksmPoolLayout::g18_with_blocks(true, 0x82_0000_0000, 24, 12, 11).is_err(),
            queue::SksmPoolLayout::g18_with_blocks(true, 0x82_0000_0000, 0, 12, 22).is_err(),
            resources::PoolGeometry::g18(24, 0, 0).is_err(),
            resources::PoolGeometry::g18(24, 12, 11).is_err(),
            resources::PoolGeometry::g18(0, 12, 22).is_err(),
            queue::SksmComputeLayout::new_for_spec(true, false, true, 2, 0, 0, 0).is_err(),
            queue::SksmComputeLayout::new_for_spec(true, false, true, 2, 12, 11, 0).is_err(),
        );

        let g18_geom = ok!(resources::PoolGeometry::g18(hal400::DEFAULT_RENDER_BLOCKS, 12, 22));
        let g18_pool = ok!(queue::SksmPoolLayout::g18_with_blocks(
            true, 0x82_0000_0000, hal400::DEFAULT_RENDER_BLOCKS, 12, 22,
        ));
        eqs!(ok!(g18_geom.backing_bytes()) => g18_pool.total);

        eqs!(
            sma => [0x003f_003f, 0, 0, 0],
            sma_5 => [0x001f_001f, 0, 0, 0],
            hal400::encode_uma_block_slot(0x82_0110_0000, 0) => Some(0x8_2011),
            hal400::encode_uma_block_slot(0x82_0110_4000, 0) => None,
            hal400::encode_uma_block_slot(0, 0) => None,
            hal400::encode_uma_block_slot(1u64 << 42, 0) => None,
        );

        let mut pstate = hal400::encode_pool_ctrl(&hal400::PoolCtrl {
            stats_id: 1, grow_eng: 2, prio: 2,
            dir_gva: 0x82_0000_3c00, dir_stride: 0x15_8000,
            chunks: hal400::RENDER_CHUNK_COUNTERS,
            list_gva: 0x82_0102_4000, blocks: 24, units_64k: 16,
            sma_mode: 0, preempt_gva: 0xffff_fc20_0800_0000, preempt_val: 0,
            is_compute: false, policy: 1,
        });
        check_words!(rd32, &pstate;
            0x08 => u32::MAX, 0x0c => 2, 0x10 => 2, 0x44 => 1451, 0x48 => 0,
            0x54 => 24, 0x58 => 16, 0x98 => 0, 0x9c => 1,
        );
        check_words!(rd64, &pstate;
            0x00 => 1, 0x14 => 0x82_0000_3c00, 0x1c => 0x15_8000,
            0x4c => 0x82_0102_4000, 0x88 => 0xffff_fc20_0800_0000,
        );
        abi::put_u32(&mut pstate, 0x08, 3);
        let prefix: [u8; hal400::UMA_STATE_PREFIX_BYTES] =
            ok!(pstate[..hal400::UMA_STATE_PREFIX_BYTES].try_into());
        let desc = hal400::pack_uma_desc(&prefix, sma);
        eqs!(
            desc[0] => ((0x15_8000u64 << 40) & 0xfffc_0000_0000_0000) | (0x82_0000_3c00u64 >> 10),
            desc[3] => 0x003f_003f, desc[4] => 0, desc[5] => 0, desc[6] => 0,
            desc[10] => (16u64 << 44) | (0x82_0102_4000u64 >> 6),
            desc[11] => 24,
        );

        /* Parameter-buffer row: word 1 holds the VA's 64 GiB segment, less one, and VA bit 42. */
        let row = fw::Firmware::sksm_pb_row;
        eqs!(
            row([0; 4], 0x10_0200_2000, 0x880) => [0x0020_0200, 0x880, 0, 0],
            row([0; 4], 0x20_0200_2000, 1) => [0x0020_0200, 0x1000_0001, 0, 0],
            row([0; 4], (1u64 << 42) | 0x2000, 1) => [0x200, 0x8000_0001, 0, 0],
            row([0; 4], 0x50_0200_20f0, u32::MAX) => [0x0020_0208, 0x403f_ffff, 0, 0],
            row([u32::MAX; 4], 0x10_0200_2000, 0)
                => [0x0020_0206, 0x0fc0_0000, 0xffc0_0000, 0x7fc0_0000],
        );

        /* Tag-15 ChannelForm::M6 record layout (+0x6e/+0x72 extension, PB at +0x7a). */
        let mut cfg_m6 = [0u8; 0xc0];
        cmd::encode_sksm_queue_config_for(
            &mut cfg_m6, 0x81_0000_0000, 0xffff_fc20_0001_0000, 9, true, 2, 0, 2, 3,
            0xffff_fc20_0002_0000, 1, 129, 0xffff_fc20_0003_0000, 0, true, 42,
            0xffff_fc20_0004_0000, 7, 2, 10, None, true, true,
        );
        check_words!(rd32, &cfg_m6; 0x00 => 0x0f, 0x6e => 0, 0x8a => 2, 0x8e => 10);
        check_words!(rd64, &cfg_m6; 0x72 => 0, 0x7a => 0xffff_fc20_0004_0000, 0x82 => 7);

        /* HAL400 compute tag-15 must set qos_update (+0x52) on needs_reconfig after reuse/reset. */
        checks!(
            queue::sksm_compute_cfg_identity_update(true, true, true, false),
            queue::sksm_compute_cfg_identity_update(true, true, false, true),
            !queue::sksm_compute_cfg_identity_update(true, true, false, false),
            queue::sksm_compute_cfg_identity_update(true, false, false, false),
            queue::sksm_compute_cfg_identity_update(false, false, true, false),
            queue::sksm_compute_cfg_identity_update(false, false, false, true),
            !queue::sksm_compute_cfg_identity_update(false, false, false, false),
        );
        let mut cfg_rebind = [0u8; 0xc0];
        let rebind_upd = queue::sksm_compute_cfg_identity_update(true, true, false, true);
        cmd::encode_sksm_queue_config_for(
            &mut cfg_rebind, 0x80_0400_0000, 0xffff_fc20_0001_0000, 32, false, 2, 2, 2, 4,
            0xffff_fc20_0002_0000, 2, 33, 0xffff_fc20_0003_0000, 1, rebind_upd, 99,
            0, u64::MAX, u32::MAX, u32::MAX, None, true, true,
        );
        check_words!(rd16, &cfg_rebind; 0x1a => 0, 0x62 => 1);
        check_words!(rd32, &cfg_rebind; 0x52 => 1);
        let mut cfg_steady = [0u8; 0xc0];
        let steady_upd = queue::sksm_compute_cfg_identity_update(true, true, false, false);
        cmd::encode_sksm_queue_config_for(
            &mut cfg_steady, 0x80_0400_0000, 0xffff_fc20_0001_0000, 32, false, 2, 2, 2, 4,
            0xffff_fc20_0002_0000, 2, 33, 0xffff_fc20_0003_0000, 1, steady_upd, 99,
            0, u64::MAX, u32::MAX, u32::MAX, None, true, true,
        );
        check_words!(rd16, &cfg_steady; 0x1a => 0, 0x62 => 1);
        check_words!(rd32, &cfg_steady; 0x52 => 0);

        /* HAL400 compute command (0x1020 B) + kick entry (+0x138 event mask & exact ckpt0). */
        let mut cd = kbuf!(hal400::COMPUTE_CMD_BYTES);
        let cargs = cmd::SksmComputeArgs {
            num_clusters: 2, kick_count: 1, j813: true, ..compute_args()
        };
        let ckpt = cmd::encode_sksm_compute_m5_for(&mut cd, &cargs, true, 6);
        eqs!(ckpt => 36, rd16(&cd, 0x018) => 36, rd16(&cd, 0x01a) => 38, rd16(&cd, 0xe68) => 4);
        let reg_val = |d: &[u8], base: usize, count: usize, reg: u32| {
            (0..count).map(|i| base + i * 12)
                .find(|&o| rd32(d, o) == reg).map(|o| rd64(d, o + 4))
        };
        let n_main = rd16(&cd, 0x748) as usize;
        eqs!(
            reg_val(&cd, 0x40, n_main, 0xa5e1) => Some(hal400::DEFAULT_RESOURCE_WORD),
            reg_val(&cd, 0x40, n_main, 0xa111) => Some(0xffff_0000_0000),
            reg_val(&cd, 0x40, n_main, 0x11209) => Some(0x0000_0001_0000_0001),
            reg_val(&cd, 0x40, n_main, 0x10241) => Some(u64::from(cargs.free_list_slot)),
            reg_val(&cd, 0x40, n_main, 0xa611) => Some(0),
            reg_val(&cd, 0x40, n_main, 0x10229)
                => Some(((cargs.operand_gva + 2 * 0x18400) & 0x7ff_ffff_ffc0) | (1u64 << 60)),
            reg_val(&cd, 0x40, n_main, 0x107a1) => Some(0x00ff_0000),
        );
        check_words!(rd64, &cd; 0xfac => cargs.free_list_control_va, 0x1006 => 0x00ff_0000);
        eqs!(cd[0xfb4] => 1, rd64(&cd, 0xfb5) => 0);

        /* HAL400 compute ray-query SCS encoding + UMA pool planning. */
        let rq_layout = 0x0080_0000_4001_00e8u64;
        let rq_scratch = ok!(rt::Gen2Scratch::new(rq_layout));
        eqs!(rt::Gen2Scratch::NONE.levels() => 0, rq_scratch.levels() => 1);
        let rq_tables = ok!(rt::Tables::new(&uapi::drm_aurora_ray_query {
            intersection_pool: 0x10_0000_0000,
            intersection_pool_bytes: 0x4000,
            intersection_first: 1,
            intersection_count: 127,
            intersection_default_program: 0x10_0001_0040,
            intersection_default_control: 0x0000_0160_0000_0000,
            ..Default::default()
        }));
        let mut cd_rt = kbuf!(hal400::COMPUTE_CMD_BYTES);
        let cargs_rt = cmd::SksmComputeArgs {
            ray: rt::ComputeRay { tables: rq_tables, gen2: rq_scratch, auxiliary: 12, ..Default::default() },
            ..cargs
        };
        let ckpt_rt = cmd::encode_sksm_compute_m5_for(&mut cd_rt, &cargs_rt, true, 6);
        let n_rt = rd16(&cd_rt, 0x748) as usize;
        eqs!(
            ckpt_rt => 38,
            rd16(&cd_rt, 0x018) => 38,
            rd16(&cd_rt, 0x01a) => 40,
            reg_val(&cd_rt, 0x40, n_rt, 0x81e9) => Some(1),
            reg_val(&cd_rt, 0x40, n_rt, 0x81e1) => Some(1),
            reg_val(&cd_rt, 0x40, n_rt, 0x101d1)
                => Some((rq_scratch.size_word() & 0xffff_ffff_c00f_ffff) | (12u64 << 20)),
            reg_val(&cd_rt, 0x40, n_rt, 0x1a0d9) => Some(rq_scratch.stack_word() & 0xffff_fff8),
            reg_val(&cd_rt, 0x40, n_rt, 0x1a109) => Some(2),
            reg_val(&cd_rt, 0x40, n_rt, 0x107a1) => Some(rq_scratch.window_word()),
        );
        check_words!(rd64, &cd_rt; 0x1006 => rq_scratch.window_word());

        let base_res = uapi::drm_aurora_g18_compute_resources {
            version: 2, flags: 1, registers_16: 64, local_size: [32, 1, 1],
            ..Default::default()
        };
        let mut rt_plan = ok!(hal400::plan_compute_uapi(&base_res, 12, 22));
        let base_blocks = rt_plan.geometry.blocks;
        ok!(hal400::add_compute_scs_to_plan(&mut rt_plan, 0, 0, 12, 22));
        eqs!(rt_plan.geometry.blocks => base_blocks);
        ok!(hal400::add_compute_scs_to_plan(&mut rt_plan, rq_scratch.pages(), 12, 12, 22));
        checks!(
            rt_plan.geometry.blocks > base_blocks,
            rt_plan.minimum_bytes >= u64::from(rq_scratch.pages()) * 4096 * 12,
            hal400::add_compute_scs_to_plan(&mut rt_plan, rq_scratch.pages(), 0x400, 12, 22).is_err(),
            hal400::add_compute_scs_to_plan(&mut rt_plan, rq_scratch.pages(), 12, 0, 22).is_err(),
        );
        let mut scs_3840 = ok!(hal400::plan_compute_uapi(&base_res, 12, 22));
        ok!(hal400::add_compute_scs_to_plan(&mut scs_3840, 3840, 12, 12, 22));
        let mut scs_3841 = ok!(hal400::plan_compute_uapi(&base_res, 12, 22));
        eqs!(
            hal400::add_compute_scs_to_plan(&mut scs_3841, 3841, 12, 12, 22).err() => Some(EINVAL),
        );
        let mut ke = [0u8; 0x200];
        cmd::encode_sksm_kick_entry_g18(
            &mut ke, 11, 2, 2, 1, &[], 0xffff_fc20_0010_0000, 0x80_0404_0000,
            0xffff_fc20_0020_0000, 0, 5, false, false, ckpt,
        );
        check_words!(rd64, &ke; 0x130 => 0, 0x138 => 1u64 << 5, 0x180 => 1);
        eqs!((rd64(&ke, 0x150) >> 43) => 36);

        /* HAL400 deflake (+0x2c00 viewport) + TA (0x980) / 3D (0x2240) render encoders. */
        let mut deflake = wire_buf(hal400::DEFLAKE_BYTES);
        deflake[0] = 0x5a;
        checks!(
            hal400::write_deflake_viewport(&mut deflake, 256, 256, true),
            deflake[0] == 0,
            !hal400::write_deflake_viewport(&mut deflake, 20000, 256, false),
            !hal400::write_deflake_viewport(&mut deflake, 0, 256, false),
        );
        check_words!(rd32, &deflake; 0x2c00 => 0x3000, 0x2c04 => 0x8000_0007, 0x2c08 => 7);
        deflake[0] = 0xa5;
        checks!(
            hal400::write_deflake_viewport(&mut deflake, 128, 64, false),
            deflake[0] == 0xa5,
        );
        check_words!(rd32, &deflake; 0x2c04 => 0x8000_0003, 0x2c08 => 1);

        let rpkt = uapi::drm_aurora_pkt_render {
            width_px: 256, height_px: 256, layers: 1, samples: 4,
            utile_width_px: 32, utile_height_px: 16, sample_size_bytes: 8,
            vdm_ctrl_stream_base: 0x10_1000_0000, isp_scissor_base: 0x10_1000_1000,
            depth_base: 0x10_2000_0000, depth_comp_base: 0x10_2100_0000,
            stencil_base: 0x10_2200_0000, stencil_comp_base: 0x10_2300_0000,
            ..Default::default()
        };
        let (mut ta, mut fs) = (kbuf!(0x1000), kbuf!(0x3000));
        let rargs = cmd::SksmRenderArgs { num_clusters: 2, j813: true, ..render_args(&rpkt) };
        let (ta_rce, fs_rce) = cmd::encode_sksm_render_m5_for(&mut ta, &mut fs, &rargs, true);
        eqs!(
            ta_rce[0] => Some((0x060, 88)),
            fs_rce => [Some((0x0a0, 88)), Some((0x7c0, 17)), Some((0xee0, 24)), Some((0x1600, 12))],
        );
        let ta_regs = descriptor_regs(&ta, 0x60, rd16(&ta, 0x768) as usize);
        let fs_regs = descriptor_regs(&fs, 0xa0, rd32(&fs, 0x7a8) as usize);
        let load_regs = descriptor_regs(&fs, 0x1600, rd32(&fs, 0x1d08) as usize);
        let store_regs = descriptor_regs(&fs, 0x7c0, rd32(&fs, 0xec8) as usize);
        let store_mask: u64 = (1 << 19) | (1 << 6) | (1 << 18) | (1 << 8);
        let load_mask: u64 = (1 << 15) | (1 << 2) | (1 << 14);
        let msaa4_rw = hal400::MSAA4_FRAGMENT_RESOURCE_WORD;
        checks!(
            ta_regs.len() == 91, fs_regs.len() == 92,
            ta_regs.iter().any(|&(r, v)| r == 0xa5e9 && v == hal400::DEFAULT_RESOURCE_WORD),
            ta_regs.iter().any(|&(r, v)| r == 0x10121 && (v & 0x200) != 0),
            ta_regs.iter().any(|&(r, _)| r == 0x1c041),
            ta_regs.iter().any(|&(r, v)| r == 0x0a619 && v == 0),
            fs_regs.first() == Some(&(0x8139, 1)),
            fs_regs.iter().any(|&(r, v)| r == 0xa5f1 && v == msaa4_rw),
            fs_regs.iter().any(|&(r, v)| r == 0x10791 && v == 0x2000_00ff_03ef),
            fs_regs.iter().any(|&(r, v)| r == 0x160a8 && v == 0),
            fs_regs.iter().any(|&(r, v)| r == 0x160a8 && v == 0x20),
            fs_regs.iter().any(|&(r, v)| r == 0x0a621 && v == 0),
            store_regs.iter().any(|&(r, v)| r == 0x15319 && (v & store_mask) == store_mask),
            load_regs.iter().any(|&(r, v)| r == 0x15319 && (v & load_mask) == load_mask),
            load_regs.iter().any(|&(r, v)| r == 0x10039 && (v & (1 << 16)) != 0),
        );
        check_words!(rd64, &ta; 0x92e => rargs.fl_ctrl_va);
        check_words!(rd64, &fs; 0x21c8 => rargs.fl_ctrl_va, 0x1f38 => 0x4_0000);
        check_words!(rd32, &ta; 0x892 => 1);
        check_words!(rd32, &fs; 0x21f9 => 1);
        eqs!(fs[0x21fd] => 1);

        /* HAL400 MSAA partition scaling (0x10051 / +0x1f38) and 0xa5f1 resource word. */
        for (samples, uw, uh, ssz, want_ctrl, want_rw) in [
            (4u16, 32u8, 16u8, 48u16, 0x8_0000u64, msaa4_rw),
            (2u16, 32u8, 32u8, 48u16, 0x4_0000u64, msaa4_rw),
            (2u16, 32u8, 32u8, 16u16, 0x2_0000u64, msaa4_rw),
            (1u16, 32u8, 32u8, 128u16, 0u64, hal400::DEFAULT_RESOURCE_WORD),
        ] {
            let mpkt = uapi::drm_aurora_pkt_render {
                samples, utile_width_px: uw, utile_height_px: uh, sample_size_bytes: ssz, ..rpkt
            };
            let margs = cmd::SksmRenderArgs { num_clusters: 2, j813: true, ..render_args(&mpkt) };
            cmd::encode_sksm_render_m5_for(&mut ta, &mut fs, &margs, true);
            let mregs = descriptor_regs(&fs, 0xa0, rd32(&fs, 0x7a8) as usize);
            checks!(
                mregs.iter().any(|&(r, v)| r == 0x10051 && v == want_ctrl),
                mregs.iter().any(|&(r, v)| r == 0xa5f1 && v == want_rw),
            );
            check_words!(rd64, &fs; 0x1f38 => want_ctrl);
            check_words!(rd32, &fs; 0x1fb0 => u32::from(ssz));
        }
    }

    #[test]
    fn test_hal400_compute_resources() {
        let base_res = uapi::drm_aurora_g18_compute_resources {
            version: 2,
            flags: 1,
            registers_16: 128,
            scratch_bytes: 384,
            spectpr_scratch_bytes: 384,
            staging_16: 16,
            constant_registers_16: 0,
            constant_scratch_bytes: 0,
            constant_staging_16: 0,
            local_bytes: 0,
            imageblock_stride: 0,
            variable_shared_bytes: 0,
            local_size: [64, 1, 1],
            reserved: 0,
        };
        let plan = ok!(hal400::plan_compute_uapi(&base_res, 12, 22));
        checks!(
            plan.geometry.blocks >= 24,
            plan.geometry.blocks % 2 == 0,
            plan.ideal_bytes == (plan.geometry.blocks as u64) * (hal400::UMA_BLOCK_BYTES as u64),
            plan.g18.chunk_demand > hal400::COMPUTE_CHUNK_COUNTERS[1],
            plan.g18.sma_units >= 128 + 4 + 32 + 10,
            plan.resource_control()
                == (u64::from(plan.g18.register_pair[0])
                    | (u64::from(plan.g18.register_pair[1]) << 16)),
        );
        let pool_lay = ok!(queue::SksmPoolLayout::g18_with_blocks(
            false, 0x86_0000_0000, plan.geometry.blocks, 12, 22
        ));
        eqs!(ok!(plan.geometry.backing_bytes()) => pool_lay.total);

        /* Version 1 scales shared storage by 4x; version 2 uses raw byte footprints. */
        let mut sh_v1 = uapi::drm_aurora_g18_compute_resources {
            version: 1,
            registers_16: 32,
            scratch_bytes: 0,
            spectpr_scratch_bytes: 0,
            local_bytes: 8192,
            ..base_res
        };
        let p_v1 = ok!(hal400::plan_compute_uapi(&sh_v1, 12, 22));
        sh_v1.local_bytes = 8193;
        eqs!(hal400::plan_compute_uapi(&sh_v1, 12, 22).err() => Some(EINVAL));
        let sh_v2 = uapi::drm_aurora_g18_compute_resources {
            version: 2,
            local_bytes: 32768,
            ..sh_v1
        };
        let p_v2 = ok!(hal400::plan_compute_uapi(&sh_v2, 12, 22));
        eqs!(p_v1 => p_v2);

        /* Unknown local geometry requires local_size == [0; 3]. */
        let unk_ok = uapi::drm_aurora_g18_compute_resources {
            flags: 1 | 8,
            local_size: [0; 3],
            ..base_res
        };
        checks!(hal400::plan_compute_uapi(&unk_ok, 12, 22).is_ok());
        let unk_bad = uapi::drm_aurora_g18_compute_resources {
            flags: 1 | 8,
            local_size: [1, 1, 1],
            ..base_res
        };
        eqs!(hal400::plan_compute_uapi(&unk_bad, 12, 22).err() => Some(EINVAL));

        /* Constant-program scratch is planned in the HAL400 compute pool; malformed metadata is EINVAL. */
        let const_scratch = uapi::drm_aurora_g18_compute_resources {
            flags: 1 | 2 | 4,
            constant_registers_16: 16,
            constant_scratch_bytes: 64,
            constant_staging_16: 8,
            ..base_res
        };
        let p_cscratch = ok!(hal400::plan_compute_uapi(&const_scratch, 12, 22));
        checks!(
            p_cscratch.geometry.blocks >= plan.geometry.blocks,
            p_cscratch.g18.sma_units >= plan.g18.sma_units,
        );
        let const_scratch_big = uapi::drm_aurora_g18_compute_resources {
            registers_16: 32,
            scratch_bytes: 0,
            spectpr_scratch_bytes: 0,
            staging_16: 0,
            flags: 1 | 2 | 4,
            constant_registers_16: 64,
            constant_scratch_bytes: 16384,
            constant_staging_16: 16,
            ..base_res
        };
        let p_small = ok!(hal400::plan_compute_uapi(
            &uapi::drm_aurora_g18_compute_resources {
                constant_scratch_bytes: 0,
                ..const_scratch_big
            },
            12,
            22
        ));
        let p_big = ok!(hal400::plan_compute_uapi(&const_scratch_big, 12, 22));
        checks!(
            p_big.ideal_bytes > p_small.ideal_bytes,
            p_big.g18.sma_units > p_small.g18.sma_units,
            p_big.g18.register_pair[0] > p_small.g18.register_pair[0],
        );
        eqs!(uapi::DRM_AURORA_FEAT_G18_CONSTANT_SCRATCH as u64 => 1u64 << 33);
        for bad in [
            uapi::drm_aurora_g18_compute_resources { version: 0, ..base_res },
            uapi::drm_aurora_g18_compute_resources { version: 3, ..base_res },
            uapi::drm_aurora_g18_compute_resources { flags: 0, ..base_res },
            uapi::drm_aurora_g18_compute_resources { flags: 0x11, ..base_res },
            uapi::drm_aurora_g18_compute_resources { reserved: 1, ..base_res },
            uapi::drm_aurora_g18_compute_resources { registers_16: 0, ..base_res },
            uapi::drm_aurora_g18_compute_resources { registers_16: 257, ..base_res },
            uapi::drm_aurora_g18_compute_resources { imageblock_stride: 16, ..base_res },
            uapi::drm_aurora_g18_compute_resources { local_size: [32, 32, 2], ..base_res },
            uapi::drm_aurora_g18_compute_resources {
                flags: 1 | 2 | 4,
                constant_registers_16: 16,
                constant_scratch_bytes: 0xffff * 4 + 1,
                constant_staging_16: 8,
                ..base_res
            },
        ] {
            eqs!(hal400::plan_compute_uapi(&bad, 12, 22).err() => Some(EINVAL));
        }

        /* Monotonic high-water-mark union expands blocks when combined demand + SMA grows. */
        let a = hal400::ComputePoolHwm { blocks: 10, chunk_demand: 600, sma_units: 180, header: 7 };
        let b = hal400::ComputePoolHwm { blocks: 10, chunk_demand: 100, sma_units: 700, header: 7 };
        checks!(!a.covers(&b), !b.covers(&a));
        let u = ok!(a.union(b, 12));
        checks!(u.covers(&a), u.covers(&b), u.blocks >= 16, u.chunk_demand == 600, u.sma_units == 700);

        /* Packet decode: accepted on HAL400 compute, refused EOPNOTSUPP on M5 or render. */
        let g18_spec = ok!(chip::lookup_by_id(0x8152));
        let g18_lim = ring::RenderLimits::for_queue_uscs(g18_spec, 1, 12, 22);
        let m5_spec = ok!(chip::lookup_by_id(0x8142));
        let m5_lim = ring::RenderLimits::for_queue_uscs(m5_spec, 1, 10, 10);
        let hdr_sz = core::mem::size_of::<uapi::drm_aurora_pkt_hdr>();
        let comp_sz = core::mem::size_of::<uapi::drm_aurora_pkt_compute>();
        let sub_sz = core::mem::size_of::<uapi::drm_aurora_sub_hdr>();
        let res_sz = core::mem::size_of::<uapi::drm_aurora_g18_compute_resources>();
        let pkt_sz = hdr_sz + comp_sz + sub_sz + res_sz;
        let mut pkt = wire_buf(pkt_sz);
        let phdr = uapi::drm_aurora_pkt_hdr {
            type_: uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE as u16,
            flags: 0,
            size_bytes: pkt_sz as u32,
        };
        let body = uapi::drm_aurora_pkt_compute {
            cdm_ctrl_stream_base: 0x10_1000_0000,
            cdm_ctrl_stream_end: 0x10_1000_0100,
            ..Default::default()
        };
        let shdr = uapi::drm_aurora_sub_hdr {
            type_: uapi::drm_aurora_sub_type_DRM_AURORA_SUB_G18_COMPUTE_RESOURCES as u16,
            count: 1,
            size_bytes: (sub_sz + res_sz) as u32,
        };
        put_pod(&mut pkt, 0, &phdr);
        put_pod(&mut pkt, hdr_sz, &body);
        put_pod(&mut pkt, hdr_sz + comp_sz, &shdr);
        put_pod(&mut pkt, hdr_sz + comp_sz + sub_sz, &base_res);
        let dec = ok!(ring::decode_packet(&pkt, &g18_lim, None));
        checks!(dec.has_resources);
        eqs!(dec.compute_plan => plan);
        eqs!(ring::decode_packet(&pkt, &m5_lim, None).err() => Some(EOPNOTSUPP));

        /* Ray-query scratch beside the resources: refused unless the parameter allows it, and the
         * feature bit follows the same condition. No other chip gets it from the parameter. */
        let rq_sz = rt::RAY_QUERY_SIZE;
        let ray_pkt = |layout: u64| {
            let mut p = wire_buf(pkt_sz + sub_sz + rq_sz);
            p[..pkt_sz].copy_from_slice(&pkt);
            put_pod(&mut p, 0, &uapi::drm_aurora_pkt_hdr {
                size_bytes: (pkt_sz + sub_sz + rq_sz) as u32, ..phdr
            });
            put_pod(&mut p, pkt_sz, &uapi::drm_aurora_sub_hdr {
                type_: uapi::drm_aurora_sub_type_DRM_AURORA_SUB_RAY_QUERY as u16,
                count: 1,
                size_bytes: (sub_sz + rq_sz) as u32,
            });
            put_pod(&mut p, pkt_sz + sub_sz, &mesa_ray_query(layout, 0x10_0040_0000));
            p
        };
        let rays = ray_pkt(0x0080_0000_4001_00e8);
        checks!(!g18_lim.g18_ray_query);
        eqs!(ring::decode_packet(&rays, &g18_lim, None).err() => Some(EINVAL));
        let mut dev_lim = ring::RenderLimits::for_queue_uscs(g18_spec, 1, 12, 22);
        dev_lim.g18_ray_query = ring::g18_ray_query(g18_spec, true);
        let dec = ok!(ring::decode_packet(&rays, &dev_lim, None));
        checks!(dec.compute_ray.gen2.enabled(), dec.compute_plan != plan);
        for s in chip::CHIPS.iter() {
            eqs!(ring::g18_ray_query(s, false) => false,
                 ring::g18_ray_query(s, true) => s.is_hal400());
        }

        /* HAL400 compute descriptor encodes 0xa5e1 and 0x10241 from planned words. */
        let mut cd = kbuf!(hal400::COMPUTE_CMD_BYTES);
        let cargs = cmd::SksmComputeArgs {
            num_clusters: 2,
            kick_count: 1,
            j813: true,
            free_list_slot: 7,
            g18_resource_word: plan.resource_control(),
            g18_sma_units: u64::from(plan.g18.sma_units),
            ..compute_args()
        };
        let _ = cmd::encode_sksm_compute_m5_for(&mut cd, &cargs, true, 6);
        let n_main = rd16(&cd, 0x748) as usize;
        let reg_val = |reg: u32| {
            (0..n_main)
                .map(|i| 0x40 + i * 12)
                .find(|&o| rd32(&cd, o) == reg)
                .map(|o| rd64(&cd, o + 4))
        };
        eqs!(
            reg_val(0xa5e1) => Some(plan.resource_control()),
            reg_val(0x10241) => Some(7u64 | (u64::from(plan.g18.sma_units) << 16)),
        );
    }

    #[test]
    fn test_hal400_graphics_scratch() {
        let rpkt = uapi::drm_aurora_pkt_render {
            width_px: 256,
            height_px: 256,
            layers: 1,
            samples: 1,
            utile_width_px: 32,
            utile_height_px: 32,
            sample_size_bytes: 8,
            vdm_ctrl_stream_base: 0x10_1000_0000,
            isp_scissor_base: 0x10_1000_1000,
            ..Default::default()
        };
        let base_res = uapi::drm_aurora_g18_render_resources {
            version: 1,
            flags: 3,
            vertex_registers_16: 48,
            vertex_scratch_bytes: 0,
            vertex_staging_16: 8,
            fragment_registers_16: 96,
            fragment_scratch_bytes: 256,
            fragment_staging_16: 16,
            tile_registers_16: [16, 16, 0, 0],
            tile_staging_16: [4, 4, 0, 0],
            reserved: [0; 4],
        };
        let default_bytes =
            (hal400::DEFAULT_RENDER_BLOCKS as u64) * (hal400::UMA_BLOCK_BYTES as u64);
        let plan = ok!(hal400::plan_render_scratch_uapi(&base_res, &rpkt, 12));
        checks!(
            plan.stages[0].resource_flags != 0,
            plan.stages[1].resource_flags != 0,
            plan.stages[1].resource_flags != hal400::DEFAULT_RESOURCE_WORD,
            plan.ideal_bytes >= default_bytes,
            plan.ideal_bytes <= hal400::UMA_MAX_BYTES,
            plan.minimum_bytes <= plan.ideal_bytes,
            plan.g18.chunk_demand >= hal400::RENDER_CHUNK_COUNTERS[1],
        );

        /* Larger fragment scratch scales the planned render pool dynamically in ideal mode. */
        let heavy = uapi::drm_aurora_g18_render_resources {
            fragment_registers_16: 128,
            fragment_scratch_bytes: 1024,
            ..base_res
        };
        let heavy_plan = ok!(hal400::plan_render_scratch_uapi(&heavy, &rpkt, 12));
        checks!(
            heavy_plan.stages[1].resource_flags != 0,
            heavy_plan.ideal_bytes > plan.ideal_bytes,
            heavy_plan.ideal_bytes <= hal400::UMA_MAX_BYTES,
            heavy_plan.g18.chunk_demand > plan.g18.chunk_demand,
        );

        /* Multi-MRT single-sample tiles up to 128 KiB and multi-layer renders. */
        for ssz in [16u16, 32, 64, 128] {
            let mrt_pkt = uapi::drm_aurora_pkt_render { sample_size_bytes: ssz, ..rpkt };
            let mrt_plan = ok!(hal400::plan_render_scratch_uapi(&base_res, &mrt_pkt, 12));
            checks!(
                mrt_plan.stages[0].resource_flags != 0,
                mrt_plan.stages[1].resource_flags != 0,
                mrt_plan.ideal_bytes >= default_bytes,
                mrt_plan.ideal_bytes <= hal400::UMA_MAX_BYTES,
            );
        }
        let max_mrt_pkt = uapi::drm_aurora_pkt_render { sample_size_bytes: 128, ..rpkt };
        let heavy_mrt = uapi::drm_aurora_g18_render_resources {
            fragment_registers_16: 128,
            fragment_scratch_bytes: 4096,
            ..base_res
        };
        let heavy_mrt_plan = ok!(hal400::plan_render_scratch_uapi(&heavy_mrt, &max_mrt_pkt, 12));
        checks!(
            heavy_mrt_plan.stages[1].resource_flags != 0,
            heavy_mrt_plan.ideal_bytes > heavy_plan.ideal_bytes,
            heavy_mrt_plan.ideal_bytes <= hal400::UMA_MAX_BYTES,
        );

        /* Layered renders (layers >= 1) and 2x/4x MSAA with 32x16 / 16x16 utiles. */
        let layered_pkt = uapi::drm_aurora_pkt_render { layers: 4, ..rpkt };
        let layered_plan = ok!(hal400::plan_render_scratch_uapi(&base_res, &layered_pkt, 12));
        eqs!(layered_plan => plan);

        let msaa_min_first = hal400::MSAA4_FRAGMENT_RESOURCE_WORD & 0xffff;
        let msaa_min_hdr = hal400::MSAA4_FRAGMENT_RESOURCE_WORD >> 16;
        for (samples, uw, uh, ssz) in [
            (2u16, 32u8, 32u8, 8u16),
            (2, 32, 32, 48),
            (2, 32, 16, 16),
            (4, 32, 16, 8),
            (4, 32, 16, 16),
            (4, 32, 16, 48),
            (4, 16, 16, 8),
            (4, 16, 16, 48),
        ] {
            let msaa_pkt = uapi::drm_aurora_pkt_render {
                samples,
                utile_width_px: uw,
                utile_height_px: uh,
                sample_size_bytes: ssz,
                ..rpkt
            };
            let msaa_plan = ok!(hal400::plan_render_scratch_uapi(&base_res, &msaa_pkt, 12));
            let fs_rw = msaa_plan.stages[1].resource_flags;
            checks!(
                msaa_plan.stages[0].resource_flags != 0,
                (fs_rw & 0xffff) >= msaa_min_first,
                (fs_rw >> 16) >= msaa_min_hdr,
                msaa_plan.ideal_bytes >= default_bytes,
                msaa_plan.ideal_bytes <= hal400::UMA_MAX_BYTES,
            );
        }

        /* Negative envelope boundary checks are refused EINVAL. */
        for bad_pkt in [
            uapi::drm_aurora_pkt_render { samples: 0, ..rpkt },
            uapi::drm_aurora_pkt_render { samples: 3, ..rpkt },
            uapi::drm_aurora_pkt_render { samples: 8, ..rpkt },
            uapi::drm_aurora_pkt_render { layers: 0, ..rpkt },
            uapi::drm_aurora_pkt_render { utile_width_px: 16, utile_height_px: 32, ..rpkt },
            uapi::drm_aurora_pkt_render { utile_width_px: 8, utile_height_px: 8, ..rpkt },
            uapi::drm_aurora_pkt_render { utile_width_px: 64, utile_height_px: 32, ..rpkt },
            uapi::drm_aurora_pkt_render { sample_size_bytes: 0, ..rpkt },
            /* 1x > 128 KiB (32 * 32 * 1 * 136 = 139264). */
            uapi::drm_aurora_pkt_render { sample_size_bytes: 136, ..rpkt },
            /* 4x MSAA > 96 KiB (32 * 16 * 4 * 52 = 106496). */
            uapi::drm_aurora_pkt_render {
                samples: 4,
                utile_width_px: 32,
                utile_height_px: 16,
                sample_size_bytes: 52,
                ..rpkt
            },
            /* 2x MSAA > 96 KiB (32 * 32 * 2 * 52 = 106496). */
            uapi::drm_aurora_pkt_render { samples: 2, sample_size_bytes: 52, ..rpkt },
        ] {
            eqs!(hal400::plan_render_scratch_uapi(&base_res, &bad_pkt, 12).err() => Some(EINVAL));
        }

        /* Malformed metadata or zero scratch on both stages is refused EINVAL. */
        for bad in [
            uapi::drm_aurora_g18_render_resources { version: 2, ..base_res },
            uapi::drm_aurora_g18_render_resources { flags: 1, ..base_res },
            uapi::drm_aurora_g18_render_resources { reserved: [1, 0, 0, 0], ..base_res },
            uapi::drm_aurora_g18_render_resources { fragment_scratch_bytes: 0, ..base_res },
            uapi::drm_aurora_g18_render_resources { fragment_scratch_bytes: 8, ..base_res },
            uapi::drm_aurora_g18_render_resources { vertex_registers_16: 0, ..base_res },
            uapi::drm_aurora_g18_render_resources { tile_staging_16: [0, 0, 4, 0], ..base_res },
        ] {
            eqs!(hal400::plan_render_scratch_uapi(&bad, &rpkt, 12).err() => Some(EINVAL));
        }

        eqs!(
            u64::from(uapi::drm_aurora_feat_compat_flags_DRM_AURORA_FEAT_G18_GRAPHICS_SCRATCH_WIDE)
                => 1u64 << 31
        );

        /* Packet decode: accepted on HAL400 render, refused EOPNOTSUPP on M5. */
        let g18_spec = ok!(chip::lookup_by_id(0x8152));
        let g18_lim = ring::RenderLimits::for_queue_uscs(g18_spec, 1, 12, 22);
        let m5_spec = ok!(chip::lookup_by_id(0x8142));
        let m5_lim = ring::RenderLimits::for_queue_uscs(m5_spec, 1, 10, 10);
        let hdr_sz = core::mem::size_of::<uapi::drm_aurora_pkt_hdr>();
        let rend_sz = core::mem::size_of::<uapi::drm_aurora_pkt_render>();
        let sub_sz = core::mem::size_of::<uapi::drm_aurora_sub_hdr>();
        let res_sz = core::mem::size_of::<uapi::drm_aurora_g18_render_resources>();
        let pkt_sz = hdr_sz + rend_sz + sub_sz + res_sz;
        let mut pkt = wire_buf(pkt_sz);
        put_pod(
            &mut pkt,
            0,
            &uapi::drm_aurora_pkt_hdr {
                type_: uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER as u16,
                flags: 0,
                size_bytes: pkt_sz as u32,
            },
        );
        put_pod(&mut pkt, hdr_sz, &rpkt);
        put_pod(
            &mut pkt,
            hdr_sz + rend_sz,
            &uapi::drm_aurora_sub_hdr {
                type_: uapi::drm_aurora_sub_type_DRM_AURORA_SUB_G18_RENDER_RESOURCES as u16,
                count: 1,
                size_bytes: (sub_sz + res_sz) as u32,
            },
        );
        put_pod(&mut pkt, hdr_sz + rend_sz + sub_sz, &base_res);
        let dec = ok!(ring::decode_packet(&pkt, &g18_lim, None));
        checks!(dec.has_resources);
        eqs!(dec.render_plan => plan);
        eqs!(ring::decode_packet(&pkt, &m5_lim, None).err() => Some(EOPNOTSUPP));

        /* HAL400 TA/3D encoder programs 0xa5e9 and 0xa5f1 from planned words. */
        let (mut ta, mut fs) = (kbuf!(0x1000), kbuf!(0x3000));
        let rargs = cmd::SksmRenderArgs {
            num_clusters: 2,
            j813: true,
            stages: plan.stages,
            g18_has_resources: true,
            g18_usc_required: plan.g18_usc_required(),
            ..render_args(&rpkt)
        };
        let _ = cmd::encode_sksm_render_m5_for(&mut ta, &mut fs, &rargs, true);
        let ta_regs = descriptor_regs(&ta, 0x60, rd16(&ta, 0x768) as usize);
        let fs_regs = descriptor_regs(&fs, 0xa0, rd32(&fs, 0x7a8) as usize);
        checks!(
            ta_regs.iter().any(|&(r, v)| r == 0xa5e9 && v == plan.stages[0].resource_flags),
            fs_regs.iter().any(|&(r, v)| r == 0xa5f1 && v == plan.stages[1].resource_flags),
        );
        eqs!(
            rd64(&ta, 0x91e) => plan.g18_usc_required()[0],
            rd64(&fs, 0x21b8) => plan.g18_usc_required()[1],
        );

        /* MSAA4 + g18_has_resources programs 0xa5f1 from planned stage word (with MSAA floor). */
        let msaa4_pkt = uapi::drm_aurora_pkt_render {
            samples: 4,
            utile_width_px: 32,
            utile_height_px: 16,
            sample_size_bytes: 48,
            ..rpkt
        };
        let msaa4_plan = ok!(hal400::plan_render_scratch_uapi(&base_res, &msaa4_pkt, 12));
        let margs = cmd::SksmRenderArgs {
            num_clusters: 2,
            j813: true,
            stages: msaa4_plan.stages,
            g18_has_resources: true,
            g18_usc_required: msaa4_plan.g18_usc_required(),
            ..render_args(&msaa4_pkt)
        };
        let _ = cmd::encode_sksm_render_m5_for(&mut ta, &mut fs, &margs, true);
        let mfs_regs = descriptor_regs(&fs, 0xa0, rd32(&fs, 0x7a8) as usize);
        checks!(
            mfs_regs.iter().any(|&(r, v)| r == 0xa5f1 && v == msaa4_plan.stages[1].resource_flags),
            mfs_regs.iter().any(|&(r, v)| r == 0x10051 && v == 0x8_0000),
        );
    }

    #[test]
    fn test_hal400_render_pool_dynamic_sizing() {
        let rpkt = uapi::drm_aurora_pkt_render {
            width_px: 1280,
            height_px: 720,
            layers: 1,
            samples: 1,
            utile_width_px: 32,
            utile_height_px: 32,
            sample_size_bytes: 8,
            vdm_ctrl_stream_base: 0x10_1000_0000,
            isp_scissor_base: 0x10_1000_1000,
            ..Default::default()
        };
        let small = uapi::drm_aurora_g18_render_resources {
            version: 1,
            flags: 3,
            vertex_registers_16: 32,
            vertex_scratch_bytes: 16,
            vertex_staging_16: 4,
            fragment_registers_16: 32,
            fragment_scratch_bytes: 0,
            fragment_staging_16: 4,
            tile_registers_16: [0; 4],
            tile_staging_16: [0; 4],
            reserved: [0; 4],
        };
        let default_bytes =
            (hal400::DEFAULT_RENDER_BLOCKS as u64) * (hal400::UMA_BLOCK_BYTES as u64);
        let small_pkt = uapi::drm_aurora_pkt_render { sample_size_bytes: 4, ..rpkt };
        let small_plan = ok!(hal400::plan_render_scratch_uapi(&small, &small_pkt, 12));
        checks!(
            small_plan.ideal_bytes == default_bytes,
            small_plan.g18.chunk_demand >= hal400::RENDER_CHUNK_COUNTERS[1],
        );

        let heavy = uapi::drm_aurora_g18_render_resources {
            version: 1,
            flags: 3,
            vertex_registers_16: 48,
            vertex_scratch_bytes: 0,
            vertex_staging_16: 8,
            fragment_registers_16: 128,
            fragment_scratch_bytes: 1024,
            fragment_staging_16: 16,
            tile_registers_16: [16, 16, 0, 0],
            tile_staging_16: [4, 4, 0, 0],
            reserved: [0; 4],
        };
        let heavy_plan = ok!(hal400::plan_render_scratch_uapi(&heavy, &rpkt, 12));
        let heavy_req = heavy_plan.g18_usc_required();
        checks!(
            heavy_plan.ideal_bytes > default_bytes,
            heavy_plan.ideal_bytes <= hal400::UMA_MAX_BYTES,
            heavy_plan.g18.chunk_demand > hal400::RENDER_CHUNK_COUNTERS[1],
            heavy_req[0] >= hal400::RENDER_USC_REQUIRED[0],
            heavy_req[1] > hal400::RENDER_USC_REQUIRED[1],
        );

        /* Huge scratch where ideal overflows 2 GiB falls back to native minimum dynamically. */
        let huge = uapi::drm_aurora_g18_render_resources {
            fragment_scratch_bytes: 65536,
            ..heavy
        };
        let huge_plan = ok!(hal400::plan_render_scratch_uapi(&huge, &rpkt, 12));
        checks!(
            huge_plan.ideal_bytes > default_bytes,
            huge_plan.ideal_bytes <= hal400::UMA_MAX_BYTES,
            huge_plan.minimum_bytes <= huge_plan.ideal_bytes,
            huge_plan.g18.chunk_demand > hal400::RENDER_CHUNK_COUNTERS[1],
        );

        let max_scratch = uapi::drm_aurora_g18_render_resources {
            fragment_scratch_bytes: 0x3fff * 16,
            ..heavy
        };
        let max_plan = ok!(hal400::plan_render_scratch_uapi(&max_scratch, &rpkt, 12));
        checks!(
            max_plan.ideal_bytes > default_bytes,
            max_plan.ideal_bytes <= hal400::UMA_MAX_BYTES,
            max_plan.minimum_bytes <= max_plan.ideal_bytes,
        );
        /* Exceeding UMA_MAX_BYTES even in minimum mode (both stages max scratch, 128 USCs). */
        let both_max_scratch = uapi::drm_aurora_g18_render_resources {
            vertex_scratch_bytes: 0x3fff * 16,
            ..max_scratch
        };
        eqs!(hal400::plan_render_scratch_uapi(&both_max_scratch, &rpkt, 128).err() => Some(ENOSPC));

        /* PoolGeometry::g18_render & SksmPoolLayout::with_g18_render_chunks carry blocks+chunks. */
        let blocks = (heavy_plan.ideal_bytes / (hal400::UMA_BLOCK_BYTES as u64)) as usize;
        let geom = ok!(resources::PoolGeometry::g18_render(
            blocks, heavy_plan.g18.chunk_demand, 12, 22,
        ));
        eqs!(geom.blocks => blocks, geom.g18_chunks => heavy_plan.g18.chunk_demand);
        let floored = ok!(resources::PoolGeometry::g18_render(24, 100, 12, 22));
        eqs!(floored.g18_chunks => hal400::RENDER_CHUNK_COUNTERS[1]);
        let pool_gva = 0x82_0000_0000u64;
        let lay = ok!(queue::SksmPoolLayout::g18_with_blocks(
            true, pool_gva, blocks, 12, 22,
        ))
        .with_g18_render_chunks(heavy_plan.g18.chunk_demand);
        eqs!(lay.blocks => blocks);
        let ctrl = hal400::encode_pool_ctrl(&hal400::PoolCtrl {
            stats_id: 1,
            grow_eng: 2,
            prio: 2,
            dir_gva: pool_gva,
            dir_stride: 0x15_8000,
            chunks: [0, heavy_plan.g18.chunk_demand],
            list_gva: pool_gva + 0x1d9_4000,
            blocks: lay.blocks as u32,
            units_64k: 16,
            sma_mode: 0,
            preempt_gva: 0xffff_fc20_0031_0000,
            preempt_val: 0,
            is_compute: false,
            policy: hal400::DEFAULT_POOL_POLICY,
        });
        check_words!(rd32, &ctrl;
            0x44 => heavy_plan.g18.chunk_demand,
            0x54 => blocks as u32,
            0x98 => 0,
            0x9c => hal400::DEFAULT_POOL_POLICY,
        );

        /* Unplanned render preserves default RENDER_USC_REQUIRED; planned uses dynamic budget. */
        let (mut ta, mut fs) = (kbuf!(0x1000), kbuf!(0x3000));
        let def_args = cmd::SksmRenderArgs { num_clusters: 2, j813: true, ..render_args(&rpkt) };
        let _ = cmd::encode_sksm_render_m5_for(&mut ta, &mut fs, &def_args, true);
        eqs!(
            rd64(&ta, 0x91e) => hal400::RENDER_USC_REQUIRED[0],
            rd64(&fs, 0x21b8) => hal400::RENDER_USC_REQUIRED[1],
        );
        let dyn_args = cmd::SksmRenderArgs {
            num_clusters: 2,
            j813: true,
            stages: heavy_plan.stages,
            g18_has_resources: true,
            g18_usc_required: heavy_req,
            ..render_args(&rpkt)
        };
        let _ = cmd::encode_sksm_render_m5_for(&mut ta, &mut fs, &dyn_args, true);
        eqs!(rd64(&ta, 0x91e) => heavy_req[0], rd64(&fs, 0x21b8) => heavy_req[1]);
    }

    #[test]
    fn test_hal400_compute_pool_scrub_rebuilds_uma_block_list() {
        for (uscs, dir_lanes, qid, want_list_off) in [
            (12u32, 22u32, 34u32, 0x1d9_4000usize),
            (20, 26, 35, 0x152_4000),
            (12, 12, 34, 0x102_4000),
        ] {
            let plan = ok!(hal400::UmaPlan::for_topology(uscs, dir_lanes));
            eqs!(plan.block_list_off => want_list_off);
            let lay = ok!(queue::SksmComputeLayout::new_for_spec(
                true, false, true, 2, uscs, dir_lanes, qid,
            ));
            let pool = lay.pool();
            let (pool_gva, pool_bytes) = lay.range(queue::CompObj::Pool);
            eqs!(
                pool.table_bytes => plan.table_bytes,
                pool.blocks => hal400::DEFAULT_COMPUTE_BLOCKS,
                pool.blk_bytes => hal400::UMA_BLOCK_BYTES,
                pool_bytes => pool.total as u64,
            );
            let mem = ok!(kernel::sync::Arc::new(
                ok!(shim::PinnedPages::new_mapped(core::ptr::null_mut(), pool.total)),
                GFP_KERNEL,
            ));
            checks!(pool.seed_tables(&mem).is_ok());

            let p = ok!(mem.cpu());
            // SAFETY: `mem` is mapped whole at `p` for `pool.total` bytes while alive.
            let rd_u32 = |off: usize| unsafe {
                u32::from_le(core::ptr::read_volatile(p.add(off).cast::<u32>()))
            };
            // SAFETY: `mem` is mapped whole at `p` for `pool.total` bytes while alive.
            let rd_u64 = |off: usize| unsafe {
                u64::from_le(core::ptr::read_volatile(p.add(off).cast::<u64>()))
            };

            /* Dirty directory, M5-layout table offsets, UMA block list, and block data. */
            let dirty = [0x5au8; 64];
            for off in [
                0,
                plan.dir_gpu_off as usize,
                0x20_0000,
                0x80_0000,
                want_list_off,
                plan.table_bytes,
                pool.total - 64,
            ] {
                checks!(mem.write(off, &dirty).is_ok());
            }

            let mut scrub = queue::BulkScrub::default();
            scrub.mapped();
            checks!(!scrub.usable(), scrub.pending());
            let job = ok!(queue::BulkScrubJob::begin_compute(&mut scrub, mem.clone(), &lay));
            checks!(!scrub.usable(), !scrub.pending(), job.run().is_ok());
            scrub.finish(job.gen(), true);
            checks!(scrub.usable());

            /* Directory and M5 freelist offsets must remain zeroed (no M5 table rebuilt). */
            for off in [
                0,
                8,
                plan.dir_gpu_off as usize,
                0x20_0000,
                0x20_0040,
                0x80_0000,
                0x80_0040,
                plan.dir_bytes as usize,
                plan.table_bytes,
                pool.total - 8,
            ] {
                eqs!(rd_u64(off) => 0);
            }

            /* Rebuilt HAL400 UMA block list at `block_list_off` must match every seeded slot. */
            let blocks_gva = pool_gva + plan.table_bytes as u64;
            for blk in 0..pool.blocks {
                let va = blocks_gva + (blk as u64) * (hal400::UMA_BLOCK_BYTES as u64);
                let want = ok!(hal400::encode_uma_block_slot(va, 0));
                eqs!(rd_u32(want_list_off + blk * 4) => want);
            }
            eqs!(rd_u32(want_list_off + pool.blocks * 4) => 0);
        }

        /* Non-HAL400 M5 compute layout still rebuilds its M5 tables via the same scrub path. */
        let m5_lay = ok!(queue::SksmComputeLayout::new_for_spec(true, false, false, 2, 20, 20, 34));
        let m5_pool = m5_lay.pool();
        let m5_mem = ok!(kernel::sync::Arc::new(
            ok!(shim::PinnedPages::new_mapped(core::ptr::null_mut(), m5_pool.total)),
            GFP_KERNEL,
        ));
        let mut scrub = queue::BulkScrub::default();
        scrub.mapped();
        let job = ok!(queue::BulkScrubJob::begin_compute(&mut scrub, m5_mem.clone(), &m5_lay));
        checks!(job.run().is_ok());
        scrub.finish(job.gen(), true);
        checks!(scrub.usable());
        let p = ok!(m5_mem.cpu());
        // SAFETY: `m5_mem` is mapped whole at `p` for `m5_pool.total` bytes while alive.
        let rd_u64 = |off: usize| unsafe {
            u64::from_le(core::ptr::read_volatile(p.add(off).cast::<u64>()))
        };
        for (off, len) in m5_pool.table_spans() {
            if len >= 8 {
                eqs!(rd_u64(off) => m5_pool.table_qword(off / 8));
            }
        }
    }
}
