// SPDX-License-Identifier: GPL-2.0-only

//! Tier 3 (G13/G14 v27.2) command submission and deferred backlog.

use super::*;

/// Bounded per-queue Tier 3 render history depth (2x `RENDER_PASS_SLOTS = 8`).
pub(crate) const TIER3_RENDER_HISTORY: usize = 16;
/// Bounded per-queue Tier 3 compute history depth (> `POOL_SLOTS = 48`).
pub(crate) const TIER3_COMP_HISTORY: usize = 64;

#[derive(Clone)]
pub(crate) struct Tier3FenceEntry {
    pub(crate) seq: u64,
    /// Highest prior sequence number guaranteed finished whenever this entry's
    /// fence finishes (both in hardware and in fence-signaling order).
    pub(crate) covers_before: u64,
    pub(crate) fence: Fence,
    pub(crate) has_ts: bool,
}

/// Bounded ascending-seqno history of in-flight Tier 3 fences for one engine
/// (render or compute) of a single userspace queue.
///
/// Signaled entries are pruned before recording and before queries. Any `seq`
/// strictly above `evicted_max_seq` that is absent from `entries` is provably
/// signaled; if capacity overflow ever evicts an unsignaled entry,
/// `evicted_max_seq` (and `overflow_fence`) force conservative fallback to all
/// active uncovered fences for any query reaching `<= evicted_max_seq`.
pub(crate) struct Tier3FenceHistory {
    entries: KVec<Tier3FenceEntry>,
    cap: usize,
    evicted_max_seq: u64,
    evicted_ts_max_seq: u64,
    overflow_fence: Option<Fence>,
}

impl Tier3FenceHistory {
    pub(crate) fn new(cap: usize) -> Result<Self> {
        let cap = cap.max(1);
        Ok(Self {
            entries: KVec::with_capacity(cap, GFP_KERNEL)?,
            cap,
            evicted_max_seq: 0,
            evicted_ts_max_seq: 0,
            overflow_fence: None,
        })
    }

    pub(crate) fn prune_signaled(&mut self) {
        self.entries
            .retain(|e| !shim::fence_is_signaled(e.fence.raw()));
        if self
            .overflow_fence
            .as_ref()
            .is_some_and(|f| shim::fence_is_signaled(f.raw()))
        {
            self.overflow_fence = None;
        }
    }

    pub(crate) fn is_idle(&self) -> bool {
        self.overflow_fence
            .as_ref()
            .is_none_or(|f| shim::fence_is_signaled(f.raw()))
            && self
                .entries
                .iter()
                .all(|e| shim::fence_is_signaled(e.fence.raw()))
    }

    pub(crate) fn has_active(&mut self) -> bool {
        self.prune_signaled();
        !self.entries.is_empty() || self.overflow_fence.is_some()
    }

    pub(crate) fn oldest_unsignaled(&self) -> Option<Fence> {
        if let Some(f) = self
            .overflow_fence
            .as_ref()
            .filter(|f| !shim::fence_is_signaled(f.raw()))
        {
            return Some(f.clone());
        }
        self.entries
            .iter()
            .find(|e| !shim::fence_is_signaled(e.fence.raw()))
            .map(|e| e.fence.clone())
    }

    /// Returns a fence to wait on if the history is at full unsignaled capacity,
    /// ensuring normal submission backpressures instead of evicting live fences.
    pub(crate) fn full_wait_fence(&mut self) -> Option<Fence> {
        self.prune_signaled();
        if self.entries.len() < self.cap {
            return None;
        }
        self.oldest_unsignaled()
    }

    pub(crate) fn record(&mut self, seq: u64, fence: Fence, covers_before: u64, has_ts: bool) {
        self.prune_signaled();
        if self.entries.len() >= self.cap {
            if let Ok(old) = self.entries.remove(0) {
                if !shim::fence_is_signaled(old.fence.raw()) {
                    self.evicted_max_seq = self.evicted_max_seq.max(old.seq);
                    if old.has_ts {
                        self.evicted_ts_max_seq = self.evicted_ts_max_seq.max(old.seq);
                    }
                    if self
                        .overflow_fence
                        .as_ref()
                        .is_none_or(|f| shim::fence_is_signaled(f.raw()))
                    {
                        self.overflow_fence = Some(old.fence);
                    }
                }
            }
        }
        let _ = self.entries.push_within_capacity(Tier3FenceEntry {
            seq,
            covers_before,
            fence,
            has_ts,
        });
    }

    /// Returns the newest unsignaled fence with `seq <= target`, ignoring
    /// `covers_before` so CPU waiters observe completion of every submission
    /// through `target` even under out-of-order signaling. Falls back to all
    /// active/overflow fences if `target <= evicted_max_seq`.
    pub(crate) fn latest_unsignaled_through(&self, target: u64) -> Option<Fence> {
        if target == 0 {
            return None;
        }
        let overflow = target <= self.evicted_max_seq;
        for e in self.entries.iter().rev() {
            if (overflow || e.seq <= target) && !shim::fence_is_signaled(e.fence.raw()) {
                return Some(e.fence.clone());
            }
        }
        if overflow {
            return self
                .overflow_fence
                .as_ref()
                .filter(|f| !shim::fence_is_signaled(f.raw()))
                .cloned();
        }
        None
    }

    /// Returns the oldest unsignaled host-timestamp writer with `seq <= target`,
    /// ignoring `covers_before`. Falls back conservatively if
    /// `target <= evicted_ts_max_seq`.
    pub(crate) fn ts_unsignaled_through(&self, target: u64) -> Option<Fence> {
        if target == 0 {
            return None;
        }
        if target <= self.evicted_ts_max_seq {
            return self.oldest_unsignaled();
        }
        self.entries
            .iter()
            .find(|e| e.seq <= target && e.has_ts && !shim::fence_is_signaled(e.fence.raw()))
            .map(|e| e.fence.clone())
    }

