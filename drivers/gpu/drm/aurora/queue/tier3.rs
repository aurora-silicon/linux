// SPDX-License-Identifier: GPL-2.0-only

//! Tier 3 (G13/G14 v27.2) command submission and deferred backlog.

use super::*;

impl Queue {
    #[inline(never)]
    pub(crate) fn tier3_merge_out_fences(
        own: &[&Option<Fence>],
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
        for slot in own {
            if let Some(f) = slot.as_ref() {
                push_dedup(f, false);
            }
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
        Self::tier3_merge_out_fences(
            &[&g.tier3_render_fence, &g.tier3_comp_fence],
            ext_fences,
            last_fence,
        )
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

    pub(super) fn tier3_compute_waits_prior_render(cmd: &DecodedCmd) -> bool {
        u32::from(cmd.pkt_type) == uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE
            && cmd.compute.prior_render != 0
    }

    pub(super) fn tier3_render_waits_prior_compute(cmd: &DecodedCmd) -> bool {
        u32::from(cmd.pkt_type) == uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER
            && (cmd.render.ta_prior_compute != 0 || cmd.render.frag_prior_compute != 0)
    }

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
    pub(super) fn submit_tier3_cmd(
        &self,
        g: &mut QueueInner,
        cmd: &DecodedCmd,
        ts_list: &mut KVec<(u32, KBox<TsDropNode>)>,
        pending_db: &mut u16,
        ext_waits: &crate::v27_2_rt::Tier3HwWaits,
        ext_applied_mask: &mut u128,
        no_query_access: bool,
    ) -> Result<crate::v27_2_rt::Tier3Submit> {
        use crate::v27_2_rt::Tier3Submit;
        let pkt = u32::from(cmd.pkt_type);
        let is_compute = pkt == uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE;
        let is_render = pkt == uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER;
        if !is_compute && !is_render {
            return Ok(Tier3Submit::Submitted(shim::fence_stub()));
        }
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
        let res = if is_compute {
            if let Some(wf) = tier3_compute_ts_barrier(
                cmd.compute.compute_flags,
                cmd.compute.prior_render,
                cmd.compute.prior_compute,
                &mut g.tier3_render_ts_fence,
                &mut g.tier3_comp_ts_fence,
                &mut g.foreign_ts_writers,
            ) {
                if let Some(ts) = ts_node {
                    let _ = ts_list.push((cmd.end_cons, ts), GFP_KERNEL);
                }
                return Ok(Tier3Submit::Wait(wf));
            }
            let mut sticky_qi = g
                .tier3_comp_fence
                .as_ref()
                .filter(|f| !shim::fence_is_signaled(f.raw()))
                .and(g.tier3_comp_qi);
            let ewma_us = self
                .tier3_compute_owner
                .as_ref()
                .map_or(0, |owner| owner.ewma_us());
            let target_group =
                crate::v27_2_rt::tier3_effective_compute_group(self.policy.prio, ewma_us);
            if let Some(old_qi) = sticky_qi {
                if crate::v27_2_rt::COMP_GROUP_OF[old_qi] != target_group {
                    if let Some(f) = g.tier3_comp_fence.as_ref() {
                        if let Some(ts) = ts_node {
                            let _ = ts_list.push((cmd.end_cons, ts), GFP_KERNEL);
                        }
                        return Ok(Tier3Submit::Wait(f.clone()));
                    }
                }
            }
            let already_covered = sticky_qi.is_some_and(|qi| {
                (*ext_applied_mask & (1u128 << crate::v27_2_rt::COMP_EVENT_SLOTS[qi])) != 0
            });
            let mut comp_waits = if !already_covered && !ext_waits.is_empty() {
                *ext_waits
            } else {
                crate::v27_2_rt::Tier3HwWaits::new(gen)
            };
            let cmd_no_query = (cmd.compute.compute_flags
                & uapi::drm_aurora_compute_flags_DRM_AURORA_COMPUTE_NO_QUERY_ACCESS)
                != 0;
            if Self::tier3_compute_waits_prior_render(cmd) {
                if let Some(f) = g
                    .tier3_render_fence
                    .as_ref()
                    .filter(|f| !shim::fence_is_signaled(f.raw()))
                {
                    if gen == 0 || !comp_waits.adopt_fence(f, self.vm.id, cmd_no_query, true) {
                        if let Some(ts) = ts_node {
                            let _ = ts_list.push((cmd.end_cons, ts), GFP_KERNEL);
                        }
                        return Ok(Tier3Submit::Wait(f.clone()));
                    }
                }
            }
            let r = self.fw.submit_tier3_compute(
                self.id,
                &mut sticky_qi,
                self.policy.prio,
                self.tier3_compute_owner.as_ref(),
                &self.vm,
                self.usc_exec_base,
                cmd,
                &mut ts_node,
                pending_db,
                &comp_waits,
            );
            if matches!(r, Ok(Tier3Submit::Submitted(_))) {
                g.tier3_comp_qi = sticky_qi;
                if let Some(qi) = sticky_qi {
                    *ext_applied_mask |= 1u128 << crate::v27_2_rt::COMP_EVENT_SLOTS[qi];
                }
            }
            r
        } else {
            let render_group = crate::v27_2_rt::tier3_render_group(self.policy.prio);
            let ta_qi = crate::v27_2_rt::tier3_ta_idx_for_group(render_group);
            let ta_bit = 1u128 << crate::v27_2_rt::TA_EVENT_SLOTS[ta_qi];
            let mut ta_waits = if (*ext_applied_mask & ta_bit) == 0 && !ext_waits.is_empty() {
                *ext_waits
            } else {
                crate::v27_2_rt::Tier3HwWaits::new(gen)
            };
            let mut fs_waits = crate::v27_2_rt::Tier3HwWaits::new(gen);
            /* On Tier 3 firmware 27.2, firmware publishes fs_queue.fw_stamp before
             * fragment post-processing teardown completes, so an opcode-4 TA wait
             * on FS_EVENT_SLOT can let a subsequent vertex stage read stale
             * fragment SSBO writes. Keep cursor-gated CPU waiting
             * (fw_stamp + retired_cursor) for ta_prior_render != 0. */
            if Self::tier3_render_waits_prior_render(cmd) {
                if let Some(f) = g
                    .tier3_render_fence
                    .as_ref()
                    .filter(|f| !shim::fence_is_signaled(f.raw()))
                {
                    if let Some(ts) = ts_node {
                        let _ = ts_list.push((cmd.end_cons, ts), GFP_KERNEL);
                    }
                    return Ok(Tier3Submit::Wait(f.clone()));
                }
            }
            if Self::tier3_render_waits_prior_compute(cmd) {
                if let Some(f) = g
                    .tier3_comp_fence
                    .as_ref()
                    .filter(|f| !shim::fence_is_signaled(f.raw()))
                {
                    let target = if cmd.render.ta_prior_compute != 0 {
                        &mut ta_waits
                    } else {
                        &mut fs_waits
                    };
                    if gen == 0
                        || self.fw.tier3_render_waits_on_cpu()
                        || !target.adopt_fence(f, self.vm.id, no_query_access, false)
                    {
                        if let Some(ts) = ts_node {
                            let _ = ts_list.push((cmd.end_cons, ts), GFP_KERNEL);
                        }
                        return Ok(Tier3Submit::Wait(f.clone()));
                    }
                }
            }
            let mut allow_expand = true;
            let r = loop {
                let r = self.fw.submit_tier3_render(
                    self.policy.prio,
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
                g.tier3_comp_fence = Some(f.clone());
                if had_ts {
                    g.tier3_comp_ts_fence = Some(f.clone());
                }
            } else {
                g.tier3_render_fence = Some(f.clone());
                if had_ts {
                    g.tier3_render_ts_fence = Some(f.clone());
                }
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
        let mut pending_db = 0u16;
        let mut ext_applied_mask = 0u128;
        let mut last_fence: Option<Fence> = None;
        let mut clpc_submitted = 0u32;
        while d.next < d.cmds.len() {
            match self.submit_tier3_cmd(
                &mut g,
                &d.cmds[d.next],
                &mut d.ts_writes,
                &mut pending_db,
                &ext_waits,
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
        let mut pending_db = 0u16;

        let mut ext_waits = crate::v27_2_rt::Tier3HwWaits::new(0);
        let mut ext_fences: [Option<Fence>; crate::v27_2_rt::TIER3_MAX_EXT_BARRIERS] =
            [const { None }; crate::v27_2_rt::TIER3_MAX_EXT_BARRIERS];
        let mut ext_applied_mask = 0u128;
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
            let has_render = Self::tier3_has_render_cmd(&cmds)
                || g.tier3_render_fence
                    .as_ref()
                    .is_some_and(|f| !shim::fence_is_signaled(f.raw()));
            let has_compute = cmds.iter().any(|c| {
                u32::from(c.pkt_type) == uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE
            }) || g
                .tier3_comp_fence
                .as_ref()
                .is_some_and(|f| !shim::fence_is_signaled(f.raw()));
            if ((has_render && has_compute) || !ext_waits.is_empty()) && out.fence.is_none() {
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
