// SPDX-License-Identifier: GPL-2.0-only

//! Firmware wait merging, input fence settling, timestamp barriers, and work-node claims.

use super::*;

pub(crate) fn fw_wait_merge(have: &mut [Option<FwSource>], src: FwSource) -> Option<(usize, bool)> {
    if let Some(i) = have.iter().position(|h| h.is_some_and(|h| h.qid == src.qid)) {
        let later = have[i].is_some_and(|h| src.ts > h.ts);
        if later { have[i] = Some(src); }
        return Some((i, later));
    }
    let i = have.iter().position(Option::is_none)?;
    have[i] = Some(src);
    Some((i, true))
}

pub(super) fn sksm_compute_watch(qid: u32, is_m5: bool, ctx: &Arc<SksmContext>) -> crate::fw::ProgressWatch {
    crate::fw::ProgressWatch {
        timeout_ms: 0, tiling_stamp_cpu: 0, unit: qid,
        sksm: Some(crate::fw::SksmWatch {
            render: false, ctx_va: ctx.scheduler_va(), kill_ctx: is_m5.then(|| ctx.clone()),
        }),
    }
}

pub(super) fn sksm_render_watch(graph: &SksmRenderGraph) -> crate::fw::ProgressWatch {
    crate::fw::ProgressWatch {
        timeout_ms: 0,
        tiling_stamp_cpu: if graph.is_m5 {
            graph.ta_support.cpu as usize + SKSM_SUPPORT_STAMP_OFF
        } else { 0 },
        unit: graph.fs_qid,
        sksm: Some(crate::fw::SksmWatch {
            render: true, ctx_va: graph.ctx.scheduler_va(), kill_ctx: None,
        }),
    }
}

pub(crate) struct FwWaits {
    pub(super) srcs: [Option<FwSource>; FW_WAITS],
    pub(super) fences: [Option<Fence>; FW_WAITS],
    pub(super) taken: [u8; 2],
    pub(super) generation: u64,
    pub(super) adopted: bool,
    pub(super) has_host_ts: bool,
}

