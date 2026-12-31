// SPDX-License-Identifier: GPL-2.0-only

//! KUnit tests: UAT page tables, VM bindings, ASIDs, GEM, userptr, and reclaim.

#[kernel::macros::kunit_tests(aurora_gpu_vm_uat)]
mod suite {
    use super::super::helpers::*;
    use crate::*;
    use fw::CachedFamily;
    use kernel::init::InPlaceInit;
    use kernel::prelude::*;
    use kernel::uapi;

    const VM_RO: u32 = uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_READ;

    const VM_RW: u32 = VM_RO | uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_WRITE;

    const VM_CA: u32 = uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_CACHED;

    fn xorshift64(seed: &mut u64, n: u64) -> u64 {
        *seed ^= *seed << 13;
        *seed ^= *seed >> 7;
        *seed ^= *seed << 17;
        *seed % n
    }

    fn free_pt(pt: &mut uat::PgTable) {
        uat::PgTable::free_pt_pages(core::ptr::null_mut(), pt.take_freed_pt());
    }

    #[test]
    fn test_render_qrec_ptes() {
        let g17p = ok!(chip::lookup_by_id(0x8140));
        eqs!(chip::PAGE_SIZE => 0x4000, fw::SKSM_RENDER_QUEUE_SIZE => 7 * chip::PAGE_SIZE);
        let (base, pages): (u64, [u64; 7]) =
            (0x1_0000_0000, core::array::from_fn(|i| 0x4000_0000 + i as u64 * 0x4000));
        let m5 = chip::CHIPS.iter().filter(|s| s.is_m5_family());
        for spec in Iterator::chain(core::iter::once(g17p), m5) {
            let mut pt = ok!(uat::PgTable::new(core::ptr::null_mut()));
            ok!(pt.map_fw_pages_with(base, &pages, |i| fw::render_queue_pte(spec, i)));
            for (i, phys) in pages.into_iter().enumerate() {
                let pte = if spec.chip_id == 0x8140 && !spec.is_m5_family() && i < 2 {
                    uat::PTE_FW_CACHED_RW
                } else { uat::PTE_FW_SHARED_RW };
                eqs!(pt.lookup(base + i as u64 * 0x4000) => uat::encode_fw_pte(phys, pte));
            }
        }
    }

    #[test]
    fn test_gem_export_refuses_vm_private() {
        let priv_f = uapi::drm_aurora_gem_flags_DRM_AURORA_GEM_VM_PRIVATE;
        let wb = uapi::drm_aurora_gem_flags_DRM_AURORA_GEM_WRITEBACK;
        checks!(gem::user_bo_exportable(0), gem::user_bo_exportable(wb),
            !gem::user_bo_exportable(priv_f), !gem::user_bo_exportable(priv_f | wb));
    }

    #[test]
    fn test_sksm_ring_ptes() {
        let (single, g17p) = (ok!(chip::lookup_by_id(0x6040)), ok!(chip::lookup_by_id(0x8140)));
        eqs!(fw::sksm_ring_ptes(single) => (uat::PTE_FW_SHARED_RW, uat::PTE_GPU_FW_SHARED_RW),
            fw::sksm_work_ring_pte(single) => uat::PTE_FW_SHARED_RW,
            fw::render_queue_pte(single, 0) => uat::PTE_FW_SHARED_RW,
            fw::sksm_ring_ptes(g17p) => (uat::PTE_FW_CACHED_RW, uat::PTE_FW_CACHED_RW),
            fw::sksm_work_ring_pte(g17p) => uat::PTE_FW_CACHED_RW);
        for spec in chip::CHIPS.iter().filter(|s| s.is_m5_family()) {
            eqs!(fw::sksm_ring_ptes(spec) => (uat::PTE_FW_CACHED_RW, uat::PTE_GPU_FW_SHARED_RW),
                fw::sksm_work_ring_pte(spec) => uat::PTE_FW_SHARED_RW);
        }
    }

    #[test]
    fn test_m5_sksm_split_bundle_rings() {
        use core::ptr::null_mut as nul;
        let spec = ok!(chip::select_t6050(0x0b04_1100, 0x0011_040a));
        let topo = chip::Topology::discover(spec, nul(), 0, false);
        let opp = chip::OppTable::load(nul(), false, 720);
        let mk = |v: &mut KVVec<u8>, gpu_va: u64| initdata::FwBuf {
            cpu: v.as_mut_ptr(), pages_ptr: core::ptr::null(), nr_pages: 0, gpu_va, size: v.len(),
        };
        let empty = initdata::FwBuf::empty;
        let va = |gpu_va| initdata::FwBuf { gpu_va, ..empty() };
        let (bva, rva, pva) = (
            0xffff_fc20_0013_4000u64, 0xffff_fc20_0018_0000u64, 0xffff_fc20_0020_0000u64,
        );
        let (mut root, mut reg_a, mut bundle, mut rings, mut priv_c, mut policy) = (
            wire_buf(0xc000), wire_buf(0x4000), wire_buf(0x34000),
            wire_buf(initdata::SKSM_RINGS_SIZE), wire_buf(0x180000), wire_buf(0x4000),
        );
        let rings_base = rings.as_mut_ptr();
        let mut data = initdata::InitData {
            profile: &abi::PROFILE_HAL300_27_2, root: mk(&mut root, 0xffff_fc20_0010_8000),
            region_a: mk(&mut reg_a, 0xffff_fc20_0011_0000), fwctl: va(0xffff_fc20_0011_8000),
            log_buf: empty(), bundle: mk(&mut bundle, bva), sksm_rings: mk(&mut rings, rva),
            priv_cluster: mk(&mut priv_c, pva), hwdata_b: empty(),
            policy: mk(&mut policy, 0xffff_fc20_0012_0000), qos: va(0xffff_fc20_0051_0000),
            zero_page: va(0xffff_fc20_0052_0000), pb_desc: empty(), page_pool_desc: empty(),
            comp_ring0: va(0xffff_fc20_0060_0000), comp_ring1: empty(),
            lower_uma: va(0xffff_fc20_0050_0000), lower_param: empty(),
            pri_ctrl_state: nul(), sec_ctrl_state: nul(), pri_devctl_ring: nul(),
            sec_devctl_ring: nul(), event_state: nul(), event_ring: nul(),
            sec_event_state: nul(), sec_event_ring: nul(), work_states: [nul(); 12],
            work_rings: [nul(); 12], ready_ctrl_word: nul(), pri_devctl_prod: 0,
        };
        initdata::populate_sksm_bundle(spec, &topo, None, &opp, &mut data);
        let (pri_mc, sec_mc) = (0x2a400usize, 0x2e8c0usize);
        // MainConfigs, HwData, Views, Report, and Policy remain inside cached `bundle`.
        check_words!(rd64, &root; 0x18 => bva + pri_mc as u64, 0x8018 => bva + sec_mc as u64);
        check_words!(rd64, &bundle;
            pri_mc => bva, pri_mc + 0x008 => bva + 0x18340,
            pri_mc + 0x254 => bva + 0x2880, pri_mc + 0x254 + 4 * 8 => bva + 0x17b40,
            sec_mc => bva, sec_mc + 0x481 => bva + 0x5380,
            pri_mc + 0x20 + 12 * 32 + 24 => rva + initdata::SKSM_PRI_DEVCTL_RING_OFF as u64,
            sec_mc + 0x20 + 12 * 32 + 24 => rva + initdata::SKSM_SEC_DEVCTL_RING_OFF as u64,
        );
        // Boot DevCtl records land in `sksm_rings`, not `bundle`.
        check_words!(rd32, &rings;
            initdata::SKSM_PRI_DEVCTL_RING_OFF => abi::DEVCTL_M5_OPEN_PRI,
            initdata::SKSM_SEC_DEVCTL_RING_OFF => abi::DEVCTL_SKSM_OPEN_SEC,
        );
        check_words!(rd32, &bundle; pri_mc + 0x4c0 => 0, sec_mc + 0x4c0 => 0);
        // All 12 work rings point into `sksm_rings`, 128 B aligned and non-overlapping.
        for ch in 0..12usize {
            let off = ch * initdata::SKSM_WORK_RING_STRIDE;
            eqs!(rd64(&bundle, pri_mc + 0x20 + ch * 32 + 24) => rva + off as u64);
            // SAFETY: `off < SKSM_RINGS_SIZE == rings.len()`.
            checks!(data.work_rings[ch].cast::<u8>() == unsafe { rings_base.add(off) });
        }
        // SAFETY: offsets are inside `rings`.
        checks!(
            data.pri_devctl_ring.cast::<u8>()
                == unsafe { rings_base.add(initdata::SKSM_PRI_DEVCTL_RING_OFF) },
            data.sec_devctl_ring.cast::<u8>()
                == unsafe { rings_base.add(initdata::SKSM_SEC_DEVCTL_RING_OFF) },
        );
    }

    #[test]
    fn test_uat_pte_encoding_and_slc() {
        let rw = uat::encode_user_pte(0x4000_0000, VM_RW | VM_CA);
        let ro = uat::encode_user_pte(0x4000_0000, VM_RO | VM_CA);
        let uc = uat::encode_user_pte(0x4000_0000, VM_RO);
        eqs!((rw >> 2) & 7 => 0, (uc >> 2) & 7 => 2,
            ro & (1u64 << 54) => 0, ro & (1u64 << 53) => 0);
        checks!(rw & (1u64 << 54) != 0);
    }

    #[test]
    fn test_vm_bind_break_before_make() {
        let mut pt = ok!(uat::PgTable::new(core::ptr::null_mut()));
        let mut brk = vm::BindBreaks::default();
        let (pg, va) = (0x4000, 0x200_0000 - 0x4000);
        ok!(pt.prepare(va, 3 * pg));
        let run_one = |brk: &mut vm::BindBreaks, pt: &mut uat::PgTable, va, sz, unmap| {
            let mut make = vm::TlbiSpans::new();
            let mut flush = false;
            brk.break_op(pt, va, sz, unmap, &mut make, &mut flush);
            brk.finish_break_run(&mut make, flush);
            make
        };
        checks!(run_one(&mut brk, &mut pt, va, 3 * pg, false).is_empty());
        pt.write_user(va, 3 * pg, VM_RO, |_| 0x4000_0000);
        let make = run_one(&mut brk, &mut pt, va, 2 * pg, false);
        eqs!(make.as_slice() => &[(va, va + 2 * pg)],
            pt.lookup(va) => 0, pt.lookup(va + pg) => 0);
        checks!(pt.lookup(va + 2 * pg) != 0);
        pt.write_user(va, 2 * pg, VM_RO, |_| 0x5000_0000);
        eqs!(pt.lookup(va) & uat::PTE_ADDR_MASK => 0x5000_0000);
        checks!(run_one(&mut brk, &mut pt, va, pg, true).is_empty(), brk.has_pending());
        let make = run_one(&mut brk, &mut pt, va, pg, false);
        eqs!(make.as_slice() => &[(va, va + pg)]);
        checks!(!brk.has_pending(), run_one(&mut brk, &mut pt, va, pg, false).is_empty());
    }

    #[test]
    fn test_uat_batch_map_and_unmap() {
        let mut pt = ok!(uat::PgTable::new(core::ptr::null_mut()));
        let base_va = 0x1ffe_c000u64; // Spans 32 MiB L3 boundary.
        let pages: [u64; 8] = core::array::from_fn(|i| 0x4000_0000 + i as u64 * 0x4000);
        ok!(pt.map_user_pages(base_va, &pages, VM_RW | VM_CA));
        for (i, &pa) in pages.iter().enumerate() {
            let pte = pt.lookup(base_va + i as u64 * 16384);
            eqs!(pte & uat::PTE_ADDR_MASK => pa, (pte >> 2) & 7 => 0);
        }
        eqs!(pt.unmap_range(base_va + 16384, 5 * 16384) => 5,
            pt.lookup(base_va + 16384) => 0, pt.lookup(base_va + 5 * 16384) => 0);
        checks!(pt.lookup(base_va) != 0, pt.lookup(base_va + 6 * 16384) != 0);
    }

    #[test]
    fn test_pt_reprot_user_keeps_pages() {
        let mut pt = ok!(uat::PgTable::new(core::ptr::null_mut()));
        let (va, size, phys) =
            (0x1_0200_0000u64 - 2 * 16384, 4 * 16384u64, |i: u64| 0x4000_0000 + i * 16384);
        ok!(pt.prepare(va, size));
        pt.write_user(va, size, VM_RW | VM_CA, |i| phys(i as u64));
        eqs!(pt.clear_range(va + 16384, 16384) => 1);
        let p0 = phys(0);
        checks!(uat::encode_user_pte(p0, VM_RW | VM_CA) != uat::encode_user_pte(p0, VM_RW));
        eqs!(pt.reprot_user(va, size, VM_RW) => 3);
        for i in [0u64, 2, 3] {
            eqs!(pt.lookup(va + i * 16384) => uat::encode_user_pte(phys(i), VM_RW));
        }
        eqs!(pt.lookup(va + 16384) => 0, pt.reprot_user(va + size, 16384, VM_RW) => 0,
            pt.reprot_user(0x2_0000_0000, 16384, VM_RW) => 0, pt.unmap_range(va, size) => 3);
        free_pt(&mut pt);
    }

    #[test]
    fn test_pt_downgrade_cached_range() {
        let mut pt = ok!(uat::PgTable::new(core::ptr::null_mut()));
        let va = 0x70_0000_0000u64;
        let cached_pages = [0x4000_0000u64, 0x4000_4000];
        let uncached_pages = [0x4000_8000u64, 0x4000_c000];
        ok!(pt.map_fw_pages(va, &cached_pages, uat::PTE_GPU_CACHED_RW));
        ok!(pt.map_fw_pages(va + 2 * 16384, &uncached_pages, uat::PTE_GPU_SHARED_RW));
        eqs!(pt.downgrade_cached_range(va, 4 * 16384) => 2);
        eqs!(
            pt.lookup(va) => cached_pages[0] | uat::PTE_GPU_SHARED_RW,
            pt.lookup(va + 16384) => cached_pages[1] | uat::PTE_GPU_SHARED_RW,
            pt.lookup(va + 2 * 16384) => uncached_pages[0] | uat::PTE_GPU_SHARED_RW,
            pt.downgrade_cached_range(va, 4 * 16384) => 0,
            pt.unmap_range(va, 4 * 16384) => 4
        );
        free_pt(&mut pt);
    }

    #[test]
    fn test_vm_downgrade_cached_overlaps() {
        const PG: u64 = 0x4000;
        let (c_rw, c_ro) = (VM_RW | VM_CA, VM_RO | VM_CA);
        let mut pt = ok!(uat::PgTable::new(core::ptr::null_mut()));
        let mut maps = vm::Mappings::new();
        ok!(maps.reserve(8, GFP_KERNEL));
        let (base, phys) = (0x1_0000_0000u64, |i: u64| 0x4000_0000 + i * PG);
        eqs!(maps.count_overlapping_cached(base, 8 * PG) => (0, false),
            vm::downgrade_cached_range(&mut pt, &mut maps, base, 8 * PG) => None);
        ok!(pt.prepare(base, 12 * PG));
        for (start, pgs, prot) in [(0, 4, c_rw), (6, 2, VM_RW), (10, 2, c_ro)] {
            pt.write_user(base + start * PG, pgs * PG, prot, |i| phys(start + i as u64));
            maps.insert(base + start * PG, vm::VmMapping {
                size: pgs * PG, bo_offset: 0, prot, single_page: false, allow_cont: false,
                evicted: false, kunit_bo_key: 0, _bo: None,
            });
        }
        eqs!(maps.count_overlapping_cached(base + 5 * PG, 4 * PG) => (1, false),
            vm::downgrade_cached_range(&mut pt, &mut maps, base + 5 * PG, 4 * PG) => None,
            maps.count_overlapping_cached(base + PG, 2 * PG) => (1, true),
            vm::downgrade_cached_range(&mut pt, &mut maps, base + PG, 2 * PG)
                => Some((base + PG, base + 3 * PG)));
        for (i, p) in [(0, c_rw), (1, VM_RW), (2, VM_RW), (3, c_rw)] {
            eqs!(pt.lookup(base + i * PG) => uat::encode_user_pte(phys(i), p));
        }
        eqs!(maps.count_overlapping_cached(base + 6 * PG, 5 * PG) => (2, true),
            vm::downgrade_cached_range(&mut pt, &mut maps, base + 6 * PG, 5 * PG)
                => Some((base + 10 * PG, base + 11 * PG)),
            pt.lookup(base + 10 * PG) => uat::encode_user_pte(phys(10), VM_RO),
            pt.lookup(base + 11 * PG) => uat::encode_user_pte(phys(11), c_ro),
            pt.unmap_range(base, 12 * PG) => 8);
        free_pt(&mut pt);
    }

    #[test]
    fn test_pt_const_slots() {
        const PG: u64 = 0x4000;
        const SLOT: u64 = 1 << 25;
        let (zero, scratch) =
            (uat::encode_user_pte(0x4000_0000, VM_RO), uat::encode_user_pte(0x4000_4000, VM_RW));
        let set_c = |pt: &mut uat::PgTable, va, sz, k, p| {
            ok!(pt.prepare_const(va, sz, k, p));
            pt.write_const(va, sz, k);
        };
        let mut pt = ok!(uat::PgTable::new(core::ptr::null_mut()));
        let (base, size, before) = (0x10_0000_0000u64, 2 * SLOT + 2 * PG, pt.pt_pages);
        set_c(&mut pt, base, size, uat::CONST_ZERO, zero);
        let c = pt.l3_dma_of(base);
        checks!(c != 0, pt.l3_dma_of(base + 2 * SLOT) != c);
        eqs!(pt.pt_pages => before + 3, pt.l3_dma_of(base + SLOT) => c,
            pt.lookup(base + 5 * PG) => zero, pt.lookup(base + 2 * SLOT + PG) => zero,
            pt.lookup(base + 2 * SLOT + 2 * PG) => 0);
        ok!(pt.prepare_clear(base + SLOT + PG, PG, false));
        checks!(pt.l3_dma_of(base + SLOT) != c);
        eqs!(pt.pt_pages => before + 4, pt.lookup(base + SLOT) => zero,
            pt.clear_range(base + SLOT + PG, PG) => 1,
            pt.lookup(base + SLOT + PG) => 0, pt.lookup(base + SLOT + 2 * PG) => zero,
            pt.clear_range(base, SLOT) => 2048, pt.l3_dma_of(base) => 0, pt.lookup(base) => 0);
        checks!(!pt.reclaim_empty(base, 3 * SLOT));
        checks!(pt.take_freed_pt().is_empty());
        set_c(&mut pt, base, SLOT, uat::CONST_SCRATCH, scratch);
        eqs!(pt.lookup(base + PG) => scratch);
        set_c(&mut pt, base, SLOT, uat::CONST_ZERO, zero);
        eqs!(pt.l3_dma_of(base) => c);
        checks!(pt.prepare_const(base, SLOT, uat::CONST_ZERO, scratch).is_err());
        let b2 = base + 8 * SLOT;
        ok!(pt.prepare_clear(b2 + PG, PG, true));
        let own = pt.l3_dma_of(b2);
        checks!(own != 0);
        set_c(&mut pt, b2, SLOT, uat::CONST_ZERO, zero);
        eqs!(pt.l3_dma_of(b2) => own, pt.clear_range(b2 + PG, PG) => 1,
            pt.lookup(b2) => zero, pt.lookup(b2 + PG) => 0,
            pt.unmap_range(base, 16 * SLOT) => 3 * 2048, pt.l2_dma(1) => 0);
        free_pt(&mut pt);
    }

    #[test]
    fn test_sg_cursor() {
        eqs!(shim::sg_cursor_selftest() => 0);
    }

    #[test]
    fn test_userptr_headroom_policy() {
        eqs!(shim::userptr_headroom_selftest() => 0);
    }

    #[test]
    fn test_pt_prepare_write_clear_reclaim() {
        let mut pt = ok!(uat::PgTable::new(core::ptr::null_mut()));
        let (va, size, base) = (0x1_0200_0000u64 - 2 * 16384, 4 * 16384u64, pt.pt_pages);
        ok!(pt.prepare(va, size));
        eqs!(pt.pt_pages => base + 3, pt.lookup(va) => 0);
        pt.write_user(va, size, VM_RW, |i| 0x4000_0000 + i as u64 * 16384);
        for i in 0..4u64 {
            eqs!(pt.lookup(va + i * 16384) & uat::PTE_ADDR_MASK => 0x4000_0000 + i * 16384);
        }
        eqs!(pt.clear_range(va, size) => 4, pt.pt_pages => base + 3);
        pt.write_user(va, 16384, VM_RW, |_| 0x5000_0000);
        eqs!(pt.lookup(va) & uat::PTE_ADDR_MASK => 0x5000_0000);
        checks!(!pt.reclaim_empty(va, size));
        let freed = pt.take_freed_pt();
        eqs!(pt.pt_pages => base + 2, freed.len() => 1);
        uat::PgTable::free_pt_pages(core::ptr::null_mut(), freed);
        checks!(pt.lookup(va) != 0, pt.l2_dma(0) != 0);
        eqs!(pt.unmap_range(va, size) => 1, pt.pt_pages => base, pt.l2_dma(0) => 0);
        free_pt(&mut pt);

        let mut pt = ok!(uat::PgTable::new_user(core::ptr::null_mut()));
        ok!(pt.prepare(va, size));
        pt.write_user(va, size, VM_RW, |i| 0x4000_0000 + i as u64 * 16384);
        let tables = pt.pt_pages;
        eqs!(pt.unmap_range(va, size) => 4);
        let freed = pt.take_freed_pt();
        let kept = [ok!(freed.first()).1, ok!(freed.get(1)).1, ok!(freed.get(2)).1];
        eqs!(freed.len() => 3);
        checks!(pt.keep_spare(freed).is_empty());
        eqs!(pt.pt_pages => tables - 3, pt.l2_dma(0) => 0, pt.spare_pages() => 3);
        ok!(pt.prepare(va, size));
        eqs!(pt.pt_pages => tables, pt.lookup(va) => 0, pt.spare_pages() => 0);
        pt.write_user(va, size, VM_RW, |_| 0x5000_0000);
        eqs!(pt.lookup(va + 3 * 16384) & uat::PTE_ADDR_MASK => 0x5000_0000);
        checks!(kept.contains(&pt.l3_dma_of(va)), kept.contains(&pt.l2_dma(0)));
        eqs!(pt.unmap_range(va, size) => 4);
        let freed = pt.take_freed_pt();
        checks!(pt.keep_spare(freed).is_empty());
    }

