// SPDX-License-Identifier: GPL-2.0-only

//! KUnit tests: SKSM/classic/tier3 queue lifecycle, contexts, graphs, and budgets.

#[kernel::macros::kunit_tests(aurora_gpu_sksm_queue)]
mod suite {
    use super::super::helpers::*;
    use crate::*;
    use fw::CachedFamily;
    use kernel::init::InPlaceInit;
    use kernel::prelude::*;
    use kernel::uapi;

    #[test]
    fn test_devctl_release_wrap() {
        let fence = fw::devctl_fence(255);
        let (prod, posted) = ok!(fw::devctl_try_advance(255, 255, 255));
        eqs!((prod, posted) => (0, 256), fw::devctl_witnessed(prod, 255, posted) => 255,
            fw::devctl_witnessed(prod, 0, posted) => fence);
    }

    #[test]
    fn test_devctl_release_full() {
        eqs!(fw::devctl_try_advance(255, 256, 255) => Err(EBUSY),
            fw::devctl_try_advance(1, 2, 257) => Err(EBUSY));
    }

    #[test]
    fn test_ctx_return_mark() {
        let m = queue::CtxReturnMark::new();
        m.note_released(7);
        eqs!(m.fence(|| 10) => 0);
        m.expose();
        eqs!(m.fence(|| 10) => 10);
        m.note_released(8);
        eqs!(m.fence(|| 11) => 8);
        m.note_retained();
        m.expose();
        m.note_released(9);
        eqs!(m.fence(|| 12) => 12);
        for (w, exp) in [(0, 1), (u64::MAX, u64::MAX - 2)] {
            let m = queue::CtxReturnMark::new();
            m.expose();
            m.note_released(w);
            eqs!(m.fence(|| 99) => exp);
        }
    }

    #[test]
    fn test_cached_qrec_churn() {
        let mut pool = fw::FwPoolInner::default();
        let (f, sz) = (CachedFamily::Qrec, fw::SKSM_RENDER_QUEUE_SIZE);
        checks!(pool.reserve_cached(f, sz));
        pool.stats.allocated(f, true);
        for cycle in 0..128 {
            let fence = fw::devctl_fence(cycle * 2);
            pool.retain(kunit_fw_obj(f, fence, false));
            checks!(pool.take_qrec(fence, fence).is_none());
            eqs!(ok!(pool.take_qrec(fence + 1, fence + 1)).kunit_fence() => fence,
                pool.cached.total_objs => 1, pool.stats.qrec_retained => 0);
        }
        eqs!(pool.stats.qrec_fresh => 1, pool.stats.qrec_reused => 128,
            pool.stats.qrec_uncached => 0);
        for _ in 1..fw::FW_CACHED_QREC_MAX { checks!(pool.reserve_cached(f, sz)); }
        for _ in 0..fw::FW_CACHED_QREC_MAX { pool.retain(kunit_fw_obj(f, 300, false)); }
        checks!(!pool.reserve_cached(f, sz), pool.take_qrec(400, 300).is_none());
        eqs!(pool.stats.qrec_retained => fw::FW_CACHED_QREC_MAX, pool.cached.desc_bytes => 0,
            pool.cached.ctx_count => 0);
        pool.cached.mark_released();
        checks!(!pool.reserve_cached(f, sz), pool.take_qrec(400, 400).is_none());
    }

    #[test]
    fn test_cached_ctx_churn() {
        let mut pool = fw::FwPoolInner::default();
        for _ in 0..128 {
            let entry = if let Some(entry) = pool.take_ctx(0) { entry } else {
                let cached = pool.reserve_cached(CachedFamily::Context, 0xc000);
                pool.stats.allocated(CachedFamily::Context, cached);
                checks!(cached);
                kunit_fw_obj(CachedFamily::Context, 0, false)
            };
            eqs!(pool.stats.ctx_retained => 0);
            pool.retain(entry);
            eqs!(pool.stats.ctx_retained => 1, pool.cached.ctx_count => 1,
                pool.cached.total_objs => 1);
        }
        eqs!(pool.stats.ctx_fresh => 1, pool.stats.ctx_reused => 127, pool.stats.ctx_uncached => 0);
    }

    #[test]
    fn test_classic_tracker_claim_capacity() {
        let mut tr = ok!(fw::ClassicEngineTrack::new());
        for _ in 0..fw::CLASSIC_COMP_MAX_PIPES {
            ok!(tr.claim_compute(1, true, false));
            ok!(tr.claim_render(1, true));
        }
        eqs!(tr.claim_compute(1, true, false).err() => Some(ENOMEM),
            tr.claim_render(1, true).err() => Some(ENOMEM));
        tr.release_render(1, true);
        ok!(tr.claim_render(1, true));
    }

    #[test]
    fn test_classic_mesh_renders_exclude_other_vms() {
        let slot = stamp_slot!(3);
        let ((plain, _), (mesh, last)) = (ok!(slot.push(false)), ok!(slot.push(false)));
        let (mut tr, mut wait) = (ok!(fw::ClassicEngineTrack::new()), None);
        ok!(tr.claim_render(1, false));
        tr.note_render(1, &plain, false, false); tr.release_render(1, false);
        checks!(!tr.render_blockers(2, false, &mut wait), wait.is_none(),
            !tr.render_blockers(2, true, &mut wait), wait.is_some());
        wait = None; checks!(!tr.render_blockers(1, true, &mut wait), wait.is_none());
        ok!(tr.claim_render(1, true)); checks!(tr.render_blockers(2, false, &mut wait));
        tr.note_render(1, &mesh, true, false); tr.release_render(1, true);
        for m in [false, true] {
            wait = None; checks!(!tr.render_blockers(2, m, &mut wait), wait.is_some());
        }
        eqs!(slot.retire_hardirq(last, 1) => 2);
        wait = None; checks!(!tr.render_blockers(2, true, &mut wait), wait.is_none());
    }

    #[test]
    fn test_classic_initbm_live_count() {
        use core::sync::atomic::{AtomicU32, Ordering};
        let live = ok!(kernel::sync::Arc::new(AtomicU32::new(0), GFP_KERNEL));
        let cnt = || live.load(Ordering::Acquire);
        let (a, b) = (stamp_slot!(3), stamp_slot!(4));
        let (_, s1) = ok!(a.push(false));
        a.note_initbm(s1, &live); a.note_initbm(s1, &live); eqs!(cnt() => 1);
        let ((_, s2), (_, s3)) = (ok!(a.push(false)), ok!(b.push(false)));
        b.note_initbm(s3, &live); eqs!(cnt() => 2);
        a.note_initbm(s1, &live); eqs!(cnt() => 2, a.retire_hardirq(s2, 1) => 2, cnt() => 1);
        b.abort_all(ECANCELED); eqs!(cnt() => 0);
        let (_, s4) = ok!(a.push(false));
        a.note_initbm(s4, &live); eqs!(cnt() => 1);
        checks!(a.rollback(s4, ECANCELED)); eqs!(cnt() => 0);
    }