    fn is_covered_within(&self, idx: usize, limit: Option<u64>, preserve_ts: bool) -> bool {
        let e = &self.entries[idx];
        self.entries[idx + 1..]
            .iter()
            .take_while(|later| limit.is_none_or(|m| later.seq <= m))
            .any(|later| {
                !shim::fence_is_signaled(later.fence.raw())
                    && later.covers_before >= e.seq
                    && (!preserve_ts || !e.has_ts || later.has_ts)
            })
    }

    fn collect_uncovered(
        &self,
        limit: Option<u64>,
        preserve_ts: bool,
        out: &mut [Option<Fence>],
    ) -> (usize, bool) {
        let overflow = limit.is_some_and(|t| t <= self.evicted_max_seq);
        let eff_limit = if overflow { None } else { limit };
        let mut n = 0usize;
        let mut truncated = false;
        let mut push = |f: &Fence| {
            if n < out.len() {
                out[n] = Some(f.clone());
                n += 1;
            } else {
                truncated = true;
            }
        };
        if limit.is_none() || overflow {
            if let Some(f) = self
                .overflow_fence
                .as_ref()
                .filter(|f| !shim::fence_is_signaled(f.raw()))
            {
                push(f);
            }
        }
        for (i, e) in self.entries.iter().enumerate() {
            if let Some(max_seq) = eff_limit {
                if e.seq > max_seq {
                    break;
                }
            }
            if shim::fence_is_signaled(e.fence.raw()) {
                continue;
            }
            if !self.is_covered_within(i, eff_limit, preserve_ts) {
                push(&e.fence);
            }
        }
        (n, truncated)
    }

    pub(crate) fn uncovered_through(
        &self,
        target: u64,
        out: &mut [Option<Fence>],
    ) -> (usize, bool) {
        if target == 0 {
            return (0, false);
        }
        self.collect_uncovered(Some(target), false, out)
    }

    pub(crate) fn uncovered_all(
        &self,
        preserve_ts: bool,
        out: &mut [Option<Fence>],
    ) -> (usize, bool) {
        self.collect_uncovered(None, preserve_ts, out)
    }

    pub(crate) fn count_uncovered(&self, preserve_ts: bool) -> usize {
        let mut n = usize::from(
            self.overflow_fence
                .as_ref()
                .is_some_and(|f| !shim::fence_is_signaled(f.raw())),
        );
        for (i, e) in self.entries.iter().enumerate() {
            if shim::fence_is_signaled(e.fence.raw()) {
                continue;
            }
            if !self.is_covered_within(i, None, preserve_ts) {
                n += 1;
            }
        }
        n
    }

    pub(crate) fn count_uncovered_after_push(
        &self,
        covers_before: u64,
        has_ts: bool,
        preserve_ts: bool,
    ) -> usize {
        let mut n = 1 + usize::from(
            self.overflow_fence
                .as_ref()
                .is_some_and(|f| !shim::fence_is_signaled(f.raw())),
        );
        for (i, e) in self.entries.iter().enumerate() {
            if shim::fence_is_signaled(e.fence.raw()) {
                continue;
            }
            let covered_by_new =
                covers_before >= e.seq && (!preserve_ts || !e.has_ts || has_ts);
            if !covered_by_new && !self.is_covered_within(i, None, preserve_ts) {
                n += 1;
            }
        }
        n
    }

    fn iter_active_fences(&self) -> impl Iterator<Item = &Fence> {
        core::iter::Iterator::chain(
            self.overflow_fence.iter(),
            self.entries.iter().map(|e| &e.fence),
        )
    }
}

/// Per-queue Tier 3 active fence tracking (allocated only on Tier 3 queues).
pub(crate) struct Tier3QueueState {
    pub(crate) renders: Tier3FenceHistory,
    pub(crate) computes: Tier3FenceHistory,
    pub(crate) comp_qi: Option<usize>,
}

impl Tier3QueueState {
    #[inline(never)]
    pub(crate) fn new_boxed() -> Result<KBox<Self>> {
        let renders = Tier3FenceHistory::new(TIER3_RENDER_HISTORY)?;
        let computes = Tier3FenceHistory::new(TIER3_COMP_HISTORY)?;
        Ok(KBox::new(
            Self {
                renders,
                computes,
                comp_qi: None,
            },
            GFP_KERNEL,
        )?)
    }

    pub(crate) fn is_idle(&self) -> bool {
        self.renders.is_idle() && self.computes.is_idle()
    }

    pub(crate) fn iter_active_fences(&self) -> impl Iterator<Item = &Fence> {
        core::iter::Iterator::chain(
            self.renders.iter_active_fences(),
            self.computes.iter_active_fences(),
        )
    }
}

/// Resolves a Tier 3 render packet's `ta_prior_render` or `frag_prior_render`
/// count-back distance into the highest prior render sequence number (`cmd.rseq`)
/// that must complete before that stage begins.
///
/// Matches `aurora_drm.h`: 0 waits for none; `1 <= prior < rseq` names
/// `rseq - prior`; a count past the start of the queue (`prior >= rseq`) keeps
/// the full wait (`rseq - 1`, or `None` for the queue's first render `rseq <= 1`).
pub(crate) const fn tier3_render_prior_render_target(rseq: u64, prior: u64) -> Option<u64> {
    if prior == 0 || rseq <= 1 {
        None
    } else if prior >= rseq {
        Some(rseq - 1)
    } else {
        Some(rseq - prior)
    }
}

