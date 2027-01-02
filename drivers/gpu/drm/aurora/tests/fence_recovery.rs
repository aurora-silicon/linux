// SPDX-License-Identifier: GPL-2.0-only

//! KUnit tests: Fences, stamp slots, barriers, watchdogs, faults, and recovery.

#[kernel::macros::kunit_tests(aurora_gpu_fence_recovery)]
mod suite {
    use super::super::helpers::*;
    use crate::*;
    use fw::CachedFamily;
    use kernel::init::InPlaceInit;
    use kernel::prelude::*;
    use kernel::uapi;

    macro_rules! worker_slot {
        ($q:expr, $w:expr) => {{ let s = stamp_slot!($q); s.set_replay_worker($w.as_raw()); s }};
    }

    extern "C" fn sksm_noop_cb(_: *mut core::ffi::c_void) {}

    fn g17p_push_r(s: &fence::StampSlot, p: &[u64; 2]) -> Option<(kernel::dma_fence::Fence, u64)> {
        Value::value(s.push_full(
            &mut Value::value(s.prepare(false))?, None, fence::FwTimes::G17pRender(p.as_ptr()),
        ))
    }

    fn g17p_push_c(s: &fence::StampSlot, p: &[u64; 2]) -> Option<(kernel::dma_fence::Fence, u64)> {
        let (f, st) = Value::value(s.push_full(
            &mut Value::value(s.prepare(true))?, None, fence::FwTimes::G17pCompute([0; 2]),
        ))?;
        s.set_ticks(st, p.as_ptr());
        Some((f, st))
    }

    fn g17p_decide(
        s: &fence::StampSlot, out: &mut KVec<fence::SetMember>,
    ) -> fence::ReplayDecision {
        out.clear();
        s.restart_set(out, true);
        fence::decide_replay(out.iter().map(|m| m.group))
    }

    fn g17p_decide_undrained(
        s: &fence::StampSlot, out: &mut KVec<fence::SetMember>,
    ) -> fence::ReplayDecision {
        out.clear();
        s.restart_set(out, false);
        fence::decide_replay(out.iter().map(|m| m.group))
    }

    fn g17p_vec<T>(n: usize) -> KVec<T> {
        let mut v = KVec::new();
        ok!(v.reserve(n, GFP_KERNEL));
        v
    }

    /// The fragment kick the tiling of each of a pair's renders waits for on a HAL200 queue's
    /// only pair (which has no FS-ring fragment barrier and therefore inherits `TilingWaits`).
    /// A step is a render's `ta_prior_render` and `frag_prior_render`, what the pair had retired
    /// by then and the wait, both as the render's place from 1. Kicks start past `base`.
    fn check_tiling_waits(base: u64, steps: &[(u64, u64, u64, u64)]) {
        use queue::RenderMark;
        let mut log = ok!(queue::RenderLog::new());
        let mut tiling = queue::TilingWaits::default();
        let mut c = ring::DecodedCmd::zeroed();
        for (seq, &(ta, frag, retired, want)) in (1u64..).zip(steps) {
            c.rseq = seq;
            c.render.ta_prior_render = ta;
            c.render.frag_prior_render = frag;
            let stamp = 40 + seq;
            let own = RenderMark { seq, kick: base + seq, stamp, pair: 0, initbm: false };
            let at = |n: u64| (n != 0).then_some(base + n);
            let through = queue::hal200_ta_through(&log, &c, 0, 40 + retired);
            let newest = (own.kick - 1, stamp - 1);
            let got = queue::hal200_ta_fs_wait(
                &c, through, &mut tiling, newest, 40 + retired,
            );
            eqs!(got => at(want));
            log.note(own);
        }
    }

    #[test]
    fn test_devctl_release_only_progress() {
        let (mut prod, mut posted) = (1, 1);
        for expected in 2..=16 {
            let (fence, cons) = (fw::devctl_fence(posted), prod);
            (prod, posted) = ok!(fw::devctl_try_advance(prod, cons, posted));
            eqs!(posted => expected, fw::devctl_witnessed(prod, cons, posted) => fence - 1,
                fw::devctl_witnessed(prod, prod, posted) => fence,
                fw::devctl_fence(posted) => fence + 1);
        }
    }

    #[test]
    fn test_cached_qrec_release_fence() {
        let mut pool = fw::FwPoolInner::default();
        let (family, fence) = (CachedFamily::Qrec, fw::devctl_fence(255));
        for poisoned in [true, false] {
            checks!(pool.reserve_cached(family, fw::SKSM_RENDER_QUEUE_SIZE));
            pool.retain(kunit_fw_obj(family, fence, poisoned));
        }
        checks!(pool.take_ctx(u64::MAX).is_none(), pool.take_qrec(fence - 1, fence + 1).is_none(),
            pool.take_qrec(fence + 1, fence - 1).is_none(),
            pool.take_qrec(fence + 1, fence).is_none());
        let (prod, posted) = ok!(fw::devctl_try_advance(0, 0, fence));
        let consumed = fw::devctl_witnessed(prod, prod, posted);
        eqs!(ok!(pool.take_qrec(consumed, posted)).kunit_fence() => fence);
        checks!(pool.take_qrec(u64::MAX, u64::MAX).is_none());
        eqs!(pool.stats.qrec_retained => 1);
    }

    #[test]
    fn test_cached_ctx_fence_order() {
        let mut pool = fw::FwPoolInner::default();
        for fence in [12, 10, 9] {
            checks!(pool.reserve_cached(CachedFamily::Context, 0xc000));
            pool.retain(kunit_fw_obj(CachedFamily::Context, fence, false));
        }
        checks!(pool.take_ctx(8).is_none());
        eqs!(pool.stats.ctx_fence_pending => 1, ok!(pool.take_ctx(10)).kunit_fence() => 10,
            pool.stats.ctx_fence_pending => 1, ok!(pool.take_ctx(12)).kunit_fence() => 12,
            ok!(pool.take_ctx(12)).kunit_fence() => 9, pool.cached.total_objs => 3,
            pool.stats.ctx_retained => 0);
    }

    #[test]
    fn test_cached_ctx_poison() {
        let mut pool = fw::FwPoolInner::default();
        checks!(pool.reserve_cached(CachedFamily::Context, 0xc000));
        let killed = kunit_fw_obj(CachedFamily::Context, 0, true);
        eqs!(killed.kunit_fence() => u64::MAX);
        pool.retain(killed);
        checks!(pool.take_ctx(u64::MAX).is_none());
        eqs!(pool.stats.ctx_poisoned => 1, pool.stats.ctx_retained => 1,
            pool.stats.ctx_fence_pending => 0);
    }

    #[test]
    fn test_m5_restart_blame() {
        use fw::{m5_restart_blame as blame, progress_verdict as pv, restart_blamed_qid as qid,
                 M5Blame, Progress};
        const NONE: u32 = u32::MAX;
        let prog = |suspects, guilty| Some(Progress { suspects, guilty, failed: 0 });
        let alone = [(7, 6, 8, 1usize), (35, NONE, 8, 0)];
        let shared = [
            (35, NONE, 8, 1usize), (36, NONE, 8, 1), (37, NONE, 8, 1),
            (7, 6, 8, 1), (38, NONE, 9, 0), (9, 8, 9, 1),
        ];
        eqs!(qid(0x7) => 7, blame(7, alone) => M5Blame::Render(8),
            pv([(8, false, false)]) => prog(1 << 8, 0),
            pv([(8, true, false)]) => prog(1 << 8, 1 << 8),
            qid(0x24) => 36, blame(36, shared) => M5Blame::Compute,
            pv([(8, false, false), (9, false, false)]).map(|p| p.guilty) => Some(0),
            qid(0x9) => 9, blame(9, shared) => M5Blame::Render(9),
            blame(8, shared) => M5Blame::Render(9),
            blame(9, [(9, 8, 9, 0usize)]) => M5Blame::Idle, blame(40, shared) => M5Blame::Unowned,
            qid(u32::MAX) => -1, qid(128) => -1, blame(-1, shared) => M5Blame::Unowned,
            blame(qid(u32::MAX), shared) => M5Blame::Unowned);
    }

    #[test]
    fn test_m5_progress_rule_j714s_integ7() {
        use fw::{m5_restart_blame as blame, progress_verdict as pv, restart_blamed_qid as qid,
                 M5Blame, Progress};
        const NONE: u32 = u32::MAX;
        let (inn, hang, late) = (stamp_slot!(7), stamp_slot!(9), stamp_slot!(9));
        let push = |s: &fence::StampSlot, p: *const u64| {
            let mut pr = Value::value(s.prepare(false))?;
            Value::value(s.push_full(&mut pr, None, fence::FwTimes::M5Render(p)))
        };
        let queues = |i, h| [
            (40, NONE, 8, 1usize), (41, NONE, 8, 1), (42, NONE, 8, 1),
            (7, 6, 8, i), (43, NONE, 9, 1), (9, 8, 9, h),
        ];
        let verdict = |g| pv([
            (8, inn.running_before(g), inn.vm_failed()),
            (9, hang.running_before(g), hang.vm_failed()),
        ]);
        let prog = |suspects, guilty| Some(Progress { suspects, guilty, failed: 0 });
        let (queued, running) = ([0u64; 4], [5000u64, 0, 6000, 0]);
        let done = [5000u64, 0, 6000, 6000 + fence::COMMAND_TIMESTAMP_HZ];
        let both = (1u64 << 8) | (1u64 << 9);
        let _ = (ok!(push(&inn, queued.as_ptr())), ok!(push(&hang, running.as_ptr())));
        let bl = |q| blame(q, queues(inn.in_flight(), hang.in_flight()));
        eqs!(qid(0x6) => 6, bl(6) => M5Blame::Render(8),
            (inn.running_start(), hang.running_start()) => (None, Some(5000)),
            verdict(2) => prog(both, 0));
        for s in [&inn, &hang] { s.note_running(2); s.abort_all(ECANCELED); }
        let (_, si2) = ok!(push(&inn, done.as_ptr()));
        eqs!(inn.retire_hardirq(si2, 1) => 1);
        let _ = (ok!(push(&inn, running.as_ptr())), ok!(push(&hang, running.as_ptr())));
        eqs!(qid(0x9) => 9, bl(9) => M5Blame::Render(9), verdict(3) => prog(both, 1 << 9));
        let _ = ok!(push(&late, queued.as_ptr()));
        checks!(late.running_start().is_none());
        late.abort_all(ECANCELED);
        let _ = ok!(push(&late, running.as_ptr()));
        checks!(!late.running_before(3));
        late.note_running(3);
        checks!(late.running_before(4));
    }

    #[test]
    fn test_m5_render_stamp() {
        for (a, b, prev, want) in [
            (0x200, 0x201, 1, 1), (0x2ff, 0x200, 1, 1), (0x100, 0x200, 1, 1),
            (0x200, 0x300, 1, 2), (0x300, 0x200, 1, 2), (0, 0xffff_ff00, 0xff_fffe, 0xff_ffff),
            (0, 0x100, 0xff_ffff, 0), (0x100, 0x100, 0x100_0000, 1), (0x8000_0200, 0x200, 1, 1),
        ] { eqs!(fence::m5_render_stamp(a, b, prev) => want); }
    }

    #[test]
    fn test_stamp_slot_fault_publish_and_detach() {
        const FAULT: u32 = uapi::drm_aurora_vm_status_code_DRM_AURORA_VM_STATUS_FAULT;
        const LOST: u32 = uapi::drm_aurora_vm_status_code_DRM_AURORA_VM_STATUS_LOST;
        let mk = |qid, st: &mut uapi::drm_aurora_vm_status_page| kernel::sync::Arc::pin_init(
            fence::StampSlot::new(qid, core::ptr::from_mut(st)), GFP_KERNEL,
        );
        let (mut vm_st, mut lost, mut timed): (uapi::drm_aurora_vm_status_page, _, _) =
            Default::default();
        let (slot, lost_slot, timed_slot) =
            (ok!(mk(7, &mut vm_st)), ok!(mk(8, &mut lost)), ok!(mk(9, &mut timed)));
        eqs!(vm_st.error => 0);
        slot.note_fault_hardirq(FAULT);
        eqs!(vm_st.status => FAULT, vm_st.error => EIO.to_errno());
        slot.note_fault_hardirq(LOST);
        eqs!(vm_st.status => LOST, vm_st.error => EIO.to_errno());
        lost_slot.note_fault_hardirq(LOST);
        eqs!(lost.error => ENODEV.to_errno());
        timed_slot.note_fault_errno_hardirq(FAULT, ETIMEDOUT.to_errno());
        eqs!(timed.error => ETIMEDOUT.to_errno());
        timed_slot.note_fault_hardirq(LOST);
        eqs!(timed.status => LOST, timed.error => ETIMEDOUT.to_errno());
        timed_slot.detach_pages();
        slot.detach_pages();
        slot.note_fault_hardirq(FAULT);
        eqs!(vm_st.status => LOST);
    }

    #[test]
    fn test_progress_timeline_waits_for_untracked_predecessor() {
        use kernel::dma_fence::{FenceChain, RawDmaFence};
        let mut page = uapi::drm_aurora_queue_progress {
            ring_cons: 0, pad: 0, completed_timeline: 0 };
        let (so, slot) = (ok!(kernel::drm::syncobj::SyncObj::new_kunit()), stamp_slot!(23, 0));
        let ((f1, s1), (f3, s3)) = (ok!(slot.push(false)), ok!(slot.push(false)));
        so.add_point(ok!(FenceChain::new()), &f1, 1);
        let c1 = ok!(so.fence_get()); checks!(!shim::fence_is_signaled(c1.raw()));
        // SAFETY: `page` outlives `tl` and `tl.detach()` runs before `page` drops.
        let tl = ok!(unsafe { shim::ProgressTimeline::new(&raw mut page.completed_timeline) });
        let stub = shim::fence_stub();
        so.add_point(ok!(FenceChain::new()), &stub, 2);
        tl.arm_syncobj(ok!(shim::TimelineNode::new()), &so, &stub, &stub, 2);
        let c2 = ok!(so.fence_get());
        checks!(!shim::fence_is_signaled(c2.raw())); eqs!(page.completed_timeline => 0);
        so.add_point(ok!(FenceChain::new()), &f3, 3);
        tl.arm_syncobj(ok!(shim::TimelineNode::new()), &so, &f3, &f3, 3);
        eqs!(page.completed_timeline => 0, slot.retire_hardirq(s1, 1) => 1);
        ok!(shim::fence_wait(c1.raw(), 1000)); ok!(shim::fence_wait(c2.raw(), 1000));
        eqs!(page.completed_timeline => 2, slot.retire_hardirq(s3, 1) => 1,
            page.completed_timeline => 3);
        tl.detach();
    }

    #[test]
    fn classic_deadline_waits_for_older_same_vm_work() {
        use fw::{classic_wait_since as since, ClassicWait};
        const S: u64 = 1_000_000_000;
        // A render published at 1 s behind a compute chain that ends at 13 s.
        let mut w = ClassicWait::default();
        eqs!(since(&mut w, 7, S, 6 * S, true, 5 * S) => 6 * S,
             since(&mut w, 7, 6 * S, 11 * S, true, 10 * S) => 11 * S,
             since(&mut w, 7, 11 * S, 16 * S, false, 13 * S) => 13 * S);
        // It then hangs: younger work that retires beside it does not renew it again.
        eqs!(since(&mut w, 7, 13 * S, 19 * S, false, 18 * S) => 13 * S);
        // A chain that ended before the first check still restarts the deadline, once.
        let mut w = ClassicWait::default();
        eqs!(since(&mut w, 9, S, 6 * S, false, 5 * S) => 5 * S,
             since(&mut w, 9, 5 * S, 11 * S, false, 10 * S) => 5 * S);
        // Alone, or with nothing retired since, the deadline is unchanged.
        let mut w = ClassicWait::default();
        eqs!(since(&mut w, 11, 3 * S, 9 * S, false, 0) => 3 * S,
             since(&mut w, 11, 3 * S, 9 * S, false, 2 * S) => 3 * S);
    }