impl FwWaits {
    pub(crate) fn new() -> Self {
        Self {
            srcs: [None; FW_WAITS], fences: [const { None }; FW_WAITS], taken: [0; 2],
            generation: 0, adopted: false, has_host_ts: false,
        }
    }
    pub(crate) fn has_host_ts(&self) -> bool { self.has_host_ts }
    pub(crate) fn first_host_ts_fence(&self) -> Option<Fence> {
        for (src, fence) in self.srcs.iter().zip(self.fences.iter()) {
            if let (Some(s), Some(f)) = (*src, fence.as_ref()) {
                if s.has_host_ts && !shim::fence_is_signaled(f.raw()) { return Some(f.clone()); }
            }
        }
        None
    }
    pub(crate) fn adopt(&mut self, f: &Fence, vm: u32, no_query_access: bool) -> bool {
        let mut leaves: [Option<Fence>; FW_WAITS] = [const { None }; FW_WAITS];
        let Some(n) = shim::fence_leaves(f, &mut leaves) else { return false; };
        let mut srcs = [None; FW_WAITS];
        for (src, leaf) in srcs.iter_mut().zip(leaves[..n].iter().flatten()) {
            // SAFETY: `leaf` holds a reference.
            match unsafe { fence::fw_source(leaf.raw()) } {
                Some(s) if s.vm == vm && (!s.has_host_ts || no_query_access) => *src = Some(s),
                _ => return false,
            }
        }
        let mut have = self.srcs;
        if srcs[..n].iter().flatten().any(|&s| fw_wait_merge(&mut have, s).is_none()) {
            return false;
        }
        for (src, leaf) in srcs[..n].iter().flatten().zip(leaves[..n].iter_mut()) {
            if let Some((i, true)) = fw_wait_merge(&mut self.srcs, *src) {
                self.fences[i] = leaf.take();
                self.adopted = true;
            }
        }
        self.has_host_ts = self.srcs.iter().flatten().any(|s| s.has_host_ts);
        true
    }
    pub(crate) fn settled(&mut self, compute: bool, channel: usize, rgen: u64) -> bool {
        if !self.adopted { return true; }
        if self.generation != rgen { self.generation = rgen; self.taken = [0; 2]; }
        if self.taken[usize::from(!compute)] & (1 << channel) != 0 {
            if self.has_host_ts {
                let mut any_host_ts = false;
                for (src, f) in self.srcs.iter_mut().zip(self.fences.iter_mut()) {
                    let (Some(s), Some(fence)) = (*src, f.as_ref()) else { continue; };
                    if shim::fence_is_signaled(fence.raw()) {
                        if shim::fence_error(fence.raw()) < 0 {
                            any_host_ts |= s.has_host_ts;
                        } else {
                            *src = None;
                            *f = None;
                        }
                    } else { any_host_ts |= s.has_host_ts; }
                }
                self.has_host_ts = any_host_ts;
            }
            return true;
        }
        let mut settled = true;
        let mut any_host_ts = false;
        for (src, f) in self.srcs.iter_mut().zip(self.fences.iter_mut()) {
            let (Some(s), Some(fence)) = (*src, f.as_ref()) else { continue; };
            let signalled = shim::fence_is_signaled(fence.raw());
            if signalled && shim::fence_error(fence.raw()) < 0 {
                any_host_ts |= s.has_host_ts;
                settled = false;
                continue;
            }
            match fw_settle(signalled, s.gen, rgen) {
                FwSettle::Drop => {
                    *src = None;
                    *f = None;
                }
                FwSettle::Firmware => { any_host_ts |= s.has_host_ts; }
                FwSettle::Host => { any_host_ts |= s.has_host_ts; settled = false; }
            }
        }
        self.has_host_ts = any_host_ts;
        settled
    }
    pub(crate) fn peek_classic_sources(
        &self, compute: bool, channel: usize, own_qid: Option<u32>,
        out: &mut [Option<(FwSource, Fence)>; 2],
    ) -> usize {
        if !self.adopted { return 0; }
        if self.taken[usize::from(!compute)] & (1 << channel) != 0 { return 0; }
        let mut n = 0;
        for (src, f) in self.srcs.iter().zip(self.fences.iter()) {
            let (Some(s), Some(fence)) = (*src, f.as_ref()) else { continue; };
            if compute && own_qid.is_some_and(|q| !s.render && s.qid == q) { continue; }
            if n >= out.len() { break; }
            out[n] = Some((s, fence.clone()));
            n += 1;
        }
        n
    }
    pub(crate) fn is_taken(&self, compute: bool, channel: usize, rgen: u64) -> bool {
        self.adopted
            && self.generation == rgen
            && self.taken[usize::from(!compute)] & (1 << channel) != 0
    }
    pub(crate) fn mark_classic_taken(&mut self, compute: bool, channel: usize) {
        if self.adopted {
            self.taken[usize::from(!compute)] |= 1 << channel;
        }
    }
    pub(crate) fn take(
        &mut self, compute: bool, channel: usize, deps: &mut [(u32, u64, u64)],
    ) -> usize { self.take_for_qid(compute, channel, None, deps) }
    pub(crate) fn take_for_qid(
        &mut self, compute: bool, channel: usize, own_qid: Option<u32>,
        deps: &mut [(u32, u64, u64)],
    ) -> usize {
        if !self.adopted { return 0; }
        let taken = &mut self.taken[usize::from(!compute)];
        let bit = 1 << channel;
        if *taken & bit != 0 { return 0; }
        *taken |= bit;
        let mut n = 0;
        for s in self.srcs.iter().flatten() {
            if compute && own_qid.is_some_and(|q| !s.render && s.qid == q) { continue; }
            let Some(dep) = deps.get_mut(n) else { break; };
            let class = if !compute && s.render { DEP_TILING_BARRIER } else { DEP_COMPLETION };
            *dep = (s.qid, s.ts, class);
            n += 1;
        }
        n
    }
    pub(crate) fn has_pending(&self) -> bool {
        self.adopted && self.srcs.iter().any(Option::is_some)
    }
    pub(crate) fn live_foreign_count(&self, own_qid: Option<u32>) -> usize {
        if !self.adopted { return 0; }
        self.srcs.iter().flatten().filter(|s| own_qid.is_none_or(|q| s.render || s.qid != q))
            .count()
    }
    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn live_count(&self) -> usize { self.live_foreign_count(None) }
    pub(crate) fn first_unsignalled(&self) -> Option<Fence> {
        if !self.adopted { return None; }
        self.fences.iter().flatten().find(|f| !shim::fence_is_signaled(f.raw())).cloned()
    }
    pub(crate) fn first_foreign_fence(&self, own_qid: Option<u32>) -> Option<Fence> {
        if !self.adopted { return None; }
        self.srcs.iter().zip(self.fences.iter()).find_map(|(src, f)| {
                let s = (*src)?;
                if own_qid.is_none_or(|q| s.render || s.qid != q) { f.clone() } else { None }
            })
    }
    pub(crate) fn own_fence(&self, own_qid: u32) -> Option<Fence> {
        if !self.adopted { return None; }
        self.srcs.iter().zip(self.fences.iter()).find_map(|(src, f)| {
                let s = (*src)?;
                (!s.render && s.qid == own_qid).then(|| f.clone()).flatten()
            })
    }
    pub(crate) fn untaken(&self) -> bool {
        self.adopted && self.taken == [0; 2] && self.fences.iter().any(Option::is_some)
    }
    pub(super) fn primary_pending(&self, rgen: u64) -> bool {
        self.adopted && (self.generation != rgen || self.taken[0] & 1 == 0)
            && self.srcs.iter().any(Option::is_some)
    }
    pub(super) fn drain_into(&mut self, waits: &mut KVec<Fence>) -> Result {
        if !self.adopted { return Ok(()); }
        let count = self.fences.iter().flatten().count();
        waits.reserve(count, GFP_KERNEL)?;
        for f in self.fences.iter_mut() {
            if let Some(f) = f.take() { let _ = waits.push_within_capacity(f); }
        }
        self.clear();
        Ok(())
    }
    pub(super) fn clear(&mut self) {
        self.srcs = [None; FW_WAITS];
        self.fences = [const { None }; FW_WAITS];
        self.taken = [0; 2];
        self.adopted = false;
        self.has_host_ts = false;
    }
}