/// Adopts every uncovered active fence in `history` through `target` into
/// `waits`. Returns `Err(wait_fence)` if any required fence cannot be adopted
/// in hardware or would exceed `TIER3_MAX_EXT_BARRIERS` / `OUT_LEAVES`.
#[inline(never)]
pub(crate) fn adopt_tier3_history_through(
    history: &Tier3FenceHistory,
    target: u64,
    waits: &mut crate::v27_2_rt::Tier3HwWaits,
    vm_id: u32,
    gen: u64,
    no_query_access: bool,
    allow_render_wait: bool,
) -> core::result::Result<(), Fence> {
    let mut wait_buf: [Option<Fence>; OUT_LEAVES] = [const { None }; OUT_LEAVES];
    let (n_w, overflowed) = history.uncovered_through(target, &mut wait_buf);
    if overflowed {
        if let Some(wf) = wait_buf[0]
            .clone()
            .or_else(|| history.oldest_unsignaled())
        {
            return Err(wf);
        }
    }
    for f in wait_buf[..n_w].iter().flatten() {
        if gen == 0 || !waits.adopt_fence(f, vm_id, no_query_access, allow_render_wait) {
            let wf = if waits.len() >= crate::v27_2_rt::TIER3_MAX_EXT_BARRIERS {
                wait_buf[0].clone().unwrap_or_else(|| f.clone())
            } else {
                f.clone()
            };
            return Err(wf);
        }
    }
    Ok(())
}

impl Queue {
    #[inline(never)]
    pub(crate) fn tier3_merge_out_fences(
        own: &[Option<Fence>],
        ext: &[Option<Fence>],
        last_fence: Option<Fence>,
    ) -> ([Option<Fence>; OUT_LEAVES], usize) {
        let mut out: [Option<Fence>; OUT_LEAVES] = [const { None }; OUT_LEAVES];
        let mut n = 0usize;
        let mut push_dedup = |f: &Fence, keep_errored: bool| {
            let signaled = shim::fence_is_signaled(f.raw());
            let err = shim::fence_error(f.raw());
            if signaled && (!keep_errored || err >= 0) {
                return;
            }
            if err >= 0 {
                // SAFETY: `f` holds a live fence reference.
                if let Some(src) = unsafe { fence::fw_source(f.raw()) } {
                    for slot in out[..n].iter_mut() {
                        if let Some(existing) = slot.as_ref() {
                            if shim::fence_error(existing.raw()) >= 0 {
                                // SAFETY: `existing` holds a live fence reference.
                                if let Some(esrc) = unsafe { fence::fw_source(existing.raw()) } {
                                    if esrc.qid == src.qid
                                        && esrc.render == src.render
                                        && esrc.gen == src.gen
                                    {
                                        if src.ts > esrc.ts {
                                            *slot = Some(f.clone());
                                        }
                                        return;
                                    }
                                }
                            }
                        }
                    }
                }
            }
            if n < OUT_LEAVES {
                out[n] = Some(f.clone());
                n += 1;
            }
        };
        for f in own.iter().flatten() {
            push_dedup(f, false);
        }
        for f in ext.iter().flatten() {
            push_dedup(f, true);
        }
        if n == 0 {
            if let Some(f) = last_fence {
                out[0] = Some(f);
                n = 1;
            }
        }
        (out, n)
    }

    pub(super) fn tier3_collect_out_fences(
        g: &QueueInner,
        last_fence: Option<Fence>,
        ext_fences: &[Option<Fence>],
    ) -> ([Option<Fence>; OUT_LEAVES], usize) {
        let mut own: [Option<Fence>; OUT_LEAVES] = [const { None }; OUT_LEAVES];
        let mut n_own = 0usize;
        if let Some(t3) = g.tier3.as_deref() {
            let (nr, _) = t3.renders.uncovered_all(true, &mut own);
            n_own = nr;
            if n_own < OUT_LEAVES {
                let (nc, _) = t3.computes.uncovered_all(true, &mut own[n_own..]);
                n_own += nc;
            }
        }
        Self::tier3_merge_out_fences(&own[..n_own], ext_fences, last_fence)
    }

    pub(super) fn resolve_tier3_deferred_many(
        d: Deferred,
        active: &[Option<Fence>],
        err: Option<Error>,
    ) {
        let _ts = d.ts_writes;
        let Some(out) = d.out else { return; };
        let mut leaves = [core::ptr::null_mut(); OUT_LEAVES];
        let mut n = 0;
        for f in active.iter().flatten() {
            if n >= OUT_LEAVES {
                break;
            }
            leaves[n] = f.raw();
            n += 1;
        }
        shim::out_resolve(&out, &leaves[..n], err);
    }

    #[cfg(CONFIG_KUNIT = "y")]
    pub(super) fn tier3_compute_waits_prior_render(cmd: &DecodedCmd) -> bool {
        u32::from(cmd.pkt_type) == uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE
            && cmd.compute.prior_render != 0
    }

    #[cfg(CONFIG_KUNIT = "y")]
    pub(super) fn tier3_render_waits_prior_compute(cmd: &DecodedCmd) -> bool {
        u32::from(cmd.pkt_type) == uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER
            && (cmd.render.ta_prior_compute != 0 || cmd.render.frag_prior_compute != 0)
    }

    #[cfg(CONFIG_KUNIT = "y")]
    pub(super) fn tier3_render_waits_prior_render(cmd: &DecodedCmd) -> bool {
        u32::from(cmd.pkt_type) == uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER
            && cmd.render.ta_prior_render != 0
    }

    pub(super) fn tier3_has_gpu_cmd(cmds: &[DecodedCmd]) -> bool {
        cmds.iter().any(|c| {
            let pkt = u32::from(c.pkt_type);
            pkt == uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE
                || pkt == uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER
        })
    }

    pub(super) fn tier3_has_render_cmd(cmds: &[DecodedCmd]) -> bool {
        cmds.iter()
            .any(|c| u32::from(c.pkt_type) == uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER)
    }