    #[test]
    fn test_pt_l2_reclaim_and_drain_spare() {
        const PG: u64 = 0x4000;
        const SLOT: u64 = 1 << uat::L2_SHIFT;
        const L1_SPAN: u64 = 1 << uat::L1_SHIFT;
        let p = core::ptr::null_mut();

        let mut pt = ok!(uat::PgTable::new(p));
        let base_pages = pt.pt_pages;
        let va1_a = L1_SPAN;
        let va1_b = L1_SPAN + 7 * SLOT;
        let va1_c = L1_SPAN + 2 * SLOT;
        let va3 = 3 * L1_SPAN + 3 * SLOT;

        /* Map across multiple L1 and L2 slots; verify hardware L3 DMA readback. */
        ok!(pt.map_user_range(va1_a, 0x4000_0000, 2 * PG, VM_RW, false));
        ok!(pt.map_user_range(va1_b, 0x5000_0000, 2 * PG, VM_RO, false));
        ok!(pt.map_user_range(va3, 0x6000_0000, PG, VM_RW, false));
        let l3_a = pt.l3_dma_of(va1_a);
        let l3_b = pt.l3_dma_of(va1_b);
        let l3_3 = pt.l3_dma_of(va3);
        let l2_1 = pt.l2_dma(1);
        let l2_3 = pt.l2_dma(3);
        checks!(l3_a != 0, l3_b != 0, l3_3 != 0, l3_a != l3_b, l2_1 != 0, l2_3 != 0);
        eqs!(l3_a & !uat::PTE_ADDR_MASK => 0, l3_b & !uat::PTE_ADDR_MASK => 0,
            l3_3 & !uat::PTE_ADDR_MASK => 0,
            pt.lookup(va1_a) & uat::PTE_ADDR_MASK => 0x4000_0000,
            pt.lookup(va1_a + PG) & uat::PTE_ADDR_MASK => 0x4000_4000,
            pt.lookup(va1_b + PG) & uat::PTE_ADDR_MASK => 0x5000_4000,
            pt.lookup(va3) & uat::PTE_ADDR_MASK => 0x6000_0000,
            pt.pt_pages => base_pages + 5);
        // SAFETY: `pt.l1_cpu` is a valid L1 page with at least 4 entries.
        let l1_desc_1 = unsafe { core::ptr::read_volatile(pt.l1_cpu.add(1)) };
        eqs!(l1_desc_1 => (l2_1 & uat::PTE_ADDR_MASK) | uat::PTE_VALID | uat::PTE_TABLE);

        /* Link a constant table in L1[1], then drop both owned L3s: L2[1] must stay live. */
        let zero = uat::encode_user_pte(0x7000_0000, VM_RO);
        ok!(pt.prepare_const(va1_c, SLOT, uat::CONST_ZERO, zero));
        pt.write_const(va1_c, SLOT, uat::CONST_ZERO);
        let const_dma = pt.l3_dma_of(va1_c);
        checks!(const_dma != 0, const_dma != l3_a);
        eqs!(pt.clear_range(va1_a, 2 * PG) => 2);
        checks!(!pt.reclaim_empty(va1_a, 2 * PG));
        eqs!(pt.l3_dma_of(va1_a) => 0, pt.l3_dma_of(va1_b) => l3_b, pt.l2_dma(1) => l2_1);
        eqs!(pt.clear_range(va1_b, 2 * PG) => 2);
        checks!(!pt.reclaim_empty(va1_b, 2 * PG));
        eqs!(pt.l3_dma_of(va1_b) => 0, pt.l3_dma_of(va1_c) => const_dma, pt.l2_dma(1) => l2_1);
        free_pt(&mut pt);

        /* Clearing the last constant slot in L1[1] must reclaim the now-empty L2[1]. */
        eqs!(pt.clear_range(va1_c, SLOT) => 2048);
        checks!(pt.reclaim_empty(va1_c, SLOT));
        let freed = pt.take_freed_pt();
        eqs!(freed.len() => 1, ok!(freed.first()).1 => l2_1, pt.l2_dma(1) => 0);
        // SAFETY: `pt.l1_cpu` is a valid L1 page.
        eqs!(unsafe { core::ptr::read_volatile(pt.l1_cpu.add(1)) } => 0);
        uat::PgTable::free_pt_pages(p, freed);

        /* Multi-L1 reclaim drops L1[3]'s L3 and L2 while skipping already-empty L1 slots. */
        eqs!(pt.clear_range(va3, PG) => 1);
        checks!(pt.reclaim_empty(L1_SPAN, 3 * L1_SPAN));
        let freed = pt.take_freed_pt();
        eqs!(freed.len() => 2, pt.l2_dma(3) => 0);
        checks!(freed.iter().any(|&(_, d)| d == l3_3), freed.iter().any(|&(_, d)| d == l2_3));
        // SAFETY: `pt.l1_cpu` is a valid L1 page.
        eqs!(unsafe { core::ptr::read_volatile(pt.l1_cpu.add(3)) } => 0);
        uat::PgTable::free_pt_pages(p, freed);
        /* Only L1 + the shared CONST_ZERO table remain allocated. */
        eqs!(pt.pt_pages => base_pages + 1);

        /* Explicitly preallocated (pinned) L2 stays linked even after its last L3 is unmapped. */
        let pinned_dma = ok!(pt.prealloc_l2(5));
        let va5 = 5 * L1_SPAN;
        ok!(pt.map_user_range(va5, 0x8000_0000, PG, VM_RW, false));
        eqs!(pt.clear_range(va5, PG) => 1);
        checks!(!pt.reclaim_empty(va5, PG));
        eqs!(pt.l2_dma(5) => pinned_dma, pt.l3_dma_of(va5) => 0);
        free_pt(&mut pt);

        /* Remapping the reclaimed L1[1] VA works cleanly and reclaims back to baseline. */
        ok!(pt.map_user_range(va1_a, 0x9000_0000, 2 * PG, VM_RW, false));
        checks!(pt.l2_dma(1) != 0, pt.l3_dma_of(va1_a) != 0);
        eqs!(pt.lookup(va1_a) & uat::PTE_ADDR_MASK => 0x9000_0000,
            pt.lookup(va1_a + PG) & uat::PTE_ADDR_MASK => 0x9000_4000,
            pt.unmap_range(va1_a, 2 * PG) => 2,
            pt.l2_dma(1) => 0);
        free_pt(&mut pt);

        /* User PgTable: drain_spare() frees all cached spares and keeps spare capacity usable. */
        let mut upt = ok!(uat::PgTable::new_user(p));
        let ubase = upt.pt_pages;
        ok!(upt.map_user_range(L1_SPAN, 0x4000_0000, PG, VM_RW, false));
        ok!(upt.map_user_range(L1_SPAN + SLOT, 0x4001_0000, PG, VM_RW, false));
        ok!(upt.map_user_range(2 * L1_SPAN, 0x4002_0000, PG, VM_RW, false));
        eqs!(upt.pt_pages => ubase + 5);
        eqs!(upt.unmap_range(L1_SPAN, 2 * SLOT) => 2, upt.unmap_range(2 * L1_SPAN, PG) => 1);
        let freed = upt.take_freed_pt();
        eqs!(freed.len() => 5, upt.pt_pages => ubase, upt.l2_dma(1) => 0, upt.l2_dma(2) => 0);
        checks!(upt.keep_spare(freed).is_empty());
        eqs!(upt.spare_pages() => 5, upt.drain_spare() => 5,
            upt.spare_pages() => 0, upt.drain_spare() => 0, upt.pt_pages => ubase);

        /* After drain_spare(), keep_spare() must still retain spares without allocating. */
        ok!(upt.map_user_range(L1_SPAN, 0x4003_0000, PG, VM_RW, false));
        eqs!(upt.unmap_range(L1_SPAN, PG) => 1);
        let freed = upt.take_freed_pt();
        eqs!(freed.len() => 2);
        checks!(upt.keep_spare(freed).is_empty());
        eqs!(upt.spare_pages() => 2, upt.drain_spare() => 2, upt.spare_pages() => 0);
    }

    #[test]
    fn test_vm_mapping_trim_and_split() {
        const PG: u64 = 0x4000;
        let mk = |size, bo_offset, single_page| vm::VmMapping {
            size, bo_offset, prot: VM_RW, single_page, allow_cont: false, evicted: false,
            kunit_bo_key: 0, _bo: None,
        };
        let span = |m: Option<(u64, &vm::VmMapping)>| m.map(|(s, m)| (s, m.size, m.bo_offset));
        let mut maps = vm::Mappings::new();
        let mut dead: KVVec<kernel::sync::aref::ARef<gem::AuroraBo>> = KVVec::new();
        ok!(maps.reserve(8, GFP_KERNEL));
        maps.insert(4 * PG, vm::VmMapping { evicted: true, ..mk(16 * PG, 0, false) });
        maps.insert(24 * PG, mk(8 * PG, 0, false));
        eqs!(span(maps.find(4 * PG)) => Some((4 * PG, 16 * PG, 0)),
            span(maps.find(20 * PG - 8)) => Some((4 * PG, 16 * PG, 0)),
            maps.count_overlapping(36 * PG, 4 * PG) => 0);
        checks!(maps.find(20 * PG).is_none(), maps.find(4 * PG - 8).is_none(),
            maps.find(32 * PG).is_none(), !maps.clear(36 * PG, 4 * PG, &mut dead));
        eqs!(maps.count_overlapping(8 * PG, 4 * PG) => 1);
        checks!(maps.clear(8 * PG, 4 * PG, &mut dead));
        checks!(ok!(maps.find(4 * PG)).1.evicted, ok!(maps.find(12 * PG)).1.evicted,
            !ok!(maps.find(24 * PG)).1.evicted);
        eqs!(span(maps.find(4 * PG)) => Some((4 * PG, 4 * PG, 0)),
            span(maps.find(12 * PG)) => Some((12 * PG, 8 * PG, 8 * PG)),
            maps.count_overlapping(12 * PG, 16 * PG) => 2);
        checks!(maps.clear(12 * PG, 16 * PG, &mut dead), maps.find(12 * PG).is_none());
        eqs!(span(maps.find(28 * PG)) => Some((28 * PG, 4 * PG, 4 * PG)));
        checks!(maps.clear(6 * PG, 2 * PG, &mut dead));
        eqs!(span(maps.find(4 * PG)) => Some((4 * PG, 2 * PG, 0)));
        maps.insert(40 * PG, mk(8 * PG, 3 * PG, true));
        checks!(maps.clear(42 * PG, PG, &mut dead));
        eqs!(span(maps.find(43 * PG)) => Some((43 * PG, 5 * PG, 3 * PG)));
        checks!(maps.clear(0, 64 * PG, &mut dead), maps.is_empty(), dead.is_empty());
    }

    #[test]
    fn test_vm_mappings_match_page_model() {
        const PG: u64 = 0x4000;
        const PAGES: usize = 96;
        let (mut model, mut maps) = ([None::<(u32, u64)>; PAGES], vm::Mappings::new());
        let mut dead: KVVec<kernel::sync::aref::ARef<gem::AuroraBo>> = KVVec::new();
        let mut seed = 0x2545_f491_4f6c_dd1du64;
        for id in 1..=3000u32 {
            let first = xorshift64(&mut seed, PAGES as u64);
            let len = 1 + xorshift64(&mut seed, (PAGES as u64 - first).min(24));
            let (va, size) = (first * PG, len * PG);
            let rem = maps.count_overlapping(va, size);
            let cov = (first..first + len).any(|p| ok!(model.get(p as usize)).is_some());
            eqs!(rem != 0 => cov);
            ok!(dead.reserve(rem + 2, GFP_KERNEL));
            ok!(maps.reserve(2, GFP_KERNEL));
            eqs!(maps.clear(va, size, &mut dead) => cov);
            for p in first..first + len { *ok!(model.get_mut(p as usize)) = None; }
            if xorshift64(&mut seed, 3) != 0 {
                let bo_offset = xorshift64(&mut seed, 64) * PG;
                maps.insert(va, vm::VmMapping {
                    size, bo_offset, prot: id, single_page: false, allow_cont: false,
                    evicted: false, kunit_bo_key: 0, _bo: None,
                });
                for p in first..first + len {
                    *ok!(model.get_mut(p as usize)) = Some((id, bo_offset + (p - first) * PG));
                }
            }
            maps.trim();
        }
        for (p, want) in model.iter().enumerate() {
            let va = p as u64 * PG;
            eqs!(maps.find(va + 8).map(|(s, m)| (m.prot, m.bo_offset + (va - s))) => *want);
        }
        let mut end = 0u64;
        for (s, m) in maps.iter() { checks!(s >= end && m.size != 0); end = s + m.size; }
    }

    #[test]
    fn test_asid_pick_stock_order() {
        use uat::pick_asid;
        const N: usize = chip::MAX_ASIDS;
        let put = |a: &mut [u64; N], i, v| { if let Some(x) = a.get_mut(i) { *x = v; } };
        let (mut ret, mut fen) = ([0u64; N], [0u64; N]);
        let all = (5..=62u32).fold(0u64, |m, a| m | (1u64 << a));
        let two = (1u64 << 5) | (1u64 << 7);
        eqs!(pick_asid(all, &ret, &fen, 0, 0) => Some((5, true)));
        put(&mut ret, 5, 1);
        put(&mut fen, 5, 10);
        eqs!(pick_asid(all, &ret, &fen, 0, 99) => Some((6, true)));
        put(&mut ret, 7, 2);
        eqs!(pick_asid(two, &ret, &fen, 0, 9) => Some((7, true)),
            pick_asid(two, &ret, &fen, 0, 10) => Some((5, true)),
            pick_asid(two, &ret, &fen, 1u64 << 5, 10) => Some((7, true)),
            pick_asid(1u64 << 5, &ret, &fen, 1u64 << 5, 10) => Some((5, false)));
        put(&mut fen, 7, 20);
        eqs!(pick_asid(two, &ret, &fen, 0, 9) => Some((5, false)));
        put(&mut fen, 7, 10);
        eqs!(pick_asid(two, &ret, &fen, 0, 9) => Some((5, false)),
            pick_asid(two, &ret, &fen, 1u64 << 5, 9) => Some((7, false)),
            pick_asid(0, &ret, &fen, 0, 99) => None);
    }

    #[test]
    fn test_asid_bound_with_first_queue() {
        use vm::AsidBinding;
        const VMS: usize = 100;
        const ALL: u64 = !1u64;
        let mut free = ALL;
        let take = |free: &mut u64| -> Result<u32> {
            if *free == 0 { return Err(ENOSPC); }
            let a = free.trailing_zeros();
            *free &= !(1u64 << a);
            Ok(a)
        };
        let mut vms: KVec<AsidBinding> = KVec::new();
        for _ in 0..VMS { ok!(vms.push(AsidBinding::new(), GFP_KERNEL)); }
        let (mut queues, mut total, mut seed) = ([0u32; VMS], 0u32, 0x9e37_79b9_7f4a_7c15u64);
        for _ in 0..20_000 {
            let i = xorshift64(&mut seed, VMS as u64) as usize;
            let q = ok!(queues.get_mut(i));
            if (*q == 0 || xorshift64(&mut seed, 2) == 0) && total < chip::MAX_QUEUE_POOL {
                checks!(ok!(vms.get_mut(i)).attach(|| take(&mut free)).is_ok());
                *q += 1;
                total += 1;
            } else if *q > 0 {
                ok!(vms.get_mut(i)).detach(false, |a| { free |= 1u64 << a; true });
                *q -= 1;
                total -= 1;
            }
            let mut held = 0u64;
            for (b, &q) in vms.iter().zip(queues.iter()) {
                let bound = b.asid() != 0;
                eqs!(bound => q != 0);
                if bound { eqs!(held & (1u64 << b.asid()) => 0); held |= 1u64 << b.asid(); }
            }
            eqs!(held & free => 0, held | free => ALL);
        }
        for (b, q) in vms.iter_mut().zip(queues.iter_mut()) {
            while *q > 0 { b.detach(false, |a| { free |= 1u64 << a; true }); *q -= 1; }
        }
        eqs!(free => ALL);
        for b in vms.iter_mut() {
            eqs!(ok!(b.attach(|| take(&mut free))) => 1,
                b.detach(false, |a| { free |= 1u64 << a; true }) => Some(1));
        }
        let v0 = ok!(vms.first_mut());
        eqs!(free => ALL, v0.attach(|| Err(ENOSPC)).err() => Some(ENOSPC),
            v0.asid() => 0, v0.detach(false, |_| true) => None);
        let v1 = ok!(vms.get_mut(1));
        let a = ok!(v1.attach(|| take(&mut free)));
        eqs!(v1.detach(true, |_| true) => None, v1.asid() => a,
            ok!(v1.attach(|| take(&mut free))) => a, v1.detach(false, |_| false) => None,
            v1.asid() => a, ok!(v1.attach(|| take(&mut free))) => a,
            v1.detach(false, |x| { free |= 1u64 << x; true }) => Some(a), free => ALL);
    }

    #[test]
    fn test_gem_align_overflow_guard() {
        let pg = chip::PAGE_SIZE;
        checks!(gem::align_bo_size(0).is_err(), gem::align_bo_size(usize::MAX).is_err(),
            gem::align_bo_size(usize::MAX - pg + 2).is_err());
        eqs!(ok!(gem::align_bo_size(1)) => pg, ok!(gem::align_bo_size(pg)) => pg,
            ok!(gem::align_bo_size(pg + 1)) => pg * 2);
    }

    #[test]
    fn test_security_ring_prot_and_reserved_va_guards() {
        let hsz = core::mem::size_of::<uapi::drm_aurora_pkt_hdr>();
        let csz = core::mem::size_of::<uapi::drm_aurora_pkt_compute>();
        let (ssz, rsz) = (core::mem::size_of::<uapi::drm_aurora_sub_hdr>(), 40usize);
        let comp = |sampler_count| uapi::drm_aurora_pkt_compute {
            cdm_ctrl_stream_base: 0x10_0000_4000, cdm_ctrl_stream_end: 0x10_0000_8000,
            sampler_count, ..Default::default()
        };
        let mut pkt = [0u8; 256];
        let ty = uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE as u16;
        let o0 = put_pod(&mut pkt, 0, &pkt_hdr(ty, hsz + csz));
        let n = put_pod(&mut pkt, o0, &comp(u32::MAX));
        checks!(decode_kunit(ok!(pkt.get(..n))).is_err());
        pkt.fill(0);
        let o1 = put_pod(&mut pkt, 0, &pkt_hdr(ty, hsz + csz + ssz + rsz));
        let off = put_pod(&mut pkt, o1, &comp(16));
        put_pod(&mut pkt, off,
            &uapi::drm_aurora_sub_hdr { type_: 2, count: 1, size_bytes: (ssz + rsz) as u32 });
        eqs!(decode_kunit(ok!(pkt.get(..off + ssz + rsz))).err() => Some(EINVAL));
        for (id, rs, re, s, e, want) in [
            (0x6030, 0x7e_0000_0000, 0x7f_0000_0000, 0x70_0400_0000, 0x70_0401_0000, true),
            (0x8140, 0x70_0000_0000, 0x71_0000_0000, 0x10_0200_0000, 0x10_0201_0000, true),
            (0x8140, 0x70_0000_0000, 0x71_0000_0000, 0x10_0000_0000, 0x10_0200_0000, false),
            (0x6050, 0x70_0000_0000, 0x71_0000_0000, 0x11_0408_0000, 0x11_0409_0000, true),
            (0x6050, 0x70_0000_0000, 0x71_0000_0000, 0x12_0000_0000, 0x12_0001_0000, true),
            (0x6050, 0x70_0000_0000, 0x71_0000_0000, 0x40_0000_0000, 0x40_0010_0000, false),
        ] {
            eqs!(vm::Vm::va_overlaps_reserved(ok!(chip::lookup_by_id(id)), rs, re, s, e) => want);
        }
        checks!(vm::Vm::validate_user_prot(0, true).is_err(),
            vm::Vm::validate_user_prot(1u32 << 31, false).is_err(),
            vm::Vm::validate_user_prot(VM_RO, true).is_ok());
        let slot = stamp_slot!(1, 0x00ff_fffe);
        eqs!((ok!(slot.push(true)).1, ok!(slot.push(true)).1, ok!(slot.push(true)).1)
                => (0x00ff_ffff, 0x0100_0000, 0x0100_0001),
            slot.retire_hardirq(1, 1234) => 3, slot.in_flight() => 0,
            slot.retired_lockless() => 0x0100_0001);
    }

    #[test]
    fn test_classic_initbm_runs_alone() {
        use vm::classic_initbm;
        checks!(classic_initbm(0, false, 1, 1), classic_initbm(2, true, 1, 1),
            classic_initbm(2, false, 1, 2), !classic_initbm(2, false, 1, 1));
        let slot = stamp_slot!(3);
        let ((other, os), (prime, ps)) = (ok!(slot.push(false)), ok!(slot.push(false)));
        let (mut tr, mut wait) = (ok!(fw::ClassicEngineTrack::new()), None);
        checks!(!tr.engine_busy(&mut wait), wait.is_none());
        ok!(tr.claim_render(2, false)); checks!(tr.engine_busy(&mut wait), wait.is_none());
        tr.note_render(2, &other, false, false); tr.release_render(2, false);
        checks!(tr.engine_busy(&mut wait), wait.is_some());
        let turn = fw::ClassicTurn { queue: 5, prio: 2 };
        tr.hold_drain(turn, wait.take(), 100);
        checks!(tr.drain_holder(6, 100), !tr.drain_holder(5, 100));
        eqs!(slot.retire_hardirq(os, 1) => 1);
        checks!(tr.drain_holder(6, 200), !tr.drain_holder(6, 200 + fw::CLASSIC_WAITER_GRACE_NS),
            !tr.engine_busy(&mut wait));
        tr.hold_drain(turn, None, 300); tr.release_drain(5); checks!(!tr.drain_holder(6, 300));
        ok!(tr.claim_render(1, false));
        tr.note_render(1, &prime, false, true); tr.release_render(1, false);
        checks!(tr.initbm_blocker().is_some()); eqs!(slot.retire_hardirq(ps, 2) => 1);
        checks!(tr.initbm_blocker().is_none(), !tr.engine_busy(&mut wait));
    }

    #[test]
    fn test_uat_sparse_single_page_and_permissions() {
        let mut pt = ok!(uat::PgTable::new(core::ptr::null_mut()));
        let ro = uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_READ;
        let wo = uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_WRITE;
        let (p_wo, p_no) = (uat::encode_user_pte(0x5000_0000, wo),
            uat::encode_user_pte(0x5000_0000, 0));
        checks!(p_wo & (1 << 53) != 0, p_wo & (1 << 54) == 0,
            p_no & (1 << 53) != 0, p_no & (1 << 54) != 0);
        ok!(pt.map_user_range(0x1_0000_0000, 0x6000_0000, 4 * 16384, ro, true));
        ok!(pt.map_user_range(0x1_0000_0000, 0x7000_0000, 16384, ro, true));
        eqs!(pt.lookup(0x1_0000_0000) & uat::PTE_ADDR_MASK => 0x7000_0000);
        for i in 1..4u64 {
            eqs!(pt.lookup(0x1_0000_0000 + i * 16384) & uat::PTE_ADDR_MASK => 0x6000_0000);
        }
        eqs!(pt.unmap_range(0x1_0000_0000, 4 * 16384) => 4);
    }

    #[test]
    fn test_graph_range_tables_and_classic_spans() {
        use queue::{
            ClientPerm as Cp, CompObj as Co, LowerMap as Lm, RendObj as Ro,
            SksmComputeLayout as CLay, SksmRenderLayout as RLay,
        };
        let (m5, g17p) = (ok!(chip::lookup_by_id(0x6050)), ok!(chip::lookup_by_id(0x8140)));
        let page = chip::PAGE_SIZE as u64;
        for (spec, is_m5, ckib, rkib) in [
            (g17p, false, 23_616, 57_632), (m5, true, 40_976, 23_392),
        ] {
            let mut all: KVec<(u64, u64)> = KVec::new();
            let mut check = |cl: &[(u64, u64)], lo: &[(u64, u64)]| {
                assert_disjoint_aligned(cl);
                for &(va, n) in lo.iter().filter(|r| r.1 != 0) { checks!(cl.contains(&(va, n))); }
                for &(va, n) in cl.iter().filter(|r| r.1 != 0) {
                    checks!(vm::Vm::va_overlaps_reserved(spec, 0, 0, va, va + page),
                        vm::Vm::va_overlaps_reserved(spec, 0, 0, va + n - page, va + n));
                    ok!(all.push((va, n), GFP_KERNEL));
                }
            };
            for qid in 32..64u32 {
                let lay = ok!(CLay::new_for_spec(is_m5, false, false, 2, 0, 0, qid));
                check(&lay.client_ranges(), &lay.lower_ranges());
                eqs!(lay.pinned_bytes() => ckib * 1024);
            }
            for pair in 0..fw::SKSM_RENDER_GRAPH_SLOTS as u32 {
                let lay = RLay::new(cmd::PbLayout::new(is_m5, 24 << 30), pair);
                check(&lay.client_ranges(), &lay.lower_ranges());
                let (n, blk, stride) = lay.tvb_geometry();
                checks!(n >= 1 && blk as u64 <= stride);
                eqs!(lay.range(Ro::Tvb).1 => (n as u64 - 1) * stride + blk as u64,
                    lay.pinned_bytes() => rkib * 1024);
            }
            assert_disjoint_aligned(&all);
        }
        for m in &queue::SKSM_COMPUTE_MAPS {
            checks!(m.perm(true) != Cp::FwRw);
            if matches!(m.obj, Co::KickRing | Co::Descriptors) {
                for m5 in [false, true] { checks!(matches!(m.perm(m5), Cp::Ro | Cp::None)); }
            }
            for m5 in [false, true] {
                if m.obj == Co::Pool {
                    eqs!(m.perm(m5) => Cp::PoolSplit, m.lower_map(m5, true) => Lm::PoolSplit,
                        m.lower_map(m5, false) => Lm::None);
                } else {
                    checks!(m.perm(m5) != Cp::PoolSplit);
                    eqs!(m.lower_map(m5, m.lower) => if m.lower { Lm::SharedRw } else { Lm::None });
                }
            }
        }
        for m in &queue::SKSM_RENDER_MAPS {
            checks!(m.perm(true) != Cp::FwRw);
            if matches!(m.obj, Ro::TaKickRing | Ro::FsKickRing | Ro::Descriptors) {
                for m5 in [false, true] { eqs!(m.perm(m5) => Cp::Ro); }
            }
            for m5 in [false, true] {
                if m.obj == Ro::Pool {
                    eqs!(m.perm(m5) => Cp::PoolSplit, m.lower_map(m5, true) => Lm::PoolSplit,
                        m.lower_map(m5, false) => Lm::None);
                } else {
                    checks!(m.perm(m5) != Cp::PoolSplit);
                    eqs!(m.lower_map(m5, m.lower) => if m.lower { Lm::SharedRw } else { Lm::None });
                }
            }
        }
        let ranges = &vm::CLASSIC_RENDER_CLIENT_RANGES;
        eqs!(vm::CLASSIC_RENDER_POOL_BYTES => 268_176 * 1024,
            ranges.len() => 6 + vm::CLASSIC_RENDER_SLOTS);
        for s in 0..vm::CLASSIC_RENDER_SLOTS {
            let (base, size) = *ok!(ranges.get(6 + s));
            checks!(size >= 0x28_0000 + vm::CLASSIC_TILEMAP_BYTES as u64);
            if s + 1 < vm::CLASSIC_RENDER_SLOTS {
                checks!(base + size <= ok!(ranges.get(7 + s)).0);
            }
        }
    }

    #[test]
    fn test_classic_allocators_reencode_matches_fresh() {
        let mut fresh = wire_buf(chip::PAGE_SIZE);
        let mut used = wire_buf_fill(chip::PAGE_SIZE, 0xee);
        for d in [&mut fresh, &mut used] {
            vm::Vm::encode_classic_uma_manager(d, 0xffff_fe00_0040_0000, 35, 0xffff_fe00_0041_0000);
        }
        checks!(fresh[..] == used[..], ok!(fresh.get(0x98..)).iter().all(|&b| b == 0));
        check_words!(rd32, &fresh; 0x08 => 35, 0x1c => 16384, 0x24 => 8192, 0x2c => 8192);
        ok!(fresh.resize(0x8000, 0, GFP_KERNEL)); ok!(used.resize(0x8000, 0xee, GFP_KERNEL));
        vm::Vm::encode_classic_pb_block_list(&mut fresh);
        vm::Vm::encode_classic_pb_block_list(&mut used);
        checks!(fresh[..] == used[..]);
    }