pub(crate) const FOREIGN_TS_MAX: usize = 3;

pub(crate) struct ForeignTsWriters {
    pub(super) fences: [Option<Fence>; FOREIGN_TS_MAX],
}

impl ForeignTsWriters {
    pub(crate) const fn new() -> Self {
        Self { fences: [const { None }; FOREIGN_TS_MAX] }
    }
    pub(super) fn prune(&mut self) {
        for slot in self.fences.iter_mut() {
            if slot.as_ref().is_some_and(|f| shim::fence_is_signaled(f.raw())) {
                *slot = None;
            }
        }
    }
    pub(crate) fn can_record(&mut self, fw_waits: &FwWaits) -> bool {
        self.prune();
        if !fw_waits.has_host_ts() { return true; }
        let mut ctxs = [0u64; FOREIGN_TS_MAX];
        let mut n = 0usize;
        for f in self.fences.iter().flatten() {
            let (ctx, _) = shim::fence_context_seqno(f.raw());
            ctxs[n] = ctx;
            n += 1;
        }
        for (src, fence) in fw_waits.srcs.iter().zip(fw_waits.fences.iter()) {
            let (Some(s), Some(f)) = (*src, fence.as_ref()) else { continue; };
            if !s.has_host_ts || shim::fence_is_signaled(f.raw()) { continue; }
            let (ctx, _) = shim::fence_context_seqno(f.raw());
            if ctxs[..n].contains(&ctx) { continue; }
            if n >= FOREIGN_TS_MAX { return false; }
            ctxs[n] = ctx;
            n += 1;
        }
        true
    }
    pub(super) fn insert(&mut self, f: &Fence) {
        if shim::fence_is_signaled(f.raw()) { return; }
        let (ctx, seqno) = shim::fence_context_seqno(f.raw());
        let mut empty: Option<usize> = None;
        for (idx, slot) in self.fences.iter_mut().enumerate() {
            match slot {
                Some(existing) => {
                    let (ectx, eseq) = shim::fence_context_seqno(existing.raw());
                    if ectx == ctx {
                        if (seqno.wrapping_sub(eseq) as i64) > 0 {
                            *existing = f.clone();
                        }
                        return;
                    }
                }
                None if empty.is_none() => empty = Some(idx),
                None => {}
            }
        }
        if let Some(idx) = empty { self.fences[idx] = Some(f.clone()); }
    }
    pub(crate) fn record(&mut self, fw_waits: &FwWaits) {
        if !fw_waits.has_host_ts() { return; }
        self.prune();
        for (src, fence) in fw_waits.srcs.iter().zip(fw_waits.fences.iter()) {
            if let (Some(s), Some(f)) = (*src, fence.as_ref()) {
                if s.has_host_ts { self.insert(f); }
            }
        }
    }
    pub(crate) fn can_record_fences(&mut self, fences: &[Option<Fence>]) -> bool {
        self.prune();
        let mut ctxs = [0u64; FOREIGN_TS_MAX];
        let mut n = 0usize;
        for f in self.fences.iter().flatten() {
            let (ctx, _) = shim::fence_context_seqno(f.raw());
            ctxs[n] = ctx;
            n += 1;
        }
        for f in fences.iter().flatten() {
            // SAFETY: `f` is a live `Fence` held in `fences`.
            if !unsafe { fence::fw_source(f.raw()) }.is_some_and(|s| s.has_host_ts)
                || shim::fence_is_signaled(f.raw())
            {
                continue;
            }
            let (ctx, _) = shim::fence_context_seqno(f.raw());
            if ctxs[..n].contains(&ctx) { continue; }
            if n >= FOREIGN_TS_MAX { return false; }
            ctxs[n] = ctx;
            n += 1;
        }
        true
    }
    pub(crate) fn record_fences(&mut self, fences: &[Option<Fence>]) {
        self.prune();
        for f in fences.iter().flatten() {
            // SAFETY: `f` is a live `Fence` held in `fences`.
            if unsafe { fence::fw_source(f.raw()) }.is_some_and(|s| s.has_host_ts) {
                self.insert(f);
            }
        }
    }
    pub(crate) fn first_pending(&mut self) -> Option<Fence> {
        self.prune();
        self.fences.iter().flatten().next().cloned()
    }
    pub(crate) fn snapshot_pending(&mut self) -> [Option<Fence>; FOREIGN_TS_MAX] {
        self.prune();
        core::array::from_fn(|i| self.fences[i].clone())
    }
}

