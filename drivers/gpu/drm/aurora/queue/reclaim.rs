// SPDX-License-Identifier: GPL-2.0-only

//! G17P pool vacation, idle queue parking, TVB idle shrink, quarantine, and teardown.

use super::*;

/// Calls `visit` for each of `owners`, which returns whether the entry stays in the list; it takes
/// one that goes out with `swap_remove`. Stops once `recovering`: a visit may wait 200 ms for the
/// firmware to take a free list release, and a recovery waits only `KICK_GATE_DRAIN_MS` for the
/// kick gate that the caller holds. The recovery runs the idle pass again when it ends.
pub(crate) fn for_each_pool_owner<T>(
    owners: &mut KVec<T>, recovering: impl Fn() -> bool,
    mut visit: impl FnMut(&mut KVec<T>, usize) -> bool,
) {
    let mut i = 0usize;
    while i < owners.len() && !recovering() {
        if visit(owners, i) { i += 1; }
    }
}

/// Priority tier of an idle SKSM pool candidate during VA pressure reclaim:
/// idle sibling pools are always reclaimed before primary pools, and within each tier the least
/// recently used (oldest `last_pub_ns`) pool is reclaimed first.
#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(crate) struct SksmPoolCandidate<T> {
    pub(crate) sibling: bool,
    pub(crate) last_pub_ns: u64,
    pub(crate) target: T,
}

pub(crate) fn sksm_pool_pressure_pick<T: Copy>(
    candidates: impl IntoIterator<Item = SksmPoolCandidate<T>>,
) -> Option<T> {
    candidates
        .into_iter()
        .min_by_key(|c| (!c.sibling, c.last_pub_ns))
        .map(|c| c.target)
}

/// Decision step for unified SKSM pool VA pressure reclaim.
#[cfg(CONFIG_KUNIT = "y")]
#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(crate) enum SksmPoolReclaimAction {
    /// Optional sibling allocation: never evict another client's pool.
    Refuse,
    /// Reclaim a drained idle sibling pool first.
    VacateSibling,
    /// Self-vacate caller's own drained old pool to avoid hold-and-wait deadlock.
    SelfVacate,
    /// Reclaim oldest drained idle primary pool from another open client.
    VacatePrimary,
    /// No pool can be vacated right now; perform bounded interruptible wait.
    Wait,
}

#[cfg(CONFIG_KUNIT = "y")]
pub(crate) const fn sksm_pool_reclaim_action(
    allow_vacate: bool,
    has_idle_sibling: bool,
    can_self_vacate: bool,
    has_idle_primary: bool,
) -> SksmPoolReclaimAction {
    if !allow_vacate {
        SksmPoolReclaimAction::Refuse
    } else if has_idle_sibling {
        SksmPoolReclaimAction::VacateSibling
    } else if can_self_vacate {
        SksmPoolReclaimAction::SelfVacate
    } else if has_idle_primary {
        SksmPoolReclaimAction::VacatePrimary
    } else {
        SksmPoolReclaimAction::Wait
    }
}

fn sksm_comp_pool_vacate_state(
    fw: &Firmware,
    sc: &SksmComputeGraph,
    slot: &StampSlot,
    open: bool,
    claimed: bool,
    has_backlog: bool,
) -> Option<(OpenComputePoolVacateState, u64)> {
    if sc.grown_pool.is_none() || sc.bulk.is_none() {
        return None;
    }
    let state = OpenComputePoolVacateState {
        has_grown_pool: true,
        open,
        claimed,
        has_backlog,
        drained: slot.in_flight() == 0 && sc.is_drained() && sc.m5_install_end.is_none(),
        pool_settled: sc.pool_settled(),
        killed: sc.ctx.killed(),
        channel_ack_pending: fw.channel_ack_pending(&[sc.qid], true),
        traversal_running: !sc.is_m5 && slot.traversal_running(),
        restart_pending: slot.kept_since().is_some(),
    };
    Some((state, sc.grown_pool_last_pub_ns))
}

fn sksm_render_pool_vacate_state(
    fw: &Firmware,
    sr: &SksmRenderGraph,
    slot: &StampSlot,
    open: bool,
    claimed: bool,
    has_backlog: bool,
) -> Option<(OpenComputePoolVacateState, u64)> {
    if !sr.holds_dynamic_plan_pool() || sr.bulk.is_none() {
        return None;
    }
    let state = OpenComputePoolVacateState {
        has_grown_pool: true,
        open,
        claimed,
        has_backlog,
        drained: slot.in_flight() == 0 && sr.is_drained() && sr.m5_install_end.is_none(),
        pool_settled: sr.pool_settled(),
        killed: sr.ctx.killed(),
        channel_ack_pending: fw.channel_ack_pending(&sr.qids(), true),
        traversal_running: !sr.is_m5 && slot.traversal_running(),
        restart_pending: slot.kept_since().is_some(),
    };
    Some((state, sr.plan_pool_last_pub_ns))
}

pub(crate) fn vacate_idle_open_sksm_compute_pools(
    fw: &Firmware, exclude: Option<*const Queue>, require_idle: bool,
) -> (usize, Option<Delta>) {
    if !fw.is_sksm() || !fw.is_healthy() || fw.is_classic_recovering()
        || fw.is_sleep_paused_or_parked()
    {
        return (0, None);
    }
    type Vacated = (GrownPool, Arc<Vm>);
    let mut vacated: KVec<Vacated> =
        KVec::with_capacity(crate::fw::SKSM_COMP_GRAPH_SLOTS * COMPUTE_CHANNELS_MAX, GFP_KERNEL)
            .unwrap_or_default();
    let mut vacated_len = 0usize;
    let mut next_wait_ns: Option<u64> = None;
    let mut wait = |ns: u64| next_wait_ns = Some(next_wait_ns.map_or(ns, |w| w.min(ns)));
    let now = shim::coarse_now_ns();
    {
        let mut owners = fw.sksm_park_owners().lock();
        for_each_pool_owner(&mut *owners, || fw.is_classic_recovering(), |owners, i| {
            let qp = owners[i].0;
            if exclude.is_some_and(|ex| core::ptr::eq(qp, ex)) {
                return true;
            }
            // SAFETY: a queue in `sksm_park_owners` stays alive until it removes itself
            // under this same lock in `Queue::drop` / `close_for_open_client`.
            let q = unsafe { &*qp };
            let Some(mut g) = q.inner.try_lock() else {
                if require_idle { wait(1_000_000_000); }
                return true;
            };
            let open = g.closed == Closed::Open && !g.destroyed;
            let has_backlog = g.kept_any();
            let claimed = q.g17p_claimed(false);
            let mut eval = |sc: &mut SksmComputeGraph, slot: &StampSlot| {
                let Some((state, last_pub)) =
                    sksm_comp_pool_vacate_state(fw, sc, slot, open, claimed, has_backlog)
                else {
                    return;
                };
                match g17p_open_compute_pool_vacate_due(state, now, last_pub, require_idle) {
                    OpenPoolVacate::VacateNow => {
                        if vacated.len() == vacated.capacity() {
                            if require_idle { wait(1_000_000_000); }
                            return;
                        }
                        if let Some(old) = sc.vacate_grown_pool() {
                            let _ = vacated.push_within_capacity((old, q.vm.clone()));
                            vacated_len += 1;
                        }
                    }
                    OpenPoolVacate::Wait(rem_ns) => wait(rem_ns),
                    OpenPoolVacate::Skip => {
                        if require_idle { wait(COMPUTE_OPEN_IDLE_NS); }
                    }
                }
            };
            if let Some(sc) = g.sksm_compute.as_deref_mut() {
                eval(sc, &q.stamp_slot);
            }
            for sib in g.sksm_siblings.iter_mut() {
                eval(&mut sib.graph, &sib.slot);
            }
            true
        });
    }
    for (old, vm) in vacated {
        vm.unmap_internal_ranges(&[(old.obj.gva, old.obj.bytes)]);
        drop(old);
    }
    if vacated_len > 0 { fw.progress_notify(); }
    (vacated_len, next_wait_ns.map(|ns| Delta::from_nanos(ns as i64)))
}

/// The least recently used of `candidates` (last use, owner): the pool pressure reclaim gives
/// back first.
#[cfg(CONFIG_KUNIT = "y")]
pub(crate) fn g17p_render_pool_pressure_pick<T: Copy>(
    candidates: impl IntoIterator<Item = (u64, T)>,
) -> Option<T> {
    candidates.into_iter().min_by_key(|&(last_pub, _)| last_pub).map(|(_, owner)| owner)
}

/// Gives back idle dynamic render pools across all SKSM chips (M5/M6 and G17P) during the
/// periodic idle-shrink pass. A pool goes back only from a drained, unclaimed graph with no
/// backlog, no pending kill, channel ack, install item, or restart, and only after firmware
/// acknowledged the free-list release (`SksmRenderGraph::vacate_plan_pool`).
pub(crate) fn vacate_open_sksm_render_pools(
    fw: &Firmware, exclude: Option<*const Queue>, require_idle: bool,
) -> (usize, Option<Delta>) {
    if !fw.is_sksm() || !fw.is_healthy() || fw.is_classic_recovering()
        || fw.is_sleep_paused_or_parked()
    {
        return (0, None);
    }
    type Vacated = (GrownPool, Arc<Vm>);
    let mut vacated: KVec<Vacated> =
        KVec::with_capacity(crate::fw::SKSM_RENDER_GRAPH_SLOTS * RENDER_PAIRS_MAX, GFP_KERNEL)
            .unwrap_or_default();
    let mut vacated_len = 0usize;
    let mut next_wait_ns: Option<u64> = None;
    let mut wait = |ns: u64| next_wait_ns = Some(next_wait_ns.map_or(ns, |w| w.min(ns)));
    let now = shim::coarse_now_ns();
    {
        let mut owners = fw.sksm_park_owners().lock();
        for_each_pool_owner(&mut *owners, || fw.is_classic_recovering(), |owners, i| {
            let qp = owners[i].0;
            if exclude.is_some_and(|ex| core::ptr::eq(qp, ex)) {
                return true;
            }
            // SAFETY: a queue in `sksm_park_owners` stays alive until it removes itself
            // under this same lock in `Queue::drop` / `close_for_open_client`.
            let q = unsafe { &*qp };
            let Some(mut g) = q.inner.try_lock() else {
                if require_idle { wait(1_000_000_000); }
                return true;
            };
            let open = g.closed == Closed::Open && !g.destroyed;
            let has_backlog = g.kept_any();
            let claimed = q.g17p_claimed(true);
            let mut eval = |sr: &mut SksmRenderGraph, slot: &StampSlot| {
                let Some((state, last_pub)) =
                    sksm_render_pool_vacate_state(fw, sr, slot, open, claimed, has_backlog)
                else {
                    return;
                };
                match g17p_open_compute_pool_vacate_due(state, now, last_pub, require_idle) {
                    OpenPoolVacate::VacateNow => {
                        if vacated.len() == vacated.capacity() {
                            if require_idle { wait(1_000_000_000); }
                            return;
                        }
                        if let Some(old) = sr.vacate_plan_pool(require_idle) {
                            let _ = vacated.push_within_capacity((old, q.vm.clone()));
                            vacated_len += 1;
                        }
                    }
                    OpenPoolVacate::Wait(rem_ns) => wait(rem_ns),
                    OpenPoolVacate::Skip => {
                        if require_idle { wait(COMPUTE_OPEN_IDLE_NS); }
                    }
                }
            };
            if let Some(sr) = g.sksm_render.as_deref_mut() {
                eval(sr, &q.render_stamp_slot);
            }
            if let Some(sib) = g.render_sibling.as_mut() {
                eval(&mut sib.graph, &sib.slot);
            }
            true
        });
    }
    for (old, vm) in vacated {
        vm.unmap_internal_ranges(&[(old.obj.gva, old.obj.bytes)]);
        drop(old);
    }
    if vacated_len > 0 {
        fw.note_render_pools_vacated(vacated_len, require_idle);
        fw.progress_notify();
    }
    (vacated_len, next_wait_ns.map(|ns| Delta::from_nanos(ns as i64)))
}