    #[test] fn test_g17p_collateral_mark() {
        let slot = stamp_slot!(10);
        checks!(!slot.collateral_before());
        let _ = ok!(slot.push(false));
        slot.note_collateral(); checks!(slot.collateral_before());
        slot.abort_all(ECANCELED); checks!(slot.collateral_before());
        let (_, stamp) = ok!(slot.push(false));
        eqs!(slot.retire_hardirq(stamp, 1) => 1);
        checks!(!slot.collateral_before(), slot.running_start().is_none(),
            slot.g17p_front().is_none());
    }

    #[test] fn test_context_binding_keeps_bound_context() {
        let mut b = queue::ContextBinding::new(1u32);
        eqs!(b.rebind(2) => None, *b => 2, b.rebind(3) => Some(2), b.consumed() => Some(1),
            b.consumed() => None, b.rebind(4) => None, b.consumed() => Some(3));
    }

    #[test] fn test_quarantine_never_frees_while_firmware_runs() {
        use queue::{quarantine_exit, quarantine_settled, QuarantineExit as E};
        let (prod, done, rprod, rdone) = (25u32, 25u32, 8_061_051u32, 8_061_051u32);
        checks!(!quarantine_settled(true, false, || false, false, false),
            !quarantine_settled(true, false, || true, true, false),
            quarantine_settled(true, true, || false, false, false));
        let (finfo, far, esr): (u64, u64, u64) =
            (0x0082_6912_0211, 0xffff_fc20_07bc_c012, 0x9600_0007);
        eqs!(quarantine_exit(false, || prod == done) => E::Recycle,
            quarantine_exit(false, || rprod == rdone) => E::Recycle,
            quarantine_exit(false, || false) => E::Keep,
            quarantine_exit(true, || true) => E::Free, quarantine_exit(true, || false) => E::Free,
            fw::restart_blamed_qid(0xffff_ffff) => -1, 1u64 << 6 => 0x40,
            ((finfo >> 17) & 0x3f, (finfo >> 9) & 0xff) => (9, 0x1),
            esr & 0x3f => 0x07, esr & (1 << 6) => 0,
            far.wrapping_sub(0xffff_fc20_0000_0000) & 0x3fff => 0x12);
        checks!(finfo & 0x10 != 0);
    }

    #[test] fn test_g17p_failed_open_owner() {
        use queue::{failed_open_owner, OpenOwner as O};
        const T: bool = true; const F: bool = false;
        let (asid, unit) = (|f: u64| ((f >> 17) & 0x3f) as u32, |f: u64| ((f >> 9) & 0xff) as u32);
        let (g1, g2): (u64, u64) = (0x0081_a90c_0211, 0x0081_a90c_2211);
        let guilty = (1u64 << asid(g1)) | (1u64 << asid(g2));
        eqs!(fw::restart_blamed_qid(0x22) => 34, (asid(g1), unit(g1)) => (6, 0x1),
            fw::restart_blamed_qid(0x21) => 33, (asid(g2), unit(g2)) => (6, 0x11),
            guilty => 1u64 << 6);
        checks!(g1 & 0x10 != 0, g2 & 0x10 != 0);
        let failed = |a: u32| guilty & (1u64 << a) != 0;
        for (g, a, o, h, ok, r, exp) in [
            (T, 6, T, T, T, F, O::Close), (T, 6, T, T, T, T, O::Later),
            (T, 5, T, T, T, F, O::Keep), (T, 8, T, T, T, F, O::Keep), (F, 6, T, T, T, F, O::Keep),
            (T, 6, F, T, T, F, O::Keep), (T, 6, T, F, T, F, O::Keep),
            (T, 6, T, T, F, F, O::Keep), (T, 6, T, T, F, T, O::Keep),
        ] { eqs!(failed_open_owner(g, failed(a), o, h, ok, r) => exp); }
    }

    #[test] fn test_queue_closes_once() {
        use queue::Closed;
        let mut c = Closed::default();
        eqs!(c => Closed::Open); checks!(c.close(true));
        eqs!(c => Closed::ForOpenClient); checks!(!c.close(false), !c.close(true));
        eqs!(c => Closed::ForOpenClient);
        let mut c = Closed::default();
        checks!(c.close(false)); eqs!(c => Closed::ByClient);
        checks!(!c.close(true)); eqs!(c => Closed::ByClient);
    }

    #[test] fn test_m5_sibling_visibility() {
        let (slot, mut ch) = (stamp_slot!(32), queue::ComputeVisibility::default());
        let ((_, a), (_, b)) = (ok!(slot.push(true)), ok!(slot.push(true)));
        let (_, c) = ok!(slot.push(true));
        ch.publish(a, false); ch.publish(b, false); ch.publish(c, true);
        slot.retire_hardirq(a, 0); checks!(ch.pending(&slot).is_some());
        slot.retire_hardirq(b, 0); checks!(ch.pending(&slot).is_none());
        eqs!(slot.in_flight() => 1); slot.retire_hardirq(c, 0);
    }

    #[test] fn test_m5_comp_visibility_barrier_when_cost_zero() {
        use queue::{ComputeChannelPick, ComputeVisibility, COMPUTE_CHANNELS_MAX};

        let m5_max = ok!(chip::select_t6050(0x0b04_1100, 0x0011_040a));
        let m5_pro = ok!(chip::select_t6050(0x0b03_1100, 0x0011_020a));
        let m5_ultra = ok!(chip::select_t6050(0x0b06_1100, 0x0002_040a));
        let m5_j813 = ok!(chip::select_t8142_for_opp_count(13));
        let g18 = ok!(chip::lookup_by_id(0x8152));
        let g17p = ok!(chip::lookup_by_id(0x8140));
        for spec in [m5_max, m5_j813, g18] {
            eqs!(spec.compute_channels() => 1);
            checks!(spec.compute_visible_completion(), spec.compute_placement());
        }
        eqs!(m5_pro.compute_channels() => 3, m5_ultra.compute_channels() => 1);
        checks!(
            m5_pro.compute_visible_completion(), m5_pro.compute_placement(),
            m5_ultra.firmware_cross_waits(), m5_ultra.firmware_render_cross_waits(),
            m5_ultra.compute_visible_completion(), !m5_ultra.compute_placement(),
            !g17p.compute_visible_completion(), !g17p.compute_placement(),
        );

        let sib = stamp_slot!(32);
        let (_, s1) = ok!(sib.push(true));
        let mut vis = [ComputeVisibility::default(); COMPUTE_CHANNELS_MAX];
        vis[1].publish(s1, false);

        /* Dependent compute with cost == 0 on a compute_channels() == 1 M5/M6 chip
         * must still hit the sibling visibility barrier without invoking channel pick. */
        let mut cmd = ring::DecodedCmd::zeroed();
        cmd.compute.prior_compute = 1;
        eqs!(cmd.compute.compute_flags & ring::COST_MASK => 0);
        for spec in [m5_max, m5_j813, g18] {
            let mut picked = false;
            let res = queue::select_sksm_compute_channel(
                spec, &cmd, true, &vis, |i| (i == 0).then_some(&*sib),
                || { picked = true; 1 },
            );
            checks!(matches!(res, ComputeChannelPick::VisibilityBarrier(_)), !picked);
        }

        /* Single-channel fast path (no siblings): no barrier and no channel pick. */
        let mut picked = false;
        let res = queue::select_sksm_compute_channel(
            m5_max, &cmd, false, &vis, |_| None,
            || { picked = true; 1 },
        );
        checks!(matches!(res, ComputeChannelPick::Channel(0)), !picked);

        /* Independent compute (prior_compute == 0) with cost == 0: no barrier and stays on ch 0
         * when compute_channels() == 1, while compute_channels() > 1 invokes channel pick. */
        let mut indep = ring::DecodedCmd::zeroed();
        let mut picked = false;
        let res = queue::select_sksm_compute_channel(
            m5_max, &indep, true, &vis, |i| (i == 0).then_some(&*sib),
            || { picked = true; 1 },
        );
        checks!(matches!(res, ComputeChannelPick::Channel(0)), !picked);
        let mut picked = false;
        let res = queue::select_sksm_compute_channel(
            m5_pro, &indep, true, &vis, |i| (i == 0).then_some(&*sib),
            || { picked = true; 1 },
        );
        checks!(matches!(res, ComputeChannelPick::Channel(1)), picked);

        /* Independent heavy compute (cost != 0) invokes channel pick to fan out on
         * placement-capable chips, but stays on ch 0 on G17D (compute_placement == false). */
        indep.compute.compute_flags = ring::COST_HEAVY;
        let mut picked = false;
        let res = queue::select_sksm_compute_channel(
            m5_max, &indep, true, &vis, |i| (i == 0).then_some(&*sib),
            || { picked = true; 1 },
        );
        checks!(matches!(res, ComputeChannelPick::Channel(1)), picked);
        for test_cmd in [&indep, &cmd] {
            let mut picked = false;
            let res = queue::select_sksm_compute_channel(
                m5_ultra, test_cmd, true, &vis, |i| (i == 0).then_some(&*sib),
                || { picked = true; 1 },
            );
            checks!(matches!(res, ComputeChannelPick::Channel(0)), !picked);
        }

        /* Non-visible-completion chip (G17P) does not trigger the M5 visibility barrier. */
        let mut picked = false;
        let res = queue::select_sksm_compute_channel(
            g17p, &cmd, true, &vis, |i| (i == 0).then_some(&*sib),
            || { picked = true; 1 },
        );
        checks!(matches!(res, ComputeChannelPick::Channel(0)), !picked);

        /* Once the sibling retires, dependent cost == 0 compute proceeds on ch 0 without pick. */
        sib.retire_hardirq(s1, 0);
        let mut picked = false;
        let res = queue::select_sksm_compute_channel(
            m5_max, &cmd, true, &vis, |i| (i == 0).then_some(&*sib),
            || { picked = true; 1 },
        );
        checks!(matches!(res, ComputeChannelPick::Channel(0)), !picked);
    }

    #[test] fn test_compute_channel() {
        use queue::compute_channel as pick;
        eqs!(pick(false, &[(5, 1), (0, 0)], true) => Some(0),
            pick(true, &[(0, 3), (2, 1)], true) => Some(0),
            pick(true, &[(1, 3)], true) => Some(0), pick(true, &[(2, 3)], true) => None,
            pick(true, &[(1, 3), (1, 2)], true) => None,
            pick(true, &[(1, 3), (0, 1)], true) => Some(1),
            pick(true, &[(1, 3), (0, 1)], false) => Some(1),
            pick(true, &[(2, 3), (0, 1)], true) => Some(1),
            pick(true, &[(1, 3), (1, 2), (1, 4)], false) => Some(1),
            pick(true, &[(2, 3)], false) => Some(0));
    }

    #[test] fn test_wc_fw_obj_no_clean() {
        let mut buf = [0u8; 256];
        let p = buf.as_mut_ptr();
        let (wb, wc) = (fw::FwObj::kunit_view(p, 256, false), fw::FwObj::kunit_view(p, 256, true));
        checks!(wb.kunit_cleans(0, 256), wb.kunit_cleans(64, 64), !wb.kunit_cleans(200, 64),
            !wb.kunit_cleans(0, 0), !wc.kunit_cleans(0, 256), !wc.kunit_cleans(64, 64));
        wb.clean_all(); wb.clean_range_nodsb(0, 64); wc.clean_all(); wc.clean_range(0, 64);
    }

    #[test] fn test_m5_render_desc_budget() {
        let mut pool = fw::FwPoolInner::default();
        let reserved = fw::SKSM_COMP_GRAPH_SLOTS * queue::SKSM_COMP_CFG_BYTES;
        let avail = fw::FW_CACHED_DESC_MAX_BYTES - reserved;
        checks!(!pool.reserve_render_desc(avail + 1), pool.reserve_render_desc(avail),
            !pool.reserve_render_desc(1));
        for _ in 0..fw::SKSM_COMP_GRAPH_SLOTS {
            checks!(pool.reserve_cached(CachedFamily::Descriptor, queue::SKSM_COMP_CFG_BYTES));
        }
        eqs!(pool.cached.desc_bytes => fw::FW_CACHED_DESC_MAX_BYTES);
    }

    #[test] fn test_m5_comp_cfg_records_layout() {
        use queue::{
            sksm_comp_cfg_at as at, CompCfgAt, SKSM_COMP_ANN_OFF, SKSM_COMP_CFG_BYTES,
            SKSM_COMP_CFG_STRIDE, SKSM_COMP_PRED_OFF, SKSM_QUEUE_CONFIG_BYTES,
        };
        eqs!(SKSM_QUEUE_CONFIG_BYTES => 0xc0, SKSM_COMP_CFG_STRIDE => 0x1000,
            SKSM_COMP_CFG_BYTES => 64 * 0x1000, SKSM_COMP_CFG_BYTES % chip::PAGE_SIZE => 0,
            SKSM_COMP_PRED_OFF => 0x400, SKSM_COMP_ANN_OFF => 0x800);
        let mut end = 0usize;
        for slot in 0..64 {
            let off = ok!(match at(true, slot) { CompCfgAt::Cached(o) => Some(o), _ => None });
            eqs!(off % 0x100 => 0); checks!(off >= end);
            end = off + SKSM_QUEUE_CONFIG_BYTES;
            checks!(end <= (slot + 1) * SKSM_COMP_CFG_STRIDE, end <= SKSM_COMP_CFG_BYTES);
            let rec = ok!(match at(false, slot) { CompCfgAt::Records(r) => Some(r), _ => None });
            let regions = [(rec, SKSM_QUEUE_CONFIG_BYTES), (rec + SKSM_COMP_PRED_OFF, 0x40),
                (rec + SKSM_COMP_ANN_OFF, 0x40), (rec + 0x1000, 0x10)];
            for (i, &(a, alen)) in regions.iter().enumerate() {
                checks!(a + alen <= (slot + 1) * 0x2000);
                for &(b, blen) in &regions[i + 1..] { checks!(a + alen <= b || b + blen <= a); }
            }
        }
        let last = ok!(match at(true, 63) { CompCfgAt::Cached(l) => Some(l), _ => None });
        eqs!(last + SKSM_COMP_CFG_STRIDE => SKSM_COMP_CFG_BYTES);
    }

    #[test] fn test_retained_bytes_counts_cfg_records() {
        let objs = [0x20000usize, 0x100000, 0xc000, 0x4000, 0x80000];
        let base: u64 = objs.iter().map(|&s| s as u64).sum();
        eqs!(
            queue::retained_bytes(objs.iter().copied(),
                [None, Some(queue::SKSM_COMP_CFG_BYTES)].into_iter()) => base + 0x40000,
            queue::retained_bytes(objs.iter().copied(),
                [Some(0x20000), None].into_iter()) => base + 0x20000,
            queue::retained_bytes(objs.iter().copied(), core::iter::empty()) => base,
        );
    }

    #[test] fn test_top_cpu_util_min() {
        use fw::{backlog_cpu_util_min as bg, top_cpu_util_min as top_u, WAIT_UTIL_MIN_BASE as B};
        for (nt, t) in [(0, 1024), (0, 0), (1024, 1024), (512, 512), (1024, 512)] {
            eqs!(top_u(nt, t) => B, bg(nt, t) => 0);
        }
        for (nt, t, exp) in [
            (1, 1024, 2),
            (383, 1024, 384),
            (443, 1024, 444),
            (456, 1024, 457),
            (459, 1024, 460),
            (488, 1024, 489),
            (510, 1024, 511),
            (511, 1024, 512),
            (512, 1024, 513),
            (522, 1024, 523),
            (544, 1024, 545),
            (550, 1024, 551),
            (576, 1024, 577),
            (600, 1024, 601),
            (794, 1024, 795),
            (920, 1024, 921),
            (1023, 1024, 1024),
            (300, 500, 301),
        ] {
            eqs!(top_u(nt, t) => exp, bg(nt, t) => exp);
            checks!(exp > nt, exp <= t);
        }
        // T6041/T6040 (383/1024): strictly above E-core capacity and below the 50% CLPC cliff.
        checks!(top_u(383, 1024) < B, bg(383, 1024) < B);
        // M5 Max (794/1024): strictly above M-core capacity and strictly below P-core max.
        let m5 = top_u(794, 1024);
        checks!(m5 > 794, m5 < 1024);
        let (nt, t) = shim::cpu_capacity_bounds();
        let live = top_u(nt, t);
        let live_bg = bg(nt, t);
        checks!(t <= 1024, nt <= t);
        if nt > 0 && nt < t {
            eqs!(live => nt + 1, live_bg => nt + 1);
            checks!(live > nt, live <= t);
        } else {
            eqs!(live => B, live_bg => 0);
        }
    }

    #[test] fn test_private_heap_protocols() {
        for spec in chip::CHIPS.iter() {
            checks!(spec.private_heap());
        }
    }

    #[test]
    fn test_classic_directed_wakeup_no_herd() {
        use fw::{ClassicEngineTrack, ClassicTurn, ClassicWaitKind, CLASSIC_WAITER_GRACE_NS};
        use kernel::dma_fence::{Fence, RawDmaFence};

        let mut tr = ok!(ClassicEngineTrack::new());
        let slot1 = stamp_slot!(1);
        let (f1, _) = ok!(slot1.push(true));
        ok!(tr.note_compute_for_test(1, f1.clone(), false));

        // 8 queues (VMs 2..=9) wait behind VM 1's active compute fence.
        let mut gates: [Option<Fence>; 8] = [const { None }; 8];
        let mut now = 1_000_000u64;
        for (i, slot) in gates.iter_mut().enumerate() {
            let q = (i + 2) as u32;
            let g = ok!(tr.register_waiter(
                ClassicTurn { queue: q, prio: 1 },
                q,
                ClassicWaitKind::Compute { rt: false },
                Some(f1.clone()),
                now,
            ));
            checks!(!shim::fence_is_signaled(g.raw()), g.raw() != f1.raw());
            *slot = Some(g);
            now += 1_000;
        }
        eqs!(tr.waiter_count_for_test() => 8);
        // Active fence still unsignaled -> 0 wakeups.
        checks!(tr.take_next_wake(now).is_none());

        // Retire f1: strictly ONE waiter (earliest FIFO, queue 2) wakes!
        eqs!(slot1.retire_hardirq(1, 1) => 1);
        let w2 = ok!(tr.take_next_wake(now));
        eqs!(w2.raw() => ok!(gates[0].as_ref()).raw());
        w2.signal();
        checks!(shim::fence_is_signaled(ok!(gates[0].as_ref()).raw()));
        for g in gates[1..].iter().flatten() {
            checks!(!shim::fence_is_signaled(g.raw()));
        }
        // Second wake while queue 2 is inside its woken grace window wakes NOBODY.
        checks!(tr.take_next_wake(now + 10_000).is_none());

        // If queue 2 cancels/forgets without submitting, baton passes immediately to queue 3!
        let (own, next) = tr.forget_waiter(2, now + 20_000);
        checks!(own.is_none());
        let w3 = ok!(next);
        eqs!(w3.raw() => ok!(gates[1].as_ref()).raw());
        w3.signal();
        for g in gates[2..].iter().flatten() {
            checks!(!shim::fence_is_signaled(g.raw()));
        }

        // A high-priority waiter (prio 0, queue 20) jumps ahead of prio-1 waiters (4..=9)
        // once queue 3 expires past CLASSIC_WAITER_GRACE_NS.
        let g_hi = ok!(tr.register_waiter(
            ClassicTurn { queue: 20, prio: 0 },
            20,
            ClassicWaitKind::Compute { rt: false },
            None,
            now + 30_000,
        ));
        let later = now + 20_000 + CLASSIC_WAITER_GRACE_NS;
        let w_hi = ok!(tr.take_next_wake(later));
        eqs!(w_hi.raw() => g_hi.raw());
        w_hi.signal();

        // Non-mesh render concurrency: VM 30 active non-mesh render lets VM 31 non-mesh
        // render wake while compute waiters stay asleep.
        let mut drained: [Option<Fence>; 16] = [const { None }; 16];
        let _ = tr.drain_all_gates(&mut drained);
        let slot_r = stamp_slot!(2);
        let (fr, _) = ok!(slot_r.push(false));
        ok!(tr.note_render_for_test(30, fr.clone(), false, false));
        let g_comp = ok!(tr.register_waiter(
            ClassicTurn { queue: 32, prio: 1 },
            32,
            ClassicWaitKind::Compute { rt: false },
            None,
            later + 2_000,
        ));
        let g_rend = ok!(tr.register_waiter(
            ClassicTurn { queue: 31, prio: 1 },
            31,
            ClassicWaitKind::Render { mesh: false, initbm: false },
            None,
            later + 3_000,
        ));
        let w_r = ok!(tr.take_next_wake(later + 4_000));
        eqs!(w_r.raw() => g_rend.raw());
        w_r.signal();
        checks!(
            !shim::fence_is_signaled(g_comp.raw()),
            shim::fence_is_signaled(g_rend.raw())
        );
        eqs!(slot_r.retire_hardirq(1, 1) => 1);
    }

    #[test]
    fn test_classic_grace_expiry_when_idle() {
        use fw::{ClassicEngineTrack, ClassicTurn, ClassicWaitKind, CLASSIC_WAITER_GRACE_NS};
        use kernel::dma_fence::{Fence, RawDmaFence};

        let mut tr = ok!(ClassicEngineTrack::new());
        let slot1 = stamp_slot!(4);
        let (f1, _) = ok!(slot1.push(true));
        ok!(tr.note_compute_for_test(1, f1.clone(), false));

        let now = 10_000_000u64;
        let g2 = ok!(tr.register_waiter(
            ClassicTurn { queue: 2, prio: 1 },
            2,
            ClassicWaitKind::Compute { rt: false },
            Some(f1.clone()),
            now,
        ));
        let g3 = ok!(tr.register_waiter(
            ClassicTurn { queue: 3, prio: 1 },
            3,
            ClassicWaitKind::Compute { rt: false },
            Some(f1.clone()),
            now + 1_000,
        ));
        // While fence f1 is in flight, sleeping waiters exist but no grace timer is needed.
        checks!(tr.has_pending_waiters(), tr.next_grace_delay_ns(now + 2_000).is_none());

        // Hardware drains to in_flight == 0: Q2 wakes, Q3 sleeps behind Q2's grace window.
        eqs!(slot1.retire_hardirq(1, 1) => 1);
        let mut wakes: [Option<Fence>; 8] = [const { None }; 8];
        let t1 = now + 5_000;
        let (n, delay) = tr.take_next_wakes(t1, &mut wakes);
        eqs!(n => 1, delay => Some(CLASSIC_WAITER_GRACE_NS));
        let w2 = ok!(wakes[0].take());
        eqs!(w2.raw() => g2.raw());
        w2.signal();
        checks!(
            shim::fence_is_signaled(g2.raw()),
            !shim::fence_is_signaled(g3.raw()),
            tr.has_pending_waiters()
        );

        // Mid-grace: Q2 still live, Q3 stays asleep and timer predicate reports remaining grace.
        let half = t1 + CLASSIC_WAITER_GRACE_NS / 2;
        let (n, delay) = tr.take_next_wakes(half, &mut wakes);
        eqs!(n => 0, delay => Some(CLASSIC_WAITER_GRACE_NS - CLASSIC_WAITER_GRACE_NS / 2));
        checks!(!shim::fence_is_signaled(g3.raw()), tr.has_pending_waiters());

        // Once now >= Q2.since + CLASSIC_WAITER_GRACE_NS while in_flight == 0, Q3 wakes and
        // no sleeping waiters remain so the timer stops cleanly.
        let exp = t1 + CLASSIC_WAITER_GRACE_NS;
        let (n, delay) = tr.take_next_wakes(exp, &mut wakes);
        eqs!(n => 1, delay => None);
        let w3 = ok!(wakes[0].take());
        eqs!(w3.raw() => g3.raw());
        w3.signal();
        checks!(
            shim::fence_is_signaled(g3.raw()),
            !tr.has_pending_waiters(),
            tr.next_grace_delay_ns(exp).is_none()
        );
        let (own, n, delay) = tr.forget_waiter_batch(3, exp + 1_000, &mut wakes);
        checks!(own.is_none());
        eqs!(n => 0, delay => None, tr.waiter_count_for_test() => 0);

        // Same idle grace-expiry path for a woken initbm drain_for holder.
        let slot2 = stamp_slot!(5);
        let (f2, _) = ok!(slot2.push(false));
        ok!(tr.note_render_for_test(1, f2.clone(), false, false));
        let t2 = exp + 10_000;
        let initbm_turn = ClassicTurn { queue: 10, prio: 1 };
        tr.hold_drain(initbm_turn, Some(f2.clone()), t2);
        let g_initbm = ok!(tr.register_waiter(
            initbm_turn,
            10,
            ClassicWaitKind::Render { mesh: false, initbm: true },
            Some(f2.clone()),
            t2,
        ));
        let g4 = ok!(tr.register_waiter(
            ClassicTurn { queue: 11, prio: 1 },
            11,
            ClassicWaitKind::Compute { rt: false },
            None,
            t2 + 500,
        ));
        eqs!(slot2.retire_hardirq(1, 1) => 1);
        let t3 = t2 + 1_000;
        let (n, delay) = tr.take_next_wakes(t3, &mut wakes);
        eqs!(n => 1, delay => Some(CLASSIC_WAITER_GRACE_NS));
        let wi = ok!(wakes[0].take());
        eqs!(wi.raw() => g_initbm.raw());
        wi.signal();
        checks!(!shim::fence_is_signaled(g4.raw()), tr.has_pending_waiters());

        let (n, delay) = tr.take_next_wakes(t3 + CLASSIC_WAITER_GRACE_NS, &mut wakes);
        eqs!(n => 1, delay => None);
        let w4 = ok!(wakes[0].take());
        eqs!(w4.raw() => g4.raw());
        w4.signal();
        checks!(
            shim::fence_is_signaled(g4.raw()),
            !tr.has_pending_waiters(),
            !tr.drain_holder(99, t3 + CLASSIC_WAITER_GRACE_NS)
        );
    }

    #[test]
    fn test_classic_reblock_baton_pass() {
        use fw::{ClassicEngineTrack, ClassicTurn, ClassicWaitKind, CLASSIC_WAITER_GRACE_NS};
        use kernel::dma_fence::{Fence, RawDmaFence};

        let mut tr = ok!(ClassicEngineTrack::new());
        let mut wakes: [Option<Fence>; 8] = [const { None }; 8];

        // 1. ClassicSlot re-block: woken Q2 forgets and wakes Q3 immediately without grace wait.
        let slot1 = stamp_slot!(6);
        let (f1, _) = ok!(slot1.push(true));
        ok!(tr.note_compute_for_test(1, f1.clone(), false));
        let now = 20_000_000u64;
        let g2 = ok!(tr.register_waiter(
            ClassicTurn { queue: 2, prio: 1 },
            2,
            ClassicWaitKind::Render { mesh: false, initbm: false },
            Some(f1.clone()),
            now,
        ));
        let g3 = ok!(tr.register_waiter(
            ClassicTurn { queue: 3, prio: 1 },
            3,
            ClassicWaitKind::Compute { rt: false },
            Some(f1.clone()),
            now + 1_000,
        ));
        eqs!(slot1.retire_hardirq(1, 1) => 1);
        let (n, delay) = tr.take_next_wakes(now + 2_000, &mut wakes);
        eqs!(n => 1, delay => Some(CLASSIC_WAITER_GRACE_NS));
        let w2 = ok!(wakes[0].take());
        eqs!(w2.raw() => g2.raw());
        w2.signal();
        checks!(!shim::fence_is_signaled(g3.raw()));

        let (own, n, delay) = tr.forget_waiter_batch(2, now + 3_000, &mut wakes);
        checks!(own.is_none());
        eqs!(n => 1, delay => None);
        let w3 = ok!(wakes[0].take());
        eqs!(w3.raw() => g3.raw());
        w3.signal();
        checks!(shim::fence_is_signaled(g3.raw()), !tr.has_pending_waiters());
        let _ = tr.forget_waiter_batch(3, now + 4_000, &mut wakes);

        // 2. vm_pipe_blocker re-block: woken Q20 (VM 2, pipe_b) hits same-VM pipe limit and
        //    immediately passes the baton to sleeping Q21 (VM 2, pipe_a).
        let slot_a = stamp_slot!(7);
        let (f_other, _) = ok!(slot_a.push(true));
        ok!(tr.note_compute_for_test(1, f_other.clone(), false));
        let g20 = ok!(tr.register_waiter(
            ClassicTurn { queue: 20, prio: 1 },
            2,
            ClassicWaitKind::Compute { rt: false },
            Some(f_other.clone()),
            now + 10_000,
        ));
        let g21 = ok!(tr.register_waiter(
            ClassicTurn { queue: 21, prio: 1 },
            2,
            ClassicWaitKind::Compute { rt: false },
            Some(f_other.clone()),
            now + 11_000,
        ));
        eqs!(slot_a.retire_hardirq(1, 1) => 1);
        let (n, _) = tr.take_next_wakes(now + 12_000, &mut wakes);
        eqs!(n => 1);
        let w20 = ok!(wakes[0].take());
        eqs!(w20.raw() => g20.raw());
        w20.signal();
        checks!(!shim::fence_is_signaled(g21.raw()));

        let slot_pipe = stamp_slot!(8);
        let (f_pipe_a, _) = ok!(slot_pipe.push(true));
        let pipe_a = shim::fence_context_seqno(f_pipe_a.raw()).0;
        let pipe_b = pipe_a.wrapping_add(1);
        ok!(tr.note_compute_for_test(2, f_pipe_a.clone(), false));
        let local = ok!(tr.compute_local_blocker(2, pipe_b, false, 1, now));
        eqs!(ok!(local).raw() => f_pipe_a.raw());
        let (own, n, delay) = tr.forget_waiter_batch(20, now + 13_000, &mut wakes);
        checks!(own.is_none());
        eqs!(n => 1, delay => None);
        let w21 = ok!(wakes[0].take());
        eqs!(w21.raw() => g21.raw());
        w21.signal();
        checks!(shim::fence_is_signaled(g21.raw()), !tr.has_pending_waiters());
        eqs!(slot_pipe.retire_hardirq(1, 1) => 1);
        let _ = tr.forget_waiter_batch(21, now + 14_000, &mut wakes);

        // 3. rt_compute_blocker re-block: woken Q40 (VM 4, RT) hits same-VM non-RT compute
        //    and immediately passes the baton to sleeping Q41 (VM 4, non-RT).
        let slot_b = stamp_slot!(9);
        let (f_other2, _) = ok!(slot_b.push(true));
        ok!(tr.note_compute_for_test(1, f_other2.clone(), false));
        let g40 = ok!(tr.register_waiter(
            ClassicTurn { queue: 40, prio: 1 },
            4,
            ClassicWaitKind::Compute { rt: true },
            Some(f_other2.clone()),
            now + 20_000,
        ));
        let g41 = ok!(tr.register_waiter(
            ClassicTurn { queue: 41, prio: 1 },
            4,
            ClassicWaitKind::Compute { rt: false },
            Some(f_other2.clone()),
            now + 21_000,
        ));
        eqs!(slot_b.retire_hardirq(1, 1) => 1);
        let (n, _) = tr.take_next_wakes(now + 22_000, &mut wakes);
        eqs!(n => 1);
        let w40 = ok!(wakes[0].take());
        eqs!(w40.raw() => g40.raw());
        w40.signal();
        checks!(!shim::fence_is_signaled(g41.raw()));

        let slot_rt = stamp_slot!(10);
        let (f_non_rt, _) = ok!(slot_rt.push(true));
        ok!(tr.note_compute_for_test(4, f_non_rt.clone(), false));
        let local_rt = ok!(tr.compute_local_blocker(4, pipe_b, true, 1, now));
        eqs!(ok!(local_rt).raw() => f_non_rt.raw());
        let (own, n, delay) = tr.forget_waiter_batch(40, now + 23_000, &mut wakes);
        checks!(own.is_none());
        eqs!(n => 1, delay => None);
        let w41 = ok!(wakes[0].take());
        eqs!(w41.raw() => g41.raw());
        w41.signal();
        checks!(shim::fence_is_signaled(g41.raw()), !tr.has_pending_waiters());
        eqs!(slot_rt.retire_hardirq(1, 1) => 1);
    }

    #[test]
    fn test_classic_concurrent_non_mesh_render_batch_wake() {
        use fw::{ClassicEngineTrack, ClassicTurn, ClassicWaitKind, CLASSIC_WAITER_GRACE_NS};
        use kernel::dma_fence::{Fence, RawDmaFence};

        let mut tr = ok!(ClassicEngineTrack::new());
        let slot1 = stamp_slot!(11);
        let (f1, _) = ok!(slot1.push(true));
        ok!(tr.note_compute_for_test(1, f1.clone(), false));

        let now = 30_000_000u64;
        let g2 = ok!(tr.register_waiter(
            ClassicTurn { queue: 2, prio: 1 },
            2,
            ClassicWaitKind::Render { mesh: false, initbm: false },
            Some(f1.clone()),
            now,
        ));
        let g3 = ok!(tr.register_waiter(
            ClassicTurn { queue: 3, prio: 1 },
            3,
            ClassicWaitKind::Compute { rt: false },
            Some(f1.clone()),
            now + 1_000,
        ));
        let g4 = ok!(tr.register_waiter(
            ClassicTurn { queue: 4, prio: 1 },
            4,
            ClassicWaitKind::Render { mesh: false, initbm: false },
            Some(f1.clone()),
            now + 2_000,
        ));
        let g5 = ok!(tr.register_waiter(
            ClassicTurn { queue: 5, prio: 1 },
            5,
            ClassicWaitKind::Render { mesh: true, initbm: false },
            Some(f1.clone()),
            now + 3_000,
        ));
        let g6 = ok!(tr.register_waiter(
            ClassicTurn { queue: 6, prio: 1 },
            6,
            ClassicWaitKind::Render { mesh: false, initbm: false },
            Some(f1.clone()),
            now + 4_000,
        ));

        // Retiring f1 wakes all 3 compatible non-mesh renders in one shot while keeping
        // conflicting compute (Q3) and mesh render (Q5) asleep.
        eqs!(slot1.retire_hardirq(1, 1) => 1);
        let mut wakes: [Option<Fence>; 8] = [const { None }; 8];
        let t1 = now + 10_000;
        let (n, delay) = tr.take_next_wakes(t1, &mut wakes);
        eqs!(n => 3, delay => Some(CLASSIC_WAITER_GRACE_NS));
        eqs!(
            ok!(wakes[0].as_ref()).raw() => g2.raw(),
            ok!(wakes[1].as_ref()).raw() => g4.raw(),
            ok!(wakes[2].as_ref()).raw() => g6.raw()
        );
        for f in wakes[..n].iter_mut().filter_map(Option::take) {
            f.signal();
        }
        checks!(
            shim::fence_is_signaled(g2.raw()),
            shim::fence_is_signaled(g4.raw()),
            shim::fence_is_signaled(g6.raw()),
            !shim::fence_is_signaled(g3.raw()),
            !shim::fence_is_signaled(g5.raw()),
            tr.has_pending_waiters()
        );

        // Once the render grace expires, strictly ONE exclusive waiter (Q3) wakes; Q5 sleeps.
        let t2 = t1 + CLASSIC_WAITER_GRACE_NS;
        let (n, delay) = tr.take_next_wakes(t2, &mut wakes);
        eqs!(n => 1, delay => Some(CLASSIC_WAITER_GRACE_NS));
        let w3 = ok!(wakes[0].take());
        eqs!(w3.raw() => g3.raw());
        w3.signal();
        checks!(
            shim::fence_is_signaled(g3.raw()),
            !shim::fence_is_signaled(g5.raw()),
            tr.has_pending_waiters()
        );

        // Passing baton from Q3 wakes Q5 and clears all pending waiters.
        let (own, n, delay) = tr.forget_waiter_batch(3, t2 + 1_000, &mut wakes);
        checks!(own.is_none());
        eqs!(n => 1, delay => None);
        let w5 = ok!(wakes[0].take());
        eqs!(w5.raw() => g5.raw());
        w5.signal();
        checks!(shim::fence_is_signaled(g5.raw()), !tr.has_pending_waiters());
    }

    #[test] fn test_m5_install_retry_on_event_pass() {
        use core::sync::atomic::{AtomicU32, Ordering};
        use kernel::dma_fence::RawDmaFence;
        use kernel::time::{delay::fsleep, Delta};
        use queue::{install_slice_ns as slice, ADMISSION_SLICE_NS as S};
        eqs!(slice(0, 10 * S) => S, slice(10 * S - 3, 10 * S) => 3, slice(0, S / 2) => S / 2);
        /// # Safety
        /// `ctx` points to the test's `AtomicU32`, which outlives the backlog.
        unsafe extern "C" fn ran(ctx: *mut core::ffi::c_void) {
            // SAFETY: `ctx` is the test's counter, which outlives the backlog.
            unsafe { &*ctx.cast::<AtomicU32>() }.fetch_add(1, Ordering::AcqRel);
        }
        /// # Safety
        /// `ctx` points to the test's `shim::Progress`, which outlives the work item.
        unsafe extern "C" fn pass(ctx: *mut core::ffi::c_void) {
            // SAFETY: `ctx` is the test's progress object, which outlives the work item.
            unsafe { &*ctx.cast::<shim::Progress>() }.notify();
        }
        let (runs, p) = (AtomicU32::new(0), ok!(shim::Progress::new()));
        let b = ok!(shim::Backlog::new(ran, (&raw const runs).cast_mut().cast()));
        const LONG: u64 = 1_000_000_000_000;
        let wait_runs = |want: u32| {
            for _ in 0..1000 {
                if runs.load(Ordering::Acquire) >= want { break; }
                fsleep(Delta::from_millis(1));
            }
            eqs!(runs.load(Ordering::Acquire) => want);
        };
        let seen = p.observe(); p.notify(); checks!(matches!(p.wait(seen, LONG), Ok(None)));
        let seen = p.observe();
        let f = ok!(ok!(p.wait(seen, LONG)));
        checks!(b.arm(0, &f)); fsleep(Delta::from_millis(5));
        eqs!(runs.load(Ordering::Acquire) => 0);
        let g = p.wait(seen, LONG);
        checks!(!shim::fence_is_signaled(f.raw()), matches!(&g, Ok(Some(g)) if g.raw() == f.raw()));
        p.notify(); checks!(shim::fence_is_signaled(f.raw())); wait_runs(1);
        let pw = shim::work_alloc(pass, (&raw const p).cast_mut().cast());
        checks!(!pw.is_null()); if pw.is_null() { return; }
        let k = p.wait(p.observe(), LONG);
        checks!(matches!(k, Ok(Some(_))));
        if let Ok(Some(k)) = k {
            checks!(b.arm(0, &k), shim::work_queue(pw), shim::fence_wait(k.raw(), 1000).is_ok());
            wait_runs(2);
        }
        shim::work_disable(pw); shim::work_destroy(pw);
        // The timer signals this one, in a context that allows the fence's locks.
        let lockdep = lockdep_on();
        let h = ok!(ok!(p.wait(p.observe(), 1_000_000)));
        checks!(shim::fence_wait(h.raw(), 1000).is_ok());
        eqs!(lockdep_on() => lockdep);
    }

    #[test] fn test_sksm_slot_reuse_on_worker() {
        use queue::{consume_wait as w, sksm_item_consumed as c, ConsumeWait as W,
            SLOT_REUSE_LIMIT_NS as B};
        checks!(c(10, 6, 5), !c(10, 6, 8));
        eqs!(w(c(10, 6, 5), true, 0, B) => W::Proceed, w(c(10, 6, 5), false, B, B) => W::Proceed,
            w(c(10, 6, 8), true, 0, B) => W::KeepForWorker,
            w(c(10, 6, 8), true, 2 * B, B) => W::KeepForWorker,
            w(c(10, 6, 8), false, B - 1, B) => W::RetryLater,
            w(c(10, 6, 8), false, B, B) => W::TimedOut, B => 500_000_000);
    }

    #[test] fn test_requeue_after_drain_keeps_kick() {
        use crate::queue::Fifo;
        let mut f: Fifo<u32> = Fifo::new();
        let push = |f: &mut Fifo<u32>, v| { ok!(f.reserve()); checks!(f.push_back(v).is_ok()); };
        let pop = |f: &mut Fifo<u32>, v| { ok!(f.reserve()); eqs!(f.pop_front() => Some(v)); };
        let mut next = 0u32;
        for _ in 0..8 { push(&mut f, next); next += 1; }
        for i in 0..200u32 { pop(&mut f, i); push(&mut f, next); next += 1; }
        for i in 200..207u32 { pop(&mut f, i); }
        pop(&mut f, 207); checks!(f.is_empty());
        f.put_back(207); checks!(!f.is_empty()); eqs!(f.first().copied() => Some(207));
        push(&mut f, 208); pop(&mut f, 207); pop(&mut f, 208); checks!(f.is_empty());
        f.trim(); checks!(f.is_empty(), f.pop_front().is_none());
        push(&mut f, 209); pop(&mut f, 209); f.put_back(209);
        eqs!(f.first().copied() => Some(209), f.pop_front() => Some(209));
        checks!(f.is_empty());
        push(&mut f, 210); f.trim(); eqs!(f.pop_front() => Some(210));
    }

    #[test] fn test_unbox_keeps_memory() {
        struct Part<'a>(u32, &'a core::cell::Cell<u32>);
        impl Drop for Part<'_> { fn drop(&mut self) { self.1.set(self.1.get() + 1); } }
        let drops = core::cell::Cell::new(0);
        let mut slot = ok!(KBox::<Part<'_>>::new_uninit(GFP_KERNEL));
        let at = slot.as_ptr();
        for n in 1..=3u32 {
            let (part, back) = queue::unbox(slot.write(Part(n, &drops)));
            eqs!(part.0 => n, drops.get() => n - 1, back.as_ptr() => at);
            drop(part);
            eqs!(drops.get() => n);
            slot = back;
        }
        drop(slot);
        eqs!(drops.get() => 3);
    }

    #[test]
    fn test_sksm_wn_claim_on_worker() {
        use queue::{consume_wait as w, wn_wait_on as on, ConsumeWait as W, WnWaitOn as O};
        const B: u64 = 2_000_000_000;
        eqs!(on(Some(false)) => O::Holder, on(Some(true)) => O::NextPass, on(None) => O::NextPass,
            w(false, true, 0, B) => W::KeepForWorker, w(false, true, B, B) => W::KeepForWorker,
            w(false, false, B - 1, B) => W::RetryLater, w(false, false, B, B) => W::TimedOut);
    }

    #[test]
    fn test_fw_alloc_zeroed() {
        let p = core::ptr::null_mut();
        let cases = [(chip::PAGE_SIZE, false), (0xc000, false), (0xc000, true), (0x1c000, true)];
        for (sz, wc) in cases {
            for _ in 0..2 {
                let (cpu, pg, h) = ok!(if wc {
                    shim::fw_alloc_wc(p, sz)
                } else {
                    shim::fw_alloc(p, sz)
                });
                // SAFETY: `fw_alloc` maps `sz` bytes at `cpu` until `fw_free(h)`.
                let bytes = unsafe { core::slice::from_raw_parts_mut(cpu, sz) };
                let nz = bytes.iter().filter(|&&b| b != 0).count();
                bytes.fill(0xa5); shim::fw_free(h);
                eqs!(pg.len() => sz.div_ceil(chip::PAGE_SIZE), nz => 0);
            }
        }
    }

    #[test]
    fn test_mem_alloc_chunks_zeroed() {
        let opts = shim::MemOpts { map: shim::MemMap::WriteBack, max_order: 6, account: true };
        let (live, sz) = (shim::mem_live(), 70 * chip::PAGE_SIZE);
        for _ in 0..2 {
            let (cpu, pg, h) = ok!(shim::mem_alloc(core::ptr::null_mut(), sz, opts));
            eqs!(shim::mem_live() => live + 1);
            // SAFETY: `mem_alloc` maps `sz` bytes at `cpu` until `fw_free(h)`.
            let bytes = unsafe { core::slice::from_raw_parts_mut(cpu, sz) };
            let nz = bytes.iter().filter(|&&b| b != 0).count();
            bytes.fill(0x5a); shim::fw_free(h);
            eqs!(pg.len() => 70, nz => 0, shim::mem_live() => live);
        }
    }

    #[test]
    fn test_build_outside_queue_lock() {
        use queue::{build_unlocked as bu, Built};
        let m = ok!(KBox::pin_init(kernel::new_mutex!(None::<u32>), GFP_KERNEL));
        let (mut free, mut built) = (false, false);
        let r1 = bu(&m, |s| s.is_none().then_some(7u32),
            |w| { free = m.try_lock().is_some(); Ok(w * 2) },
            |s, t| if s.is_none() { *s = Some(t); None } else { Some(t) });
        checks!(free); eqs!(r1 => Ok(Built::Installed), *m.lock() => Some(14));
        let r2 = bu(&m, |s| s.is_none().then_some(1u32),
            |w| { built = true; Ok(w) }, |_, t| Some(t));
        checks!(!built); eqs!(r2 => Ok(Built::Nothing));
        *m.lock() = None;
        let r3 = bu(&m, |s| s.is_none().then_some(3u32),
            |w| { *m.lock() = Some(1); Ok(w) }, |s, t| if s.is_none() { None } else { Some(t) });
        eqs!(r3 => Ok(Built::Returned(3)), *m.lock() => Some(1));
        *m.lock() = None;
        eqs!(bu(&m, |_| Some(0u32), |_| Err::<u32, _>(ENOMEM), |_, t| Some(t)) => Err(ENOMEM),
            *m.lock() => None);
    }

    #[test]
    fn test_classic_pair_zeroed_before_lease() {
        use fw::{classic_pair_pick as p, PairLease::*};
        let (a, b) = (11u64, 22u64);
        eqs!(p(&[Owned(a)], b) => Some((0, true)), p(&[Taken], b) => None,
            p(&[Owned(0)], b) => Some((0, false)),
            p(&[Owned(a), New, Owned(0)], b) => Some((2, false)),
            p(&[Owned(a), Owned(b)], b) => Some((1, false)), p(&[Owned(a)], a) => Some((0, false)),
            p(&[Taken, New, Owned(a)], b) => Some((1, false)),
            p(&[Taken, Owned(a), New], b) => Some((1, true)));
        let mixes: [&[fw::PairLease]; 4] = [&[Owned(a), Taken], &[Taken, Owned(a), Owned(33)],
            &[Owned(a), New], &[Owned(33), Owned(a), Taken, New]];
        for m in mixes {
            if let Some((i, zero)) = p(m, b) {
                let s = *ok!(m.get(i));
                checks!(!matches!(s, Owned(o) if o != 0 && o != b) || zero, s != Taken);
            }
        }
    }

    #[test]
    fn test_claims_at_kick() {
        use queue::classic_render_claim_at_kick as pair;
        checks!(pair(false, false), !pair(false, true), !pair(true, false), !pair(true, true));
        let quota = ok!(file::FileQuota::new(ok!(chip::lookup_by_id(0x8132))));
        let mut held: KVec<file::QuotaClaim> = KVec::new();
        while let Ok(c) = quota.claim(file::QuotaKind::ClassicRenderPair) {
            ok!(held.push(c, GFP_KERNEL));
        }
        eqs!(quota.claim(file::QuotaKind::ClassicRenderPair).err() => Some(ENOSPC));
    }

    #[test]
    fn test_classic_display_and_handoff() {
        for (id, display) in [
            (0x8132, Some(c"apple,t8132-display-subsystem")),
            (0x8122, Some(c"apple,t8122-display-subsystem")),
            (0x6030, Some(c"apple,t6030-display-subsystem")),
            (0x6031, Some(c"apple,t6031-display-subsystem")),
            (0x6034, Some(c"apple,t6031-display-subsystem")),
            (0x6032, None),
        ] {
            let layout = ok!(chip::lookup_by_id(id)).classic_layout();
            let h = ok!(layout.handoff.as_ref());
            assert_eq!(layout.display_compatible, display);
            assert_eq!(h.version, 2);
            assert_eq!(h.compat.is_none(), id == 0x8132);
        }
    }

    #[test]
    fn test_render_pair() {
        let d = queue::render_depth(true, 2);
        type Pair = (usize, u64, bool);
        let cases: [(&[Pair], usize); 12] = [
            (&[(0, 0, false), (0, 0, false)], 0), (&[(1, 5, false), (0, 0, false)], 0),
            (&[(d - 1, 5, false), (0, 0, false)], 0), (&[(d, 5, false), (0, 0, false)], 1),
            (&[(3, 5, false), (7, 6, false)], 1), (&[(1, 5, true), (0, 0, false)], 0),
            (&[(2, 5, true), (0, 0, false)], 1), (&[(2, 5, true), (1, 6, false)], 1),
            (&[(3, 5, true), (2, 6, false)], 1), (&[(0, 5, false), (0, 6, false)], 1),
            (&[(d, 6, false), (d, 5, false)], 0), (&[(d, 5, true)], 0),
        ];
        for (pairs, want) in cases { eqs!(queue::render_pair(pairs, d, None, false) => want); }
    }

    #[test]
    fn test_render_cluster_affinity() {
        for (b, want) in [(&chip::M5_J714, [0, 1, 0, 1, 0]), (&chip::M5_J716C, [0, 1, 2, 3, 0])] {
            let got: [u32; 5] =
                core::array::from_fn(|i| queue::render_cluster_affinity(i, b.clusters));
            eqs!(got => want);
        }
        eqs!(queue::render_cluster_affinity(1, 0) => 0);
    }

    /// A queue on a shared pipe reports only its own compute as pending: a fence of the other
    /// queue in its output would make its waiters wait for unrelated work.
    #[test]
    fn test_classic_own_compute() {
        use kernel::dma_fence::RawDmaFence;
        let ring = stamp_slot!(1);
        let (mut a, mut b) = (queue::OwnCompute::default(), queue::OwnCompute::default());
        checks!(a.pending(&ring).is_none(), a.timestamps_writer(&ring).is_none());
        let (a1, sa1) = ok!(ring.push(true));
        a.publish(sa1, true);
        /* B has published nothing yet. */
        checks!(b.pending(&ring).is_none(), b.timestamps_writer(&ring).is_none());
        let (a2, sa2) = ok!(ring.push(true));
        a.publish(sa2, false);
        let (b1, sb1) = ok!(ring.push(true));
        b.publish(sb1, false);
        eqs!(a.pending(&ring).map(|f| f.raw()) => Some(a2.raw()),
             b.pending(&ring).map(|f| f.raw()) => Some(b1.raw()),
             a.timestamps_writer(&ring).map(|f| f.raw()) => Some(a1.raw()),
             a.target() => (sa2 as u32) * 0x100, b.target() => (sb1 as u32) * 0x100);
        checks!(b.timestamps_writer(&ring).is_none());

        eqs!(ring.retire_hardirq(sa1, 1) => 1);
        checks!(a.timestamps_writer(&ring).is_none(), a.pending(&ring).is_some());
        /* A is done, while the ring is not. */
        eqs!(ring.retire_hardirq(sa2, 1) => 1, ring.in_flight() => 1);
        checks!(a.pending(&ring).is_none(), b.pending(&ring).is_some());

        /* A reset ends the work of both; the ring then serves them again. */
        let (a3, sa3) = ok!(ring.push(true));
        a.publish(sa3, false);
        ring.abort_all(EIO);
        checks!(a.pending(&ring).is_none(), b.pending(&ring).is_none());
        eqs!(shim::fence_error(a3.raw()) => EIO.to_errno(),
             shim::fence_error(b1.raw()) => EIO.to_errno());
        let (b2, sb2) = ok!(ring.push(true));
        b.publish(sb2, false);
        eqs!(b.pending(&ring).map(|f| f.raw()) => Some(b2.raw()),
             ring.retire_hardirq(sb2, 1) => 1, shim::fence_error(b2.raw()) => 0);
    }

    #[test]
    fn test_compute_kick_parent() {
        let mut p = queue::KickParent::none();
        eqs!(p.take(41) => 0, p.take(42) => 42);
        p.clear(); eqs!(p.take(57) => 0, p.take(58) => 58);
    }

    #[test]
    fn test_sksm_render_pairs() {
        eqs!(fw::SKSM_RENDER_GRAPH_SLOTS => fw::SKSM_COMP_GRAPH_SLOTS);
        let comp_end = fw::SKSM_COMP_QID_BASE + fw::SKSM_COMP_GRAPH_SLOTS as u32;
        let (comp, mut seen) = (fw::SKSM_COMP_QID_BASE..comp_end, [0u64; 2]);
        for pair in 0..fw::SKSM_RENDER_GRAPH_SLOTS as u32 {
            let (ta, fs) = fw::sksm_render_pair_qids(pair);
            eqs!(ta % 2 => 0, fs => ta + 1, fw::sksm_render_pair_of(ta) => pair);
            checks!(fs < chip::MAX_QIDS, !comp.contains(&ta) && !comp.contains(&fs));
            for q in [ta, fs] {
                let (w, bit) = ((q / 64) as usize, 1u64 << (q % 64));
                eqs!(*ok!(seen.get(w)) & bit => 0); *ok!(seen.get_mut(w)) |= bit;
            }
            if pair < 16 { eqs!((ta, fs) => (2 * pair, 2 * pair + 1)); } else { checks!(ta >= 64); }
            let (pb, fl) = (2 + pair as usize, 129 + pair as usize);
            checks!((pb + 1) * 0x10 <= chip::PAGE_SIZE, (fl + 1) * 0x40 <= chip::PAGE_SIZE,
                fl > comp_end as usize);
        }
        eqs!(seen[0].count_ones() + seen[1].count_ones() => 2 * fw::SKSM_RENDER_GRAPH_SLOTS as u32);
    }

    #[test]
    fn test_sksm_render_checkout_prefers_warm() {
        use fw::render_checkout_slot as p;
        let n = fw::SKSM_RENDER_GRAPH_SLOTS as u32;
        let (two, all, last) = ((1 << 9) | (1 << 4), u32::MAX >> (u32::BITS - n), n - 1);
        let rest = all & !(1 << last);
        eqs!(p(0, 0, 0) => Some(0), p(0b0111, 0, 0) => Some(3), p(0, 1 << 5, 1 << 5) => Some(5),
            p(0b0001, two, two) => Some(4), p(1 << 4, 1 << 4, 1 << 4) => Some(0),
            p(0, 1 << 6, (1 << 2) | (1 << 6)) => Some(6),
            p(1 << 6, 1 << 6, (1 << 2) | (1 << 6)) => Some(2), p(0b0001, 0, 1 << 3) => Some(3),
            p(all, all, all) => None, p(rest, 0, 0) => Some(last),
            p(rest, 1 << last, 1 << last) => Some(last), p(rest, 0, 1 << last) => Some(last));
    }

    #[test]
    fn test_sksm_checkout_never_sweeps_quarantine() {
        use file::QuotaKind::SksmRenderGraph as RG;
        let quota = ok!(file::FileQuota::new(ok!(chip::lookup_by_id(0x8140))));
        let w = fw::QuarantineWaiting::new(); checks!(!w.sweep_due());
        let (q0, mut in_use) = (ok!(quota.claim(RG)), 1u32);
        w.entered(false); checks!(w.sweep_due());
        let (next, slot) = (ok!(quota.claim(RG)), ok!(fw::render_checkout_slot(in_use, 0, 0)));
        eqs!(slot => 1); in_use |= 1 << slot; w.left(false); checks!(!w.sweep_due());
        in_use &= !(1 | (1 << slot)); drop((q0, next)); eqs!(in_use => 0);
        for (en, st, want) in [
            (true, true, false), (true, false, true), (false, false, false), (false, true, false),
        ] {
            if en { w.entered(st); } else { w.left(st); } eqs!(w.sweep_due() => want);
        }
        w.entered(false); w.clear(); checks!(!w.sweep_due());
        /* A graph kept over a deep sleep is no longer swept, and counts once. */
        let (mut fresh, mut held) = (false, true);
        w.entered(fresh); w.entered(held); w.hold(&mut held); checks!(w.sweep_due());
        w.hold(&mut fresh); checks!(fresh, held, !w.sweep_due());
        w.hold(&mut fresh); w.left(fresh); checks!(!w.sweep_due());
        let (mut claims, mut in_use) = (KVec::<file::QuotaClaim>::new(), 0u32);
        for _ in 0..fw::SKSM_RENDER_GRAPH_SLOTS {
            ok!(claims.push(ok!(quota.claim(RG)), GFP_KERNEL));
            let slot = ok!(fw::render_checkout_slot(in_use, 0, 0));
            in_use |= 1 << slot; if slot % 2 == 0 { w.entered(false); }
        }
        let all = u32::MAX >> (u32::BITS - fw::SKSM_RENDER_GRAPH_SLOTS as u32);
        eqs!(in_use => all, fw::render_checkout_slot(in_use, 0, 0) => None);
        checks!(quota.claim(RG).is_ok(), w.sweep_due());
    }

    #[test]
    fn test_sksm_idle_shrink() {
        use core::sync::atomic::{AtomicU32, Ordering::Relaxed};
        use fw::ShrinkStep::{Shrunk, Wait};
        use kernel::time::{Delta, Instant, Monotonic};
        let (ms, t0) = (Delta::from_millis, Instant::<Monotonic>::now());
        let (kept, bulks) = (AtomicU32::new(0), AtomicU32::new(0));
        let g = |done| TestGraph::new([0; 64], &kept, &bulks, done);
        let mut pool = fw::IdlePool::<TestGraph<'_>, 8>::new();
        eqs!(fw::SKSM_GRAPH_IDLE_SHRINK => ms(5000), pool.shrink_step(t0, 0) => Wait(None));
        for i in [1, 2, 4, 6] { pool.put(i, ok!(g(true)), t0); }
        eqs!(pool.occupied() => 0b0101_0110, pool.warm() => 0b0101_0110,
            pool.shrink_step(t0 + ms(3000), 0) => Wait(Some(ms(2000))));
        pool.put(7, ok!(g(true)), t0 + ms(4000));
        let t5 = t0 + ms(5000);
        eqs!(pool.shrink_step(t5, 0) => Shrunk(2), pool.shrink_step(t5, 0) => Shrunk(4),
            pool.shrink_step(t5, 0) => Shrunk(6), pool.shrink_step(t5, 0) => Wait(Some(ms(4000))),
            pool.warm() => (1 << 1) | (1 << 7), pool.occupied() => 0b1101_0110,
            pool.shrink_step(t0 + ms(9000), 0) => Shrunk(7),
            pool.shrink_step(t0 + ms(29_999), 0) => Wait(Some(ms(1))),
            pool.warm() => 1 << 1, pool.occupied() => 0b1101_0110,
            fw::render_checkout_slot(0, pool.warm() as u32, pool.occupied() as u32) => Some(1),
            bulks.load(Relaxed) => 4, kept.load(Relaxed) => 0,
            pool.shrink_step(t0 + ms(30_000), 0) => Shrunk(1),
            pool.shrink_step(t0 + ms(30_000), 0) => Wait(None),
            pool.warm() => 0, pool.occupied() => 0b1101_0110,
            bulks.load(Relaxed) => 5, kept.load(Relaxed) => 0);
        let mut out = ok!(pool.take(6)); checks!(out.bulk.is_none());
        out.bulk = Some(TestBulk(&bulks)); pool.put(6, out, t0 + ms(600_000));
        eqs!(pool.shrink_step(t0 + ms(600_001), 0) => Wait(Some(ms(29_999))));
        pool.clear(); eqs!(bulks.load(Relaxed) => 6, kept.load(Relaxed) => 5);
        let mut pool = fw::IdlePool::<TestGraph<'_>, 8>::new();
        for i in [0, 1, 2] { pool.put(i, ok!(g(true)), t0); }
        let (out, t10) = (pool.take(1), t0 + ms(10_000)); checks!(out.is_some());
        eqs!(pool.shrink_step(t10, 1 << 0) => Wait(Some(ms(20_000))),
            pool.warm() => (1 << 0) | (1 << 2), pool.shrink_step(t10, 0) => Shrunk(2),
            pool.shrink_step(t10, 0) => Wait(Some(ms(20_000))));
        if let Some(out) = out { pool.put(1, out, t10); }
        eqs!(pool.shrink_step(t0 + ms(12_000), 0) => Wait(Some(ms(3000))),
            pool.shrink_step(t0 + ms(15_000), 0) => Shrunk(1),
            pool.warm() => 1 << 0, pool.occupied() => 0b0111);
        pool.put(3, ok!(g(false)), t0);
        eqs!(pool.shrink_step(t0 + ms(15_000), 0) => Wait(Some(ms(5000))),
            pool.warm() => (1 << 0) | (1 << 3));
        pool.clear(); eqs!(bulks.load(Relaxed) => 10, kept.load(Relaxed) => 9);
    }

    #[test]
    fn test_sksm_warm_graph_reuse() {
        use core::sync::atomic::{AtomicU32, Ordering::Relaxed};
        use fw::ShrinkStep::{Shrunk, Wait};
        use kernel::time::{Delta, Instant, Monotonic};
        let (ms, start) = (Delta::from_millis, Instant::<Monotonic>::now());
        let (kept, bulks) = (AtomicU32::new(0), AtomicU32::new(0));
        let mut pool = fw::IdlePool::<TestGraph<'_>, 4>::new();
        pool.put(2, ok!(TestGraph::new([0; 64], &kept, &bulks, true)), start);
        for round in 0..3 {
            let checkout = start + ms(round * 30_000 + 29_999);
            eqs!(pool.shrink_step(checkout, 0) => Wait(Some(ms(1))));
            let graph = ok!(pool.take(2));
            checks!(graph.bulk.is_some());
            eqs!(pool.shrink_step(checkout + ms(1), 0) => Wait(None), bulks.load(Relaxed) => 0);
            pool.put(2, graph, checkout + ms(1));
        }
        let expiry = start + ms(120_000);
        eqs!(pool.shrink_step(expiry - ms(1), 0) => Wait(Some(ms(1))),
            pool.shrink_step(expiry, 1 << 2) => Wait(None), bulks.load(Relaxed) => 0,
            pool.shrink_step(expiry, 0) => Shrunk(2), bulks.load(Relaxed) => 1,
            pool.occupied() => 1 << 2, kept.load(Relaxed) => 0);
        pool.put(1, ok!(TestGraph::new([0; 64], &kept, &bulks, false)), expiry);
        let due = expiry + ms(30_000);
        eqs!(pool.shrink_step(due, 0) => Wait(Some(fw::SKSM_GRAPH_IDLE_SHRINK)),
            pool.shrink_step(due + ms(5000), 0) => Wait(Some(fw::SKSM_GRAPH_IDLE_SHRINK)),
            pool.warm() => 1 << 1, bulks.load(Relaxed) => 1);
    }

    #[test]
    fn test_second_render_graphs_leave_first_ones_their_share() {
        use file::QuotaKind::{SksmRenderGraph as First, SksmSecondGraph as Second};
        let quota = ok!(file::FileQuota::new(ok!(chip::select_t6050(0x0b04_1100, 0x0011_040a))));
        let (desktop, program) = (1usize, 2usize);
        let mut held = KVec::new();
        let mut take = |process: usize, kind| -> bool {
            quota.claim_as(process, None, kind)
                .is_ok_and(|claim| held.push(claim, GFP_KERNEL).is_ok())
        };
        for _ in 0..2 { checks!(take(desktop, First), take(desktop, Second)); }
        /* One program with a context per window, each with two graphs while the share allows it.
         * The second graphs of the first windows must not cost the later ones their first. */
        let mut seconds = 0;
        for _ in 0..26 {
            checks!(take(program, First)); seconds += u32::from(take(program, Second));
        }
        eqs!(seconds => 12);
        /* First graphs alone still leave the others their part of the 32. */
        checks!(!take(program, First), !take(program, Second), take(desktop, First));
    }

    #[test]
    fn test_quarantined_second_graph_counts_as_first() {
        use file::QuotaKind::{SksmRenderGraph as First, SksmSecondGraph as Second};
        let quota = ok!(file::FileQuota::new(ok!(chip::select_t6050(0x0b04_1100, 0x0011_040a))));
        let claim = ok!(quota.claim(Second));
        eqs!(quota.held(Second) => 1, quota.held(First) => 0);
        let claim = claim.quarantined().quarantined();
        eqs!(quota.held(Second) => 0, quota.held(First) => 1);
        drop(claim); eqs!(quota.held(First) => 0);
        let claim = ok!(quota.claim(First)).quarantined();
        eqs!(quota.held(First) => 1); drop(claim); eqs!(quota.held(First) => 0);
    }

    /// `DRM_AURORA_FEAT_ORDERED_PARTIAL_RENDERS` is advertised on Classic (where
    /// `classic_fs_prior_wait()` orders fragment-only render priors on `CL_R_FS_RING_OFF` and
    /// firmware serializes OOM partial renders), HAL300/HAL400, and HAL200 firmware that honors
    /// the TA `fragment_busy` interlock (`!is_sksm_v26b123()`); withheld on `V26B123` HAL200
    /// firmware and Tier 3.
    #[test]
    fn test_ordered_partial_renders_feature_tiers() {
        const BIT: u64 =
            uapi::drm_aurora_feat_compat_flags_DRM_AURORA_FEAT_ORDERED_PARTIAL_RENDERS as u64;
        const PRIOR: u64 =
            uapi::drm_aurora_feat_compat_flags_DRM_AURORA_FEAT_EXACT_RENDER_PRIOR as u64
                | uapi::drm_aurora_feat_compat_flags_DRM_AURORA_FEAT_RAY_QUERY_RESOURCES as u64
                | uapi::drm_aurora_feat_compat_flags_DRM_AURORA_FEAT_SPLIT_EMPTY_TILES as u64;
        eqs!(BIT => 1u64 << 30, BIT & PRIOR => 0);

        let (mut classic, mut hal300_400, mut hal200_ordered, mut hal200_v26b123, mut tier3) =
            (0usize, 0usize, 0usize, 0usize, 0usize);
        for spec in &chip::CHIPS {
            let want = if spec.is_classic() {
                classic += 1;
                true
            } else if matches!(
                spec.cmd_abi,
                chip::CmdAbi::SksmHal300 | chip::CmdAbi::SksmHal400
            ) {
                hal300_400 += 1;
                true
            } else if spec.cmd_abi == chip::CmdAbi::SksmHal200 {
                if spec.is_sksm_v26b123() {
                    hal200_v26b123 += 1;
                    false
                } else {
                    hal200_ordered += 1;
                    true
                }
            } else {
                checks!(spec.is_tier3());
                tier3 += 1;
                false
            };
            eqs!(
                spec.ordered_partial_renders() => want,
                file::ordered_partial_renders_feat(spec) => if want { BIT } else { 0 },
            );
        }
        checks!(
            classic >= 6,
            hal300_400 >= 7,
            hal200_ordered >= 1,
            hal200_v26b123 >= 2,
            tier3 >= 8,
        );
        eqs!(
            file::ordered_partial_renders_feat(ok!(chip::lookup_by_id(0x8132))) => BIT,
            file::ordered_partial_renders_feat(ok!(chip::lookup_by_id(0x6030))) => BIT,
            file::ordered_partial_renders_feat(j700_27_2()) => BIT,
            file::ordered_partial_renders_feat(ok!(chip::lookup_by_id(0x6050))) => BIT,
            file::ordered_partial_renders_feat(ok!(chip::lookup_by_id(0x8152))) => BIT,
            file::ordered_partial_renders_feat(ok!(chip::lookup_by_id(0x8140))) => BIT,
            file::ordered_partial_renders_feat(ok!(chip::lookup_by_id(0x6040))) => 0,
            file::ordered_partial_renders_feat(ok!(chip::lookup_by_id(0x6041))) => 0,
            file::ordered_partial_renders_feat(ok!(chip::lookup_by_id(0x8103))) => 0,
        );
    }

    /// M5 same-pair ordering: selective `(class 1, 0x0a741=0)` for fragment-dependent renders,
    /// `(class 3, 0x0a741=3)` preserved for independent renders, and exact `ta_prior_render > 1`
    /// resolution through `RenderLog::through`.
    #[test]
    fn test_m5_same_pair_order() {
        use queue::{m5_same_pair_order, M5SamePairOrder, RenderMark, Through};
        let older = RenderMark { seq: 8, kick: 100, stamp: 8, pair: 0, initbm: false };
        let ord = |ta_wait_ts, skip_same_pair_hazard_ta, fs_parent_class, fs_aux_control| {
            M5SamePairOrder {
                ta_wait_ts, skip_same_pair_hazard_ta, fs_parent_class, fs_aux_control,
            }
        };
        let (no, nw, at) = (Through::Nothing, Through::Newest, Through::At(older));
        for ((ps, pt, busy, ta, frag, haz, tt, ft, ret), want) in [
            /* First render on a pair: no same-pair wait, default class 3 + 0x0a741=3. */
            ((0, 0, false, 0, 1, false, no, nw, 0), ord(None, false, 3, 3)),
            /* Independent render: TA free, 3D keeps class 3 + 0x0a741=3 pipelining. */
            ((10, 105, true, 0, 0, false, no, no, 0), ord(None, true, 3, 3)),
            /* Fragment-only barrier (ta=0, frag=1): TA free, 3D class 1 + 0x0a741=0. */
            ((10, 105, true, 0, 1, false, no, nw, 0), ord(None, true, 1, 0)),
            /* Exact older TA render (ta=3 -> kick 100 < prev_ts 105, frag=1):
             * TA waits on older kick 100 (overlaps prev_ts 105), 3D uses class 1 + 0x0a741=0. */
            ((10, 105, true, 3, 1, false, at, nw, 7), ord(Some(100), true, 1, 0)),
            /* Evicted TA render (Through::Newest): conservatively waits on prev_ts. */
            ((10, 105, true, 80, 1, false, nw, nw, 8), ord(Some(105), true, 1, 0)),
            /* Unbarriered same-pair attachment hazard: TA free, 3D class 1 + 0x0a741=0. */
            ((10, 105, true, 0, 0, true, no, no, 8), ord(None, true, 1, 0)),
            /* Exact disjoint frag suffix (ta=3, frag=3 -> kick 100 < prev_ts 105):
             * live older prior keeps class 1 while prev is in flight; retired older prior
             * (stamp <= retired) drops both TA wait and strict class-1 drain. */
            ((10, 105, false, 3, 3, false, at, at, 7), ord(Some(100), true, 3, 3)),
            ((10, 105, true, 3, 3, false, at, at, 7), ord(Some(100), true, 1, 0)),
            ((10, 105, true, 3, 3, false, at, at, 8), ord(None, true, 3, 3)),
            ((10, 105, true, 0, 3, false, no, at, 8), ord(None, true, 3, 3)),
            /* Same-pair attachment hazard still forces class 1 even when older prior retired. */
            ((10, 105, true, 3, 3, true, at, at, 8), ord(None, true, 1, 0)),
        ] {
            eqs!(m5_same_pair_order(ps, pt, busy, ta, frag, haz, tt, ft, ret) => want);
        }
        /* Exact log lookup glue: counts at or past queue start keep full wait (`Newest`);
         * valid in-range counts resolve the newest render on the same pair up to `rseq - prior`. */
        let mut log = ok!(queue::RenderLog::new());
        log.note(older);
        eqs!(
            queue::same_pair_log_through(&log, 11, 3, 0) => at,
            queue::same_pair_log_through(&log, 11, 3, 1) => no,
            queue::same_pair_log_through(&log, 11, 11, 0) => nw,
            queue::same_pair_log_through(&log, 11, 20, 0) => nw,
            queue::same_pair_log_through(&log, 11, 1, 0) => nw,
        );
    }

    /// Single-pair HAL300/HAL400 exact render priors: `ta_prior_render > 1` is accepted and lets
    /// tiling overlap the previous render's fragment stage while preserving the `#6094` class-1
    /// barrier `(fs_parent_class = 1, fs_aux_control = 0)` for fragment dependencies and
    /// attachment overlaps; `clear_pair(0)` drops pre-park kicks on `Park::Render`.
    #[test]
    fn test_m5_single_pair_exact_render_prior() {
        use queue::{
            cross_pair_prior, find_live_render_overlap, m5_same_pair_order, same_pair_log_through,
            Footprint, LiveRender, M5SamePairOrder, RenderLog, RenderMark, Through, RENDER_LOG,
        };
        #[inline(never)]
        fn check_decode() {
            use uapi::drm_aurora_pkt_render as Pkt;
            let pkt_decode_render = |r: &Pkt, lim: &ring::RenderLimits| -> kernel::error::Result {
                let mut b = [0u8; 512];
                let sz = core::mem::size_of::<uapi::drm_aurora_pkt_hdr>()
                    + core::mem::size_of_val(r);
                let hdr = uapi::drm_aurora_pkt_hdr {
                    type_: uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER as u16,
                    flags: 0,
                    size_bytes: sz as u32,
                };
                let o = put_pod(&mut b, 0, &hdr);
                put_pod(&mut b, o, r);
                ring::decode_packet(b.get(..sz).ok_or(EFAULT)?, lim, None).map(|_| ())
            };
            let split_ta = Pkt {
                width_px: 64, height_px: 64, layers: 1, samples: 4, sample_size_bytes: 8,
                utile_width_px: 32, utile_height_px: 16, vdm_ctrl_stream_base: 0x10_1000_0000,
                isp_scissor_base: 0x10_1000_1000, ta_prior_render: 2, frag_prior_render: 1,
                ..Default::default()
            };
            let overflow = Pkt { ta_prior_render: 1 << 32, ..split_ta };
            let a18 = chip::select_sksm_for_fw(ok!(chip::lookup_by_id(0x8140)), [27, 2, 0]);
            let m5_pro = ok!(chip::select_t6050(0x0b03_1100, 0x0011_020a));
            let m5_max = ok!(chip::select_t6050(0x0b04_1100, 0x0011_040a));
            for (spec, pairs) in [
                (ok!(chip::lookup_by_id(0x8142)), 1), (m5_pro, 1), (a18, 1),
                (ok!(chip::lookup_by_id(0x8152)), 1), (m5_max, 2),
            ] {
                let lim = ring::RenderLimits::for_queue(spec, pairs);
                let disabled = ring::RenderLimits { render_prior: false, ..lim };
                checks!(lim.render_prior, pkt_decode_render(&split_ta, &lim).is_ok());
                eqs!(
                    pkt_decode_render(&split_ta, &disabled).err() => Some(EINVAL),
                    pkt_decode_render(&overflow, &lim).err() => Some(EINVAL),
                );
            }
        }
        #[inline(never)]
        fn check_overlap() {
            let mut cmd = ring::DecodedCmd::zeroed();
            cmd.rseq = 4;
            (cmd.attachments.ranges[0], cmd.attachments.count) = ((0x20_0000, 0x20_1000), 1);
            let fp = ok!(Footprint::of(&cmd));
            let mut live = KVVec::new();
            ok!(live.resize(queue::render_depth(true, 1), None, GFP_KERNEL));
            live[3] = Some(LiveRender {
                stamp: 3, seq: 3, ord: 3, fs_kick: (7, 103), footprint: fp,
            });
            for (ta, frag, want_target) in [(3, 3, 1u64), (3, 0, 1), (2, 3, 2), (0, 3, 1)] {
                (cmd.render.ta_prior_render, cmd.render.frag_prior_render) = (ta, frag);
                let target = ok!(cross_pair_prior(&cmd, true));
                eqs!(target => want_target);
                checks!(
                    find_live_render_overlap(&live, 1, [0, u64::MAX], &fp, Some(0), target)
                        .is_some(),
                    find_live_render_overlap(&live, 1, [3, u64::MAX], &fp, Some(0), target)
                        .is_none(),
                );
            }
        }
        #[inline(never)]
        fn check_single_pair_cases() {
            let ord = |ta_wait_ts, fs_parent_class, fs_aux_control| M5SamePairOrder {
                ta_wait_ts, skip_same_pair_hazard_ta: true, fs_parent_class, fs_aux_control,
            };
            let mut log = ok!(RenderLog::new());
            for seq in 1..=3 {
                log.note(RenderMark { seq, kick: 100 + seq, stamp: seq, pair: 0, initbm: false });
            }
            /* Collapsed ta_prior_render=1 serializes TA behind prev_ts=103; exact ta=2..3 waits
             * on the older live kick (< 103) or elides TA wait once retired, while keeping
             * (fs_parent_class = 1, fs_aux_control = 0) for frag_prior_render=1. */
            let tt_legacy = same_pair_log_through(&log, 4, 1, 0);
            let tt_r2 = same_pair_log_through(&log, 4, 2, 0);
            let tt_r1 = same_pair_log_through(&log, 4, 3, 0);
            let ft_prev = same_pair_log_through(&log, 4, 1, 0);
            let ft_r2 = same_pair_log_through(&log, 4, 2, 0);
            let ft_r1 = same_pair_log_through(&log, 4, 3, 0);
            eqs!(
                m5_same_pair_order(3, 103, true, 1, 1, false, tt_legacy, ft_prev, 0) =>
                    ord(Some(103), 1, 0),
                m5_same_pair_order(3, 103, true, 2, 1, false, tt_r2, ft_prev, 0) =>
                    ord(Some(102), 1, 0),
                m5_same_pair_order(3, 103, true, 3, 1, false, tt_r1, ft_prev, 0) =>
                    ord(Some(101), 1, 0),
                m5_same_pair_order(3, 103, true, 3, 1, false, tt_r1, ft_prev, 1) =>
                    ord(None, 1, 0),
                /* Split ta > frag (ta=3 -> r1, frag=2 -> r2) and ta < frag (ta=2 -> r2,
                 * frag=3 -> r1), plus ta > 1 with frag = 0: TA waits only on its own live prior,
                 * while class-1 FS barrier tracks live frag dep or attachment hazard. */
                m5_same_pair_order(3, 103, true, 3, 2, false, tt_r1, ft_r2, 1) =>
                    ord(None, 1, 0),
                m5_same_pair_order(3, 103, true, 2, 3, false, tt_r2, ft_r1, 1) =>
                    ord(Some(102), 3, 3),
                m5_same_pair_order(3, 103, true, 2, 3, true, tt_r2, ft_r1, 1) =>
                    ord(Some(102), 1, 0),
                m5_same_pair_order(3, 103, true, 3, 0, false, tt_r1, Through::Nothing, 0) =>
                    ord(Some(101), 3, 3),
                m5_same_pair_order(3, 103, true, 3, 0, true, tt_r1, Through::Nothing, 0) =>
                    ord(Some(101), 1, 0),
                /* Exact both-stage count (ta=3, frag=3 -> render 1, kick 101): keeps (1, 0) while
                 * prev is in flight and r1 is live, or on hazard; elides once retired. */
                m5_same_pair_order(3, 103, true, 3, 3, false, tt_r1, ft_r1, 0) =>
                    ord(Some(101), 1, 0),
                m5_same_pair_order(3, 103, false, 3, 3, true, tt_r1, ft_r1, 0) =>
                    ord(Some(101), 1, 0),
                m5_same_pair_order(3, 103, false, 3, 3, false, tt_r1, ft_r1, 0) =>
                    ord(Some(101), 3, 3),
                m5_same_pair_order(3, 103, true, 3, 3, false, tt_r1, ft_r1, 1) =>
                    ord(None, 3, 3),
                m5_same_pair_order(3, 103, true, 3, 3, true, tt_r1, ft_r1, 1) =>
                    ord(None, 1, 0),
            );
            /* Counts at/past queue start (including u32::MAX) fail closed to Through::Newest. */
            for big in [4u64, 5, u64::from(u32::MAX)] {
                let thru = same_pair_log_through(&log, 4, big, 0);
                eqs!(
                    thru => Through::Newest,
                    m5_same_pair_order(3, 103, true, big, 0, false, thru, Through::Nothing, 3) =>
                        ord(Some(103), 1, 0),
                    m5_same_pair_order(3, 103, true, 0, big, false, Through::Nothing, thru, 3) =>
                        ord(None, 1, 0),
                );
            }
            /* Parking pair 0 clears its log entries so a replacement graph's QID never sees stale
             * pre-park kicks (Nothing while newest <= RENDER_LOG; conservative Newest above). */
            log.clear_pair(0);
            log.note(RenderMark { seq: 4, kick: 10, stamp: 1, pair: 0, initbm: false });
            eqs!(same_pair_log_through(&log, 5, 2, 0) => Through::Nothing);
            let high = RENDER_LOG as u64 + 2;
            log.note(RenderMark { seq: high, kick: 500, stamp: high, pair: 0, initbm: false });
            log.clear_pair(0);
            log.note(RenderMark { seq: high + 1, kick: 10, stamp: 1, pair: 0, initbm: false });
            let post_park = same_pair_log_through(&log, high + 2, 2, 0);
            eqs!(
                post_park => Through::Newest,
                m5_same_pair_order(1, 10, true, 2, 1, false, post_park, Through::Newest, 0) =>
                    ord(Some(10), 1, 0),
            );
        }
        #[inline(never)]
        fn check_single_pair_model() {
            let mut log = ok!(RenderLog::new());
            let mut park_seq = 0u64;
            let mut kick_base = 1000u64;
            let mut ordinal = 0u64;
            let mut prev_ts = 0u64;
            let park_at = RENDER_LOG as u64 + 12;
            /* Model 160 single-pair renders crossing RENDER_LOG eviction and a Park::Render QID
             * reset; verify TA safety, exact TA overlap, #6094 class-1 preservation, and
             * fail-closed bounds at every step. */
            for rseq in 1u64..=160 {
                if rseq == 20 || rseq == park_at {
                    log.clear_pair(0);
                    park_seq = rseq - 1;
                    kick_base = if rseq == 20 { 500 } else { 10 };
                    ordinal = 0;
                    prev_ts = 0;
                }
                if ordinal > 0 {
                    let newest = rseq - 1;
                    let floor = newest.saturating_sub(RENDER_LOG as u64);
                    let retired_cases = [
                        0u64,
                        ordinal.saturating_sub(4),
                        ordinal.saturating_sub(2),
                        ordinal,
                    ];
                    let prior_pairs = [
                        (0u64, 0u64), (0, 1), (1, 0), (1, 1), (2, 1), (3, 1), (4, 0), (0, 3),
                        (3, 2), (2, 3), (3, 3), (5, 5), (RENDER_LOG as u64, 1),
                        (RENDER_LOG as u64 + 1, 1), (rseq, 0), (0, rseq),
                    ];
                    for &retired in &retired_cases {
                        for &(ta, frag) in &prior_pairs {
                            let tt = same_pair_log_through(&log, rseq, ta, 0);
                            let ft = same_pair_log_through(&log, rseq, frag, 0);
                            for busy in [false, true] {
                                for haz in [false, true] {
                                    let res = m5_same_pair_order(
                                        ordinal, prev_ts, busy, ta, frag, haz, tt, ft, retired,
                                    );
                                    /* Never emit #4917 mixed (1, 3) or (3, 0). */
                                    checks!(
                                        (res.fs_parent_class == 1 && res.fs_aux_control == 0)
                                            || (res.fs_parent_class == 3
                                                && res.fs_aux_control == 3),
                                    );
                                    /* TA wait never exceeds prev_ts (never leaks pre-park kick). */
                                    if let Some(w) = res.ta_wait_ts {
                                        checks!(w <= prev_ts);
                                    }
                                    /* Exact TA target invariants on current graph. */
                                    if ta == 1 {
                                        eqs!(res.ta_wait_ts => Some(prev_ts));
                                    } else if ta > 1 && ta < rseq {
                                        let target = rseq - ta;
                                        if target > floor && target > park_seq {
                                            let t_ord = target - park_seq;
                                            let t_kick = kick_base + t_ord;
                                            if t_ord <= retired {
                                                eqs!(res.ta_wait_ts => None);
                                            } else {
                                                eqs!(res.ta_wait_ts => Some(t_kick));
                                                checks!(t_kick < prev_ts);
                                            }
                                        } else if newest > RENDER_LOG as u64 {
                                            eqs!(res.ta_wait_ts => Some(prev_ts));
                                        } else {
                                            eqs!(res.ta_wait_ts => None);
                                        }
                                    } else if ta >= rseq {
                                        eqs!(res.ta_wait_ts => Some(prev_ts));
                                    } else {
                                        eqs!(res.ta_wait_ts => None);
                                    }
                                    /* #6094 class-1 barrier safety on fragment deps & hazards. */
                                    let must_class1 = haz
                                        || res.ta_wait_ts == Some(prev_ts)
                                        || frag == 1
                                        || (frag >= rseq)
                                        || (frag > 1 && {
                                            let target = rseq - frag;
                                            if target > floor && target > park_seq {
                                                let t_ord = target - park_seq;
                                                t_ord > retired && busy
                                            } else {
                                                newest > RENDER_LOG as u64
                                            }
                                        });
                                    eqs!(
                                        (res.fs_parent_class, res.fs_aux_control) =>
                                            if must_class1 { (1, 0) } else { (3, 3) },
                                    );
                                }
                            }
                        }
                    }
                }
                ordinal += 1;
                let kick = kick_base + ordinal;
                log.note(RenderMark { seq: rseq, kick, stamp: ordinal, pair: 0, initbm: false });
                prev_ts = kick;
            }
        }
        check_decode();
        check_overlap();
        check_single_pair_cases();
        check_single_pair_model();
    }

    #[test]
    fn test_render_scs_reservation() {
        let layout = 0x0130_0000_6001_0070;
        let a18 = ok!(chip::CHIPS.iter().find(|c| c.chip_id == 0x8140));
        let m5 = ok!(chip::CHIPS.iter().find(|c| c.chip_id == 0x6050));
        eqs!(queue::render_scs_pages(a18, 5, 1, [layout, 0]) => Ok([989, 0]),
             queue::render_scs_pages(m5, 20, 2, [0, 0]) => Ok([0, 0]),
             queue::render_scs_pages(m5, 20, 2, [layout, layout]).err() => Some(EOPNOTSUPP),
             queue::render_scs_pages(j700_27_2(), 5, 1, [0, 0]) => Ok([0, 0]),
             queue::render_scs_pages(j700_27_2(), 5, 1, [layout, 0]).err() => Some(EOPNOTSUPP),
             queue::render_scs_pages(a18, 5, 1, [0xffff_ffff_ffff_ffff, 0]).err() => Some(EINVAL));
    }

    #[test]
    fn test_review10_hardening_helpers() {
        use core::sync::atomic::AtomicU32;
        let ctr = AtomicU32::new(u32::MAX);
        eqs!(file::alloc_nonzero_id(&ctr) => u32::MAX, file::alloc_nonzero_id(&ctr) => 1,
             file::alloc_nonzero_id(&ctr) => 2, fw::rtkit_shmem_aligned_size(0) => None,
             fw::rtkit_shmem_aligned_size(1) => Some(chip::PAGE_SIZE),
             fw::rtkit_shmem_aligned_size(chip::PAGE_SIZE) => Some(chip::PAGE_SIZE),
             fw::rtkit_shmem_aligned_size(usize::MAX) => None,
             fw::rtkit_shmem_aligned_size((64 << 20) + 1) => None,
             fw::rtkit_shmem_aligned_size(64 << 20) => Some(64 << 20));
        let quota = ok!(file::FileQuota::new(ok!(chip::lookup_by_id(0x8132))));
        checks!(file::QuotaKind::VmObject.kept(), quota.pool(file::QuotaKind::VmObject) > 0);
        let claim = ok!(quota.claim(file::QuotaKind::VmObject));
        assert_eq!(quota.held(file::QuotaKind::VmObject), 1);
        drop(claim);
        assert_eq!(quota.held(file::QuotaKind::VmObject), 0);
    }

    #[test]
    fn test_queue_budget_backpressure_and_close_wake() {
        assert_eq!(
            queue::BUDGET_UNITS,
            queue::BUDGET_COMMANDS * queue::BUDGET_COMMAND_UNITS
        );
        /* 1) Charges fill the budget until they drop; a single submission admitted below the
         *    limit may cross past it and still clears cleanly on drop. */
        let budget = ok!(queue::QueueBudget::with_limit(10));
        let first = budget.charge(4);
        let second = budget.charge(6);
        assert!(budget.full());
        assert_eq!(budget.used(), 10);
        drop(first);
        assert!(!budget.full());
        assert_eq!(budget.used(), 6);
        drop(second);
        assert_eq!(budget.used(), 0);
        let large = budget.charge(25);
        assert!(budget.full());
        drop(large);
        assert!(!budget.full());
        assert_eq!(budget.used(), 0);

        /* 2) A sleeping submitter wakes once another worker drops a charge below the limit. */
        let b2 = ok!(queue::QueueBudget::with_limit(1));
        let c2 = b2.charge(1);
        assert!(b2.full());
        ok!(kernel::workqueue::system_percpu().try_spawn(GFP_KERNEL, move || {
            kernel::time::delay::fsleep(kernel::time::Delta::from_millis(20));
            drop(c2);
        }));
        assert_eq!(b2.wait_for_room(), Ok(()));
        assert!(!b2.full());
        assert_eq!(b2.used(), 0);

        /* 3) Closing or destroying the queue immediately wakes a sleeping submitter even while
         *    charges remain live so KICK proceeds to report ENODEV/EIO and attach error fences. */
        let b3 = ok!(queue::QueueBudget::with_limit(1));
        let _held = b3.charge(1);
        assert!(b3.full());
        let b3_wake = b3.clone();
        ok!(kernel::workqueue::system_percpu().try_spawn(GFP_KERNEL, move || {
            kernel::time::delay::fsleep(kernel::time::Delta::from_millis(20));
            b3_wake.close();
        }));
        assert_eq!(b3.wait_for_room(), Ok(()));
        assert!(!b3.full());
    }

    #[test]
    fn test_m5_sksm_activation_and_ksm_reconfig() {
        // M5 replaces the active priority bit so switching prio 2 -> 3 -> 2
        // re-signals `first = true` on returning to prio 2.
        let (f0, s0) = queue::sksm_work_ring_activation(0, 2, true);
        let (f1, s1) = queue::sksm_work_ring_activation(s0, 2, true);
        let (f2, s2) = queue::sksm_work_ring_activation(s1, 3, true);
        let (f3, s3) = queue::sksm_work_ring_activation(s2, 2, true);
        eqs!((f0, s0) => (true, 1u8 << 2), (f1, s1) => (false, 1u8 << 2),
            (f2, s2) => (true, 1u8 << 3), (f3, s3) => (true, 1u8 << 2));
        // Non-M5 keeps the visited ring bitmask.
        let (g0, gs0) = queue::sksm_work_ring_activation(0, 2, false);
        let (g1, gs1) = queue::sksm_work_ring_activation(gs0, 3, false);
        let (g2, gs2) = queue::sksm_work_ring_activation(gs1, 2, false);
        eqs!((g0, gs0) => (true, 1u8 << 2), (g1, gs1) => (true, (1u8 << 2) | (1u8 << 3)),
            (g2, gs2) => (false, (1u8 << 2) | (1u8 << 3)));
        // M5 compute KSM configure triggers on cold install, priority switch,
        // sleep epoch change, or ring re-activation, not on steady same-prio kicks.
        checks!(
            queue::m5_compute_ksm_configure(true, false, false, Some(2), 2),
            queue::m5_compute_ksm_configure(false, true, false, Some(2), 2),
            queue::m5_compute_ksm_configure(false, false, true, Some(2), 2),
            queue::m5_compute_ksm_configure(false, false, false, None, 2),
            queue::m5_compute_ksm_configure(false, false, false, Some(2), 3),
            !queue::m5_compute_ksm_configure(false, false, false, Some(2), 2),
        );
        // M5 render pair KSM rewrite invalidates only when replacing a prior registration.
        checks!(
            !queue::m5_render_ksm_invalidate(None, 2),
            !queue::m5_render_ksm_invalidate(Some(2), 2),
            queue::m5_render_ksm_invalidate(Some(2), 3),
        );
    }

    #[test]
    fn test_queue_budget_min_charge_and_terminal_wake() {
        assert_eq!(queue::deferred_budget_units(0, 0, 0), queue::BUDGET_COMMAND_UNITS);
        assert_eq!(queue::deferred_budget_units(0, 2, 1), queue::BUDGET_COMMAND_UNITS);
        assert_eq!(
            queue::deferred_budget_units(2, 3, 1),
            2 * queue::BUDGET_COMMAND_UNITS + 4
        );

        let budget = ok!(queue::QueueBudget::with_limit(queue::BUDGET_COMMAND_UNITS));
        let _hold = budget.charge(queue::deferred_budget_units(0, 0, 0));
        assert!(budget.full());
        /* When terminal health flips false while full, wait_for_room_while returns cleanly. */
        let mut checks = 0u32;
        assert!(budget
            .wait_for_room_while(|| {
                checks += 1;
                checks < 2
            })
            .is_ok());
        assert_eq!(checks, 2);
    }

    #[test]
    fn test_va_arena_bottom_up_top_down_and_stats() {
        use target::{PoolArenaStats, VaArena};
        let pg = chip::PAGE_SIZE as u64;
        let mib = 1u64 << 20;
        let base = 0x84_0000_0000u64;
        let span = 8 * mib;
        let mut a = VaArena::new(base, base + span);
        eqs!(
            a.bytes() => span,
            a.used_bytes() => 0,
            a.count() => 0,
            a.largest_free() => span,
            a.try_alloc_top(0, pg) => Err(EINVAL),
            a.try_alloc_top(pg + 1, pg) => Err(EINVAL),
            a.try_alloc_top(pg, pg / 2) => Err(EINVAL),
            a.try_alloc_top(pg, 3 * pg) => Err(EINVAL),
        );

        // Render pools allocate bottom-up; grown compute pools allocate top-down.
        let r0 = ok!(ok!(a.try_alloc(mib, pg)));
        let r1 = ok!(ok!(a.try_alloc(mib, pg)));
        let c0 = ok!(ok!(a.try_alloc_top(2 * mib, pg)));
        let c1 = ok!(a.alloc_top(mib, mib));
        eqs!(
            r0 => base,
            r1 => base + mib,
            c0 => base + 6 * mib,
            c1 => base + 5 * mib,
            a.used_bytes() => 5 * mib,
            a.count() => 4,
            a.largest_free() => 3 * mib,
        );

        // Fragmentation and non-page alignment when gap_end is not 1 MiB aligned.
        let r2 = ok!(ok!(a.try_alloc(2 * mib, pg)));
        eqs!(r2 => base + 2 * mib, a.largest_free() => mib);
        let c_small = ok!(ok!(a.try_alloc_top(pg, pg)));
        eqs!(c_small => base + 5 * mib - pg);
        // Remaining gap is [base + 4 MiB, base + 5 MiB - pg): < 1 MiB, so 1 MiB alloc fails.
        eqs!(
            a.try_alloc(mib, pg) => Ok(None),
            a.try_alloc_top(mib, pg) => Ok(None),
            a.alloc(mib, pg) => Err(ENOMEM),
            a.alloc_top(mib, pg) => Err(ENOMEM),
            a.largest_free() => mib - pg,
        );

        // Freeing a middle block creates a 1 MiB hole; both allocators can claim it,
        // and aligned top-down rounds down cleanly inside the hole.
        a.free(r1);
        eqs!(a.count() => 5, a.used_bytes() => 6 * mib + pg, a.largest_free() => mib);
        let c_mid = ok!(ok!(a.try_alloc_top(mib, mib)));
        eqs!(c_mid => base + mib, a.count() => 6, a.used_bytes() => 7 * mib + pg);

        // Fill remaining space completely and confirm full-arena None.
        let fill = ok!(ok!(a.try_alloc(mib - pg, pg)));
        eqs!(
            fill => base + 4 * mib,
            a.used_bytes() => span,
            a.largest_free() => 0,
            a.try_alloc(pg, pg) => Ok(None),
            a.try_alloc_top(pg, pg) => Ok(None),
        );

        // Multi-arena aggregation and sysfs formatting.
        let mut b = VaArena::new(0x70_e000_0000, 0x70_e000_0000 + 4 * mib);
        let _ = ok!(ok!(b.try_alloc(mib, pg)));
        let stats = PoolArenaStats::from_arenas(&[&a, &b]);
        eqs!(
            stats.bytes => 12 * mib,
            stats.used => 9 * mib,
            stats.largest_free => 3 * mib,
            stats.count => 8,
        );
        let mut buf = [0u8; 256];
        let written = {
            let mut fmt = kernel::str::Formatter::new(&mut buf);
            ok!(stats.write(&mut fmt));
            fmt.bytes_written()
        };
        let text = ok!(core::str::from_utf8(&buf[..written]));
        checks!(
            text.contains("pool_arena_bytes "),
            text.contains("pool_arena_used "),
            text.contains("pool_arena_largest_free "),
            text.contains("pool_arena_count 8"),
        );

        // Empty arena (0..0) safely refuses allocations without underflow.
        let mut empty = VaArena::new(0, 0);
        eqs!(
            empty.bytes() => 0,
            empty.used_bytes() => 0,
            empty.count() => 0,
            empty.largest_free() => 0,
            empty.try_alloc(pg, pg) => Ok(None),
            empty.try_alloc_top(pg, pg) => Ok(None),
        );
    }

    #[test]
    fn test_va_before_pages_contract() {
        use kernel::sync::Arc;
        use target::VaArena;
        let pg = chip::PAGE_SIZE as u64;
        let mib = 1u64 << 20;
        let ledger = ok!(Arc::new(
            gem::Ledger::new(32 * mib, 16 * mib).with_private_heap(64 * mib),
            GFP_KERNEL,
        ));
        let file = ok!(Arc::new(gem::FileMem::new(), GFP_KERNEL));
        let mut arena = VaArena::new(0x84_0000_0000, 0x84_0000_0000 + 2 * mib);

        // Fill the VA arena completely.
        let held = ok!(ok!(arena.try_alloc(2 * mib, pg)));
        eqs!(arena.used_bytes() => 2 * mib, arena.count() => 1);

        // Simulate GrownObj::alloc VA-before-pages ordering: VA reservation happens first,
        // so a full arena returns ENOSPC without charging the ledger or allocating pages.
        let mut charged_or_allocated = false;
        let va_res: Result<u64> = arena.try_alloc_top(mib, pg).and_then(|v| v.ok_or(ENOSPC));
        let full_res: Result<gem::MemReservation> = va_res.and_then(|va| {
            charged_or_allocated = true;
            let res = gem::MemReservation::grown(&ledger, mib, &file, || gem::MemHeadroom {
                avail: 64 * mib,
                swap_free: 0,
                evictable_anon: 0,
            });
            if res.is_err() {
                arena.free(va);
            }
            res
        });
        eqs!(
            full_res.err() => Some(ENOSPC),
            charged_or_allocated => false,
            ledger.totals() => (0, 0),
            ledger.refused_count() => 0,
        );

        // Once VA is free, if charging fails (exceeds client_limit), the reserved VA is released.
        arena.free(held);
        let va = ok!(ok!(arena.try_alloc_top(mib, pg)));
        eqs!(arena.count() => 1, arena.used_bytes() => mib);
        let over_charge = gem::MemReservation::grown(&ledger, 32 * mib, &file, || gem::MemHeadroom {
            avail: 64 * mib,
            swap_free: 0,
            evictable_anon: 0,
        });
        if over_charge.is_err() {
            arena.free(va);
        }
        eqs!(
            over_charge.err() => Some(ENOMEM),
            arena.count() => 0,
            arena.used_bytes() => 0,
            ledger.totals() => (0, 0),
        );
    }

    #[test]
    fn test_unified_m5_pool_window_and_fits() {
        use resources::PoolGeometry;
        let gib = 1u64 << 30;
        eqs!(
            target::M5_DEFAULT_POOLS => 0x82_0000_0000,
            target::M5_DEFAULT_POOL_SLOT => 0x1000_0000,
            target::M5_POOL_ARENA_START => 0x84_0000_0000,
            target::M5_POOL_ARENA.start => 0x84_0000_0000,
            target::M5_POOL_ARENA.end => vm::M5_CANONICAL_RESV_END,
            target::M5_POOL_ARENA.end - target::M5_POOL_ARENA.start => 48 * gib,
        );
        checks!(
            target::M5_DEFAULT_POOLS >= vm::M5_CANONICAL_RESV_START,
            target::M5_POOL_ARENA.end <= vm::M5_CANONICAL_RESV_END,
        );

        let m5 = ok!(chip::lookup_by_id(0x6050));
        let m6 = ok!(chip::lookup_by_id(0x8142));
        let a18 = ok!(chip::lookup_by_id(0x8140));
        let t6041 = ok!(chip::lookup_by_id(0x6041));
        let classic = ok!(chip::lookup_by_id(0x8103));
        eqs!(
            queue::sksm_pool_windows(m5, 4) => [target::M5_POOL_ARENA, 0..0],
            queue::sksm_pool_windows(m6, 2) => [target::M5_POOL_ARENA, 0..0],
            queue::sksm_pool_windows(a18, 2) => target::G17P_POOL_WINDOW,
            queue::sksm_pool_windows(t6041, 4) => target::G17P_WIDE_POOL_WINDOW,
            queue::sksm_pool_windows(classic, 1) => [0..0, 0..0],
        );

        // Max block count on M5 Pro (1024), Max (1024), and Ultra (1023) all fit in 48 GiB.
        for (board, max_blocks) in [
            (&chip::M5_J714, 1024usize),
            (&chip::M5_J716C, 1024usize),
            (&chip::M5_J775D, 1023usize),
        ] {
            let g = ok!(PoolGeometry::g17s(board, max_blocks));
            ok!(queue::m5_render_pool_fits(&g));
        }
        // A geometry larger than 48 GiB is cleanly rejected.
        let too_big = PoolGeometry {
            blocks: 4096,
            block_bytes: 16 << 20, // 64 GiB > 48 GiB
            directory_entries: 0x20_0000,
            pages: 0,
            directory_bytes: 0x100_0000,
            freelist_bytes: 0x4000,
            g18_chunks: 0,
        };
        eqs!(queue::m5_render_pool_fits(&too_big) => Err(ENOMEM));
    }

    #[test]
    fn test_sksm_exact_bulk_and_retained_accounting() {
        use queue::{RendObj, SksmComputeLayout, SksmRenderLayout};
        let pg = chip::PAGE_SIZE;

        // Render bulk pinned_bytes() must equal the exact sum of every SksmRenderBulk allocation:
        // state_obj + pb_aux + tvb + target_rec + target + optional fixed rpool.
        for (pb, g17p_compact, has_gtp, is_hal400, expect_pool) in [
            (cmd::PbLayout::new(false, 8 << 30), false, false, false, true),
            (
                cmd::PbLayout::new(false, 24 << 30).with_wide_render_pool(true),
                false,
                true,
                false,
                false,
            ),
            (cmd::PbLayout::new(true, 16 << 30), false, true, false, false),
            (cmd::PbLayout::new(true, 24 << 30), false, true, true, false),
        ] {
            let lay = SksmRenderLayout::new_for_compact_hal(pb, g17p_compact, has_gtp, is_hal400, 0);
            let state = lay.range(RendObj::State).1 as usize;
            let target_rec = lay.range(RendObj::TargetRec).1 as usize;
            let pool = lay.range(RendObj::Pool).1 as usize;
            eqs!(pool != 0 => expect_pool);
            let expected = state + 6 * pg + lay.tvb_bytes() + target_rec + lay.target_bytes() + pool;
            eqs!(lay.pinned_bytes() => expected);
            checks!(state > 0 && target_rec > 0);
        }

        // Compute retained_bytes() with m5_ticks (16 KiB) accounts for ticks exactly.
        let retained_base = [0x20000usize, 0x100000, 0xc000, 0x4000, 0x80000];
        let base_sum: u64 = retained_base.iter().map(|&s| s as u64).sum();
        eqs!(
            queue::retained_bytes(
                retained_base.iter().copied(),
                [None, Some(queue::SKSM_COMP_CFG_BYTES), Some(pg)].into_iter(),
            ) => base_sum + queue::SKSM_COMP_CFG_BYTES as u64 + pg as u64,
        );

        // MemReservation::kernel tracks exact alloc and drop without underflow.
        let ledger = ok!(kernel::sync::Arc::new(
            gem::Ledger::new(1 << 30, 512 << 20).with_private_heap(2 << 30),
            GFP_KERNEL,
        ));
        let m5_r = SksmRenderLayout::new(cmd::PbLayout::new(true, 16 << 30), 0);
        let m5_c = ok!(SksmComputeLayout::new_for_spec(true, false, false, 2, 0, 0, 32));
        {
            let r_charge = gem::MemReservation::kernel(&ledger, m5_r.pinned_bytes() as u64);
            let c_charge = gem::MemReservation::kernel(&ledger, m5_c.pinned_bytes() as u64);
            let ticks_charge = gem::MemReservation::kernel(&ledger, pg as u64);
            eqs!(
                ledger.totals().1 => m5_r.pinned_bytes() as u64
                    + m5_c.pinned_bytes() as u64
                    + pg as u64,
            );
            drop(c_charge);
            eqs!(ledger.totals().1 => m5_r.pinned_bytes() as u64 + pg as u64);
            drop((r_charge, ticks_charge));
        }
        eqs!(ledger.totals() => (0, 0));
    }

    #[test]
    fn test_render_pair_readiness_fallback_and_burst_demand() {
        use queue::{
            independent_render_burst as irb, render_pair, render_sibling_demand,
            sksm_render_pair_ready, usable_render_pairs,
        };

        // Single readiness predicate checks every required render backing resource.
        checks!(
            sksm_render_pair_ready(true, true, false, false, true),
            sksm_render_pair_ready(true, true, true, true, true),
            !sksm_render_pair_ready(false, true, false, false, true),
            !sksm_render_pair_ready(true, false, false, false, true),
            !sksm_render_pair_ready(true, true, true, false, true),
            !sksm_render_pair_ready(true, true, false, false, false),
        );

        // usable_render_pairs falls back to 1 whenever sibling is unready, unclaimed, or awaited.
        eqs!(
            usable_render_pairs(true, false, true) => 2,
            usable_render_pairs(true, false, false) => 1,
            usable_render_pairs(false, false, true) => 1,
            usable_render_pairs(true, true, true) => 1,
        );
        let depth = queue::render_depth(true, 2);
        let pairs = [(depth, 5, true), (0, 0, false)];
        eqs!(
            render_pair(&pairs[..usable_render_pairs(true, false, false)], depth, None, true) => 0,
            render_pair(&pairs[..usable_render_pairs(true, false, false)], depth, Some(1), true) => 0,
            render_pair(&pairs[..usable_render_pairs(true, false, true)], depth, None, true) => 1,
        );

        // Demand allocation: idle single render does not trigger pair 1, while an independent
        // render burst triggers pair 1 immediately even while in_flight_0 == 0 (unbuilt pair 1).
        let mk = |rseq: u64, prior: u64, att: u64| {
            let mut c = ring::DecodedCmd::zeroed();
            c.pkt_type = uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER as u16;
            (c.rseq, c.render.ta_prior_render, c.render.frag_prior_render) = (rseq, prior, prior);
            (c.attachments.ranges[0], c.attachments.count) = ((att, att + 0x1000), 1);
            c
        };
        let single = [mk(11, 1, 0x10_0000)];
        let burst = [mk(11, 1, 0x10_0000), mk(12, 2, 0x20_0000)];
        checks!(
            !irb(&single, 0),
            !render_sibling_demand(0, false, irb(&single, 0)),
            irb(&burst, 0),
            irb(&burst, 1),
            render_sibling_demand(0, false, irb(&burst, 0)),
            render_sibling_demand(1, false, false),
            render_sibling_demand(0, true, false),
        );
    }

    #[test]
    fn test_sksm_pool_reclaim_priority_and_self_vacate() {
        use queue::{
            sksm_pool_pressure_pick, sksm_pool_reclaim_action, SksmPoolCandidate,
            SksmPoolReclaimAction,
        };

        // Idle siblings ALWAYS outrank idle primaries regardless of timestamp age;
        // within each tier, the oldest (smallest last_pub_ns) pool wins.
        let c = |sibling, last_pub_ns, target| SksmPoolCandidate {
            sibling,
            last_pub_ns,
            target,
        };
        eqs!(
            sksm_pool_pressure_pick([
                c(false, 10, "old_primary"),
                c(true, 900, "newer_sibling"),
                c(true, 500, "older_sibling"),
                c(false, 50, "mid_primary"),
            ]) => Some("older_sibling"),
            sksm_pool_pressure_pick([
                c(false, 300, "primary_render"),
                c(false, 100, "primary_compute_oldest"),
                c(false, 200, "primary_render_mid"),
            ]) => Some("primary_compute_oldest"),
            sksm_pool_pressure_pick(core::iter::empty::<SksmPoolCandidate<&str>>()) => None,
        );

        // Unified reclaim action ladder:
        // - Optional sibling (allow_vacate == false): always Refuse (never evicts primaries).
        // - Primary (allow_vacate == true): VacateSibling > SelfVacate > VacatePrimary > Wait.
        for (sib, own, pri) in [
            (true, true, true),
            (false, true, true),
            (false, false, true),
            (false, false, false),
        ] {
            eqs!(
                sksm_pool_reclaim_action(false, sib, own, pri) => SksmPoolReclaimAction::Refuse,
            );
        }
        eqs!(
            sksm_pool_reclaim_action(true, true, true, true) => SksmPoolReclaimAction::VacateSibling,
            sksm_pool_reclaim_action(true, false, true, true) => SksmPoolReclaimAction::SelfVacate,
            sksm_pool_reclaim_action(true, false, true, false) => SksmPoolReclaimAction::SelfVacate,
            sksm_pool_reclaim_action(true, false, false, true) => SksmPoolReclaimAction::VacatePrimary,
            sksm_pool_reclaim_action(true, false, false, false) => SksmPoolReclaimAction::Wait,
        );
    }

    #[test]
    fn test_sksm_quarantine_finishes_slot_unblocking_drain() {
        use fw::{ActiveSlotMask, AuxSlotAliases, SlotEntry, SlotFinish};
        use kernel::dma_fence::RawDmaFence;
        use queue::{quarantine_exit, quarantine_settled, QuarantineExit};

        let (ta, fs) = fw::sksm_render_pair_qids(0);
        for (ev, aux) in [(fw::SKSM_COMP_QID_BASE, u32::MAX), (fs, ta)] {
            for (retired, stopped) in [(true, false), (false, false), (false, true)] {
                let active = ActiveSlotMask::new();
                let aliases = AuxSlotAliases::new();
                let slot = stamp_slot!(ev);
                let mut entry = Some(SlotEntry::for_test(slot.clone(), aux));
                let (fence, stamp) = ok!(slot.push(ev != fs));
                active.set(ev);
                aliases.set(aux, ev);
                if retired {
                    eqs!(slot.retire_hardirq(stamp, 1) => 1);
                }

                // Quarantine entry precedes the kill. A pending job must still block sleep.
                let detach = |entry: &mut Option<SlotEntry>, mode| {
                    SlotEntry::detach(entry, ev, &active, &aliases, mode)
                };
                if let Some(ent) = detach(&mut entry, SlotFinish::IfIdle) {
                    ent.finish(0);
                }
                eqs!(
                    entry.is_some() => !retired,
                    active.is_set(ev) => !retired,
                    aliases.resolve(ta) => if ev == fs && !retired { fs } else { ta },
                    slot.in_flight() => usize::from(!retired),
                    shim::fence_is_signaled(fence.raw()) => retired,
                );

                // Recycle after an acknowledged kill and consumed items, or free after ASC stop.
                checks!(
                    !quarantine_settled(true, false, || false, false, false),
                    quarantine_settled(true, !stopped, || false, false, stopped),
                );
                eqs!(quarantine_exit(stopped, || !stopped) => if stopped {
                    QuarantineExit::Free
                } else {
                    QuarantineExit::Recycle
                });
                if let Some(ent) = detach(&mut entry, SlotFinish::Always) {
                    ent.finish(0);
                }
                checks!(
                    entry.is_none(),
                    active.is_empty(),
                    shim::fence_is_signaled(fence.raw()),
                    detach(&mut entry, SlotFinish::Always).is_none(),
                );
                eqs!(
                    aliases.resolve(ta) => ta,
                    slot.in_flight() => 0,
                    sksm_fence_err(&fence) => if retired { 0 } else { ECANCELED.to_errno() },
                );
            }
        }
    }

    #[test]
    fn test_sksm_quarantined_inflight_deep_sleep_drain_and_register_stop() {
        use fw::{
            any_active_slot_in_flight_except, slots_work_left_except, ActiveSlotMask,
            AuxSlotAliases, SlotEntry, SlotFinish,
        };
        use kernel::dma_fence::RawDmaFence;
        use sleep::StageAQuiescence as Q;

        let active = ActiveSlotMask::new();
        let aliases = AuxSlotAliases::new();
        let mut slots = ok!(KVec::with_capacity(chip::MAX_QIDS as usize, GFP_KERNEL));
        for _ in 0..chip::MAX_QIDS as usize {
            ok!(slots.push(None, GFP_KERNEL));
        }

        let live_ev = fw::SKSM_COMP_QID_BASE;
        let q_comp_ev = fw::SKSM_COMP_QID_BASE + 1;
        let q_unkilled_ev = fw::SKSM_COMP_QID_BASE + 2;
        let (q_ta, q_fs) = fw::sksm_render_pair_qids(0);

        let live_slot = stamp_slot!(live_ev);
        let q_comp_slot = stamp_slot!(q_comp_ev);
        let q_unkilled_slot = stamp_slot!(q_unkilled_ev);
        let q_rend_slot = stamp_slot!(q_fs);

        let (live_fence, live_stamp) = ok!(live_slot.push(true));
        let (comp_fence, _comp_stamp) = ok!(q_comp_slot.push(true));
        let (unkilled_fence, unkilled_stamp) = ok!(q_unkilled_slot.push(true));
        let (rend_fence, _rend_stamp) = ok!(q_rend_slot.push(false));

        slots[live_ev as usize] = Some(SlotEntry::for_test(live_slot.clone(), u32::MAX));
        slots[q_comp_ev as usize] = Some(SlotEntry::for_test(q_comp_slot.clone(), u32::MAX));
        slots[q_unkilled_ev as usize] =
            Some(SlotEntry::for_test(q_unkilled_slot.clone(), u32::MAX));
        slots[q_fs as usize] = Some(SlotEntry::for_test(q_rend_slot.clone(), q_ta));
        for ev in [live_ev, q_comp_ev, q_unkilled_ev, q_fs] {
            active.set(ev);
        }
        aliases.set(q_ta, q_fs);

        /* Quarantine entry with in_flight() > 0 keeps slots, active bits, aliases, and fences live. */
        checks!(
            SlotEntry::detach(
                &mut slots[q_comp_ev as usize], q_comp_ev, &active, &aliases, SlotFinish::IfIdle,
            ).is_none(),
            SlotEntry::detach(
                &mut slots[q_fs as usize], q_fs, &active, &aliases, SlotFinish::IfIdle,
            ).is_none(),
            active.is_set(q_comp_ev),
            active.is_set(q_fs),
            !shim::fence_is_signaled(comp_fence.raw()),
            !shim::fence_is_signaled(rend_fence.raw()),
        );
        eqs!(aliases.resolve(q_ta) => q_fs);

        let in_flight = |slots: &[Option<SlotEntry>], mask: u128| {
            any_active_slot_in_flight_except(&active, slots, mask, |ev, slot| {
                let _ = active.clear_if_idle(ev, || slot.in_flight());
            })
        };

        /* Deep-sleep stage_c_drain ignores only killed/pending-kill quarantined SKSM slots; live
         * work and unkilled quarantined graphs (e.g. active ray traversal) still block drain. */
        let killed_mask = (1u128 << q_comp_ev) | (1u128 << q_fs);
        checks!(in_flight(slots.as_slice(), 0), in_flight(slots.as_slice(), killed_mask));
        eqs!(
            slots_work_left_except(&active, slots.as_slice(), 0) => (4, 4),
            slots_work_left_except(&active, slots.as_slice(), killed_mask) => (2, 2),
        );

        /* Live slot retires; unkilled quarantined graph still blocks deep-sleep drain. */
        eqs!(live_slot.retire_hardirq(live_stamp, 1) => 1);
        checks!(shim::fence_is_signaled(live_fence.raw()), in_flight(slots.as_slice(), killed_mask));
        eqs!(slots_work_left_except(&active, slots.as_slice(), killed_mask) => (1, 1));

        /* Unkilled quarantined graph retires; deep-sleep drain now succeeds without -EBUSY while
         * strict drain (s2idle / hib_freeze, mask = 0) still sees the unretired killed slots. */
        eqs!(q_unkilled_slot.retire_hardirq(unkilled_stamp, 2) => 1);
        checks!(
            shim::fence_is_signaled(unkilled_fence.raw()),
            !in_flight(slots.as_slice(), killed_mask),
            in_flight(slots.as_slice(), 0),
            !active.is_set(live_ev),
            !active.is_set(q_unkilled_ev),
            active.is_set(q_comp_ev),
            active.is_set(q_fs),
            !shim::fence_is_signaled(comp_fence.raw()),
            !shim::fence_is_signaled(rend_fence.raw()),
        );
        eqs!(
            slots_work_left_except(&active, slots.as_slice(), killed_mask) => (0, 0),
            slots_work_left_except(&active, slots.as_slice(), 0) => (2, 2),
        );

        /* Before ContextKill ack (settled_mask = 0), stage_a_register_stop still refuses; manual
         * Stage A (allow_live = false -> settled_mask = 0) also refuses. */
        let unsettled = Q {
            quarantined_sksm_comp: 1,
            quarantined_sksm_render: 1,
            settled_sksm: 0,
            held_kills: 2,
            healthy: true,
            ..Q::default()
        };
        checks!(!unsettled.is_quiescent_live(), in_flight(slots.as_slice(), 0));

        /* Once ContextKill acks settle both graphs, stage_a_register_stop(allow_live = true) passes
         * settled_mask without -EBUSY, and fences remain unsignaled until ASC actually stops (so an
         * aborted sleep never prematurely cancels fences). */
        let settled = Q {
            quarantined_sksm_comp: 1,
            quarantined_sksm_render: 1,
            settled_sksm: 2,
            held_kills: 0,
            healthy: true,
            ..Q::default()
        };
        checks!(
            settled.is_quiescent_live(),
            !settled.is_quiescent(),
            !in_flight(slots.as_slice(), killed_mask),
            active.is_set(q_comp_ev),
            active.is_set(q_fs),
            !shim::fence_is_signaled(comp_fence.raw()),
            !shim::fence_is_signaled(rend_fence.raw()),
        );
        eqs!(aliases.resolve(q_ta) => q_fs);

        /* After ASC stops, stage_a_park_sksm -> stage_a_reclaim_quarantine detaches both slots and
         * aborts remaining fences with -ECANCELED. */
        for ev in [q_comp_ev, q_fs] {
            let ent = ok!(SlotEntry::detach(
                &mut slots[ev as usize], ev, &active, &aliases, SlotFinish::Always,
            ).ok_or(EINVAL));
            ent.finish(0);
        }
        checks!(
            active.is_empty(),
            !in_flight(slots.as_slice(), 0),
            shim::fence_is_signaled(comp_fence.raw()),
            shim::fence_is_signaled(rend_fence.raw()),
        );
        eqs!(
            aliases.resolve(q_ta) => q_ta,
            q_comp_slot.in_flight() => 0,
            q_rend_slot.in_flight() => 0,
            sksm_fence_err(&comp_fence) => ECANCELED.to_errno(),
            sksm_fence_err(&rend_fence) => ECANCELED.to_errno(),
        );
    }
}