pub(crate) fn deferred_no_query_access(kick_no_query_access: bool, cmds: &[DecodedCmd]) -> bool {
    kick_no_query_access && cmds.iter().all(|c| {
            u32::from(c.pkt_type) != uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE
                || (c.compute.compute_flags
                    & uapi::drm_aurora_compute_flags_DRM_AURORA_COMPUTE_NO_QUERY_ACCESS) != 0
        })
}

pub(crate) fn publication_waits(
    f: &Fence, vm: u32, no_query_access: bool, out: &mut KVec<Fence>,
    flags: kernel::alloc::Flags,
) -> Result<bool> {
    let mut leaves: [Option<Fence>; FW_WAITS] = [const { None }; FW_WAITS];
    let Some(n) = shim::fence_leaves(f, &mut leaves) else { return Ok(false); };
    let mut published: [Option<Fence>; FW_WAITS] = [const { None }; FW_WAITS];
    for (p, leaf) in published.iter_mut().zip(leaves[..n].iter().flatten()) {
        // SAFETY: `leaf` holds a reference.
        if unsafe { fence::fw_source(leaf.raw()) }
            .is_some_and(|s| s.vm == vm && (!s.has_host_ts || no_query_access)) {
            continue;
        }
        match shim::out_published(leaf, vm) { Some(r) => *p = Some(r), None => return Ok(false), }
    }
    if published.iter().all(Option::is_none) { return Ok(false); }
    let count = published.iter().flatten().count();
    out.reserve(count, flags)?;
    for p in published.into_iter().flatten() { let _ = out.push_within_capacity(p); }
    Ok(true)
}