    pub(super) fn try_adopt_tier3_waits(
        waits: &[Fence],
        inputs: &[Fence],
        vm_id: u32,
        gen: u64,
        no_query_access: bool,
        allow_render_wait: bool,
    ) -> Option<(
        crate::v27_2_rt::Tier3HwWaits,
        [Option<Fence>; crate::v27_2_rt::TIER3_MAX_EXT_BARRIERS],
    )> {
        let mut out = crate::v27_2_rt::Tier3HwWaits::new(gen);
        let mut out_fences: [Option<Fence>; crate::v27_2_rt::TIER3_MAX_EXT_BARRIERS] =
            [const { None }; crate::v27_2_rt::TIER3_MAX_EXT_BARRIERS];
        for f in core::iter::Iterator::chain(waits.iter(), inputs.iter()) {
            let signaled = shim::fence_is_signaled(f.raw());
            if signaled {
                if shim::fence_error(f.raw()) < 0 {
                    return None;
                }
                continue;
            }
            if !out.adopt_fence_with_fences(
                f,
                vm_id,
                no_query_access,
                allow_render_wait,
                Some(&mut out_fences),
            ) {
                return None;
            }
        }
        Some((out, out_fences))
    }

    #[inline(never)]
    #[allow(clippy::too_many_arguments)]
    pub(super) fn submit_tier3_cmd(
        &self,
        g: &mut QueueInner,
        cmd: &DecodedCmd,
        ts_list: &mut KVec<(u32, KBox<TsDropNode>)>,
        pending_db: &mut u8,
        ext_waits: &crate::v27_2_rt::Tier3HwWaits,
        ext_fences: &[Option<Fence>],
        ext_applied_mask: &mut u8,
        no_query_access: bool,
    ) -> Result<crate::v27_2_rt::Tier3Submit> {
        use crate::v27_2_rt::Tier3Submit;
        let pkt = u32::from(cmd.pkt_type);
        let is_compute = pkt == uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE;
        let is_render = pkt == uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER;
        if !is_compute && !is_render {
            return Ok(Tier3Submit::Submitted(shim::fence_stub()));
        }
        let QueueInner {
            tier3,
            foreign_ts_writers,
            ..
        } = g;
        let Some(t3) = tier3.as_deref_mut() else {
            return Err(EINVAL);
        };
        let gen = if ext_waits.gen() != 0 {
            ext_waits.gen()
        } else {
            self.fw.tier3_source_gen().unwrap_or(0)
        };
        let mut ts_node = ts_list
            .iter()
            .position(|(end, _)| *end == cmd.end_cons)
            .map(|pos| ts_list.swap_remove(pos).1);
        let had_ts = ts_node.is_some();
        let restore_ts = |ts_node: &mut Option<KBox<TsDropNode>>,
                          ts_list: &mut KVec<(u32, KBox<TsDropNode>)>| {
            if let Some(ts) = ts_node.take() {
                let _ = ts_list.push((cmd.end_cons, ts), GFP_KERNEL);
            }
        };
        let ext_active = ext_fences
            .iter()
            .flatten()
            .filter(|f| !shim::fence_is_signaled(f.raw()))
            .count();
        let out_budget_wait = |t3: &Tier3QueueState| -> Option<Fence> {
            t3.renders
                .oldest_unsignaled()
                .or_else(|| t3.computes.oldest_unsignaled())
                .or_else(|| {
                    ext_fences
                        .iter()
                        .flatten()
                        .find(|f| !shim::fence_is_signaled(f.raw()))
                        .cloned()
                })
        };
        let mut render_covers_before = 0u64;
        let mut comp_covers_before = 0u64;
        let res = if is_compute {
            let rend_target = ring::render_target(cmd);
            let comp_target =
                ring::compute_target(cmd.compute.prior_compute, cmd.cseq.saturating_sub(1));
            if let Some(wf) = tier3_compute_ts_barrier(
                cmd.compute.compute_flags,
                rend_target,
                comp_target,
                &mut t3.renders,
                &mut t3.computes,
                foreign_ts_writers,
            ) {
                restore_ts(&mut ts_node, ts_list);
                return Ok(Tier3Submit::Wait(wf));
            }
            if let Some(wf) = t3.computes.full_wait_fence() {
                restore_ts(&mut ts_node, ts_list);
                return Ok(Tier3Submit::Wait(wf));
            }
            let prev_sticky_qi = t3.computes.has_active().then_some(t3.comp_qi).flatten();
            let mut sticky_qi = prev_sticky_qi;
            let already_covered = sticky_qi.is_some_and(|qi| {
                (*ext_applied_mask & (1u8 << crate::v27_2_rt::COMP_EVENT_SLOTS[qi])) != 0
            });
            let mut comp_waits = if !already_covered && !ext_waits.is_empty() {
                *ext_waits
            } else {
                crate::v27_2_rt::Tier3HwWaits::new(gen)
            };
            let cmd_no_query = (cmd.compute.compute_flags
                & uapi::drm_aurora_compute_flags_DRM_AURORA_COMPUTE_NO_QUERY_ACCESS)
                != 0;
            t3.renders.prune_signaled();
            if let Some(target) = rend_target {
                if let Err(wf) = adopt_tier3_history_through(
                    &t3.renders,
                    target,
                    &mut comp_waits,
                    self.vm.id,
                    gen,
                    cmd_no_query,
                    true,
                ) {
                    restore_ts(&mut ts_node, ts_list);
                    return Ok(Tier3Submit::Wait(wf));
                }
            }
            let expected_covers = if prev_sticky_qi.is_some() {
                cmd.cseq.saturating_sub(1)
            } else {
                0
            };
            let rend_leaves = t3.renders.count_uncovered(true);
            let comp_leaves = t3
                .computes
                .count_uncovered_after_push(expected_covers, had_ts, true);
            if rend_leaves + comp_leaves + ext_active > OUT_LEAVES {
                if let Some(wf) = out_budget_wait(t3) {
                    restore_ts(&mut ts_node, ts_list);
                    return Ok(Tier3Submit::Wait(wf));
                }
            }
            let r = self.fw.submit_tier3_compute(
                self.id,
                &mut sticky_qi,
                &self.vm,
                self.usc_exec_base,
                cmd,
                &mut ts_node,
                pending_db,
                &comp_waits,
            );
            if matches!(r, Ok(Tier3Submit::Submitted(_))) {
                if prev_sticky_qi.is_some() && prev_sticky_qi == sticky_qi {
                    comp_covers_before = cmd.cseq.saturating_sub(1);
                }
                t3.comp_qi = sticky_qi;
                if let Some(qi) = sticky_qi {
                    *ext_applied_mask |= 1u8 << crate::v27_2_rt::COMP_EVENT_SLOTS[qi];
                }
            }
            r
        } else {
            let ta_bit = 1u8 << crate::v27_2_rt::TA_EVENT_SLOT;
            let mut ta_waits = if (*ext_applied_mask & ta_bit) == 0 && !ext_waits.is_empty() {
                *ext_waits
            } else {
                crate::v27_2_rt::Tier3HwWaits::new(gen)
            };
            let mut fs_waits = crate::v27_2_rt::Tier3HwWaits::new(gen);
            t3.renders.prune_signaled();
            if let Some(wf) = t3.renders.full_wait_fence() {
                restore_ts(&mut ts_node, ts_list);
                return Ok(Tier3Submit::Wait(wf));
            }
            /* On Tier 3 firmware 27.2, firmware publishes fs_queue.fw_stamp before
             * fragment post-processing teardown completes, so an opcode-4 TA wait
             * on FS_EVENT_SLOTS can let a subsequent vertex stage read stale
             * fragment SSBO writes. Keep cursor-gated CPU waiting
             * (fw_stamp + user_stamp + retired_cursor) for ta_prior_render != 0,
             * resolved to the exact prior render target so already-signaled earlier
             * renders do not stall behind newer active ones. */
            let ta_render_target =
                tier3_render_prior_render_target(cmd.rseq, cmd.render.ta_prior_render);
            if let Some(target) = ta_render_target {
                if let Some(wf) = t3.renders.latest_unsignaled_through(target) {
                    restore_ts(&mut ts_node, ts_list);
                    return Ok(Tier3Submit::Wait(wf));
                }
            }
            let frag_render_target =
                tier3_render_prior_render_target(cmd.rseq, cmd.render.frag_prior_render);
            if let Some(target) =
                frag_render_target.filter(|&ft| ft > ta_render_target.unwrap_or(0))
            {
                if let Err(wf) = adopt_tier3_history_through(
                    &t3.renders,
                    target,
                    &mut fs_waits,
                    self.vm.id,
                    gen,
                    true,
                    true,
                ) {
                    restore_ts(&mut ts_node, ts_list);
                    return Ok(Tier3Submit::Wait(wf));
                }
            }
            render_covers_before = ta_render_target.max(frag_render_target).unwrap_or(0);
            let (ta_comp_target, frag_comp_target) = ring::render_compute_targets(cmd);
            t3.computes.prune_signaled();
            if self.fw.tier3_render_waits_on_cpu() {
                if let Some(target) = ta_comp_target.max(frag_comp_target) {
                    if let Some(wf) = t3.computes.latest_unsignaled_through(target) {
                        restore_ts(&mut ts_node, ts_list);
                        return Ok(Tier3Submit::Wait(wf));
                    }
                }
            } else {
                if let Some(target) = ta_comp_target {
                    if let Err(wf) = adopt_tier3_history_through(
                        &t3.computes,
                        target,
                        &mut ta_waits,
                        self.vm.id,
                        gen,
                        no_query_access,
                        false,
                    ) {
                        restore_ts(&mut ts_node, ts_list);
                        return Ok(Tier3Submit::Wait(wf));
                    }
                }
                if let Some(target) =
                    frag_comp_target.filter(|&ft| ft > ta_comp_target.unwrap_or(0))
                {
                    if let Err(wf) = adopt_tier3_history_through(
                        &t3.computes,
                        target,
                        &mut fs_waits,
                        self.vm.id,
                        gen,
                        no_query_access,
                        false,
                    ) {
                        restore_ts(&mut ts_node, ts_list);
                        return Ok(Tier3Submit::Wait(wf));
                    }
                }
            }
            let rend_leaves =
                t3.renders
                    .count_uncovered_after_push(render_covers_before, had_ts, true);
            let comp_leaves = t3.computes.count_uncovered(true);
            if rend_leaves + comp_leaves + ext_active > OUT_LEAVES {
                if let Some(wf) = out_budget_wait(t3) {
                    restore_ts(&mut ts_node, ts_list);
                    return Ok(Tier3Submit::Wait(wf));
                }
            }
            let mut allow_expand = true;
            let r = loop {
                let r = self.fw.submit_tier3_render(
                    &self.vm,
                    self.usc_exec_base,
                    cmd,
                    &mut ts_node,
                    pending_db,
                    allow_expand,
                    &ta_waits,
                    &fs_waits,
                );
                if matches!(r, Ok(Tier3Submit::ExpandRenderScratch)) {
                    match self.vm.expand_tier3_render_scratch() {
                        Ok(()) => {
                            allow_expand = false;
                            continue;
                        }
                        Err(e) if e == ENOMEM => {
                            allow_expand = false;
                            continue;
                        }
                        Err(e) => break Err(e),
                    }
                }
                break r;
            };
            if matches!(r, Ok(Tier3Submit::Submitted(_))) {
                *ext_applied_mask |= ta_bit;
            }
            r
        };
        if let Some(ts) = ts_node {
            if matches!(res, Ok(Tier3Submit::Wait(_) | Tier3Submit::Retry)) {
                let _ = ts_list.push((cmd.end_cons, ts), GFP_KERNEL);
            }
        }
        if let Ok(Tier3Submit::Submitted(ref f)) = res {
            if is_compute {
                t3.computes
                    .record(cmd.cseq, f.clone(), comp_covers_before, had_ts);
            } else {
                t3.renders
                    .record(cmd.rseq, f.clone(), render_covers_before, had_ts);
            }
        }
        res
    }