#[derive(Copy, Clone, PartialEq, Eq)]
enum SksmPoolVictim {
    PrimaryRender(*const Queue),
    PrimaryCompute(*const Queue),
    SiblingRender(*const Queue),
    SiblingCompute(*const Queue, usize),
}

/// Vacates a single drained idle SKSM pool (releasing its firmware freelist under the kick gate
/// without holding `sksm_pool_arenas` or `sksm_park_turn`) and returns `(old_pool, vm, is_render)`
/// so the caller can unmap, drop (freeing VA), and immediately reserve VA under `sksm_park_turn`.
///
/// When `siblings_only` is true, considers only optional sibling pools (render pair 1 and compute
/// siblings), including the caller's own idle render sibling when the caller is preparing its
/// mandatory primary render pair 0. When false, considers primary render and compute pools of
/// other open clients, picking the oldest (least recently used) candidate first.
pub(super) fn vacate_one_sksm_pool(
    fw: &Firmware,
    caller: *const Queue,
    caller_render: bool,
    siblings_only: bool,
) -> Option<(GrownPool, Arc<Vm>, bool)> {
    if !fw.is_sksm() || !fw.is_healthy() || fw.is_classic_recovering()
        || fw.is_sleep_paused_or_parked()
    {
        return None;
    }
    let _gate = fw.try_enter_kick_gate()?;
    if fw.is_sleep_paused_or_parked() {
        return None;
    }
    let now = shim::coarse_now_ns();
    let owners = fw.sksm_park_owners().lock();
    let mut best: Option<SksmPoolCandidate<SksmPoolVictim>> = None;
    let mut consider = |cand: SksmPoolCandidate<SksmPoolVictim>| {
        if let Some(prev) = best {
            if sksm_pool_pressure_pick([prev, cand]) == Some(cand.target) {
                best = Some(cand);
            }
        } else {
            best = Some(cand);
        }
    };
    for o in owners.iter() {
        if fw.is_classic_recovering() {
            return None;
        }
        let qp = o.0;
        let is_caller = core::ptr::eq(qp, caller);
        if is_caller && !(siblings_only && caller_render) {
            continue;
        }
        // SAFETY: `qp` stays alive until `Queue::drop` removes it under `owners`.
        let q = unsafe { &*qp };
        let Some(g) = q.inner.try_lock() else { continue; };
        let open = g.closed == Closed::Open && !g.destroyed;
        if siblings_only {
            if let Some(sib) = g.render_sibling.as_ref() {
                let claimed = if is_caller { false } else { q.g17p_claimed(true) };
                let has_backlog = g.kept_any();
                if let Some((state, last_pub)) = sksm_render_pool_vacate_state(
                    fw, &sib.graph, &sib.slot, open, claimed, has_backlog,
                ) {
                    if g17p_open_compute_pool_vacate_due(state, now, last_pub, false)
                        == OpenPoolVacate::VacateNow
                    {
                        consider(SksmPoolCandidate {
                            sibling: true,
                            last_pub_ns: last_pub,
                            target: SksmPoolVictim::SiblingRender(qp),
                        });
                    }
                }
            }
            if !is_caller {
                let claimed = q.g17p_claimed(false);
                let has_backlog = g.kept_any();
                for (si, sib) in g.sksm_siblings.iter().enumerate() {
                    if let Some((state, last_pub)) = sksm_comp_pool_vacate_state(
                        fw, &sib.graph, &sib.slot, open, claimed, has_backlog,
                    ) {
                        if g17p_open_compute_pool_vacate_due(state, now, last_pub, false)
                            == OpenPoolVacate::VacateNow
                        {
                            consider(SksmPoolCandidate {
                                sibling: true,
                                last_pub_ns: last_pub,
                                target: SksmPoolVictim::SiblingCompute(qp, si),
                            });
                        }
                    }
                }
            }
        } else {
            let has_backlog = g.kept_any();
            if let Some(sr) = g.sksm_render.as_deref() {
                if let Some((state, last_pub)) = sksm_render_pool_vacate_state(
                    fw, sr, &q.render_stamp_slot, open, q.g17p_claimed(true), has_backlog,
                ) {
                    if g17p_open_compute_pool_vacate_due(state, now, last_pub, false)
                        == OpenPoolVacate::VacateNow
                    {
                        consider(SksmPoolCandidate {
                            sibling: false,
                            last_pub_ns: last_pub,
                            target: SksmPoolVictim::PrimaryRender(qp),
                        });
                    }
                }
            }
            if let Some(sc) = g.sksm_compute.as_deref() {
                if let Some((state, last_pub)) = sksm_comp_pool_vacate_state(
                    fw, sc, &q.stamp_slot, open, q.g17p_claimed(false), has_backlog,
                ) {
                    if g17p_open_compute_pool_vacate_due(state, now, last_pub, false)
                        == OpenPoolVacate::VacateNow
                    {
                        consider(SksmPoolCandidate {
                            sibling: false,
                            last_pub_ns: last_pub,
                            target: SksmPoolVictim::PrimaryCompute(qp),
                        });
                    }
                }
            }
        }
    }
    let victim = best?.target;
    let qp = match victim {
        SksmPoolVictim::PrimaryRender(p)
        | SksmPoolVictim::PrimaryCompute(p)
        | SksmPoolVictim::SiblingRender(p)
        | SksmPoolVictim::SiblingCompute(p, _) => p,
    };
    let is_caller = core::ptr::eq(qp, caller);
    // SAFETY: `qp` is still in `owners` while we hold the lock.
    let q = unsafe { &*qp };
    let mut g = q.inner.try_lock()?;
    let open = g.closed == Closed::Open && !g.destroyed;
    let (old, is_render) = match victim {
        SksmPoolVictim::SiblingRender(_) => {
            let claimed = if is_caller { false } else { q.g17p_claimed(true) };
            let has_backlog = g.kept_any();
            let sib = g.render_sibling.as_mut()?;
            let (state, last_pub) = sksm_render_pool_vacate_state(
                fw, &sib.graph, &sib.slot, open, claimed, has_backlog,
            )?;
            if g17p_open_compute_pool_vacate_due(state, now, last_pub, false)
                != OpenPoolVacate::VacateNow
            {
                return None;
            }
            (sib.graph.vacate_plan_pool(false)?, true)
        }
        SksmPoolVictim::SiblingCompute(_, si) => {
            let claimed = q.g17p_claimed(false);
            let has_backlog = g.kept_any();
            let sib = g.sksm_siblings.get_mut(si)?;
            let (state, last_pub) = sksm_comp_pool_vacate_state(
                fw, &sib.graph, &sib.slot, open, claimed, has_backlog,
            )?;
            if g17p_open_compute_pool_vacate_due(state, now, last_pub, false)
                != OpenPoolVacate::VacateNow
            {
                return None;
            }
            (sib.graph.vacate_grown_pool()?, false)
        }
        SksmPoolVictim::PrimaryRender(_) => {
            let claimed = q.g17p_claimed(true);
            let has_backlog = g.kept_any();
            let sr = g.sksm_render.as_deref_mut()?;
            let (state, last_pub) = sksm_render_pool_vacate_state(
                fw, sr, &q.render_stamp_slot, open, claimed, has_backlog,
            )?;
            if g17p_open_compute_pool_vacate_due(state, now, last_pub, false)
                != OpenPoolVacate::VacateNow
            {
                return None;
            }
            (sr.vacate_plan_pool(false)?, true)
        }
        SksmPoolVictim::PrimaryCompute(_) => {
            let claimed = q.g17p_claimed(false);
            let has_backlog = g.kept_any();
            let sc = g.sksm_compute.as_deref_mut()?;
            let (state, last_pub) = sksm_comp_pool_vacate_state(
                fw, sc, &q.stamp_slot, open, claimed, has_backlog,
            )?;
            if g17p_open_compute_pool_vacate_due(state, now, last_pub, false)
                != OpenPoolVacate::VacateNow
            {
                return None;
            }
            (sc.vacate_grown_pool()?, false)
        }
    };
    let vm = q.vm.clone();
    Some((old, vm, is_render))
}

/// Logs live G17P render/sibling/compute pools, their `page_pool_desc` rows, and recent vacated
/// pool ranges on a GPU page fault inside `G17P_WIDE_POOL_WINDOW`. Uses `try_lock()` throughout
/// so recovery can never deadlock against a thread waiting on the kick gate.
#[inline(never)]
pub(crate) fn report_g17p_pools(
    fw: &Firmware, dev: &kernel::device::Device, fault_asid: u32, fault_va: u64,
) {
    const MAX_LIVE: usize = 8;
    const MAX_VACATED: usize = 8;
    #[inline(never)]
    #[allow(clippy::too_many_arguments)]
    fn log_live_pool(
        fw: &Firmware, dev: &kernel::device::Device, kind: &str, asid: u32, qid: u32,
        fl_slot: u32, used: bool, pool: &GrownPool, fault_asid: u32, fault_va: u64,
        printed: &mut usize,
    ) {
        let gva = pool.obj.gva;
        let bytes = pool.obj.bytes;
        let hit = fault_va >= gva && fault_va < gva.saturating_add(bytes);
        if !hit && (asid != fault_asid || *printed >= MAX_LIVE) {
            return;
        }
        *printed += 1;
        let pp = fw.read_g17p_page_pool_desc(fl_slot);
        dev_warn!(
            dev,
            "g17p pool {} asid={} qid={} fl_slot={} fl_gen={} used={} gva={:#x}..{:#x} blocks={} hit={} pp_desc={:x?}\n",
            kind, asid, qid, fl_slot, pool.fl_gen, used, gva, gva.saturating_add(bytes),
            pool.blocks, hit, pp,
        );
    }

    let mut printed = 0usize;
    let mut skipped_owners = 0usize;
    let mut skipped_queues = 0usize;
    let mut skipped_quarantine = 0usize;
    if let Some(owners) = fw.sksm_park_owners().try_lock() {
        for o in owners.iter() {
            // SAFETY: a queue in `sksm_park_owners` stays alive until `Queue::drop` removes it
            // under this same lock.
            let q = unsafe { &*o.0 };
            let Some(g) = q.inner.try_lock() else {
                skipped_queues += 1;
                continue;
            };
            let asid = q.vm.asid();
            if let Some(sr) = g.sksm_render.as_deref() {
                if let Some(p) = sr.plan_pool.as_ref() {
                    log_live_pool(
                        fw, dev, "render", asid, sr.fs_qid, sr.fl_slot, sr.plan_pool_used, p,
                        fault_asid, fault_va, &mut printed,
                    );
                }
            }
            if let Some(sib) = g.render_sibling.as_ref() {
                if let Some(p) = sib.graph.plan_pool.as_ref() {
                    log_live_pool(
                        fw, dev, "render_sib", asid, sib.graph.fs_qid, sib.graph.fl_slot,
                        sib.graph.plan_pool_used, p, fault_asid, fault_va, &mut printed,
                    );
                }
            }
            if let Some(sc) = g.sksm_compute.as_deref() {
                if let Some(p) = sc.grown_pool.as_ref() {
                    log_live_pool(
                        fw, dev, "compute", asid, sc.qid, sc.fl_slot, sc.pool_used, p,
                        fault_asid, fault_va, &mut printed,
                    );
                }
            }
            for sib in g.sksm_siblings.iter() {
                if let Some(p) = sib.graph.grown_pool.as_ref() {
                    log_live_pool(
                        fw, dev, "comp_sib", asid, sib.graph.qid, sib.graph.fl_slot,
                        sib.graph.pool_used, p, fault_asid, fault_va, &mut printed,
                    );
                }
            }
        }
    } else {
        skipped_owners += 1;
    }
    if let Some(q) = fw.quarantined_sksm_render().try_lock() {
        for sr in q.iter().flatten() {
            if let Some(p) = sr.plan_pool.as_ref() {
                log_live_pool(
                    fw, dev, "q_render", sr.mapped_asid, sr.fs_qid, sr.fl_slot, sr.plan_pool_used,
                    p, fault_asid, fault_va, &mut printed,
                );
            }
        }
    } else {
        skipped_quarantine += 1;
    }
    if let Some(q) = fw.quarantined_sksm_comp().try_lock() {
        for sc in q.iter().flatten() {
            if let Some(p) = sc.grown_pool.as_ref() {
                log_live_pool(
                    fw, dev, "q_compute", sc.mapped_asid, sc.qid, sc.fl_slot, sc.pool_used, p,
                    fault_asid, fault_va, &mut printed,
                );
            }
        }
    } else {
        skipped_quarantine += 1;
    }
    if skipped_owners != 0 || skipped_queues != 0 || skipped_quarantine != 0 {
        dev_warn!(
            dev,
            "g17p pool scan skipped busy locks: owners={} queues={} quarantine={}\n",
            skipped_owners, skipped_queues, skipped_quarantine,
        );
    }
    let mut vacated = [crate::fw::VacatedPoolRecord::default(); crate::fw::VACATED_POOL_HISTORY];
    let n = fw.copy_vacated_pools(&mut vacated);
    let now = shim::timer_ns();
    let mut shown = 0usize;
    for rec in &vacated[..n] {
        let hit = rec.contains(fault_va);
        if !hit && (rec.asid != fault_asid || shown >= MAX_VACATED) {
            continue;
        }
        shown += 1;
        let age_us = now.saturating_sub(rec.at_ns) / 1_000;
        let pp = fw.read_g17p_page_pool_desc(u32::from(rec.fl_slot));
        dev_warn!(
            dev,
            "g17p pool vacated {} {} us ago asid={} fl_slot={} fl_gen={} gva={:#x}..{:#x} hit={} pp_desc={:x?}\n",
            rec.kind.label(), age_us, rec.asid, rec.fl_slot, rec.fl_gen, rec.gva,
            rec.gva.saturating_add(rec.bytes), hit, pp,
        );
    }
}