#[cfg(CONFIG_KUNIT = "y")]
#[allow(clippy::too_many_arguments)]
pub(crate) fn settle_inputs(
    inputs: &mut KVec<Fence>, waits: &mut KVec<Fence>, failed: &mut bool, carries: bool,
    no_query_access: bool, fw_waits: &mut FwWaits, vm: u32, rgen: u64,
) {
    settle_inputs_max(
        inputs, waits, failed, if carries { FW_WAITS } else { 0 }, None, no_query_access, fw_waits,
        vm, rgen,
    );
}

pub(super) fn drop_signalled(fences: &mut KVec<Fence>, failed: &mut bool) {
    fences.retain(|f| {
        let signalled = shim::fence_is_signaled(f.raw());
        *failed |= signalled && shim::fence_error(f.raw()) < 0;
        !signalled
    });
}

/// Decides how to wait for `inputs`: for the publication of a kept producer, in firmware
/// (`fw_waits`), or on the host until they end (`waits`). The backlog worker runs this, and other
/// drivers can wait for that worker inside reclaim, so it must not reclaim. Without memory to
/// wait for a publication, it waits for the producer to end. `waits` must be empty, as the two
/// lists may change places.
#[allow(clippy::too_many_arguments)]
pub(crate) fn settle_inputs_max(
    inputs: &mut KVec<Fence>, waits: &mut KVec<Fence>, failed: &mut bool, max_waits: usize,
    own_qid: Option<u32>, no_query_access: bool, fw_waits: &mut FwWaits, vm: u32, rgen: u64,
) {
    drop_signalled(inputs, failed);
    if inputs.is_empty() { return; }
    if max_waits > 0 {
        let before = waits.len();
        for f in inputs.iter() {
            let _ = publication_waits(f, vm, no_query_access, waits, GFP_NOWAIT);
        }
        if waits.len() > before { return; }
        let mut taken = true;
        for f in inputs.iter() { taken &= fw_waits.adopt(f, vm, no_query_access); }
        if taken && fw_waits.settled(true, 0, rgen)
            && fw_waits.live_foreign_count(own_qid) <= max_waits {
            return;
        }
        fw_waits.clear();
    }
    core::mem::swap(inputs, waits);
}

pub(crate) const fn g17p_fw_wait_representable(
    live_foreign: usize, has_local_render_producer: bool,
) -> bool { live_foreign == 0 || (live_foreign == 1 && !has_local_render_producer) }
// A HAL200 restart entry can retain two producers. Compute may have a
// dependency on both render rings, leaving no slot for a third fence.
pub(super) fn paired_waits_fit(local: usize, foreign: usize, own: bool) -> bool {
    local + foreign + usize::from(own) <= 2
}

#[allow(clippy::too_many_arguments)]
pub(super) fn collect_non_m5_render_producers(
    comp_slot: &StampSlot,
    other_slot: Option<&StampSlot>,
    fw_waits: &FwWaits,
    rend_slot: &StampSlot,
    paired_hal200: bool,
    stamp_val: u64,
    producer: Option<Fence>,
    other_stamp: Option<u64>,
) -> ([Option<Fence>; 2], bool) {
    if let Some(p) = producer.as_ref() {
        comp_slot.note_firmware_consumer(p);
    }
    let other_fence = if paired_hal200 {
        if let (Some(slot), Some(stamp)) = (other_slot, other_stamp) {
            slot.pending_fence_and_note_consumer(stamp)
        } else {
            None
        }
    } else {
        None
    };
    let foreign = fw_waits.first_foreign_fence(None);
    let has_host_ts = rend_slot.finish_producers_and_ts_pending(
        stamp_val,
        &[producer.as_ref(), other_fence.as_ref(), foreign.as_ref()],
        None,
    );
    let mut saved = [producer, other_fence];
    if let Some(p) = foreign {
        if !saved.iter().flatten().any(|s| s.raw() == p.raw()) {
            if let Some(dst) = saved.iter_mut().find(|slot| slot.is_none()) {
                *dst = Some(p);
            }
        }
    }
    (saved, has_host_ts)
}

