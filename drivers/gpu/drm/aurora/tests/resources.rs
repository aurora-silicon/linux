// SPDX-License-Identifier: GPL-2.0-only

//! KUnit tests: TVB sizing, render targets, buffer pools, freelists, and scratch.

#[kernel::macros::kunit_tests(aurora_gpu_resources)]
mod suite {
    use super::super::helpers::*;
    use crate::*;
    use fw::CachedFamily;
    use kernel::init::InPlaceInit;
    use kernel::prelude::*;
    use kernel::uapi;

    #[test]
    fn test_m5_publication_and_compute_stamps() {
        use fence::m5_compute_stamp as done;
        for raw in [0x100, 0x201, 0x2ff, 0x301, 0x8000_0200] {
            checks!(!target::stamp_passed(raw, 0x200, true));
            eqs!(done(raw, 1) => 1);
        }
        checks!(target::stamp_passed(0x201, 0x200, false),
            target::stamp_passed(0, 0xffff_ff00, true),
            queue::target_stamp_drained(0x8000_0000, None, true),
            queue::target_stamp_drained(0x201, None, true),
            !queue::target_stamp_drained(0x8000_0000, Some(0), true),
            !queue::target_stamp_drained(0x201, Some(0), true),
            queue::target_stamp_drained(0, Some(0), true));
        eqs!(done(0x200, 1) => 2, done(0x300, 1) => 3, done(1, 0xff_ffff) => 0xff_ffff,
            done(0, 0xff_ffff) => 0, done(0x100, 0x100_0000) => 1);
    }

    #[test]
    fn test_sksm_pool_tables() {
        const GVA: u64 = 0x70_0410_0000;
        let g17p = |is_render| queue::SksmPoolLayout::new(false, is_render, GVA);
        let m5 = |board| queue::SksmPoolLayout::m5_with_blocks(
            board, false, GVA, resources::DEFAULT_POOL_BLOCKS);
        /* Layout, then offset, stride and tag of its run list. */
        for (l, runs, stride, tag) in [
            (g17p(false), 0x20_0000usize, 8usize, 0x100u64 << 52),
            (g17p(true), 0x20_0000, 0x40, 0x100u64 << 52),
            (m5(&chip::M5_J714), 0x80_0000, 8, 0),
            (m5(&chip::M5_J813), 0x40_0000, 0x40, 0x200u64 << 52),
        ] {
            let (first, pages) = (GVA + l.table_bytes as u64, l.blocks * l.blk_bytes / 0x1000);
            let (spans, mut mis, mut out) = (l.table_spans(), 0usize, 0usize);
            for q in 0..l.table_bytes / 8 {
                let off = q * 8;
                let want = if q < pages {
                    first + q as u64 * 0x1000
                } else if off >= runs && (off - runs) % stride == 0
                    && (off - runs) / stride < l.blocks
                {
                    (first + ((off - runs) / stride * l.blk_bytes) as u64) | tag
                } else { 0 };
                if l.table_qword(q) != want { mis += 1; }
                if want != 0 && !spans.iter().any(|&(o, n)| (o..o + n).contains(&off)) { out += 1; }
            }
            let written: usize = spans.iter().map(|&(_, n)| n).sum();
            eqs!(mis => 0, out => 0, l.total => l.table_bytes + l.blocks * l.blk_bytes);
            checks!(written * 8 <= l.table_bytes);
        }
    }

    #[test]
    fn test_sksm_pool_split_cache_attributes() {
        const GVA: u64 = 0x70_0410_0000;
        const PG: usize = chip::PAGE_SIZE;
        let check_layout = |l: queue::SksmPoolLayout| {
            checks!(l.table_bytes > 0, l.table_bytes % PG == 0,
                l.total > l.table_bytes, l.total % PG == 0);
            for (off, len) in l.table_spans() {
                checks!(off.saturating_add(len) <= l.table_bytes);
            }
        };
        for board in [
            &chip::M5_J714, &chip::M5_J716C, &chip::M5_J775D, &chip::M5_J700_26B123,
            &chip::M5_J813, &chip::M5_J704, &chip::M5_J873,
        ] {
            for is_render in [false, true] {
                for blocks in [resources::DEFAULT_POOL_BLOCKS, 24] {
                    check_layout(queue::SksmPoolLayout::m5_with_blocks(
                        board, is_render, GVA, blocks,
                    ));
                }
            }
        }
        for is_render in [false, true] {
            check_layout(queue::SksmPoolLayout::new(false, is_render, GVA));
            check_layout(queue::SksmPoolLayout::g17p_with_blocks(is_render, GVA, 32));
        }
        for (uscs, dir_lanes) in [(12, 12), (20, 26)] {
            for is_render in [false, true] {
                let l = ok!(queue::SksmPoolLayout::g18_with_blocks(
                    is_render, GVA, hal400::DEFAULT_COMPUTE_BLOCKS, uscs, dir_lanes,
                ));
                let plan = ok!(hal400::UmaPlan::for_topology(uscs, dir_lanes));
                checks!(l.table_bytes > 0, l.table_bytes % PG == 0,
                    l.total > l.table_bytes, l.total % PG == 0,
                    plan.block_list_off + 0x4000 <= l.table_bytes);
            }
        }
        /* Verify split page-table attributes across boundary: [0, split) uncached shared,
         * [split, len) GPU-cached, with both standard and native_gpu (T8132/G16+) PTE bits. */
        let mut pages = [0u64; 6];
        for (i, pa) in pages.iter_mut().enumerate() {
            *pa = 0x9_0000_0000 + (i as u64) * (PG as u64);
        }
        let split = 2usize;
        for native_gpu in [false, true] {
            let mut pt = ok!(uat::PgTable::new(core::ptr::null_mut()));
            pt.native_gpu = native_gpu;
            let xlat = |pte: u64| if native_gpu { uat::to_native_gpu_pte(pte) } else { pte };
            ok!(pt.map_fw_pages_with(GVA, &pages, |i| {
                if i < split { uat::PTE_GPU_SHARED_RW } else { uat::PTE_GPU_CACHED_RW }
            }));
            for (i, &pa) in pages.iter().enumerate() {
                let want = if i < split {
                    uat::PTE_GPU_SHARED_RW
                } else {
                    uat::PTE_GPU_CACHED_RW
                };
                eqs!(pt.lookup(GVA + (i as u64) * (PG as u64)) => pa | xlat(want));
            }
            eqs!(pt.downgrade_cached_range(GVA, (pages.len() * PG) as u64)
                => (pages.len() - split) as u64);
            for (i, &pa) in pages.iter().enumerate() {
                eqs!(pt.lookup(GVA + (i as u64) * (PG as u64))
                    => pa | xlat(uat::PTE_GPU_SHARED_RW));
            }
            let _ = pt.unmap_range(GVA, (pages.len() * PG) as u64);
            uat::PgTable::free_pt_pages(core::ptr::null_mut(), pt.take_freed_pt());
        }
    }

    #[test]
    fn test_m5_tvb_chunks() {
        let (mut chunks, mut i) = ([0; 3], 0);
        ok!(queue::tvb_chunks(145, true, |n| { chunks[i] = n; i += 1; Ok(()) }));
        eqs!(chunks => [64, 64, 17]);
        for err in [ENOMEM, ENOSPC, EIO] {
            let mut made = 0;
            let res = queue::tvb_chunks(145, true, |n| {
                if made != 0 { return Err(err); }
                made += n; Ok(())
            });
            eqs!(made => 64, res => if err == EIO { Err(err) } else { Ok(()) },
                queue::tvb_chunks(64, true, |_| Err(err)) => Err(err));
        }
    }