    #[test]
    fn test_classic_reinit_idle_wait() {
        use kernel::time::{Instant, Monotonic};
        let s = Instant::<Monotonic>::now(); vm::Vm::wait_classic_reinit_idle(None);
        checks!(s.elapsed() < vm::CLASSIC_REINIT_IDLE);
        let idle = Instant::<Monotonic>::now(); vm::Vm::wait_classic_reinit_idle(Some(idle));
        checks!(idle.elapsed() >= vm::CLASSIC_REINIT_IDLE);
        let a = Instant::<Monotonic>::now(); vm::Vm::wait_classic_reinit_idle(Some(idle));
        checks!(a.elapsed() < vm::CLASSIC_REINIT_IDLE);
    }

    #[test]
    fn test_classic_quarantine_reclaim() {
        let before_wrap = 0xffff_ff00;
        let fs_done = fw::classic_stamp_done(before_wrap, Some(0));
        checks!(fw::classic_stamp_done(before_wrap, None),
            !fs_done, fw::classic_stamp_done(0, Some(0)),
            fw::classic_stamp_done(0, Some(before_wrap)),
            !fw::classic_stamp_done(0, Some(0x100)),
            !fw::classic_pipe_reclaimable(true, fs_done, 5, 5),
            fw::classic_pipe_reclaimable(true, fs_done, 5, 6));
        checks!(fw::classic_pipe_reclaimable(true, false, 4, 5),
            !fw::classic_pipe_reclaimable(false, false, 4, 5),
            !fw::classic_pipe_reclaimable(true, false, 5, 5),
            fw::classic_pipe_reclaimable(true, true, 5, 5),
            fw::classic_pipe_reclaimable(true, false, 5, 6),
            !fw::classic_pipe_reclaimable(false, true, 5, 6));
    }

    #[test]
    fn test_sksm_kill_hold() {
        use fw::{sksm_kill_now as kill, KillNow::{Beside as B, Hold as H, Now as N}};
        const MS: u64 = 1_000_000;
        let (t, f) = (true, false);
        for (m5, fail, comp, rend, stal, held, tok, press, want) in [
            (f, f, t, f, f, 0, t, f, H), (f, f, t, f, f, 30_000 * MS, t, t, H),
            (f, f, f, t, f, 0, t, f, H), (f, f, f, f, f, 0, t, f, N),
            (f, f, t, t, t, 0, f, f, N), (f, t, f, t, f, 0, f, f, N),
            (f, t, t, f, f, 4_999 * MS, t, f, H), (f, t, t, f, f, 5_000 * MS, t, f, B),
            (f, t, t, f, f, 0, t, t, B), (f, t, t, f, f, 5_000 * MS, f, t, H),
            (t, t, t, t, f, 0, f, f, N), (t, f, t, t, f, 25_999 * MS, t, t, H),
            (t, f, t, t, f, 26_000 * MS, f, f, N),
        ] { eqs!(kill(m5, fail, comp, rend, stal, held, tok, press) => want); }
        let ledger = ok!(kernel::sync::Arc::new(gem::Ledger::new(800, 400), GFP_KERNEL));
        let first = gem::MemReservation::kernel(&ledger, 700); checks!(!ledger.pressed());
        let second = gem::MemReservation::kernel(&ledger, 1); checks!(ledger.pressed());
        drop(second); checks!(!ledger.pressed());
        drop(first); checks!(!gem::Ledger::new(0, 0).pressed());
    }