pub(crate) const fn prepare_on_worker(ready: bool, from_kick: bool) -> bool { !ready && from_kick }
pub(crate) fn g17p_render_power_waits(
    registered: Option<u8>, prio: u8, release_pending: bool,
) -> bool { registered != Some(prio) || release_pending }
pub(crate) fn first_unsignalled(fences: &[Option<Fence>]) -> Option<Fence> {
    fences.iter().flatten().find(|f| !shim::fence_is_signaled(f.raw())).cloned()
}

#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(crate) enum FwSettle {
    Drop,
    Firmware,
    Host,
}

pub(crate) const fn fw_settle(signalled: bool, src_gen: u64, rgen: u64) -> FwSettle {
    if signalled {
        FwSettle::Drop
    } else if src_gen == rgen { FwSettle::Firmware } else { FwSettle::Host }
}

pub(super) struct WnClaim<'a> {
    pub(super) vm: &'a Vm,
    pub(super) idx: usize,
    pub(super) word: u32,
}

impl WnClaim<'_> {
    pub(super) fn keep(self, slot: &StampSlot, stamp: u64, ctx_cpu: *mut u8, min_comp: u32) -> (u32, usize) {
        let wn_off = 0x4000 + self.idx * 0x100;
        // SAFETY: the context object is 48 KiB; `wn_off + 0x0c < 0x8000`.
        let comp = unsafe { ctx_cpu.add(wn_off + 0x0c) }.cast::<u32>();
        self.vm.lease_sksm_wn(
            self.idx,
            WnLease { slot: core::ptr::from_ref(slot), stamp, comp, min_comp, open: true },
        );
        let claimed = (self.word, self.idx);
        core::mem::forget(self);
        claimed
    }
}

impl Drop for WnClaim<'_> {
    fn drop(&mut self) { self.vm.release_sksm_wn(self.idx); }
}

pub(crate) const fn wn_split_before(
    len: usize, limit: usize, prev_outputs: bool, query_access: bool,
) -> bool { len > 0 && (len >= limit || prev_outputs || query_access) }
pub(crate) const fn wn_batch_limit(is_m5: bool) -> usize {
    let limit = sksm_render_slots(is_m5) / 8;
    if limit > 4 { limit } else { 4 }
}

pub(super) struct SharedWn<'a> {
    pub(super) open: Option<WnShare<'a>>,
    pub(super) limit: usize,
}

pub(super) struct WnShare<'a> {
    pub(super) vm: &'a Vm,
    pub(super) idx: usize,
    pub(super) word: u32,
    pub(super) rgen: u64,
    pub(super) ctx_va: u64,
    pub(super) len: usize,
    pub(super) kicks: u32,
    pub(super) outputs: bool,
}

impl Drop for WnShare<'_> {
    fn drop(&mut self) { self.vm.close_sksm_wn(self.idx); }
}

pub(super) enum WnTurn<'a> {
    Own(WnClaim<'a>),
    Shared(WnShare<'a>),
}

pub(super) const RENDER_WN_KICKS: u32 = 2;
pub(super) const COMPUTE_WN_KICKS: u32 = 1;

impl<'a> SharedWn<'a> {
    pub(super) fn new(is_m5: bool) -> Self {
        Self { open: None, limit: wn_batch_limit(is_m5) }
    }
    pub(super) fn take_share(
        &mut self, rgen: u64, ctx_va: u64, query_access: bool,
    ) -> Option<WnShare<'a>> {
        let share = self.open.take()?;
        (share.rgen == rgen
            && share.ctx_va == ctx_va
            && !wn_split_before(share.len, self.limit, share.outputs, query_access))
            .then_some(share)
    }
    pub(super) fn close(&mut self) {
        self.open = None;
    }
    pub(super) fn has_outputs(&self) -> bool {
        self.open.as_ref().is_some_and(|s| s.outputs)
    }
}