    #[inline(never)]
    pub(super) fn kick_tier3_deferred(&self) -> Result<Next> {
        use crate::v27_2_rt::Tier3Submit;
        let mut g = self.inner.lock();
        let Some(mut d) = g.backlog[0].pop_front() else {
            g.backlog[0].trim();
            return Ok(TIER3_EMPTY_BACKLOG_NEXT);
        };
        if g.destroyed || self.vm.is_faulted() || !self.fw.is_healthy() {
            let err = if g.destroyed {
                ENODEV
            } else if !self.fw.is_healthy() {
                self.fw.stopped_error()
            } else {
                EIO
            };
            drop(g);
            Self::resolve_tier3_deferred_many(d, &[], Some(err));
            return Ok(Next::Done);
        }
        if let Some(g_f) = d.gate.take() {
            if shim::fence_is_signaled(g_f.raw()) {
                if shim::fence_error(g_f.raw()) < 0 {
                    d.failed = true;
                }
            } else {
                d.gate = Some(g_f.clone());
                g.backlog[0].put_back(d);
                return Ok(Next::Wait(g_f));
            }
        }
        if d.failed {
            drop(g);
            Self::resolve_tier3_deferred_many(d, &[], Some(ECANCELED));
            return Ok(Next::Done);
        }
        let d_no_query = deferred_no_query_access(d.no_query_access, &d.cmds[d.next..]);
        let (ext_waits, ext_fences) = match self.fw.tier3_source_gen().and_then(|gen| {
            let has_render = Self::tier3_has_render_cmd(&d.cmds[d.next..]);
            if has_render && self.fw.tier3_render_waits_on_cpu() {
                return None;
            }
            Self::try_adopt_tier3_waits(
                &d.waits,
                &d.inputs,
                self.vm.id,
                gen,
                d_no_query,
                !has_render,
            )
        }) {
            Some((hw, fences))
                if (hw.is_empty() || Self::tier3_has_gpu_cmd(&d.cmds[d.next..]))
                    && g.foreign_ts_writers.can_record_fences(&fences) =>
            {
                g.foreign_ts_writers.record_fences(&fences);
                (hw, fences)
            }
            _ => {
                if let Some(w) = d.pending_wait() {
                    g.backlog[0].put_back(d);
                    return Ok(Next::Wait(w));
                }
                if d.failed {
                    drop(g);
                    Self::resolve_tier3_deferred_many(d, &[], Some(ECANCELED));
                    return Ok(Next::Done);
                }
                (
                    crate::v27_2_rt::Tier3HwWaits::new(0),
                    [const { None }; crate::v27_2_rt::TIER3_MAX_EXT_BARRIERS],
                )
            }
        };
        if d.next < d.cmds.len() {
            self.fw.poke_clpc();
            self.vm.mark_binding_published();
        }
        let mut pending_db = 0u8;
        let mut ext_applied_mask = 0u8;
        let mut last_fence: Option<Fence> = None;
        let mut clpc_submitted = 0u32;
        while d.next < d.cmds.len() {
            match self.submit_tier3_cmd(
                &mut g,
                &d.cmds[d.next],
                &mut d.ts_writes,
                &mut pending_db,
                &ext_waits,
                &ext_fences,
                &mut ext_applied_mask,
                d_no_query,
            ) {
                Ok(Tier3Submit::Submitted(f)) => {
                    last_fence = Some(f);
                    clpc_submitted = clpc_submitted.saturating_add(1);
                    d.next += 1;
                }
                Ok(Tier3Submit::Wait(wf)) => {
                    if clpc_submitted > 1 {
                        self.fw.note_clpc_submissions(clpc_submitted - 1);
                    }
                    let _ = self.fw.ring_tier3_doorbells(pending_db);
                    if pending_db != 0 {
                        self.fw.arm_progress_watchdog();
                    }
                    d.gate = Some(wf.clone());
                    g.backlog[0].put_back(d);
                    return Ok(Next::Wait(wf));
                }
                Ok(Tier3Submit::Retry | Tier3Submit::ExpandRenderScratch) => {
                    if clpc_submitted > 1 {
                        self.fw.note_clpc_submissions(clpc_submitted - 1);
                    }
                    let _ = self.fw.ring_tier3_doorbells(pending_db);
                    if pending_db != 0 {
                        self.fw.arm_progress_watchdog();
                    }
                    g.backlog[0].put_back(d);
                    return Ok(Next::Retry);
                }
                Err(e) => {
                    if clpc_submitted > 1 {
                        self.fw.note_clpc_submissions(clpc_submitted - 1);
                    }
                    let _ = self.fw.ring_tier3_doorbells(pending_db);
                    if pending_db != 0 {
                        self.fw.arm_progress_watchdog();
                    }
                    drop(g);
                    Self::resolve_tier3_deferred_many(d, &[], Some(e));
                    return Ok(Next::Done);
                }
            }
        }
        if clpc_submitted > 1 {
            self.fw.note_clpc_submissions(clpc_submitted - 1);
        }
        let db_res = self.fw.ring_tier3_doorbells(pending_db);
        if pending_db != 0 {
            self.fw.arm_progress_watchdog();
        }
        let (active, n) = Self::tier3_collect_out_fences(&g, last_fence, &ext_fences);
        drop(g);
        Self::resolve_tier3_deferred_many(d, &active[..n], db_res.err());
        Ok(Next::Done)
    }