    #[test] fn test_graph_release_kills_once() {
        use queue::{graph_release, GraphRelease as R};
        const T: bool = true; const F: bool = false;
        let q = |kill| R::Quarantine { kill };
        for (h, st, dr, ack, k, fail, ex, exp) in [
            (T, F, T, F, F, F, F, R::Release), (T, F, F, F, F, F, F, q(T)),
            (T, F, F, F, T, F, F, q(F)), (T, F, T, F, T, F, F, q(F)),
            (T, F, T, T, F, F, F, q(T)), (F, F, T, F, F, F, F, q(F)),
            (F, T, F, F, F, F, F, R::Free), (F, T, T, F, T, F, F, R::Free),
        ] { eqs!(graph_release(h, st, dr, ack, k, fail, ex) => exp); }
    }

    #[test] fn test_next_freelist_gen_wraps_nonzero() {
        use queue::next_freelist_gen as f;
        eqs!(f(0) => 1, f(1) => 2, f(41) => 42, f(u64::MAX) => 1);
    }

    #[test] fn test_g17p_compute_pool_settled_before_release() {
        use core::sync::atomic::AtomicU64;
        use queue::{compute_quarantine_pool_settled as s, quarantine_restarted_since_kill as rsk};
        checks!(s(true, true, || false, false, false), s(false, false, || false, false, false),
            s(false, true, || true, false, false), !s(false, true, || false, false, false),
            s(false, true, || false, true, false), s(false, true, || false, false, true));
        /* Recovery triggered by ContextKill itself must not count as a post-kill restart. */
        let ack_rgen = AtomicU64::new(0);
        checks!(!rsk(true, false, 6, 5, &ack_rgen),
            !rsk(true, true, 6, 5, &ack_rgen),
            !s(false, true, || false, rsk(true, true, 6, 5, &ack_rgen), false),
            rsk(true, true, 7, 5, &ack_rgen),
            s(false, true, || false, rsk(true, true, 7, 5, &ack_rgen), false),
            !rsk(false, false, 5, 5, &AtomicU64::new(0)),
            rsk(false, false, 6, 5, &AtomicU64::new(0)));
    }

    #[test] fn test_failed_context_killed_once_before_pooling() {
        use queue::{graph_release, quarantine_settled, GraphRelease as R};
        const T: bool = true; const F: bool = false;
        let q = |kill| R::Quarantine { kill };
        for (h, st, dr, ack, k, fail, ex, exp) in [
            (T, F, T, F, F, F, F, R::Release), (T, F, T, F, F, T, F, q(T)),
            (T, F, T, F, T, T, F, q(F)), (F, T, T, F, F, T, F, R::Free),
        ] { eqs!(graph_release(h, st, dr, ack, k, fail, ex) => exp); }
        for (k, ack, dr, r, st, exp) in [
            (T, F, T, F, F, F), (T, F, T, T, F, F), (T, T, F, F, F, T), (T, F, F, F, T, T),
            (F, F, T, F, F, T), (F, F, F, T, F, T), (F, F, F, F, F, F),
        ] { eqs!(quarantine_settled(k, ack, || dr, r, st) => exp); }
    }

    #[test]
    fn test_m5_pool_growth_on_worker() {
        use queue::{pool_wait as pw, PoolWait as P};
        eqs!(pw(true, Some(1u32)) => P::KeepForWorker, pw(true, None::<u32>) => P::KeepForWorker,
            pw(false, Some(1u32)) => P::Retire(1), pw(false, None::<u32>) => P::Grow);
    }

    #[test]
    fn test_m5_mesh_storage_on_worker() {
        use queue::prepare_on_worker as k;
        checks!(k(false, true), !k(false, false), !k(true, true), !k(true, false));
    }

    #[test]
    fn test_sksm_target_growth_on_worker() {
        use queue::prepare_on_worker as k;
        checks!(!k(true, true), !k(true, false), k(false, true), !k(false, false));
    }

    #[test]
    fn test_classic_compute_pool_on_worker() {
        use queue::prepare_on_worker as k;
        checks!(k(false, true), !k(false, false), !k(true, true));
    }

    #[test]
    fn test_sksm_pool_scrub_after_restore() {
        let mut p = queue::BulkScrub::default();
        p.mapped(); checks!(!p.usable()); p.fresh(); checks!(p.usable());
        p.mapped(); checks!(!p.usable(), !queue::BulkScrub::default().usable());
    }

    #[test]
    fn test_sksm_render_bulk_scrub_after_restore() {
        let mut b = queue::BulkScrub::default();
        b.mapped(); checks!(!b.usable()); b.fresh(); checks!(b.usable());
        b.mapped(); checks!(!b.usable());
    }

    #[test]
    fn test_sksm_dirty_pools_never_handed_out() {
        let mut b = queue::BulkScrub::default();
        b.mapped(); checks!(!b.usable(), b.pending());
        let g1 = ok!(b.begin()); checks!(!b.usable(), !b.pending(), b.begin().is_none());
        b.finish(g1, true); checks!(b.usable()); b.mapped(); checks!(!b.usable());
        let g2 = ok!(b.begin()); b.dropped(); b.fresh(); checks!(b.usable());
        b.mapped(); b.finish(g2, true); checks!(!b.usable(), b.pending());
        let g3 = ok!(b.begin()); b.finish(g3, false);
        checks!(!b.usable(), !b.pending(), !queue::BulkScrub::default().usable());
    }

    #[test]
    fn test_sksm_render_dirty_bulks_never_handed_out() {
        eqs!(fw::render_checkout_slot(0, 0b10, 0b11) => Some(1),
            fw::render_checkout_slot(0b10, 0b10, 0b11) => Some(0),
            fw::render_checkout_slot(0b11, 0, 0) => Some(2));
        let mut b = queue::BulkScrub::default();
        b.mapped(); let g = ok!(b.begin()); checks!(!b.usable());
        b.finish(g, true); checks!(b.usable()); b.mapped(); checks!(!b.usable());
    }

    #[test]
    fn test_g17p_tvb_growth_on_worker() {
        use queue::{prepare_on_worker as k, tvb_step as st, TvbStep as T};
        eqs!(st(64, 64, true, false, true) => T::Hold, st(80, 64, false, false, true) => T::Hold,
            st(48, 64, true, true, false) => T::Grow { idle: true },
            st(48, 64, false, true, true) => T::Hold, st(48, 64, false, false, false) => T::Defer,
            st(48, 64, false, false, true) => T::Grow { idle: false });
        for s in [T::Hold, T::Defer, T::Grow { idle: true }] {
            let g = matches!(s, T::Grow { .. }); eqs!(k(!g, true) => g); checks!(!k(!g, false));
        }
    }

    #[test]
    fn test_pressure_warm_pool_shrink() {
        use core::sync::atomic::{AtomicU32, Ordering::Relaxed};
        use fw::CachedPairStep::{Scrub, Trim, Wait};
        use kernel::time::{Delta, Instant, Monotonic};
        let (ms, t0) = (Delta::from_millis, Instant::<Monotonic>::now());
        let (kept, bulks) = (AtomicU32::new(0), AtomicU32::new(0));
        let g = |done| TestGraph::new([0; 64], &kept, &bulks, done);
        let mut pool = fw::IdlePool::<TestGraph<'_>, 8>::new();
        pool.put(1, ok!(g(true)), t0);
        pool.put(3, ok!(g(false)), t0);
        /* Normal timer keeps slot 1 warm; pressure shrink releases even the last warm
         * finished graph while leaving in-flight (done=false) and held slots alone. */
        eqs!(pool.shrink_all_warm(1 << 1) => 0, pool.warm() => (1 << 1) | (1 << 3));
        eqs!(pool.shrink_all_warm(0) => 1, pool.warm() => 1 << 3, bulks.load(Relaxed) => 1);
        pool.clear();

        /* Classic cached pairs: keep_warm=true keeps the lowest scrubbed pair warm,
         * while keep_warm=false trims it immediately (still honoring scrub & quarantine). */
        let pairs = [Some((0u64, ms(10))), Some((42u64, ms(100)))];
        eqs!(
            fw::cached_pair_step_ex(&pairs, true, true) => Scrub(1),
            fw::cached_pair_step_ex(&[Some((0u64, ms(10)))], true, true) => Wait(Some(ms(29_990))),
            fw::cached_pair_step_ex(&[Some((0u64, ms(10)))], true, false) => Trim(0),
            fw::cached_pair_step_ex(&[Some((0u64, ms(10)))], false, false)
                => Wait(Some(fw::CLASSIC_RENDER_TRIM_IDLE))
        );
    }

    #[test]
    fn test_process_pool_shares() {
        use file::{may_take as mt, share_reserve as sr, QuotaKind as Q};
        checks!(mt(0, 31, 32, false), mt(16, 16, 32, false), !mt(16, 28, 32, false),
            mt(16, 20, 32, false), mt(27, 27, 32, true), !mt(28, 28, 32, true),
            mt(83, 83, 96, true), !mt(84, 84, 96, true));
        eqs!(sr(20) => 2, sr(4) => 1);
        let spec = ok!(chip::lookup_by_id(0x8132));
        let (quota, mut held) = (ok!(file::FileQuota::new(spec)), KVec::new());
        let vms = quota.pool(Q::Vm);
        eqs!(vms as usize => spec.user_asid_count(), quota.pool(Q::Queue) => chip::MAX_QUEUE_POOL);
        while let Ok(c) = quota.claim(Q::Vm) { ok!(held.push(c, GFP_KERNEL)); }
        eqs!(held.len() as u32 => vms - sr(vms), quota.held(Q::Vm) => vms - sr(vms));
        let q = ok!(held.pop()); eqs!(quota.claim(Q::Vm).err() => Some(ENOSPC));
        drop(q); drop(ok!(quota.claim(Q::Vm))); drop(held); eqs!(quota.held(Q::Vm) => 0);
        let mut qs = KVec::new();
        for _ in 0..chip::MAX_QUEUE_POOL { ok!(qs.push(ok!(quota.claim(Q::Queue)), GFP_KERNEL)); }
        drop(qs);
        let (proc_a, proc_b) = (1usize, 2usize);
        let (mut qa, mut qb) = (KVec::new(), KVec::new());
        for _ in 0..16 {
            ok!(qa.push(ok!(quota.claim_as(proc_a, None, Q::Queue)), GFP_KERNEL));
        }
        for _ in 0..12 {
            ok!(qb.push(ok!(quota.claim_as(proc_b, None, Q::Queue)), GFP_KERNEL));
        }
        eqs!(quota.claim_as(proc_a, None, Q::Queue).err() => Some(ENOSPC));
        for _ in 0..4 {
            ok!(qb.push(ok!(quota.claim_as(proc_b, None, Q::Queue)), GFP_KERNEL));
        }
        eqs!(quota.claim_as(proc_b, None, Q::Queue).err() => Some(ENOSPC));
        drop(qb);
        for _ in 0..16 {
            ok!(qa.push(ok!(quota.claim_as(proc_a, None, Q::Queue)), GFP_KERNEL));
        }
        drop(qa);
        let sqs = quota.pool(Q::SksmQueue);
        eqs!(sqs as usize => fw::SKSM_QUEUE_LIMIT, sr(sqs) => 12);
        let (mut sqa, mut sqb) = (KVec::new(), KVec::new());
        while let Ok(c) = quota.claim_as(proc_a, None, Q::SksmQueue) {
            ok!(sqa.push(c, GFP_KERNEL));
        }
        eqs!(sqa.len() as u32 => sqs - sr(sqs), sqa.len() as u32 => 84);
        eqs!(quota.claim_as(proc_a, None, Q::SksmQueue).err() => Some(ENOSPC));
        for _ in 0..sr(sqs) {
            ok!(sqb.push(ok!(quota.claim_as(proc_b, None, Q::SksmQueue)), GFP_KERNEL));
        }
        eqs!(sqb.len() as u32 => 12);
        eqs!(quota.claim_as(proc_a, None, Q::SksmQueue).err() => Some(ENOSPC));
        for _ in sr(sqs)..(sqs / 2) {
            ok!(sqb.push(ok!(quota.claim_as(proc_b, None, Q::SksmQueue)), GFP_KERNEL));
        }
        eqs!(sqb.len() as u32 => sqs / 2);
        eqs!(quota.claim_as(proc_b, None, Q::SksmQueue).err() => Some(ENOSPC));
        drop((sqa, sqb));
        checks!(
            queue::park_owner_matches(Some(10), None),
            queue::park_owner_matches(None, None),
            queue::park_owner_matches(Some(10), Some(10)),
            !queue::park_owner_matches(Some(20), Some(10)),
            !queue::park_owner_matches(None, Some(10)),
        );
        let (pairs, mut held_p) = (quota.pool(Q::ClassicRenderPair), KVec::new());
        while let Ok(c) = quota.claim(Q::ClassicRenderPair) { ok!(held_p.push(c, GFP_KERNEL)); }
        eqs!(held_p.len() as u32 => pairs - sr(pairs));
        checks!(Q::Vm.kept(), Q::ClassicRenderPair.kept(), Q::VmObject.kept(), Q::SksmQueue.kept(),
            !Q::Queue.kept(), !Q::SksmRenderGraph.kept(), !Q::SksmSecondGraph.kept());
    }

    #[test]
    fn test_tier3_queue_pool_and_lease() {
        use core::sync::atomic::{AtomicU32, Ordering};
        use file::QuotaKind as Q;

        let t6000 = ok!(chip::lookup_by_id(0x6000));
        let t8112 = ok!(chip::lookup_by_id(0x8112));
        let t8132 = ok!(chip::lookup_by_id(0x8132));
        let t8142 = ok!(chip::lookup_by_id(0x8142));
        eqs!(
            t6000.queue_pool() => chip::TIER3_QUEUE_LIMIT,
            t8112.queue_pool() => chip::TIER3_QUEUE_LIMIT,
            t8132.queue_pool() => chip::MAX_QUEUE_POOL,
            t8142.queue_pool() => chip::MAX_QUEUE_POOL
        );
        checks!(chip::TIER3_QUEUE_LIMIT > chip::MAX_QUEUE_POOL);

        let quota = ok!(file::FileQuota::new(t6000));
        eqs!(quota.pool(Q::Queue) => chip::TIER3_QUEUE_LIMIT);
        let mut claims = KVec::new();
        for _ in 0..(chip::MAX_QUEUE_POOL + 16) {
            ok!(claims.push(ok!(quota.claim(Q::Queue)), GFP_KERNEL));
        }
        eqs!(quota.held(Q::Queue) => chip::MAX_QUEUE_POOL + 16);
        drop(claims);

        let count = AtomicU32::new(0);
        for _ in 0..4 {
            assert!(fw::tier3_queue_try_inc(&count, 4).is_ok());
        }
        eqs!(fw::tier3_queue_try_inc(&count, 4).err() => Some(ENOSPC),
            count.load(Ordering::Acquire) => 4);
        count.fetch_sub(1, Ordering::AcqRel);
        assert!(fw::tier3_queue_try_inc(&count, 4).is_ok());
        eqs!(count.load(Ordering::Acquire) => 4);
    }

    #[test]
    fn test_sksm_target_layout() {
        use target::{SksmTargetLayout as Lay, TpcGeometry, DEFAULT_RECORD_STRIDE, M5_SEGMENTS};
        for (w, h, layers, utile, u) in [
            (2976u32, 1872u32, 1u16, 16u8, 1536u64), (3840, 2160, 1, 16, 2560),
            (4096, 4096, 1, 16, 4096), (4096, 4096, 4, 32, 4096), (8192, 8192, 1, 32, 4096),
            (16384, 16384, 1, 32, 16384), (16384, 16384, 32, 32, 524288),
        ] {
            let l = Lay::new(&render_target(w, h, layers, utile, false), 2);
            eqs!(
                l.tilemap => 80 * u, l.tpc => 128 * 2 * u, l.segment => l.tilemap,
                l.layer_off => target::align_up(80 * u, 0x1000),
                l.heap_off => l.layer_off + if layers > 1 { 0x100 } else { 0 },
                l.record => l.heap_off + 0x200,
            );
        }
        let desk = Lay::new(&render_target(2560, 1600, 1, 32, false), 2);
        let swap = Lay::new(&render_target(2976, 1872, 1, 16, false), 2);
        let uhd = Lay::new(&render_target(3840, 2160, 1, 16, false), 2);
        let few = Lay::new(&render_target(3840, 2160, 1, 16, true), 2);
        let max = Lay::new(&render_target(u32::MAX, u32::MAX, u16::MAX, 16, false), 8);
        let (m5, g17p) = (TpcGeometry::default_for(true), TpcGeometry::default_for(false));
        eqs!(
            (swap.tilemap, swap.record, swap.tpc) => (0x1_e000, 0x1_e200, 0x6_0000),
            (few.segment, few.tpc) => (0, uhd.tpc),
            Lay::new(&render_target(3840, 2160, 1, 16, false), 1).segment => 0,
            (max.tilemap, max.tpc, max.record) => (u64::MAX, u64::MAX, u64::MAX),
            m5.bytes(true) => 0x4c_0000, g17p.bytes(false) => 0x8_0000,
            m5.gtp_va(0x10_0250_0000, true) => [
                0x10_0250_0000, 0x10_0258_0000, 0x10_0298_0000, 0,
                0x10_0298_4000, 0x10_0298_8000, 0x10_0298_c000, 0x10_0299_0000,
            ],
            g17p.gtp_va(0x10_0250_0000, false) => [0x10_0250_0000, 0, 0, 0, 0, 0, 0, 0],
            // T6041: a render's own metadata copy takes gtp[4..8], at their offsets from gtp[4].
            m5.gtp_va_with_meta(0x10_0250_0000, true, Some(0x10_4200_0000)) => [
                0x10_0250_0000, 0x10_0258_0000, 0x10_0298_0000, 0,
                0x10_4200_0000, 0x10_4200_4000, 0x10_4200_8000, 0x10_4200_c000,
            ],
            m5.gtp_va_with_meta(0x10_0250_0000, true, None) => m5.gtp_va(0x10_0250_0000, true),
            g17p.gtp_va_with_meta(0x10_0250_0000, false, Some(0x10_4200_0000))
                => g17p.gtp_va(0x10_0250_0000, false),
            // The copy runs from gtp[4] to the end of the shared object's tail.
            crate::target::META_SLOT_BYTES => m5.bytes(true) - m5.gtp_va(0, true)[4],
        );
        {
            use crate::target::SksmTargets;
            let (copies, shared, m5_targets) = (
                SksmTargets::new(false, true, true), SksmTargets::new(false, true, false),
                SksmTargets::new(true, true, true),
            );
            // A T6041 graph allocates its copies before its first render; others never do.
            checks!(
                !copies.holds(&desk), shared.holds(&desk), m5_targets.holds(&desk),
                copies.render_meta(0).is_err(), matches!(shared.render_meta(0), Ok(None)),
                matches!(m5_targets.render_meta(0), Ok(None)),
            );
        }
        checks!(
            m5.holds(&desk, true), g17p.holds(&desk, false), g17p.holds(&swap, false),
            swap.record > DEFAULT_RECORD_STRIDE, uhd.record > DEFAULT_RECORD_STRIDE,
            !m5.holds(&max, true),
        );
        let (pages, gtp, end) =
            ((16u64 * 0x8_0000).div_ceil(0x8000), m5.gtp_va(0, true), m5.bytes(true));
        for k in [2u64, 4, 8] {
            for (i, sz, al) in [
                (2usize, 0x100 * M5_SEGMENTS, 0x100u64), (4, k * 0x300 + 0x680, 0x40),
                (5, k * 0x5c0, 0x40), (6, (pages.div_ceil(0x1800) + 1) * 8 * M5_SEGMENTS, 0x80),
                (7, 0x80, 0x40),
            ] {
                let next = ok!(gtp.get(i + 1..)).iter().copied().find(|&v| v != 0).unwrap_or(end);
                let base = *ok!(gtp.get(i));
                eqs!(base % al => 0);
                checks!(base + sz <= next);
            }
            let ranges = target::meta_clear_ranges(k as u32, pages);
            let want_sz = [
                k * 0x300 + 0x680,
                k * 0x5c0,
                (pages.div_ceil(0x1800) + 1) * 8 * M5_SEGMENTS,
                0x80,
            ];
            let mut prev_end = 0usize;
            for (idx, (&(off, len), &need)) in ranges.iter().zip(want_sz.iter()).enumerate() {
                eqs!(off as u64 => gtp[idx + 4] - gtp[4], len % 64 => 0);
                if idx == 2 {
                    eqs!(len % 128 => 0);
                }
                checks!(
                    off >= prev_end,
                    len as u64 >= need,
                    off + len <= target::META_SLOT_BYTES as usize,
                );
                prev_end = off + len;
            }
        }
        // T6041 4-cluster G17P max PB clear footprint covers both stock and Classic 4C floors
        // (37.6 KiB instead of 240 KiB, ~6.4x reduction), and saturating inputs remain bounded.
        let g17p_max_pages = (cmd::G17P_PB_BLOCK_SLOTS * cmd::G17P_PB_BLOCK_PAGES) as u64;
        let t6041 = target::meta_clear_ranges(4, g17p_max_pages);
        let t6041_bytes: usize = t6041.iter().map(|&(_, len)| len).sum();
        eqs!(t6041 => [(0x0, 0x1280), (0x4000, 0x2800), (0x8000, 0x1c00), (0xc000, 0x4000)],
             t6041_bytes => 0x9680);
        for &(off, len) in target::meta_clear_ranges(u32::MAX, u64::MAX).iter() {
            checks!(off + len <= target::META_SLOT_BYTES as usize);
        }
        for &(off, len) in target::meta_clear_ranges(0, 0).iter() {
            checks!(len >= 0x80, off + len <= target::META_SLOT_BYTES as usize);
        }
    }

    #[test]
    fn test_stamp_slot_coalesced_submit_helpers() {
        use kernel::dma_fence::RawDmaFence;
        let slot = stamp_slot!(91);
        let prod_slot = stamp_slot!(92);
        let mut p0 = ok!(slot.prepare(false));
        let (f1, s1, depth0) = ok!(slot.push_full_with_depth(&mut p0, None, fence::FwTimes::None));
        eqs!(depth0 => 0, slot.in_flight() => 1);
        let mut p1 = ok!(slot.prepare(false));
        let (_f2, s2, depth1) = ok!(slot.push_full_with_depth(&mut p1, None, fence::FwTimes::None));
        eqs!(depth1 => 1, slot.in_flight() => 2);

        let ts_node = ok!(fence::TsDropNode::new(KVec::new()));
        let ticks = [0u64; 2];
        // Mismatched stamp leaves timestamps unattached and returned to caller.
        let ret = slot.set_submit_meta(s1, None, 0x111, true, true, ticks.as_ptr(), Some(ts_node));
        checks!(ret.is_some(), !slot.host_timestamps_pending(), !slot.traversal_running());
        // Matching head stamp attaches timestamps, kick, ray, and ticks in one lock.
        checks!(slot.set_submit_meta(s2, None, 0x222, true, true, ticks.as_ptr(), ret).is_none());
        checks!(slot.host_timestamps_pending(), slot.traversal_running());

        let (pf1, ps1) = ok!(prod_slot.push(true));
        let (pf2, _) = ok!(prod_slot.push(true));
        let got = ok!(prod_slot.pending_fence_and_note_consumer(ps1));
        eqs!(got.raw() => pf1.raw());
        // Deduplicates duplicate producer, caps at 2 producers, marks own consumer,
        // and returns ts_pending in one lock acquisition.
        checks!(slot.finish_producers_and_ts_pending(
            s2,
            &[Some(&pf1), Some(&pf1), Some(&pf2), Some(&f1)],
            Some(&f1),
        ));
        slot.retire_hardirq(s2, 100);
        slot.drain_retired_timestamps();
        checks!(!slot.host_timestamps_pending());
        // After retirement, finish_producers_and_ts_pending reports no pending host timestamps.
        checks!(!slot.finish_producers_and_ts_pending(s2, &[], None));
        prod_slot.abort_all(ECANCELED);
    }

    #[test]
    fn test_m5_record_clear_range() {
        let layout = target::SksmTargetLayout::new(&render_target(32, 32, 1, 32, false), 2);
        for (m5, slot, stride, bytes, want) in [
            (true, 1, 0x8000, 0xc000, Some(0x8000..0xc000)),
            (false, 1, 0x8000, 0xc000, Some(0x8000..0x9200)), (true, 1, 0x8000, 0xbfff, None),
            (true, 0, 0x2000, 0x8000, None), (true, usize::MAX, 0x4000, usize::MAX, None),
        ] { eqs!(layout.clear_range(m5, slot, stride, bytes) => want); }
    }

    #[test]
    fn test_m5_render_plan() {
        use resources::{FragmentStorage, PoolGeometry, RenderProgram, StagePlan, TileStorage};
        let (mib, stg) = (|n: u64| n << 20, |f, p| StagePlan { resource_flags: f, ptc_max: p });
        let fits = |b, n| {
            let g = PoolGeometry::g17s(b, n)?;
            queue::m5_render_pool_fits(&g)
        };
        let policy = ok!(j714s_policy());
        let empty = ok!(policy.plan_render(core::iter::empty(), 2, 0));
        let max = ok!(resources::M5Policy::new(&chip::M5_J716C, &[0x3ff; 4], 10));
        let max_e = ok!(max.plan_render(core::iter::empty(), 2, 0));
        eqs!(
            empty.stages => [stg(0x54b, 122), stg(0x54b, 122)],
            (empty.minimum_bytes, empty.ideal_bytes) => (mib(44), mib(72)),
            (max_e.minimum_bytes, max_e.ideal_bytes) => (mib(88), mib(144)),
        );
        checks!(
            fits(&chip::M5_J714, 18).is_ok(), fits(&chip::M5_J714, 1024).is_ok(),
            fits(&chip::M5_J716C, 18).is_ok(), fits(&chip::M5_J716C, 1024).is_ok(),
            fits(&chip::M5_J775D, 1023).is_ok(),
        );
        let vtx = |p, s| Ok(RenderProgram::Vertex(FragmentStorage {
            primary_bytes: p, secondary_bytes: s, ..Default::default()
        }));
        let frag = |p, tg, ib, ms, aux| Ok(RenderProgram::Fragment(
            FragmentStorage { primary_bytes: p, auxiliary_count: aux, ..Default::default() },
            TileStorage { threadgroup_bytes: tg, imageblock_bytes: ib, multisample_bytes: ms },
        ));
        let programs = [vtx(4096, 64), frag(256, 0, 8, 0, 0)];
        let plan = ok!(policy.plan_render(programs.into_iter(), 2, 0));
        let hvy = ok!(policy.plan_render(
            [vtx(16384, 0), frag(2048, 4096, 128, 512, 3)].into_iter(), 2, 0,
        ));
        eqs!(
            plan.stages => [stg(0x4_0d4b, 512), stg(0x100_054b, 173)],
            (plan.minimum_bytes, plan.ideal_bytes) => (mib(44), mib(324)),
            hvy.stages => [stg(0x254b, 512), stg(0x1_0140_094b, 512)],
            (hvy.minimum_bytes, hvy.ideal_bytes) => (mib(48), mib(1040)),
        );
        for (st, aux, fl, ok_v) in [
            (0, 0, 0, true), (1, 2, 0, true), (0, 2, 0, false), (2, 0, 0, false), (1, 0, 1, false),
        ] { eqs!(RenderProgram::from_uapi(&rprog(st, 64, aux, 0, 0, fl)).is_ok() => ok_v); }
    }

    #[test]
    fn test_m5_render_programs_v2() {
        use resources::{RenderProgram, MESH_CLASS_MESH, MESH_CLASS_NONE, MESH_CLASS_TASK};
        let mesh = uapi::drm_aurora_render_program_flags_DRM_AURORA_RENDER_PROGRAM_MESH;
        let obj = uapi::drm_aurora_render_program_flags_DRM_AURORA_RENDER_PROGRAM_OBJECT;
        let task = uapi::drm_aurora_render_program_flags_DRM_AURORA_RENDER_PROGRAM_TASK;
        let entry = |st, threads, usage_flags, tg, ib| uapi::drm_aurora_render_program_v2 {
            legacy: rprog(st, 256, 0, tg, ib, 0), threads, usage_flags,
        };
        let class = |e| RenderProgram::from_uapi_v2(&e).map(|(_, c)| c);
        for (e, want) in [
            (entry(0, 0, 0, 0, 0), Ok(MESH_CLASS_NONE)),
            (entry(1, 0, 0, 0, 64), Ok(MESH_CLASS_NONE)),
            (entry(0, 32, mesh, 0x4000, 0), Ok(MESH_CLASS_MESH)),
            (entry(0, 3, obj, 0, 0), Ok(MESH_CLASS_MESH)),
            (entry(0, 64, obj | task, 0, 0), Ok(MESH_CLASS_TASK)),
        ] { eqs!(class(e) => want); }
        for bad in [
            entry(0, 32, mesh | obj, 0, 0), entry(0, 32, task, 0, 0),
            entry(0, 32, mesh | task, 0, 0), entry(0, 32, mesh | 1, 0, 0),
            entry(0, 32, 1 << 4, 0, 0), entry(1, 32, mesh, 0, 0), entry(0, 0, mesh, 0, 0),
            entry(0, 32, 0, 0, 0), entry(0, 32, mesh, 0, 64), entry(0, 0, 0, 0x100, 0),
        ] { eqs!(class(bad) => Err(EINVAL)); }
        let policy = ok!(j714s_policy());
        let empty = ok!(policy.plan_render(core::iter::empty(), 2, 0));
        let (staged, _) = ok!(RenderProgram::from_uapi_v2(&entry(0, 128, mesh, 0x1_0000, 0)));
        let plan = ok!(policy.plan_render([Ok(staged)].into_iter(), 2, 0));
        eqs!(
            (plan.stages[0].resource_flags >> 22) & 3 => 1,
            (empty.stages[0].resource_flags >> 22) & 3 => 0,
            plan.stages[1] => empty.stages[1], plan.mesh_class => MESH_CLASS_NONE,
        );
        checks!(plan.ideal_bytes >= empty.ideal_bytes);
    }

    #[test]
    fn test_graph_release_spares_traversal() {
        use kernel::dma_fence::RawDmaFence;
        use queue::{graph_release as gr, GraphRelease as GR};
        eqs!(gr(true, false, false, false, false, false, true) => GR::Quarantine { kill: false },
             gr(true, false, false, false, false, true, true) => GR::Quarantine { kill: true },
             gr(true, false, true, false, false, false, true) => GR::Release);
        let slot = stamp_slot!(32);
        let (f, s) = ok!(slot.push(true));
        slot.set_ray(s, true, true);
        checks!(slot.traversal_running());
        slot.time_out_all(ETIMEDOUT);
        checks!(shim::fence_is_signaled(f.raw()), slot.traversal_running());
        eqs!(slot.in_flight() => 0, slot.retire_hardirq(s, 1) => 0);
        checks!(!slot.traversal_running());
        let (_g, s2) = ok!(slot.push(true));
        slot.set_ray(s2, true, true);
        slot.time_out_all(ETIMEDOUT);
        checks!(slot.traversal_running());
        slot.end_held_traversal();
        checks!(!slot.traversal_running());
        let (_h, s3) = ok!(slot.push(true));
        slot.set_ray(s3, true, false);
        slot.time_out_all(ETIMEDOUT);
        checks!(!slot.traversal_running());
    }

    #[test]
    fn test_stage_a_cached_pool_restart() {
        use CachedFamily::{Context, Descriptor, Qrec};
        let mut pool = fw::FwPoolInner::default();
        let (sizes, mut prev) = ([0xc000, 0xc000, fw::SKSM_RENDER_QUEUE_SIZE], [0; 3]);
        for cycle in 0..4 {
            for (i, fam) in [Context, Descriptor, Qrec].into_iter().enumerate() {
                checks!(pool.reserve_cached(fam, sizes[i]));
                pool.stats.allocated(fam, true);
                let va = ok!(pool.alloc_va(sizes[i]));
                if cycle != 0 { assert_eq!(va, prev[i]); }
                prev[i] = va;
                pool.retain(fw::RetainedFwObj::kunit_entry(fam, 17, true));
            }
            eqs!(pool.cached.total_objs => 3, pool.stats.qrec_retained => 1);
            let retained = pool.release_cached();
            eqs!(retained.len() => 3, pool.cached.total_objs => 0, pool.cached.qrec_count => 0,
                 pool.cached.ctx_count => 0, pool.cached.desc_bytes => 0,
                 pool.stats.qrec_fresh => 0, pool.stats.qrec_retained => 0,
                 pool.stats.ctx_retained => 0, pool.stats.desc_retained => 0);
            checks!(pool.cached.is_released(), !pool.reserve_cached(Qrec, sizes[2]));
            for (va, sz) in prev.into_iter().zip(sizes) { pool.return_va(va, sz); }
            pool.cached.reset();
            checks!(pool.take_qrec(u64::MAX, u64::MAX).is_none(),
                    pool.take_ctx(u64::MAX).is_none());
        }
    }

    /// The first release times out while a recovery starts: no second one may follow it.
    #[test]
    fn test_pool_owner_pass_stops_for_a_recovery() {
        use core::cell::Cell;
        let recovering = Cell::new(false);
        let mut owners = kbuf!(25);
        let mut releases = 0;
        queue::for_each_pool_owner(&mut owners, || recovering.get(), |_, _| {
            releases += 1;
            recovering.set(true);
            true
        });
        eqs!(releases => 1, owners.len() => 25);

        /* Without one, every entry is visited once, also when entries go. */
        recovering.set(false);
        let mut owners = kbuf!(0);
        for n in 0u8..5 { ok!(owners.push(n, GFP_KERNEL)); }
        let mut seen = 0u32;
        queue::for_each_pool_owner(&mut owners, || recovering.get(), |owners, i| {
            let n = owners[i];
            seen += 1u32 << (4 * n);
            if n % 2 == 0 { let _ = owners.swap_remove(i); }
            n % 2 != 0
        });
        eqs!(seen => 0x11111, owners.len() => 2);
    }

    #[test]
    fn test_g17p_open_compute_pool_vacate_policy() {
        use queue::{
            g17p_open_compute_pool_vacate_due, OpenComputePoolVacateState, OpenPoolVacate,
            COMPUTE_OPEN_IDLE_NS,
        };
        let idle = OpenComputePoolVacateState {
            has_grown_pool: true,
            open: true,
            claimed: false,
            has_backlog: false,
            drained: true,
            pool_settled: true,
            killed: false,
            channel_ack_pending: false,
            traversal_running: false,
            restart_pending: false,
        };
        let t0 = 1_000_000_000u64;
        /* Pressure reclaim vacates immediately regardless of idle elapsed time. */
        eqs!(
            g17p_open_compute_pool_vacate_due(idle, t0 + 1, t0, false) => OpenPoolVacate::VacateNow,
            /* Idle timer waits until COMPUTE_OPEN_IDLE_NS (30 s) has elapsed, then vacates. */
            g17p_open_compute_pool_vacate_due(idle, t0 + 5_000_000_000, t0, true)
                => OpenPoolVacate::Wait(COMPUTE_OPEN_IDLE_NS - 5_000_000_000),
            g17p_open_compute_pool_vacate_due(idle, t0 + COMPUTE_OPEN_IDLE_NS, t0, true)
                => OpenPoolVacate::VacateNow
        );
        /* Every safety guard blocks both pressure reclaim and idle expiry. */
        let guards: [&dyn Fn(&mut OpenComputePoolVacateState); 10] = [
            &|s| s.has_grown_pool = false,
            &|s| s.open = false,
            &|s| s.claimed = true,
            &|s| s.has_backlog = true,
            &|s| s.drained = false,
            &|s| s.pool_settled = false,
            &|s| s.killed = true,
            &|s| s.channel_ack_pending = true,
            &|s| s.traversal_running = true,
            &|s| s.restart_pending = true,
        ];
        for mutate in guards {
            let mut st = idle;
            mutate(&mut st);
            eqs!(
                g17p_open_compute_pool_vacate_due(st, t0 + COMPUTE_OPEN_IDLE_NS * 2, t0, false)
                    => OpenPoolVacate::Skip,
                g17p_open_compute_pool_vacate_due(st, t0 + COMPUTE_OPEN_IDLE_NS * 2, t0, true)
                    => OpenPoolVacate::Skip
            );
        }
    }

    #[test]
    fn test_g17p_render_pool_give_back() {
        use queue::{g17p_render_pool_pressure_pick, g17p_wide_render_pools};
        /* Only the four-cluster 26B123 part places wide render pools in the shared window. */
        let t6041 = ok!(chip::lookup_by_id(0x6041));
        eqs!(
            g17p_wide_render_pools(t6041, 4) => true,
            g17p_wide_render_pools(t6041, 2) => false
        );
        /* Pressure gives back the least recently used pool first, one per placement retry. */
        eqs!(
            g17p_render_pool_pressure_pick([(30u64, 'a'), (10, 'b'), (20, 'c')]) => Some('b'),
            g17p_render_pool_pressure_pick([(5u64, 'a')]) => Some('a'),
            g17p_render_pool_pressure_pick(core::iter::empty::<(u64, char)>()) => None
        );
    }

    #[test]
    fn test_idle_fl_slot_state_machine() {
        use fw::{IdleFlClaim, IdleFlEntry, IdleFlSlot, IdleFlTable};
        let (j813, j704) = (
            ok!(chip::select_t8142_for_opp_count(13)),
            ok!(chip::select_t8142_for_opp_count(14)),
        );
        checks!(
            fw::sksm_idle_render_freelist_release(j813),
            fw::sksm_idle_render_freelist_release(j704),
            fw::sksm_idle_render_freelist_release(ok!(chip::lookup_by_id(0x8142))),
            !fw::sksm_idle_render_freelist_release(ok!(chip::lookup_by_id(0x6050))),
            !fw::sksm_idle_render_freelist_release(ok!(chip::lookup_by_id(0x8140))),
            fw::is_sksm_render_qid(0), fw::is_sksm_render_qid(1),
            fw::is_sksm_render_qid(31), !fw::is_sksm_render_qid(32),
            !fw::is_sksm_render_qid(63), fw::is_sksm_render_qid(64),
            fw::is_sksm_render_qid(95), !fw::is_sksm_render_qid(96),
        );

        let entry = |ta_qid, fs_qid, fl_gen, fl_slot, ta_prod, fs_prod| IdleFlEntry {
            ta_qid, fs_qid, fl_gen, fl_slot, ta_prod, fs_prod, stamp: 1, rgen: 0,
        };

        /* Unretired, timed-out (`settled_unfinished`), stale-rgen, or zero-stamp renders never
         * release their freelist asynchronously. */
        checks!(
            fw::idle_fl_entry_retired(7, false, 7, 2, 2),
            fw::idle_fl_entry_retired(9, false, 7, 2, 2),
            !fw::idle_fl_entry_retired(6, false, 7, 2, 2),
            !fw::idle_fl_entry_retired(7, true, 7, 2, 2),
            !fw::idle_fl_entry_retired(9, true, 7, 2, 2),
            !fw::idle_fl_entry_retired(7, false, 7, 3, 2),
            !fw::idle_fl_entry_retired(7, false, 0, 2, 2),
        );

        /* Armed -> Queued -> Cancelled in place before worker starts posting. */
        let mut tbl = IdleFlTable::new();
        let e0 = entry(0, 1, 7, 3, 6, 6);
        tbl.arm(0, entry(0, 1, 0, 3, 6, 6));
        eqs!(tbl.slot(0) => IdleFlSlot::Inactive);
        tbl.arm(0, e0);
        checks!(!tbl.has_pending(), tbl.queue_armed_if(|e| e.fs_qid == 1), tbl.has_pending());
        eqs!(
            tbl.slot(0) => IdleFlSlot::Queued(e0),
            tbl.claim_fast(0) => IdleFlClaim::StillActive,
            tbl.slot(0) => IdleFlSlot::Inactive,
            tbl.begin_next_queued() => None,
        );
        checks!(!tbl.has_pending());

        /* Armed -> Queued -> Posting -> Posted(seq) -> Claimed(Released(seq)). */
        let e2 = entry(4, 5, 9, 4, 12, 12);
        let e3 = entry(6, 7, 11, 6, 18, 18);
        tbl.arm(2, e2);
        tbl.arm(3, e3);
        /* Busy fs_qid=7 stays Armed while idle fs_qid=5 transitions to Queued. */
        checks!(tbl.queue_armed_if(|e| e.fs_qid != 7));
        eqs!(
            tbl.slot(2) => IdleFlSlot::Queued(e2),
            tbl.slot(3) => IdleFlSlot::Armed(e3),
            tbl.begin_next_queued() => Some((2, e2)),
            tbl.slot(2) => IdleFlSlot::Posting,
            tbl.claim_fast(2) => IdleFlClaim::WaitPosting,
        );
        checks!(tbl.has_pending());
        tbl.finish_posting(2, Some(42));
        checks!(!tbl.has_pending());
        eqs!(
            tbl.slot(2) => IdleFlSlot::Posted { posted_seq: 42 },
            tbl.claim_fast(2) => IdleFlClaim::Released(42),
            tbl.slot(2) => IdleFlSlot::Inactive,
            tbl.claim_fast(2) => IdleFlClaim::StillActive,
        );

        /* Error or unconsumed inner queues roll Posting back to Inactive. */
        checks!(tbl.queue_armed_if(|_| true));
        eqs!(tbl.begin_next_queued() => Some((3, e3)));
        tbl.finish_posting(3, None);
        eqs!(
            tbl.slot(3) => IdleFlSlot::Inactive,
            tbl.claim_fast(3) => IdleFlClaim::StillActive,
        );

        /* Armed slot cancelled directly by claim_fast without queueing. */
        let e4 = entry(8, 9, 13, 5, 24, 24);
        tbl.arm(4, e4);
        eqs!(
            tbl.claim_fast(4) => IdleFlClaim::StillActive,
            tbl.slot(4) => IdleFlSlot::Inactive,
        );

        /* clear_non_posting clears Armed/Queued/Posted while preserving Posting exclusion. */
        let e5 = entry(10, 11, 15, 7, 9, 9);
        let e6 = entry(12, 13, 17, 8, 12, 12);
        let e7 = entry(14, 15, 19, 9, 15, 15);
        let e8 = entry(16, 17, 21, 10, 18, 18);
        tbl.arm(5, e5);
        tbl.arm(6, e6);
        tbl.arm(7, e7);
        tbl.arm(8, e8);
        checks!(tbl.queue_armed_if(|e| e.fs_qid == 11 || e.fs_qid == 13 || e.fs_qid == 15));
        eqs!(
            tbl.begin_next_queued() => Some((5, e5)),
            tbl.begin_next_queued() => Some((6, e6)),
        );
        tbl.finish_posting(5, Some(77));
        /* Slot 5: Posted, Slot 6: Posting, Slot 7: Queued, Slot 8: Armed. */
        tbl.clear_non_posting();
        eqs!(
            tbl.slot(5) => IdleFlSlot::Inactive,
            tbl.slot(6) => IdleFlSlot::Posting,
            tbl.slot(7) => IdleFlSlot::Inactive,
            tbl.slot(8) => IdleFlSlot::Inactive,
            tbl.begin_next_queued() => None,
            tbl.claim_fast(6) => IdleFlClaim::WaitPosting,
            tbl.slot(6) => IdleFlSlot::Posting,
        );
        checks!(tbl.has_pending());
        tbl.finish_posting(6, None);
        checks!(!tbl.has_pending());
        eqs!(
            tbl.slot(6) => IdleFlSlot::Inactive,
            tbl.claim_fast(6) => IdleFlClaim::StillActive,
        );

        /* Posting that published before fail-stop still clears cleanly via clear_slot. */
        tbl.arm(6, e6);
        checks!(tbl.queue_armed_if(|e| e.fs_qid == 13));
        eqs!(tbl.begin_next_queued() => Some((6, e6)));
        tbl.clear_non_posting();
        eqs!(tbl.claim_fast(6) => IdleFlClaim::WaitPosting);
        tbl.finish_posting(6, Some(99));
        eqs!(tbl.slot(6) => IdleFlSlot::Posted { posted_seq: 99 });
        tbl.clear_slot(6);
        eqs!(
            tbl.slot(6) => IdleFlSlot::Inactive,
            tbl.claim_fast(6) => IdleFlClaim::StillActive,
        );

        /* cancel_fs_qid clears matching Armed/Queued entries while preserving Posting/Posted and
         * unrelated QIDs. */
        tbl.arm(5, e5);
        tbl.arm(6, e6);
        tbl.arm(7, e7);
        tbl.arm(8, e8);
        checks!(tbl.queue_armed_if(|e| e.fs_qid == 11 || e.fs_qid == 13 || e.fs_qid == 15));
        eqs!(
            tbl.begin_next_queued() => Some((5, e5)),
            tbl.begin_next_queued() => Some((6, e6)),
        );
        tbl.finish_posting(5, Some(101));
        tbl.cancel_fs_qid(11);
        tbl.cancel_fs_qid(13);
        tbl.cancel_fs_qid(15);
        tbl.cancel_fs_qid(17);
        eqs!(
            tbl.slot(5) => IdleFlSlot::Posted { posted_seq: 101 },
            tbl.slot(6) => IdleFlSlot::Posting,
            tbl.slot(7) => IdleFlSlot::Inactive,
            tbl.slot(8) => IdleFlSlot::Inactive,
        );
        tbl.finish_posting(6, None);
        tbl.clear_all();

        /* clear_slot and clear_all reset slots cleanly. */
        tbl.arm(1, entry(2, 3, 2, 1, 3, 3));
        tbl.arm(5, e5);
        tbl.clear_slot(1);
        eqs!(tbl.slot(1) => IdleFlSlot::Inactive);
        tbl.clear_all();
        eqs!(tbl.slot(5) => IdleFlSlot::Inactive);
    }

    #[test]
    fn test_sksm_v26b123_killed_undrained_and_queue_rebind() {
        use core::sync::atomic::{AtomicBool, AtomicU64, Ordering};
        use queue::{
            graph_release, quarantine_exit, sksm_finish_kill_escalation, sksm_graph_can_reclaim,
            sksm_owner_published, sksm_quarantine_releases_bound_ctx, sksm_rebind_queues_action,
            sksm_render_rebinds_fresh_queues, sksm_replace_queues_slot,
            sksm_take_retired_previous_queues, sksm_undrained_quarantine_reclaim,
            sksm_v26b123_hold_until_stop, sksm_v26b123_needs_kill_escalation, GraphRelease,
            QuarantineExit, RebindQueuesAction,
        };

        /*
         * 1. Killed-undrained v26b123 lifecycle through the shared `sksm_graph_can_reclaim()`
         *    entry point: quarantine -> late stamp arrives -> unrelated recovery restart ->
         *    stays quarantined -> kill acked -> transitions once to `held_until_stop` (dropping
         *    `sweep_due`) -> stays held until final stop -> frees.
         */
        let waiting = fw::QuarantineWaiting::new();
        let route = graph_release(true, false, false, false, false, true, false);
        eqs!(route => GraphRelease::Quarantine { kill: true });
        let mut held_until_stop = false;
        let kill_acked = AtomicBool::new(false);
        let kill_ack_rgen = AtomicU64::new(0);
        let cookie = 0x101u64;
        waiting.entered(held_until_stop);
        checks!(
            waiting.sweep_due(),
            !sksm_graph_can_reclaim(
                false, true, true, held_until_stop, true, cookie, true, &kill_acked,
                &kill_ack_rgen, 1, 1, false, true, true, || false, || false, || false, |_| false,
            ),
        );
        /* Late stamp + settled counters + kill ack + unrelated recovery gen 2 still must hold. */
        checks!(
            !sksm_graph_can_reclaim(
                false, true, true, held_until_stop, true, cookie, true, &kill_acked,
                &kill_ack_rgen, 1, 1, false, true, true, || true, || true, || true,
                |c| c == cookie,
            ),
            !sksm_graph_can_reclaim(
                false, true, true, held_until_stop, true, cookie, true, &kill_acked,
                &kill_ack_rgen, 1, 2, false, true, true, || true, || true, || true,
                |c| c == cookie,
            ),
            kill_acked.load(Ordering::Acquire),
            !sksm_v26b123_hold_until_stop(true, false, true, false, true, true),
            sksm_v26b123_hold_until_stop(true, false, true, false, true, false),
        );
        checks!(waiting.hold(&mut held_until_stop));
        checks!(held_until_stop, !waiting.sweep_due(), !waiting.hold(&mut held_until_stop));
        checks!(
            !sksm_graph_can_reclaim(
                false, true, true, held_until_stop, true, cookie, true, &kill_acked,
                &kill_ack_rgen, 1, 3, false, true, true, || true, || true, || true,
                |c| c == cookie,
            ),
            sksm_graph_can_reclaim(
                false, true, true, held_until_stop, true, cookie, true, &kill_acked,
                &kill_ack_rgen, 1, 3, true, true, true, || false, || false, || false, |_| false,
            ),
        );
        eqs!(quarantine_exit(true, || false) => QuarantineExit::Free);

        /*
         * 2. Unkilled-undrained v26b123 lifecycle (compute ray traversal active on close):
         *    must NEVER recycle on an unrelated restart alone while still undrained; escalates
         *    via post-restart ContextKill, then holds until final stop. If it naturally drains
         *    with settled counters while still unkilled, it reclaims cleanly.
         */
        eqs!(
            graph_release(true, false, false, false, false, false, true)
                => GraphRelease::Quarantine { kill: false },
        );
        let unkilled_acked = AtomicBool::new(false);
        let unkilled_rgen = AtomicU64::new(0);
        checks!(
            !sksm_graph_can_reclaim(
                false, true, false, false, true, 0, false, &unkilled_acked, &unkilled_rgen, 4, 4,
                false, true, false, || false, || false, || false, |_| false,
            ),
            /* Unrelated recovery gen 5 must NOT recycle an undrained unkilled graph. */
            !sksm_graph_can_reclaim(
                false, true, false, false, true, 0, false, &unkilled_acked, &unkilled_rgen, 4, 5,
                false, true, false, || false, || true, || false, |_| false,
            ),
            !sksm_graph_can_reclaim(
                false, true, false, false, true, 0, false, &unkilled_acked, &unkilled_rgen, 4, 5,
                false, true, false, || true, || true, || false, |_| false,
            ),
            sksm_v26b123_needs_kill_escalation(true, false, false, false, false, false, 5, 4),
            sksm_v26b123_needs_kill_escalation(true, false, false, false, true, false, 5, 4),
            !sksm_v26b123_needs_kill_escalation(true, false, false, false, false, false, 4, 4),
            !sksm_v26b123_needs_kill_escalation(true, false, false, false, true, true, 5, 4),
            /* Natural drain with settled counters while still unkilled reclaims cleanly. */
            sksm_graph_can_reclaim(
                false, true, false, false, true, 0, false, &unkilled_acked, &unkilled_rgen, 4, 4,
                false, true, false, || true, || true, || true, |_| false,
            ),
        );
        /*
         * 3. Sibling-killed shared SksmContext + pick-time reservation race:
         *    An unkilled undrained graph (`kill_cookie == 0`) whose shared `SksmContext` was
         *    killed by a sibling (`ctx_killed == true`) must NEVER recycle on a late stamp or
         *    restart while firmware is live. Escalation picks it immediately at any reset gen
         *    and attaches the sibling cookie; once acked it holds until final stop. A graph that
         *    entered drained (`quarantined_undrained == false`) blocks while `kill_cookie == 0`
         *    and reclaims cleanly once the sibling cookie is attached and acked.
         */
        let sib_acked = AtomicBool::new(false);
        let sib_rgen = AtomicU64::new(0);
        checks!(
            !sksm_graph_can_reclaim(
                false, true, false, false, true, 0, true, &sib_acked, &sib_rgen, 4, 4, false,
                true, false, || true, || true, || true, |_| false,
            ),
            !sksm_graph_can_reclaim(
                false, true, false, false, true, 0, true, &sib_acked, &sib_rgen, 4, 5, false,
                true, false, || true, || true, || true, |_| false,
            ),
            sksm_graph_can_reclaim(
                false, true, false, false, true, 0, true, &sib_acked, &sib_rgen, 4, 4, true,
                true, false, || false, || false, || false, |_| false,
            ),
            sksm_v26b123_needs_kill_escalation(true, false, false, true, true, true, 4, 4),
            !sksm_v26b123_needs_kill_escalation(true, false, true, true, true, true, 4, 4),
        );
        /* Pick-time seed blocks concurrent reclaim; reconciling to sibling cookie or 0 works. */
        let mut graph_cookie = 0x202u64;
        checks!(
            !sksm_graph_can_reclaim(
                false, true, false, false, true, graph_cookie, false, &sib_acked, &sib_rgen, 4, 5,
                false, true, false, || true, || true, || true, |c| c == 0x303,
            ),
        );
        sib_acked.store(true, Ordering::Release);
        sib_rgen.store(9, Ordering::Release);
        /* Mismatched seed is ignored; matching seed updates to sibling cookie & resets ack/rgen. */
        sksm_finish_kill_escalation(&mut graph_cookie, &sib_acked, &sib_rgen, 0x999, 0x303);
        eqs!(graph_cookie => 0x202);
        sksm_finish_kill_escalation(&mut graph_cookie, &sib_acked, &sib_rgen, 0x202, 0x303);
        eqs!(
            graph_cookie => 0x303,
            sib_acked.load(Ordering::Acquire) => false,
            sib_rgen.load(Ordering::Acquire) => 0,
        );
        /* Once escalated to sibling cookie and acked, undrained graph still holds until stop. */
        checks!(
            !sksm_graph_can_reclaim(
                false, true, false, false, true, graph_cookie, true, &sib_acked, &sib_rgen, 4, 6,
                false, true, false, || true, || true, || true, |c| c == 0x303,
            ),
            sksm_graph_can_reclaim(
                false, true, false, false, true, graph_cookie, true, &sib_acked, &sib_rgen, 4, 6,
                true, true, false, || false, || false, || false, |_| false,
            ),
        );
        /* Returning actual == 0 clears the tentative seed cleanly. */
        sksm_finish_kill_escalation(&mut graph_cookie, &sib_acked, &sib_rgen, 0x303, 0);
        eqs!(graph_cookie => 0);
        /* Drained graph whose context was sibling-killed waits for cookie + ack, then reclaims. */
        let drained_sib_acked = AtomicBool::new(false);
        let drained_sib_rgen = AtomicU64::new(0);
        checks!(
            !sksm_graph_can_reclaim(
                false, true, false, false, false, 0, true, &drained_sib_acked, &drained_sib_rgen,
                4, 4, false, true, false, || true, || true, || true, |_| false,
            ),
            sksm_graph_can_reclaim(
                false, true, false, false, false, 0x303, true, &drained_sib_acked,
                &drained_sib_rgen, 4, 4, false, true, false, || true, || true, || true,
                |c| c == 0x303,
            ),
        );

        /*
         * 4. Render post-recovery unsettled counters: `v26_settled` uses real freelist counters
         *    rather than `pool_settled()` (`cur_rgen != fl_synced_rgen` bypass), while M5/M6
         *    keeps its acked+restarted reclaim and non-v26b123 G17P falls through.
         */
        let m5_acked = AtomicBool::new(false);
        let m5_rgen = AtomicU64::new(0);
        checks!(
            !sksm_graph_can_reclaim(
                true, false, true, false, true, 0x404, true, &m5_acked, &m5_rgen, 1, 1, false,
                true, true, || false, || false, || false, |c| c == 0x404,
            ),
            sksm_graph_can_reclaim(
                true, false, true, false, true, 0x404, true, &m5_acked, &m5_rgen, 1, 2, false,
                true, true, || false, || false, || false, |c| c == 0x404,
            ),
        );
        let m5_unacked = AtomicBool::new(false);
        let m5_unacked_rgen = AtomicU64::new(0);
        checks!(sksm_graph_can_reclaim(
            true, false, true, false, true, 0x404, true, &m5_unacked, &m5_unacked_rgen, 1, 1, true,
            true, true, || false, || false, || false, |_| false,
        ));
        eqs!(
            sksm_undrained_quarantine_reclaim(
                false, true, true, true, false, false, true, true, false,
            ) => Some(false),
            sksm_undrained_quarantine_reclaim(
                false, false, true, false, true, false, true, true, false,
            ) => None,
        );

        /*
         * 5. All non-M5 SKSM chips (including T6040/T6041 v26b123 and T8140 HAL200) rebind render
         *    graphs with fresh seeded queue objects; only M5/M6 rebinds in place.
         */
        for id in [0x6040u32, 0x6041, 0x8140] {
            let spec = ok!(chip::lookup_by_id(id));
            checks!(sksm_render_rebinds_fresh_queues(spec));
        }
        for spec in chip::CHIPS.iter().filter(|s| s.is_m5_family()) {
            checks!(!sksm_render_rebinds_fresh_queues(spec));
        }

        /*
         * 6. Rebind state machine driven through the shared `sksm_rebind_queues_action()`,
         *    `sksm_replace_queues_slot()`, and `sksm_take_retired_previous_queues()` helpers:
         *    owner A publishes -> releases -> owner A re-checks out and closes unpublished ->
         *    owner B checks out (foreign rebind) -> owner C replaces unpublished owner B ->
         *    owner C publishes -> releases. Keeping `binding_start` intact on the same-owner
         *    early return guarantees Q1 stays retained in `previous_queues` until owner C
         *    publishes on Q3.
         */
        let mut submitted = 0u64;
        let mut binding_start = 0u64;
        let mut current_q = 1u32;
        let mut prev_q: Option<u32> = None;
        let mut retired_qs = [0u32; 4];
        let mut retired_n = 0usize;
        /* Owner A publishes 5 kicks on Q1 and closes cleanly. */
        submitted += 5;
        checks!(sksm_owner_published(submitted, binding_start, false));
        /* Owner A re-checks out same binding: KeepCurrent preserves binding_start and Q1. */
        let a_same = sksm_rebind_queues_action(true, submitted, binding_start);
        eqs!(a_same => RebindQueuesAction::KeepCurrent);
        eqs!(sksm_replace_queues_slot(a_same, &mut prev_q, current_q) => None);
        checks!(sksm_owner_published(submitted, binding_start, false));
        /* Owner B checks out (foreign rebind): RetainOld keeps Q1 in previous_queues. */
        let a_b = sksm_rebind_queues_action(false, submitted, binding_start);
        eqs!(a_b => RebindQueuesAction::RetainOld);
        eqs!(sksm_replace_queues_slot(a_b, &mut prev_q, current_q) => None);
        current_q = 2;
        binding_start = submitted;
        checks!(
            !sksm_owner_published(submitted, binding_start, false),
            !sksm_quarantine_releases_bound_ctx(false, prev_q.is_none()),
        );
        eqs!(sksm_take_retired_previous_queues(submitted != binding_start, &mut prev_q) => None);
        /* Owner C replaces owner B before Q2 publishes: RetireOld retires unused Q2, keeps Q1! */
        let a_c = sksm_rebind_queues_action(false, submitted, binding_start);
        eqs!(a_c => RebindQueuesAction::RetireOld);
        if let Some(r) = sksm_replace_queues_slot(a_c, &mut prev_q, current_q) {
            retired_qs[retired_n] = r;
            retired_n += 1;
        }
        current_q = 3;
        binding_start = submitted;
        eqs!(prev_q => Some(1), retired_n => 1, retired_qs[0] => 2);
        /* Owner C publishes its first kick on Q3; closing cleanly now retires Q1. */
        submitted += 1;
        checks!(sksm_owner_published(submitted, binding_start, false));
        if let Some(old) = sksm_take_retired_previous_queues(
            submitted != binding_start, &mut prev_q,
        ) {
            retired_qs[retired_n] = old;
            retired_n += 1;
        }
        eqs!(
            prev_q => None,
            current_q => 3,
            retired_n => 2,
            retired_qs[1] => 1,
        );
        checks!(sksm_quarantine_releases_bound_ctx(true, prev_q.is_none()));
    }

    #[test]
    fn test_sksm_context_page_pte_retention() {
        for spec in chip::CHIPS.iter() {
            if spec.is_classic() {
                for pg in 0..3 {
                    eqs!(fw::sksm_context_page_pte(spec, pg) => None);
                }
            } else if spec.is_m5_family() {
                for pg in 0..3 {
                    eqs!(fw::sksm_context_page_pte(spec, pg) => Some(uat::PTE_FW_SHARED_RW));
                }
            } else {
                eqs!(
                    fw::sksm_context_page_pte(spec, 0) => Some(uat::PTE_FW_SHARED_RW),
                    fw::sksm_context_page_pte(spec, 1) => Some(uat::PTE_FW_CACHED_RW),
                    fw::sksm_context_page_pte(spec, 2) => Some(uat::PTE_FW_SHARED_RW),
                );
            }
        }
        /* G18G (M6, T8152) and T8142 must participate in CachedFamily::Context with WC PTEs. */
        for id in [0x8142u32, 0x8152] {
            let spec = ok!(chip::lookup_by_id(id));
            checks!(spec.is_m5_family());
            eqs!(
                fw::sksm_context_page_pte(spec, 0) => Some(uat::PTE_FW_SHARED_RW),
                fw::sksm_context_page_pte(spec, 1) => Some(uat::PTE_FW_SHARED_RW),
                fw::sksm_context_page_pte(spec, 2) => Some(uat::PTE_FW_SHARED_RW),
            );
        }
    }

    #[test]
    fn test_sksm_sched_state_and_held_kill_validation() {
        use fw::{sksm_held_kill_action as action, HeldKillAction as Act};
        use queue::SksmSchedState;

        let build = |slot: u8, qids: u128, killed: u32| -> SksmSchedState {
            let mut raw = [0u8; 0x38];
            raw[0x01] = slot;
            raw[0x12..0x1a].copy_from_slice(&(qids as u64).to_le_bytes());
            raw[0x1a..0x22].copy_from_slice(&((qids >> 64) as u64).to_le_bytes());
            raw[0x34..0x38].copy_from_slice(&killed.to_le_bytes());
            SksmSchedState::decode(&raw)
        };

        let q44 = 1u128 << 44;
        let q94 = 1u128 << 94;

        let live = build(3, q44, 0);
        eqs!(live.slot => 3, live.qids => q44, live.killed => 0);
        checks!(live.kill_valid(q44, 0));
        eqs!(action(Some(live), q44, 0) => Act::Publish);

        /* High QID in upper 64 bits of u128 decodes and validates properly. */
        let high = build(7, q44 | q94, 0);
        eqs!(high.qids => q44 | q94);
        checks!(high.kill_valid(q44 | q94, 0));
        eqs!(action(Some(high), q44 | q94, 0) => Act::Publish);

        /* Post-recovery detached scheduler page must never publish ContextKill. */
        let detached = build(0xff, 0, 0);
        checks!(!detached.kill_valid(q44, 0));
        eqs!(action(Some(detached), q44, 0) => Act::Detached);

        /* Already-killed context must not publish a duplicate ContextKill. */
        let already = build(3, q44, 1);
        checks!(!already.kill_valid(q44, 0));
        eqs!(action(Some(already), q44, 0) => Act::AlreadyKilled);

        /* Stale slot=0xff with non-zero qids, recycled/foreign QID, reserved QID 0/1,
         * empty own qids, or unreadable page must all refuse ContextKill. */
        let stale_qids = build(0xff, q44, 0);
        let foreign_listed = build(3, q44 | (1u128 << 45), 0);
        let reserved_listed = build(3, q44 | 1u128, 0);
        let no_qids = build(3, 0, 0);
        checks!(
            !stale_qids.kill_valid(q44, 0),
            !foreign_listed.kill_valid(q44, 0),
            !live.kill_valid(q44, q44),
            !reserved_listed.kill_valid(q44 | 1u128, 0),
            !no_qids.kill_valid(q44, 0),
        );
        eqs!(
            action(Some(stale_qids), q44, 0) => Act::RefuseHold,
            action(Some(foreign_listed), q44, 0) => Act::RefuseHold,
            action(Some(live), q44, q44) => Act::RefuseHold,
            action(Some(reserved_listed), q44 | 1u128, 0) => Act::RefuseHold,
            action(Some(no_qids), q44, 0) => Act::RefuseHold,
            action(None, q44, 0) => Act::RefuseHold,
        );
    }

    #[test]
    fn test_stage_a_post_stop_sksm_quarantine_reclaim() {
        use file::QuotaKind::{Queue, SksmRenderGraph, SksmSecondGraph};
        use fw::{reclaim_ready, QuarantineWaiting};
        use kernel::sync::new_mutex;
        use queue::{quarantine_exit, QuarantineExit};
        use sleep::StageAQuiescence as Q;

        struct FakeGraph {
            held_until_stop: bool,
            items_consumed: bool,
            _claim: Option<file::QuotaClaim>,
        }

        let spec = ok!(chip::select_t6050(0x0b04_1100, 0x0011_040a));
        let quota = ok!(file::FileQuota::new(spec));
        let waiting = QuarantineWaiting::new();
        let mut held_comp = 0u32;
        let mut held_render = 0u32;

        let comp_box: KBox<[Option<FakeGraph>; 4]> =
            ok!(KBox::new([None, None, None, None], GFP_KERNEL));
        let rend_box: KBox<[Option<FakeGraph>; 4]> =
            ok!(KBox::new([None, None, None, None], GFP_KERNEL));
        let comp_q = ok!(kernel::sync::Arc::pin_init(new_mutex!(comp_box), GFP_KERNEL));
        let rend_q = ok!(kernel::sync::Arc::pin_init(new_mutex!(rend_box), GFP_KERNEL));

        /* Two compute graphs: one still waiting (`held_until_stop = false`) and one already held
         * (`held_until_stop = true`). Two render graphs (including a quarantined second graph) in
         * the same mixed states. All have unread items (`items_consumed = false`). */
        let c0 = ok!(quota.claim(Queue));
        let c1 = ok!(quota.claim(Queue));
        let r0 = ok!(quota.claim(SksmRenderGraph)).quarantined();
        let r1 = ok!(quota.claim(SksmSecondGraph)).quarantined();
        eqs!(
            quota.held(Queue) => 2,
            quota.held(SksmRenderGraph) => 2,
            quota.held(SksmSecondGraph) => 0,
        );

        {
            let mut cq = comp_q.lock();
            waiting.entered(false);
            cq[0] = Some(FakeGraph { held_until_stop: false, items_consumed: false, _claim: Some(c0) });
            waiting.entered(false);
            let mut g1 = FakeGraph { held_until_stop: false, items_consumed: false, _claim: Some(c1) };
            checks!(waiting.hold(&mut g1.held_until_stop));
            held_comp += 1;
            cq[1] = Some(g1);
        }
        {
            let mut rq = rend_q.lock();
            waiting.entered(false);
            rq[0] = Some(FakeGraph { held_until_stop: false, items_consumed: false, _claim: Some(r0) });
            waiting.entered(false);
            let mut g1 = FakeGraph { held_until_stop: false, items_consumed: false, _claim: Some(r1) };
            checks!(waiting.hold(&mut g1.held_until_stop));
            held_render += 1;
            rq[1] = Some(g1);
        }
        checks!(waiting.sweep_due());
        eqs!(held_comp => 1, held_render => 1);

        /* Pre-stop quiescence allows deep sleep once all quarantined SKSM graphs are settled. */
        let pre = Q {
            quarantined_sksm_comp: 2,
            quarantined_sksm_render: 2,
            settled_sksm: 4,
            healthy: true,
            ..Q::default()
        };
        checks!(pre.is_quiescent_live(), !pre.is_quiescent());

        /* Post-ASC-stop reclaim takes every entry unconditionally via `QuarantineExit::Free`. */
        let mut freed = 0usize;
        reclaim_ready(&comp_q, |_| true, |g| {
            if g.held_until_stop { held_comp -= 1; }
            waiting.left(g.held_until_stop);
            eqs!(quarantine_exit(true, || g.items_consumed) => QuarantineExit::Free);
            drop(g);
            freed += 1;
        });
        reclaim_ready(&rend_q, |_| true, |g| {
            if g.held_until_stop { held_render -= 1; }
            waiting.left(g.held_until_stop);
            eqs!(quarantine_exit(true, || g.items_consumed) => QuarantineExit::Free);
            drop(g);
            freed += 1;
        });
        eqs!(
            freed => 4,
            held_comp => 0,
            held_render => 0,
            quota.held(Queue) => 0,
            quota.held(SksmRenderGraph) => 0,
        );
        checks!(
            !waiting.sweep_due(),
            comp_q.lock().iter().all(Option::is_none),
            rend_q.lock().iter().all(Option::is_none),
        );

        /* Dark-wake re-sleep calling post-stop reclaim a second time is a no-op. */
        let mut second = 0usize;
        reclaim_ready(&comp_q, |_| true, |_| second += 1);
        reclaim_ready(&rend_q, |_| true, |_| second += 1);
        eqs!(second => 0);

        let post = Q { healthy: true, ..Q::default() };
        checks!(post.is_quiescent_live(), post.is_quiescent());
    }

    #[test]
    fn test_sksm_quarantined_kill_role_and_mutual_hold() {
        use fw::{
            quarantined_graph_kill_role as role, sksm_kill_now as kill, KillNow,
            QuarantinedKillRole::{BlockForeign as Block, IgnoreForForeign as Ignore},
        };

        /* Only an unsettled, undrained graph NOT waiting in held_kills (i.e. an unkilled active
         * graph like ray traversal, or a ContextKill already published and awaiting firmware ack)
         * blocks foreign ContextKill. Already-settled M5 graphs and peers also waiting in
         * held_kills must not cause a 26 s mutual deadlock. */
        let (t, f) = (true, false);
        for (lets_stop, drained, in_held, want) in [
            (f, f, f, Block),
            (f, f, t, Ignore),
            (f, t, f, Ignore),
            (f, t, t, Ignore),
            (t, f, f, Ignore),
            (t, f, t, Ignore),
            (t, t, f, Ignore),
            (t, t, t, Ignore),
        ] {
            eqs!(role(lets_stop, drained, in_held) => want);
        }

        /* With mutual held-kill peers and settled M5 graphs excluded (foreign_compute = false,
         * foreign_render = false), an idle compositor keeping stalled = false must not hold
         * ContextKill for 26 s; once one kill publishes (moving to BlockForeign while awaiting its
         * ack), the next held kill briefly waits until that ack arrives. */
        eqs!(
            kill(t, f, f, f, f, 0, f, f) => KillNow::Now,
            kill(f, f, f, f, f, 0, f, f) => KillNow::Now,
            kill(t, f, t, f, f, 0, f, f) => KillNow::Hold,
        );
    }
}