/// Whether a queue's second render graph has to stay for now ([`Queue::reclaim_render_siblings`]).
/// Without its bulk memory (`has_bulk`), a submit may be mapping the graph's fixed ranges, or the
/// idle shrink unmapping them, outside the queue lock. Both hold the render claim (`claimed`).
pub(crate) const fn render_sibling_pinned(has_bulk: bool, claimed: bool) -> bool {
    !has_bulk && claimed
}

/// Whether an idle second render graph may be reclaimed by [`Queue::reclaim_render_siblings`].
/// Requires item rings consumed, stamps drained, and free-list pool counters settled so a sibling
/// graph is not vacated while normal-operation pool work is still settling.
#[inline]
pub(crate) const fn render_sibling_vacatable(
    items_consumed: bool, drained: bool, pool_settled: bool,
) -> bool {
    items_consumed && drained && pool_settled
}

/// [`Queue::qid`] of a queue that holds no compute QID.
pub(crate) const NO_QID: u32 = u32::MAX;

/// What [`Queue::park_retry`] does after its checkout failed with `ENOSPC`.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum ParkStep {
    /// Check out again at once.
    Retry,
    /// Give up: the failure is not slot exhaustion, or the device goes to sleep.
    Fail,
    /// Park an idle queue of another client, then check out again.
    Park,
    /// Wait for the park turn, an idle queue or the end of a GPU restart, then check out again.
    Wait,
}

/// The next [`ParkStep`] once a checkout failed, with every slot taken (`full`) or not, and the
/// park turn held (`turn`) or not. With a slot free, one came free since the checkout looked (a
/// close, another park, a peer giving one back): check out again. Only `not_full` such failures
/// in a row while holding the turn, so that no other parking client took the slot, are not
/// slot exhaustion; without the turn they wait, and a full pool starts the count again.
///
/// Parking asks the firmware to release a graph's free list. That cannot be done while the
/// device goes to `sleep`, and has to wait while the GPU `restarts`, which ends by itself.
pub(crate) fn park_retry_step(
    full: bool, turn: bool, sleep: bool, restarts: bool, not_full: &mut u32,
) -> ParkStep {
    if full {
        *not_full = 0;
        return match (turn, sleep, restarts) {
            (false, _, _) => ParkStep::Wait,
            (true, true, _) => ParkStep::Fail,
            (true, false, true) => ParkStep::Wait,
            (true, false, false) => ParkStep::Park,
        };
    }
    if !turn { return ParkStep::Wait; }
    *not_full += 1;
    if *not_full > 3 { ParkStep::Fail } else { ParkStep::Retry }
}

/// What [`park_idle_queue`] takes from an idle client.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum Park {
    /// Its render graph (pair 0): a render graph slot.
    Render,
    /// Its compute QID, with its compute graph if it has one, or first those of the extra
    /// channels it spread its compute over, one at a time.
    Qid,
}

/// Whether what `park` names can come back from a queue that keeps working: a render graph, where
/// queues hold a second one (`pairs`).
pub(crate) const fn second_graph_serves(park: Park, pairs: usize) -> bool {
    matches!(park, Park::Render) && pairs > 1
}

/// Single readiness predicate for an SKSM render pair before scheduling a render onto it.
#[inline]
pub(crate) const fn sksm_render_pair_ready(
    has_bulk: bool,
    targets_hold: bool,
    need_mesh: bool,
    has_mesh: bool,
    pool_holds: bool,
) -> bool {
    has_bulk && targets_hold && (!need_mesh || has_mesh) && pool_holds
}

/// Whether parallel render demand warrants claiming and building optional render sibling pair 1.
#[inline]
pub(crate) const fn render_sibling_demand(
    in_flight_0: usize,
    render_backlog_nonempty: bool,
    independent_burst: bool,
) -> bool {
    independent_burst || in_flight_0 > 0 || render_backlog_nonempty
}

/// The render graphs a queue starts work on: also its second one if it is claimed, ready for the
/// current render (`sibling_ready`), and no queue waits for its first (`awaited`). That lets
/// second graphs run dry under slot contention and cleanly falls back to pair 0 whenever an
/// optional sibling's bulk, targets, mesh storage, or pool is not ready.
pub(crate) const fn usable_render_pairs(
    claimed: bool,
    awaited: bool,
    sibling_ready: bool,
) -> usize {
    if claimed && !awaited && sibling_ready { 2 } else { 1 }
}

/// When `q` (`g` its locked state) last used what `park` names, if it holds it and may give it
/// back now: under the gates [`vacate_open_sksm_render_pools`] uses for a pool, on an open queue
/// with no submit claim and no backlog whose graph is drained and whose stamps all retired, with
/// no pending install, kill, channel ack, timestamp query or restart, and no second render graph.
/// Of a queue with extra compute channels, [`Park::Qid`] names the last one.
pub(super) fn park_candidate(fw: &Firmware, q: &Queue, g: &QueueInner, park: Park) -> Option<u64> {
    if q.vm.is_faulted() { return None; }
    let extra = g.sksm_siblings.last();
    let (slot, pending_ts) = match park {
        Park::Render => (&q.render_stamp_slot, g.pending_render_ts),
        Park::Qid => (extra.map_or(&q.stamp_slot, |sib| &sib.slot), g.pending_comp_ts),
    };
    let idle = slot.in_flight() == 0 && !pending_ts;
    let (drained, killed, acks) = match park {
        Park::Render => {
            if g.render_sibling.is_some() || g.render_sibling_claimed { return None; }
            let sr = g.sksm_render.as_deref()?;
            (
                idle && sr.is_drained() && sr.pool_settled() && sr.m5_install_end.is_none(),
                sr.ctx.killed(),
                fw.channel_ack_pending(&sr.qids(), true),
            )
        }
        Park::Qid => {
            if q.qid() == NO_QID { return None; }
            match extra.map(|sib| &*sib.graph).or(g.sksm_compute.as_deref()) {
                None => (idle, false, false),
                Some(sc) => (
                    idle && sc.is_drained() && sc.pool_settled() && sc.m5_install_end.is_none(),
                    sc.ctx.killed(),
                    fw.channel_ack_pending(&[sc.qid], true),
                ),
            }
        }
    };
    let state = OpenComputePoolVacateState {
        has_grown_pool: true,
        open: g.closed == Closed::Open && !g.destroyed,
        claimed: q.g17p_claimed(park == Park::Render),
        has_backlog: g.kept_any(),
        drained,
        pool_settled: true,
        killed,
        channel_ack_pending: acks,
        traversal_running: !q.spec.is_m5_family() && slot.traversal_running(),
        restart_pending: slot.kept_since().is_some(),
    };
    let last = g.last_use_ns[usize::from(park == Park::Render)];
    (g17p_open_compute_pool_vacate_due(state, 0, last, false) == OpenPoolVacate::VacateNow)
        .then_some(last)
}

/// Parks the render graph or compute QID (`park`) of the least recently used idle open queue
/// other than `exclude`, so a client that needs one while every one is taken (32 render graph
/// slots and 32 compute QIDs per device) gets it, as drm/asahi detaches an idle drained
/// client's render pair when admission runs out of physical slots. The parked queue stays open
/// and takes a graph or QID again at its next render or compute, as at its first.
///
/// The graph goes back as at queue close ([`Queue::release_sksm_render_of`],
/// [`Queue::release_sksm_compute`]): only drained, with every stamp retired, and only after the
/// firmware acknowledged the release of the free list its last work used, which is asked for
/// first, in place ([`SksmRenderGraph::settle_for_park`]); without that acknowledgment the
/// queue keeps its graph. The queue's submit claim keeps this away from it between a checkout
/// and its kick.
/// The caller holds the kick gate. Returns whether a render graph slot or QID came free.
pub(crate) fn park_idle_queue(fw: &Firmware, exclude: *const Queue, park: Park) -> bool {
    if !fw.is_sksm() || !fw.is_healthy() || fw.is_classic_recovering()
        || fw.is_sleep_paused_or_parked()
    {
        return false;
    }
    let owners = fw.sksm_park_owners().lock();
    let mut pick: Option<(u64, *const Queue)> = None;
    for o in owners.iter() {
        if core::ptr::eq(o.0, exclude) { continue; }
        // SAFETY: a queue in `sksm_park_owners` stays alive until it removes itself under this
        // same lock in `Queue::drop` (`unclaim_g17p_pools`).
        let q = unsafe { &*o.0 };
        let Some(g) = q.inner.try_lock() else { continue; };
        if let Some(last) = park_candidate(fw, q, &g, park) {
            if pick.is_none_or(|(oldest, _)| last < oldest) { pick = Some((last, o.0)); }
        }
    }
    let Some((_, qp)) = pick else { return false; };
    // SAFETY: as above; `owners` is still locked.
    let q = unsafe { &*qp };
    let Some(mut g) = q.inner.try_lock() else { return false; };
    if park_candidate(fw, q, &g, park).is_none() { return false; }
    let mut extra_slot = None;
    let quarantined = match park {
        Park::Render => {
            if !g.sksm_render.as_deref_mut().is_some_and(|sr| sr.settle_for_park()) {
                return false;
            }
            let Some(sr) = g.sksm_render.take() else { return false; };
            g.last_fs_kick[0] = None;
            g.render_order[0] = 0;
            g.forget_live(0, q.render_pairs);
            g.render_log.clear_pair(0);
            /* The queue's render graph quota entry goes back with the graph: a parked queue
             * claims one again at its next render, as at its first. */
            let mut claim = g.sksm_render_claim.take();
            let failure = q.park_failure(&g);
            let kept = Queue::release_sksm_render_of(
                &q.fw, &q.vm, sr, &q.render_stamp_slot, &mut claim, failure,
            );
            drop(claim);
            kept
        }
        Park::Qid if !g.sksm_siblings.is_empty() => {
            if !g.sksm_siblings.last_mut().is_some_and(|sib| sib.graph.settle_for_park()) {
                return false;
            }
            let failure = q.park_failure(&g);
            let Some(sib) = g.sksm_siblings.pop() else { return false; };
            /* The queue may add this channel again, with another QID and stamps of its own. */
            let ch = g.sksm_siblings.len() + 1;
            g.forget_channel(ch);
            q.sync_has_sibling_stamps(&g);
            extra_slot = Some(sib.slot.clone());
            q.unbuild_compute_sibling(sib, failure)
        }
        Park::Qid => {
            if !g.sksm_compute.as_deref_mut().is_none_or(|sc| sc.settle_for_park()) {
                return false;
            }
            let mut failure = q.park_failure(&g);
            let qid = q.qid.swap(NO_QID, Ordering::AcqRel);
            let kept = match g.sksm_compute.take() {
                Some(sc) => {
                    g.forget_channel(0);
                    q.release_sksm_compute(sc, &q.stamp_slot, &mut None, &mut failure)
                }
                None => false,
            };
            /* A quarantined graph gives its QID back when it leaves the quarantine. */
            if !kept { fw.free_qid(qid); }
            kept
        }
    };
    if quarantined { q.vm.note_quarantine(); }
    drop(g);
    drop(owners);
    if let Some(slot) = extra_slot { slot.drain_retired_timestamps(); }
    fw.note_queue_parked(park == Park::Render);
    /* A quarantined graph keeps its slot (and its QID) until it leaves the quarantine: nothing
     * came free for the caller. */
    !quarantined
}