    #[test] fn test_sksm_watchdog_replay_keeps_account() {
        use fw::{sksm_head_watch as watch, sksm_renewal as renew, HeadWatch, Renewal};
        use kernel::dma_fence::RawDmaFence;
        const MS: u64 = 1_000_000;
        const POLL: u64 = 2000 * MS;
        let base = 1_000 * MS;
        let at = |ms: u64| base + ms * MS;
        let run = |h: &mut HeadWatch, until: u64| -> Option<u64> {
            loop {
                let now = h.next_expiry;
                if now > at(until) { return None; }
                if renew(h, (now - h.origin) / MS, 2000, false, true, None).is_none() {
                    return Some((now - base) / MS);
                }
                h.next_expiry = now + POLL;
            }
        };
        let mut head = watch(at(2000), None, POLL);
        eqs!(fw::restart_blamed_qid(0x29) => 41, run(&mut head, 29_000) => None, head.shared => 13);
        let acc = head.account();
        let worker = ok!(shim::Backlog::new(sksm_noop_cb, core::ptr::null_mut()));
        let (slot, unrun) = (worker_slot!(45, worker), [0u64; 2]);
        let (hang, s1) = ok!(g17p_push_c(&slot, &unrun));
        slot.set_head_watch(acc);
        eqs!(acc.origin => at(2000), slot.mark_g17p_restart(false) => (0, 1),
            slot.retire_hardirq(s1, 1) => 0);
        let mut parked: KVec<fence::Parked> = g17p_vec(fence::STAMP_RING_SIZE);
        slot.take_set(&mut parked);
        let p = ok!(parked.first());
        eqs!(p.fence.raw() => hang.raw(), p.watch => Some(acc));
        let mut prep = slot.prepare_replay(&p.fence, true, p.replays + 1, p.watch);
        ok!(slot.push_full(&mut prep, None, fence::FwTimes::G17pCompute([0; 2])));
        eqs!(slot.take_head_carry() => Some(acc), slot.take_head_carry() => None);
        let mut kept = watch(at(29_611), Some(acc), POLL);
        let (mut first, mut fresh, new) =
            (kept, watch(at(29_611), None, POLL), watch(at(40_000), None, POLL));
        eqs!(renew(&mut first, 31_611 - 2000, 2000, false, true, None) => Some(Renewal::Replayed),
            run(&mut kept, 60_000) => Some(35_611), kept.shared => 14,
            run(&mut fresh, 60_000) => Some(59_611));
        checks!(new.origin == at(40_000) && !new.replayed && new.shared == 0);
        slot.set_replay_worker(core::ptr::null_mut()); slot.abort_all(ENODATA);
    }

    #[test] fn test_sksm_watchdog_rules() {
        use fw::{sksm_allowance_ms as allow, sksm_renewal, HeadWatch};
        let r = |h: &mut HeadWatch, at, a, l, s, b| sksm_renewal(h, at, a, l, s, b).is_some();
        eqs!(allow(0) => 2000, allow(500) => 2000,
            allow(20_000) => 20_000, allow(u32::MAX) => 30_000);
        let (mut h1, mut h2, mut h3, mut h4) = (
            HeadWatch::default(), HeadWatch::default(), HeadWatch::default(), HeadWatch::default(),
        );
        checks!(!r(&mut h1, 2000, 2000, false, false, None),
            r(&mut h2, 2000, 10_000, false, false, None),
            r(&mut h2, 8000, 10_000, false, false, None));
        eqs!(h2.shared => 2);
        checks!(!r(&mut h2, 10_000, 10_000, false, false, None));
        for _ in 0..14 { checks!(r(&mut h3, 4000, 2000, false, true, None)); }
        checks!(!r(&mut h3, 30_000, 2000, false, true, None));
        for _ in 0..23 { checks!(r(&mut h4, 4000, 2000, false, false, Some(true))); }
        eqs!((h4.excused, h4.deferrals) => (15, 8));
        checks!(r(&mut h4, 60_000, 2000, false, false, Some(false)));
    }

    /// A short command is not hung while another queue's long work holds the cores, but same-VM
    /// queues cannot mutually renew each other past their own execution budget.
    #[test] fn test_sksm_short_head_beside_long_work() {
        use fw::{
            sksm_head_in_bounded_share as in_bounded, sksm_head_in_own_budget as in_budget,
            sksm_head_shares as shares, sksm_head_watch as watch, sksm_renewal as renew,
            HeadWatch, Renewal, SksmPeerHead as Peer, SKSM_SAME_VM_SHARED,
        };
        const FOREIGN: bool = true;
        const SAME_VM: bool = false;
        const RENDER: bool = true;
        const COMPUTE: bool = false;
        const MS: u64 = 1_000_000;
        const POLL: u64 = 2000 * MS;
        let peer = |foreign, render, long, in_budget, bounded_share| Peer {
            foreign, render, long, in_budget, bounded_share,
        };
        /* A short head shares with foreign long work of either engine, never with short work. */
        checks!(
            shares(false, 0, [peer(FOREIGN, RENDER, true, false, false)]),
            shares(false, 0, [peer(FOREIGN, COMPUTE, true, false, false)]),
            shares(false, 0, [
                peer(FOREIGN, COMPUTE, false, true, false),
                peer(FOREIGN, RENDER, true, false, false),
            ]),
            !shares(false, 0, [
                peer(FOREIGN, RENDER, false, true, false),
                peer(FOREIGN, COMPUTE, false, true, false),
            ]),
            !shares(false, 0, []),
        );
        /* A long head shares with foreign long compute, never with a long render, and with
         * same-VM long compute while in budget or up to SKSM_SAME_VM_SHARED mutual renewals. */
        checks!(
            shares(true, 10, [peer(FOREIGN, COMPUTE, true, false, false)]),
            !shares(true, 0, [peer(FOREIGN, RENDER, true, false, false)]),
            shares(true, 10, [peer(SAME_VM, COMPUTE, true, true, false)]),
            shares(true, 0, [peer(SAME_VM, COMPUTE, true, false, true)]),
            shares(true, SKSM_SAME_VM_SHARED - 1, [peer(SAME_VM, COMPUTE, true, false, true)]),
            !shares(true, SKSM_SAME_VM_SHARED, [peer(SAME_VM, COMPUTE, true, false, false)]),
            !shares(true, 0, [peer(SAME_VM, RENDER, true, true, false)]),
        );
        /* A single same-VM long job keeps a short head alive only while inside its own budget;
         * two same-VM long compute jobs also protect a short sibling in their bounded window. */
        checks!(
            shares(false, 0, [peer(SAME_VM, COMPUTE, true, true, true)]),
            shares(false, 0, [peer(SAME_VM, RENDER, true, true, false)]),
            !shares(false, 0, [peer(SAME_VM, COMPUTE, true, false, true)]),
            !shares(false, 0, [peer(SAME_VM, RENDER, true, false, false)]),
            shares(false, 0, [
                peer(SAME_VM, COMPUTE, true, false, true),
                peer(SAME_VM, COMPUTE, true, false, true),
            ]),
            !shares(false, 0, [
                peer(SAME_VM, COMPUTE, true, false, false),
                peer(SAME_VM, COMPUTE, true, false, true),
            ]),
        );
        /* Odd 3000 ms allowance: polls at 2 s (Allowance), then 4/6/8/10 s (Execution) with
         * next_expiry = 12 s. A short same-VM sibling sees in_budget through 11.999 s and drops
         * at 12 s — matching the real watchdog timeout. */
        let since = 1000 * MS;
        let mut h3 = watch(since, None, POLL);
        checks!(in_budget(&HeadWatch::default(), since, since + 500 * MS, 3000, true));
        eqs!(renew(&mut h3, 2000, 3000, true, false, None) => Some(Renewal::Allowance));
        h3.next_expiry = since + 4000 * MS;
        for step in 1..=4u64 {
            let at = (2 + step * 2) * 1000;
            eqs!(renew(&mut h3, at, 3000, true, false, None) => Some(Renewal::Execution));
            h3.next_expiry = since + (at + 2000) * MS;
        }
        checks!(
            in_budget(&h3, since, since + 11_999 * MS, 3000, true),
            !in_budget(&h3, since, since + 12_000 * MS, 3000, true),
        );
        /* Once kept alive by Renewal::Shared or foreign-blocker deferral (Excused/Deferred/
         * Waiting), from_shared keeps in_budget false so same-VM siblings do not bounce back
         * into own-budget sharing. */
        eqs!(renew(&mut h3, 12_000, 3000, true, true, None) => Some(Renewal::Shared));
        h3.next_expiry = since + 14_000 * MS;
        checks!(!in_budget(&h3, since, since + 13_000 * MS, 3000, true));
        eqs!(renew(&mut h3, 14_000, 3000, true, false, Some(false)) => Some(Renewal::Deferred));
        h3.next_expiry = since + 16_000 * MS;
        checks!(
            !in_budget(&h3, since, since + 15_999 * MS, 3000, true),
            !in_budget(&h3, since, since + 16_000 * MS, 3000, true),
        );
        /* Replay: pending Renewal::Replayed stays in_budget through its post-restart poll window,
         * even when all 4 execution renewals were already spent before the restart. */
        let mut carried = h3.account();
        carried.origin = since;
        let replay_at = since + 12_000 * MS;
        let mut rep = watch(replay_at, Some(carried), POLL);
        checks!(in_budget(&rep, replay_at, replay_at + 1000 * MS, 2000, true));
        eqs!(renew(&mut rep, 14_000, 2000, true, false, None) => Some(Renewal::Replayed));
        rep.next_expiry = replay_at + 4000 * MS;
        checks!(
            in_budget(&rep, replay_at, replay_at + 3999 * MS, 2000, true),
            !in_budget(&rep, replay_at, replay_at + 4000 * MS, 2000, true),
        );
        /* Contrasting three-queue workload: two simultaneous same-VM long compute jobs plus a
         * short same-VM render survive through 16 s (4 execution + 4 bounded sharing renewals =
         * 18 s) and time out cleanly at 18 s whether render is polled first or last. */
        for render_first in [true, false] {
            let mut r = watch(since, None, POLL);
            let (mut c1, mut c2) = (watch(since, None, POLL), watch(since, None, POLL));
            let cpeer = |h: &HeadWatch, now: u64| peer(
                SAME_VM, COMPUTE, true, in_budget(h, since, now, 2000, true),
                in_bounded(h, since, now),
            );
            for step in 1..=8u64 {
                let at = step * 2000;
                let now = since + at * MS;
                let want_c = if step <= 4 { Renewal::Execution } else { Renewal::Shared };
                if render_first {
                    let sr = shares(false, r.shared, [cpeer(&c1, now), cpeer(&c2, now)]);
                    eqs!(renew(&mut r, at, 2000, false, sr, None) => Some(Renewal::Shared));
                    r.next_expiry = now + POLL;
                }
                let s1 = shares(true, c1.shared, [cpeer(&c2, now)]);
                eqs!(renew(&mut c1, at, 2000, true, s1, None) => Some(want_c));
                c1.next_expiry = now + POLL;
                let s2 = shares(true, c2.shared, [cpeer(&c1, now)]);
                eqs!(renew(&mut c2, at, 2000, true, s2, None) => Some(want_c));
                c2.next_expiry = now + POLL;
                if !render_first {
                    let sr = shares(false, r.shared, [cpeer(&c1, now), cpeer(&c2, now)]);
                    eqs!(renew(&mut r, at, 2000, false, sr, None) => Some(Renewal::Shared));
                    r.next_expiry = now + POLL;
                }
            }
            let end = since + 18_000 * MS;
            checks!(
                !shares(false, r.shared, [cpeer(&c1, end), cpeer(&c2, end)]),
                !shares(true, c1.shared, [cpeer(&c2, end)]),
            );
            eqs!(
                renew(&mut r, 18_000, 2000, false, false, None) => None,
                renew(&mut c1, 18_000, 2000, true, false, None) => None,
            );
        }
        /* Both directions, as seen on J700: short compute beside a foreign render that traces
         * rays, and a short render beside foreign compute that does. The first poll renews the
         * short head, and one that really hangs still times out. */
        for (short_qid, long_qid, engine) in [(42, 15, RENDER), (21, 43, COMPUTE)] {
            let (short, busy) = (stamp_slot!(short_qid), stamp_slot!(long_qid));
            let (_s, _) = ok!(short.push(engine == RENDER));
            let (_b, stamp) = ok!(busy.push(engine == COMPUTE));
            checks!(!shares(
                short.head_long(), 0, [peer(FOREIGN, engine, busy.head_long(), true, false)],
            ));
            busy.set_ray(stamp, true, false);
            let (long, shared) = (
                short.head_long(),
                shares(
                    short.head_long(), 0, [peer(FOREIGN, engine, busy.head_long(), true, false)],
                ),
            );
            checks!(!long, shared);
            let mut h = HeadWatch::default();
            for n in 1..=14u64 {
                let why = renew(&mut h, n * 2000, 2000, long, shared, None);
                assert_eq!(why, Some(Renewal::Shared));
            }
            eqs!(renew(&mut h, 30_000, 2000, long, shared, None) => None);
            short.abort_all(ENODATA);
            busy.abort_all(ENODATA);
        }
    }

    /// Render-first timeout on a VM still collects every distinct in-flight compute context of
    /// that VM for immediate watchdog ContextKill, without touching idle or foreign slots.
    #[test] fn test_sksm_timeout_collect_kills() {
        let mut out: [Option<(u32, u32)>; 8] = [None; 8];
        let n = fw::collect_sksm_timeout_kills(
            37,
            17,
            [
                (17, 37, 2, None),        /* timed-out render slot (lower QID, no kill_ctx) */
                (28, 28, 3, Some(99)),    /* foreign VM compute in flight: must be ignored */
                (48, 37, 1, Some(10)),    /* hung compute context A on same VM */
                (49, 37, 2, Some(10)),    /* sibling compute sharing context A: deduplicated */
                (50, 37, 0, Some(20)),    /* idle compute context on same VM: spared */
                (51, 37, 1, Some(30)),    /* second hung compute context B on same VM */
            ],
            |a, b| a == b,
            &mut out,
        );
        eqs!(n => 2, out[0] => Some((48, 10)), out[1] => Some((51, 30)), out[2] => None);
        /* Direct compute-slot timeout still collects timed_out_ev even if in_flight dropped. */
        let mut direct: [Option<(u32, u32)>; 4] = [None; 4];
        let n2 = fw::collect_sksm_timeout_kills(
            37,
            48,
            [(48, 37, 0, Some(10))],
            |a, b| a == b,
            &mut direct,
        );
        eqs!(n2 => 1, direct[0] => Some((48, 10)));
    }

    /// Watchdog ETIMEDOUT marks the timed-out slot so teardown uses the bounded failed-context
    /// ContextKill path without overriding context-wide G17P ray-traversal sparing or skipping
    /// scheduler-state release when work finishes draining during graph teardown.
    #[test] fn test_sksm_timeout_release_failure() {
        use fw::{sksm_kill_now as kill, KillNow::{Beside as B, Hold as H, Now as N}};
        use queue::{
            graph_release as gr, needs_late_scheduler_release as late_rel,
            sksm_release_failure as agg, GraphRelease as GR, SksmReleaseFailure as F,
        };
        const MS: u64 = 1_000_000;
        let idle = stamp_slot!(48);
        checks!(!idle.timed_out());
        idle.time_out_all(ETIMEDOUT);
        checks!(!idle.timed_out());
        let (_f1, _) = ok!(idle.push(true));
        idle.abort_all(EIO);
        checks!(!idle.timed_out());
        let (_f2, _) = ok!(idle.push(true));
        idle.time_out_all(ETIMEDOUT);
        checks!(idle.timed_out());

        /* Exercise the real context-wide aggregation used by release_held() and Queue::drop:
         * a traversing compute slot protects its sibling render on G17P (and stays latched via
         * spared_traversal for stray renders), while M5 never spares traversal. */
        let trav_slot = stamp_slot!(49);
        let (_ft, ts) = ok!(trav_slot.push(true));
        trav_slot.set_ray(ts, true, true);
        trav_slot.time_out_all(ETIMEDOUT);
        let rend_slot = stamp_slot!(17);
        let (_fr, _) = ok!(rend_slot.push(false));
        rend_slot.time_out_all(ETIMEDOUT);
        let timeout_trav = agg(
            false,
            [false],
            [trav_slot.timed_out(), rend_slot.timed_out()],
            [trav_slot.traversal_running(), false],
            false,
        );
        let stray_after_spare = agg(false, [], [rend_slot.timed_out()], [false], true);
        let m5_trav = agg(
            true, [false], [trav_slot.timed_out()], [trav_slot.traversal_running()], true,
        );
        let timeout_only = agg(false, [false], [idle.timed_out()], [false], false);
        let fault_trav = agg(false, [true], [false], [trav_slot.traversal_running()], false);
        eqs!(
            timeout_trav => F { compute_fault: false, timed_out: true, traversal: true },
            stray_after_spare => F { compute_fault: false, timed_out: true, traversal: true },
            m5_trav => F { compute_fault: false, timed_out: true, traversal: false },
            timeout_only => F { compute_fault: false, timed_out: true, traversal: false },
            fault_trav => F { compute_fault: true, timed_out: false, traversal: true },
        );
        checks!(
            !F::NONE.kill_urgent(),
            timeout_only.kill_urgent(),
            timeout_trav.kill_urgent(),
            fault_trav.kill_urgent(),
        );
        /* Timed-out non-M5 context kills immediately beside foreign render (e.g. compositor)
         * and is bounded to SKSM_KILL_WAIT_LIMIT_NS (5 s) beside foreign compute. */
        let u = timeout_only.kill_urgent();
        eqs!(
            kill(false, u, false, true, false, 0, true, false) => N,
            kill(false, u, true, false, false, 4_999 * MS, true, false) => H,
            kill(false, u, true, false, false, 5_000 * MS, true, false) => B,
            kill(false, u, true, false, false, 0, true, true) => B,
        );
        /* Both the traversing compute slot and its undrained render sibling on the same G17P
         * SksmContext stay kill: false unless a hardware compute fault occurred. */
        eqs!(
            gr(true, false, false, false, false, timeout_trav.compute_fault, timeout_trav.traversal)
                => GR::Quarantine { kill: false },
            gr(true, false, false, false, false, stray_after_spare.compute_fault,
                stray_after_spare.traversal) => GR::Quarantine { kill: false },
            gr(true, false, false, false, false, fault_trav.compute_fault, fault_trav.traversal)
                => GR::Quarantine { kill: true },
            gr(true, false, true, false, false, timeout_only.compute_fault, timeout_only.traversal)
                => GR::Release,
            gr(true, false, false, false, false, timeout_only.compute_fault, timeout_only.traversal)
                => GR::Quarantine { kill: true },
        );
        /* Work draining after release_context() but during release_sksm_compute() leaves every
         * graph released (quarantined_any = false) with ctx neither killed, poisoned nor released:
         * late scheduler-state release must still run so the page is not recycled live. */
        checks!(
            late_rel(true, true, false, false, false, false),
            !late_rel(false, true, false, false, false, false),
            !late_rel(true, false, false, false, false, false),
            !late_rel(true, true, true, false, false, false),
            !late_rel(true, true, false, true, false, false),
            !late_rel(true, true, false, false, true, false),
            !late_rel(true, true, false, false, false, true),
        );
        /* Re-sampling across sequential graph releases clears stale traversal once the traversing
         * compute graph drains cleanly (spared_traversal = false) so a hung render still kills,
         * while latching a mid-drain compute fault keeps later graphs on the faulted kill path. */
        let after_clean_comp = agg(false, [false], [true], [false], false);
        let after_mid_fault = agg(false, [true], [true], [false], true);
        eqs!(
            after_clean_comp => F { compute_fault: false, timed_out: true, traversal: false },
            after_mid_fault => F { compute_fault: true, timed_out: true, traversal: true },
            gr(true, false, false, false, false, after_clean_comp.compute_fault,
                after_clean_comp.traversal) => GR::Quarantine { kill: true },
            gr(true, false, false, false, false, after_mid_fault.compute_fault,
                after_mid_fault.traversal) => GR::Quarantine { kill: true },
        );
    }

    #[test] fn test_g17p_progress_rule_j700_row() {
        use fw::{g17p_progress_verdict as verdict, Progress};
        let (inn, hang, both) = (stamp_slot!(1), stamp_slot!(3), (1u64 << 5) | (1u64 << 6));
        let (inn3, hang3) = ([7_093_672_330u64, 0], [7_093_793_734u64, 0]);
        let ((_, si1), (_, sh1)) = (ok!(g17p_push_r(&inn, &inn3)), ok!(g17p_push_r(&hang, &hang3)));
        eqs!(
            inn.running_start() => Some(7_093_672_330), hang.running_start() => Some(7_093_793_734),
            verdict([
                (5, 7_093_672_330, inn.running_before(2), inn.vm_failed()),
                (6, 7_093_793_734, hang.running_before(2), hang.vm_failed()),
            ]) => Some(Progress { suspects: both, guilty: 0, failed: 0 }),
        );
        inn.note_running(2); hang.note_running(2);
        eqs!(inn.mark_g17p_restart(false) => (1, 0), hang.mark_g17p_restart(false) => (1, 0),
            inn.retire_hardirq(si1, 1) => 1, hang.retire_hardirq(sh1, 1) => 1);
        checks!(inn.running_before(3) && hang.running_before(3));
        let (frame, inn4, hang4) = ([100u64, 200], [7_096_786_816u64, 0], [7_096_782_320u64, 0]);
        let (_, si2) = ok!(g17p_push_r(&inn, &frame));
        eqs!(inn.retire_hardirq(si2, 1) => 1);
        checks!(!inn.running_before(3));
        let _ = (ok!(g17p_push_r(&inn, &inn4)), ok!(g17p_push_r(&hang, &hang4)));
        eqs!(verdict([
            (5, 7_096_786_816, inn.running_before(3), inn.vm_failed()),
            (6, 7_096_782_320, hang.running_before(3), hang.vm_failed()),
        ]) => Some(Progress { suspects: both, guilty: 1u64 << 6, failed: 0 }), verdict([]) => None);
    }

    #[test] fn test_g17p_progress_rule_slow_innocent() {
        use fw::{g17p_progress_verdict as verdict, Progress};
        let (slot, first, second) = (stamp_slot!(1), [7_093_672_330u64, 0], [7_096_786_816u64, 0]);
        let (_, s1) = ok!(g17p_push_r(&slot, &first));
        checks!(!slot.running_before(7));
        slot.note_running(7);
        eqs!(slot.mark_g17p_restart(false) => (1, 0), slot.retire_hardirq(s1, 1) => 1);
        let (_, s2) = ok!(g17p_push_r(&slot, &second));
        checks!(slot.running_before(8), !slot.running_before(9));
        eqs!(verdict([(5, 7_096_786_816, slot.running_before(8), false)])
            => Some(Progress { suspects: 1u64 << 5, guilty: 1u64 << 5, failed: 0 }));
        slot.note_running(8);
        eqs!(slot.mark_g17p_restart(false) => (1, 0), slot.retire_hardirq(s2, 1) => 1);
        checks!(!slot.running_before(10), !slot.vm_failed());
        eqs!(verdict([(5, 7_093_672_330, true, false), (6, 7_096_786_816, false, true)]) => Some(
            Progress { suspects: (1u64 << 5) | (1u64 << 6), guilty: 1u64 << 6, failed: 1u64 << 6 }
        ));
    }

    #[test] fn test_g17p_progress_rule_shared_starved() {
        use fw::{g17p_progress_verdict as verdict, progress_verdict, Progress};
        let (inn, hang, both) = (stamp_slot!(1), stamp_slot!(3), (1u64 << 5) | (1u64 << 6));
        let (inn3, hang3) = ([7_954_544_260u64, 0], [7_954_616_411u64, 0]);
        let ((_, si1), (_, sh1)) = (ok!(g17p_push_r(&inn, &inn3)), ok!(g17p_push_r(&hang, &hang3)));
        eqs!(verdict([
            (5, 7_954_544_260, inn.running_before(2), inn.vm_failed()),
            (6, 7_954_616_411, hang.running_before(2), hang.vm_failed()),
        ]) => Some(Progress { suspects: both, guilty: 0, failed: 0 }));
        inn.note_running(2); hang.note_running(2);
        eqs!(inn.mark_g17p_restart(false) => (1, 0), hang.mark_g17p_restart(false) => (1, 0),
            inn.retire_hardirq(si1, 1) => 1, hang.retire_hardirq(sh1, 1) => 1);
        let (inn4, hang4) = ([7_957_654_729u64, 0], [7_957_653_557u64, 0]);
        let _ = (ok!(g17p_push_r(&inn, &inn4)), ok!(g17p_push_r(&hang, &hang4)));
        checks!(inn.running_before(3) && hang.running_before(3));
        eqs!(
            progress_verdict([(5, true, false), (6, true, false)]).map(|p| p.guilty) => Some(both),
            verdict([
                (5, 7_957_654_729, inn.running_before(3), inn.vm_failed()),
                (6, 7_957_653_557, hang.running_before(3), hang.vm_failed()),
            ]) => Some(Progress { suspects: both, guilty: 1u64 << 6, failed: 0 }),
            verdict([(6, 7_911_553_213, true, false)]).map(|p| p.guilty) => Some(1u64 << 6),
            verdict([(5, 7_957_653_557, true, false), (6, 7_957_654_729, true, false)])
                .map(|p| p.guilty) => Some(1u64 << 5),
        );
    }

    #[test] fn test_g17p_restart_marks() {
        use fence::G17pFront;
        let slot = stamp_slot!(11);
        let (done, hung, unrun, mut later) = ([100u64, 200], [300u64, 0], [0u64; 2], [0u64; 2]);
        let ((f1, s1), (f2, _)) = (ok!(g17p_push_r(&slot, &done)), ok!(g17p_push_r(&slot, &hung)));
        let (f3, _) = ok!(g17p_push_r(&slot, &later));
        let (f4, s4) = ok!(g17p_push_r(&slot, &unrun));
        eqs!(slot.running_start() => Some(300), slot.g17p_front() => Some(G17pFront::Started));
        slot.note_collateral();
        eqs!(slot.mark_g17p_restart(false) => (1, 2), slot.running_start() => None,
            slot.g17p_front() => Some(G17pFront::Unstarted), slot.retire_hardirq(s1, 1) => 2,
            (sksm_fence_err(&f1), sksm_fence_err(&f2)) => (0, ECANCELED.to_errno()));
        checks!(!slot.collateral_before());
        slot.note_collateral(); later = [400, 500]; core::hint::black_box(&later);
        eqs!(slot.retire_hardirq(s4, 1) => 2,
            (sksm_fence_err(&f3), sksm_fence_err(&f4)) => (0, ENODATA.to_errno()));
        checks!(!slot.collateral_before());
        let (f5, _) = ok!(g17p_push_r(&slot, &hung));
        slot.note_collateral(); eqs!(slot.mark_g17p_restart(false) => (1, 0));
        slot.retire_hardirq(s4, 1);
        eqs!(sksm_fence_err(&f5) => ECANCELED.to_errno()); checks!(slot.collateral_before());
        let (f6, _) = ok!(g17p_push_r(&slot, &unrun));
        eqs!(slot.mark_g17p_restart(true) => (1, 0));
        slot.retire_hardirq(s4, 1);
        eqs!(sksm_fence_err(&f6) => EIO.to_errno(), slot.in_flight() => 0);
    }

    #[test] fn test_g17p_replay_decide() {
        use fence::{decide_replay as decide, ReplayDecision as D, ReplayGroup as G};
        const OK: G = G {
            innocent: true, abandoned: true, exhausted: false, ran: false, lost: false,
        };
        const RAN: G = G { abandoned: false, ran: true, ..OK };
        const LOST: G = G { abandoned: false, lost: true, ..OK };
        const GUILTY: G = G { innocent: false, ..OK };
        const LIVE: G = G { abandoned: false, ..OK };
        const EXH: G = G { exhausted: true, ..OK };
        for (set, exp) in [
            (&[OK][..], D::Replay), (&[OK, OK, OK], D::Replay), (&[], D::Refuse),
            (&[GUILTY], D::Refuse), (&[OK, GUILTY], D::Refuse), (&[OK, LIVE], D::Wait),
            (&[LIVE, GUILTY], D::Wait), (&[OK, EXH], D::Refuse), (&[EXH, OK], D::Replay),
            (&[EXH, EXH], D::Replay), (&[OK, OK, RAN, RAN], D::Fail), (&[OK, RAN, OK], D::Fail),
            (&[EXH, RAN], D::Fail), (&[RAN], D::Wait), (&[RAN, OK], D::Wait),
            (&[OK, LOST], D::Fail), (&[LOST, OK], D::Fail), (&[OK, RAN, LIVE], D::Wait),
            (&[OK, RAN, GUILTY], D::Refuse),
        ] { eqs!(decide(set.iter().copied()) => exp); }
        let mut seen = 0;
        eqs!(decide([LIVE, OK, OK].into_iter().inspect(|_| seen += 1)) => D::Wait, seen => 1);
    }

    #[test] fn test_g17p_restart_group() {
        use fence::{restart_group as group, ReplayGroup as G, RestartRecord as R};
        const T: bool = true;
        const F: bool = false;
        let ran = G { innocent: T, ran: T, ..G::default() };
        let ab = G { innocent: T, abandoned: T, ..G::default() };
        let lost = G { innocent: T, lost: T, ..G::default() };
        let live = G { innocent: T, ..G::default() };
        let g = G { innocent: F, ..G::default() };
        let exh = G { exhausted: T, ..ab };
        for (r, ret, kept, fail, rep, exp) in [
            (R::Render([100, 200]), T, T, F, 0, ran), (R::Render([0, 0]), T, T, F, 0, ab),
            (R::Render([7_093_672_330, 0]), T, T, F, 0, lost),
            (R::Render([0, 0]), T, F, F, 0, lost), (R::Render([0, 0]), F, T, F, 0, live),
            (R::Render([0, 0]), T, T, T, 0, g), (R::Compute([10, 20]), T, T, F, 0, ran),
            (R::Compute([5, 5]), T, T, F, 0, ab), (R::Compute([0, 0]), T, T, F, 0, ab),
            (R::Compute([5, 6]), T, T, F, 0, lost), (R::Compute([10, 0]), T, T, F, 0, lost),
            (R::None, T, T, F, 0, lost), (R::Render([0, 0]), T, T, F, fence::MAX_REPLAYS, exh),
        ] { eqs!(group(r, ret, kept, fail, rep) => exp); }
        checks!(!group(R::Render([0, 0]), T, T, F, fence::MAX_REPLAYS - 1).exhausted);
    }

    #[test] fn test_g17p_restart_engines_apart() {
        use fence::{decide_replay, ReplayDecision as D};
        use kernel::dma_fence::RawDmaFence;
        let worker = ok!(shim::Backlog::new(sksm_noop_cb, core::ptr::null_mut()));
        let (mut members, unrun) = (g17p_vec(fence::STAMP_RING_SIZE), [0u64; 2]);
        let (rend, comp) = (worker_slot!(1, worker), worker_slot!(33, worker));
        let ((r1, s1), mut c1_words) = (ok!(g17p_push_r(&rend, &unrun)), [0u64; 2]);
        let (c1, cs1) = ok!(g17p_push_c(&comp, &c1_words));
        comp.set_kick(cs1, 0x301); rend.note_firmware_consumer(&r1); comp.set_producer(cs1, &r1);
        eqs!(rend.mark_g17p_restart(false) => (0, 1), comp.mark_g17p_restart(false) => (0, 1),
            rend.retire_hardirq(s1, 1) => 0);
        c1_words = [10, 20]; core::hint::black_box(&c1_words);
        comp.note_compute_record(0x301, 10, 20);
        eqs!(comp.retire_hardirq(cs1, 1) => 0, g17p_decide(&rend, &mut members) => D::Fail);
        checks!(ok!(members.first()).group.lost); rend.abort_all(ENODATA);
        eqs!(sksm_fence_err(&r1) => ENODATA.to_errno(),
            g17p_decide(&comp, &mut members) => D::Wait);
        checks!(ok!(members.first()).group.ran); comp.release_kept(ok!(members.first()).published, false);
        checks!(shim::fence_is_signaled(c1.raw()));
        eqs!(sksm_fence_err(&c1) => ECANCELED.to_errno());
        let (rend, comp) = (worker_slot!(3, worker), worker_slot!(34, worker));
        let ((r2, s2), mut c2_words) = (ok!(g17p_push_r(&rend, &unrun)), [0u64; 2]);
        let (c2, cs2) = ok!(g17p_push_c(&comp, &c2_words)); comp.set_kick(cs2, 0x302);
        let (r3, s3) = ok!(g17p_push_r(&rend, &unrun));
        eqs!(rend.mark_g17p_restart(false) => (0, 2), comp.mark_g17p_restart(false) => (0, 1),
            rend.retire_hardirq(s2, 1) => 0, rend.retire_hardirq(s3, 1) => 0);
        c2_words = [30, 40]; core::hint::black_box(&c2_words);
        comp.note_compute_record(0x302, 30, 40); eqs!(comp.retire_hardirq(cs2, 1) => 0);
        let mut joint = g17p_vec(2 * fence::STAMP_RING_SIZE);
        rend.restart_set(&mut joint, false); comp.restart_set(&mut joint, false);
        joint.sort_unstable_by_key(|m| m.published);
        eqs!(decide_replay(joint.iter().map(|m| m.group)) => D::Fail,
            g17p_decide(&rend, &mut members) => D::Replay,
            g17p_decide(&comp, &mut members) => D::Wait);
        comp.release_kept(ok!(members.first()).published, false); eqs!(sksm_fence_err(&c2) => 0);
        checks!(!shim::fence_is_signaled(r2.raw()) && !shim::fence_is_signaled(r3.raw()));
        rend.abort_all(ENODATA);
    }

    #[test] fn test_g17p_restart_hold_and_replay() {
        use fence::{FwTimes, Parked, ReplayDecision as D};
        use kernel::dma_fence::RawDmaFence;
        let worker = ok!(shim::Backlog::new(sksm_noop_cb, core::ptr::null_mut()));
        let slot = worker_slot!(1, worker);
        let sig = |f: &kernel::dma_fence::Fence| shim::fence_is_signaled(f.raw());
        let (mut members, mut parked) =
            (g17p_vec(fence::STAMP_RING_SIZE), g17p_vec::<Parked>(fence::STAMP_RING_SIZE));
        let (unrun, mut first) = ([0u64; 2], [0u64; 2]);
        let replay = |p: &Parked, rep, buf: &[u64; 2]| {
            let mut pr = slot.prepare_replay(&p.fence, false, rep, p.watch);
            Value::value(slot.push_full(&mut pr, None, FwTimes::G17pRender(buf.as_ptr())))
        };
        let (f1, _) = ok!(g17p_push_r(&slot, &first));
        let (f2, s2) = ok!(g17p_push_r(&slot, &unrun));
        eqs!(slot.mark_g17p_restart(false) => (0, 2)); checks!(slot.kept_since().is_some());
        eqs!(slot.retire_hardirq(s2, 1) => 0);
        checks!(!sig(&f1) && !sig(&f2));
        eqs!(g17p_decide(&slot, &mut members) => D::Replay);
        slot.take_set(&mut parked);
        let p1 = ok!(parked.first());
        eqs!(slot.in_flight() => 0, parked.len() => 2, p1.fence.raw() => f1.raw());
        checks!(slot.kept_since().is_none());
        first = [100, 200]; core::hint::black_box(&first);
        let (again, s3) = ok!(replay(p1, p1.replays + 1, &first));
        eqs!(again.raw() => f1.raw()); checks!(slot.attach_timestamps(s3, None).is_none());
        eqs!(slot.retire_hardirq(s3, 1) => 1, sksm_fence_err(&f1) => 0); checks!(sig(&f1));

        let (fx, sx) = ok!(g17p_push_r(&slot, &unrun));
        eqs!(slot.mark_g17p_restart(false) => (0, 1), slot.retire_hardirq(sx, 1) => 0);
        let mut taken: KVec<Parked> = g17p_vec(fence::STAMP_RING_SIZE);
        slot.take_set(&mut taken);
        let (again, sy) = ok!(replay(ok!(taken.first()), fence::MAX_REPLAYS, &unrun));
        eqs!(again.raw() => fx.raw(), slot.mark_g17p_restart(false) => (0, 1),
            slot.retire_hardirq(sy, 1) => 0, g17p_decide(&slot, &mut members) => D::Replay);
        checks!(ok!(members.first()).group.exhausted);
        slot.abort_all(ENODATA); eqs!(sksm_fence_err(&fx) => ENODATA.to_errno());

        let p2 = ok!(parked.get(1));
        let (_, s4) = ok!(replay(p2, p2.replays + 1, &unrun));
        checks!(slot.rollback(s4, EIO), !sig(&f2));
        p2.fence.set_error(ENODATA); p2.fence.signal();
        eqs!(sksm_fence_err(&f2) => ENODATA.to_errno());

        let mut later = [0u64; 2];
        let (f5, s5) = ok!(g17p_push_r(&slot, &later));
        eqs!(slot.mark_g17p_restart(false) => (0, 1));
        later = [100, 200]; core::hint::black_box(&later);
        eqs!(slot.retire_hardirq(s5, 1) => 0, g17p_decide(&slot, &mut members) => D::Wait);
        slot.release_kept(ok!(members.first()).published, false);
        checks!(sig(&f5)); eqs!(sksm_fence_err(&f5) => 0);

        let mut ran = [0u64; 2];
        let ((f6, _), (f7, s7)) = (ok!(g17p_push_r(&slot, &unrun)), ok!(g17p_push_r(&slot, &ran)));
        eqs!(slot.mark_g17p_restart(false) => (0, 2));
        ran = [100, 200]; core::hint::black_box(&ran);
        eqs!(slot.retire_hardirq(s7, 1) => 0, g17p_decide(&slot, &mut members) => D::Fail);
        slot.abort_all(ENODATA);
        eqs!(sksm_fence_err(&f6) => ENODATA.to_errno(), sksm_fence_err(&f7) => ENODATA.to_errno());

        let (comp, zero, started) = (worker_slot!(44, worker), [5u64, 5], [10u64, 20]);
        let (c1, cs1) = ok!(g17p_push_c(&comp, &started));
        let (c2, _) = ok!(g17p_push_c(&comp, &zero));
        eqs!(comp.mark_g17p_restart(false) => (1, 1)); comp.retire_hardirq(cs1, 1);
        eqs!(sksm_fence_err(&c1) => ECANCELED.to_errno()); checks!(!sig(&c2));
        comp.fail_kept_compute(ECANCELED); eqs!(sksm_fence_err(&c2) => ECANCELED.to_errno());
        slot.set_replay_worker(core::ptr::null_mut());
        comp.set_replay_worker(core::ptr::null_mut()); drop(worker);
    }

    #[test] fn test_g17p_recovery_table_cancel_parse() {
        use kernel::sync::Arc;
        use fw::{
            apply_g17p_recovery_records, decode_g17p_recovery_record, G17pRecoveryRecord as Rec,
            G17P_RECOVERY_CANCELLED, G17P_RECOVERY_VALID,
        };
        /* Real T6041 26B123 recovery-table encodings: guilty+cancelled, cancelled, TA-qid cancelled. */
        eqs!(
            decode_g17p_recovery_record(0x157, 0x6565_6600)
                => Rec::Listed { qid: 21, stamp_seq: 0x65_6566, cancelled: true },
            decode_g17p_recovery_record(0x155, 0x6565_6700)
                => Rec::Listed { qid: 21, stamp_seq: 0x65_6567, cancelled: true },
            decode_g17p_recovery_record(0x1cd, 0x780e_3800)
                => Rec::Listed { qid: 28, stamp_seq: 0x78_0e38, cancelled: true },
            decode_g17p_recovery_record(G17P_RECOVERY_VALID | (28 << 4), 0x780e_3900)
                => Rec::Listed { qid: 28, stamp_seq: 0x78_0e39, cancelled: false },
            decode_g17p_recovery_record(0, 0x780e_3a00) => Rec::End
        );

        struct MockSlot {
            slot: Arc<fence::StampSlot>,
            aux_qid: u32,
            reg_gen: u64,
        }
        let unrun = [0u64; 2];
        let s29 = stamp_slot!(29);
        let s25 = stamp_slot!(25);
        let s27 = stamp_slot!(27);
        let s28_new = stamp_slot!(28);
        let s31 = stamp_slot!(31);
        let (_, r29_a) = ok!(g17p_push_r(&s29, &unrun));
        let (_, r29_b) = ok!(g17p_push_r(&s29, &unrun));
        let (_, r29_c) = ok!(g17p_push_r(&s29, &unrun));
        let (_, r25_a) = ok!(g17p_push_r(&s25, &unrun));
        let (_, r27_a) = ok!(g17p_push_r(&s27, &unrun));
        let (_, r28_new) = ok!(g17p_push_r(&s28_new, &unrun));
        let (_, r31_a) = ok!(g17p_push_r(&s31, &unrun));
        let mut slots: [Option<MockSlot>; 32] = [const { None }; 32];
        /* fault_gen = 3, recov_before (sampled after kick-gate drain) = 5. */
        slots[29] = Some(MockSlot { slot: s29.clone(), aux_qid: 28, reg_gen: 1 });
        slots[25] = Some(MockSlot { slot: s25.clone(), aux_qid: 24, reg_gen: 1 });
        /* Registered after fault_gen (3) but before recov_before (5): MUST match. */
        slots[27] = Some(MockSlot { slot: s27.clone(), aux_qid: 26, reg_gen: 4 });
        /* Newer slot reusing primary qid 28 at reg_gen >= recov_before: must be skipped so
         * TA qid 28 falls back to older slots[29] (aux_qid = 28, reg_gen = 1). */
        slots[28] = Some(MockSlot { slot: s28_new.clone(), aux_qid: u32::MAX, reg_gen: 6 });
        /* Registered at reg_gen == recov_before (5): must not match records from before recovery. */
        slots[31] = Some(MockSlot { slot: s31.clone(), aux_qid: 30, reg_gen: 5 });

        let mk = |qid: u32, cancelled: bool| {
            G17P_RECOVERY_VALID | (if cancelled { G17P_RECOVERY_CANCELLED } else { 0 }) | (qid << 4)
        };
        let records = [
            /* TA qid 28 skips newer slots[28] (reg_gen = 6) and matches slots[29] (aux_qid = 28). */
            (mk(28, true) | 0x8, (r29_a as u32) << 8),
            /* Duplicate record on FS qid 29 for the same stamp is idempotent (not double-counted). */
            (mk(29, true), (r29_a as u32) << 8),
            /* FS qid 29 matches slots[29] directly. */
            (mk(29, true), (r29_b as u32) << 8),
            /* VALID without CANCELLED must not mark r29_c cancelled. */
            (mk(28, false), (r29_c as u32) << 8),
            /* TA qid 24 matches slots[25] (aux_qid = 24). */
            (mk(24, true), (r25_a as u32) << 8),
            /* Slot registered between fault_gen and recov_before matches via TA qid 26. */
            (mk(26, true), (r27_a as u32) << 8),
            /* Reused slot with reg_gen >= recov_before must be ignored. */
            (mk(31, true), (r31_a as u32) << 8),
            /* First invalid record terminates the G17P packed walk. */
            (0, 0),
            /* Leftover entry past the first invalid record must not be parsed. */
            (mk(28, true), (r29_c as u32) << 8),
        ];
        let mut seen = 0usize;
        let (listed, cancelled) = apply_g17p_recovery_records(
            records,
            &slots,
            5,
            |e| e.reg_gen,
            |e| e.aux_qid,
            |e, seq| e.slot.note_recovery_cancelled(seq),
            |_, _, _| seen += 1,
        );
        eqs!(listed => 7, seen => 7, cancelled => 4);

        /* Verify exact cancellation states on all five slots without advancing user_stamp. */
        let worker = ok!(shim::Backlog::new(sksm_noop_cb, core::ptr::null_mut()));
        for sl in [&s29, &s25, &s27, &s28_new, &s31] { sl.set_replay_worker(worker.as_raw()); }
        eqs!(s29.mark_g17p_restart(false) => (0, 3), s25.mark_g17p_restart(false) => (0, 1),
            s27.mark_g17p_restart(false) => (0, 1), s28_new.mark_g17p_restart(false) => (0, 1),
            s31.mark_g17p_restart(false) => (0, 1));
        let mut members = g17p_vec(fence::STAMP_RING_SIZE);
        /* s29 has [cancelled, cancelled, NOT cancelled] -> Wait (r29_c still live). */
        eqs!(g17p_decide(&s29, &mut members) => fence::ReplayDecision::Wait);
        checks!(members[0].group.abandoned, members[1].group.abandoned, !members[2].group.abandoned);
        /* s25 and s27 have [cancelled] -> Replay without any user_stamp advance. */
        eqs!(g17p_decide(&s25, &mut members) => fence::ReplayDecision::Replay,
            g17p_decide(&s27, &mut members) => fence::ReplayDecision::Replay);
        /* s28_new (reg_gen 6) and s31 (reg_gen 5) had reg_gen >= recov_before -> still Wait. */
        eqs!(g17p_decide(&s28_new, &mut members) => fence::ReplayDecision::Wait,
            g17p_decide(&s31, &mut members) => fence::ReplayDecision::Wait);
        checks!(!s28_new.has_recovery_cancelled(), !s31.has_recovery_cancelled(), r28_new != 0);

        for sl in [&s29, &s25, &s27, &s28_new, &s31] {
            sl.set_replay_worker(core::ptr::null_mut());
            sl.abort_all(ECANCELED);
        }
        drop(worker);
    }

    #[test] fn test_g17p_recovery_stampless_cancel_settles() {
        use fence::{FwTimes, Parked, ReplayDecision as D};
        use kernel::dma_fence::RawDmaFence;
        let worker = ok!(shim::Backlog::new(sksm_noop_cb, core::ptr::null_mut()));
        let slot = worker_slot!(29, worker);
        let sig = |f: &kernel::dma_fence::Fence| shim::fence_is_signaled(f.raw());
        let mut members = g17p_vec(fence::STAMP_RING_SIZE);
        let mut parked = g17p_vec::<Parked>(fence::STAMP_RING_SIZE);
        let unrun = [0u64; 2];

        /* (1) Stampless cancelled kept renders settle to Replay without user_stamp advancing. */
        let (f1, s1) = ok!(g17p_push_r(&slot, &unrun));
        slot.set_kick(s1, 0x200_0000_0010);
        let (f2, s2) = ok!(g17p_push_r(&slot, &unrun));
        slot.set_kick(s2, 0x200_0000_0011);
        eqs!(slot.mark_g17p_restart(false) => (0, 2), slot.surviving_kick() => Some(0x200_0000_0011),
            g17p_decide(&slot, &mut members) => D::Wait);
        checks!(slot.note_recovery_cancelled(s1 as u32), !slot.note_recovery_cancelled(s1 as u32));
        /* Only s1 cancelled so far -> s2 still live -> Wait. */
        eqs!(g17p_decide(&slot, &mut members) => D::Wait,
            slot.surviving_kick() => Some(0x200_0000_0011));
        checks!(slot.note_recovery_cancelled(s2 as u32));
        /* Before firmware drains the item ring (done != prod), must stay Wait + waiting_ring_drain. */
        eqs!(g17p_decide_undrained(&slot, &mut members) => D::Wait);
        checks!(ok!(members.first()).waiting_ring_drain, !ok!(members.first()).group.abandoned);
        /* Once item ring is drained -> Replay without user_stamp advancing; surviving_kick/front cleared. */
        eqs!(g17p_decide(&slot, &mut members) => D::Replay, slot.surviving_kick() => None,
            slot.running_start() => None, slot.g17p_front() => None);
        /* retire_hardirq with stale user_stamp holds kept entries for settle_engine, not failing. */
        eqs!(slot.retire_hardirq(0, 1) => 0);
        checks!(!sig(&f1) && !sig(&f2));
        slot.take_set(&mut parked);
        eqs!(slot.in_flight() => 0, parked.len() => 2);
        checks!(slot.settled_unfinished(s2));
        /* Replayed command starts fresh (recovery_cancelled cleared) and completes normally. */
        let mut done = [100u64, 200];
        let p1 = ok!(parked.first());
        let mut pr = slot.prepare_replay(&p1.fence, false, p1.replays + 1, p1.watch);
        let (again, s3) = ok!(slot.push_full(&mut pr, None, FwTimes::G17pRender(done.as_ptr())));
        eqs!(again.raw() => f1.raw(), slot.retire_hardirq(s3, 1) => 1, sksm_fence_err(&f1) => 0);
        checks!(sig(&f1));
        ok!(parked.get(1)).fence.set_error(ECANCELED);
        ok!(parked.get(1)).fence.signal();
        done = [0, 0]; core::hint::black_box(&done);

        /* (2) Late ticks becoming visible on a recovery-cancelled entry must Fail (never ran/replay). */
        let mut late = [0u64; 2];
        let (f_late, s_late) = ok!(g17p_push_r(&slot, &late));
        eqs!(slot.mark_g17p_restart(false) => (0, 1));
        checks!(slot.note_recovery_cancelled(s_late as u32));
        late = [500, 600]; core::hint::black_box(&late);
        eqs!(g17p_decide(&slot, &mut members) => D::Fail);
        checks!(ok!(members.first()).group.lost, !ok!(members.first()).group.ran);
        slot.abort_all(ENODATA);
        eqs!(sksm_fence_err(&f_late) => ENODATA.to_errno());

        /* (3) Firmware consumer on a recovery-cancelled render forces Fail (never Replay). */
        let (f_cons, s_cons) = ok!(g17p_push_r(&slot, &unrun));
        slot.note_firmware_consumer(&f_cons);
        eqs!(slot.mark_g17p_restart(false) => (0, 1));
        checks!(slot.note_recovery_cancelled(s_cons as u32));
        eqs!(g17p_decide(&slot, &mut members) => D::Fail);
        slot.abort_all(ENODATA);
        eqs!(sksm_fence_err(&f_cons) => ENODATA.to_errno());

        /* (4) Refuse (cancelled entry ahead of a failed entry) settles via release_kept without hanging. */
        let started = [700u64, 0];
        let ((f_ref1, s_ref1), (f_ref2, _)) =
            (ok!(g17p_push_r(&slot, &unrun)), ok!(g17p_push_r(&slot, &started)));
        eqs!(slot.mark_g17p_restart(false) => (1, 1));
        checks!(slot.note_recovery_cancelled(s_ref1 as u32));
        eqs!(g17p_decide(&slot, &mut members) => D::Refuse);
        slot.release_kept(u64::MAX, true);
        eqs!(slot.in_flight() => 0, sksm_fence_err(&f_ref1) => ECANCELED.to_errno(),
            sksm_fence_err(&f_ref2) => ECANCELED.to_errno());
        checks!(slot.settled_unfinished(s_ref1));

        /* (5) Non-kept entry ([start, end] already set) listed cancelled retires immediately as ECANCELED,
         * without prematurely advancing settled_unfinished before ring drain is confirmed. */
        let finished = [800u64, 900];
        let (f_fin, s_fin) = ok!(g17p_push_r(&slot, &finished));
        eqs!(slot.mark_g17p_restart(false) => (0, 0));
        checks!(slot.note_recovery_cancelled(s_fin as u32));
        eqs!(slot.retire_hardirq(0, 1) => 1, sksm_fence_err(&f_fin) => ECANCELED.to_errno());
        checks!(!slot.settled_unfinished(s_fin));

        /* (6) Closed worker (null) retires a stampless cancelled entry immediately as ECANCELED. */
        let (f_cls, s_cls) = ok!(g17p_push_r(&slot, &unrun));
        eqs!(slot.mark_g17p_restart(false) => (0, 1));
        checks!(slot.note_recovery_cancelled(s_cls as u32));
        slot.set_replay_worker(core::ptr::null_mut());
        eqs!(slot.retire_hardirq(0, 1) => 1, sksm_fence_err(&f_cls) => ECANCELED.to_errno());
        checks!(!slot.settled_unfinished(s_cls));
        drop(worker);
    }

    #[test] fn test_g17p_recovery_non_cancelled_waits_and_preserves_order() {
        use fence::ReplayDecision as D;
        use kernel::dma_fence::RawDmaFence;
        let worker = ok!(shim::Backlog::new(sksm_noop_cb, core::ptr::null_mut()));
        let slot = worker_slot!(25, worker);
        let sig = |f: &kernel::dma_fence::Fence| shim::fence_is_signaled(f.raw());
        let mut members = g17p_vec(fence::STAMP_RING_SIZE);
        let unrun = [0u64; 2];

        /* (1) Non-cancelled kept render waits until user_stamp covers it, then retires OK if it ran. */
        let mut live = [0u64; 2];
        let (f1, s1) = ok!(g17p_push_r(&slot, &live));
        eqs!(slot.mark_g17p_restart(false) => (0, 1), g17p_decide(&slot, &mut members) => D::Wait);
        checks!(!sig(&f1));
        live = [100, 200]; core::hint::black_box(&live);
        eqs!(slot.retire_hardirq(s1, 1) => 0, g17p_decide(&slot, &mut members) => D::Wait);
        checks!(ok!(members.first()).group.ran);
        slot.release_kept(ok!(members.first()).published, false);
        checks!(sig(&f1)); eqs!(sksm_fence_err(&f1) => 0);

        /* (2) Cancelled predecessor + non-cancelled successor that later runs: must Fail (OkIsRight). */
        let mut succ = [0u64; 2];
        let ((f2, s2), (f3, s3)) =
            (ok!(g17p_push_r(&slot, &unrun)), ok!(g17p_push_r(&slot, &succ)));
        eqs!(slot.mark_g17p_restart(false) => (0, 2));
        checks!(slot.note_recovery_cancelled(s2 as u32));
        /* Before s3's user_stamp advances: s2 is abandoned, s3 is still live -> Wait. */
        eqs!(g17p_decide(&slot, &mut members) => D::Wait);
        /* s3 runs and advances user_stamp -> [abandoned, ran] -> Fail so s3 never reports OK. */
        succ = [300, 400]; core::hint::black_box(&succ);
        eqs!(slot.retire_hardirq(s3, 1) => 0, g17p_decide(&slot, &mut members) => D::Fail);
        slot.abort_all(ENODATA);
        eqs!(sksm_fence_err(&f2) => ENODATA.to_errno(), sksm_fence_err(&f3) => ENODATA.to_errno());

        slot.set_replay_worker(core::ptr::null_mut());
        drop(worker);
    }

    #[test] fn test_g17p_recovery_compute_wrap_and_multi_restart() {
        use fence::{FwTimes, Parked, ReplayDecision as D};
        use kernel::dma_fence::RawDmaFence;
        let worker = ok!(shim::Backlog::new(sksm_noop_cb, core::ptr::null_mut()));
        let sig = |f: &kernel::dma_fence::Fence| shim::fence_is_signaled(f.raw());
        let mut members = g17p_vec(fence::STAMP_RING_SIZE);
        let mut parked = g17p_vec::<Parked>(fence::STAMP_RING_SIZE);
        let unrun = [0u64; 2];

        /* (1) Cancelled compute: drained settles to Replay; undrained exposes both waiting_ring_drain
         * and kept_compute, and fail_kept_recovery_cancelled fails it without bumping settled_unfinished. */
        let comp = worker_slot!(44, worker);
        let (fc1, sc1) = ok!(g17p_push_c(&comp, &unrun));
        eqs!(comp.mark_g17p_restart(false) => (0, 1));
        checks!(comp.note_recovery_cancelled(sc1 as u32), comp.has_recovery_cancelled());
        eqs!(g17p_decide_undrained(&comp, &mut members) => D::Wait);
        checks!(ok!(members.first()).waiting_ring_drain, ok!(members.first()).kept_compute);
        eqs!(g17p_decide(&comp, &mut members) => D::Replay);
        comp.take_set(&mut parked);
        checks!(!comp.has_recovery_cancelled(), comp.settled_unfinished(sc1));
        let p_c1 = ok!(parked.first());
        let mut pr = comp.prepare_replay(&p_c1.fence, true, p_c1.replays + 1, p_c1.watch);
        let (again_c, sc1_rep) = ok!(comp.push_full(&mut pr, None, FwTimes::G17pCompute([0; 2])));
        comp.set_ticks(sc1_rep, unrun.as_ptr());
        eqs!(again_c.raw() => fc1.raw());
        /* Second restart on the replayed compute, undrained: timeout fallback fails it cleanly. */
        eqs!(comp.mark_g17p_restart(false) => (0, 1));
        checks!(comp.note_recovery_cancelled(sc1_rep as u32), comp.has_recovery_cancelled());
        eqs!(g17p_decide_undrained(&comp, &mut members) => D::Wait);
        comp.fail_kept_recovery_cancelled(ECANCELED);
        eqs!(comp.in_flight() => 0, sksm_fence_err(&fc1) => ECANCELED.to_errno());
        checks!(sig(&fc1), !comp.has_recovery_cancelled(), !comp.settled_unfinished(sc1_rep));
        parked.clear();

        /* (2) 24-bit stamp wraparound across 0x00ff_ffff -> 0x0100_0000 (masked seq == 0). */
        let wrap = worker_slot!(21, worker);
        wrap.set_base(0x00ff_fffe);
        let ((fw1, sw1), (fw2, sw2)) =
            (ok!(g17p_push_r(&wrap, &unrun)), ok!(g17p_push_r(&wrap, &unrun)));
        eqs!(sw1 => 0x00ff_ffff, sw2 => 0x0100_0000, wrap.mark_g17p_restart(false) => (0, 2));
        let rec1 = fw::decode_g17p_recovery_record(
            fw::G17P_RECOVERY_VALID | fw::G17P_RECOVERY_CANCELLED | (21 << 4),
            0xffff_ff00,
        );
        let rec2 = fw::decode_g17p_recovery_record(
            fw::G17P_RECOVERY_VALID | fw::G17P_RECOVERY_CANCELLED | (21 << 4),
            0x0000_0000,
        );
        eqs!(
            rec1 => fw::G17pRecoveryRecord::Listed { qid: 21, stamp_seq: 0x00ff_ffff, cancelled: true },
            rec2 => fw::G17pRecoveryRecord::Listed { qid: 21, stamp_seq: 0x0000_0000, cancelled: true }
        );
        checks!(wrap.note_recovery_cancelled(0x00ff_ffff), wrap.note_recovery_cancelled(0x0000_0000));
        eqs!(g17p_decide(&wrap, &mut members) => D::Replay);
        wrap.abort_all(ECANCELED);
        checks!(sig(&fw1), sig(&fw2), !wrap.has_recovery_cancelled());

        /* (3) Two consecutive restarts with recovery-table records before settling: first restart
         * cancels r1 (r2 still live), second restart cancels r2 -> both settle to Replay cleanly. */
        let multi = worker_slot!(23, worker);
        let ((fm1, sm1), (fm2, sm2)) =
            (ok!(g17p_push_r(&multi, &unrun)), ok!(g17p_push_r(&multi, &unrun)));
        eqs!(multi.mark_g17p_restart(false) => (0, 2));
        checks!(multi.note_recovery_cancelled(sm1 as u32), multi.has_recovery_cancelled());
        eqs!(g17p_decide(&multi, &mut members) => D::Wait);
        /* Second restart while still kept: sm1 remains marked cancelled; sm2 now cancelled too. */
        eqs!(multi.mark_g17p_restart(false) => (0, 2));
        checks!(!multi.note_recovery_cancelled(sm1 as u32), multi.note_recovery_cancelled(sm2 as u32));
        eqs!(g17p_decide(&multi, &mut members) => D::Replay);
        multi.abort_all(ECANCELED);
        checks!(sig(&fm1), sig(&fm2), !multi.has_recovery_cancelled());

        for sl in [&comp, &wrap, &multi] { sl.set_replay_worker(core::ptr::null_mut()); }
        drop(worker);
    }

    #[test] fn test_g17p_recovery_cancelled_producer_waits() {
        use kernel::dma_fence::RawDmaFence;
        use queue::{
            g17p_uncovered_compute_fence, g17p_uncovered_kick_fence, g17p_uncovered_render_fence,
            next_wait_gated, CompThrough, ComputeMark, RenderMark, Through,
        };
        let worker = ok!(shim::Backlog::new(sksm_noop_cb, core::ptr::null_mut()));
        let rend = worker_slot!(29, worker);
        let comp = worker_slot!(44, worker);
        let unrun = [0u64; 2];

        /* (1) Mixed [R1 live (k1), R2 recovery-cancelled (k2)] on render slot:
         * surviving_kick() drops to k1, so a compute targeting R2 (k2 > k1) MUST get host wait
         * on f_r2, while a compute targeting R1 (k1 <= k1) still uses the firmware wait (None). */
        let (k1, k2) = (0x200_0000_0010u64, 0x200_0000_0011u64);
        let (f_r1, s_r1) = ok!(g17p_push_r(&rend, &unrun));
        rend.set_kick(s_r1, k1);
        let (f_r2, s_r2) = ok!(g17p_push_r(&rend, &unrun));
        rend.set_kick(s_r2, k2);
        eqs!(rend.mark_g17p_restart(false) => (0, 2));
        checks!(rend.note_recovery_cancelled(s_r2 as u32), rend.has_recovery_cancelled());
        let last_fs = queue::surviving_kick(Some((29, k2)), rend.surviving_kick());
        eqs!(last_fs => Some((29, k1)));
        let m1 = RenderMark { seq: 1, kick: k1, stamp: s_r1, pair: 0, initbm: false };
        let m2 = RenderMark { seq: 2, kick: k2, stamp: s_r2, pair: 0, initbm: false };
        eqs!(
            g17p_uncovered_render_fence(&rend, last_fs, Through::At(m1)).map(|f| f.raw()) => None,
            g17p_uncovered_render_fence(&rend, last_fs, Through::At(m2)).map(|f| f.raw())
                => Some(f_r2.raw()),
            g17p_uncovered_render_fence(&rend, last_fs, Through::Newest).map(|f| f.raw())
                => Some(f_r2.raw()),
            g17p_uncovered_kick_fence(&rend, last_fs, (29, k1), s_r1).map(|f| f.raw()) => None,
            g17p_uncovered_kick_fence(&rend, last_fs, (29, k2), s_r2).map(|f| f.raw())
                => Some(f_r2.raw()),
            g17p_uncovered_kick_fence(&rend, last_fs, (99, k1), s_r1).map(|f| f.raw())
                => Some(f_r1.raw()),
            rend.latest_recovery_cancelled_fence().map(|f| f.raw()) => Some(f_r2.raw())
        );

        /* (2) All-cancelled render slot: surviving_kick() is None; Through::At(m1) also blocks. */
        checks!(rend.note_recovery_cancelled(s_r1 as u32));
        let last_fs_none = queue::surviving_kick(last_fs, rend.surviving_kick());
        eqs!(
            last_fs_none => None,
            g17p_uncovered_render_fence(&rend, last_fs_none, Through::At(m1)).map(|f| f.raw())
                => Some(f_r1.raw()),
            g17p_uncovered_render_fence(&rend, last_fs_none, Through::Nothing).map(|f| f.raw())
                => None,
            g17p_uncovered_kick_fence(&rend, last_fs_none, (29, k1), s_r1).map(|f| f.raw())
                => Some(f_r1.raw())
        );

        /* (3) Cancelled compute slot: surviving_kick() is None; render targeting C1 gets host wait. */
        let (f_c1, s_c1) = ok!(g17p_push_c(&comp, &unrun));
        let kc1 = 0x300_0000_0001u64;
        comp.set_kick(s_c1, kc1);
        eqs!(comp.mark_g17p_restart(false) => (0, 1));
        checks!(comp.note_recovery_cancelled(s_c1 as u32), comp.has_recovery_cancelled());
        let last_comp = queue::surviving_kick(Some((44, kc1)), comp.surviving_kick());
        let cm1 = ComputeMark { seq: 1, kick: kc1, stamp: s_c1, ch: 0 };
        eqs!(
            last_comp => None,
            g17p_uncovered_compute_fence(&comp, last_comp, CompThrough::At(cm1)).map(|f| f.raw())
                => Some(f_c1.raw()),
            g17p_uncovered_compute_fence(&comp, last_comp, CompThrough::Newest).map(|f| f.raw())
                => Some(f_c1.raw()),
            comp.latest_recovery_cancelled_fence().map(|f| f.raw()) => Some(f_c1.raw())
        );

        /* (4) Mixed [R1 cancelled (k1), R2 live (k2)] on BOTH render and compute slots:
         * surviving_kick() stays at k2, but barriers are prefixes so targeting EITHER R1/C1 OR
         * R2/C2 MUST still return a host wait because an earlier entry (stamp <= m.stamp) is
         * recovery-cancelled. */
        let rend_mix = worker_slot!(31, worker);
        let (f_rm1, s_rm1) = ok!(g17p_push_r(&rend_mix, &unrun));
        rend_mix.set_kick(s_rm1, k1);
        let (f_rm2, s_rm2) = ok!(g17p_push_r(&rend_mix, &unrun));
        rend_mix.set_kick(s_rm2, k2);
        eqs!(rend_mix.mark_g17p_restart(false) => (0, 2));
        checks!(rend_mix.note_recovery_cancelled(s_rm1 as u32));
        let last_rm = queue::surviving_kick(Some((31, k2)), rend_mix.surviving_kick());
        let rm1 = RenderMark { seq: 1, kick: k1, stamp: s_rm1, pair: 0, initbm: false };
        let rm2 = RenderMark { seq: 2, kick: k2, stamp: s_rm2, pair: 0, initbm: false };
        eqs!(
            last_rm => Some((31, k2)),
            g17p_uncovered_render_fence(&rend_mix, last_rm, Through::At(rm1)).map(|f| f.raw())
                => Some(f_rm1.raw()),
            g17p_uncovered_render_fence(&rend_mix, last_rm, Through::At(rm2)).map(|f| f.raw())
                => Some(f_rm2.raw()),
            g17p_uncovered_kick_fence(&rend_mix, last_rm, (31, k1), s_rm1).map(|f| f.raw())
                => Some(f_rm1.raw()),
            g17p_uncovered_kick_fence(&rend_mix, last_rm, (31, k2), s_rm2).map(|f| f.raw())
                => Some(f_rm2.raw())
        );

        let comp_mix = worker_slot!(45, worker);
        let (kc2, kc3) = (0x300_0000_0002u64, 0x300_0000_0003u64);
        let (f_cm1, s_cm1) = ok!(g17p_push_c(&comp_mix, &unrun));
        comp_mix.set_kick(s_cm1, kc2);
        let (f_cm2, s_cm2) = ok!(g17p_push_c(&comp_mix, &unrun));
        comp_mix.set_kick(s_cm2, kc3);
        eqs!(comp_mix.mark_g17p_restart(false) => (0, 2));
        checks!(comp_mix.note_recovery_cancelled(s_cm1 as u32));
        let last_cm = queue::surviving_kick(Some((45, kc3)), comp_mix.surviving_kick());
        let cm_a = ComputeMark { seq: 1, kick: kc2, stamp: s_cm1, ch: 0 };
        let cm_b = ComputeMark { seq: 2, kick: kc3, stamp: s_cm2, ch: 0 };
        eqs!(
            last_cm => Some((45, kc3)),
            g17p_uncovered_compute_fence(&comp_mix, last_cm, CompThrough::At(cm_a)).map(|f| f.raw())
                => Some(f_cm1.raw()),
            g17p_uncovered_compute_fence(&comp_mix, last_cm, CompThrough::At(cm_b)).map(|f| f.raw())
                => Some(f_cm2.raw())
        );

        /* (5) g17p_wait_action deadline gating for mixed vs all-cancelled rings:
         * - Mixed render ([live, cancelled] or [cancelled, live]) MUST Watch (never fire the
         *   300 ms drain deadline while live_uncovered is true).
         * - Once live_uncovered clears (e.g. R1 retired after 500 ms), drain_since starts fresh
         *   at now and only times out 300 ms later.
         * - Stale drain_since (< kept_at) resets cleanly on a new restart.
         * - Compute (kept_compute = true) keeps its 300 ms KEPT_COMPUTE_NS deadline from kept_at. */
        use queue::{g17p_wait_action, G17pWaitAction as W};
        const MS: u64 = 1_000_000;
        let mut drain_since = 0u64;
        let kept_at = 1_000 * MS;
        /* Mixed render past 300 ms from kept_at: stays Watch, drain_since stays 0. */
        eqs!(
            g17p_wait_action(true, true, false, kept_at + 500 * MS, kept_at, &mut drain_since)
                => W::Watch,
            drain_since => 0
        );
        /* Live render finishes at kept_at + 500 ms -> drain_since starts fresh at 1500 ms. */
        eqs!(
            g17p_wait_action(true, false, false, kept_at + 500 * MS, kept_at, &mut drain_since)
                => W::PollLater,
            drain_since => kept_at + 500 * MS
        );
        /* 299 ms later: still PollLater; at 300 ms: FailCancelledDrain and resets drain_since. */
        eqs!(
            g17p_wait_action(true, false, false, kept_at + 799 * MS, kept_at, &mut drain_since)
                => W::PollLater,
            g17p_wait_action(true, false, false, kept_at + 800 * MS, kept_at, &mut drain_since)
                => W::FailCancelledDrain,
            drain_since => 0
        );
        /* Stale drain_since from an earlier recovery (< new kept_at) resets rather than firing early. */
        drain_since = 500 * MS;
        eqs!(
            g17p_wait_action(true, false, false, kept_at + 10 * MS, kept_at, &mut drain_since)
                => W::PollLater,
            drain_since => kept_at + 10 * MS
        );
        /* Undrained cancelled compute: PollLater before 300 ms, FailKeptCompute at 300 ms. */
        eqs!(
            g17p_wait_action(true, false, true, kept_at + 299 * MS, kept_at, &mut drain_since)
                => W::PollLater,
            g17p_wait_action(true, false, true, kept_at + 300 * MS, kept_at, &mut drain_since)
                => W::FailKeptCompute,
            drain_since => 0
        );
        /* Verify restart_set sets live_uncovered properly on BOTH mixed render orders. */
        let mut members = g17p_vec(fence::STAMP_RING_SIZE);
        eqs!(g17p_decide_undrained(&rend_mix, &mut members) => fence::ReplayDecision::Wait);
        checks!(
            members[0].waiting_ring_drain, !members[0].live_uncovered,
            !members[1].waiting_ring_drain, members[1].live_uncovered
        );
        /* [live, cancelled] order: live_uncovered on entry 0, waiting_ring_drain on entry 1. */
        let rend_mix2 = worker_slot!(33, worker);
        let ((_, s_lc1), (_, s_lc2)) =
            (ok!(g17p_push_r(&rend_mix2, &unrun)), ok!(g17p_push_r(&rend_mix2, &unrun)));
        eqs!(rend_mix2.mark_g17p_restart(false) => (0, 2));
        checks!(rend_mix2.note_recovery_cancelled(s_lc2 as u32));
        eqs!(g17p_decide_undrained(&rend_mix2, &mut members) => fence::ReplayDecision::Wait);
        checks!(
            !members[0].waiting_ring_drain, members[0].live_uncovered,
            members[1].waiting_ring_drain, !members[1].live_uncovered, s_lc1 != 0
        );

        /* (6) next_wait_gated propagates producer fence error when gate_fails = true (KeepReason::Replay),
         * while preserving non-failing gate semantics when gate_fails = false. */
        let mut waits = KVec::new();
        let mut gate_fail = Some(f_c1.clone());
        let mut gate_nofail = Some(f_c1.clone());
        let (mut failed_yes, mut failed_no) = (false, false);
        eqs!(
            next_wait_gated(&mut gate_fail, true, &mut waits, &mut failed_yes).map(|f| f.raw())
                => Some(f_c1.raw()),
            next_wait_gated(&mut gate_nofail, false, &mut waits, &mut failed_no).map(|f| f.raw())
                => Some(f_c1.raw())
        );
        for sl in [&comp, &rend, &rend_mix, &comp_mix, &rend_mix2] {
            sl.abort_all(ECANCELED);
            sl.set_replay_worker(core::ptr::null_mut());
        }
        eqs!(
            next_wait_gated(&mut gate_fail, true, &mut waits, &mut failed_yes).map(|f| f.raw()) => None,
            next_wait_gated(&mut gate_nofail, false, &mut waits, &mut failed_no).map(|f| f.raw()) => None
        );
        checks!(failed_yes, !failed_no, gate_fail.is_none(), gate_nofail.is_none(),
            !rend.has_recovery_cancelled(), !comp.has_recovery_cancelled(),
            !rend_mix.has_recovery_cancelled(), !comp_mix.has_recovery_cancelled(),
            !rend_mix2.has_recovery_cancelled());

        drop(worker);
    }

    #[test] fn test_g17p_post_reset_forgotten_overlap_fence() {
        use kernel::dma_fence::RawDmaFence;
        use queue::{
            g17p_uncovered_overlap_wait, render_depth, Footprint, LiveRender, RenderLog,
            RenderMark,
        };
        let worker = ok!(shim::Backlog::new(sksm_noop_cb, core::ptr::null_mut()));
        let slot = worker_slot!(33, worker);
        let unrun = [0u64; 2];
        let depth = render_depth(false, 2);
        let mut live = KVVec::new();
        ok!(live.resize(depth, None, GFP_KERNEL));
        let mut log = ok!(RenderLog::new());

        let mk_fp = |start, end, obj| {
            let mut ranges = ring::Attachments {
                ranges: [(0, 0); ring::MAX_ATTACHMENTS],
                count: 1,
            };
            ranges.ranges[0] = (start, end);
            let mut objects = vm::ObjectSpans::empty();
            objects.push(obj, 0, end - start);
            Footprint::with_objects(ranges, objects)
        };
        let fp_a = mk_fp(0x1000, 0x2000, 21);
        let fp_b = mk_fp(0x5000, 0x6000, 22);

        // Pre-reset surviving render R1 (attachment A) on pair 0 was cleared from `live` across
        // reset (`live_forgotten = s1`) with no recovery cancellation and `last_kick = None`.
        let (k1, k2) = (0x200_0000_0100u64, 0x200_0000_0200u64);
        let (_f1, s1) = ok!(g17p_push_r(&slot, &unrun));
        slot.set_kick(s1, k1);
        log.note(RenderMark { seq: 1, kick: k1, stamp: s1, pair: 0, initbm: false });
        let live_forgotten = slot.current_stamp();
        eqs!(live_forgotten => s1);

        // Post-reset disjoint render R2 (attachment B) lands on pair 0 while R1 is still
        // unretired, making `has_live == true` even though R1's footprint is missing.
        let (f2, s2) = ok!(g17p_push_r(&slot, &unrun));
        slot.set_kick(s2, k2);
        log.note(RenderMark { seq: 2, kick: k2, stamp: s2, pair: 0, initbm: false });
        live[(s2 as usize) % depth] = Some(LiveRender {
            stamp: s2, seq: 2, ord: 2, fs_kick: (33, k2), footprint: fp_b,
        });

        // Fresh render R3 (rseq=3, attachment A overlapping forgotten R1, disjoint from R2)
        // must fall back to `render_log.through(2, 0)` and return `f2` without filling fp.
        let mut scratch = fp_a;
        let mut filled = false;
        let dep = g17p_uncovered_overlap_wait(
            &log, Some(&live), &slot, None, 3, 0, live_forgotten, Some(&mut scratch), |_| {
                filled = true;
            },
        );
        eqs!(dep.map(|f| f.raw()) => Some(f2.raw()));
        checks!(!filled);

        // When `last_kick` only covers R1 (`k1 < k2`), R2 is still uncovered so `f2` is returned.
        let partial_kick = g17p_uncovered_overlap_wait(
            &log, Some(&live), &slot, Some((33, k1)), 3, 0, live_forgotten, Some(&mut scratch),
            |_| {},
        );
        eqs!(partial_kick.map(|f| f.raw()) => Some(f2.raw()));

        // When `last_kick` covers R2 and nothing is recovery-cancelled, no host fence is needed.
        let covered = g17p_uncovered_overlap_wait(
            &log, Some(&live), &slot, Some((33, k2)), 3, 0, live_forgotten, Some(&mut scratch),
            |_| {},
        );
        eqs!(covered.map(|f| f.raw()) => None);

        // `rseq == 1` (`prior == 0`) has no prior renders to wait on.
        eqs!(
            g17p_uncovered_overlap_wait(
                &log, Some(&live), &slot, None, 1, 0, live_forgotten, Some(&mut scratch), |_| {},
            )
            .map(|f| f.raw())
                => None
        );

        // Once R1 retires (`retired == live_forgotten`), fine-grained footprint check resumes:
        // disjoint fp_a returns None while overlapping fp_b (or `fp = None`) returns Some(f2).
        eqs!(slot.retire_hardirq(s1, 1) => 1);
        let mut filled_disjoint = false;
        eqs!(
            g17p_uncovered_overlap_wait(
                &log, Some(&live), &slot, None, 3, 0, live_forgotten, Some(&mut scratch), |_| {
                    filled_disjoint = true;
                },
            )
            .map(|f| f.raw())
                => None
        );
        checks!(filled_disjoint);
        eqs!(
            g17p_uncovered_overlap_wait(
                &log, Some(&live), &slot, None, 3, 0, live_forgotten, None, |_| {},
            )
            .map(|f| f.raw())
                => Some(f2.raw())
        );

        let mut scratch_b = fp_b;
        eqs!(
            g17p_uncovered_overlap_wait(
                &log, Some(&live), &slot, None, 3, 0, live_forgotten, Some(&mut scratch_b), |_| {},
            )
            .map(|f| f.raw())
                => Some(f2.raw())
        );

        // Mixed recovery-cancelled R3 + post-reset live R4 on pair 1: even when `last_kick` covers
        // R4, `has_recovery_cancelled()` forces fallback to a host wait on `f4`.
        let slot1 = worker_slot!(34, worker);
        let mut live1 = KVVec::new();
        ok!(live1.resize(depth, None, GFP_KERNEL));
        let (k3, k4) = (0x200_0000_0300u64, 0x200_0000_0400u64);
        let (_f3, s3) = ok!(g17p_push_r(&slot1, &unrun));
        slot1.set_kick(s3, k3);
        eqs!(slot1.mark_g17p_restart(false) => (0, 1));
        checks!(slot1.note_recovery_cancelled(s3 as u32));
        checks!(slot1.has_recovery_cancelled());
        log.note(RenderMark { seq: 4, kick: k3, stamp: s3, pair: 1, initbm: false });
        let (f4, s4) = ok!(g17p_push_r(&slot1, &unrun));
        slot1.set_kick(s4, k4);
        log.note(RenderMark { seq: 5, kick: k4, stamp: s4, pair: 1, initbm: false });
        live1[(s4 as usize) % depth] = Some(LiveRender {
            stamp: s4, seq: 5, ord: 5, fs_kick: (34, k4), footprint: fp_b,
        });
        eqs!(
            g17p_uncovered_overlap_wait(
                &log, Some(&live1), &slot1, Some((34, k4)), 6, 1, s3, Some(&mut scratch), |_| {},
            )
            .map(|f| f.raw())
                => Some(f4.raw())
        );

        // RenderLog overflow (`Through::Newest`) with `other_retired < live_forgotten` and
        // `last_kick = None` falls back to `latest_pending()` (`f2`).
        let mut overflow_log = ok!(RenderLog::new());
        for seq in 1..=(queue::RENDER_LOG as u64 + 4) {
            overflow_log.note(RenderMark {
                seq, kick: seq * 10, stamp: seq, pair: 1, initbm: false,
            });
        }
        eqs!(
            g17p_uncovered_overlap_wait(
                &overflow_log, Some(&live), &slot, None, 3, 0, s2, Some(&mut scratch), |_| {},
            )
            .map(|f| f.raw())
                => Some(f2.raw())
        );

        slot1.abort_all(ECANCELED);
        slot1.set_replay_worker(core::ptr::null_mut());
        slot.abort_all(ECANCELED);
        slot.set_replay_worker(core::ptr::null_mut());
        drop(worker);
    }

    #[test] fn test_compute_fault_pending() {
        let t = 7 * 0x100;
        for (f, c, st, tgt, exp) in [
            (None, false, 0, t, false), (Some(5 * 0x100), true, 4 * 0x100, t, true),
            (Some(5 * 0x100), false, 4 * 0x100, t, true),
            (Some(7 * 0x100), true, 6 * 0x100, t, false),
            (Some(7 * 0x100), false, 6 * 0x100, t, true),
            (Some(5 * 0x100), true, 7 * 0x100, t, false),
            (Some(0x100), true, 0xffff_ff00, 0x100, false),
            (Some(0xffff_ff00), true, 0xffff_fe00, 0x100, true),
        ] { eqs!(queue::compute_fault_pending(f, c, st, tgt) => exp); }
        let slot = stamp_slot!(32);
        eqs!(slot.compute_fault() => None);
        slot.note_compute_fault(5 * 0x100); slot.note_compute_fault(3 * 0x100);
        eqs!(slot.compute_fault() => Some(5 * 0x100));
        slot.note_compute_fault(0);
        eqs!(slot.compute_fault() => Some(5 * 0x100));
        slot.note_compute_fault(9 * 0x100);
        eqs!(slot.compute_fault() => Some(9 * 0x100));
    }

    #[test] fn test_g17p_guilty_restart_tells_worker() {
        use core::sync::atomic::{AtomicU32, Ordering};
        use kernel::time::{delay::fsleep, Delta};
        static RUNS: AtomicU32 = AtomicU32::new(0);
        extern "C" fn count(_: *mut core::ffi::c_void) { RUNS.fetch_add(1, Ordering::AcqRel); }
        let ran_since = |before: u32, ms: u32| {
            for _ in 0..ms {
                if RUNS.load(Ordering::Acquire) != before { return true; }
                fsleep(Delta::from_millis(1));
            }
            RUNS.load(Ordering::Acquire) != before
        };
        let worker = ok!(shim::Backlog::new(count, core::ptr::null_mut()));
        let slot = worker_slot!(33, worker);
        let ((f, _), before) = (ok!(slot.push(true)), RUNS.load(Ordering::Acquire));
        eqs!(slot.mark_g17p_restart(true) => (1, 0));
        slot.abort_all(EIO); eqs!(sksm_fence_err(&f) => EIO.to_errno(), slot.in_flight() => 0);
        slot.kick_worker(); checks!(ran_since(before, 1000));
        slot.set_replay_worker(core::ptr::null_mut());
        let settled = RUNS.load(Ordering::Acquire);
        slot.kick_worker(); checks!(!ran_since(settled, 20)); drop(worker);
    }

    #[test] fn test_g17p_restart_keeps_surviving_kicks() {
        let slot = stamp_slot!(1);
        let push = |p: &[u64; 2], k: u64| {
            let pushed = g17p_push_r(&slot, p);
            if let Some((_, s)) = pushed.as_ref() { slot.set_kick(*s, k); }
            pushed
        };
        let (done, running, unrun) = ([100u64, 200], [7_093_672_330u64, 0], [0u64; 2]);
        let (k1, k2, k3, k4) =
            (0x200_0000_0009, 0x200_0000_000a, 0x200_0000_000b, 0x200_0000_000c);
        let _ = (ok!(push(&done, k1)), ok!(push(&running, k2)));
        let ((_, s3), (_, s4)) = (ok!(push(&unrun, k3)), ok!(push(&unrun, k4)));
        eqs!(slot.surviving_kick() => None, slot.mark_g17p_restart(false) => (1, 2),
            slot.surviving_kick() => Some(k4),
            queue::surviving_kick(Some((1, k4)), slot.surviving_kick()) => Some((1, k4)),
            slot.retire_hardirq(s3, 1) => 3, slot.surviving_kick() => Some(k4),
            slot.retire_hardirq(s4, 1) => 1, slot.surviving_kick() => None,
            queue::surviving_kick(Some((1, k4)), None) => None);
        let _ = ok!(push(&unrun, k4 + 1));
        eqs!(slot.mark_g17p_restart(true) => (1, 0), slot.surviving_kick() => None);
        let comp = stamp_slot!(44);
        let (_, cs) = ok!(comp.push_full(
            &mut ok!(comp.prepare(true)), None, fence::FwTimes::G17pCompute([0; 2]),
        ));
        comp.set_kick(cs, k1);
        eqs!(comp.mark_g17p_restart(false) => (1, 0), comp.surviving_kick() => None,
            queue::surviving_kick(Some((44, k1)), comp.surviving_kick()) => None);
    }

    #[test] fn test_progress_since() {
        let slot = stamp_slot!(16);
        eqs!(slot.progress_since() => None);
        let (before, (_, s1)) = (fence::now_ns(), ok!(slot.push(true)));
        let (first, (_, s2)) = (ok!(slot.progress_since()), ok!(slot.push(true)));
        checks!(first >= before);
        eqs!(slot.progress_since() => Some(first), slot.retire_hardirq(s1, 1) => 1);
        checks!(ok!(slot.progress_since()) >= first);
        let later = fence::now_ns();
        slot.note_progress(later);
        eqs!(slot.progress_since() => Some(later), slot.retire_hardirq(s2, 1) => 1,
            slot.progress_since() => None);
        slot.note_progress(fence::now_ns()); eqs!(slot.progress_since() => None);
        let _ = ok!(slot.push(true)); checks!(slot.progress_since().is_some());
        slot.abort_all(ETIMEDOUT); eqs!(slot.progress_since() => None);
    }

    #[test] fn test_fw_wait_sources() {
        use kernel::dma_fence::RawDmaFence;
        let slot = stamp_slot!(5);
        let (f, _) = ok!(slot.push(true));
        let src = make_fw_src(37, 0x12_3456_789a, true, 3, 2, false);
        eqs!(sksm_fw_src(&f) => None); fence::export_source(&f, src);
        eqs!(sksm_fw_src(&f) => Some(src), src.dep_word() => 0x12_3456_789a | (37 << 40));
        let mut waits = queue::FwWaits::new();
        checks!(waits.adopt(&f, src.vm, false), waits.untaken());
        for (c, ch) in [(true, 0), (false, 1), (true, 2), (false, 0), (true, 1)] {
            let mut deps = [(0, 0, 0); 8];
            checks!(waits.settled(c, ch, src.gen));
            eqs!(waits.take(c, ch, &mut deps) => 1,
                deps[0] => (src.qid, src.ts, if c { 1 } else { 2 }));
            checks!(!waits.untaken(), waits.settled(c, ch, src.gen));
            eqs!(waits.take(c, ch, &mut deps) => 0);
        }
        checks!(!waits.settled(true, 0, src.gen + 1));
        let (f2, s2) = ok!(slot.push(false));
        let top = fence::FwSource { qid: crate::chip::MAX_QIDS - 1, render: false, ..src };
        fence::export_source(&f2, top);
        let (stub, mut leaves) = (shim::fence_stub(), [const { None }; 8]);
        eqs!(sksm_fw_src(&f2) => Some(top), sksm_fw_src(&stub) => None,
            shim::fence_leaves(&f, &mut leaves) => Some(1),
            shim::fence_leaves(&stub, &mut leaves[1..]) => Some(0),
            leaves[0].as_ref().map(|l| l.raw()) => Some(f.raw()),
            slot.retire_hardirq(s2, 1) => 2, shim::fence_leaves(&f, &mut leaves[1..]) => Some(0));
    }

    #[test] fn test_fw_wait_host_ts_decoupling() {
        use queue::{publication_waits, settle_inputs, FwWaits};
        const VM: u32 = 9;
        let slot = stamp_slot!(11);
        let ((f, _), src) = (ok!(slot.push(true)), make_fw_src(11, 0x200, false, VM, 4, true));
        fence::export_source(&f, src);
        eqs!(sksm_fw_src(&f) => Some(src));
        let (mut qa, mut nqa, mut deps) = (FwWaits::new(), FwWaits::new(), [(0, 0, 0); 8]);
        checks!(!qa.adopt(&f, VM, false), !qa.untaken(), !qa.has_host_ts(),
            nqa.adopt(&f, VM, true), nqa.untaken(), nqa.has_host_ts(),
            nqa.settled(false, 0, src.gen));
        eqs!(nqa.take(false, 0, &mut deps) => 1, deps[0] => (src.qid, src.ts, 1));
        let (mut ins, mut host, mut failed) = (KVec::new(), KVec::new(), false);
        ok!(ins.push(f.clone(), GFP_KERNEL));
        let (mut fw_nqa, mut fw_qa, mut pubs) = (FwWaits::new(), FwWaits::new(), KVec::new());
        settle_inputs(&mut ins, &mut host, &mut failed, true, true, &mut fw_nqa, VM, src.gen);
        checks!(host.is_empty() && !failed && fw_nqa.untaken() && fw_nqa.has_host_ts());
        settle_inputs(&mut ins, &mut host, &mut failed, true, false, &mut fw_qa, VM, src.gen);
        eqs!((host.len(), ins.len()) => (1, 0));
        checks!(!fw_qa.untaken() && !fw_qa.has_host_ts(),
            !ok!(publication_waits(&f, VM, false, &mut pubs, GFP_KERNEL)), pubs.is_empty());
        slot.abort_all(ECANCELED);
    }

    #[test] fn test_m5_install_never_waits_in_kick() {
        use queue::{consume_wait as wait, ConsumeWait as W};
        const B: u64 = 1_000_000;
        for (done, kick, elapsed, exp) in [
            (true, true, 0, W::Proceed), (true, false, 0, W::Proceed),
            (true, false, B, W::Proceed), (false, true, 0, W::KeepForWorker),
            (false, true, B, W::KeepForWorker), (false, true, u64::MAX, W::KeepForWorker),
            (false, false, 0, W::RetryLater), (false, false, B - 1, W::RetryLater),
            (false, false, B, W::TimedOut), (false, false, u64::MAX, W::TimedOut),
        ] { eqs!(wait(done, kick, elapsed, B) => exp); }
    }

    #[test] fn test_hrtimer_callback_signals_fence() {
        use kernel::dma_fence::RawDmaFence;
        /// # Safety
        /// `ctx` points to the test's `shim::Progress`, which outlives the timer.
        unsafe extern "C" fn fire(ctx: *mut core::ffi::c_void) -> u64 {
            // SAFETY: `ctx` is the test's progress object, which outlives the timer.
            unsafe { &*ctx.cast::<shim::Progress>() }.notify();
            0
        }
        let (lockdep, p) = (lockdep_on(), ok!(shim::Progress::new()));
        let f = ok!(ok!(p.wait(p.observe(), 1_000_000_000_000)));
        let t = shim::hrtimer_alloc(fire, (&raw const p).cast_mut().cast());
        checks!(!t.is_null()); if t.is_null() { return; }
        let armed = shim::hrtimer_arm(t, 1_000_000);
        let signalled = armed && shim::fence_wait(f.raw(), 1000).is_ok();
        // A failed check ends the test at once, so stop the timer first: it points to `p`.
        shim::hrtimer_destroy(t);
        checks!(armed, signalled);
        eqs!(lockdep_on() => lockdep);
    }

    /// A completion event, handled as the mailbox's interrupt handler does it.
    #[test] fn test_sksm_event_in_mailbox_irq() {
        use core::sync::atomic::{AtomicU32, Ordering};
        use kernel::dma_fence::RawDmaFence;
        struct Event {
            slot: kernel::sync::Arc<fence::StampSlot>, stamp: u64, progress: shim::Progress,
            retired: AtomicU32,
        }
        /// # Safety
        /// `ctx` points to the test's `Event`, which outlives the call.
        unsafe extern "C" fn handle(ctx: *mut core::ffi::c_void) {
            // SAFETY: `ctx` is the test's event, which outlives the call.
            let e = unsafe { &*ctx.cast::<Event>() };
            shim::allow_spinlocks(|| {
                e.retired.store(e.slot.retire_hardirq(e.stamp, 1), Ordering::Release);
                e.progress.notify();
            });
        }
        // There the mailbox's interrupt thread calls the driver.
        if cfg!(CONFIG_PREEMPT_RT) { return; }
        let (slot, progress) = (stamp_slot!(1), ok!(shim::Progress::new()));
        let (done, stamp) = ok!(slot.push(true));
        let out = ok!(shim::OutFence::new()).arm(&[done.raw()], None);
        let pass = ok!(ok!(progress.wait(progress.observe(), 1_000_000_000_000)));
        let e = Event { slot, stamp, progress, retired: AtomicU32::new(0) };
        // SAFETY: `handle` takes an `Event` and does not sleep.
        let ran = unsafe { shim::mbox_irq_selftest(handle, (&raw const e).cast_mut().cast()) };
        eqs!(ran => Ok(()), e.retired.load(Ordering::Acquire) => 1);
        for f in [&done, &out, &pass] { checks!(shim::fence_is_signaled(f.raw())); }
    }

    #[test]
    fn test_m5_killed_in_fence_on_worker() {
        use queue::{fw_settle as s, FwSettle as F};
        eqs!(s(true, 3, 3) => F::Drop, s(true, 2, 3) => F::Drop,
            s(false, 3, 3) => F::Firmware, s(false, 2, 3) => F::Host);
    }

    #[test]
    fn test_ts_barrier_on_worker() {
        use kernel::dma_fence::RawDmaFence;
        use queue::first_unsignalled as first;
        let slot = stamp_slot!(6);
        let (pending, _) = ok!(slot.push(true));
        let done = ok!(shim::OutFence::new()).arm(&[core::ptr::null_mut()], None);
        let fences = [None, Some(done.clone()), Some(pending.clone())];
        eqs!(first(&fences).map(|f| f.raw()) => Some(pending.raw()));
        checks!(shim::fence_is_signaled(done.raw()), first(&[None, Some(done)]).is_none(),
            first(&[]).is_none());
        slot.abort_all(ECANCELED); checks!(first(&fences).is_none());
    }

    #[test]
    fn test_kick_gate_never_waits_in_a_kick() {
        use fw::{kick_gate_step as s, KickGateStep as K};
        eqs!(s(false, true) => K::Enter, s(false, false) => K::Enter,
            s(true, true) => K::Keep, s(true, false) => K::Wait);
    }

    #[test]
    fn test_g17p_sibling_claim_demand() {
        use queue::{g17p_sibling_demand as dm, g17p_sibling_drop_backoff as bo,
            g17p_sibling_drop_streak as st, render_depth, render_pair_for,
            sksm_render_window_depth as wdepth};
        let d1 = render_depth(false, 1);
        let d2 = render_depth(false, 2);
        eqs!(
            d1 => 36, d2 => 32,
            // G17P widens single-pair depth to 36 while held == 1 and narrows to 32 with sibling;
            // M5 dual-pair keeps depth 32 regardless of held so render_live stays sized at 64.
            wdepth(false, 1, 1) => 36,
            wdepth(false, 2, 1) => 36,
            wdepth(false, 2, 2) => 32,
            wdepth(true, 1, 1) => 64,
            wdepth(true, 2, 1) => 32,
            wdepth(true, 2, 2) => 32,
        );
        // Serialized streams (`join.is_some()`) NEVER claim a G17P sibling, even at single-pair
        // depth 36 or dual-pair depth 32 and even during a burst.
        for in_flight in [0usize, 1, 2, 3, d2, d1] {
            checks!(
                !dm((in_flight, 5, true), d1, Some(0), || false),
                !dm((in_flight, 5, true), d1, Some(0), || true),
                !dm((in_flight, 5, true), d2, Some(0), || false),
                !dm((in_flight, 5, true), d2, Some(1), || true),
            );
        }
        // Contrasting workload — genuinely independent (`join.is_none()`) work STILL claims a
        // sibling once backlog > 1 while sustained, or immediately on an independent burst.
        checks!(
            !dm((0, 5, true), d1, None, || false), !dm((1, 5, true), d1, None, || false),
            dm((2, 5, true), d1, None, || false), !dm((2, 5, false), d1, None, || false),
            dm((1, 5, true), d1, None, || true), dm((0, 5, false), d1, None, || true),
        );
        // G17P (`spill_join = false`) stays on `join` even at `pairs[p].0 == d2`, preventing a
        // serialized depth-32 burst from spilling onto Pair 1 and hijacking the next frame's
        // prefix pair; M5 (`spill_join = true`) preserves depth-spill to the idle sibling.
        let p0_full = [(d2, 10u64, true), (0usize, 9u64, true)];
        let p1_full = [(0usize, 10u64, true), (d2, 11u64, true)];
        eqs!(
            render_pair_for(&p0_full, d2, Some(0), false, false) => 0,
            render_pair_for(&p0_full, d2, Some(0), true, false) => 0,
            render_pair_for(&p1_full, d2, Some(1), false, false) => 1,
            render_pair_for(&p0_full, d2, Some(0), false, true) => 1,
            render_pair_for(&p1_full, d2, Some(1), false, true) => 0,
            // Independent (`join == None`) still fans out onto Pair 1 on G17P.
            render_pair_for(&[(2, 10, true), (0, 9, true)], d2, None, false, false) => 1,
            render_pair_for(&[(1, 10, true), (0, 9, true)], d2, None, true, false) => 1,
        );
        // Full 36-deep serialized stream with `held == 1` stays on Pair 0 with 0 sibling claims
        // and 0 pair switches; independent burst with `held == 2` alternates [0, 1, 0, 1, 0, 1].
        let mut ser_claims = 0usize;
        for depth in 0..d1 {
            if dm((depth, depth as u64, true), d1, Some(0), || true) {
                ser_claims += 1;
            }
            eqs!(render_pair_for(&[(depth, depth as u64, true)], d1, Some(0), true, false) => 0);
        }
        eqs!(ser_claims => 0);
        let (mut indep_pairs, mut picked) = ([(0usize, 0u64, true); 2], [0usize; 6]);
        for i in 0..6usize {
            let p = render_pair_for(&indep_pairs, d2, None, true, false);
            picked[i] = p;
            indep_pairs[p].0 += 1;
            indep_pairs[p].1 = (i + 1) as u64;
        }
        eqs!(picked => [0, 1, 0, 1, 0, 1]);
        let s = 1_000_000_000u64;
        eqs!(bo(0) => 4 * s, bo(1) => 8 * s, bo(4) => 64 * s, bo(9) => 64 * s,
            st(0, 0) => 1, st(3, 63) => 4, st(255, 0) => 255, st(5, 64) => 0,
            // Updating streak before computing backoff resets a useful sibling to 4 s immediately.
            bo(st(0, 0).saturating_sub(1)) => 4 * s,
            bo(st(1, 0).saturating_sub(1)) => 8 * s,
            bo(st(4, 0).saturating_sub(1)) => 64 * s,
            bo(st(4, 64).saturating_sub(1)) => 4 * s);
    }

    #[test]
    fn test_render_heavy_run() {
        use fence::render_heavy_run as rhr;
        let heavy = 20_000 * fence::COMMAND_TIMESTAMP_HZ / 1_000_000_000;
        // G17P hysteresis mode: count up to 4, count down by 1 on short renders.
        eqs!(rhr(0, 1000, 1000 + heavy - 1, true) => 0, rhr(0, 0, heavy * 4, true) => 0,
            rhr(0, 1000, 1000 + heavy, true) => 1, rhr(1, 2000, 2000 + heavy, true) => 2,
            rhr(2, 3000, 3000 + heavy - 1, true) => 1, rhr(4, 1000, 1000 + heavy, true) => 4,
            rhr(4, 1000, 1000 + heavy - 1, true) => 3, rhr(3, 1000, 1000 + heavy - 1, true) => 2,
            rhr(4, 9000, 1000, true) => 0);
        // Default / M5 mode: any short render resets the run to 0.
        eqs!(rhr(0, 1000, 1000 + heavy, false) => 1, rhr(1, 2000, 2000 + heavy, false) => 2,
            rhr(2, 3000, 3000 + heavy - 1, false) => 0, rhr(4, 1000, 1000 + heavy, false) => 5,
            rhr(4, 9000, 1000, false) => 0);
        let (slot, mut st) = (stamp_slot!(41), [0u64; 2]);
        let mut recs = [[1000, 1100, 1200, 1000 + heavy]; 2];
        for (r, s) in recs.iter_mut().zip(st.iter_mut()) {
            *s = ok!(c4_slot_push(&slot, false, fence::FwTimes::M5Render(r.as_ptr()))).1;
        }
        checks!(!slot.sustained()); eqs!(slot.retire_hardirq(st[0], 1) => 1);
        checks!(!slot.sustained()); eqs!(slot.retire_hardirq(st[1], 1) => 1);
        checks!(slot.sustained());
    }

    #[test]
    fn test_compute_heavy_run() {
        use fence::heavy_run as hr;
        let heavy = 100_000 * fence::COMMAND_TIMESTAMP_HZ / 1_000_000_000;
        eqs!(hr(0, 10, 10 + heavy - 1) => 0, hr(0, 10, 10 + heavy) => 1, hr(3, 10, 10 + heavy) => 4,
            hr(4, 10, 10 + heavy) => 4, hr(4, 10, 11) => 3, hr(3, 20, 10) => 0);
        let (slot, mut st) = (stamp_slot!(40), [0u64; 2]);
        for (i, s) in st.iter_mut().enumerate() {
            *s = ok!(c4_slot_push(&slot, true, fence::FwTimes::M5Compute([0; 2]))).1;
            slot.set_kick(*s, 0x200 + i as u64);
            slot.note_compute_record(0x200 + i as u64, 1000, 1000 + heavy);
        }
        checks!(!slot.sustained()); eqs!(slot.retire_hardirq(st[0], 1) => 1);
        checks!(!slot.sustained()); eqs!(slot.retire_hardirq(st[1], 1) => 1);
        checks!(slot.sustained());
    }

    #[test]
    fn test_syncobj_wait_hint_ms() {
        eqs!(
            fw::syncobj_wait_hint_ms(false, false) => fw::SYNCOBJ_WAIT_HINT_SHORT_MS,
            fw::syncobj_wait_hint_ms(true, false) => fw::SYNCOBJ_WAIT_HINT_LONG_MS,
            fw::syncobj_wait_hint_ms(false, true) => fw::SYNCOBJ_WAIT_HINT_LONG_MS,
            fw::syncobj_wait_hint_ms(true, true) => fw::SYNCOBJ_WAIT_HINT_LONG_MS
        );
    }

    #[test]
    fn test_fw_wait_timeline_leaves() {
        use kernel::dma_fence::{FenceChain, RawDmaFence};
        use shim::fence_leaves as leaves;
        let (compute, render) = (stamp_slot!(33), stamp_slot!(6));
        let (tl, mut last) = (ok!(kernel::drm::syncobj::SyncObj::new_kunit()), [None, None]);
        for pt in 1..=24u64 {
            let i = usize::from(pt % 2 == 0);
            let (f, s) = ok!((*ok!([&compute, &render].get_mut(i))).push(i == 0));
            tl.add_point(ok!(FenceChain::new()), &f, pt); *ok!(last.get_mut(i)) = Some((f, s));
        }
        let point = ok!(ok!(ok!(tl.fence_get()).chain_find_seqno(24)));
        let raw = |l: &Option<kernel::dma_fence::Fence>| l.as_ref().map(|l| l.raw());
        let want = last.each_ref().map(|l| l.as_ref().map(|(f, _)| f.raw()));
        let (mut lv, mut one) = ([const { None }; 8], [const { None }; 1]);
        eqs!(leaves(&point, &mut lv) => Some(2));
        checks!(want.contains(&raw(&lv[0])) && want.contains(&raw(&lv[1])),
            raw(&lv[0]) != raw(&lv[1]));
        let ((_, s0), (_, s1)) = (ok!(last[0].as_ref()), ok!(last[1].as_ref()));
        eqs!(compute.retire_hardirq(*s0, 1) => 12, leaves(&point, &mut one) => Some(1),
            raw(&one[0]) => want[1], render.retire_hardirq(*s1, 1) => 12,
            leaves(&point, &mut one) => Some(0));
    }

    /// The queues on a pipe keep separate duration histories and deadlines.
    #[test]
    fn test_classic_compute_owner() {
        use kernel::time::{delay::fsleep, Delta};
        let ring = stamp_slot!(1);
        let (a, b) = (ok!(fence::ComputeOwner::new(500)), ok!(fence::ComputeOwner::new(9_000)));
        eqs!(ring.head_timeout_ms() => None);
        let ((_, sa), (_, sb)) = (ok!(ring.push_compute(&a)), ok!(ring.push_compute(&b)));
        eqs!(ring.head_timeout_ms() => Some(500), a.ewma_us() => 0);
        fsleep(Delta::from_millis(2));
        eqs!(ring.retire_hardirq(sa, 1) => 1);
        checks!(a.ewma_us() != 0);
        /* The deadline is now that of B, whose history A's command did not touch. */
        eqs!(b.ewma_us() => 0, ring.head_timeout_ms() => Some(9_000));
        let before = a.ewma_us();
        fsleep(Delta::from_millis(2));
        eqs!(ring.retire_hardirq(sb, 1) => 1, ring.head_timeout_ms() => None,
             a.ewma_us() => before);
        checks!(b.ewma_us() != 0);
        /* A slot that is not shared names no owner, and keeps its registered deadline. */
        let _ = ok!(ring.push(true));
        eqs!(ring.head_timeout_ms() => None);
        ring.abort_all(ECANCELED);
    }

    /// On a shared pipe the fence context does not tell whose work a queue waits for.
    #[test]
    fn test_classic_published_by() {
        let ring = stamp_slot!(1);
        let owner = ok!(fence::ComputeOwner::new(2_000));
        let mut tr = ok!(fw::ClassicEngineTrack::new());
        let ((fa, _), (fb, _)) = (ok!(ring.push(true)), ok!(ring.push(true)));
        for (queue, f) in [(1u32, &fa), (2, &fb)] {
            ok!(tr.note_comp_timing_for_test(fw::ClassicCompTiming {
                vm_id: 1,
                queue,
                fence: f.clone(),
                slot: ring.clone(),
                owner: owner.clone(),
                published_ns: fence::now_ns(),
            }));
        }
        checks!(tr.published_by(1, &fa), !tr.published_by(1, &fb),
                tr.published_by(2, &fb), !tr.published_by(2, &fa), !tr.published_by(3, &fa));
        ring.abort_all(ECANCELED);
    }

    #[test]
    fn test_failed_output_with_live_children() {
        use kernel::dma_fence::RawDmaFence;
        let slot = stamp_slot!(6);
        let (child, stamp) = ok!(slot.push(true));
        let out = ok!(shim::OutFence::new()).defer();
        shim::out_resolve(&out, &[child.raw()], Some(EIO));
        checks!(!shim::fence_is_signaled(out.raw()));
        eqs!(shim::fence_leaves(&out, &mut [None]) => None,
             slot.retire_hardirq(stamp, 1) => 1,
             shim::fence_leaves(&out, &mut [None]) => None,
             shim::fence_error(out.raw()) => EIO.to_errno());
    }

    #[test]
    fn test_large_host_wait_keeps_middle_error() {
        use kernel::dma_fence::RawDmaFence;
        let (a, b) = (stamp_slot!(6), stamp_slot!(7));
        let (mut inputs, mut waits, mut fw) = (KVec::new(), KVec::new(), queue::FwWaits::new());
        let mut last = [0; 2];
        for ((slot, count), stamp) in [(&a, 33), (&b, 32)].into_iter().zip(&mut last) {
            for _ in 0..count {
                let (f, value) = ok!(slot.push(true));
                *stamp = value;
                ok!(inputs.push(f, GFP_KERNEL));
            }
        }
        let mut failed = false;
        let list = inputs.as_ptr();
        queue::settle_inputs_max(
            &mut inputs, &mut waits, &mut failed, 0, None, false, &mut fw, 7, 1,
        );
        checks!(inputs.is_empty(), !failed);
        // The list moves over as it is: the backlog worker needs no memory for it.
        eqs!(waits.len() => 65, waits.as_ptr() => list);
        let mut gate = None;
        let waiting = ok!(queue::next_wait(&mut gate, &mut waits, &mut failed));
        eqs!(waiting.raw() => ok!(waits.last()).raw());
        checks!(a.fail_entry(last[0], EIO));
        eqs!(b.retire_hardirq(last[1], 1) => 32);
        checks!(queue::next_wait(&mut gate, &mut waits, &mut failed).is_some(), !failed);
        eqs!(waits.len() => 33, a.retire_hardirq(last[0], 1) => 33);
        checks!(queue::next_wait(&mut gate, &mut waits, &mut failed).is_none(),
                waits.is_empty(), failed);
    }

    #[test]
    fn test_out_fence() {
        use kernel::dma_fence::RawDmaFence;
        use shim::{fence_is_signaled as is_sig, fence_leaves as leaves, out_resolve as res};
        let sig = |f: &kernel::dma_fence::Fence| {
            // SAFETY: `f` holds a reference.
            let flags = unsafe { (*f.raw()).flags };
            flags & (1 << kernel::bindings::dma_fence_flag_bits_DMA_FENCE_FLAG_SIGNALED_BIT) != 0
        };
        let of = || Value::value(shim::OutFence::new());
        let (comp, rend, mut lv) = (stamp_slot!(6), stamp_slot!(7), [const { None }; 8]);
        let ((c, sc), (r, sr)) = (ok!(comp.push(true)), ok!(rend.push(false)));
        let out = ok!(of()).arm(&[c.raw(), r.raw()], None);
        eqs!(leaves(&out, &mut lv) => Some(2)); checks!(!sig(&out));
        eqs!(comp.retire_hardirq(sc, 1) => 1); checks!(!sig(&out));
        eqs!(leaves(&out, &mut lv[2..]) => Some(1), rend.retire_hardirq(sr, 1) => 1,
            c4_fence_err(&out) => 0, leaves(&out, &mut lv[3..]) => Some(0));
        checks!(sig(&out));
        let mut last_c = None;
        for (armed, want) in [(None, ETIMEDOUT), (Some(EIO), EIO)] {
            let (c, _) = ok!(comp.push(true));
            let out = ok!(of()).arm(&[c.raw()], armed);
            comp.abort_all(ETIMEDOUT);
            checks!(is_sig(out.raw())); eqs!(c4_fence_err(&out) => want.to_errno());
            last_c = Some(c);
        }
        let o1 = ok!(of()).arm(&[ok!(last_c).raw()], None);
        let o2 = ok!(of()).arm(&[core::ptr::null_mut()], Some(EIO));
        checks!(sig(&o1), sig(&o2));
        eqs!(c4_fence_err(&o1) => ETIMEDOUT.to_errno(), c4_fence_err(&o2) => EIO.to_errno());
        let ((c, sc), out) = (ok!(comp.push(true)), ok!(of()).defer());
        checks!(!is_sig(out.raw())); eqs!(leaves(&out, &mut lv[3..4]) => Some(1));
        res(&out, &[c.raw()], None); checks!(!sig(&out));
        eqs!(leaves(&out, &mut lv[4..]) => Some(1), comp.retire_hardirq(sc, 1) => 1,
            c4_fence_err(&out) => 0);
        checks!(sig(&out));
        let out = ok!(of()).defer(); res(&out, &[], Some(ECANCELED));
        checks!(sig(&out)); eqs!(c4_fence_err(&out) => ECANCELED.to_errno());
        let slots = [stamp_slot!(20), stamp_slot!(21), stamp_slot!(22), stamp_slot!(23)];
        let (r, sr) = ok!(rend.push(false));
        let p = [ok!(slots[0].push(true)), ok!(slots[1].push(true)),
            ok!(slots[2].push(true)), ok!(slots[3].push(false))];
        let raws = [p[0].0.raw(), p[1].0.raw(), p[2].0.raw(), r.raw(), p[3].0.raw()];
        let out = ok!(of()).arm(&raws, None);
        eqs!(leaves(&out, &mut lv[..5]) => Some(5));
        for (s, (_, st)) in slots.iter().zip(p.iter()) {
            eqs!(s.retire_hardirq(*st, 1) => 1); checks!(!sig(&out));
        }
        eqs!(rend.retire_hardirq(sr, 1) => 1, c4_fence_err(&out) => 0); checks!(sig(&out));
    }

    #[test]
    fn test_fw_wait_merge() {
        use queue::fw_wait_merge as m;
        let (mut h, s) = ([None; 3], |q, t| c4_fw_src(q, t, 1));
        eqs!(m(&mut h, s(4, 10)) => Some((0, true)), m(&mut h, s(4, 9)) => Some((0, false)),
            m(&mut h, s(4, 12)) => Some((0, true)), h[0] => Some(s(4, 12)),
            m(&mut h, s(5, 1)) => Some((1, true)), m(&mut h, s(6, 1)) => Some((2, true)),
            m(&mut h, s(7, 1)) => None, m(&mut h, s(5, 3)) => Some((1, true)));
    }

    #[test]
    fn test_killed_sched_page_parked_per_context() {
        use crate::fw::{FwObj, KilledSchedPages, SKSM_COMP_QID_BASE};
        let page = |va: u64| { let mut p = FwObj::empty(); p.gpu_va = va; p };
        let (q, mut k) = (SKSM_COMP_QID_BASE, KilledSchedPages::new());
        checks!(!k.holds_va(0x1000));
        k.park((1u128 << q) | (1u128 << 2), page(0x1000));
        checks!(k.holds_va(0x1000)); eqs!(k.killed_mask() => (1u128 << q) | (1u128 << 2));
        k.release(q); checks!(k.take_released().is_none()); eqs!(k.killed_mask() => 1u128 << 2);
        k.release(2); eqs!(ok!(k.take_released()).gpu_va => 0x1000);
        checks!(k.take_released().is_none(), !k.holds_va(0x1000));
        k.park(1u128 << q, page(0x2000)); k.release(u32::MAX); checks!(k.take_released().is_none());
        k.release(q); eqs!(ok!(k.take_released()).gpu_va => 0x2000);
    }

    #[test]
    fn test_killed_qid_last_resort() {
        use crate::fw::{avoid_mask, pick_qid, SKSM_COMP_QID_BASE as Q};
        let (qids, killed) = (Q..Q + 4, (1u128 << Q) | (1u128 << (Q + 1)));
        let (empty, busy) = ([0u64; 2], [(1u64 << (Q + 2)) | (1u64 << (Q + 3)), 0]);
        checks!(Q + 3 < 64);
        eqs!(pick_qid(&empty, qids.clone(), avoid_mask(killed, false)) => Some(Q + 2),
            pick_qid(&empty, qids.clone(), avoid_mask(killed, true)) => Some(Q),
            pick_qid(&busy, qids.clone(), killed) => Some(Q),
            pick_qid(&[u64::MAX; 2], qids, killed) => None);
    }

    #[test]
    fn test_old_owner_stamps_never_retire_new_work() {
        for base in [0u64, 157, 0x00ff_fff0] {
            let slot = stamp_slot!(32, base);
            let ((_, s1), (_, s2)) = (ok!(slot.push(true)), ok!(slot.push(true)));
            eqs!(s1 => base + 1);
            for st in if base == 0 { [0, 0x00ff_ffff] } else { [base, base - 1] } {
                eqs!(slot.retire_hardirq(st & 0x00ff_ffff, 1) => 0, slot.in_flight() => 2);
            }
            eqs!(slot.retire_hardirq(s1 & 0x00ff_ffff, 1) => 1,
                slot.retire_hardirq(s2 & 0x00ff_ffff, 1) => 1, slot.in_flight() => 0);
        }
    }

    #[test]
    fn test_g17p_unexecuted_command_never_succeeds() {
        use fence::FwTimes as T;
        let (slot, skip) = (stamp_slot!(32), [4000u64, 4000]);
        let (f1, _) = ok!(c4_slot_push(&slot, true, T::G17pCompute([1000, 2000])));
        let (f2, _) = ok!(c4_slot_push(&slot, true, T::G17pCompute([3000, 3000])));
        let (f3, _) = ok!(c4_slot_push(&slot, false, T::G17pRender(skip.as_ptr())));
        let (f4, s4) = ok!(c4_slot_push(&slot, true, T::M5Compute([0; 2])));
        eqs!(slot.retire_hardirq(s4, 1) => 4, c4_fence_err(&f1) => 0,
            c4_fence_err(&f2) => ENODATA.to_errno(), c4_fence_err(&f3) => ENODATA.to_errno(),
            c4_fence_err(&f4) => 0);
    }

    #[test]
    fn test_retire_times_in_firmware_ticks() {
        const HZ: u64 = fence::COMMAND_TIMESTAMP_HZ;
        let slot = stamp_slot!(9);

        /* No firmware times: the pass ends at the host counter, here at 1000 s. */
        let before = fence::now_ns();
        let (_f1, s1) = ok!(slot.push(true));
        let mut pass = None;
        eqs!(slot.retire_hardirq_with_feed(s1, 1000 * shim::timer_freq(), |start, end, measured| {
            checks!(!measured);
            pass = Some((start, end));
        }) => 1);
        let elapsed = shim::ns_to_counter(fence::now_ns() - before, HZ).max(1);
        let (start, end) = ok!(pass);
        eqs!(end => 1000 * HZ);
        checks!(start < end, end - start <= elapsed);

        /* Firmware times: a 60 ms compute. */
        let slot = stamp_slot!(10);
        let owner = ok!(fence::ComputeOwner::new(2_000));
        let mut prep = ok!(slot.prepare(true));
        prep.owner = Some(owner.clone());
        let times = fence::FwTimes::G17pCompute([HZ, HZ + HZ * 60 / 1000]);
        let (_f2, s2) = ok!(slot.push_full(&mut prep, None, times));
        eqs!(slot.retire_hardirq(s2, 1) => 1, owner.ewma_us() => 60_000);
    }

    #[test]
    fn test_stamp_rollback_before_publish() {
        use kernel::dma_fence::RawDmaFence;
        let slot = stamp_slot!(9, 0x10);
        let ((f1, s1), (f2, s2)) = (ok!(slot.push(true)), ok!(slot.push(true)));
        eqs!((s1, s2) => (0x11, 0x12));
        checks!(!slot.rollback(s1, ECANCELED), slot.rollback(s2, ECANCELED),
            shim::fence_is_signaled(f2.raw()), !shim::fence_is_signaled(f1.raw()));
        eqs!(slot.in_flight() => 1);
        let (_f3, s3) = ok!(slot.push(true));
        eqs!(s3 => 0x12, slot.retire_hardirq(0x12, 1) => 2, slot.in_flight() => 0);
        checks!(!slot.rollback(s3, ECANCELED));
    }

    #[test]
    fn test_fault_fails_only_the_named_entry() {
        use kernel::dma_fence::RawDmaFence;
        use shim::fence_is_signaled as is_sig;
        let slot = stamp_slot!(9, 0x10);
        let ((f1, s1), (f2, s2), (f3, s3)) =
            (ok!(slot.push(true)), ok!(slot.push(true)), ok!(slot.push(true)));
        checks!(slot.fail_entry(s2, EIO), !is_sig(f1.raw()), !is_sig(f2.raw()));
        eqs!(slot.in_flight() => 3, slot.retire_hardirq(s1, 1) => 2);
        checks!(is_sig(f1.raw()), is_sig(f2.raw()), !is_sig(f3.raw()),
            !slot.fail_entry(s3 + 1, EIO));
        eqs!(c4_fence_err(&f1) => 0, c4_fence_err(&f2) => EIO.to_errno(),
            slot.retire_hardirq(s3, 1) => 1, slot.in_flight() => 0);
        let (f4, s4) = ok!(slot.push(true));
        checks!(slot.fail_entry(s4, EIO), is_sig(f4.raw()));
        eqs!(c4_fence_err(&f4) => EIO.to_errno());
        let ((f5, s5), (f6, _)) = (ok!(slot.push(true)), ok!(slot.push(true)));
        checks!(slot.fail_entry(s5 + 1, EIO)); slot.abort_all(ECANCELED);
        eqs!(c4_fence_err(&f5) => ECANCELED.to_errno(), c4_fence_err(&f6) => EIO.to_errno());
    }

    #[test]
    fn test_fw_times_charge_engine_time() {
        use fence::{FwTimes as T, ENGINE_COMPUTE, ENGINE_RENDER, ENGINE_TILING};
        let ((usage, slot), freq) = (c4_usage_slot!(), fence::COMMAND_TIMESTAMP_HZ);
        let ns = |t: u64| (t / freq) * 1_000_000_000 + (t % freq) * 1_000_000_000 / freq;
        let (comp, m5) = ([1000, 1000 + freq], [5000, 5000 + freq / 2, 6000, 6000 + 3 * freq]);
        let (g17p, unset) = ([9000, 9000 + freq / 4], [0u64, 77, 100, 200]);
        let tail = [6000 + 3 * freq - freq / 2, 6000 + 3 * freq + freq / 4];
        for (c, t) in [(true, T::M5Compute(comp)), (false, T::M5Render(m5.as_ptr())),
            (false, T::G17pRender(g17p.as_ptr())), (false, T::M5Render(unset.as_ptr()))] {
            ok!(c4_slot_push(&slot, c, t));
        }
        let (_, s5) = ok!(c4_slot_push(&slot, false, T::G17pRender(tail.as_ptr())));
        // The unset TA pair still has a valid, earlier FS interval [100, 200).
        let early = unset[3] - unset[2];
        eqs!(slot.retire_hardirq(s5, 1) => 5, usage.ns(ENGINE_COMPUTE) => 1_000_000_000,
            usage.ns(ENGINE_TILING) => ns(freq / 2),
            usage.ns(ENGINE_RENDER) => ns(3 * freq + freq / 4 + early));
    }

    #[test]
    fn test_render_stage_charged_alone() {
        use fence::{FwTimes, ENGINE_RENDER, ENGINE_TILING};
        let (usage, slot) = c4_usage_slot!();
        let ticks = [5000u64, 0, 6000, 6000 + fence::COMMAND_TIMESTAMP_HZ];
        let (_, stamp) = ok!(c4_slot_push(&slot, false, FwTimes::M5Render(ticks.as_ptr())));
        eqs!(slot.retire_hardirq(stamp, 1) => 1, usage.ns(ENGINE_TILING) => 0,
            usage.ns(ENGINE_RENDER) => 1_000_000_000);
    }

    #[test]
    fn test_user_timestamps_per_stage() {
        use fence::FwTimes;
        let ns = |t: u64| shim::counter_to_ns(t, fence::COMMAND_TIMESTAMP_HZ);
        let ord = |c: [u64; 4]| c[0] <= c[1] && c[2] <= c[3] && c[0] <= c[2] && c[1] <= c[3];
        let chk = |r: FwTimes, raw: &[u64; 4], ret: u64, want: [u64; 4]| {
            let g = r.user_ns(Some(raw), ret);
            eqs!(g => want);
            checks!(ord(g));
            g
        };
        let null = core::ptr::null();
        let (ts, fs, fe) = (24_000_000 - 4_800, 24_000_000, 24_002_400);
        let (te, ret, mid) = (fs - 1_200, ns(fe) + 5_000, ns(ts) + 1_000);
        let fb = [ns(fs), ns(fs), ns(fs), ns(fe)];
        for r in [
            FwTimes::M5Render(null),
            FwTimes::ClassicRender(null.cast()),
            FwTimes::Tier3Render(null.cast(), null.cast()),
        ] {
            let g = chk(r, &[ts, 0, fs, fe], ret, [ns(ts), ns(fs), ns(fs), ns(fe)]);
            eqs!(g[3] - g[2] => 100_000, g[3] - g[0] => 300_000);
            chk(r, &[ts, 0, fs, fe], mid, [ns(ts), mid, ns(fs), ns(fe)]);
            chk(r, &[ts, 0, fs, fe], 0, [ns(ts), ns(ts), ns(fs), ns(fe)]);
            for t in [[0, 0, fs, fe], [fs + 1, 0, fs, fe]] {
                chk(r, &t, ret, fb);
                chk(r, &t, 0, [0, 0, ns(fs), ns(fe)]);
            }
            chk(r, &[fs, ts, fs, fe], ret, fb);
            chk(r, &[ts, te, fs, fe], ret, [ns(ts), ns(te), ns(fs), ns(fe)]);
            for [a, b] in [[0, 0], [fs, 0], [fe, fs]] {
                chk(r, &[ts, te, a, b], ret, [ns(ts), ns(te), ret, ret]);
                chk(r, &[ts, te, a, b], 0, [ns(ts), ns(te), ns(te), ns(te)]);
            }
            for t in [Some([0, 0, 0, 0]), Some([ts, 0, fe, fs]), Some([0, 0, 0, fe]), None] {
                eqs!(r.user_ns(t.as_ref(), ret) => [ret; 4]);
            }
        }
        let g17p = FwTimes::G17pRender(null);
        for (raw, want) in [
            ([fs, fs, fs, fe], fb), ([fe, fe, fe, fs], [ret; 4]), ([0, 0, 0, fe], [ret; 4]),
        ] { eqs!(g17p.user_ns(Some(&raw), ret) => want); }
        for comp in [
            FwTimes::M5Compute([0, 0]), FwTimes::G17pCompute([0, 0]),
            FwTimes::ClassicCompute(null.cast()), FwTimes::Tier3Compute(null.cast()),
        ] {
            for (raw, want) in [
                ([fs, fe, 0, 0], [ns(fs), ns(fe)]),
                ([0, fe, 0, 0], [ret, ret]), ([fe, fs, 0, 0], [ret, ret]),
            ] { let g = comp.user_ns(Some(&raw), ret); eqs!([g[0], g[1]] => want); }
        }
        eqs!(FwTimes::None.user_ns(None, ret) => [ret; 4]);
    }

    #[test]
    fn test_timestamps_in_ns() {
        let (hz, ghz) = (fence::COMMAND_TIMESTAMP_HZ, 1_000_000_000u64);
        eqs!(
            shim::counter_to_ns(hz, hz) => ghz, shim::counter_to_ns(hz / 24, hz) => 41_666_666,
            shim::counter_to_ns(1_000_000_123, ghz) => 1_000_000_123,
            shim::counter_to_ns(150 * hz, hz) => shim::counter_to_ns(150 * ghz, ghz),
            shim::counter_to_ns(u64::MAX / 2, ghz) => u64::MAX / 2, shim::counter_to_ns(5, 0) => 0,
        );
    }

    #[test]
    fn test_ns_to_counter() {
        let (hz, ghz) = (fence::COMMAND_TIMESTAMP_HZ, 1_000_000_000u64);
        let multi_hour = 10 * 3600 * ghz;
        eqs!(
            shim::ns_to_counter(5, 0) => 0,
            shim::ns_to_counter(ghz, 0) => 0,
            shim::ns_to_counter(1, hz) => 0,
            shim::ns_to_counter(1, ghz) => 1,
            shim::ns_to_counter(1_000, hz) => 24,
            shim::ns_to_counter(1_000, ghz) => 1_000,
            shim::ns_to_counter(ghz, hz) => hz,
            shim::ns_to_counter(ghz, ghz) => ghz,
            shim::ns_to_counter(multi_hour, hz) => 10 * 3600 * hz,
            shim::ns_to_counter(multi_hour + 500_000_000, hz) => 10 * 3600 * hz + hz / 2,
            shim::ns_to_counter(u64::MAX, u64::MAX) => u64::MAX,
            shim::ns_to_counter(ghz, u64::MAX) => u64::MAX,
            shim::ns_to_counter(u64::MAX, 2 * ghz) => u64::MAX,
            shim::ns_to_counter(u64::MAX, hz) => 442_721_857_769_029_238,
        );
    }

    #[test]
    fn test_ts_barrier_waits_for_the_writer() {
        use kernel::dma_fence::{Fence, RawDmaFence};
        use queue::{ts_barrier, TsBarrier};
        let slot = stamp_slot!(50);
        let push = |ts: bool| {
            let mut prep = Value::value(slot.prepare(false))?;
            let c = if ts {
                Some(Value::value(fence::TsDropNode::new(KVec::new()))?)
            } else { None };
            Value::value(slot.push_full(&mut prep, c, fence::FwTimes::None))
        };
        let same = |a: &Option<Fence>, b: &Fence| a.as_ref().is_some_and(|a| a.raw() == b.raw());
        let waits = |p: bool, w: &[Option<Fence>], f: &Fence| {
            matches!(ts_barrier(p, w), TsBarrier::Wait(x) if x.raw() == f.raw())
        };
        checks!(slot.host_timestamps_writer().is_none());
        let ((_, a), (fb, b), (fc, _)) = (ok!(push(false)), ok!(push(true)), ok!(push(false)));
        let w = slot.host_timestamps_writer();
        checks!(
            same(&w, &fb), same(&slot.latest_pending(), &fc),
            waits(true, core::slice::from_ref(&w), &fb),
            matches!(ts_barrier(false, &[w]), TsBarrier::Pass),
        );
        eqs!(slot.retire_hardirq(a, 0) => 1);
        checks!(same(&slot.host_timestamps_writer(), &fb));
        eqs!(slot.retire_hardirq(b, 0) => 1);
        checks!(
            slot.host_timestamps_writer().is_none(), same(&slot.latest_pending(), &fc),
            matches!(ts_barrier(true, &[None]), TsBarrier::Clear),
        );
        let ((_, d), (fe, e), (ff, _)) = (ok!(push(true)), ok!(push(true)), ok!(push(false)));
        checks!(same(&slot.host_timestamps_writer(), &fe));
        eqs!(slot.retire_hardirq(d, 0) => 2);
        checks!(same(&slot.host_timestamps_writer(), &fe));
        eqs!(slot.retire_hardirq(e, 0) => 1);
        checks!(
            slot.host_timestamps_writer().is_none(),
            waits(true, &[None, Some(fb.clone()), Some(ff.clone())], &ff),
            matches!(ts_barrier(true, &[None, Some(fb), Some(fc)]), TsBarrier::Clear),
        );
        let _ = ok!(push(true));
        slot.abort_all(EIO);
        checks!(slot.host_timestamps_writer().is_none());
        let _ = ok!(push(true));
        let mut parked: KVec<fence::Parked> = KVec::new();
        ok!(parked.reserve(fence::STAMP_RING_SIZE, GFP_KERNEL));
        slot.take_set(&mut parked);
        eqs!(parked.len() => 1);
        checks!(slot.host_timestamps_writer().is_none());
        let (fi, _) = ok!(push(false));
        checks!(same(&slot.host_timestamps_writer(), &fi));
        slot.abort_all(EIO);
        for p in parked.iter() { p.fence.set_error(EIO); p.fence.signal(); }
    }

    #[test]
    fn test_fdinfo_compute_admission() {
        use fence::{FwTimes, ENGINE_COMPUTE, ENGINE_RENDER};
        // A 7161.5 us admission span includes 6412.5 us waiting for FS.
        // The same 749 us must be charged in either IRQ order.
        let start = 1000u64;
        let ready = start + 153_900;
        let end = ready + 17_976;
        let pass = [10, 20, start, ready];
        for consumer_first in [false, true] {
            let (usage, comp) = c4_usage_slot!();
            let rend = stamp_slot!(9);
            rend.set_usage(usage.clone());
            let (_, r) = ok!(c4_slot_push(&rend, false, FwTimes::M5Render(pass.as_ptr())));
            // Render stamp slots use the queue ID, the dependency uses the FS ID.
            let fs = Some(fence::EngineKick::new(5));
            let ptr = core::ptr::null();
            checks!(rend.set_submit_meta(r, fs, 11, false, false, ptr, None).is_none());
            let (_, c) = ok!(c4_slot_push(&comp, true, FwTimes::M5Compute([start, end])));
            let src = Some(usage.wait_for(3, 12, 0, &[(5, 11, 1)]));
            checks!(comp.set_submit_meta(c, src, 12, false, false, ptr, None).is_none());
            if !consumer_first {
                eqs!(rend.retire_hardirq(r, 1) => 1);
            }
            eqs!(usage.ns(ENGINE_COMPUTE) => 0);
            let mut raw = (0, 0, false);
            let n = comp.retire_hardirq_with_feed(c, 1, |s, e, measured| raw = (s, e, measured));
            eqs!(n => 1);
            checks!(raw == (start, end, true));
            if consumer_first {
                eqs!(usage.ns(ENGINE_COMPUTE) => 0, rend.retire_hardirq(r, 1) => 1);
            }
            eqs!(usage.ns(ENGINE_COMPUTE) => 749_000, usage.ns(ENGINE_RENDER) => 6_412_500);
        }
    }

    #[test]
    fn test_fdinfo_compute_late_waits() {
        use fence::{FwTimes, ENGINE_COMPUTE};
        let (usage, comp) = c4_usage_slot!();
        let sib = stamp_slot!(4);
        sib.set_usage(usage.clone());
        let (_, p) = ok!(c4_slot_push(&comp, true, FwTimes::M5Compute([24, 120])));
        let ptr = core::ptr::null();
        let src = Some(fence::EngineKick::new(3));
        checks!(comp.set_submit_meta(p, src, 7, false, false, ptr, None).is_none());
        let (_, s) = ok!(c4_slot_push(&sib, true, FwTimes::M5Compute([240, 360])));
        let src = Some(fence::EngineKick::new(4));
        checks!(sib.set_submit_meta(s, src, 7, false, false, ptr, None).is_none());
        let (_, c) = ok!(c4_slot_push(&comp, true, FwTimes::M5Compute([0; 2])));
        let src = Some(usage.wait_for(3, 8, 7, &[(4, 7, 1)]));
        checks!(comp.set_submit_meta(c, src, 8, false, false, ptr, None).is_none());
        eqs!(comp.retire_hardirq(c, 1) => 2, usage.ns(ENGINE_COMPUTE) => 4000);
        comp.note_compute_record(8, 48, 408);
        eqs!(usage.ns(ENGINE_COMPUTE) => 4000, sib.retire_hardirq(s, 1) => 1);
        comp.note_compute_record(8, 48, 480);
        eqs!(usage.ns(ENGINE_COMPUTE) => 11_000);
    }

    #[test]
    fn test_fdinfo_multi_pipe_union() {
        use fence::{FwTimes, ENGINE_COMPUTE, ENGINE_RENDER, ENGINE_TILING};
        let (usage, a) = c4_usage_slot!();
        let b = stamp_slot!(4);
        b.set_usage(usage.clone());
        // Newer pipe first, then a gap, a bridge, and a nested interval.
        // TA, FS and CDM may legitimately run concurrently.
        for (slot, s, e, total) in [
            (&a, 8, 12, 4), (&b, 1, 5, 8), (&a, 3, 10, 11), (&b, 4, 6, 11),
            (&b, 1, 12, 11), (&a, 12, 14, 13), (&b, 20, 23, 16),
        ] {
            let pass = [s * 24, e * 24, s * 24, e * 24];
            let compute = FwTimes::M5Compute([s * 24, e * 24]);
            ok!(c4_slot_push(slot, true, compute));
            let (_, r) = ok!(c4_slot_push(slot, false, FwTimes::M5Render(pass.as_ptr())));
            eqs!(slot.retire_hardirq(r, 1) => 2);
            for engine in [ENGINE_TILING, ENGINE_RENDER, ENGINE_COMPUTE] {
                eqs!(usage.ns(engine) => total * 1000);
            }
        }
    }

    #[test]
    fn test_fdinfo_invalid_and_wrap() {
        use fence::{FwTimes, ENGINE_COMPUTE};
        let (usage, slot) = c4_usage_slot!();
        let wrap = 1u64 << 54;
        for ticks in [[0, 0], [0, 240], [100, 0], [10, 10], [200, 100],
            [wrap - 24, 24], [1, u64::MAX]] {
            let (_, c) = ok!(c4_slot_push(&slot, true, FwTimes::M5Compute(ticks)));
            eqs!(slot.retire_hardirq(c, 1) => 1, usage.ns(ENGINE_COMPUTE) => 0);
        }
        for ticks in [[wrap - 48, wrap - 24], [24, 48], [48, 72]] {
            let (_, c) = ok!(c4_slot_push(&slot, true, FwTimes::M5Compute(ticks)));
            eqs!(slot.retire_hardirq(c, 1) => 1);
        }
        eqs!(usage.ns(ENGINE_COMPUTE) => 3000);
    }

    #[test]
    fn test_fdinfo_late_kick_wrap() {
        use fence::{FwTimes, ENGINE_COMPUTE};
        let (usage, slot) = c4_usage_slot!();
        let (_, c) = ok!(c4_slot_push(&slot, true, FwTimes::M5Compute([0; 2])));
        slot.set_kick(c, 1u64 << 40);
        eqs!(slot.retire_hardirq(c, 1) => 1, usage.ns(ENGINE_COMPUTE) => 0);
        // A zero low word is valid only for a real outstanding kick.
        slot.note_compute_record(0, 0, 48);
        slot.note_compute_record(0, 48, 24);
        slot.note_compute_record(0, 24, 48);
        slot.note_compute_record(0, 48, 72);
        eqs!(usage.ns(ENGINE_COMPUTE) => 1000);
    }

    #[test]
    fn test_fdinfo_disjoint_bursts() {
        use fence::{FwTimes, ENGINE_COMPUTE};
        let (usage, slot) = c4_usage_slot!();
        let n = fence::STAMP_RING_SIZE as u64 + 4;
        for i in 1..=n {
            let start = i * 48;
            let ticks = [start, start + 24];
            let (_, c) = ok!(c4_slot_push(&slot, true, FwTimes::M5Compute(ticks)));
            eqs!(slot.retire_hardirq(c, 1) => 1, usage.ns(ENGINE_COMPUTE) => i * 1000);
        }
        // Dropping old spans must not allow an old duplicate to count twice.
        let (_, c) = ok!(c4_slot_push(&slot, true, FwTimes::M5Compute([48, 72])));
        eqs!(slot.retire_hardirq(c, 1) => 1, usage.ns(ENGINE_COMPUTE) => n * 1000);
    }

    #[test]
    fn test_fdinfo_unresolved_wait() {
        use fence::{FwTimes, ENGINE_COMPUTE};
        let (usage, slot) = c4_usage_slot!();
        let ptr = core::ptr::null();
        let src = Some(usage.wait_for(3, 1, 0, &[(5, 1, 1)]));
        let (_, c) = ok!(c4_slot_push(&slot, true, FwTimes::M5Compute([24, 240])));
        checks!(slot.set_submit_meta(c, src, 1, false, false, ptr, None).is_none());
        // Lose the producer and fill the bounded wait table before retirement.
        for kick in 2..=fence::STAMP_RING_SIZE as u64 + 2 {
            let _ = usage.wait_for(3, kick, 0, &[(5, kick, 1)]);
        }
        eqs!(slot.retire_hardirq(c, 1) => 1, usage.ns(ENGINE_COMPUTE) => 0);
        let (_, next) = ok!(c4_slot_push(&slot, true, FwTimes::M5Compute([240, 264])));
        let independent = Some(fence::EngineKick::new(4));
        checks!(slot.set_submit_meta(next, independent, 1, false, false, ptr, None).is_none());
        eqs!(slot.retire_hardirq(next, 1) => 1, usage.ns(ENGINE_COMPUTE) => 1000);
    }

    #[test]
    fn test_m5_compute_record_ticks() {
        use fence::{EngineTime, FwTimes, ENGINE_COMPUTE};
        let freq = fence::COMMAND_TIMESTAMP_HZ;
        let mk = |id| Value::value(kernel::sync::Arc::pin_init(
            fence::StampSlot::new(id, core::ptr::null_mut()), GFP_KERNEL,
        ));
        let push = |slot: &fence::StampSlot, ft: FwTimes, kick: u64| {
            let (_, s) = Value::value(
                slot.push_full(&mut Value::value(slot.prepare(true))?, None, ft),
            )?;
            slot.set_kick(s, kick);
            Some(s)
        };
        let hw = |s: u64| s & 0x00ff_ffff;
        let usage = ok!(EngineTime::new(true));
        let slot = ok!(mk(33));
        slot.set_usage(usage.clone());
        let (s1, s2) = (
            ok!(push(&slot, FwTimes::M5Compute([0; 2]), 0x100_0000_0005)),
            ok!(push(&slot, FwTimes::M5Compute([0; 2]), 0x100_0000_0006)),
        );
        checks!(slot.awaits_compute_record(hw(s2)));
        slot.note_compute_record(0x7, 10, 20);
        slot.note_compute_record(0x6, 1000 + freq, 1000 + 2 * freq);
        checks!(slot.awaits_compute_record(hw(s2)), !slot.awaits_compute_record(hw(s1) - 1));
        slot.note_compute_record(0x5, 1000, 1000 + freq / 2);
        checks!(!slot.awaits_compute_record(hw(s2)));
        eqs!(slot.retire_hardirq(s2, 1) => 2, usage.ns(ENGINE_COMPUTE) => 1_500_000_000);

        let g17p = ok!(mk(34));
        let s3 = ok!(push(&g17p, FwTimes::G17pCompute([0; 2]), 0x200_0000_0009));
        checks!(g17p.awaits_compute_record(hw(s3)));
        g17p.note_compute_record(0x9, 2000, 2000 + freq);
        checks!(!g17p.awaits_compute_record(hw(s3)));

        let late = ok!(EngineTime::new(false));
        g17p.set_usage(late.clone());
        let s4 = ok!(push(&g17p, FwTimes::G17pCompute([0; 2]), 0x200_0000_000a));
        eqs!(g17p.retire_hardirq(hw(s4), 1) => 2, late.ns(ENGINE_COMPUTE) => 1_000_000_000);
        for _ in 0..2 {
            g17p.note_compute_record(0xa, 2000 + 2 * freq, 2000 + 2 * freq + freq / 4);
            eqs!(late.ns(ENGINE_COMPUTE) => 1_250_000_000);
        }
    }

    #[test]
    fn test_compute_record_preemption_preserves_earliest_start() {
        use fence::{EngineTime, FwTimes, ENGINE_COMPUTE, ENGINE_RENDER};
        use kernel::dma_fence::RawDmaFence;
        let freq = fence::COMMAND_TIMESTAMP_HZ;
        let mk = |id| kernel::sync::Arc::pin_init(
            fence::StampSlot::new(id, core::ptr::null_mut()), GFP_KERNEL,
        );
        let push = |slot: &fence::StampSlot, ft: FwTimes, kick: u64| {
            let (_, s) = Value::value(
                slot.push_full(&mut Value::value(slot.prepare(true))?, None, ft),
            )?;
            slot.set_kick(s, kick);
            Some(s)
        };
        let hw = |s: u64| s & 0x00ff_ffff;
        let encode_ctrl = |qid: usize, kick: u64| -> u64 {
            ((qid as u64 & 0x7f) << 9)
                | ((kick & 0xff) << 48)
                | (((kick >> 8) & 0xffff_ffff) << 16)
        };

        // 1. Two-record preemption for M5Compute and G17pCompute (in-order and out-of-order).
        let usage = ok!(EngineTime::new(true));
        let slot = ok!(mk(40));
        slot.set_usage(usage.clone());
        let s1 = ok!(push(&slot, FwTimes::M5Compute([0; 2]), 0x100_0000_0011));
        let s2 = ok!(push(&slot, FwTimes::M5Compute([0; 2]), 0x100_0000_0012));
        slot.note_compute_record(0x11, 1000, 1000 + freq / 4);
        slot.note_compute_record(0x11, 1000 + freq / 2, 1000 + freq);
        // Out-of-order arrival still keeps earliest non-zero start and latest end.
        let t2 = 1000 + 2 * freq;
        slot.note_compute_record(0x12, t2 + freq / 2, t2 + freq);
        slot.note_compute_record(0x12, t2, t2 + freq / 4);
        checks!(!slot.awaits_compute_record(hw(s2)));
        eqs!(slot.retire_hardirq(s2, 1) => 2, usage.ns(ENGINE_COMPUTE) => 2_000_000_000);
        let _ = s1;

        let g17p_usage = ok!(EngineTime::new(false));
        let g17p = ok!(mk(41));
        g17p.set_usage(g17p_usage.clone());
        let sg = ok!(push(&g17p, FwTimes::G17pCompute([0; 2]), 0x200_0000_0021));
        g17p.note_compute_record(0x21, 2000, 2000 + freq / 4);
        g17p.note_compute_record(0x21, 2000 + freq * 3 / 4, 2000 + freq);
        checks!(!g17p.awaits_compute_record(hw(sg)));
        eqs!(g17p.retire_hardirq(sg, 1) => 1, g17p_usage.ns(ENGINE_COMPUTE) => 1_000_000_000);

        // 2. In-place start overwrite across CompScan::fold_step + note_compute_record,
        //    preserving awaits_compute_record() invariance until end != 0.
        let fold_usage = ok!(EngineTime::new(true));
        let fslot = ok!(mk(42));
        fslot.set_usage(fold_usage.clone());
        let sf1 = ok!(push(&fslot, FwTimes::M5Compute([0; 2]), 0x300_0000_0031));
        let sf2 = ok!(push(&fslot, FwTimes::M5Compute([0; 2]), 0x300_0000_0032));
        let sf3 = ok!(push(&fslot, FwTimes::M5Compute([0; 2]), 0x300_0000_0033));
        let mut scan = ok!(fw::CompScan::new_for_test(8));
        let mut ring = [(0u64, 0u64, 0u64); 8];
        let c1 = encode_ctrl(7, 0x31);
        eqs!(fw::decode_compute_record_control(c1) => (7, 0x31));
        let deliver = |ctrl: u64, start: u64, end: u64| {
            let (qid, kick) = fw::decode_compute_record_control(ctrl);
            if qid == 7 {
                fslot.note_compute_record(kick, start, end);
            }
        };

        // Poll 1: control visible, start=0, end=0 -> stays awaited.
        ring[0] = (c1, 0, 0);
        scan.fold_step(|at| ring[at], deliver);
        checks!(fslot.awaits_compute_record(hw(sf1)));

        // Poll 2: kick starts (start=1000, end=0) -> latches first_start, still awaited.
        ring[0] = (c1, 1000, 0);
        scan.fold_step(|at| ring[at], deliver);
        checks!(fslot.awaits_compute_record(hw(sf1)));

        // Poll 3: preempted & resumed in-place (start overwritten to 1000 + freq/2, end=0).
        ring[0] = (c1, 1000 + freq / 2, 0);
        scan.fold_step(|at| ring[at], deliver);
        checks!(fslot.awaits_compute_record(hw(sf1)));

        // Poll 4: finishes (end = 1000 + freq) -> delivers earliest start 1000, clears awaited.
        ring[0] = (c1, 1000 + freq / 2, 1000 + freq);
        scan.fold_step(|at| ring[at], deliver);
        checks!(!fslot.awaits_compute_record(hw(sf1)));

        // Record first seen with non-zero start and end=0, then overwritten in-place and finished.
        let c2 = encode_ctrl(7, 0x32);
        let t2 = 1000 + 2 * freq;
        ring[1] = (c2, t2, 0);
        scan.fold_step(|at| ring[at], deliver);
        checks!(fslot.awaits_compute_record(hw(sf2)));
        ring[1] = (c2, t2 + freq * 3 / 4, t2 + freq);
        scan.fold_step(|at| ring[at], deliver);
        checks!(!fslot.awaits_compute_record(hw(sf2)));

        // Resync path also preserves latched first_start and does not leak across slot reuse.
        let c3_old = encode_ctrl(7, 0x99);
        ring[2] = (c3_old, 50, 0);
        scan.fold_step(|at| ring[at], deliver);
        let c3 = encode_ctrl(7, 0x33);
        let t3 = 1000 + 4 * freq;
        ring[2] = (c3, t3, 0);
        scan.resync(|at| ring[at], deliver);
        checks!(fslot.awaits_compute_record(hw(sf3)));
        ring[2] = (c3, t3 + freq / 2, t3 + freq);
        scan.resync(|at| ring[at], deliver);
        checks!(!fslot.awaits_compute_record(hw(sf3)));

        eqs!(fslot.retire_hardirq(sf3, 1) => 3, fold_usage.ns(ENGINE_COMPUTE) => 3_000_000_000);

        // 3. Long-running unfinished kick is not evicted by >COMP_UNFINISHED sequential
        //    short kicks that finish and leave holes, and mid-resume end < start stays latched.
        let hole_usage = ok!(EngineTime::new(true));
        let hslot = ok!(mk(43));
        hslot.set_usage(hole_usage.clone());
        let sh_long = ok!(push(&hslot, FwTimes::M5Compute([0; 2]), 0x400_0000_0040));
        let mut hscan = ok!(fw::CompScan::new_for_test(16));
        let mut hring = [(0u64, 0u64, 0u64); 16];
        let mut delivered: (u64, u64, u64) = (0, 0, 0);
        let c_long = encode_ctrl(7, 0x40);
        let t_long = 10_000;
        hring[0] = (c_long, t_long, 0);
        hscan.fold_step(|at| hring[at], |c, s, e| {
            delivered = (c, s, e);
            let (qid, kick) = fw::decode_compute_record_control(c);
            if qid == 7 { hslot.note_compute_record(kick, s, e); }
        });
        for i in 1usize..=10 {
            let cs = encode_ctrl(8, 0x50 + i as u64);
            let ts = t_long + (i as u64) * (freq / 10);
            hring[i] = (cs, ts, 0);
            hscan.fold_step(|at| hring[at], |_, _, _| {});
            hring[i] = (cs, ts, ts + freq / 20);
            hscan.fold_step(|at| hring[at], |_, _, _| {});
        }
        // Mid-resume inverted timestamps (end < start) stay awaited and keep t_long.
        hring[0] = (c_long, t_long + freq / 2, t_long + freq / 4);
        hscan.fold_step(|at| hring[at], |c, s, e| {
            delivered = (c, s, e);
            let (qid, kick) = fw::decode_compute_record_control(c);
            if qid == 7 { hslot.note_compute_record(kick, s, e); }
        });
        checks!(hslot.awaits_compute_record(hw(sh_long)));
        // Final completion delivers latched t_long and final end.
        hring[0] = (c_long, t_long + freq / 2, t_long + freq);
        hscan.fold_step(|at| hring[at], |c, s, e| {
            delivered = (c, s, e);
            let (qid, kick) = fw::decode_compute_record_control(c);
            if qid == 7 { hslot.note_compute_record(kick, s, e); }
        });
        eqs!(delivered => (c_long, t_long, t_long + freq));
        checks!(!hslot.awaits_compute_record(hw(sh_long)));
        eqs!(hslot.retire_hardirq(sh_long, 1) => 1, hole_usage.ns(ENGINE_COMPUTE) => 1_000_000_000);

        // 4. Late completion after retirement still preserves latched first_start via late_kicks.
        let late_usage = ok!(EngineTime::new(true));
        let lslot = ok!(mk(44));
        lslot.set_usage(late_usage.clone());
        let sl = ok!(push(&lslot, FwTimes::M5Compute([0; 2]), 0x500_0000_0061));
        let mut lscan = ok!(fw::CompScan::new_for_test(8));
        let mut lring = [(0u64, 0u64, 0u64); 8];
        let cl = encode_ctrl(7, 0x61);
        lring[0] = (cl, 5000, 0);
        lscan.fold_step(|at| lring[at], |c, s, e| {
            let (qid, kick) = fw::decode_compute_record_control(c);
            if qid == 7 { lslot.note_compute_record(kick, s, e); }
        });
        // Retire before end arrives -> enters late_kicks, EngineTime still 0.
        eqs!(lslot.retire_hardirq(sl, 1) => 1, late_usage.ns(ENGINE_COMPUTE) => 0);
        lring[0] = (cl, 5000 + freq / 2, 5000 + freq);
        lscan.fold_step(|at| lring[at], |c, s, e| {
            let (qid, kick) = fw::decode_compute_record_control(c);
            if qid == 7 { lslot.note_compute_record(kick, s, e); }
        });
        eqs!(late_usage.ns(ENGINE_COMPUTE) => 1_000_000_000);

        // 5. Invalid kick/start/end inputs do not corrupt unpublished or awaited entries,
        //    while G17pCompute start == end (unexecuted) remains accepted.
        let islot = ok!(mk(45));
        let (f_unpub, s_unpub) = ok!(islot.push_full(
            &mut ok!(islot.prepare(true)),
            None,
            FwTimes::M5Compute([0; 2]),
        ));
        islot.note_compute_record(0, 100, 200);
        checks!(islot.awaits_compute_record(hw(s_unpub)));
        islot.set_kick(s_unpub, 0x600_0000_0071);
        islot.note_compute_record(0x71, 100, 0);
        islot.note_compute_record(0x71, 200, 100);
        checks!(islot.awaits_compute_record(hw(s_unpub)));
        let _ = f_unpub;
        eqs!(islot.retire_hardirq(s_unpub, 1) => 1);

        let g17p_unexec = ok!(mk(46));
        let (f_unexec, s_unexec) = ok!(g17p_unexec.push_full(
            &mut ok!(g17p_unexec.prepare(true)),
            None,
            FwTimes::G17pCompute([0; 2]),
        ));
        g17p_unexec.set_kick(s_unexec, 0x700_0000_0072);
        g17p_unexec.note_compute_record(0x72, 3000, 3000);
        checks!(!g17p_unexec.awaits_compute_record(hw(s_unexec)));
        eqs!(g17p_unexec.retire_hardirq(s_unexec, 1) => 1);
        eqs!(shim::fence_error(f_unexec.raw()) => ENODATA.to_errno());

        // 6. Wrapped 40-bit kick (low word 0) with a firmware wait dependency and preemption:
        //    fdinfo excludes the wait before FS end without losing pre-preemption execution,
        //    while raw timestamps preserve the earliest start.
        let wait_usage = ok!(EngineTime::new(true));
        let wrend = ok!(mk(47));
        let wcomp = ok!(mk(48));
        wrend.set_usage(wait_usage.clone());
        wcomp.set_usage(wait_usage.clone());
        let wpass = [10, 20, 1000, 1000 + freq / 4];
        let (_, wr) = ok!(c4_slot_push(&wrend, false, FwTimes::M5Render(wpass.as_ptr())));
        let ptr = core::ptr::null();
        let fs = Some(fence::EngineKick::new(5));
        checks!(wrend.set_submit_meta(wr, fs, 11, false, false, ptr, None).is_none());
        let (_, wc) = ok!(c4_slot_push(&wcomp, true, FwTimes::M5Compute([0; 2])));
        let wsrc = Some(wait_usage.wait_for(3, 1u64 << 40, 0, &[(5, 11, 1)]));
        checks!(wcomp.set_submit_meta(wc, wsrc, 1u64 << 40, false, false, ptr, None).is_none());
        wcomp.note_compute_record(0, 1000, 1000 + freq / 2);
        wcomp.note_compute_record(0, 1000 + 3 * freq / 4, 1000 + freq);
        checks!(!wcomp.awaits_compute_record(hw(wc)));
        eqs!(wrend.retire_hardirq(wr, 1) => 1, wait_usage.ns(ENGINE_RENDER) => 250_000_000);
        let mut wraw = (0, 0, false);
        eqs!(wcomp.retire_hardirq_with_feed(wc, 1, |s, e, m| wraw = (s, e, m)) => 1);
        checks!(wraw == (1000, 1000 + freq, true));
        eqs!(wait_usage.ns(ENGINE_COMPUTE) => 750_000_000);
    }

    #[test]
    fn test_classic_fw_times_charge_engine_time() {
        use fence::{EngineTime, FwTimes, ENGINE_COMPUTE, ENGINE_RENDER, ENGINE_TILING};
        let freq = fence::COMMAND_TIMESTAMP_HZ;
        let usage = ok!(EngineTime::new(false));
        let slot = ok!(kernel::sync::Arc::pin_init(
            fence::StampSlot::new(3, core::ptr::null_mut()), GFP_KERNEL,
        ));
        slot.set_usage(usage.clone());
        let (s, e) = (0x1_0000_1000u64, 0x1_0000_1000u64 + 2 * freq);
        let work = [0, s as u32, (s >> 32) as u32, e as u32, (e >> 32) as u32, 0, 0, 0];
        let p = work.as_ptr().cast::<u8>().wrapping_add(4);
        let _ = ok!(slot.push_full(&mut ok!(slot.prepare(true)), None, FwTimes::ClassicCompute(p)));
        let pass: [u64; 6] = [100, 100 + freq, 7, 7, 200 + freq, 200 + 4 * freq];
        let (_, last) = ok!(slot.push_full(
            &mut ok!(slot.prepare(false)), None, FwTimes::ClassicRender(pass.as_ptr().cast()),
        ));
        eqs!(
            slot.retire_hardirq(last, 1) => 2, usage.ns(ENGINE_COMPUTE) => 2_000_000_000,
            usage.ns(ENGINE_TILING) => 1_000_000_000, usage.ns(ENGINE_RENDER) => 3_000_000_000,
        );
    }

    #[test]
    fn test_classic_restart_suspect_compute() {
        use fence::FwTimes;
        use kernel::dma_fence::RawDmaFence;
        let (s, e) = (0x1_0000_1000u64, 0x1_0000_1000u64 + fence::COMMAND_TIMESTAMP_HZ);
        let (ticks, zero) = ([s as u32, (s >> 32) as u32, e as u32, (e >> 32) as u32], [0u32; 4]);
        let (ran, unrun) = (FwTimes::ClassicCompute(ticks.as_ptr().cast()),
            FwTimes::ClassicCompute(zero.as_ptr().cast()));
        let slot = stamp_slot!(3);
        let (done, sd) = ok!(slot.push_full(&mut ok!(slot.prepare(true)), None, unrun));
        let (cancelled, _) = ok!(slot.push_full(&mut ok!(slot.prepare(true)), None, unrun));
        let (finished, _) = ok!(slot.push_full(&mut ok!(slot.prepare(true)), None, ran));
        let (sampler, _) = ok!(slot.push_full(&mut ok!(slot.prepare(true)), None, FwTimes::None));
        let (render, sr) = ok!(slot.push_full(&mut ok!(slot.prepare(false)), None, FwTimes::None));
        let (queued, _) = ok!(slot.push_full(&mut ok!(slot.prepare(true)), None, unrun));
        eqs!(slot.retire_hardirq(sd, 1) => 1, slot.mark_classic_restart() => 4,
            slot.retire_hardirq(sr, 1) => 4);
        slot.abort_all(ECANCELED);
        for (f, err) in [(&done, 0), (&cancelled, ECANCELED.to_errno()), (&finished, 0),
            (&sampler, ECANCELED.to_errno()), (&render, 0), (&queued, ECANCELED.to_errno())] {
            checks!(shim::fence_is_signaled(f.raw()));
            eqs!(shim::fence_error(f.raw()) => err);
        }
        let (next, sn) = ok!(slot.push_full(&mut ok!(slot.prepare(true)), None, unrun));
        eqs!(slot.retire_hardirq(sn, 1) => 1, shim::fence_error(next.raw()) => 0);
    }

    #[test]
    fn test_kick_fences_reserved_unlocked() {
        use kernel::dma_fence::{Fence, RawDmaFence};
        let seqno = |f: &Fence| shim::fence_context_seqno(f.raw()).1;
        let slot = stamp_slot!(9);
        let mut plan = queue::KeepPlan::new([true, true]);
        ok!(plan.reserve_fences(3));
        eqs!(plan.fences.len() => 3);
        // The backlog worker can publish on the same slot before the kick takes the queue mutex.
        let (f, mut stamp) = ok!(slot.push(true));
        let mut last = seqno(&f);
        for left in [2usize, 1, 0] {
            let mut prep = ok!(slot.prepare_reserved(true, &mut plan.fences));
            eqs!(plan.fences.len() => left);
            let (f, s) = ok!(slot.push_full(&mut prep, None, fence::FwTimes::None));
            checks!(seqno(&f) > last);
            (last, stamp) = (seqno(&f), s);
        }
        eqs!(slot.retire_hardirq(stamp, 1) => 4);
        // Not one for each command of a ring full of small ones.
        ok!(plan.reserve_fences(4096));
        checks!(plan.fences.len() >= fence::STAMP_RING_SIZE, plan.fences.len() < 4096);
    }

    /// A fragment wait stands in for the tilemap owner's tiling only at or past its render.
    #[test]
    fn test_classic_ct_wait() {
        use queue::classic_ct_wait as ct;
        eqs!(ct(None, None) => None, ct(None, Some(0x500)) => None,
            ct(Some(0x500), None) => Some(0x500), ct(Some(0x500), Some(0x400)) => Some(0x500),
            ct(Some(0x500), Some(0x500)) => None, ct(Some(0x500), Some(0x900)) => None,
            ct(Some(0xffff_ff00), Some(0x100)) => None,
            ct(Some(0x100), Some(0xffff_ff00)) => Some(0x100));
    }

    /// Tiling that names no render waits for the one its fragment stage names if an earlier
    /// render's tiling skipped it, and for nothing past what that tiling could have waited for.
    #[test]
    fn test_inherited_tiling_wait() {
        /* The Classic stamp wraps at the 2nd, 3rd and 4th render, HAL200's kick passes 32 bits. */
        for base in [0, 0xff_fffe, 0xff_fffd, 0xff_fffc, 0xffff_fffd] {
            let run = |steps: &[_]| check_tiling_waits(base, steps);
            /* Render 3 needs only render 1, and render 4 samples what render 2 writes. */
            run(&[(0, 0, 0, 0), (0, 0, 0, 0), (2, 2, 0, 1), (0, 2, 0, 2)]);
            /* No tiling named a render. */
            run(&[(0, 0, 0, 0), (0, 1, 0, 0), (0, 2, 0, 0), (0, 1, 0, 0)]);
            /* Renders 3 and 4 came after the tiling that could have waited for them. */
            run(&[(0, 0, 0, 0), (0, 0, 0, 0), (2, 2, 0, 1), (0, 1, 0, 2), (0, 1, 0, 0)]);
            run(&[(0, 0, 0, 0), (0, 0, 0, 0), (2, 2, 0, 1), (0, 0, 0, 0), (0, 1, 0, 2)]);
            /* The next tiling that names a render moves that bound. */
            run(&[(0, 0, 0, 0), (0, 0, 0, 0), (2, 2, 0, 1), (3, 3, 0, 1), (0, 2, 0, 3)]);
            /* The ring already waits for the render, or for a later one. */
            run(&[(0, 0, 0, 0), (0, 0, 0, 0), (2, 2, 0, 1), (0, 3, 0, 0), (0, 3, 0, 2)]);
            run(&[(0, 0, 0, 0), (0, 0, 0, 0), (1, 1, 0, 2), (0, 2, 0, 0), (0, 4, 0, 0)]);
            /* A wait for the render before leaves the later one to wait for. */
            run(&[(0, 0, 0, 0), (0, 0, 0, 0), (0, 0, 0, 0), (3, 3, 0, 1), (0, 3, 0, 2),
                (0, 3, 0, 3)]);
            /* The render retired, or did after render 3 skipped it. */
            run(&[(0, 0, 0, 0), (0, 0, 0, 0), (2, 2, 0, 1), (0, 2, 2, 0)]);
            run(&[(0, 0, 0, 0), (0, 0, 0, 0), (2, 2, 1, 0), (0, 2, 1, 2), (0, 3, 2, 0)]);
            /* What it names still runs, but all that tiling could have waited for retired. */
            run(&[(0, 0, 0, 0), (0, 0, 0, 0), (2, 2, 0, 1), (0, 1, 2, 0)]);
        }
    }

    /// On Classic, `classic_ta_fs_wait` tracks only `ta_prior_render` without inheriting
    /// `TilingWaits`, while `classic_fs_prior_wait` places `frag_prior_render` on `CL_R_FS_RING_OFF`.
    #[test]
    fn test_classic_split_ta_fs_sequence() {
        use queue::RenderMark;
        for base in [0u64, 0xff_fffe, 0xff_fffd, 0xff_fffc] {
            let mut log = ok!(queue::RenderLog::new());
            let mut c = ring::DecodedCmd::zeroed();
            let steps: &[(u64, u64, u64, u64, u64)] = &[
                /* (ta, frag, retired, want_ta_kick, want_fs_kick) */
                (0, 0, 0, 0, 0),
                (0, 0, 0, 0, 0),
                /* Render 3 waits on render 1 in TA (which also covers frag=2). */
                (2, 2, 0, 1, 0),
                /* Render 4 has ta=0, frag=2: TA does not inherit render 3's wait; FS waits on 2. */
                (0, 2, 0, 0, 2),
                /* Render 5 has ta=4, frag=1: TA waits on 1, FS waits on 4 (full TA || 3D). */
                (4, 1, 0, 1, 4),
                /* Render 6 has ta=0, frag=1: TA runs free, FS waits on 5. */
                (0, 1, 0, 0, 5),
                /* Render 7 with render 2 retired: ta=5 -> retired (None), frag=1 -> FS waits on 6. */
                (5, 1, 2, 0, 6),
            ];
            for (seq, &(ta, frag, retired, want_ta, want_fs)) in (1u64..).zip(steps) {
                c.rseq = seq;
                c.render.ta_prior_render = ta;
                c.render.frag_prior_render = frag;
                let own = RenderMark { seq, kick: base + seq, stamp: 3, pair: 0, initbm: false };
                let at = |n: u64| (n != 0).then_some(((base + n) as u32) << 8);
                let got_ta = queue::classic_ta_fs_wait(&log, &c, own, base + retired, false);
                let got_fs = queue::classic_fs_prior_wait(
                    &log, &c, own, got_ta, base + retired, false,
                );
                eqs!(got_ta => at(want_ta), got_fs => at(want_fs));
                log.note(own);
            }
        }
    }

    #[test]
    fn test_sksm_long_job_execution_renewals() {
        use fw::{sksm_head_watch, sksm_renewal, HeadWatch, Renewal};
        let (mut h, mut short) = (HeadWatch::default(), HeadWatch::default());
        for at in [2000, 4000, 6000, 8000] {
            assert_eq!(sksm_renewal(&mut h, at, 2000, true, false, None), Some(Renewal::Execution));
        }
        eqs!(h.execution => 4, sksm_renewal(&mut h, 10_000, 2000, true, false, None) => None,
             sksm_renewal(&mut h, 10_000, 2000, true, true, None) => Some(Renewal::Shared),
             sksm_renewal(&mut short, 2000, 2000, false, false, None) => None,
             sksm_head_watch(5, Some(h.account()), 2_000_000_000).execution => 4);
    }

    #[test]
    fn test_out_fence_signalled_drops_children() {
        use kernel::dma_fence::RawDmaFence;
        // SAFETY: the caller passes a live `dma_fence` reference.
        let refs = |f: *mut kernel::bindings::dma_fence| unsafe {
            (*f).refcount.refcount.refs.counter
        };
        let lock = ok!(kernel::sync::Arc::pin_init(
            kernel::sync::new_spinlock_irq!(()), GFP_KERNEL,
        ));
        let slot = stamp_slot!(25, 0);
        let (f, s) = ok!(slot.push(false));
        let inner = ok!(shim::OutFence::new()).arm(&[f.raw()], None);
        let outer = ok!(shim::OutFence::new()).arm(&[inner.raw()], None);
        {
            /* Stamps retire with interrupts off under the firmware's slot table lock. */
            let _guard = lock.lock();
            eqs!(slot.retire_hardirq(s, 1) => 1);
        }
        ok!(shim::fence_wait(outer.raw(), 1000));
        /* Without a retiring stamp on this CPU the completion runs from irq_work: let it end. */
        kernel::time::delay::fsleep(kernel::time::Delta::from_millis(20));
        eqs!(refs(inner.raw()) => 1, refs(f.raw()) => 1);
    }

    #[test]
    fn test_out_fence_nested_release() {
        use kernel::dma_fence::RawDmaFence;
        const DEPTH: usize = 4096;
        for exported in [false, true] {
            let first = ok!(shim::OutFence::new()).defer();
            let mut last = first.clone();
            for _ in 0..DEPTH {
                let out = ok!(shim::OutFence::new());
                last = if exported {
                    out.arm_exported(&[last.raw()], None, false)
                } else {
                    out.arm(&[last.raw()], None)
                };
            }
            assert!(!shim::fence_is_signaled(last.raw()));
            shim::out_resolve(&first, &[], None);
            ok!(shim::fence_wait(last.raw(), 30_000));
            drop(first);
            drop(last);
        }
    }

    #[test]
    fn test_classic_cross_queue_pin_and_adoption() {
        use kernel::dma_fence::RawDmaFence;
        use kernel::sync::Arc;
        for chip_id in [0x8122u32, 0x6030, 0x6031, 0x6032, 0x6034, 0x8132] {
            let spec = ok!(chip::lookup_by_id(chip_id));
            checks!(
                spec.firmware_cross_waits(),
                spec.firmware_render_cross_waits(),
                !spec.compute_visible_completion(),
            );
        }
        let pin = ok!(fw::ClassicPipePin::new(0x21, 0x70_0001_0000));
        eqs!(pin.pin_count() => 0);
        pin.rgen.store(7, core::sync::atomic::Ordering::Relaxed);
        pin.vm_id.store(42, core::sync::atomic::Ordering::Release);

        let prod_slot = stamp_slot!(21);
        let cons_slot = stamp_slot!(22);
        let (pf, p1) = ok!(prod_slot.push(true));
        let (cf, c_stamp) = ok!(cons_slot.push(true));
        fence::export_source(
            &pf,
            fence::FwSource {
                qid: 0x21, ts: 0x100, render: false, vm: 42, gen: 7, has_host_ts: false,
            },
        );

        let mut waits = queue::FwWaits::new();
        /* Cross-VM fence must be rejected. */
        assert!(!waits.adopt(&pf, 99, true));
        /* Same-VM fence is adopted. */
        assert!(waits.adopt(&pf, 42, true));
        let mut out: [Option<(fence::FwSource, kernel::dma_fence::Fence)>; 2] =
            [const { None }; 2];
        /* Own event_id is skipped for compute self-waits. */
        eqs!(waits.peek_classic_sources(true, 0, Some(0x21), &mut out) => 0);
        /* Foreign queue sees the source; settling + marking taken records per-engine consumption
         * for this reset generation only so subsequent cmds in a multi-cmd kick do not re-check
         * already-emitted foreign waits against local barriers. */
        assert!(waits.settled(true, 0, 7));
        checks!(!waits.is_taken(true, 0, 7), !waits.is_taken(false, 0, 7));
        eqs!(waits.peek_classic_sources(true, 0, Some(0x22), &mut out) => 1);
        waits.mark_classic_taken(true, 0);
        checks!(
            waits.is_taken(true, 0, 7),
            !waits.is_taken(false, 0, 7),
            !waits.is_taken(true, 0, 8),
        );
        eqs!(waits.peek_classic_sources(true, 0, Some(0x22), &mut out) => 0);

        /* Pin held by consumer StampSlot drops to 0 on retirement; head_waiting_on_producer
         * tracks unsignaled firmware producers so watchdog / long-compute accounting pauses. */
        pin.pins.fetch_add(1, core::sync::atomic::Ordering::AcqRel);
        let guard = fw::ClassicPipePinGuard(Arc::clone(&pin));
        eqs!(pin.pin_count() => 1);
        checks!(!cons_slot.head_waiting_on_producer());
        cons_slot.set_producer(c_stamp, &pf);
        cons_slot.set_classic_pin(c_stamp, guard);
        checks!(cons_slot.head_waiting_on_producer());
        eqs!(pin.pin_count() => 1);
        eqs!(prod_slot.retire_hardirq(p1, 1) => 1);
        checks!(!cons_slot.head_waiting_on_producer());
        eqs!(cons_slot.retire_hardirq(c_stamp, 1) => 1);
        eqs!(pin.pin_count() => 0);
        assert!(shim::fence_is_signaled(cf.raw()));

        /* Producer failure propagates ECANCELED to consumer. */
        let (pf2, p2) = ok!(prod_slot.push(true));
        let (cf2, c2) = ok!(cons_slot.push(true));
        pin.pins.fetch_add(1, core::sync::atomic::Ordering::AcqRel);
        let guard2 = fw::ClassicPipePinGuard(Arc::clone(&pin));
        cons_slot.set_producer(c2, &pf2);
        cons_slot.set_classic_pin(c2, guard2);
        eqs!(pin.pin_count() => 1);
        prod_slot.abort_all(EIO);
        assert!(shim::fence_error(pf2.raw()) < 0);
        eqs!(cons_slot.retire_hardirq(c2, 2) => 1);
        eqs!(pin.pin_count() => 0);
        eqs!(shim::fence_error(cf2.raw()) => ECANCELED.to_errno());
        let _ = p2;

        /* Producer table pinning: vm_id == 0 is always rejected, clearing vm_id while a
         * guard is held blocks new pins both during and after the guard's lifetime, and
         * writing rgen before vm_id (Release) publishes the new (vm_id, rgen) pair. */
        let mut table: [Option<Arc<fw::ClassicPipePin>>; 0x22] = [const { None }; 0x22];
        table[0x21] = Some(Arc::clone(&pin));

        /* vm_id == 0 must always be rejected even if the pin itself holds vm_id == 0. */
        let zero_pin = ok!(fw::ClassicPipePin::new(0x20, 0x70_0002_0000));
        table[0x20] = Some(Arc::clone(&zero_pin));
        assert!(fw::pin_classic_producer_in(&table, 0x20, 0, 0).is_none());

        /* Active guard held when vm_id is cleared under the table lock. */
        let held = fw::pin_classic_producer_in(&table, 0x21, 42, 7);
        assert!(held.is_some());
        eqs!(pin.pin_count() => 1);
        fw::clear_classic_producer_vm(&table, &pin);
        assert!(fw::pin_classic_producer_in(&table, 0x21, 42, 7).is_none());
        assert!(fw::pin_classic_producer_in(&table, 0x21, 0, 7).is_none());
        eqs!(pin.pin_count() => 1);
        drop(held);
        eqs!(pin.pin_count() => 0);
        assert!(fw::pin_classic_producer_in(&table, 0x21, 42, 7).is_none());

        /* Re-publish with rgen before vm_id (Release): old pair rejected, new pair accepted. */
        pin.rgen.store(8, core::sync::atomic::Ordering::Relaxed);
        pin.vm_id.store(43, core::sync::atomic::Ordering::Release);
        assert!(fw::pin_classic_producer_in(&table, 0x21, 42, 7).is_none());
        assert!(fw::pin_classic_producer_in(&table, 0x21, 43, 7).is_none());
        let repinned = fw::pin_classic_producer_in(&table, 0x21, 43, 8);
        assert!(repinned.is_some());
        eqs!(pin.pin_count() => 1);
        let guard = ok!(repinned);
        checks!(!guard.is_render(), !guard.had_initbm());
        eqs!(guard.barrier_stamp_va(false) => 0x70_0001_0000,
             guard.barrier_stamp_va(true) => 0x70_0001_0000);
        drop(guard);

        /* Render producer pin: render->render uses fw_stamp_va, render->compute uses
         * user_stamp_va, had_initbm tracks pending InitBM across stamps. */
        let rpin = ok!(fw::ClassicPipePin::new_render(0x11, 0x70_0003_0000, 0x70_0004_0000));
        rpin.had_initbm.store(true, core::sync::atomic::Ordering::Release);
        rpin.rgen.store(9, core::sync::atomic::Ordering::Relaxed);
        rpin.vm_id.store(44, core::sync::atomic::Ordering::Release);
        let mut rtable: [Option<Arc<fw::ClassicPipePin>>; 0x12] = [const { None }; 0x12];
        rtable[0x11] = Some(Arc::clone(&rpin));
        let rguard = ok!(fw::pin_classic_producer_in(&rtable, 0x11, 44, 9));
        checks!(rguard.is_render(), rguard.had_initbm());
        eqs!(rguard.barrier_stamp_va(true) => 0x70_0004_0000,
             rguard.barrier_stamp_va(false) => 0x70_0003_0000);
        drop(rguard);

        /* StampSlot::has_initbm_pending tracks active InitBM renders until retired. */
        let rslot = stamp_slot!(0x71);
        let live = ok!(Arc::new(core::sync::atomic::AtomicU32::new(0), GFP_KERNEL));
        let (_rf1, rs1) = ok!(rslot.push(true));
        checks!(!rslot.has_initbm_pending());
        rslot.note_initbm(rs1, &live);
        let (_rf2, rs2) = ok!(rslot.push(true));
        checks!(rslot.has_initbm_pending());
        eqs!(rslot.retire_hardirq(rs1, 1) => 1);
        checks!(!rslot.has_initbm_pending());
        eqs!(rslot.retire_hardirq(rs2, 2) => 1);
        eqs!(pin.pin_count() => 0);
    }

    #[test]
    fn test_classic_multibank_fault_ambiguity() {
        let mk = |asid: u64| 1u64 | (asid << 17);
        assert_eq!(fw::select_unambiguous_fault(&[(0, 0), (0, 0)]), (0, 0, false));
        assert_eq!(
            fw::select_unambiguous_fault(&[(0, 0), (mk(5), 0x1000)]),
            (mk(5), 0x1000, false),
        );
        assert_eq!(
            fw::select_unambiguous_fault(&[(mk(5), 0x1000), (mk(5), 0x2000)]),
            (mk(5), 0x1000, false),
        );
        assert_eq!(
            fw::select_unambiguous_fault(&[(mk(5), 0x1000), (mk(7), 0x2000)]),
            (0, 0, true),
        );
    }

    #[test]
    fn test_fault_bank_inventory_and_persistent_kill_ack() {
        assert_eq!(ok!(chip::lookup_by_id(0x8132)).fault_banks, 8);
        assert_eq!(ok!(chip::lookup_by_id(0x6030)).fault_banks, 2);
        assert_eq!(ok!(chip::lookup_by_id(0x8140)).fault_banks, 0);
        for spec in chip::CHIPS.iter().filter(|s| s.is_m5_family()) {
            assert_eq!(spec.fault_banks, 0);
        }
        let acked = core::sync::atomic::AtomicBool::new(false);
        assert!(!queue::persist_kill_ack(&acked, 0x42, |_| false));
        assert!(queue::persist_kill_ack(&acked, 0x42, |c| c == 0x42));
        assert!(queue::persist_kill_ack(&acked, 0x42, |_| false));
        assert!(!queue::persist_kill_ack(&acked, 0, |_| true));
    }

    #[test]
    fn test_classic_query_access_ts_barrier() {
        use kernel::dma_fence::RawDmaFence;
        use queue::{compute_needs_ts_barrier, ts_barrier, TsBarrier};
        let no_qa = uapi::drm_aurora_compute_flags_DRM_AURORA_COMPUTE_NO_QUERY_ACCESS;
        checks!(
            compute_needs_ts_barrier(true, 0),
            !compute_needs_ts_barrier(true, no_qa),
            !compute_needs_ts_barrier(false, 0),
        );
        /* Exercise Classic attach_timestamps() -> host_timestamps_writer() -> ts_barrier(). */
        let slot = stamp_slot!(51);
        let (f_ts, s_ts) = ok!(slot.push(false));
        let ts = ok!(fence::TsDropNode::new(KVec::new()));
        checks!(slot.attach_timestamps(s_ts, Some(ts)).is_none());
        let (f_plain, _) = ok!(slot.push(false));
        let writer = slot.host_timestamps_writer();
        checks!(
            writer.as_ref().is_some_and(|w| w.raw() == f_ts.raw()),
            matches!(
                ts_barrier(true, core::slice::from_ref(&writer)),
                TsBarrier::Wait(x) if x.raw() == f_ts.raw()
            ),
            matches!(ts_barrier(false, core::slice::from_ref(&writer)), TsBarrier::Pass),
        );
        eqs!(slot.retire_hardirq(s_ts, 0) => 1);
        checks!(
            slot.host_timestamps_writer().is_none(),
            slot.latest_pending().as_ref().is_some_and(|f| f.raw() == f_plain.raw()),
            matches!(ts_barrier(true, &[None]), TsBarrier::Clear),
        );
        slot.abort_all(ECANCELED);
    }

    #[test]
    fn test_tier3_query_access_ts_barrier() {
        use kernel::dma_fence::RawDmaFence;
        use queue::{tier3_compute_ts_barrier, ForeignTsWriters};
        let no_qa = uapi::drm_aurora_compute_flags_DRM_AURORA_COMPUTE_NO_QUERY_ACCESS;
        let (comp_slot, rend_slot, foreign_slot) =
            (stamp_slot!(52), stamp_slot!(53), stamp_slot!(54));
        let (f_comp, s_comp) = ok!(comp_slot.push(true));
        let (f_rend, s_rend) = ok!(rend_slot.push(true));
        let (f_for, s_for) = ok!(foreign_slot.push(true));
        fence::export_source(&f_for, make_fw_src(54, 0x500, false, 7, 1, true));
        let mut rend_ts = Some(f_rend.clone());
        let mut comp_ts = Some(f_comp.clone());
        let mut foreign = ForeignTsWriters::new();
        let ext = [Some(f_for.clone()), None];
        checks!(foreign.can_record_fences(&ext));
        foreign.record_fences(&ext);

        /* NO_QUERY_ACCESS compute bypasses all host-TS barriers. */
        checks!(
            tier3_compute_ts_barrier(no_qa, 1, 1, &mut rend_ts, &mut comp_ts, &mut foreign)
                .is_none()
        );

        /* Query-access compute waits on prior render TS, then prior compute TS, then foreign TS. */
        checks!(
            tier3_compute_ts_barrier(0, 1, 1, &mut rend_ts, &mut comp_ts, &mut foreign)
                .as_ref().is_some_and(|f| f.raw() == f_rend.raw()),
            tier3_compute_ts_barrier(0, 0, 1, &mut rend_ts, &mut comp_ts, &mut foreign)
                .as_ref().is_some_and(|f| f.raw() == f_comp.raw()),
            tier3_compute_ts_barrier(0, 0, 0, &mut rend_ts, &mut comp_ts, &mut foreign)
                .as_ref().is_some_and(|f| f.raw() == f_for.raw()),
        );

        /* Retiring render clears rend_ts and advances barrier to comp_ts. */
        eqs!(rend_slot.retire_hardirq(s_rend, 0) => 1);
        checks!(
            tier3_compute_ts_barrier(0, 1, 1, &mut rend_ts, &mut comp_ts, &mut foreign)
                .as_ref().is_some_and(|f| f.raw() == f_comp.raw()),
            rend_ts.is_none(),
        );

        /* Retiring compute clears comp_ts and advances barrier to foreign TS. */
        eqs!(comp_slot.retire_hardirq(s_comp, 0) => 1);
        checks!(
            tier3_compute_ts_barrier(0, 1, 1, &mut rend_ts, &mut comp_ts, &mut foreign)
                .as_ref().is_some_and(|f| f.raw() == f_for.raw()),
            comp_ts.is_none(),
        );

        /* Retiring foreign TS clears the barrier completely. */
        eqs!(foreign_slot.retire_hardirq(s_for, 0) => 1);
        checks!(
            tier3_compute_ts_barrier(0, 1, 1, &mut rend_ts, &mut comp_ts, &mut foreign).is_none(),
            foreign.first_pending().is_none(),
        );
    }

    #[test]
    fn test_pending_fences_capture_take_and_clear() {
        use kernel::dma_fence::RawDmaFence;
        let comp_slot = stamp_slot!(26, 0);
        let rend_slot = stamp_slot!(27, 0);
        let foreign_slot = stamp_slot!(28, 0);
        let (fc, sc) = ok!(comp_slot.push(true));
        let (fr, sr) = ok!(rend_slot.push(false));
        let (ff, sf) = ok!(foreign_slot.push(true));

        let mut pf = queue::PendingFences::empty();
        assert!(pf.take().is_none());

        pf.capture(
            [Some(fc.clone()), None, None],
            [Some(fr.clone()), None],
            [Some(ff.clone()), None, None],
        );
        let (comp, rend, foreign) = ok!(pf.take());
        assert!(pf.take().is_none());
        eqs!(
            comp[0].as_ref().map(|f| f.raw()) => Some(fc.raw()),
            rend[0].as_ref().map(|f| f.raw()) => Some(fr.raw()),
            foreign[0].as_ref().map(|f| f.raw()) => Some(ff.raw()),
        );
        drop((comp, rend, foreign));

        // Contrasting error/rollback path: clear() drops all captured references immediately.
        pf.capture(
            [Some(fc.clone()), None, None],
            [Some(fr.clone()), None],
            [Some(ff.clone()), None, None],
        );
        pf.clear();
        assert!(pf.take().is_none());
        eqs!(
            comp_slot.retire_hardirq(sc, 1) => 1,
            rend_slot.retire_hardirq(sr, 1) => 1,
            foreign_slot.retire_hardirq(sf, 1) => 1,
        );
        // SAFETY: local `Fence` handles are live for the duration of this test.
        unsafe {
            eqs!(
                (*fc.raw()).refcount.refcount.refs.counter => 1,
                (*fr.raw()).refcount.refcount.refs.counter => 1,
                (*ff.raw()).refcount.refcount.refs.counter => 1,
            );
        }
    }

    #[test]
    fn test_timeline_burst_gc_and_multileaf_progress_order() {
        use kernel::dma_fence::{FenceChain, RawDmaFence};
        let slot_a = stamp_slot!(29, 0);
        let slot_b = stamp_slot!(30, 0);
        let (w0, c0) = shim::out_waiters();

        let mut page = uapi::drm_aurora_queue_progress {
            ring_cons: 0, pad: 0, completed_timeline: 0,
        };
        let so = ok!(kernel::drm::syncobj::SyncObj::new_kunit());
        // SAFETY: `page` outlives `tl` and `tl.detach()` runs before `page` drops.
        let tl = ok!(unsafe { shim::ProgressTimeline::new(&raw mut page.completed_timeline) });

        // 1) Multi-leaf M5 anchor over final_fence: completed_timeline must already reflect
        //    point 1 as soon as anchor_fence signals, without false waiter counting.
        let (fa1, sa1) = ok!(slot_a.push(true));
        let (fb1, sb1) = ok!(slot_b.push(false));
        let leaves = [fa1.raw(), fb1.raw()];
        let final_fence = ok!(shim::OutFence::new()).arm(&leaves, None);
        let anchor_fence = ok!(shim::OutFence::new()).arm_exported(
            &[final_fence.raw()], None, false,
        );
        so.add_point(ok!(FenceChain::new()), &anchor_fence, 1);
        tl.arm_syncobj(ok!(shim::TimelineNode::new()), &so, &anchor_fence, &final_fence, 1);
        let prev_head = ok!(so.fence_get());
        let scope_prev = ok!(tl.scope_prev(&prev_head));
        let (fa2, sa2) = ok!(slot_a.push(true));
        let scope_next = ok!(shim::OutFence::new()).arm_exported(
            &[scope_prev.raw(), fa2.raw()], None, false,
        );
        eqs!(shim::out_waiters() => (w0, c0));
        // SAFETY: `anchor_fence` is a live `dma_fence` reference owned by this test.
        unsafe { kernel::bindings::dma_fence_enable_signaling(anchor_fence.raw()) };
        eqs!(shim::out_waiters() => (w0 + 1, c0 + 1));

        eqs!(slot_a.retire_hardirq(sa1, 1) => 1);
        assert!(!shim::fence_is_signaled(anchor_fence.raw()));
        eqs!(slot_b.retire_hardirq(sb1, 1) => 1);
        ok!(shim::fence_wait(anchor_fence.raw(), 1000));
        eqs!(shim::out_waiters() => (w0, c0 + 1), page.completed_timeline => 1);
        eqs!(slot_a.retire_hardirq(sa2, 1) => 1);
        ok!(shim::fence_wait(scope_next.raw(), 1000));
        drop((anchor_fence, final_fence, prev_head, scope_prev, scope_next, fa1, fb1, fa2));

        // 2) Unsignaled submit burst (40 queued arms) followed by retirement: rate-limited GC
        //    still collects every signaled inner_chain link on the next arm after completions.
        let mut page_burst = uapi::drm_aurora_queue_progress {
            ring_cons: 0, pad: 0, completed_timeline: 0,
        };
        let so_b = ok!(kernel::drm::syncobj::SyncObj::new_kunit());
        // SAFETY: `page_burst` outlives `tl_b` and `tl_b.detach()` runs before `page_burst` drops.
        let tl_b = ok!(unsafe {
            shim::ProgressTimeline::new(&raw mut page_burst.completed_timeline)
        });
        let (f_first, _s_first) = ok!(slot_a.push(true));
        let mut last_stamp = 0u64;
        {
            let a1 = ok!(shim::OutFence::new()).arm_exported(&[f_first.raw()], None, true);
            so_b.add_point(ok!(FenceChain::new()), &a1, 1);
            tl_b.arm_syncobj(ok!(shim::TimelineNode::new()), &so_b, &a1, &f_first, 1);
        }
        for pt in 2u64..=40 {
            let (fk, sk) = ok!(slot_a.push(true));
            last_stamp = sk;
            let ak = ok!(shim::OutFence::new()).arm_exported(&[fk.raw()], None, true);
            so_b.add_point(ok!(FenceChain::new()), &ak, pt);
            tl_b.arm_syncobj(ok!(shim::TimelineNode::new()), &so_b, &ak, &fk, pt);
        }
        eqs!(slot_a.retire_hardirq(last_stamp, 1) => 40);
        eqs!(page_burst.completed_timeline => 40);
        // One more arm after done_seq advanced must GC the entire signaled inner_chain.
        let (f41, s41) = ok!(slot_a.push(true));
        let a41 = ok!(shim::OutFence::new()).arm_exported(&[f41.raw()], None, true);
        so_b.add_point(ok!(FenceChain::new()), &a41, 41);
        tl_b.arm_syncobj(ok!(shim::TimelineNode::new()), &so_b, &a41, &f41, 41);
        // SAFETY: `f_first` is a live `dma_fence` reference owned by this test.
        let first_refs = unsafe { (*f_first.raw()).refcount.refcount.refs.counter };
        eqs!(first_refs => 1);
        eqs!(slot_a.retire_hardirq(s41, 1) => 1);
        ok!(shim::fence_wait(a41.raw(), 1000));

        // 3) Out-of-order completion (point 43 completes before point 42): done_seq advances on
        //    the out-of-order completion and timeline completes cleanly once point 42 finishes.
        let (f42, s42) = ok!(slot_b.push(false));
        let (f43, s43) = ok!(slot_a.push(true));
        let a42 = ok!(shim::OutFence::new()).arm_exported(&[f42.raw()], None, false);
        so_b.add_point(ok!(FenceChain::new()), &a42, 42);
        tl_b.arm_syncobj(ok!(shim::TimelineNode::new()), &so_b, &a42, &f42, 42);
        let a43 = ok!(shim::OutFence::new()).arm_exported(&[f43.raw()], None, true);
        so_b.add_point(ok!(FenceChain::new()), &a43, 43);
        tl_b.arm_syncobj(ok!(shim::TimelineNode::new()), &so_b, &a43, &f43, 43);
        eqs!(slot_a.retire_hardirq(s43, 1) => 1);
        ok!(shim::fence_wait(a43.raw(), 1000));
        eqs!(page_burst.completed_timeline => 41);
        eqs!(slot_b.retire_hardirq(s42, 1) => 1);
        ok!(shim::fence_wait(a42.raw(), 1000));
        eqs!(page_burst.completed_timeline => 43);

        tl_b.detach();
        tl.detach();
    }

    #[test]
    fn test_j813_last_fragment_lifecycle() {
        let ts = 0x12_3456_789au64;
        let tok = fw::j813_fragment_token(77, ts | (0xffu64 << 40));
        eqs!(
            tok => (77u64 << 40) | ts,
            fw::j813_fragment_qid(0) => None,
            fw::j813_fragment_qid(tok) => Some(77),
        );

        let mut last = 0u64;
        checks!(!fw::j813_clear_last_fragment_mask(&mut last, u128::MAX));
        eqs!(last => 0);

        /* Unrelated QIDs never clear a live cross-pair barrier. */
        last = tok;
        checks!(!fw::j813_clear_last_fragment_mask(&mut last, (1u128 << 11) | (1u128 << 29)));
        eqs!(last => tok);

        /* Matching QID in mask clears the stale barrier. */
        checks!(fw::j813_clear_last_fragment_mask(&mut last, (1u128 << 29) | (1u128 << 77)));
        eqs!(last => 0);

        /* QID 0 with non-zero kick_ts is encoded as non-zero and clears cleanly on bit 0. */
        last = fw::j813_fragment_token(0, 1);
        eqs!(fw::j813_fragment_qid(last) => Some(0));
        checks!(
            !fw::j813_clear_last_fragment_mask(&mut last, 1u128 << 1),
            fw::j813_clear_last_fragment_mask(&mut last, 1u128 << 0),
        );
        eqs!(last => 0);

        /* Out-of-range QID (>= 128) is ignored without shifting overflow. */
        last = fw::j813_fragment_token(128, 5);
        checks!(!fw::j813_clear_last_fragment_mask(&mut last, u128::MAX));
        eqs!(last => fw::j813_fragment_token(128, 5));
    }

    #[test]
    fn test_sksm_wedge_tracker() {
        use fw::{
            SksmWedgeAction, SksmWedgeTracker, SKSM_WEDGE_MAX_GAP_NS, SKSM_WEDGE_MIN_ASIDS,
            SKSM_WEDGE_MIN_SPAN_NS, SKSM_WEDGE_MIN_TIMEOUTS,
        };
        const S: u64 = 1_000_000_000;

        /* 1. Single-client timeout and simultaneous multi-client cascade (< MIN_SPAN) never
         *    trigger premature fail-stop. */
        let mut tr = SksmWedgeTracker::new();
        eqs!(
            tr.note_timeout(18, 10 * S, 8 * S, 1) => SksmWedgeAction::Continue,
            tr.note_timeout(38, 10 * S + 2_000_000, 8 * S, 1) => SksmWedgeAction::Continue,
            tr.note_timeout(5, 10 * S + 50_000_000, 8 * S, 1) => SksmWedgeAction::Continue,
            tr.note_timeout(9, 10 * S + SKSM_WEDGE_MIN_SPAN_NS - 1, 8 * S, 1)
                => SksmWedgeAction::Continue,
        );

        /* 2. Reaching MIN_SPAN across >= MIN_ASIDS with zero completions escalates. */
        eqs!(
            tr.note_timeout(11, 10 * S + SKSM_WEDGE_MIN_SPAN_NS, 8 * S, 1)
                => SksmWedgeAction::Escalate {
                    distinct_asids: 5,
                    timeouts: 5,
                    elapsed_ms: SKSM_WEDGE_MIN_SPAN_NS / 1_000_000,
                }
        );

        /* 3. Any GPU completion resets the wedge window immediately. */
        tr.observe_progress(11 * S, 1);
        eqs!(
            tr.note_timeout(21, 20 * S, 11 * S, 1) => SksmWedgeAction::Continue,
            tr.note_timeout(22, 20 * S + SKSM_WEDGE_MIN_SPAN_NS, 12 * S, 1)
                => SksmWedgeAction::Continue,
        );

        /* 4. A GPU recovery (rgen advance) starts a fresh window instead of escalating. */
        let mut tr_rgen = SksmWedgeTracker::new();
        eqs!(
            tr_rgen.note_timeout(1, 10 * S, 5 * S, 3) => SksmWedgeAction::Continue,
            tr_rgen.note_timeout(2, 13 * S, 5 * S, 3) => SksmWedgeAction::Continue,
            tr_rgen.note_timeout(3, 10 * S + SKSM_WEDGE_MIN_SPAN_NS, 5 * S, 4)
                => SksmWedgeAction::Continue,
        );

        /* 5. Two unrelated buggy shaders separated by > MAX_GAP_NS on an idle GPU never stitch
         *    into a false wedge. */
        let mut tr_gap = SksmWedgeTracker::new();
        eqs!(
            tr_gap.note_timeout(1, 10 * S, 5 * S, 1) => SksmWedgeAction::Continue,
            tr_gap.note_timeout(2, 12 * S, 5 * S, 1) => SksmWedgeAction::Continue,
            tr_gap.note_timeout(3, 12 * S + SKSM_WEDGE_MAX_GAP_NS + 1, 5 * S, 1)
                => SksmWedgeAction::Continue,
        );

        /* 6. Single restarting client reusing the same ASID escalates once MIN_TIMEOUTS and
         *    MIN_SPAN are both met with zero completions. */
        let mut tr_reuse = SksmWedgeTracker::new();
        eqs!(
            tr_reuse.note_timeout(7, 10 * S, 0, 0) => SksmWedgeAction::Continue,
            tr_reuse.note_timeout(7, 12 * S, 0, 0) => SksmWedgeAction::Continue,
            tr_reuse.note_timeout(7, 14 * S, 0, 0) => SksmWedgeAction::Continue,
            tr_reuse.note_timeout(7, 10 * S + SKSM_WEDGE_MIN_SPAN_NS, 0, 0)
                => SksmWedgeAction::Escalate {
                    distinct_asids: 1,
                    timeouts: SKSM_WEDGE_MIN_TIMEOUTS,
                    elapsed_ms: SKSM_WEDGE_MIN_SPAN_NS / 1_000_000,
                }
        );

        /* 7. Exact boundary: MIN_ASIDS distinct ASIDs at MIN_SPAN escalates (3 timeouts). */
        let mut tr_exact = SksmWedgeTracker::new();
        eqs!(
            tr_exact.note_timeout(1, 100 * S, 50 * S, 2) => SksmWedgeAction::Continue,
            tr_exact.note_timeout(2, 103 * S, 50 * S, 2) => SksmWedgeAction::Continue,
            tr_exact.note_timeout(3, 100 * S + SKSM_WEDGE_MIN_SPAN_NS, 50 * S, 2)
                => SksmWedgeAction::Escalate {
                    distinct_asids: SKSM_WEDGE_MIN_ASIDS,
                    timeouts: 3,
                    elapsed_ms: SKSM_WEDGE_MIN_SPAN_NS / 1_000_000,
                }
        );

        /* 8. Explicit reset (Stage A park / recovery) clears active state. */
        tr_exact.reset();
        eqs!(
            tr_exact.note_timeout(4, 100 * S + SKSM_WEDGE_MIN_SPAN_NS + S, 50 * S, 2)
                => SksmWedgeAction::Continue
        );
    }
}