#[inline(always)]
pub(super) fn close_shared_wns(render_wn: &mut [SharedWn<'_>], compute_wn: &mut [SharedWn<'_>]) {
    for s in render_wn.iter_mut() {
        s.close();
    }
    for s in compute_wn.iter_mut() {
        s.close();
    }
}

/// Whether open shared WorkNodes must be closed right after an SKSM submission.
/// Any hardware doorbell ring or direct KSM advance (`rings_after != rings_before`), or
/// leaving the submission without a deferred doorbell (`!db_pending`), means firmware may
/// already observe the published WorkNode so no subsequent command may mutate `wn_cnt`.
#[inline(always)]
pub(crate) const fn should_close_shared_wns_after_submit(
    rings_before: u32, rings_after: u32, db_pending: bool,
) -> bool {
    rings_after != rings_before || !db_pending
}

impl<'a> WnTurn<'a> {
    #[allow(clippy::too_many_arguments)]
    pub(super) fn commit(
        self, slot: &StampSlot, stamp: u64, ctx_cpu: *mut u8, ctx_va: u64, rgen: u64,
        outputs: bool, kicks: u32,
    ) -> (WnShare<'a>, Option<u32>) {
        match self {
            Self::Own(claim) => {
                let vm = claim.vm;
                let (word, idx) = claim.keep(slot, stamp, ctx_cpu, kicks);
                let share = WnShare { vm, idx, word, rgen, ctx_va, len: 1, kicks, outputs };
                (share, None)
            }
            Self::Shared(mut share) => {
                share.len += 1;
                share.kicks += kicks;
                share.outputs = outputs;
                share.vm.extend_sksm_wn(share.idx, stamp, share.kicks);
                let total = share.kicks;
                (share, Some(total))
            }
        }
    }
}

#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(crate) enum WnWaitOn {
    Holder,
    NextPass,
}

pub(crate) const fn wn_wait_on(holder_signalled: Option<bool>) -> WnWaitOn {
    match holder_signalled { Some(false) => WnWaitOn::Holder, _ => WnWaitOn::NextPass, }
}

pub(crate) enum TsBarrier {
    Clear,
    Pass,
    Wait(Fence),
}

pub(crate) const fn compute_needs_ts_barrier(is_compute: bool, compute_flags: u32) -> bool {
    is_compute
        && (compute_flags & uapi::drm_aurora_compute_flags_DRM_AURORA_COMPUTE_NO_QUERY_ACCESS) == 0
}

pub(crate) fn ts_barrier(prior: bool, writers: &[Option<Fence>]) -> TsBarrier {
    match first_unsignalled(writers) {
        None => TsBarrier::Clear,
        Some(_) if !prior => TsBarrier::Pass,
        Some(f) => TsBarrier::Wait(f),
    }
}

pub(crate) fn tier3_compute_ts_barrier(
    compute_flags: u32,
    prior_render: u64,
    prior_compute: u64,
    render_ts_fence: &mut Option<Fence>,
    comp_ts_fence: &mut Option<Fence>,
    foreign_ts_writers: &mut ForeignTsWriters,
) -> Option<Fence> {
    if !compute_needs_ts_barrier(true, compute_flags) {
        return None;
    }
    match ts_barrier(prior_render != 0, core::slice::from_ref(render_ts_fence)) {
        TsBarrier::Clear => *render_ts_fence = None,
        TsBarrier::Pass => {}
        TsBarrier::Wait(rf) => return Some(rf),
    }
    match ts_barrier(prior_compute != 0, core::slice::from_ref(comp_ts_fence)) {
        TsBarrier::Clear => *comp_ts_fence = None,
        TsBarrier::Pass => {}
        TsBarrier::Wait(cf) => return Some(cf),
    }
    foreign_ts_writers.first_pending()
}