#[derive(Copy, Clone, Debug, Default, PartialEq, Eq)]
pub(crate) enum Closed {
    #[default]
    Open,
    ForOpenClient,
    ByClient,
}

impl Closed {
    pub(crate) fn close(&mut self, for_open_client: bool) -> bool {
        if *self != Self::Open { return false; }
        *self = if for_open_client {
            Self::ForOpenClient
        } else { Self::ByClient };
        true
    }
}

#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(crate) enum OpenOwner {
    Keep,
    Later,
    Close,
}

pub(crate) const fn failed_open_owner(
    g17p: bool, vm_failed: bool, open: bool, holds: bool, healthy: bool, recovering: bool,
) -> OpenOwner {
    if !(g17p && vm_failed && open && holds && healthy) {
        OpenOwner::Keep
    } else if recovering { OpenOwner::Later } else { OpenOwner::Close }
}

pub(crate) const fn next_freelist_gen(gen: u64) -> u64 {
    let next = gen.wrapping_add(1);
    if next == 0 { 1 } else { next }
}

/// Whether a quarantined SKSM graph that was undrained (or had unsettled free-list counters on
/// `v26b123`) may leave quarantine.
/// - M5/M6: a confirmed kill does not mean the GPU has stopped the job; keep the slot and its
///   memory until firmware stops or completes a recovery restart after the kill ack.
/// - T6040/T6041 `v26b123`:
///   - Killed and `!v26_settled`: keep the graph out of service until firmware stops for good
///     (`stopped() == crashed || halted`) so `leave_quarantine` frees rather than recycles it.
///   - Unkilled and `!v26_settled` (e.g. close during active compute ray traversal): never
///     recycle on `restarted` alone; allow reclaim only once it genuinely drains with settled
///     free-list counters or firmware stops for good.
/// - Other G17P: `None` (caller falls through to normal `quarantine_settled` checks).
#[inline]
#[allow(clippy::too_many_arguments)]
pub(crate) const fn sksm_undrained_quarantine_reclaim(
    is_m5: bool, is_v26b123: bool, killed: bool, drained: bool, v26_settled: bool,
    counters_settled: bool, acked: bool, restarted: bool, stopped: bool,
) -> Option<bool> {
    if is_m5 {
        if killed && !drained { Some(stopped || (acked && restarted)) } else { None }
    } else if is_v26b123 {
        if killed {
            if v26_settled { None } else { Some(stopped) }
        } else if v26_settled {
            None
        } else {
            Some(stopped || (drained && counters_settled))
        }
    } else {
        None
    }
}

/// Whether an unkilled `v26b123` quarantined graph needs kill escalation: either a sibling graph
/// sharing the same `SksmContext` has already killed the context (at any reset generation), or an
/// undrained/unsettled graph survived past a recovery restart (`cur_rgen > quarantine_rgen`).
#[inline]
#[allow(clippy::too_many_arguments)]
pub(crate) const fn sksm_v26b123_needs_kill_escalation(
    is_v26b123: bool, held_until_stop: bool, killed: bool, ctx_killed: bool, drained: bool,
    counters_settled: bool, cur_rgen: u64, quarantine_rgen: u64,
) -> bool {
    if !is_v26b123 || held_until_stop || killed {
        return false;
    }
    ctx_killed || ((!drained || !counters_settled) && cur_rgen > quarantine_rgen)
}

/// Reconciles a graph's tentatively reserved kill cookie `seed` with the actual cookie returned
/// by `SksmContext::kill()` after reacquiring the quarantine lock.
#[inline]
pub(crate) fn sksm_finish_kill_escalation(
    kill_cookie: &mut u64, kill_acked: &AtomicBool, kill_ack_rgen: &AtomicU64, seed: u64,
    actual: u64,
) {
    if *kill_cookie == seed && actual != seed {
        *kill_cookie = actual;
        kill_acked.store(false, Ordering::Release);
        kill_ack_rgen.store(0, Ordering::Release);
    }
}

/// Shared quarantine reclaim decision used by both [`SksmComputeGraph::can_reclaim`] and
/// [`SksmRenderGraph::can_reclaim`].
#[allow(clippy::too_many_arguments)]
pub(crate) fn sksm_graph_can_reclaim(
    is_m5: bool, is_v26b123: bool, is_render: bool, held_until_stop: bool,
    quarantined_undrained: bool, kill_cookie: u64, ctx_killed: bool, kill_acked: &AtomicBool,
    kill_ack_rgen: &AtomicU64, quarantine_rgen: u64, cur_rgen: u64, stopped: bool, pool_used: bool,
    queues_published: bool, drained: impl Fn() -> bool, pool_settled: impl Fn() -> bool,
    freelist_counters_settled: impl Fn() -> bool, was_killed: impl Fn(u64) -> bool,
) -> bool {
    if held_until_stop {
        return stopped;
    }
    if is_v26b123 && kill_cookie == 0 && ctx_killed {
        return stopped;
    }
    let killed = kill_cookie != 0;
    let acked = killed && persist_kill_ack(kill_acked, kill_cookie, was_killed);
    let restarted = quarantine_restarted_since_kill(
        killed, acked, cur_rgen, quarantine_rgen, kill_ack_rgen,
    );
    if is_m5 || is_v26b123 {
        let is_drained = drained();
        let counters_settled = !is_v26b123 || !pool_used || freelist_counters_settled();
        let v26_settled = !is_v26b123 || (!quarantined_undrained && is_drained && counters_settled);
        if let Some(reclaim) = sksm_undrained_quarantine_reclaim(
            is_m5, is_v26b123, killed, is_drained, v26_settled, counters_settled, acked, restarted,
            stopped,
        ) {
            return reclaim;
        }
    }
    if !quarantine_settled(killed, acked, || drained() && pool_settled(), restarted, stopped) {
        return false;
    }
    let check_pool = if is_render { killed && queues_published && pool_used } else { pool_used };
    compute_quarantine_pool_settled(
        is_m5, check_pool, || drained() && freelist_counters_settled(), restarted, stopped,
    )
}

/// Whether an acked killed undrained/unsettled `v26b123` graph should be moved to
/// `held_until_stop` (decrementing `sksm_quarantine_waiting` so sweeps and deep-sleep settle stop
/// polling it while the slot stays held until final firmware stop).
#[inline]
pub(crate) const fn sksm_v26b123_hold_until_stop(
    is_v26b123: bool, held_until_stop: bool, killed: bool, v26_settled: bool, acked: bool,
    channel_ack_pending: bool,
) -> bool {
    is_v26b123 && !held_until_stop && killed && !v26_settled && acked && !channel_ack_pending
}

pub(crate) fn quarantine_settled(
    killed: bool, kill_acked: bool, drained: impl FnOnce() -> bool, restarted: bool, stopped: bool,
) -> bool { if killed { kill_acked || stopped } else { restarted || drained() } }

/// Latches a firmware kill acknowledgement onto a quarantined graph so subsequent kills rotating
/// the rolling cookie history never drop an already-observed acknowledgement.
pub(crate) fn persist_kill_ack(
    acked: &AtomicBool, cookie: u64, was_killed: impl Fn(u64) -> bool,
) -> bool {
    if cookie == 0 { return false; }
    if acked.load(Ordering::Acquire) { return true; }
    if was_killed(cookie) {
        acked.store(true, Ordering::Release);
        return true;
    }
    false
}
/// Tracks whether a GPU restart completed *after* `ContextKilled` was first observed at a
/// settled generation (non-recovery). On non-M5 SKSM firmware, `ContextKill` itself can
/// trigger a fault/recovery generation bump before the firmware finishes dropping internal
/// references to unretired kicks on the pool; counting that recovery as a post-kill restart
/// would prematurely emit `DEVCTL_FREELIST_RELEASE` on an active pool slot.
pub(crate) fn quarantine_restarted_since_kill(
    killed: bool, acked: bool, cur_rgen: u64, quarantine_rgen: u64, kill_ack_rgen: &AtomicU64,
) -> bool {
    if !killed {
        return cur_rgen > quarantine_rgen;
    }
    if !acked {
        return false;
    }
    let encoded = cur_rgen.saturating_add(1);
    let latched = match kill_ack_rgen.compare_exchange(
        0, encoded, Ordering::AcqRel, Ordering::Acquire,
    ) {
        Ok(_) => encoded,
        Err(prev) => prev,
    };
    encoded > latched
}
pub(crate) fn compute_quarantine_pool_settled(
    is_m5: bool, pool_used: bool, drained_and_counters: impl FnOnce() -> bool, restarted: bool,
    stopped: bool,
) -> bool { is_m5 || !pool_used || stopped || restarted || drained_and_counters() }
#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(crate) enum QuarantineExit {
    Recycle,
    Keep,
    Free,
}

pub(crate) fn quarantine_exit(stopped: bool, consumed: impl FnOnce() -> bool) -> QuarantineExit {
    if stopped {
        QuarantineExit::Free
    } else if consumed() { QuarantineExit::Recycle } else { QuarantineExit::Keep }
}

#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(crate) enum GraphRelease {
    Release,
    Quarantine { kill: bool },
    Free,
}

#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(crate) struct SksmReleaseFailure {
    pub(crate) compute_fault: bool,
    pub(crate) timed_out: bool,
    pub(crate) traversal: bool,
}

impl SksmReleaseFailure {
    pub(crate) const NONE: Self =
        Self { compute_fault: false, timed_out: false, traversal: false };

    /// Whether a `ContextKill` posted for this release should take the bounded failed-context path
    /// in `sksm_kill_now` instead of holding indefinitely beside foreign render work.
    pub(crate) const fn kill_urgent(self) -> bool {
        self.compute_fault || self.timed_out
    }
}

/// Aggregates per-slot fault, watchdog timeout, and active non-M5 ray-traversal state across a
/// context so every graph sharing an `SksmContext` sees consistent kill urgency and sparing.
pub(crate) fn sksm_release_failure(
    is_m5: bool,
    comp_faults: impl IntoIterator<Item = bool>,
    timed_outs: impl IntoIterator<Item = bool>,
    traversals: impl IntoIterator<Item = bool>,
    spared_traversal: bool,
) -> SksmReleaseFailure {
    SksmReleaseFailure {
        compute_fault: comp_faults.into_iter().any(|b| b),
        timed_out: timed_outs.into_iter().any(|b| b),
        traversal: !is_m5 && (spared_traversal || traversals.into_iter().any(|b| b)),
    }
}

/// Whether `SksmContext::release_scheduler_state` still needs to run after every graph on the
/// context drained and returned cleanly without poisoning or killing the context.
pub(crate) const fn needs_late_scheduler_release(
    healthy: bool, published: bool, killed: bool, poisoned: bool, released: bool,
    quarantined_any: bool,
) -> bool {
    healthy && published && !killed && !poisoned && !released && !quarantined_any
}

pub(crate) const fn graph_release(
    healthy: bool, stopped: bool, drained: bool, ack_unposted: bool, killed: bool, failed: bool,
    traversal: bool,
) -> GraphRelease {
    if healthy && drained && !ack_unposted && !killed && !failed {
        GraphRelease::Release
    } else if !stopped {
        GraphRelease::Quarantine { kill: healthy && !killed && (!traversal || failed) }
    } else { GraphRelease::Free }
}