    #[inline(never)]
    #[allow(clippy::too_many_arguments)]
    pub(super) fn defer_tier3_kick(
        &self,
        g: &mut QueueInner,
        cmds: &[DecodedCmd],
        start_idx: usize,
        gate: Option<Fence>,
        mut waits: KVec<Fence>,
        inputs: KVec<Fence>,
        prepared_ts: &mut KVec<(u32, KBox<TsDropNode>)>,
        kick_no_query_access: bool,
        out: &mut OutFenceLease<'_>,
    ) -> Result<Fence> {
        let out_fence = out.fence.take().ok_or(ENOMEM)?;
        g.backlog[0].reserve()?;
        for f in inputs {
            waits.push(f, GFP_KERNEL)?;
        }
        let mut rem_cmds: KVVec<DecodedCmd> =
            KVVec::with_capacity(cmds.len().saturating_sub(start_idx), GFP_KERNEL)?;
        for cmd in cmds.iter().skip(start_idx) {
            DecodedCmd::push_into_capacity(&mut rem_cmds, cmd)?;
        }
        let ts_writes = core::mem::take(prepared_ts);
        let was_idle = g.backlog[0].is_empty();
        let deferred_fence = out_fence.defer();
        let units = deferred_budget_units(rem_cmds.len(), waits.len(), 0);
        let d = Deferred {
            waits,
            inputs: KVec::new(),
            gate,
            gate_fails: false,
            failed: false,
            no_query_access: kick_no_query_access,
            cmds: rem_cmds,
            next: 0,
            out: Some(deferred_fence.clone()),
            replay: KVec::new(),
            parked_at: 0,
            lane: 0,
            seq: 0,
            after: None,
            nowait_retries: 0,
            ts_writes,
            parts: None,
            shared_waits: false,
            _charge: self.budget.charge(units),
        };
        let _ = g.backlog[0].push_back(d);
        if was_idle {
            if let Some(w) = g.worker.as_ref() {
                w.kick();
            }
        }
        Ok(deferred_fence)
    }