    #[test] fn test_classic_fw_asc_cached_pte_policy() {
        let attr = |pte: u64| (pte >> 2) & 7;
        let act = fw::CLASSIC_ACTIVITY_PAGE;
        eqs!(
            act => 0x2c000 / kernel::page::PAGE_SIZE,
            fw::classic_priv_cluster_pte(act) => uat::PTE_FW_CACHED_RW,
            fw::classic_priv_cluster_pte(0) => uat::PTE_FW_SHARED_RW,
            fw::classic_priv_cluster_pte(act - 1) => uat::PTE_FW_SHARED_RW,
            fw::classic_priv_cluster_pte(act + 1) => uat::PTE_FW_SHARED_RW,
            fw::classic_boot_reg_pte(0) => uat::PTE_FW_CACHED_RW,
            fw::classic_boot_reg_pte(1) => uat::PTE_FW_SHARED_RW,
            fw::classic_boot_reg_pte(3) => uat::PTE_FW_SHARED_RW,
            attr(uat::PTE_FW_CACHED_RW) => 0,
            attr(uat::PTE_FW_SHARED_RW) => 2,
            shim::classic_vertex_clustering() => -1
        );
        checks!(
            fw::CL_QSTATE_OFF + 0x80 <= fw::CL_PIPE_SCRATCH_BYTES,
            fw::CL_QINFO_OFF + 0x24c0 <= fw::CL_PIPE_CACHED_BYTES,
            fw::CL_R_FS_QSTATE_OFF + 0x80 <= fw::CL_R_GRAPH_BYTES,
            fw::CL_R_FS_FW_STAMP_OFF + 0x80 <= fw::CL_R_TA_FW_STAMP_OFF,
            fw::CL_R_TA_FW_STAMP_OFF + 0x80 <= fw::CL_R_TA_JOB_LIST_OFF,
            fw::CL_R_FS_RING_OFF + 256 * 8 <= fw::CL_R_TA_NOTIFIER_OFF,
            fw::CL_R_TA_NOTIFIER_OFF + 0x600 <= fw::CL_R_FS_NOTIFIER_OFF,
            fw::CL_R_FS_NOTIFIER_OFF + 0x600 <= fw::CL_R_TA_QINFO_OFF,
            fw::CL_R_FS_QINFO_OFF + 0x24c0 <= fw::CL_R_CACHED_BYTES
        );
    }

    #[test] fn test_classic_device_cached_pipes_survive_budget_exhaustion() {
        let mut pool = fw::FwPoolInner::default();
        let desc = CachedFamily::Descriptor;
        let pg = kernel::page::PAGE_SIZE;

        // Reproduce short-lived compute/SCS VM churn exhausting `FW_CACHED_MAX_OBJS`.
        for _ in 0..fw::FW_CACHED_MAX_OBJS {
            checks!(pool.reserve_cached(desc, pg));
            pool.stats.allocated(desc, true);
            pool.retain(kunit_fw_obj(desc, 0, false));
        }
        eqs!(
            pool.cached.total_objs => fw::FW_CACHED_MAX_OBJS,
            pool.cached.desc_bytes => fw::FW_CACHED_MAX_OBJS * pg,
            pool.stats.desc_retained => fw::FW_CACHED_MAX_OBJS
        );
        checks!(
            !pool.reserve_cached(desc, pg),
            !pool.reserve_cached(desc, fw::CL_R_CACHED_BYTES),
            !pool.reserve_cached(desc, fw::CL_R_WORK_TOTAL_BYTES)
        );

        // Device-lifetime Classic render/compute pipe allocations bypass `FwCachedBudget`:
        // their VA allocations succeed without consuming budget or blocking `all_cached_retained`.
        let pair_sizes = [fw::CL_R_CACHED_BYTES, fw::CL_R_WORK_TOTAL_BYTES, 0x8000, 0x8000, 0x8000];
        let mut vas = KVec::new();
        for _ in 0..fw::CLASSIC_RENDER_MAX_PAIRS {
            for sz in pair_sizes {
                checks!(vas.push((ok!(pool.alloc_va(sz)), sz), GFP_KERNEL).is_ok());
            }
        }
        for _ in 0..fw::CLASSIC_COMP_MAX_PIPES {
            checks!(
                vas.push((ok!(pool.alloc_va(fw::CL_PIPE_CACHED_BYTES)), fw::CL_PIPE_CACHED_BYTES),
                    GFP_KERNEL).is_ok()
            );
        }
        let render_pair_bytes = fw::CL_R_CACHED_BYTES + fw::CL_R_WORK_TOTAL_BYTES + 0x8000;
        checks!(
            fw::CLASSIC_RENDER_MAX_PAIRS * render_pair_bytes > fw::FW_CACHED_DESC_MAX_BYTES,
            pool.all_cached_retained()
        );
        eqs!(
            pool.cached.total_objs => fw::FW_CACHED_MAX_OBJS,
            pool.cached.desc_bytes => fw::FW_CACHED_MAX_OBJS * pg,
            vm::classic_pb_ext_index(512) => None,
            vm::classic_pb_ext_index(vm::PB_HEAP_TIER1_BLOCKS) => Some(0),
            vm::classic_pb_ext_index(vm::PB_HEAP_MAX_BLOCKS) => Some(1)
        );

        // Stage A sleep can release all retained ephemeral compute descriptors while device pipes
        // remain live.
        let retained = pool.release_cached();
        eqs!(retained.len() => fw::FW_CACHED_MAX_OBJS, pool.cached.total_objs => 0);
        for (va, sz) in vas { pool.return_va(va, sz); }
    }

    #[test] fn test_m5_comp_cfg_records_fw_cached() {
        use queue::{sksm_comp_cfg_at as at, CompCfgAt};
        let attr = |pte: u64| (pte >> 2) & 7;
        let (cfg, recs, ticks) =
            (fw::FW_OBJ_WC_FW_CACHED_PTE, fw::fw_obj_wc_pte(false), fw::fw_obj_wc_pte(true));
        eqs!(cfg => uat::PTE_FW_CACHED_RW, recs => uat::PTE_FW_SHARED_RW,
            ticks => uat::PTE_GPU_FW_SHARED_RW, attr(cfg) => 0, attr(recs) => 2,
            attr(ticks) => 2, cfg ^ recs => 2 << 2);
        for s in 0..64 {
            eqs!(at(true, s) => CompCfgAt::Cached(s * 0x1000),
                at(false, s) => CompCfgAt::Records(s * 0x2000));
        }
        let mut pool = fw::FwPoolInner::default();
        for _ in 0..fw::SKSM_COMP_GRAPH_SLOTS {
            checks!(pool.reserve_cached(CachedFamily::Descriptor, queue::SKSM_COMP_CFG_BYTES));
        }
        eqs!(pool.cached.desc_bytes => fw::SKSM_COMP_GRAPH_SLOTS * queue::SKSM_COMP_CFG_BYTES);
        checks!(pool.cached.desc_bytes <= fw::FW_CACHED_DESC_MAX_BYTES);
    }

    #[test] fn test_private_residency_gate() {
        let gate = vm::Residency::new();
        let lease = ok!(gate.enter(|| Err(EINVAL)));
        checks!(gate.close_idle().is_none());
        drop(lease);
        eqs!(gate.close_idle() => Some(true), gate.close_idle() => Some(false));
        checks!(gate.closed());
        eqs!(gate.enter(|| Err(ENOMEM)).err() => Some(ENOMEM));
        checks!(gate.closed());
        eqs!(gate.close_idle() => Some(false));
        let retry = ok!(gate.enter(|| {
            checks!(gate.close_idle().is_none());
            gate.reopen();
            Ok(())
        }));
        checks!(!gate.closed(), gate.close_idle().is_none());
        drop(retry);
        eqs!(gate.close_idle() => Some(true));

        /* A scan that moved nothing gives the gate back. */
        gate.finish_idle(true, false);
        checks!(!gate.closed());

        /* PTEs displaced but no page freed: the next submit must still restore. */
        eqs!(gate.close_idle() => Some(true));
        gate.finish_idle(true, true);
        checks!(gate.closed());
        let restored = core::cell::Cell::new(false);
        drop(ok!(gate.enter(|| {
            restored.set(true);
            gate.reopen();
            Ok(())
        })));
        checks!(restored.get(), !gate.closed());

        /* A later scan never opens a gate that an earlier one left shut. */
        eqs!(gate.close_idle() => Some(true), gate.close_idle() => Some(false));
        gate.finish_idle(false, false);
        checks!(gate.closed());
    }

    #[test]
    fn test_private_idle_aliases() {
        const PG: u64 = 0x4000;
        let (base, data, scratch) = (0x1_0000_0000u64, 0x4000_0000u64, 0x8000_0000u64);
        let mut pt = ok!(uat::PgTable::new(core::ptr::null_mut()));
        let mut maps = vm::Mappings::new();
        ok!(maps.reserve(3, GFP_KERNEL));
        ok!(pt.prepare(base, 3 * PG));
        for (n, prot) in [(0, VM_RW | VM_CA), (1, VM_RO), (2, VM_RW)] {
            let va = base + n * PG;
            pt.write_user(va, PG, prot, |_| data);
            maps.insert(va, vm::VmMapping {
                size: PG, bo_offset: n * PG, prot, single_page: false, allow_cont: false,
                evicted: false, kunit_bo_key: 0, _bo: None,
            });
        }
        let flushes = core::cell::Cell::new(0);
        let flush = || flushes.set(flushes.get() + 1);
        maps.displace(&mut pt, scratch, |m| m.bo_offset < 2 * PG, flush);
        let sink = uat::encode_user_pte(scratch, VM_RW);
        eqs!(flushes.get() => 3, pt.lookup(base) => sink, pt.lookup(base + PG) => sink,
            pt.lookup(base + 2 * PG) => uat::encode_user_pte(data, VM_RW),
            ok!(maps.find(base)).1.prot => VM_RW | VM_CA,
            ok!(maps.find(base + PG)).1.prot => VM_RO);
        checks!(ok!(maps.find(base)).1.evicted, !ok!(maps.find(base + 2 * PG)).1.evicted);
        // A failed backing release can be retried without touching scratch.
        maps.displace(&mut pt, scratch + PG, |m| m.bo_offset < 2 * PG, flush);
        eqs!(flushes.get() => 3);
        maps.displace(&mut pt, scratch + PG, |m| m.bo_offset == 2 * PG, flush);
        eqs!(flushes.get() => 5, pt.lookup(base) => sink,
            pt.lookup(base + 2 * PG) => uat::encode_user_pte(scratch + PG, VM_RW));
        pt.unmap_range(base, 3 * PG);
        free_pt(&mut pt);
    }

    #[test] fn test_private_memory_headroom() {
        let gib = 1u64 << 30;
        let ledger = gem::Ledger::new(67 * gib, 50 * gib).with_private_heap(100 * gib);
        let h = |avail| gem::MemHeadroom { avail, swap_free: 0, evictable_anon: 0 };
        // Physical headroom is enforced even below 50% of RAM (no 50%-RAM bypass).
        checks!(
            !ledger.fits(gib, || h(0)),
            ledger.fits(gib, || h(5 * gib)),
            !ledger.fits(51 * gib, || h(52 * gib)),
            ledger.fits(51 * gib, || h(55 * gib)),
        );
    }

    #[test] fn test_private_memory_budget() {
        use kernel::sync::Arc;
        let ledger = ok!(Arc::new(gem::Ledger::new(67, 50).with_private_heap(104), GFP_KERNEL));
        let a = ok!(Arc::new(gem::FileMem::new(), GFP_KERNEL));
        let b = ok!(Arc::new(gem::FileMem::new(), GFP_KERNEL));
        let pinned = ok!(gem::MemReservation::user_pinned(&ledger, 50, &a));
        let private = ok!(gem::MemReservation::private(&ledger, 38, &a, 1));
        eqs!(ledger.capacity => 91, ledger.client_capacity() => 88,
            a.bytes() => (88, 50), a.unreclaimable() => 50,
            gem::MemReservation::private(&ledger, 1, &a, 1).err() => Some(ENOMEM));
        private.update_held(30);
        // Fixed growth is still bounded by 67 - 67/8 even with private room.
        checks!(!ledger.pressed(), ledger.growth_fits(9), !ledger.growth_fits(10));
        private.update_held(38);
        checks!(!ledger.pressed(), ledger.growth_fits(3), !ledger.growth_fits(4));
        eqs!(ledger.device_used() => 88, a.bytes() => (88, 88));
        private.update_held(0);
        // Evicting A preserves its commitment and B's headroom.
        let other = ok!(gem::MemReservation::user_pinned(&ledger, 3, &b));
        eqs!(gem::MemReservation::private(&ledger, 1, &b, 2).err() => Some(ENOMEM),
            gem::MemReservation::user(&ledger, 1, &b).err() => Some(ENOMEM),
            b.bytes() => (3, 3), b.unreclaimable() => 3);
        drop(other);
        private.update_held(4);
        eqs!(ledger.device_used() => 54, a.bytes() => (88, 54));
        drop((private, pinned));
        eqs!(a.bytes() => (0, 0), ledger.device_used() => 0);
        let all_private = ok!(gem::MemReservation::private(&ledger, 88, &b, 2));
        eqs!(gem::MemReservation::user(&ledger, 1, &b).err() => Some(ENOMEM),
            b.unreclaimable() => 0, b.bytes() => (88, 0));
        drop(ok!(gem::MemReservation::private(&ledger, 3, &a, 1)));
        all_private.update_held(88);
        let kernel = gem::MemReservation::kernel(&ledger, 2);
        checks!(!ledger.pressed(), ledger.growth_fits(1), !ledger.growth_fits(2));
        eqs!(ledger.held_bytes() => 88);
        drop((kernel, all_private));
        eqs!(ledger.held_bytes() => 0);
    }

    #[cfg(not(MODULE))]
    #[test] fn test_shmem_oom_rss_attribution() {
        use kernel::mm::{Mm, RssCounter};
        use kernel::sync::{aref::ARef, Arc};
        let pg = chip::PAGE_SIZE as u64;
        // SAFETY: `mm_alloc()` returns a fresh mm with one user count, or NULL.
        let raw = unsafe { kernel::bindings::mm_alloc() };
        checks!(!raw.is_null());
        // SAFETY: `raw` is live until `mmput(raw)` below.
        let mm = ARef::<Mm>::from(unsafe { Mm::from_raw(raw) });
        let ledger = ok!(Arc::new(
            gem::Ledger::new(67 * pg, 50 * pg).with_private_heap(104 * pg),
            GFP_KERNEL,
        ));
        let file = ok!(Arc::new(gem::FileMem::with_mm(Some(mm.clone())), GFP_KERNEL));
        eqs!(mm.rss_counter(RssCounter::Shmem) => 0);

        let priv_res = ok!(gem::MemReservation::private(&ledger, 4 * pg, &file, 1));
        priv_res.update_held(4 * pg);
        eqs!(mm.rss_counter(RssCounter::Shmem) => 4, ledger.held_bytes() => 4 * pg);
        priv_res.update_held(0);
        eqs!(mm.rss_counter(RssCounter::Shmem) => 0, ledger.held_bytes() => 0);
        priv_res.update_held(3 * pg);
        eqs!(mm.rss_counter(RssCounter::Shmem) => 3);
        drop(priv_res);
        eqs!(mm.rss_counter(RssCounter::Shmem) => 0, ledger.held_bytes() => 0);

        let user_res = ok!(gem::MemReservation::user(&ledger, 2 * pg, &file));
        user_res.update_held(2 * pg);
        eqs!(mm.rss_counter(RssCounter::Shmem) => 2);
        drop(user_res);
        eqs!(mm.rss_counter(RssCounter::Shmem) => 0);

        // `user_pinned` (userptr / VM metadata) must not double-count `MM_SHMEMPAGES`.
        let pinned = ok!(gem::MemReservation::user_pinned(&ledger, 3 * pg, &file));
        eqs!(mm.rss_counter(RssCounter::Shmem) => 0);
        drop(pinned);
        eqs!(mm.rss_counter(RssCounter::Shmem) => 0);

        drop(file);
        drop(mm);
        // SAFETY: Drops the initial user count from `mm_alloc()`.
        unsafe { kernel::bindings::mmput(raw) };
    }

    #[test]
    fn test_gem_madvise_purgeable_accounting() {
        use kernel::sync::Arc;
        eqs!(
            core::mem::size_of::<uapi::drm_aurora_gem_madvise>() => 16,
            uapi::drm_aurora_gem_madv_DRM_AURORA_GEM_MADV_WILLNEED => 0,
            uapi::drm_aurora_gem_madv_DRM_AURORA_GEM_MADV_DONTNEED => 1
        );
        let ledger = ok!(Arc::new(gem::Ledger::new(67, 50).with_private_heap(104), GFP_KERNEL));
        let file = ok!(Arc::new(gem::FileMem::new(), GFP_KERNEL));
        let r = ok!(gem::MemReservation::private(&ledger, 32, &file, 7));

        /* Advising DONTNEED before pages populate reports 0 purgeable, then tracks residency. */
        r.set_madv_locked(1);
        eqs!(file.purgeable() => 0);
        r.update_held(32);
        eqs!(file.purgeable() => 32);

        /* WILLNEED clears purgeable while retaining residency; DONTNEED restores it. */
        r.set_madv_locked(0);
        eqs!(file.purgeable() => 0, file.bytes() => (32, 32));
        r.set_madv_locked(1);
        eqs!(file.purgeable() => 32);

        /* Purging clears purgeable and ignores later DONTNEED/WILLNEED flips. */
        r.set_madv_locked(-1);
        r.update_held(0);
        eqs!(file.purgeable() => 0, file.bytes() => (32, 0));
        r.set_madv_locked(1);
        r.update_held(16);
        eqs!(file.purgeable() => 0);
        drop(r);
        eqs!(file.purgeable() => 0, file.bytes() => (0, 0));

        /* Residency::note_evicted() closes the gate even with an active lease. */
        let gate = vm::Residency::new();
        let lease = ok!(gate.enter(|| Err(EINVAL)));
        checks!(!gate.closed());
        gate.note_evicted();
        checks!(gate.closed());
        drop(lease);
        let restored = core::cell::Cell::new(false);
        let lease2 = ok!(gate.enter(|| {
            restored.set(true);
            gate.reopen();
            Ok(())
        }));
        checks!(restored.get(), !gate.closed());
        drop(lease2);
    }

    /// What the kernel grows for one client stops at the client limit, whatever others hold.
    #[test] fn test_mem_ledger_grown() {
        use kernel::sync::Arc;
        let mib = 1u64 << 20;
        let ledger = ok!(Arc::new(
            gem::Ledger::new(67 * mib, 50 * mib).with_private_heap(100 * mib), GFP_KERNEL));
        let (a, b) = (ok!(Arc::new(gem::FileMem::new(), GFP_KERNEL)),
            ok!(Arc::new(gem::FileMem::new(), GFP_KERNEL)));
        let grow = |file, bytes, free| {
            gem::MemReservation::grown(&ledger, bytes, file, || gem::MemHeadroom {
                avail: free,
                swap_free: 0,
                evictable_anon: 0,
            })
        };
        let own = ok!(gem::MemReservation::user(&ledger, 20 * mib, &a));
        // Even below 50% RAM, physical headroom is enforced: avail=0 refuses 30 MiB.
        eqs!(grow(&a, 30 * mib, 0).err() => Some(ENOMEM), ledger.refused_count() => 1);
        let first = ok!(grow(&a, 30 * mib, 40 * mib));
        eqs!((a.grown(), a.unreclaimable()) => (30 * mib, 20 * mib),
            ledger.totals() => (20 * mib, 30 * mib));
        /* Past half of RAM in all, a large one must leave the reserve of 3 MiB. */
        eqs!(grow(&a, 10 * mib, 11 * mib).err() => Some(ENOMEM), ledger.refused_count() => 2);
        let second = ok!(grow(&a, 20 * mib, 100 * mib));
        eqs!(grow(&a, 1, 100 * mib).err() => Some(ENOMEM), ledger.refused_count() => 3);
        /* The reserve is for a small client, as far as memory is there at all. */
        eqs!(grow(&b, 2 * mib, 2 * mib - 1).err() => Some(ENOMEM),
            grow(&b, 4 * mib, 6 * mib).err() => Some(ENOMEM));
        drop(ok!(grow(&b, 2 * mib, 2 * mib)));
        let other = ok!(grow(&b, 2 * mib, 100 * mib));
        eqs!((a.grown(), b.grown()) => (50 * mib, 2 * mib),
            ledger.totals() => (20 * mib, 52 * mib));
        drop((first, other));
        eqs!((a.grown(), b.grown()) => (20 * mib, 0), ledger.totals() => (20 * mib, 20 * mib));
        drop((second, own));
        eqs!(a.grown() => 0, ledger.totals() => (0, 0));
    }

    #[test] fn test_mem_ledger_unreclaimable() {
        use kernel::sync::Arc;
        let page = 1u64 << 14;
        eqs!(gem::pct_of(16 << 30, gem::CLIENT_UNRECLAIMABLE_PCT) => 8 << 30,
            gem::pct_of(199, gem::CLIENT_UNRECLAIMABLE_PCT) => 99,
            gem::pct_of(100 * page, gem::UNRECLAIMABLE_PCT) => 67 * page);
        let ledger = ok!(Arc::new(gem::Ledger::new(67 * page, 50 * page), GFP_KERNEL));
        let (a, b) = (ok!(Arc::new(gem::FileMem::new(), GFP_KERNEL)),
            ok!(Arc::new(gem::FileMem::new(), GFP_KERNEL)));
        let a1 = ok!(gem::MemReservation::user(&ledger, 50 * page, &a));
        assert_eq!(ledger.refused_count(), 0);
        let client_ref = gem::MemReservation::user_checked(&ledger, page, &a).err();
        assert_eq!(
            client_ref,
            Some(gem::Refusal {
                bytes: page,
                used: 50 * page,
                limit: 50 * page,
                kernel: None,
            })
        );
        assert!(!client_ref.unwrap().is_device());
        assert!(!client_ref.unwrap().overflow());
        assert_eq!(
            gem::MemReservation::user(&ledger, page, &a).err(),
            Some(ENOMEM)
        );
        assert_eq!(ledger.refused_count(), 1);
        assert_eq!(
            (a.unreclaimable(), ledger.totals()),
            (50 * page, (50 * page, 0))
        );
        assert_eq!(a.bytes(), (50 * page, 0));
        let b1 = ok!(gem::MemReservation::user(&ledger, 17 * page, &b));
        let dev_ref = gem::MemReservation::user_checked(&ledger, page, &b).err();
        assert_eq!(
            dev_ref,
            Some(gem::Refusal {
                bytes: page,
                used: 67 * page,
                limit: 67 * page,
                kernel: Some(0),
            })
        );
        assert!(dev_ref.unwrap().is_device());
        assert_eq!(b.unreclaimable(), 17 * page);
        assert_eq!(
            gem::MemReservation::user(&ledger, page, &b).err(),
            Some(ENOMEM)
        );
        assert_eq!(ledger.refused_count(), 2);
        assert_eq!(b.unreclaimable(), 17 * page);
        drop(b1);
        let k = gem::MemReservation::kernel(&ledger, 80 * page);
        eqs!(ledger.totals() => (50 * page, 80 * page), ledger.device_used() => 130 * page);
        let b2 = ok!(gem::MemReservation::user(&ledger, 17 * page, &b));
        eqs!(ledger.totals() => (67 * page, 80 * page), b.unreclaimable() => 17 * page);
        let k2 = gem::MemReservation::kernel(&ledger, page);
        let dev_k_ref = gem::MemReservation::user_checked(&ledger, page, &b).err();
        assert_eq!(
            dev_k_ref,
            Some(gem::Refusal {
                bytes: page,
                used: 67 * page,
                limit: 67 * page,
                kernel: Some(81 * page),
            })
        );
        assert_eq!(
            gem::MemReservation::user(&ledger, page, &b).err(),
            Some(ENOMEM)
        );
        assert_eq!(ledger.refused_count(), 3);
        let ovf = gem::MemReservation::user_checked(&ledger, u64::MAX, &a).err();
        assert!(ovf.is_some());
        assert!(ovf.unwrap().overflow());
        assert_eq!(a.unreclaimable(), 50 * page);
        drop((b, b2, gem::MemReservation::none(), k, k2)); eqs!(ledger.totals() => (50 * page, 0));
        drop(a1); eqs!(ledger.totals() => (0, 0), (a.unreclaimable(), a.bytes()) => (0, (0, 0)));
    }

    #[test]
    fn test_internal_bo_reservation_enforces_client_limit() {
        use kernel::sync::Arc;
        let pg = chip::PAGE_SIZE as u64;
        let ring = chip::MAX_RING_BYTES as u64;
        let per_queue = ring + pg;
        let ledger = ok!(Arc::new(
            gem::Ledger::new(4 * per_queue, 2 * per_queue),
            GFP_KERNEL,
        ));
        let file = ok!(Arc::new(gem::FileMem::new(), GFP_KERNEL));
        let (r1_sz, r1) = ok!(gem::internal_bo_reservation(chip::MAX_RING_BYTES as usize, &ledger, &file));
        let (p1_sz, p1) = ok!(gem::internal_bo_reservation(chip::PAGE_SIZE, &ledger, &file));
        let (_r2_sz, r2) = ok!(gem::internal_bo_reservation(chip::MAX_RING_BYTES as usize, &ledger, &file));
        let (_p2_sz, p2) = ok!(gem::internal_bo_reservation(chip::PAGE_SIZE, &ledger, &file));
        eqs!(
            (r1_sz as u64, p1_sz as u64) => (ring, pg),
            (file.unreclaimable(), ledger.totals()) => (2 * per_queue, (2 * per_queue, 0))
        );
        /* A third max-size queue ring exceeds the process client_limit. */
        eqs!(
            gem::internal_bo_reservation(chip::MAX_RING_BYTES as usize, &ledger, &file).err()
                => Some(ENOMEM),
            gem::internal_bo_reservation(0, &ledger, &file).err() => Some(EINVAL),
            file.unreclaimable() => 2 * per_queue
        );
        drop((r1, p1));
        eqs!((file.unreclaimable(), ledger.totals()) => (per_queue, (per_queue, 0)));
        let (_r3_sz, r3) = ok!(gem::internal_bo_reservation(chip::MAX_RING_BYTES as usize, &ledger, &file));
        drop((r2, p2, r3));
        eqs!((file.unreclaimable(), ledger.totals()) => (0, (0, 0)));
    }

    #[test] fn test_classic_lease_on_worker() {
        use fw::{classic_pair_pick as pick, classic_pair_ready as ready, pair_lease, PairLease::*};
        use vm::classic_ready_inline as inline;
        const U: u64 = 7;
        eqs!(ready(&[Owned(0)], U) => Some(0), ready(&[Owned(U)], U) => Some(0),
            ready(&[New], U) => None, ready(&[Owned(3)], U) => None,
            ready(&[Taken, New, Owned(3)], U) => None,
            ready(&[New, Owned(3), Owned(0)], U) => Some(2),
            pair_lease(None) => New, pair_lease(Some(0)) => Owned(0),
            pair_lease(Some(3)) => Owned(3), pick(&[New, Owned(3)], U) => Some((0, false)),
            pick(&[Owned(3), New], U) => Some((0, true)), pick(&[Taken, Taken], U) => None);
        checks!(inline(true, true, false), !inline(true, false, false),
            !inline(false, false, false));
    }

    #[test] fn test_classic_cached_pair_trim() {
        use fw::{cached_pair_step as step, CachedPairStep::*, CLASSIC_RENDER_TRIM_IDLE as TRIM};
        use kernel::time::Delta;
        use vm::CLASSIC_REINIT_IDLE as REINIT;
        let ms = Delta::from_millis;
        let clean = |idle: i64| Some((0u64, ms(idle)));
        let dirty = |idle: Delta| Some((7u64, idle));
        eqs!(TRIM => ms(5000), step(&[], true) => Wait(None),
            step(&[None, None], true) => Wait(None),
            step(&[clean(60_000)], true) => Trim(0),
            step(&[None, clean(60_000)], true) => Trim(1),
            step(&[clean(0), clean(4000)], true) => Wait(Some(ms(1000))),
            step(&[clean(0), clean(5000)], true) => Trim(1),
            step(&[clean(9000), None, clean(6000), clean(7000)], true) => Trim(2),
            step(&[clean(0), clean(6000)], false) => Wait(Some(TRIM)),
            step(&[clean(0), clean(1000)], false) => Wait(Some(ms(4000))),
            step(&[dirty(ms(0))], true) => Wait(Some(REINIT)),
            step(&[dirty(REINIT)], false) => Scrub(0),
            step(&[dirty(TRIM), clean(9000)], true) => Scrub(0),
            step(&[clean(0), clean(9000), dirty(REINIT)], true) => Scrub(2),
            step(&[dirty(REINIT - ms(1)), clean(0), clean(4999)], true) => Wait(Some(ms(1))));
    }

    #[test] fn test_classic_warm_pair_release() {
        use fw::{cached_pair_step as step, CachedPairStep::*, PairLease};
        use kernel::time::Delta;
        let ms = Delta::from_millis;
        let clean = |idle| Some((0u64, ms(idle)));
        eqs!(fw::WARM_POOL_IDLE => ms(30_000),
            step(&[clean(29_999), clean(200)], true) => Wait(Some(ms(1))),
            fw::classic_pair_pick(&[PairLease::Taken, PairLease::Owned(0)], 42) => Some((1, false)),
            step(&[None, None], true) => Wait(None),
            step(&[None, Some((42, vm::CLASSIC_REINIT_IDLE))], true) => Scrub(1),
            step(&[None, clean(50)], true) => Wait(Some(ms(29_950))),
            step(&[None, clean(29_999)], true) => Wait(Some(ms(1))),
            step(&[None, clean(30_000)], false) => Wait(Some(fw::CLASSIC_RENDER_TRIM_IDLE)),
            step(&[None, clean(30_000)], true) => Trim(1),
            step(&[None, None], true) => Wait(None));
    }

    #[test] fn test_classic_reclaim_shared_render_pair() {
        let prep = ok!(KBox::pin_init(kernel::new_mutex!(()), GFP_KERNEL));
        let slot = ok!(KBox::pin_init(kernel::new_mutex!(None::<(bool, bool)>), GFP_KERNEL));
        let drained = || vm::classic_render_drained(&prep, &slot, |&(ta, fs)| ta && fs);
        checks!(drained());
        for state in [(true, false), (false, true), (true, true)] {
            *slot.lock() = Some(state);
            eqs!(drained() => state.0 && state.1);
        }
        let pair = slot.lock();
        checks!(!drained());
        drop(pair);
        // Last queue dropped its count and took the pipe, but has not yet
        // published whether it needed to quarantine the VM.
        let guard = prep.lock();
        *slot.lock() = None;
        checks!(!drained());
        drop(guard);
        checks!(drained());
    }

    #[test] fn test_classic_open_pair_step() {
        use kernel::time::Delta;
        use vm::OpenPairStep::{self, *};
        let ms = Delta::from_millis;
        let step = |pool, since| OpenPairStep::new(pool, ms(since), fw::WARM_POOL_IDLE);
        eqs!(step(false, 60_000) => Skip, step(true, 0) => Wait(ms(30_000)),
            step(true, 29_999) => Wait(ms(1)), step(true, 30_000) => Trim,
            Skip.earliest(Skip) => Skip, Skip.earliest(Wait(ms(7))) => Wait(ms(7)),
            Wait(ms(7)).earliest(Skip) => Wait(ms(7)),
            Wait(ms(7)).earliest(Wait(ms(3))) => Wait(ms(3)));
    }

    #[test] fn test_classic_hold_idle_pair() {
        use vm::{hold_idle_pair as hold, Residency};
        let gate = Residency::new();
        let prep = ok!(KBox::pin_init(kernel::new_mutex!(()), GFP_KERNEL));
        // A submit that has prepared the pair and not yet published on it holds a lease.
        let submit = ok!(gate.enter(|| Err(EINVAL)));
        checks!(hold(&gate, &prep, || true).is_none(), !gate.closed());
        drop(submit);
        // A pair with work, or one being prepared or returned, stays.
        checks!(hold(&gate, &prep, || false).is_none(), !gate.closed());
        let preparing = prep.lock();
        checks!(hold(&gate, &prep, || true).is_none(), !gate.closed());
        drop(preparing);
        // Submits wait at the gate during the check, and for the preparation lock after it.
        let held = hold(&gate, &prep, || gate.closed());
        checks!(held.is_some(), !gate.closed(), prep.try_lock().is_none());
        drop(held);
        checks!(prep.try_lock().is_some());
        // Buffers evicted earlier are still to be restored by the next submit.
        eqs!(gate.close_idle() => Some(true));
        checks!(hold(&gate, &prep, || true).is_some(), gate.closed());
    }

    #[test] fn test_classic_kick_during_preparation() {
        use core::sync::atomic::{AtomicBool, Ordering};
        use vm::{kick_lease, prepare_unlocked};
        let m = ok!(KBox::pin_init(kernel::new_mutex!(None::<u32>), GFP_KERNEL));
        let prep = AtomicBool::new(false);
        eqs!(kick_lease(&m, &prep, |s| s.is_some()) => Some(false));
        let (mut free, mut kick) = (false, Some(true));
        let r = prepare_unlocked(&m, &prep, |s| s.is_none(), |taken| {
            free = m.try_lock().is_some();
            kick = kick_lease(&m, &prep, |s| s.is_some());
            (Some(taken.map_or(1, |t| t + 1)), Ok(()))
        }, |s| if s.is_some() { Ok(()) } else { Err(ENODEV) });
        checks!(free, !prep.load(Ordering::Acquire));
        eqs!(kick => None, r => Ok(()), kick_lease(&m, &prep, |s| *s) => Some(Some(1)));
        let (mut done, mut marked) = (false, true);
        let r = prepare_unlocked(&m, &prep, |s| s.is_none(),
            |t| { done = true; (t, Ok(())) },
            |_| { marked = prep.load(Ordering::Acquire); Ok(()) });
        checks!(!done, !marked);
        eqs!(r => Ok(()));
        *m.lock() = None;
        let r = prepare_unlocked(
            &m, &prep, |s| s.is_none(), |_| (Some(5), Err(ENOMEM)), |_| Ok(()),
        );
        checks!(!prep.load(Ordering::Acquire));
        eqs!(r => Err(ENOMEM), *m.lock() => Some(5));
    }

    #[test] fn test_classic_recovery_scrub_on_worker() {
        use vm::{classic_ready_inline as inline, classic_recovery_scrub as pending};
        checks!(!pending(3, 3, 3), inline(true, true, pending(3, 3, 3)), pending(3, 3, 4),
            !inline(true, true, pending(3, 3, 4)), !inline(true, false, pending(3, 3, 4)),
            !pending(3, 4, 4), inline(true, true, pending(3, 4, 4)),
            !pending(4, 3, 4), pending(3, 4, 5));
    }

    #[test] fn test_kept_gate_error_is_not_the_commands() {
        use kernel::dma_fence::RawDmaFence;
        use queue::next_wait;
        let slot = stamp_slot!(6);
        let (pending, _) = ok!(slot.push(true));
        let failed_gate = ok!(shim::OutFence::new()).arm(&[core::ptr::null_mut()], Some(EIO));
        let failed_input = ok!(shim::OutFence::new()).arm(&[core::ptr::null_mut()], Some(EIO));
        checks!(shim::fence_is_signaled(failed_gate.raw()));
        let (mut gate, mut waits, mut failed) = (Some(pending.clone()), KVec::new(), false);
        eqs!(next_wait(&mut gate, &mut waits, &mut failed).map(|f| f.raw()) => Some(pending.raw()));
        checks!(!failed);
        gate = Some(failed_gate);
        checks!(next_wait(&mut gate, &mut waits, &mut failed).is_none(), gate.is_none(), !failed,
            waits.push(failed_input, GFP_KERNEL).is_ok(),
            next_wait(&mut gate, &mut waits, &mut failed).is_none(), waits.is_empty(), failed);
        slot.abort_all(ECANCELED);
    }

    #[test] fn test_kept_kicks_unbounded() {
        let mut f: crate::queue::Fifo<u32> = crate::queue::Fifo::new();
        let push = |f: &mut crate::queue::Fifo<u32>, v| {
            ok!(f.reserve()); checks!(f.push_back(v).is_ok());
        };
        checks!(f.is_empty(), f.pop_front().is_none());
        for i in 0..1000u32 { push(&mut f, i); }
        for i in 0..500u32 { eqs!(f.pop_front() => Some(i)); }
        f.put_back(499); eqs!(f.first().copied() => Some(499));
        if let Some(v) = f.first_mut() { *v = 498; }
        eqs!(f.pop_front() => Some(498));
        for i in 1000..1600u32 { push(&mut f, i); }
        for i in 500..1600u32 { eqs!(f.pop_front() => Some(i)); }
        checks!(f.is_empty()); ok!(f.reserve()); checks!(f.push_front(7).is_ok()); push(&mut f, 8);
        eqs!(f.pop_front() => Some(7), f.pop_front() => Some(8)); checks!(f.is_empty());
    }

    #[test]
    fn test_kept_producer_is_waited_for_in_firmware() {
        use kernel::dma_fence::RawDmaFence;
        use queue::{next_wait, publication_waits as pub_w, settle_inputs as settle, FwWaits};
        use shim::fence_is_signaled as is_sig;
        const VM: u32 = 3;
        let slot = stamp_slot!(6);
        let ((child, _), kept) = (ok!(slot.push(true)), ok!(shim::OutFence::new()).defer());
        fence::export_source(&child, c4_fw_src(6, 0x41, VM));
        shim::out_keep(&kept, VM, 0x1000, 1);
        let (mut fw, mut waits) = (FwWaits::new(), KVec::new());
        checks!(shim::out_published(&kept, VM + 1).is_none(), !fw.adopt(&kept, VM, false),
            ok!(pub_w(&kept, VM, false, &mut waits, GFP_KERNEL)));
        let published = ok!(waits.as_slice().first()).clone();
        let (mut inputs, mut failed, mut before) = (KVec::new(), false, KVec::new());
        ok!(inputs.push(kept.clone(), GFP_KERNEL));
        settle(&mut inputs, &mut before, &mut failed, true, false, &mut fw, VM, 0);
        checks!(!is_sig(published.raw()), !fw.untaken());
        eqs!((before.len(), inputs.len()) => (1, 1));
        shim::out_resolve(&kept, &[child.raw()], None);
        checks!(is_sig(published.raw()), shim::out_published(&kept, VM).is_none());
        let (mut after, mut fw2, mut host) = (KVec::new(), FwWaits::new(), KVec::new());
        settle(&mut inputs, &mut after, &mut failed, true, false, &mut fw, VM, 0);
        checks!(after.is_empty(), fw.untaken(), !failed);
        settle(&mut inputs, &mut host, &mut failed, false, false, &mut fw2, VM, 0);
        eqs!((host.len(), inputs.len()) => (1, 0));
        let (dropped, mut waits) = (ok!(shim::OutFence::new()).defer(), KVec::new());
        shim::out_keep(&dropped, VM, 0x1000, 2);
        checks!(ok!(pub_w(&dropped, VM, false, &mut waits, GFP_KERNEL)));
        shim::out_resolve(&dropped, &[], Some(ECANCELED));
        let mut gate = None;
        checks!(next_wait(&mut gate, &mut waits, &mut failed).is_none(), failed);
        slot.abort_all(ECANCELED);
    }

    #[test]
    fn test_classic_kick_never_maps() {
        use vm::classic_ready_inline as i;
        checks!(i(true, true, false), !i(true, false, false),
            !i(false, false, false), !i(false, true, false));
    }

    #[test]
    fn test_classic_uma_seed_in_place() {
        use vm::classic_uma_seed_qword as q;
        const GVA: u64 = 0x70_0400_0000;
        eqs!(q(false, 0, GVA) => GVA, q(false, 1, GVA) => GVA + 0x1000,
            q(false, 8191, GVA) => GVA + 8191 * 0x1000, q(false, 8192, GVA) => 0,
            q(false, 0x20000 / 8 - 1, GVA) => 0, q(true, 0, GVA) => (1u64 << 61) | GVA,
            q(true, 1, GVA) => 0, q(true, 8, GVA) => (1u64 << 61) | (GVA + 0x20_0000),
            q(true, 15 * 8, GVA) => (1u64 << 61) | (GVA + 15 * 0x20_0000),
            q(true, 16 * 8, GVA) => 0);
    }

    #[test]
    fn test_classic_pass_slot_on_worker() {
        use vm::classic_slot_gate as gate;
        checks!(matches!(gate(Some(shim::fence_stub()), true), Some(Some(_))),
            matches!(gate(Some(shim::fence_stub()), false), Some(Some(_))),
            matches!(gate(None, true), Some(None)), gate(None, false).is_none());
    }

    #[test]
    fn test_mem_chunk_fallback() {
        use shim::{chunk_order as ord, fill_chunks as fill};
        eqs!(ord(1, 6) => 0, ord(64, 6) => 6, ord(63, 6) => 5, ord(100, 0) => 0);
        let run = |pages: usize, max_ok: u32| {
            let (mut seen, mut n) = ([0u32; 16], 0usize);
            let res = fill(pages, 6, |o| {
                if let Some(s) = seen.get_mut(n) { *s = o; }
                n += 1; if o > max_ok { Err(ENOMEM) } else { Ok(()) }
            });
            (res, seen, n)
        };
        let (((c1, s1, _), (c2, s2, n2)), mut tries) = ((run(100, u32::MAX), run(20, 2)), 0u32);
        let failed = fill(64, 6, |_| { tries += 1; Err(EINVAL) });
        eqs!(c1 => Ok(3), &s1[..3] => &[6, 5, 2][..], c2 => Ok(5), n2 => 7,
            &s2[..7] => &[4, 3, 2, 2, 2, 2, 2][..], fill(3, 6, |_| Err(ENOMEM)) => Err(ENOMEM),
            failed => Err(EINVAL), tries => 1);
    }

    #[test]
    fn test_mem_chunk_no_direct_reclaim() {
        for acc in [false, true] {
            for o in 0..=shim::MEM_CHUNK_MAX_ORDER {
                eqs!(shim::mem_chunk_gfp(o, acc) => [o == 0, true, true, acc, o != 0]);
            }
        }
    }

    #[test]
    fn test_pinned_pages_free_order() {
        use core::cell::Cell;
        struct Bulk<'a>(&'a Cell<u32>, &'a Cell<u32>);
        impl Drop for Bulk<'_> {
            fn drop(&mut self) { self.1.set(self.0.get()); self.0.set(self.0.get() + 1); }
        }
        let (step, unmapped, freed) = (Cell::new(1u32), Cell::new(0u32), Cell::new(0u32));
        queue::release_after_unmap(
            || { unmapped.set(step.get()); step.set(step.get() + 1); }, Bulk(&step, &freed));
        let live = shim::mem_live();
        let mem = ok!(kernel::sync::Arc::new(
            ok!(shim::PinnedPages::new(core::ptr::null_mut(), 4 * chip::PAGE_SIZE)), GFP_KERNEL));
        eqs!((unmapped.get(), freed.get()) => (1, 2), shim::mem_live() => live + 1);
        let job = mem.clone();
        queue::release_after_unmap(|| (), mem); eqs!(shim::mem_live() => live + 1);
        drop(job); eqs!(shim::mem_live() => live);
    }

    #[test]
    fn test_pinned_pages_zeroed() {
        let pg = chip::PAGE_SIZE;
        for _ in 0..2 {
            let mem = ok!(shim::PinnedPages::new_mapped(core::ptr::null_mut(), 5 * pg));
            let cpu = ok!(mem.cpu());
            // SAFETY: `new_mapped` maps all `5 * pg` bytes at `cpu` while `mem` lives.
            let at = |i: usize| unsafe { core::ptr::read_volatile(cpu.add(i)) };
            eqs!((0..5 * pg).filter(|&i| at(i) != 0).count() => 0);
            checks!(mem.write(pg - 2, &[0xa5; 4]).is_ok());
            eqs!([at(pg - 2), at(pg - 1), at(pg), at(pg + 1)] => [0xa5; 4]);
            checks!(mem.zero(pg - 1, 2).is_ok());
            eqs!([at(pg - 2), at(pg - 1), at(pg), at(pg + 1)] => [0xa5, 0, 0, 0xa5],
                mem.size() => 5 * pg, ok!(mem.range(pg, 2 * pg)).len() => 2);
            checks!(mem.write(5 * pg - 1, &[1, 2]).is_err(), mem.range(1, pg).is_err(),
                mem.range(4 * pg, 2 * pg).is_err(), mem.write(0, &[0x5a; 64]).is_ok());
        }
    }

    #[test]
    fn test_wn_words_per_context() {
        let mut table = vm::WnTable::new();
        let contexts = [queue::WnWords::new(), queue::WnWords::new()];
        let (mut newest, mut held) = ([[0u32; 64]; 2], [usize::MAX; 4]);
        for i in 0..(64 * 6 + 5) {
            let c = usize::from(i % 3 == 2);
            let (idx, word) = ok!(ok!(contexts.get(c)).claim_with(|owner, next| table.claim_for(owner, next)));
            let last = ok!(newest.get_mut(c).and_then(|n| n.get_mut(idx)));
            eqs!(idx => (word & 63) as usize);
            checks!(idx < vm::SKSM_WN_COUNT, word >= 0x40, !held.contains(&idx), word > *last);
            *last = word;
            let [oldest, a, b, d] = held; table.release(oldest); held = [a, b, d, idx];
        }
        checks!(ok!(newest.first()).iter().any(|&w| w >= 0x100));
    }

    #[test]
    fn test_wn_table_quarantine_retains_slots_without_dangling_lease() {
        let mut table = vm::WnTable::new();
        let owner_a = queue::WnWords::new();
        let owner_b = queue::WnWords::new();
        let comp = 0u32;
        let slot_a = stamp_slot!(44);
        let (idx_a, _) = ok!(owner_a.claim_with(|o, next| table.claim_for(o, next)));
        table.set_lease_for_test(
            idx_a,
            vm::WnLease {
                slot: core::ptr::from_ref(&*slot_a),
                stamp: 1,
                comp: core::ptr::from_ref(&comp),
                min_comp: 1,
                open: false,
            },
        );
        checks!(table.is_claimed_for_test(idx_a), table.has_lease_for_test(idx_a));

        /* Quarantining detaches the raw StampSlot pointer immediately while keeping idx_a held. */
        table.quarantine_of(core::ptr::from_ref(&*slot_a), 44);
        drop(slot_a);
        checks!(table.is_claimed_for_test(idx_a), !table.has_lease_for_test(idx_a));

        /* Another queue on the same VM must not reclaim the quarantined slot idx_a. */
        for _ in 0..8 {
            let (idx_b, _) = ok!(owner_b.claim_with(|o, next| table.claim_for(o, next)));
            checks!(idx_b != idx_a);
            table.release(idx_b);
        }
        checks!(table.is_claimed_for_test(idx_a));

        /* Releasing quarantine for an unrelated QID keeps idx_a claimed; QID 44 frees it. */
        table.release_quarantined(45);
        checks!(table.is_claimed_for_test(idx_a));
        table.release_quarantined(44);
        checks!(!table.is_claimed_for_test(idx_a));
    }

    #[test]
    fn test_classic_pair_map_cost() {
        let (p, pages) = (core::ptr::null_mut(), vm::CLASSIC_RENDER_POOL_BYTES / 16384);
        let (mut pt, mut list) = (ok!(uat::PgTable::new(p)), KVVec::<u64>::new());
        ok!(list.reserve(pages, GFP_KERNEL));
        for i in 0..pages { ok!(list.push(0x8_0000_0000 + (i as u64) * 16384, GFP_KERNEL)); }
        let (va, t0) = (0x70_1000_0000u64, shim::timer_ns());
        let r = pt.map_fw_pages(va, &list, uat::PTE_GPU_SHARED_RW);
        let ns = shim::timer_ns().saturating_sub(t0); checks!(r.is_ok());
        pr_info!("aurora: KUnit: mapping a Classic render pair ({} pages, {} MiB) took {} us\n",
            pages, vm::CLASSIC_RENDER_POOL_BYTES >> 20, ns / 1000);
        let last = va + ((pages - 1) as u64) * 16384;
        eqs!(pt.lookup(va) & uat::PTE_ADDR_MASK => 0x8_0000_0000,
            pt.lookup(last) & uat::PTE_ADDR_MASK => 0x8_0000_0000 + ((pages - 1) as u64) * 16384,
            pt.unmap_range(va, (pages as u64) * 16384) => pages as u64);
        uat::PgTable::free_pt_pages(p, pt.take_freed_pt());
    }

    #[test]
    fn test_memcg_charging() {
        let (cg, before) = (shim::MemCgroup::current(), shim::memcg_active());
        let (inside, nested) = cg.charging(|| {
            let n = shim::MemCgroup::current(); (shim::memcg_active(), n.as_ptr())
        });
        eqs!(inside => cg.as_ptr(), nested => cg.as_ptr(), shim::memcg_active() => before);
        let r = gem::FileMem::new().charging(|| cg.charging(shim::memcg_active) == cg.as_ptr());
        checks!(r); eqs!(shim::memcg_active() => before);
    }

    #[test]
    fn test_classic_render_slot_va_layout() {
        let ranges = &vm::CLASSIC_RENDER_CLIENT_RANGES;
        checks!(vm::CLASSIC_RENDER_SLOTS >= 48);
        checks!(vm::CLASSIC_RENDER_SLOTS * (vm::CLASSIC_MAX_TA_RING_ENTRIES as usize) < 0x100);
        checks!(vm::CLASSIC_RENDER_SLOTS * (vm::CLASSIC_MAX_FS_RING_ENTRIES as usize) < 0x100);
        eqs!(vm::CLASSIC_MAX_FS_RING_ENTRIES => 4);
        checks!(
            vm::Vm::classic_ring_slot_ready(230, 10, 5, 5),
            vm::Vm::classic_ring_slot_ready(230, 10, 10, 5),
            !vm::Vm::classic_ring_slot_ready(230, 10, 15, 5),
            !vm::Vm::classic_ring_slot_ready(251, 0, 0, 5),
            vm::Vm::classic_ring_slot_ready(200, 240, 230, 5),
            !vm::Vm::classic_ring_slot_ready(200, 240, 250, 5),
            !vm::Vm::classic_ring_slot_ready(200, 240, 10, 5),
            vm::Vm::classic_ring_slot_ready(251, 0, 0, 4),
            !vm::Vm::classic_ring_slot_ready(252, 0, 0, 4)
        );
        eqs!(ranges.len() => 6 + vm::CLASSIC_RENDER_SLOTS);
        for s in 0..vm::CLASSIC_RENDER_SLOTS {
            let (base, size) = *ok!(ranges.get(6 + s));
            checks!(
                base >= 0x70_2000_0000,
                size >= 0x28_0000 + vm::CLASSIC_TILEMAP_BYTES as u64,
                base + size <= 0x70_6000_0000
            );
            if s + 1 < vm::CLASSIC_RENDER_SLOTS {
                checks!(base + size <= ok!(ranges.get(7 + s)).0);
            }
        }
        let work_end = fw::CL_R_WORK_BASE_GVA
            + (fw::CLASSIC_RENDER_MAX_PAIRS as u64) * (fw::CL_R_WORK_TOTAL_BYTES as u64);
        checks!(work_end <= 0x70_0400_0000);
    }

    #[test]
    fn test_kept_kicks_of_one_backlog_are_one_leaf() {
        use kernel::dma_fence::{Fence, FenceChain, RawDmaFence};
        use kernel::drm::syncobj::SyncObj;
        use queue::{publication_waits as pub_w, settle_inputs as settle, FwWaits};
        use shim::{fence_is_signaled as is_sig, fence_leaves as leaves, out_resolve as res};
        const VM: u32 = 3;
        const A: u64 = 0x1000;
        const B: u64 = 0x2000;
        let raw = |l: &Option<Fence>| l.as_ref().map(|l| l.raw());
        let mk_tl = |n: u64, keep: &dyn Fn(u64) -> Option<(u64, u64)>| {
            let (tl, mut v) = (Value::value(SyncObj::new_kunit())?, KVec::new());
            for pt in 1..=n {
                let o = Value::value(shim::OutFence::new())?.defer();
                if let Some((bl, seq)) = keep(pt) { shim::out_keep(&o, VM, bl, seq); }
                tl.add_point(Value::value(FenceChain::new())?, &o, pt);
                Value::value(v.push(o, GFP_KERNEL))?;
            }
            let h = Value::value(tl.fence_get())?;
            Some((v, Value::value(Value::value(h.chain_find_seqno(n))?)?))
        };
        let (slot, (kept, point)) = (stamp_slot!(6), ok!(mk_tl(12, &|pt| Some((A, pt)))));
        let (mut fw, mut waits, mut lv) = (FwWaits::new(), KVec::new(), [const { None }; 8]);
        eqs!(leaves(&point, &mut lv) => Some(1), raw(&lv[0]) => Some(ok!(kept.get(11)).raw()));
        checks!(!fw.adopt(&point, VM, false), !fw.untaken(),
            ok!(pub_w(&point, VM, false, &mut waits, GFP_KERNEL)));
        eqs!(waits.len() => 1); let last = ok!(waits.first()).clone();
        let (mut ch, (c, s)) = (KVec::<(Fence, u64)>::new(), ok!(slot.push(true)));
        fence::export_source(&c, c4_fw_src(6, 0x100 + 12, VM));
        res(ok!(kept.get(11)), &[c.raw()], None); ok!(ch.push((c, s), GFP_KERNEL));
        let (mut lv, mut waits) = ([const { None }; 8], KVec::new());
        let want = [Some(ok!(ch.first()).0.raw()), Some(ok!(kept.get(10)).raw())];
        checks!(is_sig(last.raw())); eqs!(leaves(&point, &mut lv) => Some(2));
        checks!(want.contains(&raw(&lv[0])) && want.contains(&raw(&lv[1])),
            !fw.adopt(&point, VM, false), ok!(pub_w(&point, VM, false, &mut waits, GFP_KERNEL)));
        eqs!(waits.len() => 1);
        let mut inputs = KVec::new(); ok!(inputs.push(point.clone(), GFP_KERNEL));
        for i in 0..11usize {
            let (mut before, mut failed, mut fw2) = (KVec::new(), false, FwWaits::new());
            settle(&mut inputs, &mut before, &mut failed, true, false, &mut fw2, VM, 0);
            eqs!((before.len(), inputs.len()) => (1, 1)); checks!(!fw2.untaken(), !failed);
            let (c, s) = ok!(slot.push(true));
            fence::export_source(&c, c4_fw_src(6, 0x100 + i as u64, VM));
            res(ok!(kept.get(i)), &[c.raw()], None); ok!(ch.push((c, s), GFP_KERNEL));
            eqs!(is_sig(ok!(before.first()).raw()) => i == 10);
        }
        let (mut lv, mut after, mut failed) = ([const { None }; 8], KVec::new(), false);
        eqs!(leaves(&point, &mut lv) => Some(1), raw(&lv[0]) => Some(ok!(ch.last()).0.raw()));
        settle(&mut inputs, &mut after, &mut failed, true, false, &mut fw, VM, 0);
        checks!(after.is_empty(), !failed, fw.untaken());
        let (two, point) = ok!(mk_tl(12, &|p| Some(if p % 2 == 0 { (B, p) } else { (A, 13 - p) })));
        let (mut lv, mut pubs) = ([const { None }; 8], KVec::new());
        let want = [Some(ok!(two.get(11)).raw()), Some(ok!(two.first()).raw())];
        eqs!(leaves(&point, &mut lv) => Some(2));
        checks!(want.contains(&raw(&lv[0])) && want.contains(&raw(&lv[1])),
            raw(&lv[0]) != raw(&lv[1]), ok!(pub_w(&point, VM, false, &mut pubs, GFP_KERNEL)));
        eqs!(pubs.len() => 2); checks!(!ok!(pub_w(&point, VM + 1, false, &mut pubs, GFP_KERNEL)));
        eqs!(pubs.len() => 2);
        let (loose, point) = ok!(mk_tl(9, &|_| None));
        let (mut lv, mut waits) = ([const { None }; 8], KVec::new());
        eqs!(leaves(&point, &mut lv) => None);
        checks!(lv.iter().all(Option::is_none),
            !ok!(pub_w(&point, VM, false, &mut waits, GFP_KERNEL)), waits.is_empty());
        for o in Iterator::chain(two.iter(), loose.iter()) { res(o, &[], Some(ECANCELED)); }
        let (mut gate, mut failed) = (None, false);
        checks!(is_sig(point.raw()),
            queue::next_wait(&mut gate, &mut pubs, &mut failed).is_none(), failed);
        drop(ch); slot.abort_all(ECANCELED);
    }

    #[test]
    fn test_cross_queue_multipart_kept_and_deep_timeline() {
        use kernel::dma_fence::{Fence, FenceChain, RawDmaFence};
        use kernel::drm::syncobj::SyncObj;
        use queue::{
            kept_lane_mask, publication_waits as pub_w, settle_inputs as settle, FwWaits,
            KeepPlan, KeepReason, LANE_COMPUTE, LANE_RENDER,
        };
        use shim::{
            fence_is_signaled as is_sig, fence_leaves as leaves, kept_backlog_dominates as dom,
            out_keep_lanes, out_resolve as res,
        };
        const VM: u32 = 5;
        const Q: u64 = 111;
        const R_MASK: u8 = 1 << LANE_RENDER;
        const C_MASK: u8 = 1 << LANE_COMPUTE;
        const BOTH: u8 = R_MASK | C_MASK;

        /* Verify kept_lane_mask across single-part, multi-part single-lane, and mixed kicks. */
        let mut cmd = ring::DecodedCmd::zeroed();
        cmd.end_cons = 64;
        let mut p_rend = KeepPlan::new([true; 2]);
        ok!(p_rend.keep(LANE_RENDER, &cmd, None, (KeepReason::Barrier, 0), None));
        eqs!(kept_lane_mask(&p_rend.parts) => R_MASK);
        let mut p_comp_multi = KeepPlan::new([true; 2]);
        ok!(p_comp_multi.keep(LANE_COMPUTE, &cmd, None, (KeepReason::Barrier, 0), None));
        ok!(p_comp_multi.keep(
            LANE_COMPUTE, &cmd, None, (KeepReason::Barrier, 1), Some(queue::After::Seq(1)),
        ));
        eqs!(p_comp_multi.parts.len() => 2, kept_lane_mask(&p_comp_multi.parts) => C_MASK);
        let mut p_mixed = KeepPlan::new([true; 2]);
        ok!(p_mixed.keep(LANE_RENDER, &cmd, None, (KeepReason::Barrier, 0), None));
        ok!(p_mixed.keep(LANE_COMPUTE, &cmd, None, (KeepReason::Barrier, 1), None));
        eqs!(kept_lane_mask(&p_mixed.parts) => BOTH);

        /* Verify lane-mask domination predicate (including disjoint-lane non-domination). */
        checks!(
            dom(Q, R_MASK, 1, Q, R_MASK, 2),
            dom(Q, C_MASK, 1, Q, C_MASK, 2),
            dom(Q, BOTH, 1, Q, BOTH, 2),
            dom(Q, R_MASK, 1, Q, BOTH, 2),
            dom(Q, C_MASK, 1, Q, BOTH, 2),
            !dom(Q, BOTH, 1, Q, R_MASK, 2),
            !dom(Q, BOTH, 1, Q, C_MASK, 2),
            !dom(Q, R_MASK, 1, Q, C_MASK, 2),
            !dom(Q, C_MASK, 1, Q, R_MASK, 2),
            !dom(Q, BOTH, 2, Q, BOTH, 1),
            !dom(Q, BOTH, 1, Q + 1, BOTH, 2),
            !dom(0, BOTH, 1, 0, BOTH, 2),
        );

        /*
         * Deep M5 cumulative timeline: 3 published hardware slots (comp0, rend0, rend1) +
         * 45 kept kicks wrapped in exported anchor_out containers (> AURORA_FENCE_STACK_MAX=32)
         * mixing 0b11, 0b10, and 0b01 kicks, ending with pt=47 (0b11) and pt=48 (0b10).
         */
        let (comp0, rend0, rend1) = (stamp_slot!(38), stamp_slot!(2), stamp_slot!(4));
        let tl = ok!(SyncObj::new_kunit());
        let mk_src = |qid: u32, ts: u64, render: bool| fence::FwSource {
            qid, ts, render, vm: VM, gen: 0, has_host_ts: true,
        };
        let ((fc0, _), (fr0, _), (fr1, _)) = (
            ok!(comp0.push(true)), ok!(rend0.push(false)), ok!(rend1.push(false)),
        );
        fence::export_source(&fc0, mk_src(38, 0x10, false));
        fence::export_source(&fr0, mk_src(2, 0x20, true));
        fence::export_source(&fr1, mk_src(4, 0x30, true));
        for (pt, f) in [(1u64, &fc0), (2, &fr0), (3, &fr1)] {
            let ao = ok!(shim::OutFence::new()).arm_exported(&[f.raw()], None, pt == 1);
            tl.add_point(ok!(FenceChain::new()), &ao, pt);
        }
        let mut kept = KVec::<Fence>::new();
        for pt in 4..=48u64 {
            let k = ok!(shim::OutFence::new()).defer();
            let lanes = if pt == 47 {
                BOTH
            } else if pt == 48 {
                C_MASK
            } else {
                match pt % 3 { 0 => BOTH, 1 => C_MASK, _ => R_MASK }
            };
            out_keep_lanes(&k, VM, Q, lanes, pt);
            let ao = ok!(shim::OutFence::new()).arm_exported(&[k.raw()], None, false);
            tl.add_point(ok!(FenceChain::new()), &ao, pt);
            ok!(kept.push(k, GFP_KERNEL));
        }
        let point = ok!(ok!(ok!(tl.fence_get()).chain_find_seqno(48)));
        let raw = |l: &Option<Fence>| l.as_ref().map(|l| l.raw());
        let mut lv = [const { None }; 8];
        /* 3 published slots + 2 kept leaves (pt=47 BOTH and pt=48 C_MASK) = 5 <= FW_WAITS (8). */
        eqs!(leaves(&point, &mut lv) => Some(5));
        let k47 = ok!(kept.get(43)).raw();
        let k48 = ok!(kept.get(44)).raw();
        checks!(
            lv[..5].iter().any(|l| raw(l) == Some(k47)),
            lv[..5].iter().any(|l| raw(l) == Some(k48)),
        );
        let (mut waits, mut fw) = (KVec::new(), FwWaits::new());
        checks!(
            !fw.adopt(&point, VM, true),
            ok!(pub_w(&point, VM, true, &mut waits, GFP_KERNEL)),
        );
        eqs!(waits.len() => 2);
        let (w0, w1) = (ok!(waits.first()).clone(), ok!(waits.get(1)).clone());

        /* Resolve all 45 kept kicks in FIFO order with fresh render + compute FwSources. */
        let mut latest_r0 = fr0.clone();
        let mut latest_r1 = fr1.clone();
        for (idx, k) in kept.iter().enumerate() {
            let seq = (idx + 4) as u64;
            let (latest_c, _) = ok!(comp0.push(true));
            fence::export_source(&latest_c, mk_src(38, 0x100 + seq, false));
            if idx % 2 == 0 {
                let (nr0, _) = ok!(rend0.push(false));
                fence::export_source(&nr0, mk_src(2, 0x200 + seq, true));
                latest_r0 = nr0;
            } else {
                let (nr1, _) = ok!(rend1.push(false));
                fence::export_source(&nr1, mk_src(4, 0x300 + seq, true));
                latest_r1 = nr1;
            }
            res(k, &[latest_c.raw(), latest_r0.raw(), latest_r1.raw()], None);
        }
        checks!(is_sig(w0.raw()), is_sig(w1.raw()));

        /* Consumer wakes on publication and turns the 48-submit chain into FW barriers. */
        let (mut inputs, mut after, mut failed) = (KVec::new(), KVec::new(), false);
        ok!(inputs.push(point.clone(), GFP_KERNEL));
        settle(&mut inputs, &mut after, &mut failed, true, true, &mut fw, VM, 0);
        checks!(after.is_empty(), !failed, fw.untaken());
        eqs!(fw.live_count() => 3);
        let mut cdeps = [(0u32, 0u64, 0u64); 8];
        eqs!(fw.take(true, 0, &mut cdeps) => 3);
        checks!(
            cdeps[..3].contains(&(38, 0x100 + 48, 1)),
            cdeps[..3].contains(&(2, 0x200 + 48, 1)),
            cdeps[..3].contains(&(4, 0x300 + 47, 1)),
        );
        let mut rdeps = [(0u32, 0u64, 0u64); 8];
        eqs!(fw.take(false, 0, &mut rdeps) => 3);
        checks!(
            rdeps[..3].contains(&(38, 0x100 + 48, 1)),
            rdeps[..3].contains(&(2, 0x200 + 48, 2)),
            rdeps[..3].contains(&(4, 0x300 + 47, 2)),
        );

        /* Pair-cover: older BOTH (seq 1) is covered by newer R_MASK (seq 2) + C_MASK (seq 3). */
        let tl2 = ok!(SyncObj::new_kunit());
        let (kb, kr, kc) = (
            ok!(shim::OutFence::new()).defer(),
            ok!(shim::OutFence::new()).defer(),
            ok!(shim::OutFence::new()).defer(),
        );
        out_keep_lanes(&kb, VM, Q, BOTH, 1);
        out_keep_lanes(&kr, VM, Q, R_MASK, 2);
        out_keep_lanes(&kc, VM, Q, C_MASK, 3);
        for (pt, f) in [(1u64, &kb), (2, &kr), (3, &kc)] {
            tl2.add_point(ok!(FenceChain::new()), f, pt);
        }
        let p2 = ok!(ok!(ok!(tl2.fence_get()).chain_find_seqno(3)));
        let mut lv2 = [const { None }; 8];
        eqs!(leaves(&p2, &mut lv2) => Some(2));
        checks!(
            lv2[..2].iter().any(|l| raw(l) == Some(kr.raw())),
            lv2[..2].iter().any(|l| raw(l) == Some(kc.raw())),
            !lv2[..2].iter().any(|l| raw(l) == Some(kb.raw())),
        );
        for f in [&kb, &kr, &kc] { res(f, &[], Some(ECANCELED)); }
        for s in [&comp0, &rend0, &rend1] { s.abort_all(ECANCELED); }
    }

    #[test]
    fn test_cross_queue_r4_negative_and_mutation() {
        use kernel::dma_fence::{Fence, FenceChain, RawDmaFence};
        use kernel::drm::syncobj::SyncObj;
        use queue::{
            publication_waits as pub_w, settle_inputs as settle, FwWaits, LANE_COMPUTE, LANE_RENDER,
        };
        use shim::{fence_leaves as leaves, out_keep_lanes, out_resolve as res};
        const VM: u32 = 7;
        const Q: u64 = 200;
        const R_MASK: u8 = 1 << LANE_RENDER;
        const C_MASK: u8 = 1 << LANE_COMPUTE;
        const BOTH: u8 = R_MASK | C_MASK;

        let (comp, rend0, rend1) = (stamp_slot!(40), stamp_slot!(10), stamp_slot!(12));

        /* R4b negative: compute without COMPUTE_VISIBLE_COMPLETION (no FwSource) is rejected. */
        let (unvis, _) = ok!(comp.push(true));
        let (mut fw, mut waits, mut inputs) = (FwWaits::new(), KVec::new(), KVec::new());
        let mut failed = false;
        checks!(
            !fw.adopt(&unvis, VM, true),
            !ok!(pub_w(&unvis, VM, true, &mut waits, GFP_KERNEL)),
        );
        ok!(inputs.push(unvis.clone(), GFP_KERNEL));
        settle(&mut inputs, &mut waits, &mut failed, true, true, &mut fw, VM, 0);
        eqs!((waits.len(), inputs.len()) => (1, 0));
        checks!(!fw.untaken());

        /* R4d negative: foreign VM fence is rejected even when FwSource is exported. */
        let (foreign, _) = ok!(comp.push(true));
        fence::export_source(&foreign, c4_fw_src(40, 0x55, VM + 1));
        let (mut fw, mut waits) = (FwWaits::new(), KVec::new());
        checks!(
            !fw.adopt(&foreign, VM, true),
            !ok!(pub_w(&foreign, VM, true, &mut waits, GFP_KERNEL)),
        );

        /* R4b negative: has_host_ts source rejected unless consumer declares no_query_access. */
        let (ts_f, _) = ok!(comp.push(true));
        fence::export_source(&ts_f, fence::FwSource {
            qid: 40, ts: 0x66, render: false, vm: VM, gen: 0, has_host_ts: true,
        });
        let mut fw = FwWaits::new();
        checks!(!fw.adopt(&ts_f, VM, false), fw.adopt(&ts_f, VM, true));

        /* R4d negative: stale reset generation is rejected by settled(). */
        checks!(!fw.settled(true, 0, 1));

        /* R4d negative: cancelled middle kept kick (with live in-flight child) in a dominated
         * chain must prevent FW conversion and fall back to host wait, and a cancelled head
         * must propagate ECANCELED through its publication fence. */
        let tl_err = ok!(SyncObj::new_kunit());
        let mut kept_err = KVec::<Fence>::new();
        for pt in 1..=10u64 {
            let k = ok!(shim::OutFence::new()).defer();
            out_keep_lanes(&k, VM, Q, BOTH, pt);
            let ao = ok!(shim::OutFence::new()).arm_exported(&[k.raw()], None, false);
            tl_err.add_point(ok!(FenceChain::new()), &ao, pt);
            ok!(kept_err.push(k, GFP_KERNEL));
        }
        let pt_err = ok!(ok!(ok!(tl_err.fence_get()).chain_find_seqno(10)));
        let mut waits = KVec::new();
        checks!(ok!(pub_w(&pt_err, VM, true, &mut waits, GFP_KERNEL)));
        eqs!(waits.len() => 1);
        let (live_c, _) = ok!(comp.push(true));
        fence::export_source(&live_c, c4_fw_src(40, 0x99, VM));
        for (i, k) in kept_err.iter().enumerate() {
            if i == 4 {
                res(k, &[live_c.raw()], Some(ECANCELED));
            } else {
                let (ok_f, _) = ok!(comp.push(true));
                fence::export_source(&ok_f, c4_fw_src(40, 0x100 + i as u64, VM));
                res(k, &[ok_f.raw()], None);
            }
        }
        let mut lv = [const { None }; 8];
        eqs!(leaves(&pt_err, &mut lv) => None);
        let (mut inputs, mut host_w, mut fw, mut failed) =
            (KVec::new(), KVec::new(), FwWaits::new(), false);
        ok!(inputs.push(pt_err.clone(), GFP_KERNEL));
        settle(&mut inputs, &mut host_w, &mut failed, true, true, &mut fw, VM, 0);
        checks!(!fw.untaken());
        eqs!((host_w.len(), inputs.len()) => (1, 0));

        let head_fail = ok!(shim::OutFence::new()).defer();
        out_keep_lanes(&head_fail, VM, Q, BOTH, 11);
        let mut waits_h = KVec::new();
        checks!(ok!(pub_w(&head_fail, VM, true, &mut waits_h, GFP_KERNEL)));
        res(&head_fail, &[], Some(ECANCELED));
        let (mut gate_h, mut failed_h) = (None, false);
        checks!(queue::next_wait(&mut gate_h, &mut waits_h, &mut failed_h).is_none(), failed_h);

        /* R4a mutation check: disjoint single-lane kept kicks must NOT collapse to 1 leaf. */
        let tl_disjoint = ok!(SyncObj::new_kunit());
        let (kr, kc) = (ok!(shim::OutFence::new()).defer(), ok!(shim::OutFence::new()).defer());
        out_keep_lanes(&kr, VM, Q, R_MASK, 1);
        out_keep_lanes(&kc, VM, Q, C_MASK, 2);
        tl_disjoint.add_point(ok!(FenceChain::new()), &kr, 1);
        tl_disjoint.add_point(ok!(FenceChain::new()), &kc, 2);
        let pt_dj = ok!(ok!(ok!(tl_disjoint.fence_get()).chain_find_seqno(2)));
        let mut lv_dj = [const { None }; 8];
        eqs!(leaves(&pt_dj, &mut lv_dj) => Some(2));
        res(&kr, &[], Some(ECANCELED));
        res(&kc, &[], Some(ECANCELED));

        /* R4a completeness: multi-engine fan-out (2 render pairs + compute) exports all 3 deps. */
        let ((c_ok, _), (r0_ok, _), (r1_ok, _)) = (
            ok!(comp.push(true)), ok!(rend0.push(false)), ok!(rend1.push(false)),
        );
        fence::export_source(&c_ok, c4_fw_src(40, 0x200, VM));
        fence::export_source(&r0_ok, fence::FwSource { render: true, ..c4_fw_src(10, 0x201, VM) });
        fence::export_source(&r1_ok, fence::FwSource { render: true, ..c4_fw_src(12, 0x202, VM) });
        let fanout = ok!(shim::OutFence::new()).arm(&[c_ok.raw(), r0_ok.raw(), r1_ok.raw()], None);
        let mut fw_fan = FwWaits::new();
        checks!(fw_fan.adopt(&fanout, VM, true));
        eqs!(fw_fan.live_count() => 3);
        let mut deps = [(0u32, 0u64, 0u64); 8];
        eqs!(fw_fan.take(true, 0, &mut deps) => 3);

        for s in [&comp, &rend0, &rend1] { s.abort_all(ECANCELED); }
    }

    #[test]
    fn test_kept_backlog_every_arrival_order() {
        use kernel::dma_fence::{Fence, RawDmaFence};
        use shim::{fence_leaves as leaves, out_keep_lanes, out_resolve as res};
        // SAFETY: the caller holds a reference to `f`.
        let refs = |f: &Fence| unsafe {
            core::ptr::read_volatile(&raw const (*f.raw()).refcount.refcount.refs.counter)
        };
        const N: usize = 4;
        for combo in 0..81usize {
            let lanes: [u8; N] =
                core::array::from_fn(|i| ((combo / [1, 3, 9, 27][i]) % 3) as u8 + 1);
            for p in 0..256usize {
                let order: [usize; N] = core::array::from_fn(|i| (p >> (2 * i)) & 3);
                if (0..N).any(|i| !order.contains(&i)) { continue; }
                let mut k: [Option<Fence>; N] = [const { None }; N];
                for (i, s) in k.iter_mut().enumerate() {
                    let f = ok!(shim::OutFence::new()).defer();
                    out_keep_lanes(&f, 3, 5, lanes[i], i as u64 + 1);
                    *s = Some(f);
                }
                let r = |i: usize| k[i].as_ref().map_or(core::ptr::null_mut(), |f| f.raw());
                let all = ok!(shim::OutFence::new())
                    .arm(&[r(order[0]), r(order[1]), r(order[2]), r(order[3])], None);
                let before: [i32; N] = core::array::from_fn(|i| k[i].as_ref().map_or(0, refs));
                let mut lv = [const { None }; 8];
                let n = ok!(leaves(&all, &mut lv));
                let kept: [bool; N] = core::array::from_fn(|i| {
                    lv[..n].iter().flatten().any(|l| l.raw() == r(i))
                });
                let covered = (0..N).all(|i| (0..2).all(|l| {
                    lanes[i] >> l & 1 == 0 || (i..N).any(|j| kept[j] && lanes[j] >> l & 1 != 0)
                }));
                checks!(covered, n <= 2);
                drop(lv);
                let after: [i32; N] = core::array::from_fn(|i| k[i].as_ref().map_or(0, refs));
                checks!(before == after);
                for f in k.iter().flatten() { res(f, &[], None); }
            }
        }

        // Signaled error leaf nested inside an unsignaled AuroraOut must abort the walk.
        let slot_ok = stamp_slot!(90);
        let slot_err = stamp_slot!(91);
        let ((f_live, _), (f_err, _)) = (ok!(slot_ok.push(true)), ok!(slot_err.push(true)));
        slot_err.abort_all(ECANCELED);
        let nested = ok!(shim::OutFence::new()).arm(&[f_err.raw(), f_live.raw()], None);
        let mut lv = [const { None }; 8];
        eqs!(leaves(&nested, &mut lv) => None);
        slot_ok.abort_all(ECANCELED);
    }

    #[test]
    fn test_classic_vm_compute_pipes() {
        use fw::vm_pipe_blocker as blk;
        use kernel::dma_fence::RawDmaFence;
        let ((a, b), none) = ((stamp_slot!(8), stamp_slot!(9)), [0u32; 0]);
        let ((fa, _), (fb, _)) = (ok!(a.push(true)), ok!(b.push(true)));
        let ctx = |f: &kernel::dma_fence::Fence| shim::fence_context_seqno(f.raw()).0;
        let mut act = KVec::new();
        ok!(act.push((1u32, fa.clone()), GFP_KERNEL));
        ok!(act.push((2u32, fb.clone()), GFP_KERNEL));
        eqs!(blk(&act, &none, 1, ctx(&fb), 1).flatten().map(|f| f.raw()) => Some(fa.raw()));
        checks!(blk(&act, &none, 1, ctx(&fa), 1).is_none(),
            blk(&act, &none, 1, ctx(&fb), 2).is_none(),
            blk(&act, &none, 3, ctx(&fb), 1).is_none(),
            matches!(blk(&act, &[3], 3, ctx(&fb), 1), Some(None)),
            blk(&act, &[3], 3, ctx(&fb), 2).is_none());
        for s in crate::chip::CHIPS.iter().filter(|s| s.is_classic()) {
            let expected = if s.is_classic_g15() && s.is_multicluster_host_block() { 1 } else { 2 };
            eqs!(s.vm_compute_pipes => expected);
        }
    }

    /// The queues of a VM share a compute pipe exactly where the firmware runs one per VM.
    #[test]
    fn test_classic_shares_vm_compute_pipe() {
        for s in chip::CHIPS.iter() {
            let one = s.is_classic() && s.is_classic_g15() && s.is_multicluster_host_block();
            eqs!(s.shares_vm_compute_pipe() => one);
        }
        for (id, shared) in [
            (0x6030, true), (0x6031, true), (0x6032, true), (0x6034, true),
            (0x8122, false), (0x8132, false), (0x6040, false), (0x8140, false), (0x6050, false),
        ] {
            eqs!(ok!(chip::lookup_by_id(id)).shares_vm_compute_pipe() => shared);
        }
    }

    /// One pipe from a VM's first queue to its last, with the quota claim of the queue whose QID
    /// names it, in every order the queues can go.
    #[test]
    fn test_classic_compute_share() {
        let opens = core::cell::Cell::new(0u32);
        let open = |pipe: u32| { opens.set(opens.get() + 1); Ok(pipe) };
        let (mut vm, mut other) = (vm::ComputeShare::new(), vm::ComputeShare::<u32, u32>::new());
        /* A failed open leaves nothing behind for the next queue. */
        checks!(vm.attach(|| Err::<u32, Error>(ENOMEM)).is_err());
        eqs!(ok!(vm.attach(|| open(5))) => 5, ok!(vm.attach(|| open(6))) => 5,
             ok!(vm.attach(|| open(7))) => 5, opens.get() => 1);
        /* Another VM opens its own. */
        eqs!(ok!(other.attach(|| open(8))) => 8, opens.get() => 2);

        /* The queue that opened it goes first: QID and claim stay with the pipe. */
        let (mut a, mut b, mut c) = (Some(50u32), Some(60u32), Some(70u32));
        eqs!(vm.detach(true, &mut a) => None, a => None);
        eqs!(ok!(vm.attach(|| open(9))) => 5, opens.get() => 2);
        eqs!(vm.detach(false, &mut b) => None, b => Some(60));
        eqs!(vm.detach(false, &mut b) => None, b => Some(60));
        /* The last one closes the pipe, gets its claim, and keeps its own. */
        eqs!(vm.detach(false, &mut c) => Some(Some(50)), c => Some(70));
        eqs!(ok!(other.attach(|| open(9))) => 8, opens.get() => 2);

        /* The next queue opens a new pipe; the one that opened it goes last. */
        let (mut d, mut e) = (Some(80u32), Some(90u32));
        eqs!(ok!(vm.attach(|| open(10))) => 10, ok!(vm.attach(|| open(11))) => 10,
             opens.get() => 3);
        eqs!(vm.detach(false, &mut e) => None, e => Some(90));
        eqs!(vm.detach(true, &mut d) => Some(Some(80)), d => None);
    }

    #[test]
    fn test_binding_generation() {
        use crate::uat::{binding_wire_generation as wire, next_binding_incarnation as next};
        for (g, w) in [(0, 0), (1, 1), (2, 2), (255, 255), (256, 1), (510, 255), (511, 1)] {
            eqs!(wire(g) => w);
        }
        for m4 in [false, true] {
            eqs!(next(0, false, m4) => 1, next(1, true, m4) => 2, next(255, true, m4) => 256);
        }
        eqs!(next(1, false, true) => 1, next(1, false, false) => 2);
    }

    #[test]
    fn test_asid_generation() {
        for (g, m5, w) in [
            (0, true, 1), (7, true, 8), (255, true, 1), (0, false, 1), (255, false, 0),
        ] { eqs!(crate::uat::next_asid_generation(g, m5) => w); }
    }

    #[test]
    fn test_sksm_target_growth() {
        use target::{
            plan_growth, stamp_passed, target_arena_end, target_arena_start, Growth,
            SksmTargetLayout, TpcGeometry, VaArena, DEFAULT_RECORD_STRIDE as DEF,
        };
        let (m5_a, neo_a) = (
            target_arena_end(true, false) - target_arena_start(true, false),
            target_arena_end(false, false) - target_arena_start(false, false),
        );
        eqs!((m5_a, neo_a) => (0x7e00_0000, 0x3e00_0000));
        eqs!(target_arena_end(true, true) - target_arena_start(true, true) => 0x1200_0000);
        let (dm, dn) = (TpcGeometry::default_for(true), TpcGeometry::default_for(false));
        let lay = |w, h, l, u, c| SksmTargetLayout::new(&render_target(w, h, l, u, false), c);
        let geo = |tpc, segment| TpcGeometry { tpc, segment };
        let gr = |s, g| Growth { stride: Some(s), geometry: g };
        let pm = |s, g: &TpcGeometry, l: &SksmTargetLayout| plan_growth(s, g, l, true, m5_a);
        let pn = |l: &SksmTargetLayout| plan_growth(DEF, &dn, l, false, neo_a);

        let (desk, swap, uhd) = (
            lay(2560, 1600, 1, 32, 2), lay(2976, 1872, 1, 16, 2), lay(3840, 2160, 1, 16, 2),
        );
        let (casc, big) = (lay(4096, 4096, 4, 32, 2), lay(16384, 16384, 1, 32, 2));
        let (grown, layered) = (geo(0xa_0000, 0x3_2000), lay(16384, 16384, 2, 16, 2));
        let (g_uhd, g_big) = (ok!(pm(DEF, &dm, &uhd)), ok!(pm(DEF, &dm, &big)));
        eqs!(
            desk.record_stride() => 0x8000, pm(DEF, &dm, &desk) => Ok(Growth::default()),
            pn(&desk) => Ok(Growth::default()),
            swap.record_stride() => 0x2_0000,
            pm(DEF, &dm, &swap) => Ok(gr(0x2_0000, Some(geo(0x8_0000, 0x1_e000)))),
            pn(&swap) => Ok(gr(0x2_0000, None)),
            g_uhd => gr(0x3_4000, Some(grown)),
            g_uhd.bytes(true) => 64 * 0x3_4000 + 0xd6_0000,
            pn(&uhd) => Ok(gr(0x3_4000, Some(geo(0xa_0000, 0)))),
            pm(0x3_4000, &grown, &swap) => Ok(Growth::default()),
            (casc.record, casc.tpc) => (0x5_0300, 0x10_0000),
            pm(0x3_4000, &grown, &casc) => Ok(gr(0x5_4000, Some(geo(0x10_0000, 0x5_0000)))),
            g_big.geometry => Some(geo(0x40_0000, 0x14_0000)),
            pn(&lay(16384, 16384, 1, 16, 1)) => Ok(gr(0x50_4000, Some(geo(0x80_0000, 0)))),
            pn(&layered) => Err(E2BIG),
            pm(DEF, &dm, &lay(16384, 16384, 2048, 16, 2)) => Err(E2BIG),
            pm(DEF, &dm, &lay(16384, 16384, 32, 32, 2)) => Err(E2BIG),
        );
        checks!(g_big.bytes(true) < m5_a, pm(DEF, &dm, &layered).is_ok());

        let (pg, base) = (chip::PAGE_SIZE as u64, target_arena_start(true, false));
        let mut wins = [
            VaArena::new(base, target_arena_end(true, false)),
            VaArena::new(base, target_arena_end(true, false)),
        ];
        for w in wins.iter_mut() {
            eqs!(w.alloc(g_big.bytes(true), pg) => Ok(base), w.alloc(m5_a, pg) => Err(ENOMEM));
        }
        let sp = |r, t| stamp_passed(r, t, false);
        checks!(
            sp(0x100, 0x100), sp(0x200, 0x100), !sp(0x100, 0x200),
            sp(0x100, 0xffff_ff00), !sp(0xffff_ff00, 0x100),
        );
        let mut a = VaArena::new(base, base + 0x10_0000);
        eqs!(a.bytes() => 0x10_0000);
        let (x, y, z) = (
            ok!(a.alloc(0x1_0000, pg)), ok!(a.alloc(0x2_0000, pg)), ok!(a.alloc(0x1_0000, pg)),
        );
        eqs!(
            (x, y, z) => (base, base + 0x1_0000, base + 0x3_0000),
            a.alloc(0x10_0000, pg) => Err(ENOMEM), a.alloc(0x3000, pg) => Err(EINVAL),
        );
        a.free(y);
        eqs!(
            a.largest_free() => 0xc_0000, a.alloc(0x8000, pg) => Ok(base + 0x1_0000),
            a.alloc(0x2_0000, pg) => Ok(base + 0x4_0000),
            a.alloc(0x1_8000, pg) => Ok(base + 0x1_8000),
        );
        for r in [x, z, base + 0x1_0000, base + 0x4_0000, base + 0x1_8000] { a.free(r); }
        eqs!(a.largest_free() => 0x10_0000);
        let (p, q) = (ok!(a.alloc(pg, pg)), ok!(a.alloc(0x2_8000, 0x8000)));
        eqs!(
            (p, q) => (base, base + 0x8000), a.alloc(pg, pg) => Ok(base + pg),
            a.alloc(pg, 3 * pg) => Err(EINVAL), a.alloc(pg, pg / 2) => Err(EINVAL),
            a.alloc(pg, 0x20_0000) => Err(ENOMEM),
        );
        for r in [p, q, base + pg] { a.free(r); }
        eqs!(a.largest_free() => 0x10_0000);
        let (neo, m5) = (ok!(chip::lookup_by_id(0x8140)), ok!(chip::lookup_by_id(0x6050)));
        for (c, s, e, want) in [
            (neo, 0x10_7fff_c000, 0x10_8000_0000, true),
            (neo, 0x10_8000_0000, 0x10_8000_4000, false),
            (m5, 0x10_ffff_c000, 0x11_0000_0000, true),
            (m5, 0x11_0000_0000, 0x11_0000_4000, false),
        ] { eqs!(vm::Vm::va_overlaps_reserved(c, 0x70_0000_0000, 0x71_0000_0000, s, e) => want); }
    }

    #[test]
    fn test_m5_compute_plan_matches_stock_policy() {
        use resources::{M5Policy, PoolGeometry, DEFAULT_POOL_BLOCKS as DEF_B};
        let policy = ok!(j714s_policy());
        let (p0, p1) = ([[0, 0, 0, 0, 0, 64]], [[0, 0, 0, 0, 32768, 1024]]);
        let (p2, p3) = ([[256, 0, 0, 0, 0, 64]], [[2048, 0, 0, 0, 0, 1024]]);
        let p4 = [[0, 0, 0, 0, 0, 64], [512, 128, 64, 256, 16384, 256]];
        for (progs, prio, min, ideal, blks, fl, press, rpol) in [
            (&p0[..], 2u8, 0x180_0000u64, 0x380_0000u64, 14usize, 0x54bu64, 245, 0xf5_0040_0020u64),
            (&p1[..], 2, 0x200_0000, 0x380_0000, 14, 0x40054b, 258, 0x102_0040_0020),
            (&p2[..], 2, 0x180_0000, 0x480_0000, 18, 0x54b, 341, 0x155_0040_0020),
            (&p3[..], 2, 0x4c0_0000, 0xb00_0000, 44, 0x94b, 512, 0x200_0040_0020),
            (&p4[..], 2, 0x1c0_0000, 0x400_0000, 16, 0x44054b, 307, 0x133_0040_0020),
            (&p3[..], 0, 0x540_0000, 0xb80_0000, 46, 0x94b, 512, 0x200_0040_0020),
        ] {
            let p = ok!(plan_of(&policy, progs, prio));
            eqs!(
                p.minimum_bytes => min, p.ideal_bytes => ideal, p.geometry.blocks => blks,
                p.geometry.directory_entries => 0x10_0000,
                p.geometry.pages as usize => blks * 0x400,
                p.geometry.directory_bytes => 0x80_0000, p.geometry.freelist_bytes => 0x4000,
                p.resource_control() => fl, p.pressure => press, p.resource_policy() => rpol,
            );
        }
        let empty = ok!(plan_of(&policy, &p0, 2));
        let p16 = ok!(M5Policy::new(&chip::M5_J714, &[0xff, 0xff], 10));
        let q = ok!(plan_of(&p16, &[[1024, 0, 0, 0, 0, 256]], 2));
        eqs!(
            empty.resource_control() => resources::DEFAULT_RESOURCE_CONTROL,
            empty.resource_policy() => resources::DEFAULT_RESOURCE_POLICY,
            (q.minimum_bytes, q.ideal_bytes, q.geometry.blocks) => (0x180_0000, 0x5c0_0000, 23),
            (q.resource_control(), q.pressure) => (0x54b, 512),
            plan_of(&policy, &p0, 4).err() => Some(EINVAL),
            policy.plan(&policy.demand(), 2, 0, 0).err() => Some(EINVAL),
        );
        for bad in [
            [0x80_0000, 0, 0, 0, 0, 64], [0, 0, 0, 0, 114689, 32], [0, 0, 0, 0, 0, 0],
            [0, 0, 0, 0, 0, 4097], [0, 0x8000, 0, 0, 0, 64], [u32::MAX, 0, u32::MAX, 0, 0, 64],
        ] { eqs!(plan_of(&policy, &[bad], 2).err() => Some(EINVAL)); }
        let (j714, j716c, ultra) = (&chip::M5_J714, &chip::M5_J716C, &chip::M5_J775D);
        checks!(
            M5Policy::new(j714, &[], 10).is_err(), M5Policy::new(j714, &[0, 0], 10).is_err(),
            M5Policy::new(j714, &[0x3ff, 0x3ff], 4).is_err(),
            PoolGeometry::g17s(j714, 0).is_err(), PoolGeometry::g17s(j714, 0x401).is_err(),
            PoolGeometry::g17s(j716c, 0x401).is_err(),
        );
        let arena = vm::M5_CANONICAL_RESV_END - target::M5_POOL_ARENA_START;
        let bof = |b, n| ok!(ok!(PoolGeometry::g17s(b, n)).backing_bytes());
        let (full_pro, full_max, def_u) = (bof(j714, 0x400), bof(j716c, 0x400), bof(ultra, DEF_B));
        let comp = ok!(queue::SksmComputeLayout::new_for_spec(true, false, false, 2, 0, 0, 32));
        eqs!(
            full_pro => 0x80_0000 + 0x4000 + 0x1_0000_0000,
            full_max => 0x100_0000 + 0x4000 + 0x2_0000_0000,
            bof(j714, DEF_B) => 0x80_0000 + 0x4000 + 8 * 0x40_0000,
            bof(j716c, DEF_B) => 0x100_0000 + 0x4000 + 8 * 0x80_0000,
            def_u => 0x3f_f000 * 8 + 0x4000 + 8 * 0x100_0000,
            comp.pinned_bytes() => bof(chip::m5_board(), DEF_B),
        );
        checks!(
            full_pro as u64 * 8 <= arena, full_max as u64 * 4 <= arena,
            def_u as u64 <= crate::target::M5_DEFAULT_POOL_SLOT,
        );
        for board in [j714, j716c] {
            for blks in [1usize, 4, 8, 14, 40, 93] {
                let lay = queue::SksmPoolLayout::m5_with_blocks(board, false, 0x84_0000_0000, blks);
                let geo = ok!(PoolGeometry::g17s(board, blks));
                eqs!(
                    lay.total => ok!(geo.backing_bytes()), lay.blocks => geo.blocks,
                    lay.table_bytes => geo.directory_bytes + geo.freelist_bytes,
                );
            }
        }
    }

    #[test]
    fn test_classic_slot_busy_and_doorbell_batch() {
        use queue::{may_defer_classic_doorbell as defer, DoorbellKey};
        use vm::{
            classic_slot_settle_step as settle, ClassicSlotSettle as S,
            CLASSIC_SLOT_SETTLE_LIMIT_NS as LIMIT, CLASSIC_SLOT_SPIN_ITERS as SPINS,
        };
        // Bounded non-sleeping settle step: brief spin, then non-blocking Keep, then hard timeout.
        eqs!(
            settle(0, 0, LIMIT) => S::Spin,
            settle(SPINS - 1, 0, LIMIT) => S::Spin,
            settle(SPINS, 0, LIMIT) => S::Keep,
            settle(SPINS, LIMIT - 1, LIMIT) => S::Keep,
            settle(SPINS, LIMIT, LIMIT) => S::TimedOut
        );

        let cc = decoded_pkt(uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE as u16);
        let rc = decoded_pkt(uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER as u16);
        let mut rc_ts = decoded_pkt(uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER as u16);
        rc_ts.has_timestamps = true;
        // First-ever submit, idle single-pass render, and idle compute always ring immediately;
        // warm idle multi-pass render chains and busy same-engine chains coalesce.
        checks!(
            defer(false, false, false, Some(&rc), true),
            !defer(false, false, false, None, true),
            !defer(false, false, false, Some(&rc_ts), true),
            !defer(false, true, false, Some(&cc), true),
            !defer(true, false, true, Some(&rc), true),
            defer(true, false, false, Some(&rc), false),
            !defer(true, false, false, Some(&rc_ts), true),
            !defer(true, false, false, Some(&cc), true),
            defer(true, false, false, None, true),
            !defer(true, false, false, None, false)
        );

        let fs = DoorbellKey { compute: false, dm: 1, prio: 0 };
        let ta = DoorbellKey { compute: false, dm: 0, prio: 0 };
        let comp = DoorbellKey { compute: true, dm: 2, prio: 0 };

        // Warm 14-pass render.pass_chain from idle: passes 0..13 coalesce into one FS->TA flush
        // after unlock_then_ring (2 doorbells instead of 28, zero solo pass-0 wave).
        let mb = FakeMailbox::new();
        {
            let (mut db, g) = (queue::DoorbellBatch::new(&mb), FakeQueueLock::lock(&mb));
            for pass in 0..14usize {
                let next = (pass + 1 < 14).then_some(&rc);
                let d = defer(pass > 0, false, false, next, true);
                db.publish_classic(1, d);
                db.publish_classic(0, d);
            }
            checks!(db.is_pending());
            eqs!(mb.rh() => (0, 1));
            queue::unlock_then_ring(g, &mut db);
            checks!(!db.is_pending(), !mb.rang_locked(0), !mb.rang_locked(1));
            eqs!(
                mb.rh() => (2, 0),
                mb.rang(0) => Some((fs, 1)),
                mb.rang(1) => Some((ta, 1))
            );
        }

        // Pre-block flush on slot-busy + cross-engine flush ordering (FS -> TA -> Compute).
        let mb2 = FakeMailbox::new();
        {
            let (mut db, g) = (queue::DoorbellBatch::new(&mb2), FakeQueueLock::lock(&mb2));
            db.publish_classic(1, true);
            db.publish_classic(0, true);
            checks!(db.is_pending());
            eqs!(mb2.rh() => (0, 1));
            // Pre-block flush before yielding on ClassicSlot.
            db.flush();
            checks!(!db.is_pending());
            eqs!(
                mb2.rh() => (2, 0),
                mb2.rang(0) => Some((fs, 1)),
                mb2.rang(1) => Some((ta, 1))
            );
            // Cross-engine switch flushes pending render FS->TA before compute ch 2.
            db.publish_classic(1, true);
            db.publish_classic(0, true);
            db.publish_classic(2, false);
            checks!(!db.is_pending());
            eqs!(
                mb2.rh() => (5, 0),
                mb2.rang(2) => Some((fs, 1)),
                mb2.rang(3) => Some((ta, 1)),
                mb2.rang(4) => Some((comp, 0))
            );
            queue::unlock_then_ring(g, &mut db);
        }
    }

    #[test]
    fn test_classic_tilemap_reuse() {
        let mut ct = queue::ClassicTilemaps::new();
        let cap = vm::CLASSIC_CT_BYTES as u64;
        let last = vm::CLASSIC_RENDER_SLOTS - 1;
        assert_eq!(ct.reserve(last, 0, cap / 4), (0, None));
        assert_eq!(ct.reserve(0, 1, 0), (0, None));
        assert_eq!(ct.reserve(1, 2, cap / 4), (cap / 4, None));
        assert_eq!(ct.reserve(2, 3, cap / 2), (cap / 2, None));
        // Wrap, overlapping two writers but not the immediately preceding TA.
        assert_eq!(ct.reserve(3, 4, cap / 2), (0, Some(1)));
        // The older half is no longer live. A full-pool pass still needs slot 4.
        assert_eq!(ct.reserve(4, 1, cap / 2), (cap / 2, None));
        assert_eq!(ct.reserve(5, 2, cap), (0, Some(4)));
        assert_eq!(ct.reserve(6, 0, 32), (0, None));
        assert_eq!(ct.reserve(7, 1, 32), (crate::chip::PAGE_SIZE as u64, None));
    }

    #[test]
    fn test_classic_render_lazy_slots() {
        eqs!(
            vm::CLASSIC_RENDER_INITIAL_SLOTS => 4,
            vm::CLASSIC_RENDER_BASE_BYTES
                + vm::CLASSIC_RENDER_SLOTS * vm::CLASSIC_PASS_SLOT_BYTES
                => vm::CLASSIC_RENDER_POOL_BYTES
        );
        let init_bytes = vm::CLASSIC_RENDER_BASE_BYTES
            + vm::CLASSIC_RENDER_INITIAL_SLOTS * vm::CLASSIC_PASS_SLOT_BYTES;
        checks!(vm::CLASSIC_RENDER_POOL_BYTES - init_bytes >= 140 * 1024 * 1024);

        eqs!(
            vm::classic_render_target_slots(0, 0) => 4,
            vm::classic_render_target_slots(0, 1) => 4,
            vm::classic_render_target_slots(0, 4) => 4,
            vm::classic_render_target_slots(0, 5) => 8,
            vm::classic_render_target_slots(4, 4) => 4,
            vm::classic_render_target_slots(4, 5) => 8,
            vm::classic_render_target_slots(4, 9) => 16,
            vm::classic_render_target_slots(8, 16) => 16,
            vm::classic_render_target_slots(8, 17) => 32,
            vm::classic_render_target_slots(16, 33) => 48,
            vm::classic_render_target_slots(32, 64) => 48,
            vm::classic_render_target_slots(48, 1) => 48
        );

        /* Clustered tilemap tracking across a 4-slot wrap and subsequent growth jump (3 -> 4). */
        let mut ct = queue::ClassicTilemaps::new();
        let cap = vm::CLASSIC_CT_BYTES as u64;
        assert_eq!(ct.reserve(0, 0, cap / 4), (0, None));
        assert_eq!(ct.reserve(1, 1, cap / 4), (cap / 4, None));
        assert_eq!(ct.reserve(2, 2, cap / 4), (cap / 2, None));
        assert_eq!(ct.reserve(3, 3, cap / 4), (3 * (cap / 4), None));
        /* Wrap within 4 slots: slot 0 overlaps slot 1..3 only at [0, cap/4), owned by slot 0
         * itself (which stops before self-depending). */
        assert_eq!(ct.reserve(0, 4, cap / 2), (0, Some(1)));
        /* Pool grows from 4 -> 8 and jumps next_slot to 4: [cap/2, cap) overlaps slot 3 (newest
         * writer to the upper half), NOT slot 47. */
        assert_eq!(ct.reserve(4, 4, cap / 2), (cap / 2, Some(3)));
        assert_eq!(ct.reserve(5, 5, cap / 4), (0, Some(0)));
    }

    #[test]
    fn test_abandoned_vm_eviction_policy() {
        for (classic, rel, quar, qs, want) in [
            (false, true, true, 0, true), (false, false, true, 0, false),
            (false, true, false, 0, false), (false, true, true, 1, false),
            (true, true, true, 0, false), (true, false, true, 0, false),
            (true, true, false, 0, false),
        ] { assert_eq!(vm::should_evict_abandoned_vm(classic, rel, quar, qs), want); }
    }

    #[test]
    fn test_footprint_same_vm_aliases_and_overflow() {
        let att = |start: u64, end: u64| {
            let mut a = ring::Attachments { ranges: [(0, 0); ring::MAX_ATTACHMENTS], count: 1 };
            a.ranges[0] = (start, end);
            a
        };

        let mut obj_a = vm::ObjectSpans::empty();
        obj_a.push(0x100, 0, 0x1000);
        let fa = queue::Footprint::with_objects(att(0x1_0000, 0x1_1000), obj_a);

        let mut obj_disjoint_off = vm::ObjectSpans::empty();
        obj_disjoint_off.push(0x100, 0x1000, 0x2000);
        let fb = queue::Footprint::with_objects(att(0x8_0000, 0x8_1000), obj_disjoint_off);
        assert!(!fa.overlaps(&fb) && !fb.overlaps(&fa));

        let mut obj_alias = vm::ObjectSpans::empty();
        obj_alias.push(0x100, 0x0fff, 0x1fff);
        let fc = queue::Footprint::with_objects(att(0x9_0000, 0x9_1000), obj_alias);
        assert!(fa.overlaps(&fc) && fc.overlaps(&fa));

        let mut full = vm::ObjectSpans::empty();
        for i in 1..=(vm::MAX_FOOTPRINT_OBJECTS + 1) {
            full.push(i * 0x100, 0, 0x1000);
        }
        assert!(full.overflow);
        let f_full = queue::Footprint::with_objects(att(0x10_0000, 0x10_1000), full);
        let mut omitted = vm::ObjectSpans::empty();
        omitted.push((vm::MAX_FOOTPRINT_OBJECTS + 1) * 0x100, 0, 0x1000);
        let f_omitted = queue::Footprint::with_objects(att(0x20_0000, 0x20_1000), omitted);
        assert!(f_full.overlaps(&f_omitted) && f_omitted.overlaps(&f_full));

        let f_unbacked =
            queue::Footprint::with_objects(att(0x30_0000, 0x30_1000), vm::ObjectSpans::empty());
        assert!(!f_full.overlaps(&f_unbacked) && !f_unbacked.overlaps(&f_full));
    }

    #[test]
    fn test_wn_allocation_does_not_wrap_past_oldest_live_node() {
        let mut table = vm::WnTable::new();
        let mut next = 0x40u32;
        let (idx0, word0) = ok!(table.claim_for(1, &mut next));
        assert_eq!((idx0, word0), (0, 0x40));
        for expected in 1..vm::SKSM_WN_COUNT {
            let (idx, word) = ok!(table.claim_for(1, &mut next));
            assert_eq!(idx, expected);
            assert_eq!(word, 0x40 + expected as u32);
            table.release(idx);
        }
        assert_eq!(next, 0x40 + vm::SKSM_WN_COUNT as u32);
        assert_eq!(table.claim_for(1, &mut next), None);
        assert_eq!(next, 0x7f);
        assert_eq!(table.claim_for(1, &mut next), None);
        assert_eq!(next, 0x7f);
        table.release(idx0);
        assert_eq!(table.claim_for(1, &mut next), Some((0, 0x80)));
        assert_eq!(next, 0x81);
        table.release(0);

        let (idx1, word1) = ok!(table.claim_for(1, &mut next));
        assert_eq!((idx1, word1), (1, 0x81));
        for expected in 2..vm::SKSM_WN_COUNT {
            let (idx, _) = ok!(table.claim_for(1, &mut next));
            assert_eq!(idx, expected);
            table.release(idx);
        }
        assert_eq!(table.claim_for(1, &mut next), Some((0, 0xc0)));
        table.release(0);
        assert_eq!(next, 0xc1);
        assert_eq!(table.claim_for(1, &mut next), None);
        assert_eq!(next, 0xc1);
        table.release(idx1);
    }

    #[test]
    fn test_classic_user_empty_ttb1_root() {
        let slot = 5usize;
        let kpt_dma = 0x8_1000_0000u64;
        let empty_dma = 0x8_2000_0000u64;
        assert_eq!(
            uat::user_ttb1_entry(false, kpt_dma, empty_dma, slot),
            empty_dma | uat::PTE_VALID | ((slot as u64) << 48),
        );
        assert_eq!(
            uat::user_ttb1_entry(true, kpt_dma, empty_dma, slot),
            kpt_dma | uat::PTE_VALID | ((slot as u64) << 48),
        );
        assert_eq!(
            uat::user_ttb1_entry(false, kpt_dma, 0, slot),
            0,
        );
    }

    #[test]
    fn test_sg_seek_index_equivalence() {
        assert_eq!(shim::sg_seek_index_selftest(), 0);
    }

    #[test]
    fn test_classic_compute_pipe_ctx_matches_stamp_slot() {
        use core::sync::atomic::Ordering;
        use kernel::dma_fence::RawDmaFence;
        use kernel::sync::Arc;
        let slot_a = stamp_slot!(5);
        let slot_b = stamp_slot!(6);
        let (fa, _) = ok!(slot_a.push(true));
        let (fb, _) = ok!(slot_b.push(true));
        let failed_a = ok!(slot_a.ended_fence(EIO));

        let ctx_a = shim::fence_context_seqno(fa.raw()).0;
        let ctx_b = shim::fence_context_seqno(fb.raw()).0;
        let failed_ctx_a = shim::fence_context_seqno(failed_a.raw()).0;
        eqs!(ctx_a => slot_a.fence_context(), ctx_b => slot_b.fence_context());
        checks!(failed_ctx_a != ctx_a, ctx_a != ctx_b);

        /* Both Classic compute slots active: each pipe must reuse its own slot via
         * stamp_slot.fence_context(), while ended_fence()'s separate context would fail
         * to match and self-block every pipelined compute kick. */
        let eval = |pipe: u64| {
            [
                (ctx_a, vm::classic_compute_slot_busy(ctx_a, pipe, false, false)),
                (ctx_b, vm::classic_compute_slot_busy(ctx_b, pipe, false, false)),
            ]
        };
        eqs!(
            vm::pick_classic_compute_scratch(&eval(slot_a.fence_context()), slot_a.fence_context())
                => Some(0),
            vm::pick_classic_compute_scratch(&eval(slot_b.fence_context()), slot_b.fence_context())
                => Some(1),
            vm::pick_classic_compute_scratch(&eval(failed_ctx_a), failed_ctx_a) => None,
        );

        /* ClassicPipePin::fence_ctx must match the live fence context stored in sl.last_pipe
         * so cross-pipe COMPUTE_FINALIZE quiescence inspects the producer's qstate. */
        let mut table: [Option<Arc<fw::ClassicPipePin>>; 0x22] = [const { None }; 0x22];
        let pin = ok!(fw::ClassicPipePin::new_compute(0x15, 0x70_0001_0000, 0xdead_0200));
        pin.fence_ctx.store(slot_a.fence_context(), Ordering::Relaxed);
        pin.rgen.store(7, Ordering::Release);
        pin.vm_id.store(3, Ordering::Release);
        table[0x15] = Some(Arc::clone(&pin));
        eqs!(
            fw::classic_producer_qstate_cpu_in(&table, 0x15, ctx_a, 7) => Some(0xdead_0200),
            fw::classic_producer_qstate_cpu_in(&table, 0x15, failed_ctx_a, 7) => None,
        );
        fw::clear_classic_producer_vm(&table, &pin);
    }

    #[test]
    fn test_classic_compute_scratch_slots_and_scs_uma_base() {
        /* Concurrent same-VM compute pipes get distinct scratch slots; same-pipe FIFO reuses. */
        eqs!(
            vm::pick_classic_compute_scratch(&[(0, false), (0, false)], 10) => Some(0),
            vm::pick_classic_compute_scratch(&[(10, true), (0, false)], 10) => Some(0),
            vm::pick_classic_compute_scratch(&[(10, true), (0, false)], 12) => Some(1),
            vm::pick_classic_compute_scratch(&[(10, true), (12, true)], 12) => Some(1),
            vm::pick_classic_compute_scratch(&[(10, true), (12, true)], 14) => None,
            vm::pick_classic_compute_scratch(&[(10, true), (12, false)], 14) => Some(1),
        );
        let s0 = vm::classic_compute_scratch_ranges(8192, 0x4000, 0x4_0000, 0);
        let s1 = vm::classic_compute_scratch_ranges(8192, 0x4000, 0x4_0000, 1);
        checks!(
            s0[1].0 + s0[1].1 <= s1[0].0,
            vm::CLASSIC_SCS_UMA_BASE >= 2,
            vm::CLASSIC_SCS_UMA_BASE + vm::CLASSIC_SCS_UNITS as u32 <= 32,
            vm::CLASSIC_SCS_UNITS >= chip::CLASSIC_VM_COMPUTE_PIPES,
        );
    }

    #[test]
    fn test_classic_compute_slot_finalize_and_its_fw_isolation() {
        use core::sync::atomic::Ordering;
        use kernel::sync::Arc;

        /* Per-work-slot ITS pairs live inside fw_scratch, disjoint from qstate and each other. */
        checks!(
            fw::CL_QSTATE_OFF + 0x80 <= fw::CL_ITS_OFF,
            fw::CL_ITS_STRIDE >= 16,
            fw::CL_ITS_STRIDE % 64 == 0,
            fw::CL_ITS_OFF + fw::CL_WORK_SLOTS * fw::CL_ITS_STRIDE <= fw::CL_PIPE_SCRATCH_BYTES,
        );
        for s in 0..fw::CL_WORK_SLOTS {
            let off = fw::CL_ITS_OFF + s * fw::CL_ITS_STRIDE;
            checks!(
                off >= fw::CL_QSTATE_OFF + 0x80,
                off + 16 <= fw::CL_PIPE_SCRATCH_BYTES,
            );
            if s + 1 < fw::CL_WORK_SLOTS {
                let next = fw::CL_ITS_OFF + (s + 1) * fw::CL_ITS_STRIDE;
                assert!(off + 16 <= next);
            }
        }

        /* Slot busy truth table: same-pipe FIFO is free; cross-pipe needs stamp + FINALIZE. */
        eqs!(
            vm::classic_compute_slot_busy(0, 10, false, false) => false,
            vm::classic_compute_slot_busy(10, 10, false, false) => false,
            vm::classic_compute_slot_busy(10, 10, true, false) => false,
            vm::classic_compute_slot_busy(10, 14, false, false) => true,
            vm::classic_compute_slot_busy(10, 14, false, true) => true,
            vm::classic_compute_slot_busy(10, 14, true, false) => true,
            vm::classic_compute_slot_busy(10, 14, true, true) => false,
        );

        /* 3-pipe handover on 2 slots (base scratch and SCS units):
         * pipe 10 on slot 0 (unsignaled), pipe 12 on slot 1 (user stamp signaled, FINALIZE live).
         * Same-pipe re-submit stays sticky without colliding into slot 1; pipe 14 must wait
         * until pipe 12 reaches FINALIZE quiescence before claiming slot 1.
         */
        let eval = |owners: [(u64, bool, bool); 2], pipe: u64| {
            [
                (
                    owners[0].0,
                    vm::classic_compute_slot_busy(owners[0].0, pipe, owners[0].1, owners[0].2),
                ),
                (
                    owners[1].0,
                    vm::classic_compute_slot_busy(owners[1].0, pipe, owners[1].1, owners[1].2),
                ),
            ]
        };
        let both_active = [(10, false, false), (12, true, false)];
        eqs!(
            vm::pick_classic_compute_scratch(&eval(both_active, 10), 10) => Some(0),
            vm::pick_classic_compute_scratch(&eval(both_active, 12), 12) => Some(1),
            vm::pick_classic_compute_scratch(&eval(both_active, 14), 14) => None,
        );
        let slot1_quiescent = [(10, false, false), (12, true, true)];
        eqs!(
            vm::pick_classic_compute_scratch(&eval(slot1_quiescent, 14), 14) => Some(1),
        );
        let handed_over = [(10, false, false), (14, false, false)];
        eqs!(
            vm::pick_classic_compute_scratch(&eval(handed_over, 12), 12) => None,
            vm::pick_classic_compute_scratch(&eval(handed_over, 14), 14) => Some(1),
        );

        /* Producer table lookup gates qstate inspection on matching (event_id, fence_ctx, rgen). */
        let mut table: [Option<Arc<fw::ClassicPipePin>>; 0x22] = [const { None }; 0x22];
        let pin = ok!(fw::ClassicPipePin::new_compute(0x15, 0x70_0001_0000, 0xdead_0100));
        pin.fence_ctx.store(12, Ordering::Relaxed);
        pin.rgen.store(7, Ordering::Release);
        pin.vm_id.store(3, Ordering::Release);
        table[0x15] = Some(Arc::clone(&pin));
        eqs!(
            fw::classic_producer_qstate_cpu_in(&table, 0x15, 12, 7) => Some(0xdead_0100),
            fw::classic_producer_qstate_cpu_in(&table, 0x15, 0, 7) => None,
            fw::classic_producer_qstate_cpu_in(&table, 0x15, 14, 7) => None,
            fw::classic_producer_qstate_cpu_in(&table, 0x15, 12, 8) => None,
            fw::classic_producer_qstate_cpu_in(&table, 0x16, 12, 7) => None,
            fw::classic_producer_qstate_cpu_in(&table, 0x99, 12, 7) => None,
        );
        fw::clear_classic_producer_vm(&table, &pin);
        eqs!(
            pin.vm_id.load(Ordering::Acquire) => 0,
            pin.fence_ctx.load(Ordering::Acquire) => 0,
            fw::classic_producer_qstate_cpu_in(&table, 0x15, 12, 7) => None,
        );
    }

    /// Only the generation 15 layout maps the GPU-only memory of a render pair cached, with the
    /// leaf word drm/asahi uses there.
    #[test]
    fn test_classic_gpu_only_pte() {
        eqs!(
            vm::classic_gpu_only_pte(true) => uat::PTE_GPU_CACHED_RW,
            vm::classic_gpu_only_pte(true) => 0x00c0_0000_0000_0c83,
            vm::classic_gpu_only_pte(false) => uat::PTE_GPU_SHARED_RW
        );
        for (chip_id, g15) in [(0x8122u32, true), (0x6030, true), (0x6031, true), (0x8132, false)] {
            eqs!(ok!(chip::lookup_by_id(chip_id)).is_classic_g15() => g15);
        }
    }

    #[test]
    fn test_classic_pb_heap_tiers_and_layout() {
        use vm::{
            classic_pb_target_tier, classic_pb_tier_eligible, Vm, PB_HEAP_BYTES,
            PB_HEAP_EXT_RANGES, PB_HEAP_MAX_BLOCKS, PB_HEAP_MAX_BYTES, PB_HEAP_TIER1_BLOCKS,
            PB_HEAP_TIER_BLOCKS,
        };

        eqs!(PB_HEAP_TIER_BLOCKS => [512, 1024, 2048]);
        eqs!(PB_HEAP_BYTES => 64 * 1024 * 1024);
        eqs!(PB_HEAP_MAX_BYTES => 256 * 1024 * 1024);
        eqs!(PB_HEAP_EXT_RANGES[0] => (0x70_c400_0000, 64 * 1024 * 1024));
        eqs!(PB_HEAP_EXT_RANGES[1] => (0x70_c800_0000, 128 * 1024 * 1024));
        eqs!(PB_HEAP_EXT_RANGES[1].0 + PB_HEAP_EXT_RANGES[1].1 => 0x70_d000_0000);

        /* Light d=1/2 clients stay at 64 MiB; deep d>=4 overlap jumps straight to 256 MiB. */
        eqs!(classic_pb_target_tier(0, 4) => 0);
        eqs!(classic_pb_target_tier(1, 4) => 0);
        eqs!(classic_pb_target_tier(2, 4) => 0);
        eqs!(classic_pb_target_tier(1, 6) => 0);
        eqs!(classic_pb_target_tier(3, 4) => 2);
        eqs!(classic_pb_target_tier(3, 6) => 2);
        eqs!(classic_pb_target_tier(1, 8) => 2);

        let ext0 = PB_HEAP_EXT_RANGES[0].1;
        let ext1 = PB_HEAP_EXT_RANGES[1].1;
        assert!(!classic_pb_tier_eligible(0, 512, ext0, u64::MAX, true));
        assert!(!classic_pb_tier_eligible(1, 1024, ext0, u64::MAX, true));
        assert!(!classic_pb_tier_eligible(1, 512, ext0, ext0 * 4 - 1, true));
        assert!(!classic_pb_tier_eligible(1, 512, ext0, ext0 * 4, false));
        assert!(classic_pb_tier_eligible(1, 512, ext0, ext0 * 4, true));
        assert!(classic_pb_tier_eligible(2, 1024, ext1, ext1 * 4, true));
        assert!(!classic_pb_tier_eligible(2, 2048, ext1, ext1 * 4, true));

        /* Verify 512 / 1024 / 2048 block and page table encoding fits in 0x8000 bytes. */
        let mut bb = KVVec::new();
        ok!(bb.resize(0x8000, 0u8, GFP_KERNEL));
        let mut pp = KVVec::new();
        ok!(pp.resize(0x8000, 0u8, GFP_KERNEL));
        Vm::encode_classic_pb_block_list_range(&mut bb, 0, 512);
        Vm::encode_classic_pb_page_list_range(&mut pp, 0, 512);
        Vm::encode_classic_pb_block_list_range(&mut bb, 512, PB_HEAP_TIER1_BLOCKS);
        Vm::encode_classic_pb_page_list_range(&mut pp, 512, PB_HEAP_TIER1_BLOCKS);
        Vm::encode_classic_pb_block_list_range(&mut bb, PB_HEAP_TIER1_BLOCKS, PB_HEAP_MAX_BLOCKS);
        Vm::encode_classic_pb_page_list_range(&mut pp, PB_HEAP_TIER1_BLOCKS, PB_HEAP_MAX_BLOCKS);

        let base = (0x70_c000_0000u64 - 0x10_0000_0000u64) / 0x8000;
        let rd64 = |b: &[u8], off: usize| u64::from_le_bytes(ok!(b[off..off + 8].try_into()));
        let rd32 = |b: &[u8], off: usize| u32::from_le_bytes(ok!(b[off..off + 4].try_into()));
        eqs!(
            rd64(&bb, 0) => base,
            rd64(&bb, 511 * 8) => base + 511 * 4,
            rd64(&bb, 512 * 8) => base + 512 * 4,
            rd64(&bb, 1024 * 8) => base + 1024 * 4,
            rd64(&bb, 2047 * 8) => base + 2047 * 4,
            rd64(&bb, 2048 * 8) => 0,
            rd32(&pp, 0) => base as u32,
            rd32(&pp, 512 * 4 * 4) => (base + 512 * 4) as u32,
            rd32(&pp, 1024 * 4 * 4) => (base + 1024 * 4) as u32,
            rd32(&pp, 8191 * 4) => (base + 8191) as u32
        );

        /* Verify PB manager encoding across all tiers for both G15 (s=0) and G16G (s=4). */
        let mut mgr = [0u8; 0xc0];
        for (is_g15s, s) in [(true, 0usize), (false, 4usize)] {
            for &blocks in &PB_HEAP_TIER_BLOCKS {
                let pages = blocks * 4;
                cmd::encode_classic_pb_manager(
                    &mut mgr,
                    is_g15s,
                    0x21,
                    0x10_1100_0000,
                    0x70_1204_0000,
                    0x10_1200_0000,
                    0x10_1300_0000,
                    0x10_1400_0000,
                    blocks,
                );
                if is_g15s {
                    eqs!(rd32(&mgr, 0x08) => 0x21);
                } else {
                    eqs!(rd32(&mgr, 0x0c) => 0x21, rd32(&mgr, 0x10) => 0x21);
                }
                eqs!(
                    rd64(&mgr, 0x1c + s) => 0x10_1100_0000,
                    rd64(&mgr, 0x24 + s) => 0x70_1204_0000,
                    rd32(&mgr, 0x2c + s) => 0x8000,
                    rd32(&mgr, 0x30 + s) => pages,
                    rd32(&mgr, 0x34 + s) => 4096,
                    rd32(&mgr, 0x38 + s) => blocks,
                    rd64(&mgr, 0x40 + s) => 0x10_1200_0000,
                    rd64(&mgr, 0x48 + s) => 0x10_1300_0000,
                    rd32(&mgr, 0x50 + s) => pages - 1,
                    rd32(&mgr, 0x54 + s) => 0x20000,
                    rd64(&mgr, 0x60 + s) => 0x10_1400_0000,
                    rd32(&mgr, 0x78 + s) => pages,
                    rd32(&mgr, 0x7c + s) => pages
                );
            }
        }
    }

    #[test]
    fn test_classic_share_same_vm_long_compute_rotation() {
        use kernel::dma_fence::{Fence, RawDmaFence};

        let now = 1_000_000u64;
        let a = fw::ClassicTurn { queue: 1, prio: 2 };
        let long = fw::ClassicWaitKind::LongCompute { rt: false };
        for prio in [1, 2] {
            let b = fw::ClassicTurn { queue: 2, prio };
            let mut tr = ok!(fw::ClassicEngineTrack::new());
            tr.set_sep_long_for_test(true);
            tr.note_contention(now);
            let slot = stamp_slot!(a.queue);
            let (c1, _) = ok!(slot.push(true));
            let (c2, _) = ok!(slot.push(true));
            ok!(tr.note_compute_for_test(1, c1, false));
            ok!(tr.note_compute_for_test(1, c2.clone(), false));

            let gate_b = ok!(tr.register_waiter(b, 1, long, None, now));
            assert!(!tr.compute_yields_to_waiter(a, 1, true, now + fw::CLASSIC_SHARE_WINDOW_NS));
            let mut wakes: [Option<Fence>; 2] = [None, None];
            assert_eq!(tr.take_next_wakes(now, &mut wakes).0, 0);

            // C1 frees a slot, but B cannot wake until A drains C2.
            assert_eq!(slot.retire_hardirq(1, 1), 1);
            assert_eq!(tr.take_next_wakes(now, &mut wakes).0, 0);
            let peer = tr.compute_yields_to_waiter(a, 1, true, now);
            assert!(peer);
            assert_eq!(tr.compute_yields_to_waiter(a, 1, false, now), prio < a.prio);
            assert!(!tr.compute_yields_to_waiter(a, 1, false, now + fw::CLASSIC_SHARE_WINDOW_NS));
            let drain = ok!(tr.compute_share_blocker(1, peer, true, 0, now));
            assert_eq!(ok!(drain).raw(), c2.raw());

            // A retries before the wake and must queue behind B even at equal priority.
            assert_eq!(slot.retire_hardirq(2, 2), 1);
            assert!(tr.compute_share_blocker(1, true, true, 0, now).is_none());
            assert!(tr.compute_yields_to_waiter(a, 1, true, now));
            let gate_a = ok!(tr.register_waiter(a, 1, long, None, now));
            assert_eq!(tr.take_next_wakes(now, &mut wakes).0, 1);
            ok!(wakes[0].as_ref()).signal();
            assert!(shim::fence_is_signaled(gate_b.raw()));
            assert!(!shim::fence_is_signaled(gate_a.raw()));
        }
    }

    #[test]
    fn test_classic_share_same_vm_short_to_long_rotation() {
        use kernel::dma_fence::{Fence, RawDmaFence};

        let now = 1_000_000u64;
        let short = fw::ClassicWaitKind::Compute { rt: false };
        let long = fw::ClassicWaitKind::LongCompute { rt: false };

        // Higher-priority same-VM long waiter yields immediately; equal-priority (including
        // top priority 0) and lower-priority long waiters yield once aged by CLASSIC_AGE_TURNS,
        // then drain the 2-flight short pipeline in 2 retirements.
        for (a_prio, b_prio, age_turns) in [
            (2u8, 1u8, 0u64),
            (2, 2, fw::CLASSIC_AGE_TURNS),
            (0, 0, fw::CLASSIC_AGE_TURNS),
            (2, 3, fw::CLASSIC_AGE_TURNS),
        ] {
            let a = fw::ClassicTurn { queue: 1, prio: a_prio };
            let b = fw::ClassicTurn { queue: 2, prio: b_prio };
            let mut tr = ok!(fw::ClassicEngineTrack::new());
            tr.set_sep_long_for_test(true);
            tr.note_contention(now);
            let slot = stamp_slot!(a.queue);
            let (c1, _) = ok!(slot.push(true));
            let (c2, _) = ok!(slot.push(true));
            ok!(tr.note_compute_for_test(1, c1, false));
            ok!(tr.note_compute_for_test(1, c2.clone(), false));

            let gate_b = ok!(tr.register_waiter(b, 1, long, None, now));
            assert!(!tr.compute_yields_to_waiter(a, 1, false, now + fw::CLASSIC_SHARE_WINDOW_NS));
            let mut wakes: [Option<Fence>; 2] = [None, None];
            assert_eq!(tr.take_next_wakes(now, &mut wakes).0, 0);

            if age_turns > 0 {
                assert!(!tr.compute_yields_to_waiter(a, 1, false, now));
                tr.advance_pub_turn_for_test(age_turns - 1);
                assert!(!tr.compute_yields_to_waiter(a, 1, false, now));
                tr.advance_pub_turn_for_test(1);
            }

            // C1 retires: contended short stream must drain C2 instead of refilling.
            assert_eq!(slot.retire_hardirq(1, 1), 1);
            assert_eq!(tr.take_next_wakes(now, &mut wakes).0, 0);
            let peer = tr.compute_yields_to_waiter(a, 1, false, now);
            assert!(peer);
            assert!(!tr.compute_yields_to_waiter(a, 1, false, now + fw::CLASSIC_SHARE_WINDOW_NS));
            let drain = ok!(tr.compute_share_blocker(1, peer, false, 0, now));
            assert_eq!(ok!(drain).raw(), c2.raw());

            // C2 retires (2 retirements total): short stream yields and B wakes.
            assert_eq!(slot.retire_hardirq(2, 2), 1);
            assert!(tr.compute_share_blocker(1, true, false, 0, now).is_none());
            assert!(tr.compute_yields_to_waiter(a, 1, false, now));
            let gate_a = ok!(tr.register_waiter(a, 1, short, None, now));
            assert_eq!(tr.take_next_wakes(now, &mut wakes).0, 1);
            ok!(wakes[0].as_ref()).signal();
            assert!(shim::fence_is_signaled(gate_b.raw()));
            assert!(!shim::fence_is_signaled(gate_a.raw()));
        }
    }

    #[test]
    fn test_classic_render_yields_to_peer_and_same_vm_long() {
        use kernel::dma_fence::{Fence, RawDmaFence};

        let now = 5_000_000u64;
        let rend = fw::ClassicWaitKind::Render { mesh: false, initbm: false };
        let mesh = fw::ClassicWaitKind::Render { mesh: true, initbm: false };
        let comp = fw::ClassicWaitKind::Compute { rt: false };
        let long = fw::ClassicWaitKind::LongCompute { rt: false };
        let mut wakes: [Option<Fence>; 4] = [const { None }; 4];

        /* 1. Equal-priority peer compute waiter must not sit out CLASSIC_AGE_TURNS renders:
         *    VM 1 render yields immediately once contended, stays blocked in waiter_blocked
         *    while its own active renders drain, and VM 2 compute wakes first. */
        {
            let mut tr = ok!(fw::ClassicEngineTrack::new());
            let slot_r = stamp_slot!(20);
            let (r1, _) = ok!(slot_r.push(false));
            let (r2, _) = ok!(slot_r.push(false));
            ok!(tr.note_render_for_test(1, r1, false, false));
            ok!(tr.note_render_for_test(1, r2, false, false));
            let q1 = fw::ClassicTurn { queue: 1, prio: 2 };
            let q2 = fw::ClassicTurn { queue: 2, prio: 2 };
            tr.note_contention(now);
            let gate_c = ok!(tr.register_waiter(q2, 2, comp, None, now));

            assert!(tr.render_yields_to_waiter(q1, 1, false, false, now));
            assert!(!tr.render_yields_to_waiter(
                q1,
                1,
                false,
                false,
                now + fw::CLASSIC_SHARE_WINDOW_NS,
            ));
            let gate_r = ok!(tr.register_waiter(q1, 1, rend, None, now + 1_000));

            /* Both renders active, then 1 active: VM 1 render must NOT wake ahead of VM 2 compute. */
            assert_eq!(tr.take_next_wakes(now + 2_000, &mut wakes).0, 0);
            assert_eq!(slot_r.retire_hardirq(1, 1), 1);
            assert_eq!(tr.take_next_wakes(now + 3_000, &mut wakes).0, 0);
            assert!(!shim::fence_is_signaled(gate_r.raw()));
            assert!(!shim::fence_is_signaled(gate_c.raw()));

            /* Final in-flight render retires: VM 2 compute wakes first, VM 1 stays parked. */
            assert_eq!(slot_r.retire_hardirq(2, 2), 1);
            let (n, delay) = tr.take_next_wakes(now + 4_000, &mut wakes);
            assert_eq!(n, 1);
            assert!(delay.is_some());
            ok!(wakes[0].take()).signal();
            assert!(shim::fence_is_signaled(gate_c.raw()));
            assert!(!shim::fence_is_signaled(gate_r.raw()));

            /* Expired unpruned woken waiter no longer blocks fresh renders. */
            assert!(!tr.render_yields_to_waiter(
                fw::ClassicTurn { queue: 9, prio: 2 },
                1,
                false,
                false,
                now + 4_000 + fw::CLASSIC_WAITER_GRACE_NS,
            ));

            /* Passing baton from VM 2 wakes VM 1 render. */
            let (_, n, _) = tr.forget_waiter_batch(q2.queue, now + 5_000, &mut wakes);
            assert_eq!(n, 1);
            ok!(wakes[0].take()).signal();
            assert!(shim::fence_is_signaled(gate_r.raw()));
        }

        /* 2. Priority order and non-mesh render concurrency preserved under contention;
         *    mesh renders yield to/from conflicting peer renders. */
        {
            let mut tr2 = ok!(fw::ClassicEngineTrack::new());
            tr2.note_contention(now);
            let _g_low_c = ok!(tr2.register_waiter(
                fw::ClassicTurn { queue: 10, prio: 2 },
                2,
                comp,
                None,
                now,
            ));
            let hi_r = fw::ClassicTurn { queue: 11, prio: 1 };
            assert!(!tr2.render_yields_to_waiter(hi_r, 1, false, false, now));
            tr2.advance_pub_turn_for_test(fw::CLASSIC_AGE_TURNS - 1);
            assert!(!tr2.render_yields_to_waiter(hi_r, 1, false, false, now));
            tr2.advance_pub_turn_for_test(1);
            assert!(tr2.render_yields_to_waiter(hi_r, 1, false, false, now));
        }
        {
            let mut tr3 = ok!(fw::ClassicEngineTrack::new());
            tr3.note_contention(now);
            let _g_peer_r = ok!(tr3.register_waiter(
                fw::ClassicTurn { queue: 20, prio: 2 },
                2,
                rend,
                None,
                now,
            ));
            assert!(!tr3.render_yields_to_waiter(
                fw::ClassicTurn { queue: 21, prio: 2 },
                1,
                false,
                false,
                now,
            ));
            assert!(tr3.render_yields_to_waiter(
                fw::ClassicTurn { queue: 21, prio: 2 },
                1,
                true,
                false,
                now,
            ));
            let _g_peer_m = ok!(tr3.register_waiter(
                fw::ClassicTurn { queue: 22, prio: 2 },
                3,
                mesh,
                None,
                now + 1_000,
            ));
            assert!(tr3.render_yields_to_waiter(
                fw::ClassicTurn { queue: 21, prio: 2 },
                1,
                false,
                false,
                now + 1_000,
            ));
        }

        /* 3. Concurrent non-mesh renders queued ahead of a compute waiter still batch-wake. */
        {
            let mut tr4 = ok!(fw::ClassicEngineTrack::new());
            let slot_c = stamp_slot!(21);
            let (fc, _) = ok!(slot_c.push(true));
            ok!(tr4.note_compute_for_test(9, fc, false));
            tr4.note_contention(now);
            let g_r1 = ok!(tr4.register_waiter(fw::ClassicTurn { queue: 30, prio: 2 }, 1, rend, None, now));
            let g_r2 = ok!(tr4.register_waiter(fw::ClassicTurn { queue: 31, prio: 2 }, 2, rend, None, now + 1_000));
            let g_c3 = ok!(tr4.register_waiter(fw::ClassicTurn { queue: 32, prio: 2 }, 3, comp, None, now + 2_000));
            assert_eq!(slot_c.retire_hardirq(1, 1), 1);
            let (n, _) = tr4.take_next_wakes(now + 3_000, &mut wakes);
            assert_eq!(n, 2);
            for f in wakes[..n].iter_mut().filter_map(Option::take) {
                f.signal();
            }
            checks!(
                shim::fence_is_signaled(g_r1.raw()),
                shim::fence_is_signaled(g_r2.raw()),
                !shim::fence_is_signaled(g_c3.raw())
            );
        }

        /* 4. Same-VM LongCompute when sep_long is true: higher priority yields immediately,
         *    equal/lower priority yields once aged by CLASSIC_AGE_TURNS. */
        for (r_prio, l_prio, age_turns) in [
            (2u8, 1u8, 0u64),
            (2, 2, fw::CLASSIC_AGE_TURNS),
            (0, 0, fw::CLASSIC_AGE_TURNS),
            (2, 3, fw::CLASSIC_AGE_TURNS),
        ] {
            let mut tr5 = ok!(fw::ClassicEngineTrack::new());
            tr5.set_sep_long_for_test(true);
            tr5.note_contention(now);
            let slot_sr = stamp_slot!(22);
            let (fr, _) = ok!(slot_sr.push(false));
            ok!(tr5.note_render_for_test(1, fr, false, false));
            let r_turn = fw::ClassicTurn { queue: 40, prio: r_prio };
            let l_turn = fw::ClassicTurn { queue: 41, prio: l_prio };
            let g_long = ok!(tr5.register_waiter(l_turn, 1, long, None, now));
            if age_turns > 0 {
                assert!(!tr5.render_yields_to_waiter(r_turn, 1, false, false, now));
                tr5.advance_pub_turn_for_test(age_turns - 1);
                assert!(!tr5.render_yields_to_waiter(r_turn, 1, false, false, now));
                tr5.advance_pub_turn_for_test(1);
            }
            assert!(tr5.render_yields_to_waiter(r_turn, 1, false, false, now));
            let g_rend = ok!(tr5.register_waiter(r_turn, 1, rend, None, now + 1_000));
            assert_eq!(tr5.take_next_wakes(now + 2_000, &mut wakes).0, 0);
            assert_eq!(slot_sr.retire_hardirq(1, 1), 1);
            let (n, _) = tr5.take_next_wakes(now + 3_000, &mut wakes);
            assert_eq!(n, 1);
            ok!(wakes[0].take()).signal();
            assert!(shim::fence_is_signaled(g_long.raw()));
            assert!(!shim::fence_is_signaled(g_rend.raw()));
        }
    }

    #[test]
    fn test_vm_bind_break_before_make_clear_count() {
        let mut pt = ok!(uat::PgTable::new(core::ptr::null_mut()));
        let va = 0x2000_0000u64;
        let page = chip::PAGE_SIZE as u64;
        let prot = uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_READ
            | uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_WRITE;
        ok!(pt.prepare(va, 2 * page));
        assert_eq!(pt.clear_range(va, 2 * page), 0);
        pt.write_user(va, 2 * page, prot, |i| 0x8_0000_0000 + (i as u64) * page);
        assert_eq!(pt.clear_range(va, 2 * page), 2);
        assert_eq!(pt.clear_range(va, 2 * page), 0);
        pt.write_user(va, 2 * page, prot, |i| 0x9_0000_0000 + (i as u64) * page);
        assert_eq!(pt.clear_range(va, 2 * page), 2);
    }

    #[test]
    fn test_uat_reserved_region_oas_bounds() {
        let oas = 42u32;
        let lim = 1u64 << oas;
        checks!(
            /* Valid extents up to 1u64 << uat_oas (including 32/64 GiB+ RAM addresses). */
            uat::validate_reserved_region_oas(0x100_0000_0000, 0x4000, oas).is_ok(),
            uat::validate_reserved_region_oas(0x106_0000_0000, 0xbc000, oas).is_ok(),
            uat::validate_reserved_region_oas(0x110_0000_0000, 0x8000, oas).is_ok(),
            uat::validate_reserved_region_oas(lim - 0x4000, 0x4000, oas).is_ok(),
            /* Zero size, misaligned start, out-of-OAS end, overflow, and invalid OAS width. */
            uat::validate_reserved_region_oas(0x100_0000_0000, 0, oas).is_err(),
            uat::validate_reserved_region_oas(0x100_0000_1000, 0x4000, oas).is_err(),
            uat::validate_reserved_region_oas(lim - 0x4000, 0x8000, oas).is_err(),
            uat::validate_reserved_region_oas(lim, 0x4000, oas).is_err(),
            uat::validate_reserved_region_oas(u64::MAX - 0x3fff, 0x4000, oas).is_err(),
            uat::validate_reserved_region_oas(0x100_0000_0000, 0x4000, 64).is_err(),
            /* Touching/disjoint extents pass; overlapping extents fail. */
            uat::validate_reserved_extents(
                &[(0x106_0000_0000, 0x4000), (0x106_0000_4000, 0x8000), (lim - 0x4000, 0x4000)],
                oas,
            )
            .is_ok(),
            /* Identical duplicate phandle alias and full nested containment pass. */
            uat::validate_reserved_extents(
                &[(0x106_0000_0000, 0x8000), (0x106_0000_0000, 0x8000)],
                oas,
            )
            .is_ok(),
            /* Parent before child and children before parent (e.g. gfx/gfx1 in fw-data). */
            uat::validate_reserved_extents(
                &[(0x106_0000_0000, 0x8000), (0x106_0000_4000, 0x4000)],
                oas,
            )
            .is_ok(),
            uat::validate_reserved_extents(
                &[
                    (0x100_0245_8000, 0x000c_0000),
                    (0x100_0252_0000, 0x000b_4000),
                    (0x100_0245_8000, 0x0018_4000),
                ],
                oas,
            )
            .is_ok(),
            uat::validate_reserved_extents(
                &[
                    (0x100_0245_8000, 0x0018_4000),
                    (0x100_0245_8000, 0x000c_0000),
                    (0x100_0252_0000, 0x000b_4000),
                ],
                oas,
            )
            .is_ok(),
            /* Partial/straddling overlaps fail in both orders, even inside a parent. */
            uat::validate_reserved_extents(
                &[(0x106_0000_0000, 0x8000), (0x106_0000_4000, 0x8000)],
                oas,
            )
            .is_err(),
            uat::validate_reserved_extents(
                &[(0x106_0000_4000, 0x8000), (0x106_0000_0000, 0x8000)],
                oas,
            )
            .is_err(),
            uat::validate_reserved_extents(
                &[
                    (0x106_0000_0000, 0x1_0000),
                    (0x106_0000_0000, 0x8000),
                    (0x106_0000_4000, 0x8000),
                ],
                oas,
            )
            .is_err(),
            uat::validate_reserved_extents(&[(lim - 0x4000, 0x8000)], oas).is_err(),
        );
    }

    #[test]
    fn test_vm_alias_tracking_and_footprint_fast_path() {
        const PG: u64 = 0x4000;
        let mk = |size, bo_offset, single_page, key| vm::VmMapping {
            size,
            bo_offset,
            prot: VM_RW,
            single_page,
            allow_cont: false,
            evicted: false,
            kunit_bo_key: key,
            _bo: None,
        };
        let mut maps = vm::Mappings::new();
        let mut dead: KVVec<kernel::sync::aref::ARef<gem::AuroraBo>> = KVVec::new();
        ok!(maps.reserve(16, GFP_KERNEL));
        checks!(!maps.has_aliases());

        // 1) Distinct single-VA mappings stay unaliased and do not bump epoch.
        let u1 = maps.insert(0x10_0000, mk(4 * PG, 0, false, 1));
        let u2 = maps.insert(0x20_0000, mk(4 * PG, 0, false, 2));
        checks!(
            !u1.live_alias,
            !u1.epoch_bump,
            !u2.live_alias,
            !u2.epoch_bump,
            !maps.has_aliases(),
        );

        // 2) Mapping BO 1 at a second VA transitions 1 -> 2 and trips live_alias + epoch_bump.
        let u_alias = maps.insert(0x30_0000, mk(4 * PG, 0, false, 1));
        checks!(u_alias.live_alias, u_alias.epoch_bump, maps.has_aliases());
        // Removing one alias transitions 2 -> 1 and clears has_aliases().
        checks!(maps.clear(0x30_0000, 4 * PG, &mut dead), !maps.has_aliases());

        // 3) Partial unbind in the middle splits BO 1 into two mappings (1 -> 2 -> 1).
        checks!(maps.clear(0x10_0000 + PG, PG, &mut dead), maps.has_aliases());
        // Head-trimming the right split keeps count at 2.
        checks!(maps.clear(0x10_0000 + 2 * PG, PG, &mut dead), maps.has_aliases());
        // Removing the right split returns BO 1 to 1 mapping.
        checks!(maps.clear(0x10_0000 + 3 * PG, PG, &mut dead), !maps.has_aliases());

        // 4) Single-page mapping always enables alias resolution until unbound.
        let u_sp = maps.insert(0x40_0000, mk(8 * PG, 0, true, 3));
        checks!(u_sp.live_alias, u_sp.epoch_bump, maps.has_aliases());
        checks!(maps.clear(0x40_0000, 8 * PG, &mut dead), !maps.has_aliases());

        // 5) Missing BO-count reservation latches fail-closed fallback, and take_all() resets it.
        let mut fb_maps = vm::Mappings::new();
        ok!(fb_maps.reserve_map_only(2, GFP_KERNEL));
        let u_fb = fb_maps.insert(0x10_0000, mk(4 * PG, 0, false, 7));
        checks!(u_fb.live_alias, u_fb.epoch_bump, fb_maps.has_aliases());
        let (_old_tree, _old_bo) = fb_maps.take_all();
        checks!(!fb_maps.has_aliases());
        let u_dup2 = maps.insert(0x50_0000, mk(4 * PG, 0, false, 2));
        checks!(u_dup2.live_alias, u_dup2.epoch_bump, maps.has_aliases());
        let (_old_tree2, _old_bo2) = maps.take_all();
        checks!(!maps.has_aliases());

        // 5b) Contrasting map-only stream (48 distinct BOs without unmaps): spare refills keep
        //     average Vm::inner passes near 1 (at most 1 refill per SPARE_MAP_NODES maps).
        let passes = ok!(vm::Mappings::kunit_simulate_map_only_refill_passes(48));
        checks!(passes <= 48 + 4);

        // 5c) Temporal unmap + remap of the same BO at a new VA bumps alias_epoch (so footprints
        //     spanning the unmap/remap fail closed) while mapping a fresh BO at that VA does not.
        let mut tmaps = vm::Mappings::new();
        ok!(tmaps.reserve(8, GFP_KERNEL));
        let mut epoch = 0u64;
        let u_x_a = tmaps.insert(0x10_0000, mk(4 * PG, 0, false, 10));
        checks!(!u_x_a.live_alias, !u_x_a.epoch_bump, !tmaps.has_aliases());
        let att = |s, e| {
            let mut a = ring::Attachments { ranges: [(0, 0); ring::MAX_ATTACHMENTS], count: 1 };
            a.ranges[0] = (s, e);
            a
        };
        let fp_x_a = queue::Footprint::with_objects(
            att(0x10_0000, 0x10_0000 + 4 * PG),
            vm::ObjectSpans::unaliased(epoch),
        );
        // Unmap BO 10 from VA A (1 -> 0 latches ever_unmapped).
        checks!(tmaps.clear(0x10_0000, 4 * PG, &mut dead), !tmaps.has_aliases());
        // Mapping a fresh BO 11 at VA B must NOT bump epoch -> no false overlap with fp_x_a.
        let u_y_b = tmaps.insert(0x20_0000, mk(4 * PG, 0, false, 11));
        checks!(!u_y_b.live_alias, !u_y_b.epoch_bump, !tmaps.has_aliases());
        if u_y_b.epoch_bump {
            epoch += 1;
        }
        let fp_y_b = queue::Footprint::with_objects(
            att(0x20_0000, 0x20_0000 + 4 * PG),
            vm::ObjectSpans::unaliased(epoch),
        );
        checks!(!fp_x_a.overlaps(&fp_y_b));
        // Remapping previously-unmapped BO 10 at VA C bumps epoch (without live_alias) -> overlap!
        let u_x_c = tmaps.insert(0x30_0000, mk(4 * PG, 0, false, 10));
        checks!(!u_x_c.live_alias, u_x_c.epoch_bump, !tmaps.has_aliases());
        if u_x_c.epoch_bump {
            epoch += 1;
        }
        let fp_x_c = queue::Footprint::with_objects(
            att(0x30_0000, 0x30_0000 + 4 * PG),
            vm::ObjectSpans::unaliased(epoch),
        );
        checks!(fp_x_a.overlaps(&fp_x_c));

        // 6) Footprint::overlaps() fast-path & fail-closed alias-transition matrix.
        let fast_e0_a = queue::Footprint::with_objects(
            att(0x1_0000, 0x2_0000),
            vm::ObjectSpans::unaliased(0),
        );
        let fast_e0_b = queue::Footprint::with_objects(
            att(0x3_0000, 0x4_0000),
            vm::ObjectSpans::unaliased(0),
        );
        let fast_e0_ov = queue::Footprint::with_objects(
            att(0x1_8000, 0x2_8000),
            vm::ObjectSpans::unaliased(0),
        );
        let fast_e1_b = queue::Footprint::with_objects(
            att(0x3_0000, 0x4_0000),
            vm::ObjectSpans::unaliased(1),
        );
        let mut resolved_b = vm::ObjectSpans::empty();
        resolved_b.push(1, 0, PG);
        let fp_resolved_b = queue::Footprint::with_objects(att(0x3_0000, 0x4_0000), resolved_b);
        let fp_unmapped_b = queue::Footprint::with_objects(
            att(0x3_0000, 0x4_0000),
            vm::ObjectSpans::empty(),
        );

        checks!(
            // Same unaliased epoch + disjoint VAs -> disjoint.
            !fast_e0_a.overlaps(&fast_e0_b),
            // Overlapping VAs still overlap on fast path.
            fast_e0_a.overlaps(&fast_e0_ov),
            // Different alias epochs (transient alias created in between) -> fail closed.
            fast_e0_a.overlaps(&fast_e1_b),
            // Mixed fast + resolved with backing objects -> fail closed in both directions.
            fast_e0_a.overlaps(&fp_resolved_b),
            fp_resolved_b.overlaps(&fast_e0_a),
            // Mixed fast + resolved with zero backing objects -> no false hazard.
            !fast_e0_a.overlaps(&fp_unmapped_b),
        );

        // 7) Footprint::copy_into() preserves both unaliased and resolved object spans.
        let mut dst = queue::Footprint::empty();
        fp_resolved_b.copy_into(&mut dst);
        checks!(dst.overlaps(&fp_resolved_b), dst.overlaps(&fast_e0_a));
        fast_e0_b.copy_into(&mut dst);
        checks!(!dst.overlaps(&fast_e0_a), dst.overlaps(&fast_e1_b));
    }
}