/// # Safety
///
/// `ctx` is the [`Queue`] passed to `shim::delayed_work_alloc` in `Queue::new`,
/// which cancels and destroys the delayed work in `PinnedDrop::drop` before
/// deallocating the queue.
pub(super) unsafe extern "C" fn sksm_tvb_idle_work_cb(ctx: *mut core::ffi::c_void) {
    if ctx.is_null() {
        return;
    }
    // SAFETY: `ctx` is the live `Queue` owned until `delayed_work_destroy` finishes in `drop`.
    let q = unsafe { &*ctx.cast::<Queue>() };
    q.run_tvb_idle_shrink();
}

impl Queue {
    /// What [`park_idle_queue`] tells the release of a graph about this whole context: a fault, a
    /// timeout or ray traversal on any channel the queue (`g` its locked state) still holds.
    fn park_failure(&self, g: &QueueInner) -> SksmReleaseFailure {
        let sibs = &g.sksm_siblings;
        let comp = g.sksm_compute.as_deref();
        sksm_release_failure(
            self.spec.is_m5_family(),
            [
                comp.is_some_and(|c| c.fault_pending(self.stamp_slot.compute_fault())),
                sibs.iter().any(|s| s.graph.fault_pending(s.slot.compute_fault())),
            ],
            [
                self.render_stamp_slot.timed_out(),
                g.render_sibling.as_ref().is_some_and(|s| s.slot.timed_out()),
                comp.is_some() && self.stamp_slot.timed_out(),
                sibs.iter().any(|s| s.slot.timed_out()),
            ],
            [
                self.stamp_slot.traversal_running(),
                sibs.iter().any(|s| s.slot.traversal_running()),
            ],
            self.sksm_ctx.as_ref().is_some_and(|c| c.traversal_spared()),
        )
    }
    /// Strictly read-only non-blocking check that this queue is drained and safe for VM idle
    /// reclaim. Must never mutate state or schedule background teardown so shrinker `count` has
    /// zero side effects.
    pub(crate) fn idle_for_reclaim(&self) -> bool {
        let Some(g) = self.inner.try_lock() else { return false };
        if !self.fw.is_healthy() || self.fw.stopped()
            || g.destroyed || g.closed != Closed::Open || g.kept_any()
            || self.stamp_slot.in_flight() != 0 || self.render_stamp_slot.in_flight() != 0
        {
            return false;
        }
        if self.spec.is_classic() {
            // The render pair belongs to the VM, even with multiple queues.
            return self.classic_compute.as_ref().is_some_and(|c| c.lease.idle_trylock(&self.fw));
        }
        if self.spec.is_tier3() {
            let comp_idle = g
                .tier3_comp_fence
                .as_ref()
                .is_none_or(|f| shim::fence_is_signaled(f.raw()));
            let rend_idle = g
                .tier3_render_fence
                .as_ref()
                .is_none_or(|f| shim::fence_is_signaled(f.raw()));
            return comp_idle
                && rend_idle
                && g.backlog.iter().all(|b| b.is_empty())
                && self.fw.tier3_vm_idle_trylock(self.vm.uid());
        }
        g.sksm_compute.as_ref().is_none_or(|c| c.is_drained() && c.pool_settled())
            && g.sksm_render.as_ref().is_none_or(|r| r.is_drained() && r.pool_settled())
            && g.sksm_siblings.iter().all(|s| {
                s.slot.in_flight() == 0 && s.graph.is_drained() && s.graph.pool_settled()
            })
            && g.render_sibling.as_ref().is_none_or(|s| {
                s.slot.in_flight() == 0 && s.graph.is_drained() && s.graph.pool_settled()
            })
    }

    /// Read-only non-blocking estimate of reclaimable idle SKSM scratch/pool bytes held by this
    /// queue (bulk scratch, grown pools, mesh storage, grown targets, and TVB extensions).
    /// Safe for shrinker `count` with zero side effects.
    pub(crate) fn reclaimable_scratch_bytes_trylock(&self) -> u64 {
        if self.spec.is_classic()
            || self.spec.is_tier3()
            || !self.fw.is_healthy()
            || self.fw.stopped()
            || self.fw.is_classic_recovering()
            || self.fw.is_sleep_paused_or_parked()
        {
            return 0;
        }
        let Some(g) = self.inner.try_lock() else { return 0 };
        if g.destroyed
            || g.closed != Closed::Open
            || g.kept_any()
            || self.stamp_slot.in_flight() != 0
            || self.render_stamp_slot.in_flight() != 0
        {
            return 0;
        }
        let mut bytes = 0u64;
        if let Some(sc) = g.sksm_compute.as_deref() {
            if sc.is_drained()
                && sc.pool_settled()
                && !sc.ctx.killed()
                && sc.m5_install_end.is_none()
            {
                bytes = bytes.saturating_add(sc.reclaimable_scratch_bytes());
            }
        }
        for sib in g.sksm_siblings.iter() {
            if sib.slot.in_flight() == 0
                && sib.graph.is_drained()
                && sib.graph.pool_settled()
                && !sib.graph.ctx.killed()
                && sib.graph.m5_install_end.is_none()
            {
                bytes = bytes.saturating_add(sib.graph.reclaimable_scratch_bytes());
            }
        }
        if let Some(sr) = g.sksm_render.as_deref() {
            if sr.is_drained()
                && sr.pool_settled()
                && !sr.ctx.killed()
                && sr.m5_install_end.is_none()
            {
                bytes = bytes.saturating_add(sr.reclaimable_scratch_bytes());
            }
        }
        if let Some(sib) = g.render_sibling.as_ref() {
            if sib.slot.in_flight() == 0
                && sib.graph.is_drained()
                && sib.graph.pool_settled()
                && !sib.graph.ctx.killed()
                && sib.graph.m5_install_end.is_none()
            {
                bytes = bytes.saturating_add(sib.graph.reclaimable_scratch_bytes());
            }
        }
        bytes
    }