    /// Tier 3 (G13/G14 firmware 27.2): async submission through `Tier3Runtime`'s IRQ-retired
    /// `StampSlot`s with non-blocking deferral onto `Queue`'s existing `Backlog` on waits,
    /// cross-engine transitions, VM handovers, or pool backpressure.
    #[inline(never)]
    #[allow(clippy::too_many_arguments)]
    pub(super) fn kick_tier3(
        &self, ring_prod: Option<u32>, pkt_buf: &mut [u8], scratch: Option<&mut KickScratch>,
        kick_no_query_access: bool, waits: KVec<Fence>, inputs: KVec<Fence>,
        prepared_ts: &mut KVec<(u32, KBox<TsDropNode>)>, outputs: &mut KickOutputs,
        out: &mut OutFenceLease<'_>,
    ) -> Result<Next> {
        use crate::v27_2_rt::Tier3Submit;
        let _gate = match self.fw.enter_kick_gate() {
            Ok(g) => g,
            Err(e) => {
                if ring_prod.is_some() {
                    return self.kick_failed(e, false, outputs, out).map(|()| Next::Done);
                }
                self.cancel_backlog(e);
                return Ok(TIER3_EMPTY_BACKLOG_NEXT);
            }
        };

        let Some(prod_bytes) = ring_prod else {
            return self.kick_tier3_deferred();
        };

        let mut g = self.inner.lock();
        if g.destroyed || self.vm.is_faulted() {
            drop(g);
            return self.kick_failed(EIO, false, outputs, out).map(|()| Next::Done);
        }
        if !self.fw.is_healthy() {
            let err = self.fw.stopped_error();
            drop(g);
            return self.kick_failed(err, false, outputs, out).map(|()| Next::Done);
        }
        let Some(scratch) = scratch else {
            drop(g);
            return self.kick_failed(EINVAL, false, outputs, out).map(|()| Next::Done);
        };
        let mut cmds_fallback: Option<KVVec<DecodedCmd>> = None;
        let mut tmp_cons = g.cons_bytes;
        let mut renders = g.ring_renders;
        let mut computes = g.ring_computes;
        if scratch.decoded.matches(tmp_cons, prod_bytes) {
            for cmd in scratch.decoded.cmds.iter_mut() {
                ring::number(cmd, &mut renders, &mut computes);
            }
            tmp_cons = prod_bytes;
        } else {
            // SAFETY: the ring BO's vmap covers `self.ring_bytes` bytes of the pinned shmem BO and
            // `self.pending_kick` serializes all `KICK` ioctls (only `KICK` advances `cons_bytes`).
            let ring_view =
                unsafe { ring::RingView::from_raw(g.ring_vmap_ptr, self.ring_bytes as usize) };
            let ring_mask = self.ring_bytes - 1;
            let render_limits = ring::RenderLimits::of(self.spec);
            let mut cmds = core::mem::take(&mut g.cmds_scratch);
            cmds.clear();
            let decode_res: Result = (|| {
                while let Some(is_nop) = ring::read_next_into(
                    ring_view, ring_mask, &mut tmp_cons, prod_bytes, pkt_buf, &render_limits, None,
                    &mut scratch.cmd,
                )? {
                    if !is_nop {
                        // As in `KeepPlan::keep`: more than the first scan let through.
                        if cmds.len() >= BUDGET_COMMANDS { return Err(EINVAL); }
                        ring::number(&mut scratch.cmd, &mut renders, &mut computes);
                        DecodedCmd::push_growing(&mut cmds, &scratch.cmd)?;
                    }
                }
                Ok(())
            })();
            if let Err(e) = decode_res {
                cmds.clear();
                g.cmds_scratch = cmds;
                drop(g);
                return self.kick_failed(e, false, outputs, out).map(|()| Next::Done);
            }
            cmds_fallback = Some(cmds);
        }
        let cmds: &[DecodedCmd] = match cmds_fallback.as_ref() {
            Some(v) => v.as_slice(),
            None => scratch.decoded.cmds.as_slice(),
        };

        let mut defer_from: Option<(usize, Option<Fence>)> = None;
        let mut any_submitted = false;
        let mut last_fence: Option<Fence> = None;
        let mut exec_res: Result = Ok(());
        let mut pending_db = 0u8;

        let mut ext_waits = crate::v27_2_rt::Tier3HwWaits::new(0);
        let mut ext_fences: [Option<Fence>; crate::v27_2_rt::TIER3_MAX_EXT_BARRIERS] =
            [const { None }; crate::v27_2_rt::TIER3_MAX_EXT_BARRIERS];
        let mut ext_applied_mask = 0u8;
        let k_no_query = deferred_no_query_access(kick_no_query_access, &cmds);
        let mut must_defer = !g.backlog[0].is_empty();
        if !must_defer && (!waits.is_empty() || !inputs.is_empty()) {
            match self.fw.tier3_source_gen().and_then(|gen| {
                let has_render = Self::tier3_has_render_cmd(&cmds);
                if has_render && self.fw.tier3_render_waits_on_cpu() {
                    return None;
                }
                Self::try_adopt_tier3_waits(
                    &waits,
                    &inputs,
                    self.vm.id,
                    gen,
                    k_no_query,
                    !has_render,
                )
            }) {
                Some((hw, fences))
                    if (hw.is_empty() || Self::tier3_has_gpu_cmd(&cmds))
                        && g.foreign_ts_writers.can_record_fences(&fences) =>
                {
                    g.foreign_ts_writers.record_fences(&fences);
                    ext_waits = hw;
                    ext_fences = fences;
                }
                _ => must_defer = true,
            }
        }
        if must_defer {
            defer_from = Some((0, None));
        } else {
            let new_renders = cmds
                .iter()
                .filter(|c| u32::from(c.pkt_type) == uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER)
                .count();
            let new_computes = cmds
                .iter()
                .filter(|c| {
                    u32::from(c.pkt_type) == uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE
                })
                .count();
            let existing_renders = g
                .tier3
                .as_deref()
                .map_or(0, |t3| t3.renders.count_uncovered(true));
            let existing_computes = g
                .tier3
                .as_deref()
                .map_or(0, |t3| t3.computes.count_uncovered(true));
            let total_renders = existing_renders + new_renders;
            let total_computes = existing_computes + new_computes;
            let need_out_fence = total_renders > 1
                || (total_renders > 0 && total_computes > 0)
                || existing_computes > 1
                || !ext_waits.is_empty();
            if need_out_fence && out.fence.is_none() {
                out.fence = shim::OutFence::new();
                if out.fence.is_none() {
                    if let Some(mut fb) = cmds_fallback {
                        fb.clear();
                        g.cmds_scratch = fb;
                    }
                    drop(g);
                    return self.kick_failed(ENOMEM, false, outputs, out).map(|()| Next::Done);
                }
            }
            if !cmds.is_empty() {
                self.fw.poke_clpc();
                self.vm.mark_binding_published();
                let mut clpc_submitted = 0u32;
                for (ci, cmd) in cmds.iter().enumerate() {
                    match self.submit_tier3_cmd(
                        &mut g,
                        cmd,
                        prepared_ts,
                        &mut pending_db,
                        &ext_waits,
                        &ext_fences,
                        &mut ext_applied_mask,
                        kick_no_query_access,
                    ) {
                        Ok(Tier3Submit::Submitted(f)) => {
                            any_submitted = true;
                            clpc_submitted = clpc_submitted.saturating_add(1);
                            last_fence = Some(f);
                        }
                        Ok(Tier3Submit::Wait(wf)) => {
                            defer_from = Some((ci, Some(wf)));
                            break;
                        }
                        Ok(Tier3Submit::Retry | Tier3Submit::ExpandRenderScratch) => {
                            defer_from = Some((ci, None));
                            break;
                        }
                        Err(e) => {
                            exec_res = Err(e);
                            break;
                        }
                    }
                }
                if clpc_submitted > 1 {
                    self.fw.note_clpc_submissions(clpc_submitted - 1);
                }
                if let Err(e) = self.fw.ring_tier3_doorbells(pending_db) {
                    if exec_res.is_ok() {
                        exec_res = Err(e);
                    }
                }
                if pending_db != 0 {
                    self.fw.arm_progress_watchdog();
                }
            }
        }

        if let Err(e) = exec_res {
            if any_submitted {
                g.ring_renders = renders;
                g.ring_computes = computes;
                g.advance_cons(tmp_cons);
            }
            if let Some(mut fb) = cmds_fallback {
                fb.clear();
                g.cmds_scratch = fb;
            }
            drop(g);
            return self.kick_failed(e, any_submitted, outputs, out).map(|()| Next::Done);
        }

        if let Some((start_idx, gate)) = defer_from {
            let defer_res = self.defer_tier3_kick(
                &mut g,
                &cmds,
                start_idx,
                gate,
                waits,
                inputs,
                prepared_ts,
                kick_no_query_access,
                out,
            );
            if defer_res.is_ok() || any_submitted {
                g.ring_renders = renders;
                g.ring_computes = computes;
                g.advance_cons(tmp_cons);
            }
            if let Some(mut fb) = cmds_fallback {
                fb.clear();
                g.cmds_scratch = fb;
            }
            drop(g);
            return self.kept_outputs(defer_res, any_submitted, outputs, out);
        }

        g.ring_renders = renders;
        g.ring_computes = computes;
        g.advance_cons(tmp_cons);

        let (mut active, n) = Self::tier3_collect_out_fences(&g, last_fence, &ext_fences);
        if let Some(mut fb) = cmds_fallback {
            fb.clear();
            g.cmds_scratch = fb;
        }
        drop(g);
        let fence = match n {
            0 => shim::fence_stub(),
            1 => active[0].take().unwrap_or_else(shim::fence_stub),
            _ => {
                let Some(of) = out.fence.take() else {
                    return self.kick_failed(EIO, any_submitted, outputs, out).map(|()| Next::Done);
                };
                let mut leaves = [core::ptr::null_mut(); OUT_LEAVES];
                for (dst, f) in leaves[..n].iter_mut().zip(active[..n].iter()) {
                    *dst = f.as_ref().map_or(core::ptr::null_mut(), |f| f.raw());
                }
                of.arm(&leaves[..n], None)
            }
        };
        outputs.attach(fence, Some(&self.progress_timeline), false, false, None)?;
        Ok(Next::Done)
    }
}