pub(super) enum WnClaimed<'a> {
    Claimed(WnClaim<'a>),
    Busy(Option<Fence>),
}

#[inline(always)]
#[allow(clippy::too_many_arguments)]
pub(super) fn acquire_sksm_wn_from<'a>(
    primary: &mut [SharedWn<'a>], active: usize, other: &mut [SharedWn<'a>],
    fw: &Firmware, vm: &'a Vm, wn_words: &WnWords, wn_since: &mut Option<u64>,
    prep_rgen: u64, ctx_va: u64, query_access: bool, from_kick: bool, wait_ms: u32,
    db: &mut KickDoorbells<'_>, wn: &mut Option<WnClaim<'a>>, wn_share: &mut Option<WnShare<'a>>,
) -> Result<Option<Option<Fence>>> {
    // Switching engines (render <-> compute) closes the other engine's open WNs before
    // fast-path claiming so completed leases can be reclaimed and never stay `open == true`.
    for s in other.iter_mut() {
        s.close();
    }
    *wn_share = primary[active].take_share(prep_rgen, ctx_va, query_access);
    if wn_share.is_none() {
        // `take_share` already closed `primary[active]`'s prior lease on split. Close any
        // peer in `primary` on reset-generation change or query access while preserving
        // same-generation dual-pair alternating shares (`P0 -> P1 -> P0 -> P1`).
        for s in primary.iter_mut() {
            if s.open.as_ref().is_some_and(|o| o.rgen != prep_rgen || query_access) {
                s.close();
            }
        }
        if let Some((idx, word)) = wn_words.claim_with(|owner, next| vm.claim_sksm_wn(owner, next))
        {
            *wn_since = None;
            *wn = Some(WnClaim { vm, idx, word });
            return Ok(None);
        }
        // Close any other open shared WorkNodes before waiting or flushing doorbells so
        // completed leases can be reclaimed immediately and no WorkNode stays open across flush.
        close_shared_wns(primary, other);
        match claim_sksm_wn(fw, vm, wn_words, wn_since, from_kick, wait_ms, db)? {
            WnClaimed::Claimed(c) => *wn = Some(c),
            WnClaimed::Busy(next) => return Ok(Some(next)),
        }
    }
    Ok(None)
}

pub(super) fn claim_sksm_wn<'a>(
    fw: &Firmware, vm: &'a Vm, words: &WnWords, since: &mut Option<u64>, from_kick: bool,
    wait_ms: u32, db: &mut KickDoorbells<'_>,
) -> Result<WnClaimed<'a>> {
    loop {
        let seen = fw.progress_observe();
        if let Some((idx, word)) = words.claim_with(|owner, next| vm.claim_sksm_wn(owner, next)) {
            *since = None;
            return Ok(WnClaimed::Claimed(WnClaim { vm, idx, word }));
        }
        if !fw.is_healthy() { return Err(EIO); }
        let now = shim::timer_ns();
        let start = *since.get_or_insert(now);
        let waited = now.saturating_sub(start);
        let limit = u64::from(wait_ms) * 1_000_000;
        if consume_wait(false, from_kick, waited, limit) == ConsumeWait::TimedOut {
            *since = Some(now);
            return Err(EAGAIN);
        }
        let holder = vm.sksm_wn_holder_fence();
        if let (WnWaitOn::Holder, Some(f)) = (
            wn_wait_on(holder.as_ref().map(|f| shim::fence_is_signaled(f.raw()))), holder.as_ref(),
        ) {
            return Ok(WnClaimed::Busy(Some(f.clone())));
        }
        db.flush();
        match fw.progress_wait(seen, install_slice_ns(waited, limit)) {
            Ok(None) => continue,
            Ok(Some(f)) => { fw.request_event_pass(); return Ok(WnClaimed::Busy(Some(f))); }
            Err(_) => return Ok(WnClaimed::Busy(None)),
        }
    }
}