    /// Arm the idle shrink delayed work if not already armed.
    ///
    /// External callers must hold `self.inner` across both updating reclaimable state /
    /// `*_last_pub_ns` and calling this helper; `run_tvb_idle_shrink` clears `tvb_idle_armed`
    /// before trying `self.pending_kick` and `self.inner`, so the `self.inner` happens-before
    /// edge guarantees no idle shrink can be missed.
    pub(super) fn arm_tvb_idle_work(&self, delay_ms: u32) {
        if self.tvb_idle_armed.load(Ordering::Acquire) {
            return;
        }
        if self.tvb_idle_armed.swap(true, Ordering::AcqRel) {
            return;
        }
        let dwork =
            self.tvb_idle_work.load(Ordering::Acquire) as usize as *mut shim::DelayedWorkCtx;
        if dwork.is_null() {
            self.tvb_idle_armed.store(false, Ordering::Release);
            return;
        }
        shim::delayed_work_arm(dwork, delay_ms.max(1));
    }
    /// Non-blocking async trigger to reclaim idle SKSM scratch/bulk/TVB backing on this queue.
    /// Returns `true` when this call newly armed pressure shrink (`false -> true`). Safe in
    /// direct reclaim context (atomic flag + workqueue kick only, never waits on firmware).
    pub(crate) fn try_request_tvb_pressure_shrink(&self) -> bool {
        if self.tvb_pressure_shrink.swap(true, Ordering::AcqRel) {
            return false;
        }
        let dwork =
            self.tvb_idle_work.load(Ordering::Acquire) as usize as *mut shim::DelayedWorkCtx;
        if !dwork.is_null() {
            shim::delayed_work_mod(dwork, 0);
            true
        } else {
            self.tvb_pressure_shrink.store(false, Ordering::Release);
            false
        }
    }
    pub(super) fn ledger_pressed(&self) -> bool {
        self.dev
            .registration_guard()
            .is_some_and(|ddev| ddev.registration_data_with(|reg| reg.ledger.pressed()))
    }
    #[inline(never)]
    pub(super) fn run_tvb_idle_shrink(&self) {
        if self.tvb_idle_work.load(Ordering::Acquire) == 0 {
            return;
        }
        self.tvb_idle_armed.store(false, Ordering::Release);
        let pressed = self.tvb_pressure_shrink.swap(false, Ordering::AcqRel)
            || self.ledger_pressed();
        // Per-queue delayed work runs on the non-freezable system workqueue and
        // can fire on deep-sleep wake before `stage_a_complete()` restarts RTKit.
        // Back off while sleep is paused or SKSM is parked so we never touch the
        // device-control ring or ring EP_DOORBELL (0x21) against a stopped ASC.
        if self.fw.is_sleep_paused_or_parked() {
            if pressed {
                self.tvb_pressure_shrink.store(true, Ordering::Release);
            }
            self.arm_tvb_idle_work(TVB_SHRINK_RETRY_MS);
            return;
        }
        // Serialize against `Queue::kick` (`prepare_kick_unlocked`) so open-queue bulk
        // unmapping outside `self.inner` can never race a concurrent restore of the same fixed VA.
        let Some(_kick_guard) = self.pending_kick.try_lock() else {
            if pressed {
                self.tvb_pressure_shrink.store(true, Ordering::Release);
            }
            self.arm_tvb_idle_work(TVB_SHRINK_RETRY_MS);
            return;
        };
        let now = shim::coarse_now_ns();
        let mut comp_reclaimed: [Option<KBox<ReclaimedComputeBulk>>; COMPUTE_CHANNELS_MAX] =
            [const { None }; COMPUTE_CHANNELS_MAX];
        let mut rend_reclaimed: [Option<KBox<ReclaimedRenderBulk>>; RENDER_PAIRS_MAX] =
            [const { None }; RENDER_PAIRS_MAX];
        let mut discarded: [Option<KVec<GrownObj>>; RENDER_PAIRS_MAX] = [None, None];
        let mut next_ms: Option<u32> = None;
        let mut any_shrunk = false;
        let unmap_claim = {
            let Some(mut g) = self.inner.try_lock() else {
                if pressed {
                    self.tvb_pressure_shrink.store(true, Ordering::Release);
                }
                self.arm_tvb_idle_work(TVB_SHRINK_RETRY_MS);
                return;
            };
            if self.fw.is_sleep_paused_or_parked() {
                if pressed {
                    self.tvb_pressure_shrink.store(true, Ordering::Release);
                }
                self.arm_tvb_idle_work(TVB_SHRINK_RETRY_MS);
                return;
            }
            let inner = &mut *g;
            let open = inner.closed == Closed::Open && !inner.destroyed;
            if !open {
                return;
            }
            let comp_claimed = self.g17p_claimed(false);
            let render_claimed = self.g17p_claimed(true);
            let has_comp_backlog = !inner.backlog[LANE_COMPUTE].is_empty();
            let has_render_backlog = !inner.backlog[LANE_RENDER].is_empty();
            let comp_last_pub_ns = engine_last_pub_ns(
                inner.sksm_compute.as_ref().map(|sc| sc.comp_last_pub_ns),
                inner.sksm_siblings.iter().map(|sib| sib.graph.comp_last_pub_ns),
            );
            let render_last_pub_ns = engine_last_pub_ns(
                inner.sksm_render.as_ref().map(|sr| sr.tvb_last_pub_ns),
                inner.render_sibling.iter().map(|sib| sib.graph.tvb_last_pub_ns),
            );
            let healthy =
                self.fw.is_healthy() && !self.fw.stopped() && !self.fw.is_classic_recovering();
            let mut bump_next = |ms: u32| {
                next_ms = Some(next_ms.map_or(ms, |m| m.min(ms)));
            };
            let mut eval_comp = |sc: &mut SksmComputeGraph,
                                 slot: &StampSlot,
                                 out: &mut Option<KBox<ReclaimedComputeBulk>>| {
                let has_bulk = sc.bulk.is_some();
                let in_flight = slot.in_flight() != 0;
                let drained = sc.is_drained();
                let pool_settled = sc.pool_settled();
                let state = BulkReclaimState {
                    has_bulk,
                    open,
                    claimed: sksm_idle_shrink_claimed(comp_claimed, render_claimed, false),
                    has_lane_backlog: has_comp_backlog,
                    in_flight,
                    drained,
                    pool_settled,
                    healthy,
                    killed: sc.ctx.killed(),
                    channel_ack_pending: self.fw.channel_ack_pending(&[sc.qid], true),
                    traversal_running: !sc.is_m5 && slot.traversal_running(),
                    restart_pending: slot.kept_since().is_some(),
                    m5_install_pending: sc.m5_install_end.is_some(),
                };
                let last_use_ns = graph_last_use_ns(
                    comp_last_pub_ns, sc.grown_pool.as_ref().map(|p| p.needed_ns),
                );
                match sksm_bulk_reclaim_due(state, now, last_use_ns, pressed) {
                    BulkReclaimDecision::ReclaimNow => {
                        if let Some(reclaimed) = sc.reclaim_open_bulk_take() {
                            *out = Some(reclaimed);
                        } else if sc.bulk.is_some() {
                            bump_next(TVB_SHRINK_RETRY_MS);
                        }
                    }
                    BulkReclaimDecision::Wait(rem_ns) => {
                        let rem_ms =
                            rem_ns.div_ceil(1_000_000).clamp(1, u64::from(u32::MAX)) as u32;
                        bump_next(rem_ms);
                    }
                    BulkReclaimDecision::Skip => {
                        if has_bulk && open && healthy && !state.killed {
                            let retry = if pressed {
                                TVB_SHRINK_RETRY_MS
                            } else {
                                TVB_SHRINK_IDLE_MS
                            };
                            bump_next(retry);
                        }
                    }
                }
            };
            if let Some(sc) = inner.sksm_compute.as_deref_mut() {
                eval_comp(sc, &self.stamp_slot, &mut comp_reclaimed[0]);
            }
            for (idx, sib) in inner.sksm_siblings.iter_mut().enumerate() {
                if let Some(slot) = comp_reclaimed.get_mut(idx + 1) {
                    eval_comp(&mut sib.graph, &sib.slot, slot);
                }
            }
            let mut eval_pair = |sr: &mut SksmRenderGraph,
                                 slot: &StampSlot,
                                 bulk_out: &mut Option<KBox<ReclaimedRenderBulk>>,
                                 tvb_out: &mut Option<KVec<GrownObj>>| {
                let has_bulk = sr.bulk.is_some();
                let in_flight = slot.in_flight() != 0;
                let drained = sr.is_drained();
                let pool_settled = sr.pool_settled();
                let killed = sr.ctx.killed();
                let channel_ack_pending = self.fw.channel_ack_pending(&sr.qids(), true);
                let restart_pending = slot.kept_since().is_some();
                let m5_install_pending = sr.m5_install_end.is_some();
                let bulk_state = BulkReclaimState {
                    has_bulk,
                    open,
                    claimed: sksm_idle_shrink_claimed(comp_claimed, render_claimed, true),
                    has_lane_backlog: has_render_backlog,
                    in_flight,
                    drained,
                    pool_settled,
                    healthy,
                    killed,
                    channel_ack_pending,
                    traversal_running: false,
                    restart_pending,
                    m5_install_pending,
                };
                let last_use_ns = graph_last_use_ns(
                    render_last_pub_ns, sr.plan_pool.as_ref().map(|p| p.needed_ns),
                );
                match sksm_bulk_reclaim_due(bulk_state, now, last_use_ns, pressed) {
                    BulkReclaimDecision::ReclaimNow => {
                        if let Some(reclaimed) = sr.reclaim_open_bulk_take() {
                            *bulk_out = Some(reclaimed);
                            any_shrunk = true;
                            return;
                        } else if sr.bulk.is_some() {
                            bump_next(TVB_SHRINK_RETRY_MS);
                            return;
                        }
                    }
                    BulkReclaimDecision::Wait(rem_ns) => {
                        let rem_ms =
                            rem_ns.div_ceil(1_000_000).clamp(1, u64::from(u32::MAX)) as u32;
                        bump_next(rem_ms);
                    }
                    BulkReclaimDecision::Skip => {
                        if has_bulk && open && healthy && !killed {
                            let retry = if pressed {
                                TVB_SHRINK_RETRY_MS
                            } else {
                                TVB_SHRINK_IDLE_MS
                            };
                            bump_next(retry);
                        }
                    }
                }
                let Some(has_grown) = sr.grown_tvb_state_trylock() else {
                    bump_next(TVB_SHRINK_RETRY_MS);
                    return;
                };
                let state = TvbShrinkState {
                    has_grown_tvb: has_grown,
                    open,
                    claimed: sksm_idle_shrink_claimed(comp_claimed, render_claimed, true),
                    has_render_backlog,
                    in_flight,
                    drained,
                    healthy,
                    killed,
                    channel_ack_pending,
                    restart_pending,
                    m5_install_pending,
                };
                match sksm_tvb_shrink_due(state, now, sr.tvb_last_pub_ns, pressed) {
                    TvbShrinkDecision::ShrinkNow => {
                        if let Some((_grown, exts)) = sr.shrink_grown_tvb_take() {
                            *tvb_out = Some(exts);
                            any_shrunk = true;
                        } else if sr.grown_tvb_state_trylock().unwrap_or(true) {
                            bump_next(TVB_SHRINK_RETRY_MS);
                        }
                    }
                    TvbShrinkDecision::Wait(rem_ns) => {
                        let rem_ms =
                            rem_ns.div_ceil(1_000_000).clamp(1, u64::from(u32::MAX)) as u32;
                        bump_next(rem_ms);
                    }
                    TvbShrinkDecision::Skip => {
                        if has_grown || in_flight || !drained {
                            let retry = if pressed && has_grown {
                                TVB_SHRINK_RETRY_MS
                            } else {
                                TVB_SHRINK_IDLE_MS
                            };
                            bump_next(retry);
                        }
                    }
                }
            };
            if let Some(sr) = inner.sksm_render.as_deref_mut() {
                eval_pair(sr, &self.render_stamp_slot, &mut rend_reclaimed[0], &mut discarded[0]);
            }
            if let Some(sib) = inner.render_sibling.as_mut() {
                eval_pair(&mut sib.graph, &sib.slot, &mut rend_reclaimed[1], &mut discarded[1]);
            }
            if any_shrunk {
                inner.want_tvb_promote = false;
            }
            // Claimed under `self.inner`, as a park checks it: a graph parked before its ranges
            // are unmapped could go to another queue of this VM, which maps the same ranges.
            self.claim_g17p_submit()
        };
        // Discard reclaimed bulk objects and TVB extensions strictly outside `self.inner`
        // (while still holding `_kick_guard`) to preserve lock ordering with `self.vm.inner`.
        for reclaimed in comp_reclaimed.into_iter().flatten() {
            reclaimed.discard(&self.vm);
        }
        for reclaimed in rend_reclaimed.into_iter().flatten() {
            reclaimed.discard(&self.vm);
        }
        for exts in discarded.into_iter().flatten() {
            for ext in exts {
                ext.discard(&self.vm);
            }
        }
        drop(unmap_claim);
        drop(_kick_guard);
        if let Some(ms) = next_ms {
            self.arm_tvb_idle_work(ms);
        }
    }
    /// Gives idle second render graphs back while the open queues want more graphs than there are,
    /// at most `max` of them.
    pub(super) fn reclaim_render_siblings(&self, max: usize) {
        if !self.fw.is_healthy() {
            return;
        }
        /* Releasing render graphs issues firmware requests: never while it sleeps. */
        let Some(_gate) = self.fw.try_enter_kick_gate() else { return; };
        type Reclaimed = (RenderSibling, Arc<Vm>, Arc<Firmware>, SksmReleaseFailure);
        let mut reclaimed: KVec<Reclaimed> =
            KVec::with_capacity(crate::fw::SKSM_RENDER_GRAPH_SLOTS, GFP_KERNEL).unwrap_or_default();
        let mut overflow: Option<Reclaimed> = None;
        let until = shim::timer_ns().saturating_add(RENDER_SIBLING_BACKOFF_NS);
        {
            let mut owners = self.fw.render_sibling_owners().lock();
            'outer: for bound in [false, true] {
                let mut i = 0;
                while i < owners.len() && reclaimed.len() < max
                    && self.fw.render_pair_demand(owners.len()) > crate::fw::SKSM_RENDER_GRAPH_SLOTS
                {
                    // SAFETY: a queue in the list stays alive while it is there (`SiblingOwner`),
                    // and the list's lock is held.
                    let q = unsafe { &*owners[i].0 };
                    let taken = match q.inner.try_lock() {
                        Some(mut g)
                            if bound
                                && q.render_sibling_vacatable(&g, q.spec.is_m5_family())
                                && !g.render_sibling.as_ref().is_some_and(|sib| {
                                    render_sibling_pinned(
                                        sib.graph.bulk.is_some(), q.g17p_claimed(true),
                                    )
                                }) =>
                        {
                            // Kept stamps stay in flight until take_set. It queues
                            // the replay under this same lock before releasing it.
                            g.render_sibling_claimed = false;
                            if !q.spec.is_m5_family() {
                                g.render_sibling_backoff_until = until;
                            }
                            if g.forget_sibling(q.render_pairs) && !q.spec.is_m5_family() {
                                bump(&G17P_PAIR_STATS.sibling_unused);
                            }
                            let sib = g.take_render_sibling();
                            let failure = sksm_release_failure(
                                q.spec.is_m5_family(),
                                [],
                                sib.as_ref().map(|s| s.slot.timed_out()),
                                [
                                    q.stamp_slot.traversal_running(),
                                    g.sksm_siblings.iter().any(|s| s.slot.traversal_running()),
                                ],
                                q.sksm_ctx.as_ref().is_some_and(|c| c.traversal_spared()),
                            );
                            q.sync_has_sibling_stamps(&g);
                            Some((sib, q.vm.clone(), q.fw.clone(), failure))
                        }
                        Some(mut g)
                            if !bound
                                && g.render_sibling.is_none()
                                && g.render_sibling_claimed
                                && g.closed == Closed::Open
                                && !g.destroyed
                                && !q.render_busy(&g, 1)
                                && (q.spec.is_m5_family() || !g.kept_any())
                                && !q.g17p_claimed(true) =>
                        {
                            g.render_sibling_claimed = false;
                            if !q.spec.is_m5_family() {
                                g.render_sibling_backoff_until = until;
                            }
                            if g.forget_sibling(q.render_pairs) && !q.spec.is_m5_family() {
                                bump(&G17P_PAIR_STATS.sibling_unused);
                            }
                            q.sync_has_sibling_stamps(&g);
                            Some((None, q.vm.clone(), q.fw.clone(), SksmReleaseFailure::NONE))
                        }
                        _ => None,
                    };
                    let Some((sib, vm, fw, failure)) = taken else {
                        i += 1;
                        continue;
                    };
                    owners.swap_remove(i);
                    if let Some(sib) = sib {
                        if let Err(err) = reclaimed.push_within_capacity((sib, vm, fw, failure)) {
                            overflow = Some(err.0);
                            break 'outer;
                        }
                    }
                }
            }
        }
        if let Some((mut sib, vm, fw, failure)) = overflow {
            if Self::release_sksm_render_of(
                &fw, &vm, sib.graph, &sib.slot, &mut sib.claim, failure,
            ) {
                vm.note_quarantine();
            }
            sib.slot.drain_retired_timestamps();
        }
        for (mut sib, vm, fw, failure) in reclaimed {
            if Self::release_sksm_render_of(
                &fw, &vm, sib.graph, &sib.slot, &mut sib.claim, failure,
            ) {
                vm.note_quarantine();
            }
            sib.slot.drain_retired_timestamps();
        }
    }

    /// Run on one render pair for a while: drop the claim on a second one
    /// ([`RENDER_SIBLING_BACKOFF_NS`]).
    pub(super) fn back_off_render_sibling(&self) {
        {
            let mut g = self.inner.lock();
            if g.render_sibling.is_some() { return; }
            g.render_sibling_claimed = false;
            g.render_sibling_backoff_until =
                shim::timer_ns().saturating_add(RENDER_SIBLING_BACKOFF_NS);
        }
        self.unclaim_render_sibling_if_unclaimed();
    }

    /// Whether `g`'s second render pair is idle, drained, and safe to release.
    pub(super) fn render_sibling_vacatable(&self, g: &QueueInner, allow_claimed: bool) -> bool {
        if g.closed != Closed::Open || g.destroyed || self.render_busy(g, 1) {
            return false;
        }
        if !self.spec.is_m5_family() && g.kept_any() {
            return false;
        }
        if !allow_claimed && self.g17p_claimed(true) {
            return false;
        }
        g.render_sibling.as_ref().is_some_and(|sib| {
            render_sibling_vacatable(
                sib.graph.items_consumed(),
                sib.graph.is_drained(),
                sib.graph.pool_settled(),
            ) && !sib.graph.ctx.killed()
                && !self.fw.channel_ack_pending(&sib.graph.qids(), true)
                && !sib.slot.traversal_running()
                && sib.slot.kept_since().is_none()
        })
    }

    /// Give back this queue's second render pair if it has no render in flight, and back off
    /// for `backoff` ns, or, for one given back because it sat idle (`None`), for
    /// [`g17p_sibling_drop_backoff`] of the idle give-backs in a row. Whether it was given back.
    pub(super) fn drop_idle_render_sibling(&self, backoff: Option<u64>) -> bool {
        /* Releasing a render graph issues a firmware request: never while it sleeps. */
        let Some(_gate) = self.fw.try_enter_kick_gate() else { return false; };
        let (taken, unused) = {
            let mut g = self.inner.lock();
            if !self.render_sibling_vacatable(&g, true) { return false; }
            g.render_sibling_claimed = false;
            let backoff = backoff.unwrap_or_else(|| {
                let streak = g.render_sibling_drop_streak;
                g.render_sibling_drop_streak =
                    g17p_sibling_drop_streak(streak, g.render_sibling_renders);
                g17p_sibling_drop_backoff(streak)
            });
            g.render_sibling_backoff_until = shim::timer_ns().saturating_add(backoff);
            let unused = g.forget_sibling(self.render_pairs);
            let sib = g.take_render_sibling();
            self.sync_has_sibling_stamps(&g);
            (sib, unused)
        };
        self.unclaim_render_sibling_if_unclaimed();
        let Some(mut sib) = taken else { return false; };
        if self.release_sksm_render(sib.graph, &sib.slot, &mut sib.claim, false) {
            self.vm.note_quarantine();
        }
        sib.slot.drain_retired_timestamps();
        if !self.spec.is_m5_family() {
            bump(&G17P_PAIR_STATS.sibling_dropped);
            if unused { bump(&G17P_PAIR_STATS.sibling_unused); }
        }
        true
    }

    /// Under G17P pool pressure: give back the second render pair, and with it the render pool,
    /// of every queue (this one too) whose second pair has no render in flight, and back off
    /// their claims ([`RENDER_SIBLING_BACKOFF_NS`]). How many were given back.
    #[allow(dead_code)]
    pub(super) fn vacate_idle_render_siblings(&self) -> usize {
        if !self.fw.is_healthy() {
            return 0;
        }
        /* Releasing render graphs issues firmware requests: never while it sleeps. */
        let Some(_gate) = self.fw.try_enter_kick_gate() else { return 0; };
        type Vacated = (RenderSibling, Arc<Vm>, Arc<Firmware>);
        let Ok(mut vacated): Result<KVec<Vacated>> =
            KVec::with_capacity(crate::fw::SKSM_RENDER_GRAPH_SLOTS, GFP_KERNEL)
                .map_err(|_| ENOMEM)
        else { return 0; };
        let until = shim::timer_ns().saturating_add(RENDER_SIBLING_BACKOFF_NS);
        let mut n = 0usize;
        {
            let mut owners = self.fw.render_sibling_owners().lock();
            let mut i = 0;
            while i < owners.len() && vacated.len() < vacated.capacity() {
                // SAFETY: a queue in the list stays alive while it is there (`SiblingOwner`),
                // and the list's lock is held.
                let q = unsafe { &*owners[i].0 };
                let is_self = core::ptr::eq(q, self);
                let mut drop_unbuilt = false;
                let taken = match q.inner.try_lock() {
                    Some(mut g) if q.render_sibling_vacatable(&g, is_self) => {
                        g.render_sibling_claimed = false;
                        g.render_sibling_backoff_until = until;
                        if g.forget_sibling(q.render_pairs) && !q.spec.is_m5_family() {
                            bump(&G17P_PAIR_STATS.sibling_unused);
                        }
                        let sib = g.take_render_sibling();
                        q.sync_has_sibling_stamps(&g);
                        sib.map(|sib| (sib, q.vm.clone(), q.fw.clone()))
                    }
                    Some(mut g)
                        if !is_self
                            && g.render_sibling.is_none()
                            && g.render_sibling_claimed
                            && g.closed == Closed::Open
                            && !g.destroyed
                            && (q.spec.is_m5_family() || !g.kept_any())
                            && !q.g17p_claimed(true) =>
                    {
                        g.render_sibling_claimed = false;
                        g.render_sibling_backoff_until = until;
                        drop_unbuilt = true;
                        None
                    }
                    _ => None,
                };
                if let Some(entry) = taken {
                    owners.swap_remove(i);
                    n += 1;
                    let _ = vacated.push_within_capacity(entry);
                } else if drop_unbuilt {
                    owners.swap_remove(i);
                } else {
                    i += 1;
                }
            }
        }
        for (mut sib, vm, fw) in vacated {
            if Self::release_sksm_render_of(&fw, &vm, sib.graph, &sib.slot, &mut sib.claim, false) {
                vm.note_quarantine();
            }
            sib.slot.drain_retired_timestamps();
        }
        n
    }

    pub(super) fn release_context(
        &self, used: bool, failure: SksmReleaseFailure, drained: impl Fn() -> bool,
        acks_pending: impl Fn(&Firmware) -> bool,
    ) {
        let Some(ctx) = self.sksm_ctx.as_ref() else { return; };
        if used { ctx.note_published(); }
        if !ctx.published.load(Ordering::Relaxed) || ctx.killed() || failure.compute_fault {
            return;
        }
        let mut done = false;
        for _ in 0..10000 {
            if !self.fw.is_healthy() { return; }
            if drained() { done = true; break; }
            fsleep(Delta::from_micros(50));
        }
        self.fw.post_channel_error_acks();
        if !done || acks_pending(&self.fw) { return; }
        ctx.set_asid(self.vm.asid());
        ctx.release_scheduler_state(
            (u64::from(self.qid()) + 1) | (1u64 << 62), failure.kill_urgent(),
        );
    }
    pub(super) fn wait_graph_drained(fw: &Firmware, mut is_drained: impl FnMut() -> bool) -> bool {
        if is_drained() { return true; }
        if fw.is_healthy() {
            for _ in 0..10000 {
                if is_drained() { return true; }
                if !fw.is_healthy() { break; }
                fsleep(Delta::from_micros(50));
            }
        }
        false
    }
    pub(super) fn release_sksm_compute(
        &self, mut sc: KBox<SksmComputeGraph>, slot: &StampSlot, claim: &mut Option<QuotaClaim>,
        failure: &mut SksmReleaseFailure,
    ) -> bool {
        let qid = sc.qid;
        let drained = Self::wait_graph_drained(&self.fw, || sc.is_drained() && sc.pool_settled());
        if drained || self.fw.stopped() {
            self.vm.release_sksm_wns_of(slot);
        } else {
            self.vm.quarantine_sksm_wns_of(slot, qid);
        }
        sc.stamp_base = slot.current_stamp();
        self.fw.post_channel_error_acks();
        failure.compute_fault |= sc.fault_pending(slot.compute_fault());
        failure.timed_out |= slot.timed_out();
        let traversal = failure.traversal || (!sc.is_m5 && slot.traversal_running());
        let route = graph_release(
            self.fw.is_healthy(), self.fw.stopped(), drained,
            self.fw.channel_ack_pending(&[qid], true), sc.ctx.killed(), failure.compute_fault,
            traversal,
        );
        let quarantine = match route {
            GraphRelease::Release if !sc.owner_published() => {
                self.fw.finish_slot(qid);
                sc.restore_default_pool();
                sc.unbind_vm(&self.vm);
                sc.ctx.qids.give_back(qid);
                self.fw.return_sksm_comp_graph(sc);
                return false;
            }
            GraphRelease::Release => {
                sc.ctx.note_published();
                if !sc.pool_used || sc.ctx.release_freelist(sc.fl_gen, sc.fl_slot) {
                    self.fw.finish_slot(qid);
                    sc.reset_for_pool();
                    sc.unbind_vm(&self.vm);
                    drop(sc.ctx.consumed());
                    sc.ctx.qids.give_back(qid);
                    self.fw.return_sksm_comp_graph(sc);
                    self.fw.release_killed_sched_page(qid);
                    return false;
                }
                (!traversal || failure.compute_fault, true)
            }
            GraphRelease::Quarantine { kill } => (kill, drained),
            GraphRelease::Free => {
                self.fw.finish_slot(qid);
                sc.unbind_vm(&self.vm);
                sc.ctx.qids.give_back(qid);
                drop(sc);
                return false;
            }
        };
        let (kill, log_drained) = quarantine;
        self.fw.finish_slot_if_idle(qid);
        if !kill && traversal && !failure.compute_fault {
            sc.ctx.note_traversal_spared();
        }
        sc.quarantined_undrained = !log_drained
            || (sc.is_v26b123 && !sc.v26_counters_settled())
            || matches!(route, GraphRelease::Release);
        sc.ctx.set_asid(self.vm.asid());
        sc.kill_cookie = sc.ctx.kill(
            sc.kill_cookie_seed(), kill, failure.kill_urgent(),
        );
        sc.kill_acked.store(false, Ordering::Release);
        sc.kill_ack_rgen.store(0, Ordering::Release);
        self.fw.log_sksm_quarantine(
            "compute", qid, self.vm.asid(), log_drained, sc.submitted,
            sc.item_prod, sc.read_item_done(),
        );
        sc.quarantine_rgen = self.fw.reset_generation();
        sc.pinned_vm = Some(self.vm.clone());
        sc.quarantine_claim = claim.take();
        self.fw.quarantine_sksm_comp_graph(sc);
        self.fw.kick_held_kills_work();
        true
    }
    pub(super) fn release_sksm_render(
        &self, sr: KBox<SksmRenderGraph>, slot: &StampSlot, claim: &mut Option<QuotaClaim>,
        failure: SksmReleaseFailure,
    ) -> bool { Self::release_sksm_render_of(&self.fw, &self.vm, sr, slot, claim, failure) }
    pub(super) fn release_sksm_render_of(
        fw: &Arc<Firmware>, vm: &Arc<Vm>, mut sr: KBox<SksmRenderGraph>, slot: &StampSlot,
        claim: &mut Option<QuotaClaim>, failure: SksmReleaseFailure,
    ) -> bool {
        let drained = Self::wait_graph_drained(fw, || sr.is_drained() && sr.pool_settled());
        sr.unpublish_tvb();
        fw.clear_j813_last_fragment_qid(sr.fs_qid);
        if drained || fw.stopped() {
            vm.release_sksm_wns_of(slot);
        } else {
            vm.quarantine_sksm_wns_of(slot, sr.fs_qid);
        }
        sr.stamp_base = slot.current_stamp();
        let slot_id = sr.slot_id;
        fw.post_channel_error_acks();
        let route = graph_release(
            fw.is_healthy(), fw.stopped(), drained, fw.channel_ack_pending(&sr.qids(), true),
            sr.ctx.killed(), failure.compute_fault, failure.traversal,
        );
        let quarantine = match route {
            GraphRelease::Release if !sr.owner_published() => {
                fw.clear_idle_fl_slot(slot_id);
                fw.finish_slot(sr.fs_qid);
                sr.unbind_vm(vm);
                for qid in sr.qids() { sr.ctx.qids.give_back(qid); }
                fw.return_sksm_render_graph(slot_id, Some(sr));
                return false;
            }
            GraphRelease::Release => {
                sr.ctx.note_published();
                if !sr.plan_pool_used || sr.release_freelist_if_needed() {
                    fw.finish_slot(sr.fs_qid);
                    sr.reset_for_pool(fw);
                    sr.unbind_vm(vm);
                    drop(sr.ctx.consumed());
                    let qids = sr.qids();
                    for qid in qids { sr.ctx.qids.give_back(qid); }
                    fw.return_sksm_render_graph(slot_id, Some(sr));
                    for qid in qids { fw.release_killed_sched_page(qid); }
                    return false;
                }
                (!failure.traversal || failure.compute_fault, true)
            }
            GraphRelease::Quarantine { kill } => {
                if let Some(posted_seq) = fw.claim_idle_fl_slot(slot_id) {
                    if fw.wait_sksm_devctl_seq_consumed(posted_seq) {
                        sr.plan_pool_used = false;
                    } else {
                        sr.ctx.poison();
                    }
                }
                (kill, drained)
            }
            GraphRelease::Free => {
                fw.clear_idle_fl_slot(slot_id);
                fw.finish_slot(sr.fs_qid);
                sr.unbind_vm(vm);
                for qid in sr.qids() { sr.ctx.qids.give_back(qid); }
                drop(sr);
                fw.return_sksm_render_graph(slot_id, None);
                return false;
            }
        };
        let (kill, log_drained) = quarantine;
        fw.finish_slot_if_idle(sr.fs_qid);
        sr.quarantined_undrained = !log_drained
            || (sr.is_v26b123 && !sr.v26_counters_settled())
            || matches!(route, GraphRelease::Release);
        sr.ctx.set_asid(vm.asid());
        sr.kill_cookie = sr.ctx.kill(
            sr.kill_cookie_seed(), kill, failure.kill_urgent() || slot.timed_out(),
        );
        sr.kill_acked.store(false, Ordering::Release);
        sr.kill_ack_rgen.store(0, Ordering::Release);
        let (d_ta, d_fs) = sr.read_pair_done();
        fw.log_sksm_quarantine(
            "render", sr.fs_qid, vm.asid(), log_drained, sr.submitted,
            (sr.ta_item_prod << 16) | (sr.fs_item_prod & 0xffff),
            (d_ta << 16) | (d_fs & 0xffff),
        );
        sr.quarantine_rgen = fw.reset_generation();
        sr.pinned_vm = Some(vm.clone());
        sr.quarantine_claim = claim.take().map(QuotaClaim::quarantined);
        fw.quarantine_sksm_render_graph(slot_id, sr);
        fw.kick_held_kills_work();
        true
    }
    pub(crate) fn destroy(&self) {
        self.inner.lock().destroyed = true;
        self.budget.close();
    }
    pub(super) fn release_held(&self, held: Held) -> Released {
        let Held {
            sksm_comp, sksm_siblings, sksm_rend, rend_sib, mut qid_claim, mut rend_claim,
        } = held;
        let mut keep_qid_quarantined = false;
        let mut quarantined_vm = false;
        if self.spec.is_tier3() {
            let (cf, rf) = {
                let mut g = self.inner.lock();
                g.tier3_comp_ts_fence = None;
                g.tier3_render_ts_fence = None;
                (g.tier3_comp_fence.take(), g.tier3_render_fence.take())
            };
            let mut quarantined = false;
            for f in [cf, rf].into_iter().flatten() {
                if !shim::fence_is_signaled(f.raw())
                    && shim::fence_wait_uninterruptible(f.raw(), 2000).is_err()
                {
                    quarantined = true;
                }
            }
            return Released {
                keep_qid: false,
                quarantined_vm: quarantined,
                qid_claim,
                rend_claim,
            };
        }
        if let Some(c) = self.classic_compute.as_ref() {
            keep_qid_quarantined = Vm::release_classic_compute(
                &self.vm, &self.fw, &c.lease, self.qid(), &mut qid_claim,
            );
        } else {
            if self.fw.is_classic_recovering() {
                for _ in 0..12_000 {
                    if !self.fw.is_classic_recovering() || !self.fw.is_healthy() { break; }
                    fsleep(Delta::from_millis(1));
                }
            }
            let mut sksm_siblings = sksm_siblings;
            let mut sksm_comp = sksm_comp;
            let mut rend_sib = rend_sib;
            let mut sksm_rend = sksm_rend;
            let mut sticky_fault = false;
            let mut sticky_timed_out = false;
            let sample_failure = |sibs: &[ComputeSibling],
                                  comp: Option<&KBox<SksmComputeGraph>>,
                                  rsib: Option<&RenderSibling>,
                                  rend: Option<&KBox<SksmRenderGraph>>,
                                  sticky_fault: bool,
                                  sticky_timed_out: bool| {
                sksm_release_failure(
                    self.spec.is_m5_family(),
                    [
                        sticky_fault,
                        sibs.iter().any(|s| s.graph.fault_pending(s.slot.compute_fault())),
                        comp.is_some_and(|g| g.fault_pending(self.stamp_slot.compute_fault())),
                    ],
                    [
                        sticky_timed_out,
                        sibs.iter().any(|s| s.slot.timed_out()),
                        comp.is_some() && self.stamp_slot.timed_out(),
                        rsib.is_some_and(|s| s.slot.timed_out()),
                        rend.is_some() && self.render_stamp_slot.timed_out(),
                    ],
                    [
                        sibs.iter().any(|s| s.slot.traversal_running()),
                        comp.is_some() && self.stamp_slot.traversal_running(),
                    ],
                    self.sksm_ctx.as_ref().is_some_and(|c| c.traversal_spared()),
                )
            };
            let failure = sample_failure(
                &sksm_siblings, sksm_comp.as_ref(), rend_sib.as_ref(), sksm_rend.as_ref(),
                sticky_fault, sticky_timed_out,
            );
            {
                let comps = || {
                    Iterator::chain(sksm_siblings.iter().map(|s| &*s.graph), sksm_comp.as_deref())
                };
                let rends =
                    || Iterator::chain(rend_sib.iter().map(|s| &*s.graph), sksm_rend.as_deref());
                self.release_context(
                    comps().any(|g| g.owner_published()) || rends().any(|g| g.owner_published()),
                    failure,
                    || comps().all(|g| g.is_drained() && g.pool_settled())
                        && rends().all(|g| g.is_drained() && g.pool_settled()),
                    |fw| {
                        comps().any(|g| fw.channel_ack_pending(&[g.qid], true))
                            || rends().any(|g| fw.channel_ack_pending(&g.qids(), true))
                    },
                );
            }
            /* Re-sample before each sequential release: an earlier graph may drain cleanly
             * (clearing ray traversal) or hit a fault/timeout during its up-to-500 ms wait. */
            while !sksm_siblings.is_empty() {
                let mut failure = sample_failure(
                    &sksm_siblings, sksm_comp.as_ref(), rend_sib.as_ref(), sksm_rend.as_ref(),
                    sticky_fault, sticky_timed_out,
                );
                let Some(mut sib) = sksm_siblings.pop() else { break; };
                let qid = sib.graph.qid;
                let kept =
                    self.release_sksm_compute(sib.graph, &sib.slot, &mut sib.claim, &mut failure);
                sticky_fault |= failure.compute_fault;
                sticky_timed_out |= failure.timed_out;
                sib.slot.drain_retired_timestamps();
                if !kept { self.fw.free_qid(qid); }
                quarantined_vm |= kept;
            }
            if sksm_comp.is_some() {
                let mut failure = sample_failure(
                    &sksm_siblings, sksm_comp.as_ref(), rend_sib.as_ref(), sksm_rend.as_ref(),
                    sticky_fault, sticky_timed_out,
                );
                if let Some(sc) = sksm_comp.take() {
                    keep_qid_quarantined = self.release_sksm_compute(
                        sc, &self.stamp_slot, &mut qid_claim, &mut failure,
                    );
                    sticky_fault |= failure.compute_fault;
                    sticky_timed_out |= failure.timed_out;
                    quarantined_vm |= keep_qid_quarantined;
                }
            }
            if rend_sib.is_some() {
                let failure = sample_failure(
                    &sksm_siblings, sksm_comp.as_ref(), rend_sib.as_ref(), sksm_rend.as_ref(),
                    sticky_fault, sticky_timed_out,
                );
                if let Some(mut sib) = rend_sib.take() {
                    quarantined_vm |=
                        self.release_sksm_render(sib.graph, &sib.slot, &mut sib.claim, failure);
                    sticky_timed_out |= failure.timed_out || sib.slot.timed_out();
                    sib.slot.drain_retired_timestamps();
                }
            }
            if sksm_rend.is_some() {
                let failure = sample_failure(
                    &sksm_siblings, sksm_comp.as_ref(), rend_sib.as_ref(), sksm_rend.as_ref(),
                    sticky_fault, sticky_timed_out,
                );
                if let Some(sr) = sksm_rend.take() {
                    quarantined_vm |= self.release_sksm_render(
                        sr, &self.render_stamp_slot, &mut rend_claim, failure,
                    );
                    sticky_timed_out |= failure.timed_out || self.render_stamp_slot.timed_out();
                }
            }
            if let Some(ctx) = self.sksm_ctx.as_ref() {
                if needs_late_scheduler_release(
                    self.fw.is_healthy() && !self.fw.stopped(),
                    ctx.published.load(Ordering::Relaxed),
                    ctx.killed(),
                    ctx.poisoned(),
                    ctx.released(),
                    quarantined_vm,
                ) {
                    let failure = sample_failure(
                        &sksm_siblings, sksm_comp.as_ref(), rend_sib.as_ref(), sksm_rend.as_ref(),
                        sticky_fault, sticky_timed_out,
                    );
                    ctx.set_asid(self.vm.asid());
                    ctx.note_qids_released();
                    ctx.release_scheduler_state(
                        (u64::from(self.qid()) + 1) | (1u64 << 62),
                        failure.kill_urgent(),
                    );
                }
                quarantined_vm |= ctx.killed();
            }
        }
        Released { keep_qid: keep_qid_quarantined, quarantined_vm, qid_claim, rend_claim }
    }
    pub(super) fn finish_held(&self, released: Released) {
        let Released { keep_qid, qid_claim, rend_claim, .. } = released;
        let qid = self.qid.swap(NO_QID, Ordering::AcqRel);
        if !keep_qid && qid != NO_QID { self.fw.free_qid(qid); }
        if !self.spec.is_classic_or_tier3() {
            self.fw.arm_sksm_idle_shrink(SKSM_GRAPH_IDLE_SHRINK);
            self.fw.note_sksm_queue(false);
        }
        drop(rend_claim);
        drop(qid_claim);
    }
    pub(super) fn close_for_open_client(&self) -> Option<Next> {
        let g17p = !self.spec.is_classic_or_tier3() && !self.spec.is_m5_family();
        let vm_failed = self.vm.is_faulted();
        if !g17p || !vm_failed { return None; }
        let held = {
            let mut g = self.inner.lock();
            let open = !g.destroyed && g.worker.is_some() && g.closed == Closed::Open;
            let holds = g.sksm_compute.is_some() || g.sksm_render.is_some()
                || !g.sksm_siblings.is_empty() || g.render_sibling.is_some();
            match failed_open_owner(
                g17p, vm_failed, open, holds, self.fw.is_healthy(), self.fw.is_classic_recovering(),
            ) {
                OpenOwner::Keep => return None,
                OpenOwner::Later => return Some(Next::Later),
                OpenOwner::Close => {}
            }
            /* A submit between its checkout and its kick may be taking a QID or graph for this
             * queue (`Queue::compute_qid`, `Queue::park_retry`): close once it is done, so it
             * either publishes before this takes everything or finds the queue closed. */
            if self.g17p_claimed(false) || self.g17p_claimed(true) { return Some(Next::Later); }
            if !g.closed.close(true) { return None; }
            g.render_sibling_claimed = false;
            g.mesh_ticket = [None, None];
            let held = g.take_held();
            self.sync_has_sibling_stamps(&g);
            held
        };
        self.budget.close();
        self.cancel_backlog(EIO);
        self.unclaim_render_sibling();
        self.unclaim_g17p_pools();
        let released = self.release_held(held);
        let quarantined = released.quarantined_vm;
        if quarantined { self.vm.note_quarantine(); }
        let qid = self.qid();
        self.finish_held(released);
        self.fw.note_closed_for_open_client(
            qid, self.vm.asid(), self.fw.reset_generation(), quarantined,
        );
        None
    }
}
