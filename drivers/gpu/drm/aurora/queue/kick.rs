// SPDX-License-Identifier: GPL-2.0-only

//! Queue kick entry, ring decoding, syncobj input/output plumbing, and scratch buffers.

use super::*;

pub(super) type OutSync = (SyncObj, u32, u64, Option<FenceChain>);

pub(super) struct OutputAnchor {
    pub(super) index: usize,
    pub(super) scope: Option<(Fence, shim::OutFence)>,
    pub(super) anchor_out: Option<shim::OutFence>,
    pub(super) tl_node: Option<shim::TimelineNode>,
}

#[derive(Default)]
pub(super) struct KickOutputs {
    pub(super) stack: [Option<OutSync>; 4],
    pub(super) len: usize,
    pub(super) heap: KVec<OutSync>,
    pub(super) anchor: Option<OutputAnchor>,
    pub(super) published: bool,
}

pub(super) struct PendingKick {
    pub(super) caller: ARef<kernel::task::Task>,
    pub(super) request: uapi::drm_aurora_kick,
    pub(super) outputs: KickOutputs,
    pub(super) fence: Option<shim::OutFence>,
}

impl PendingKick {
    pub(super) fn matches(&self, args: &uapi::drm_aurora_kick) -> bool {
        let old = &self.request;
        self.caller.as_ptr() == kernel::task::Task::current_raw() && old.flags == args.flags
            && old.prod_bytes == args.prod_bytes && old.in_sync_count == args.in_sync_count
            && old.out_sync_count == args.out_sync_count && old.syncs_ptr == args.syncs_ptr
    }
}

pub(super) const RENDER_TARGETS_SCRATCH_CAP: usize = 16;
pub(super) const PREPARED_TS_SCRATCH_CAP: usize = 16;
pub(super) const IN_FENCES_SCRATCH_CAP: usize = 16;

pub(super) struct ScratchVec<'a, T> {
    pub(super) vec: &'a mut KVec<T>,
    pub(super) max_cap: usize,
}

impl<'a, T> ScratchVec<'a, T> {
    pub(super) fn new(vec: &'a mut KVec<T>, max_cap: usize) -> Self {
        vec.clear();
        Self { vec, max_cap }
    }
}

impl<T> core::ops::Deref for ScratchVec<'_, T> {
    type Target = KVec<T>;
    fn deref(&self) -> &Self::Target { self.vec }
}

impl<T> core::ops::DerefMut for ScratchVec<'_, T> {
    fn deref_mut(&mut self) -> &mut Self::Target { self.vec }
}

impl<T> Drop for ScratchVec<'_, T> {
    fn drop(&mut self) {
        self.vec.clear();
        if self.vec.capacity() > self.max_cap {
            *self.vec = KVec::new();
        }
    }
}

pub(super) struct DecodedRing {
    pub(super) cmds: KVVec<DecodedCmd>,
    pub(super) cons_start: u32,
    pub(super) prod_bytes: u32,
    pub(super) complete: bool,
}

impl DecodedRing {
    pub(super) fn new() -> Self {
        Self { cmds: KVVec::new(), cons_start: 0, prod_bytes: 0, complete: false }
    }
    pub(super) fn clear(&mut self) {
        self.cmds.clear();
        self.cons_start = 0;
        self.prod_bytes = 0;
        self.complete = false;
    }
    pub(super) fn begin(&mut self, cons_start: u32, prod_bytes: u32) {
        self.cmds.clear();
        self.cons_start = cons_start;
        self.prod_bytes = prod_bytes;
        self.complete = true;
    }
    pub(super) fn push(&mut self, cmd: &DecodedCmd) {
        if !self.complete {
            return;
        }
        if self.cmds.len() >= KICK_BATCH {
            self.cmds.clear();
            self.complete = false;
            return;
        }
        if self.cmds.len() == self.cmds.capacity() {
            let next_cap = self.cmds.capacity().saturating_mul(2).clamp(4, KICK_BATCH);
            if self.cmds.reserve(next_cap - self.cmds.len(), GFP_KERNEL).is_err() {
                self.cmds.clear();
                self.complete = false;
                return;
            }
        }
        if DecodedCmd::push_into_capacity(&mut self.cmds, cmd).is_err() {
            self.cmds.clear();
            self.complete = false;
        }
    }
    pub(super) fn finish(&mut self, cons_end: u32) {
        if cons_end != self.prod_bytes {
            self.cmds.clear();
            self.complete = false;
        }
    }
    pub(super) fn matches(&self, cons_start: u32, prod_bytes: u32) -> bool {
        self.complete && self.cons_start == cons_start && self.prod_bytes == prod_bytes
    }
}

pub(crate) struct PendingFences {
    comp: [Option<Fence>; COMPUTE_CHANNELS_MAX],
    rend: [Option<Fence>; RENDER_PAIRS_MAX],
    foreign: [Option<Fence>; FOREIGN_TS_MAX],
    valid: bool,
}

impl PendingFences {
    pub(crate) const fn empty() -> Self {
        Self {
            comp: [const { None }; COMPUTE_CHANNELS_MAX],
            rend: [const { None }; RENDER_PAIRS_MAX],
            foreign: [const { None }; FOREIGN_TS_MAX],
            valid: false,
        }
    }
    pub(crate) fn capture(
        &mut self,
        comp: [Option<Fence>; COMPUTE_CHANNELS_MAX],
        rend: [Option<Fence>; RENDER_PAIRS_MAX],
        foreign: [Option<Fence>; FOREIGN_TS_MAX],
    ) {
        self.comp = comp;
        self.rend = rend;
        self.foreign = foreign;
        self.valid = true;
    }
    #[allow(clippy::type_complexity)]
    pub(crate) fn take(
        &mut self,
    ) -> Option<(
        [Option<Fence>; COMPUTE_CHANNELS_MAX],
        [Option<Fence>; RENDER_PAIRS_MAX],
        [Option<Fence>; FOREIGN_TS_MAX],
    )> {
        if !self.valid {
            return None;
        }
        self.valid = false;
        Some((
            core::mem::replace(&mut self.comp, [const { None }; COMPUTE_CHANNELS_MAX]),
            core::mem::replace(&mut self.rend, [const { None }; RENDER_PAIRS_MAX]),
            core::mem::replace(&mut self.foreign, [const { None }; FOREIGN_TS_MAX]),
        ))
    }
    pub(crate) fn clear(&mut self) {
        if self.valid {
            let _ = self.take();
        }
    }
}

pub(super) struct KickScratch {
    pub(super) cmd: KBox<DecodedCmd>,
    pub(super) decoded: DecodedRing,
    pub(super) render_targets: KVec<(SksmTargetLayout, uapi::drm_aurora_pkt_render)>,
    pub(super) prepared_ts: KVec<(u32, KBox<TsDropNode>)>,
    pub(super) in_fences: KVec<Fence>,
    pending_fences: PendingFences,
}

impl KickScratch {
    #[inline(never)]
    pub(super) fn new_boxed() -> Result<KBox<Self>> {
        let cmd = DecodedCmd::new_boxed()?;
        Ok(KBox::new(
            Self {
                cmd,
                decoded: DecodedRing::new(),
                render_targets: KVec::new(),
                prepared_ts: KVec::new(),
                in_fences: KVec::new(),
                pending_fences: PendingFences::empty(),
            },
            GFP_KERNEL,
        )?)
    }
    pub(super) fn recycle_prepared_ts(&mut self, mut prepared_ts: KVec<(u32, KBox<TsDropNode>)>) {
        prepared_ts.clear();
        if prepared_ts.capacity() <= PREPARED_TS_SCRATCH_CAP {
            self.prepared_ts = prepared_ts;
        } else {
            self.prepared_ts = KVec::new();
        }
    }
    pub(super) fn clear_and_trim(&mut self) {
        self.pending_fences.clear();
        self.decoded.clear();
        self.render_targets.clear();
        if self.render_targets.capacity() > RENDER_TARGETS_SCRATCH_CAP {
            self.render_targets = KVec::new();
        }
        self.prepared_ts.clear();
        if self.prepared_ts.capacity() > PREPARED_TS_SCRATCH_CAP {
            self.prepared_ts = KVec::new();
        }
        self.in_fences.clear();
        if self.in_fences.capacity() > IN_FENCES_SCRATCH_CAP {
            self.in_fences = KVec::new();
        }
    }
}

pub(super) struct KickScratchReset<'a>(pub(super) &'a mut KickScratch);

impl Drop for KickScratchReset<'_> {
    fn drop(&mut self) {
        self.0.clear_and_trim();
    }
}

pub(super) struct KickState {
    pub(super) pending: Option<PendingKick>,
    pub(super) pkt_buf: KVec<u8>,
    pub(super) scratch: KBox<KickScratch>,
}

pub(super) fn retry_kick(e: Error) -> bool { matches!(e, EAGAIN | EINTR | ERESTARTSYS) }

/// The fence a KICK in-sync waits for, or `None` if its timeline point has been reached. A syncobj
/// that has no fence yet is refused, as by `drm_syncobj_find_fence()` and drm/asahi: running the
/// packets without the wait would silently drop the dependency. Timelines start at point 0, so
/// that one needs no fence.
pub(super) fn in_sync_fence(obj: &SyncObj, s: &uapi::drm_aurora_sync) -> Result<Option<Fence>> {
    match s.sync_type {
        uapi::drm_aurora_sync_type_DRM_AURORA_SYNC_SYNCOBJ => {
            if s.timeline_value != 0 { return Err(EINVAL); }
            Ok(Some(obj.fence_get().ok_or(EINVAL)?))
        }
        uapi::drm_aurora_sync_type_DRM_AURORA_SYNC_TIMELINE_SYNCOBJ => {
            if s.timeline_value == 0 { return Ok(None); }
            obj.fence_get().ok_or(EINVAL)?.chain_find_seqno(s.timeline_value)
        }
        _ => Err(EINVAL),
    }
}

pub(super) struct StampRollback<'a> {
    pub(super) fw: &'a Firmware,
    pub(super) ev: u32,
    pub(super) slot: &'a StampSlot,
    pub(super) stamp: u64,
    pub(super) armed: bool,
}

impl<'a> StampRollback<'a> {
    pub(super) fn new(fw: &'a Firmware, ev: u32, slot: &'a StampSlot, stamp: u64) -> Self {
        fw.note_slot_active(ev);
        Self { fw, ev, slot, stamp, armed: true }
    }
    pub(super) fn commit(mut self) {
        self.armed = false;
        self.fw.note_pmp_gpu_busy();
        self.fw.repoke_clpc_effort();
    }
}

impl Drop for StampRollback<'_> {
    fn drop(&mut self) {
        if self.armed {
            self.slot.rollback(self.stamp, ECANCELED);
            self.fw.clear_slot_if_idle(self.ev, self.slot);
            self.fw.maybe_clear_pmp_gpu_busy();
        }
    }
}

impl KickOutputs {
    pub(super) fn attach(
        &mut self, fence: Fence, timeline: Option<&shim::ProgressTimeline>,
        track_waiters: bool, compute_only: bool, extra_out: Option<shim::OutFence>,
    ) -> Result {
        attach_out_syncs(
            &mut self.stack, self.len, core::mem::take(&mut self.heap), self.anchor.take(), fence,
            timeline, track_waiters, compute_only, extra_out,
        )
    }
}

#[allow(clippy::too_many_arguments)]
pub(super) fn attach_out_syncs(
    stack_out: &mut [Option<OutSync>; 4], stack_out_len: usize, mut heap_out: KVec<OutSync>,
    anchor: Option<OutputAnchor>, final_fence: Fence, timeline: Option<&shim::ProgressTimeline>,
    track_waiters: bool, compute_only: bool, extra_out: Option<shim::OutFence>,
) -> Result {
    let anchor_idx = anchor.as_ref().map(|a| a.index);
    let (scope, anchor_out, tl_node) = match anchor {
        Some(a) => (a.scope, a.anchor_out, a.tl_node),
        None => (None, None, None),
    };
    let mut anchor_fence: Option<Fence> = None;
    if let Some(aidx) = anchor_idx {
        let slot_ref = if aidx < stack_out_len { stack_out[aidx].as_mut().ok_or(EINVAL)? } else {
            &mut heap_out[aidx - stack_out_len]
        };
        let (ref obj, _, point, ref mut chain_opt) = *slot_ref;
        let chain_fence = if track_waiters {
            if let Some(ao) = anchor_out {
                ao.arm_exported(&[final_fence.raw()], None, compute_only)
            } else {
                final_fence.clone()
            }
        } else {
            final_fence.clone()
        };
        if let Some(chain) = chain_opt.take() { obj.add_point(chain, &chain_fence, point); }
        if let (Some(tl), Some(node)) = (timeline, tl_node) {
            tl.arm_syncobj(node, obj, &chain_fence, &final_fence, point);
        }
        anchor_fence = Some(chain_fence);
    }
    let exported_fence = match scope {
        Some((previous, scope)) => {
            if track_waiters {
                scope.arm_exported(&[previous.raw(), final_fence.raw()], None, compute_only)
            } else {
                scope.arm(&[previous.raw(), final_fence.raw()], None)
            }
        }
        None => {
            if let Some(af) = anchor_fence {
                af
            } else if track_waiters {
                if let Some(eo) = extra_out {
                    eo.arm_exported(&[final_fence.raw()], None, compute_only)
                } else {
                    shim::out_mark_exported(&final_fence, compute_only);
                    final_fence
                }
            } else {
                final_fence
            }
        }
    };
    for (i, slot) in stack_out[..stack_out_len].iter_mut().enumerate() {
        if Some(i) == anchor_idx { continue; }
        if let Some((obj, stype, point, chain_opt)) = slot.take() {
            if stype == uapi::drm_aurora_sync_type_DRM_AURORA_SYNC_TIMELINE_SYNCOBJ {
                if let Some(chain) = chain_opt { obj.add_point(chain, &exported_fence, point); }
            } else { obj.replace_fence(Some(&exported_fence)); }
        }
    }
    for (j, (obj, stype, point, chain_opt)) in heap_out.into_iter().enumerate() {
        let i = stack_out_len + j;
        if Some(i) == anchor_idx { continue; }
        if stype == uapi::drm_aurora_sync_type_DRM_AURORA_SYNC_TIMELINE_SYNCOBJ {
            if let Some(chain) = chain_opt { obj.add_point(chain, &exported_fence, point); }
        } else { obj.replace_fence(Some(&exported_fence)); }
    }
    Ok(())
}

pub(super) struct OutFenceLease<'a> {
    pub(super) queue: &'a Queue,
    pub(super) fence: Option<shim::OutFence>,
}

impl<'a> OutFenceLease<'a> {
    pub(super) fn empty(queue: &'a Queue) -> Self {
        Self { queue, fence: None }
    }
    pub(super) fn take(queue: &'a Queue) -> Self {
        let p = queue.out_fence.swap(core::ptr::null_mut(), Ordering::AcqRel);
        // SAFETY: `out_fence` holds only `OutFence::into_raw` pointers, owned by the slot.
        let fence = unsafe { shim::OutFence::from_raw(p) }.or_else(shim::OutFence::new);
        Self { queue, fence }
    }
}

impl Drop for OutFenceLease<'_> {
    fn drop(&mut self) {
        if let Some(fence) = self.fence.take() {
            let p = fence.into_raw();
            if self.queue.out_fence
                .compare_exchange(core::ptr::null_mut(), p, Ordering::AcqRel, Ordering::Acquire)
                .is_err() {
                // SAFETY: `p` came from `into_raw` above and the slot did not take it.
                drop(unsafe { shim::OutFence::from_raw(p) });
            }
        }
    }
}

#[inline]
pub(crate) fn timestamp_targets(
    cmd: &ring::DecodedCmd, ts_copies: Option<&ring::TimestampCopies>, is_compute: bool,
    mut emit: impl FnMut(u64, usize) -> Result,
) -> Result<usize> {
    if !cmd.has_timestamps {
        return Ok(0);
    }
    let ts = &cmd.timestamps;
    let vas: [u64; 4] = if is_compute {
        [ts.compute_start_va, ts.compute_end_va, 0, 0]
    } else {
        [ts.ta_start_va, ts.ta_end_va, ts.frag_start_va, ts.frag_end_va]
    };
    let mut count = 0usize;
    for (which, &va) in vas.iter().enumerate() {
        if va == 0 { continue; }
        emit(va, which)?;
        count += 1;
    }
    if let Some(copies) = ts_copies {
        let copy_vas = copies.vas
            .get(..usize::from(copies.count))
            .ok_or(EINVAL)?;
        let end_which = if is_compute { 1 } else { 3 };
        for &va in copy_vas {
            emit(va, end_which)?;
            count += 1;
        }
    }
    Ok(count)
}

impl Queue {
    pub(crate) fn resolve_timestamp_writes(
        cmd: &ring::DecodedCmd, ts_copies: Option<&ring::TimestampCopies>, is_compute: bool,
        mut lookup: impl FnMut(u64) -> Result<(Arc<fence::TsVmap>, usize)>,
    ) -> Result<Option<KBox<TsDropNode>>> {
        let mut needed = 0usize;
        let _ = timestamp_targets(cmd, ts_copies, is_compute, |_, _| {
            needed += 1;
            Ok(())
        })?;
        if needed == 0 {
            return Ok(None);
        }
        let mut out: KVec<TimestampWrite> = KVec::with_capacity(needed, GFP_KERNEL)?;
        timestamp_targets(cmd, ts_copies, is_compute, |va, which| {
            let (vmap, off) = lookup(va)?;
            out.push_within_capacity(TimestampWrite::from_vmap(vmap, off, which)?)
                .map_err(|_| ENOMEM)?;
            Ok(())
        })?;
        Ok(Some(TsDropNode::new(out)?))
    }
    #[inline]
    pub(super) fn resolve_timestamps(
        &self, cmd: &ring::DecodedCmd, ts_copies: Option<&ring::TimestampCopies>,
        is_compute: bool,
    ) -> Result<Option<KBox<TsDropNode>>> {
        Self::resolve_timestamp_writes(cmd, ts_copies, is_compute, |va| {
            self.vm.lookup_ts_vmap_at_va(va)?.ok_or(EINVAL)
        })
    }

    pub(crate) fn kick(
        &self, ddev: &AuroraDrmDevice<kernel::drm::Registered>,
        file: &kernel::drm::File<AuroraFile>, args: &uapi::drm_aurora_kick,
    ) -> Result {
        /* Sleep interruptibly before entering GPU residency or publishing anything of a fresh KICK
         * while the queue holds its full deferred budget (drm/asahi #3602). Resumed partial KICKs
         * bypass the wait. */
        let mut kick_state = loop {
            let kick_state = self.pending_kick.lock();
            let is_resumed = kick_state.pending.as_ref().is_some_and(|saved| saved.matches(args));
            if !is_resumed
                && self.budget.full()
                && self.fw.is_healthy()
                && !self.vm.is_faulted()
            {
                drop(kick_state);
                self.budget
                    .wait_for_room_while(|| self.fw.is_healthy() && !self.vm.is_faulted())?;
                continue;
            }
            break kick_state;
        };
        let _resident = self.vm.enter_gpu(ddev)?;
        let (mut outputs, mut out) = match kick_state.pending.take() {
            Some(saved) if saved.matches(args) => (
                saved.outputs, OutFenceLease { queue: self, fence: saved.fence },
            ),
            old => {
                if let Some(saved) = old { self.abandon_kick(saved); }
                (KickOutputs::default(), OutFenceLease { queue: self, fence: None })
            }
        };
        let res = {
            let KickState { pkt_buf, scratch, .. } = &mut *kick_state;
            let scratch = KickScratchReset(scratch);
            AuroraFile::with_kick_syncs(args, |inputs, signals| {
                self.kick_syncs(
                    ddev, file, args.prod_bytes, args.flags, inputs, signals, pkt_buf, scratch.0,
                    &mut outputs, &mut out,
                )
            })
        };
        let Err(e) = res else { return res };
        if !outputs.published { return Err(e); }
        if retry_kick(e) {
            kick_state.pending = Some(PendingKick {
                caller: ARef::from(&**kernel::current!()),
                request: *args,
                outputs,
                fence: out.fence.take(),
            });
            return Err(e);
        }
        self.kick_failed(e, true, &mut outputs, &mut out)
    }
    pub(super) fn abandon_kick(&self, mut saved: PendingKick) {
        let mut out = OutFenceLease { queue: self, fence: saved.fence };
        let _ = self.kick_failed(ECANCELED, true, &mut saved.outputs, &mut out);
    }
    #[inline]
    pub(super) fn sync_has_sibling_stamps(&self, g: &QueueInner) {
        self.has_sibling_stamps.store(
            !g.sksm_siblings.is_empty() || g.render_sibling.is_some(),
            Ordering::Release,
        );
    }
    /// Moves this queue's retired timestamp mappings to `into` for memory reclaim, which cannot
    /// free them itself. Until they are freed, they pin the pages of their objects.
    pub(crate) fn take_retired_timestamps_trylock(&self, into: &mut fence::TsDropList) {
        self.stamp_slot.take_retired_timestamps(into);
        self.render_stamp_slot.take_retired_timestamps(into);
        if !self.has_sibling_stamps.load(Ordering::Acquire) {
            return;
        }
        let Some(g) = self.inner.try_lock() else { return };
        for sib in g.sksm_siblings.iter() {
            sib.slot.take_retired_timestamps(into);
        }
        if let Some(sib) = g.render_sibling.as_ref() {
            sib.slot.take_retired_timestamps(into);
        }
    }

    #[allow(clippy::too_many_arguments)]
    pub(super) fn kick_syncs<'a>(
        &'a self, ddev: &AuroraDrmDevice<kernel::drm::Registered>,
        file: &kernel::drm::File<AuroraFile>, prod_bytes: u32, kick_flags: u64,
        in_syncs: &[uapi::drm_aurora_sync], out_syncs: &[uapi::drm_aurora_sync],
        pkt_buf: &mut [u8], scratch: &mut KickScratch, outputs: &mut KickOutputs,
        out: &mut OutFenceLease<'a>,
    ) -> Result {
        if in_syncs.len() > MAX_IN_SYNCS || out_syncs.len() > MAX_OUT_SYNCS { return Err(EINVAL); }
        self.stamp_slot.drain_retired_timestamps();
        self.render_stamp_slot.drain_retired_timestamps();
        if self.spec.is_classic() { self.vm.drain_classic_render_timestamps(); }
        if self.has_sibling_stamps.load(Ordering::Acquire) {
            let mut sib_slots: [Option<Arc<StampSlot>>; COMPUTE_CHANNELS_MAX + 1] =
                [const { None }; COMPUTE_CHANNELS_MAX + 1];
            {
                let g = self.inner.lock();
                let mut idx = 0usize;
                for sib in g.sksm_siblings.iter() {
                    if let Some(dst) = sib_slots.get_mut(idx) {
                        *dst = Some(sib.slot.clone());
                        idx += 1;
                    }
                }
                if let Some(sib) = g.render_sibling.as_ref() {
                    if let Some(dst) = sib_slots.get_mut(idx) {
                        *dst = Some(sib.slot.clone());
                    }
                }
            }
            for slot in sib_slots.into_iter().flatten() { slot.drain_retired_timestamps(); }
        }
        let resumed = outputs.published;
        let mut stack_wait: [Option<Fence>; 4] = [const { None }; 4];
        let mut stack_wait_len = 0usize;
        scratch.in_fences.clear();
        if in_syncs.len() > stack_wait.len() {
            scratch.in_fences.reserve(in_syncs.len() - stack_wait.len(), GFP_KERNEL)?;
        }
        for s in in_syncs {
            let obj = SyncObj::lookup_handle(file, s.handle)?;
            if let Some(f) = in_sync_fence(&obj, s)? {
                if stack_wait_len < stack_wait.len() {
                    stack_wait[stack_wait_len] = Some(f);
                    stack_wait_len += 1;
                } else { scratch.in_fences.push(f, GFP_KERNEL)?; }
            }
        }
        if !resumed {
            *outputs = Self::prepare_outputs(
                file, out_syncs, Self::needs_timeline_inner_chain(self.spec),
                &self.progress_timeline,
            )?;
            *out = OutFenceLease::take(self);
        }
        let stopped = if out.fence.is_none() {
            Some(ENOMEM)
        } else if !self.fw.is_healthy() {
            Some(self.fw.stopped_error())
        } else if self.vm.is_faulted() { Some(EIO) } else { None };
        if let Some(e) = stopped { return self.kick_failed(e, resumed, outputs, out); }
        let mut fw_waits = FwWaits::new();
        let mut waits: KVec<Fence> = KVec::new();
        let mut inputs: KVec<Fence> = KVec::new();
        let firmware_cross_waits = self.spec.firmware_cross_waits();
        let no_query_access =
            (kick_flags & u64::from(uapi::drm_aurora_kick_flags_DRM_AURORA_KICK_NO_QUERY_ACCESS))
                != 0;
        let in_fences =
            if stack_wait_len == 0 { &mut [][..] } else { &mut stack_wait[..stack_wait_len] };
        for f in core::iter::Iterator::chain(
            in_fences.iter_mut().filter_map(Option::take),
            scratch.in_fences.drain_all(),
        ) {
            let signaled = shim::fence_is_signaled(f.raw());
            if signaled && shim::fence_error(f.raw()) == 0 { continue; }
            if !signaled && firmware_cross_waits && fw_waits.adopt(&f, self.vm.id, no_query_access)
            {
                continue;
            }
            let sorted = if !signaled && firmware_cross_waits {
                publication_waits(&f, self.vm.id, no_query_access, &mut waits, GFP_KERNEL)
            } else { Ok(false) };
            let pushed = sorted.and_then(|published| {
                let to = if published { &mut inputs } else { &mut waits };
                Ok(to.push(f, GFP_KERNEL)?)
            });
            if let Err(e) = pushed { return self.kick_failed(e, resumed, outputs, out); }
        }
        let mut pool_claim = self.claim_g17p_submit();
        let mut plan = KeepPlan::new([true; LANES]);
        let publishes = !waits_first(&waits, &inputs);
        let prepared = self.mem.charging(|| {
            self.prepare_kick_unlocked(
                ddev, prod_bytes, scratch, &mut pool_claim, pkt_buf, &mut plan, publishes,
            )
        });
        let mut prepared_ts = match prepared {
            Ok(ts) => ts,
            Err(e) => return self.kick_failed(e, resumed, outputs, out),
        };
        let kick_res = self.kick_core(
            &mut plan, Some(prod_bytes), pkt_buf, Some(scratch), no_query_access, &mut fw_waits,
            waits, inputs, &mut prepared_ts, outputs, out, resumed,
        );
        scratch.recycle_prepared_ts(prepared_ts);
        kick_res?;
        if let Some((util_min, duration_ms)) = self.fw.syncobj_wait_hint() {
            file.set_syncobj_wait_hint(util_min, duration_ms);
        }
        Ok(())
    }
    #[inline]
    pub(super) fn needs_timeline_inner_chain(spec: &'static ChipSpec) -> bool {
        spec.is_m5_family()
    }
    pub(super) fn prepare_outputs(
        file: &kernel::drm::File<AuroraFile>, out_syncs: &[uapi::drm_aurora_sync],
        track_waiters: bool, timeline: &shim::ProgressTimeline,
    ) -> Result<KickOutputs> {
        let mut stack_out: [Option<OutSync>; 4] = [const { None }; 4];
        let mut stack_out_len = 0usize;
        let mut heap_out: KVec<OutSync> = KVec::new();
        if out_syncs.len() > stack_out.len() {
            heap_out.reserve(out_syncs.len() - stack_out.len(), GFP_KERNEL)?;
        }
        let mut anchor_idx: Option<usize> = None;
        for (i, s) in out_syncs.iter().enumerate() {
            let obj = SyncObj::lookup_handle(file, s.handle)?;
            let item = match s.sync_type {
                uapi::drm_aurora_sync_type_DRM_AURORA_SYNC_SYNCOBJ => {
                    if s.timeline_value != 0 { return Err(EINVAL); }
                    (obj, s.sync_type, 0, None)
                }
                uapi::drm_aurora_sync_type_DRM_AURORA_SYNC_TIMELINE_SYNCOBJ => {
                    if s.timeline_value == 0 { return Err(EINVAL); }
                    let chain = FenceChain::new()?;
                    (obj, s.sync_type, s.timeline_value, Some(chain))
                }
                uapi::drm_aurora_sync_type_DRM_AURORA_SYNC_TIMELINE_CUMULATIVE => {
                    if s.timeline_value == 0 || anchor_idx.is_some() { return Err(EINVAL); }
                    let chain = FenceChain::new()?;
                    anchor_idx = Some(i);
                    (obj, s.sync_type, s.timeline_value, Some(chain))
                }
                _ => return Err(EINVAL),
            };
            if stack_out_len < stack_out.len() {
                stack_out[stack_out_len] = Some(item);
                stack_out_len += 1;
            } else { heap_out.push(item, GFP_KERNEL)?; }
        }
        let mut scope = None;
        if let Some(aidx) = anchor_idx {
            let anchor = if aidx < stack_out_len {
                &stack_out[aidx].as_ref().ok_or(EINVAL)?.0
            } else { &heap_out[aidx - stack_out_len].0 };
            let anchor_raw = anchor.as_raw();
            for (i, slot) in stack_out[..stack_out_len].iter().enumerate() {
                if i != aidx {
                    if let Some((obj, _, _, _)) = slot {
                        if obj.as_raw() == anchor_raw { return Err(EINVAL); }
                    }
                }
            }
            for (j, (obj, _, _, _)) in heap_out.iter().enumerate() {
                let i = stack_out_len + j;
                if i != aidx && obj.as_raw() == anchor_raw { return Err(EINVAL); }
            }
            if out_syncs.len() > 1 {
                if let Some(prev) = anchor.fence_get().filter(|f| !shim::fence_is_signaled(f.raw()))
                {
                    let scope_prev = if track_waiters {
                        timeline.scope_prev(&prev).unwrap_or(prev)
                    } else {
                        prev
                    };
                    scope = Some((scope_prev, shim::OutFence::new().ok_or(ENOMEM)?));
                }
            }
        }
        let anchor_out = if track_waiters && anchor_idx.is_some() {
            Some(shim::OutFence::new().ok_or(ENOMEM)?)
        } else { None };
        let tl_node = if anchor_idx.is_some() {
            Some(shim::TimelineNode::new_opt(track_waiters).ok_or(ENOMEM)?)
        } else { None };
        Ok(KickOutputs {
            stack: stack_out, len: stack_out_len, heap: heap_out,
            anchor: anchor_idx.map(|index| OutputAnchor { index, scope, anchor_out, tl_node }),
            published: false,
        })
    }

    #[inline(never)]
    pub(super) fn check_classic_render_target(&self, render: &uapi::drm_aurora_pkt_render) -> Result {
        let probe_geo = ClassicGeometry::new(render, 0, self.num_clusters, self.spec.gpu_gen);
        check_classic_target(&probe_geo, |bytes| {
            self.fw.warn_render_target(E2BIG, render, bytes);
        })
    }
    #[inline(never)]
    #[allow(clippy::too_many_arguments)]
    pub(super) fn decode_kick_batch(
        &self,
        head: Option<&Deferred>,
        ring_prod: Option<u32>,
        ring_view: ring::RingView,
        ring_mask: u32,
        prod_bytes: u32,
        pkt_buf: &mut [u8],
        render_limits: &ring::RenderLimits,
        compute_resources: Option<&ring::PlanResources<'_>>,
        scratch: &mut Option<&mut KickScratch>,
        cmds_buf: &mut KVVec<DecodedCmd>,
        tmp_cons: &mut u32,
        renders: &mut u64,
        computes: &mut u64,
    ) -> Result<bool> {
        let mut drained = true;
        cmds_buf.clear();
        if let Some(h) = head {
            drained = h.copy_batch(cmds_buf)?;
        }
        if ring_prod.is_some() {
            let s = scratch.as_deref_mut().ok_or(EINVAL)?;
            while let Some(is_nop) = ring::read_next_into(
                ring_view, ring_mask, tmp_cons, prod_bytes, pkt_buf, render_limits,
                compute_resources, &mut s.cmd,
            )? {
                self.plan_fits(&s.cmd)?;
                if !is_nop {
                    ring::number(&mut s.cmd, renders, computes);
                    DecodedCmd::push_into_capacity(cmds_buf, &s.cmd)?;
                    if cmds_buf.len() == KICK_BATCH { drained = false; break; }
                }
            }
        }
        Ok(drained)
    }

    #[inline(never)]
    #[allow(clippy::too_many_arguments)]
    pub(super) fn kick_core(
        &self, plan: &mut KeepPlan, ring_prod: Option<u32>, pkt_buf: &mut [u8],
        mut scratch: Option<&mut KickScratch>, kick_no_query_access: bool, fw_waits: &mut FwWaits,
        waits: KVec<Fence>, inputs: KVec<Fence>, prepared_ts: &mut KVec<(u32, KBox<TsDropNode>)>,
        outputs: &mut KickOutputs, out: &mut OutFenceLease<'_>, resumed: bool,
    ) -> Result<Next> {
        if self.spec.is_tier3() {
            return self.kick_tier3(
                ring_prod,
                pkt_buf,
                scratch,
                kick_no_query_access,
                waits,
                inputs,
                prepared_ts,
                outputs,
                out,
            );
        }
        let wait_ms = self.wait_timeout_ms();
        let mut db = KickDoorbells::new(&*self.fw);
        let mut g = self.inner.lock();
        let replay_from = if self.spec.is_m5_family() || self.spec.is_classic() {
            None
        } else {
            g.backlog[LANE_COMPUTE].first()
                .filter(|d| !d.replay.is_empty()).and_then(|d| d.cmds.get(d.next))
                .map(|cmd| cmd.cseq)
        };
        let published = g.computes_published;
        let waits_for_replay = |cmd: &DecodedCmd| {
            replay_from.is_some() && render_compute_hold(cmd, published, replay_from)
                    == Some(KeepReason::Replay)
        };
        let mut head: Option<KBox<Deferred>> = None;
        let prod_bytes = match ring_prod {
            Some(prod) => prod,
            None => match self.pop_backlog_head(&mut g, replay_from, published, fw_waits)? {
                Ok(first) => {
                    head = Some(first);
                    g.cons_bytes
                }
                Err((next, failed)) => {
                    if let Some((part, e)) = failed {
                        let comp = self.compute_pending_of(&g);
                        let rend = self.render_pending_of(&g);
                        let foreign = g.foreign_ts_writers.snapshot_pending();
                        drop(g);
                        self.resolve_boxed_deferred(part, comp, rend, foreign, Some(e));
                    }
                    return Ok(next);
                }
            },
        };
        let pending = prod_bytes.wrapping_sub(g.cons_bytes);
        let closed = g.closed != Closed::Open;
        if ring_prod.is_some() && (g.destroyed || closed || pending > self.ring_bytes) {
            let e = if g.destroyed { ENODEV } else if closed { EIO } else { EINVAL };
            drop(g);
            return self.kick_failed(e, resumed, outputs, out).map(|()| Next::Done);
        }
        // SAFETY: the ring BO's vmap covers `self.ring_bytes` bytes of the pinned shmem BO.
        let ring_view =
            unsafe { ring::RingView::from_raw(g.ring_vmap_ptr, self.ring_bytes as usize) };
        let ring_mask = self.ring_bytes - 1;
        let render_limits = ring::RenderLimits::for_queue_uscs(
            self.spec, self.render_pairs, self.num_cores, self.fw.g18_dir_lanes(),
        );
        let compute_resources = self.compute_policy.as_ref().map(|policy| ring::PlanResources {
                policy,
                priority: self.policy.prio,
                render: true,
                render_v2: true,
            });
        let is_g15_abi = self.spec.is_classic_g15();
        let mut last_fence: Option<Fence> = None;
        let classic = self.spec.is_classic();
        if ring_prod.is_some()
            && (waits_first(&waits, &inputs) || (classic && g.kept_any())) {
            let cons = g.cons_bytes;
            let saved_renders = g.ring_renders;
            let saved_computes = g.ring_computes;
            let s = scratch.as_deref_mut().ok_or(EINVAL)?;
            let why = if !waits.is_empty() {
                KeepReason::Waits
            } else if !inputs.is_empty() { KeepReason::Inputs } else { KeepReason::BehindEngine };
            let mut index = 0;
            let planned = if s.decoded.matches(cons, prod_bytes) {
                self.plan_decoded(
                    plan, &mut g, &mut s.decoded.cmds[..], prod_bytes, (why, &mut index),
                )
            } else {
                self.plan_ring(
                    plan, &mut g, (cons, prod_bytes), (why, &mut index), ring_view, ring_mask,
                    &render_limits, compute_resources.as_ref(), pkt_buf, &mut s.cmd,
                )
            };
            let kept = planned.and_then(|()| {
                self.keep_parts(
                    &mut g, plan, waits, inputs, prepared_ts, fw_waits, kick_no_query_access, out,
                )
            });
            if kept.is_err() {
                g.ring_renders = saved_renders;
                g.ring_computes = saved_computes;
                g.advance_cons(cons);
            }
            drop(g);
            return self.kept_outputs(kept, resumed, outputs, out);
        }
        let use_predecoded = ring_prod.is_some()
            && scratch.as_deref().is_some_and(|s| s.decoded.matches(g.cons_bytes, prod_bytes));
        let mut cmds_buf = if use_predecoded {
            KVVec::new()
        } else {
            core::mem::take(&mut g.cmds_scratch)
        };
        let mut unclaim_sibling = false;
        let mut stamp_nowait_oom = false;
        let share_backlog =
            ring_prod.is_none() && !self.spec.is_classic_or_tier3() && replay_from.is_none();
        let mut completed_batch = if share_backlog {
            core::mem::take(&mut g.completed_backlog)
        } else {
            KVec::new()
        };
        let mut render_wn: [SharedWn<'_>; RENDER_PAIRS_MAX] =
            core::array::from_fn(|_| SharedWn::new(self.spec.is_m5_family()));
        let mut compute_wn: [SharedWn<'_>; COMPUTE_CHANNELS_MAX] =
            core::array::from_fn(|_| SharedWn::new(self.spec.is_m5_family()));
        let mut blocked: Option<(usize, u32, Option<Fence>, KeepReason)> = None;
        let mut classic_engine_parked = false;
        let mut kick_index = 0usize;
        plan.held = core::array::from_fn(|l| {
            !classic && g.backlog.get(l).is_some_and(|b| !b.is_empty())
        });
        let mut kick_long = false;
        let mut kick_scs = crate::rt::classic::Seeds::default();
        let mut kick_render_scs = crate::rt::classic::Seeds::default();
        let kick_start_cons = g.cons_bytes;
        let kick_start_renders = g.ring_renders;
        let kick_start_computes = g.ring_computes;
        let mut clpc_poked = false;
        let mut clpc_submitted = 0u32;
        let res: Result = (|| loop {
            let mut tmp_cons = g.cons_bytes;
            let mut drained = true;
            let mut renders = g.ring_renders;
            let mut computes = g.ring_computes;
            let cmds: &[DecodedCmd] = if use_predecoded {
                let s = scratch.as_deref_mut().ok_or(EINVAL)?;
                for cmd in s.decoded.cmds.iter_mut() {
                    ring::number(cmd, &mut renders, &mut computes);
                }
                tmp_cons = prod_bytes;
                s.decoded.cmds.as_slice()
            } else {
                drained = self.decode_kick_batch(
                    head.as_deref(), ring_prod, ring_view, ring_mask, prod_bytes, pkt_buf,
                    &render_limits, compute_resources.as_ref(), &mut scratch, &mut cmds_buf,
                    &mut tmp_cons, &mut renders, &mut computes,
                )?;
                cmds_buf.as_slice()
            };
            kick_long |= cmds.iter().any(|c| {
                let traces = c.compute_ray.tables.enabled()
                    || c.render_ray.iter().any(|s| s.tables.enabled());
                traces || (u32::from(c.pkt_type) == uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE
                        && c.compute.compute_flags
                            & uapi::drm_aurora_compute_flags_DRM_AURORA_COMPUTE_AS_BUILD != 0)
            });
            let long = kick_long;
            if self.spec.is_classic() {
                for c in cmds.iter() {
                    if u32::from(c.pkt_type) == uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE {
                        kick_scs = kick_scs.fold(crate::rt::classic::Seeds::compute(
                            self.num_cores, c.compute_ray.gen1.pages(),
                        )?);
                    } else {
                        kick_render_scs = kick_render_scs.fold(crate::rt::classic::Seeds::render(
                            self.num_cores, self.num_clusters,
                            c.render_ray.map(|s| s.scratch.pages()),
                            self.render_scs,
                        )?);
                    }
                }
            }
            let scs = kick_scs;
            let render_scs = kick_render_scs;
            'cmds: for (ci, cmd) in cmds.iter().enumerate() {
                if let Some(b) = blocked.take() {
                    if head.is_some() { blocked = Some(b); return Err(EAGAIN); }
                    close_shared_wns(&mut render_wn, &mut compute_wn);
                    db.flush();
                    self.plan_blocked(plan, &mut g, &cmds, b, &mut kick_index)?;
                }
                classic_engine_parked = false;
                if head.is_none() {
                    let lane = self.lane(cmd);
                    let o = LANES - 1 - lane;
                    let hold = if plan.held.get(o).copied().unwrap_or(false) {
                        self.cross_hold(&g, cmd, lane, replay_from)
                    } else { None };
                    if plan.held.get(lane).copied().unwrap_or(false) || hold.is_some() {
                        let after = if hold == Some(KeepReason::Barrier) {
                            plan.after_other(lane, g.newest_seq(o))
                        } else { None };
                        let why = hold.unwrap_or(KeepReason::BehindEngine);
                        close_shared_wns(&mut render_wn, &mut compute_wn);
                        db.flush();
                        plan.keep(lane, cmd, None, (why, kick_index), after)?;
                        g.took(cmd);
                        g.advance_cons(cmd.end_cons);
                        kick_index += 1;
                        continue 'cmds;
                    }
                } else if waits_for_replay(cmd) {
                    blocked = Some((ci, tmp_cons, None, KeepReason::Replay));
                    continue 'cmds;
                }
                let replay = head.as_ref().and_then(|h| h.replay.get(h.next))
                    .map(|r| (r.parked.fence.clone(), r.parked.replays, r.parked.watch));
                if let Some(r) = head.as_ref().and_then(|h| h.replay.get(h.next)) {
                    for p in r.producers.iter().flatten() {
                        if !shim::fence_is_signaled(p.raw()) {
                            blocked = Some((ci, tmp_cons, Some(p.clone()), KeepReason::Replay));
                            continue 'cmds;
                        }
                        if shim::fence_error(p.raw()) < 0 { return Err(ECANCELED); }
                    }
                }
                let (fence, admitted_ticket) = 'retry: loop {
                    let prep_rgen = self.fw.reset_generation();
                    let prep_sleep_epoch = self.fw.sleep_epoch();
                    if !self.fw.is_healthy() { return Err(EIO); }
                    if self.vm.is_faulted() { return Err(EIO); }
                    let is_compute =
                        cmd.pkt_type == uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE as u16;
                    let mut render_layout: Option<SksmTargetLayout> = None;
                    let mut mesh_storage = 0u64;
                    let mut rend_pair = 0usize;
                    let mut classic_render = None;
                    if self.spec.is_classic() {
                        if is_compute {
                            if db.has_classic_render_pending() {
                                db.flush();
                            }
                            if scs.needed != 0 {
                                let have = self.vm.classic_scs_seeds();
                                if have == 0 { return Err(ENOMEM); }
                                if have < scs.needed { return Err(E2BIG); }
                            } else if !self.vm.classic_compute_ready() { return Err(ENOMEM); }
                        } else {
                            if cmd.has_timestamps && db.has_classic_render_pending() {
                                db.flush();
                            }
                            self.check_classic_render_target(&cmd.render)?;
                            if render_scs.needed != 0 {
                                let have = self.vm.classic_scs_render_seeds();
                                if have == 0 { return Err(ENOMEM); }
                                if have < render_scs.needed { return Err(E2BIG); }
                            }
                            match self.vm.lock_classic_render_noalloc(
                                &self.fw,
                                ring_prod.is_some(),
                                &mut g.classic_slot_since,
                                || db.flush(),
                            )? {
                                ClassicRenderLock::Locked(st, rgen) => {
                                    let state = (*st).as_ref().ok_or(ENODEV)?;
                                    let want = render_scs.needed != 0;
                                    if want && !self.vm.classic_scs_render_ready(
                                            render_scs.needed, state.pipe.pair_id,
                                        )? {
                                        self.vm.prepare_classic_scs_render(state.pipe.pair_id)?;
                                    }
                                    if state.pipe.scs_mode != want
                                        && state.stamp_slot.in_flight() > 0 {
                                        db.flush();
                                        blocked = Some((
                                            ci, tmp_cons, state.stamp_slot.latest_pending(),
                                            KeepReason::ClassicSlot,
                                        ));
                                        continue 'cmds;
                                    }
                                    classic_render = Some((st, rgen))
                                }
                                ClassicRenderLock::Kept(gate) => {
                                    db.flush();
                                    blocked = Some((ci, tmp_cons, gate, KeepReason::ClassicSlot));
                                    continue 'cmds;
                                }
                            }
                        }
                    } else if !is_compute {
                        let layout = self.sksm_target_layout(cmd);
                        if g.sksm_render.is_none() { return Err(ENOMEM); }
                        g.render_scratch_fp_valid = false;
                        // Replay bypasses placement only. submit_sksm_render rebuilds
                        // waits from the current generation's live fragment stamps.
                        if let Some(r) = head.as_ref().and_then(|h| h.replay.get(h.next)) {
                            if let Some(slot) = &r.sibling {
                                let sib = g.render_sibling.as_ref().ok_or(ENODEV)?;
                                if !core::ptr::eq(&*sib.slot, &**slot) { return Err(ENODEV); }
                                rend_pair = 1;
                            }
                        } else {
                            rend_pair = self.choose_sksm_render_pair(
                                &mut g, cmd, &layout, &cmds, ci, ring_prod.is_some(),
                                &mut unclaim_sibling,
                            )?;
                        }
                        let sr: &mut SksmRenderGraph = g.render_graph(rend_pair)?;
                        if !sr.targets.holds(&layout) { return Err(ENOMEM); }
                        if cmd.has_resources
                            && cmd.render_plan.mesh_class == resources::MESH_CLASS_TASK {
                            mesh_storage = sr.mesh_storage_register_noalloc()?;
                        }
                        render_layout = Some(layout);
                    }
                    if is_compute && !self.spec.is_classic() && g.sksm_compute.is_none() {
                        return Err(ENOMEM);
                    }
                    let comp_ch = if is_compute {
                        match select_sksm_compute_channel(
                            self.spec, cmd, !g.sksm_siblings.is_empty(), &g.comp_visibility,
                            |i| g.sksm_siblings.get(i).map(|sib| &*sib.slot),
                            || {
                                let bound = 1 + g.sksm_siblings.len();
                                let mut chans = [(0usize, 0u64); COMPUTE_CHANNELS_MAX];
                                chans[0] = (self.stamp_slot.in_flight(), g.comp_order[0]);
                                for (i, sib) in g.sksm_siblings.iter().enumerate() {
                                    chans[i + 1] = (sib.slot.in_flight(), g.comp_order[i + 1]);
                                }
                                pick_compute_channel(
                                    cmd, fw_waits.primary_pending(prep_rgen),
                                    self.stamp_slot.sustained(), &chans[..bound],
                                    ring_prod.is_some(), false,
                                ).unwrap_or(0)
                            },
                        ) {
                            ComputeChannelPick::Channel(ch) => ch,
                            ComputeChannelPick::VisibilityBarrier(f) => {
                                blocked = Some((ci, tmp_cons, Some(f), KeepReason::Barrier));
                                continue 'cmds;
                            }
                        }
                    } else { 0 };
                    let (comp_slot, comp_qid) = match comp_ch {
                        0 => (
                            self.stamp_slot.clone(),
                            g.sksm_compute.as_ref().map_or(self.qid(), |sc| sc.qid),
                        ),
                        ch => {
                            let sib = g.sksm_siblings.get(ch - 1).ok_or(ENODEV)?;
                            (sib.slot.clone(), sib.graph.qid)
                        }
                    };
                    let rend_slot = match rend_pair {
                        0 => self.render_stamp_slot.clone(),
                        _ => g.render_sibling.as_ref().ok_or(ENODEV)?.slot.clone(),
                    };
                    if !self.spec.is_classic() {
                        let (slot_ref, cap): (&StampSlot, usize) = if is_compute {
                            (&*comp_slot, SKSM_COMP_WINDOW)
                        } else {
                            (
                                &*rend_slot,
                                render_depth(self.spec.is_m5_family(), self.render_pairs),
                            )
                        };
                        if slot_ref.in_flight() >= cap {
                            if !self.fw.is_healthy() { return Err(EIO); }
                            if let Some(old_f) = slot_ref.oldest_pending() {
                                blocked = Some((ci, tmp_cons, Some(old_f), KeepReason::Window));
                                continue 'cmds;
                            }
                        }
                    }
                    let pool_retire = if self.spec.is_classic() {
                        None
                    } else if is_compute {
                        compute_pool_retire(
                            self.spec,
                            || self.compute_pool_need(cmd),
                            |need| {
                                g.comp_graph(comp_ch).map(|sc| sc.pool_covers_compute(cmd, need))
                            },
                            || comp_slot.latest_pending(),
                        )?
                    } else if self.spec.is_m5_family() {
                        let need = self.m5_render_need(cmd)?;
                        let sr = g.render_graph(rend_pair)?;
                        (!sr.plan_pool_holds(&need)).then(|| {
                            sr.plan_pool_used.then(|| rend_slot.latest_pending()).flatten()
                        })
                    } else if self.g17p_render_need()? != 0 {
                        let need = self.g17p_render_need()?;
                        let sr = g.render_graph(rend_pair)?;
                        (sr.g17p_pool_blocks() < need).then(|| {
                            sr.plan_pool_used.then(|| rend_slot.latest_pending()).flatten()
                        })
                    } else { None };
                    if let Some((gate, reason)) = pool_keep(ring_prod.is_some(), pool_retire) {
                        blocked = Some((ci, tmp_cons, gate, reason));
                        continue 'cmds;
                    }
                    let query_access = compute_needs_ts_barrier(true, cmd.compute.compute_flags);
                    if compute_needs_ts_barrier(is_compute, cmd.compute.compute_flags) {
                        if g.pending_render_ts {
                            match ts_barrier(
                                cmd.compute.prior_render != 0, &self.render_ts_writers_of(&g),
                            ) {
                                TsBarrier::Clear => g.pending_render_ts = false,
                                TsBarrier::Pass => {}
                                TsBarrier::Wait(rf) => {
                                    blocked = Some((ci, tmp_cons, Some(rf), KeepReason::TsBarrier));
                                    continue 'cmds;
                                }
                            }
                        }
                        if g.pending_comp_ts {
                            match ts_barrier(
                                cmd.compute.prior_compute != 0, &self.compute_ts_writers_of(&g),
                            ) {
                                TsBarrier::Clear => g.pending_comp_ts = false,
                                TsBarrier::Pass => {}
                                TsBarrier::Wait(cf) => {
                                    blocked = Some((ci, tmp_cons, Some(cf), KeepReason::TsBarrier));
                                    continue 'cmds;
                                }
                            }
                        }
                        if let Some(ff) = g.foreign_ts_writers.first_pending() {
                            blocked = Some((ci, tmp_cons, Some(ff), KeepReason::TsBarrier));
                            continue 'cmds;
                        }
                    }
                    let channel = if is_compute { comp_ch } else { rend_pair };
                    let can_fw_wait = if is_compute { self.spec.firmware_cross_waits() } else {
                        self.spec.firmware_render_cross_waits()
                    };
                    if self.spec.firmware_cross_waits() {
                        let settled =
                            can_fw_wait && fw_waits.settled(is_compute, channel, prep_rgen);
                        let g17p_own_qid = (!self.spec.is_m5_family() && is_compute)
                            .then(|| {
                                if self.spec.is_classic() {
                                    Some(self.event_id)
                                } else {
                                    g.sksm_compute.as_ref().map(|sc| sc.qid)
                                }
                            }).flatten();
                        let paired = !self.spec.is_m5_family() && !self.spec.is_classic()
                            && g.render_live.is_some();
                        let local_render = !self.spec.is_m5_family() && is_compute
                            && ring::render_target(cmd).is_some();
                        let primary = if self.spec.is_classic() {
                            local_render && self.vm.latest_classic_render_fence().is_some()
                        } else {
                            local_render && self.render_busy(&g, 0)
                        };
                        let sibling = local_render && paired && self.render_busy(&g, 1);
                        let representable = if self.spec.is_m5_family() {
                            true
                        } else if self.spec.is_classic() {
                            if fw_waits.is_taken(is_compute, channel, prep_rgen) {
                                true
                            } else {
                                let foreign = fw_waits.live_foreign_count(g17p_own_qid);
                                let has_own = is_compute
                                    && self.spec.shares_vm_compute_pipe()
                                    && g17p_own_qid
                                        .is_some_and(|qid| fw_waits.own_fence(qid).is_some());
                                classic_fw_wait_representable(
                                    is_compute, foreign, primary, has_own,
                                )
                            }
                        } else {
                            let foreign = fw_waits.live_foreign_count(g17p_own_qid);
                            g17p_fw_wait_representable(foreign, primary || sibling)
                            && (!paired || !fw_waits.has_pending() || if is_compute {
                                paired_waits_fit(
                                    usize::from(primary) + usize::from(sibling), foreign,
                                    g17p_own_qid.is_some_and(|qid| fw_waits.own_fence(qid).is_some()),
                                )
                            } else {
                                let (ta, fs) = ring::render_compute_targets(cmd);
                                paired_waits_fit(
                                    usize::from(self.render_busy(&g, 1 - rend_pair)), foreign,
                                    ta.max(fs).is_some() && self.stamp_slot.in_flight() != 0,
                                )
                            })
                        };
                        let host_ts_blocked = is_compute && query_access && fw_waits.has_host_ts();
                        if (!can_fw_wait && fw_waits.has_pending())
                            || (can_fw_wait && (!settled || !representable || host_ts_blocked)) {
                            let blocker = fw_waits.first_unsignalled().or_else(|| {
                                if is_compute {
                                    if self.spec.is_classic() {
                                        primary
                                            .then(|| self.vm.latest_classic_render_fence())
                                            .flatten()
                                    } else {
                                        primary.then(|| self.render_stamp_slot.latest_pending())
                                            .flatten()
                                            .or_else(|| {
                                                sibling.then(|| {
                                                    g.render_sibling.as_ref()
                                                        .and_then(|s| s.slot.latest_pending())
                                                }).flatten()
                                            })
                                    }
                                } else {
                                    let other = 1 - rend_pair;
                                    self.render_busy(&g, other).then(|| {
                                        if other == 0 {
                                            self.render_stamp_slot.latest_pending()
                                        } else {
                                            g.render_sibling.as_ref()
                                                .and_then(|s| s.slot.latest_pending())
                                        }
                                    }).flatten().or_else(|| self.latest_compute(&g))
                                }
                            });
                            blocked = Some((ci, tmp_cons, blocker, KeepReason::FwSettle));
                            continue 'cmds;
                        }
                        if can_fw_wait && fw_waits.has_host_ts()
                            && !g.foreign_ts_writers.can_record(fw_waits) {
                            let gate = g.foreign_ts_writers
                                .first_pending().or_else(|| fw_waits.first_host_ts_fence());
                            blocked = Some((ci, tmp_cons, gate, KeepReason::TsBarrier));
                            continue 'cmds;
                        }
                    }
                    let mut room;
                    let mut room2 = None;
                    let mut wn = None;
                    let mut wn_share = None;
                    let mut render_power = None;
                    let mut prior_render_bar = None;
                    let mut comp_pipe = None;
                    if self.spec.is_classic() {
                        if let Some(target) = ring::render_target(cmd) {
                            prior_render_bar = match g.render_log.through(target, 0) {
                                Through::Nothing => None,
                                Through::At(m) => self.vm.classic_render_barrier_through(
                                    m.stamp as u32, m.classic_target(), m.initbm,
                                ),
                                Through::Newest => self.vm.classic_render_barrier_info(),
                            };
                        }
                        let mut comp_wait_slot = None;
                        if is_compute {
                            // Held to the end of this pass: a queue that shares the pipe must
                            // not take the slot found free here, or publish in between.
                            let lease = &self.classic_compute.as_ref().ok_or(ENODEV)?.lease;
                            let pipe = comp_pipe.insert(lease.lock(|| db.flush()));
                            let pipe = pipe.as_deref_mut().ok_or(ENODEV)?;
                            if self.stamp_slot.in_flight() >= CL_WORK_SLOTS {
                                if !self.fw.is_healthy() { return Err(EIO); }
                                if let Some(old_f) = self.stamp_slot.oldest_pending() {
                                    blocked =
                                        Some((ci, tmp_cons, Some(old_f), KeepReason::Window));
                                    continue 'cmds;
                                }
                            }
                            if pipe.last_rgen != prep_rgen {
                                pipe.clear_slots();
                            } else if pipe.registered {
                                let cslot = (pipe.submitted as usize) % CL_WORK_SLOTS;
                                if !pipe.ring_slot_ready(cslot) {
                                    if !self.fw.is_healthy() { return Err(EIO); }
                                    if let Some(old_f) = self.stamp_slot.oldest_pending() {
                                        blocked = Some((
                                            ci, tmp_cons, Some(old_f), KeepReason::Window,
                                        ));
                                        continue 'cmds;
                                    }
                                    comp_wait_slot = Some(cslot);
                                }
                            }
                        }
                        let comp_pipe_ref = comp_wait_slot
                            .and_then(|s| Some((comp_pipe.as_ref()?.as_deref()?, s)));
                        let (first, second) = classic_room_rings(is_compute);
                        let (r, since) = self.await_fw(|| {
                                if let Some((p, cslot)) = comp_pipe_ref {
                                    if !p.ring_slot_ready(cslot) { return Ok(None); }
                                }
                                let Some(a) = self.fw.try_reserve_room(first, 1)? else {
                                    return Ok(None);
                                };
                                let Some(second) = second else { return Ok(Some((a, None))); };
                                Ok(self.fw.try_reserve_room(second, 1)?.map(|b| (a, Some(b))))
                            },
                            g.classic_room_since,
                            ring_prod.is_some(),
                            RING_ROOM_LIMIT_NS,
                            || EAGAIN,
                            &mut db,
                        );
                        g.classic_room_since = since;
                        match r? {
                            Awaited::Ready((r, r2)) => { room = Some(r); room2 = r2; }
                            Awaited::Pending(next_pass) => {
                                blocked = Some((ci, tmp_cons, next_pass, KeepReason::Room));
                                continue 'cmds;
                            }
                        }
                    } else {
                        if g.last_sksm_reset_gen != prep_rgen {
                            g.last_sksm_reset_gen = prep_rgen;
                            self.keep_surviving_kicks(&mut g);
                            let pairs = self.render_pairs;
                            g.forget_live(0, pairs);
                            g.forget_live(1, pairs);
                        }
                        if !self.spec.is_m5_family() {
                            if let Some(dep) =
                                self.g17p_missing_kick_wait(&g, cmd, is_compute, rend_pair)
                            {
                                if !shim::fence_is_signaled(dep.raw()) {
                                    blocked = Some((ci, tmp_cons, Some(dep), KeepReason::Replay));
                                    continue 'cmds;
                                }
                                if shim::fence_error(dep.raw()) < 0 {
                                    return Err(ECANCELED);
                                }
                            }
                            if replay.is_none() {
                                let target_slot = if is_compute { &comp_slot } else { &rend_slot };
                                if target_slot.has_recovery_cancelled() {
                                    if let Some(dep) = target_slot.latest_recovery_cancelled_fence()
                                    {
                                        if !shim::fence_is_signaled(dep.raw()) {
                                            blocked = Some((
                                                ci,
                                                tmp_cons,
                                                Some(dep),
                                                KeepReason::BehindEngine,
                                            ));
                                            continue 'cmds;
                                        }
                                    }
                                }
                            }
                        }
                        if is_compute {
                            let need = self.compute_pool_need(cmd)?;
                            let sc: &mut SksmComputeGraph = g.comp_graph(comp_ch)?;
                            if sc.bulk.is_none() || !sc.pool_covers_compute(cmd, need) {
                                return Err(ENOMEM);
                            }
                            if sc.last_reset_gen != prep_rgen {
                                sc.last_reset_gen = prep_rgen;
                                sc.fl_synced_rgen = sksm_render_pool_rgen_on_kick(
                                    sc.is_m5, sc.pool_used, sc.fl_synced_rgen, prep_rgen,
                                    || sc.freelist_counters_settled(),
                                );
                                sc.needs_reconfig = true;
                                sc.registered = None;
                                sc.started = 0;
                                sc.kick_parent.clear();
                            }
                            if sc.m5_install_end.is_some()
                                || (sc.is_m5
                                    && !self.spec.is_j813_forms()
                                    && (!sc.m5_installed || sc.needs_reconfig))
                            {
                                close_shared_wns(&mut render_wn, &mut compute_wn);
                            }
                            match self.install_m5_compute(
                                sc, &comp_slot, prep_rgen, wait_ms, ring_prod.is_some(), &mut db,
                            )? {
                                Install::Ready => {}
                                Install::Recovered => continue 'retry,
                                Install::Pending(next_pass) => {
                                    blocked = Some((ci, tmp_cons, next_pass, KeepReason::Build));
                                    continue 'cmds;
                                }
                            }
                            let dslot = (sc.submitted as usize) % sc.desc_slots;
                            let rslot = (sc.submitted as usize) % SKSM_COMP_REC_SLOTS;
                            if !sc.slot_consumed(dslot, rslot) {
                                close_shared_wns(&mut render_wn, &mut compute_wn);
                            }
                            let (consumed, since) = self.await_consumed(
                                || sc.slot_consumed(dslot, rslot), sc.consume_since,
                                ring_prod.is_some(), "comp_slot_reuse", comp_qid,
                                comp_slot.in_flight() as u32, &mut db,
                            );
                            sc.consume_since = since;
                            if let Awaited::Pending(next_pass) = consumed? {
                                blocked = Some((ci, tmp_cons, next_pass, KeepReason::Room));
                                continue 'cmds;
                            }
                            let query_access = cmd.compute.compute_flags
                                & uapi::drm_aurora_compute_flags_DRM_AURORA_COMPUTE_NO_QUERY_ACCESS
                                == 0;
                            if let Some(next) = acquire_sksm_wn_from(
                                &mut compute_wn, comp_ch, &mut render_wn, &self.fw, &self.vm,
                                sc.ctx.wn_words(), &mut sc.wn_since, prep_rgen, sc.ctx.va(),
                                query_access, ring_prod.is_some(), wait_ms, &mut db, &mut wn,
                                &mut wn_share,
                            )? {
                                blocked = Some((ci, tmp_cons, next, KeepReason::Room));
                                continue 'cmds;
                            }
                            let comp_ring = SubmitRing::Sksm(usize::from(self.policy.prio) * 3 + 2);
                            if let Some(r) = self.fw.try_reserve_room(comp_ring, 1)? {
                                sc.room_since = None;
                                room = Some(r);
                            } else {
                                drop(wn_share.take());
                                close_shared_wns(&mut render_wn, &mut compute_wn);
                                let (r, since) = self.await_room(
                                    comp_ring, 1, sc.room_since, ring_prod.is_some(), &mut db,
                                );
                                sc.room_since = since;
                                match r? {
                                    Awaited::Ready(r) => {
                                        if wn.is_none() { continue 'retry; }
                                        room = Some(r);
                                    }
                                    Awaited::Pending(next_pass) => {
                                        blocked = Some((ci, tmp_cons, next_pass, KeepReason::Room));
                                        continue 'cmds;
                                    }
                                }
                            }
                        } else {
                            let sr: &mut SksmRenderGraph = g.render_graph(rend_pair)?;
                            if sr.bulk.is_none() { return Err(ENOMEM); }
                            if sr.last_reset_gen != prep_rgen {
                                sr.last_reset_gen = prep_rgen;
                                sr.fl_synced_rgen = sksm_render_pool_rgen_on_kick(
                                    sr.is_m5, sr.plan_pool_used, sr.fl_synced_rgen, prep_rgen,
                                    || sr.freelist_counters_settled(),
                                );
                                sr.needs_reconfig = true;
                                sr.pb_initialized = false;
                                sr.registered = None;
                                sr.started = 0;
                                sr.aux_fb_dirty = [true; SKSM_RENDER_SLOTS_MAX];
                            }
                            if sr.is_m5 {
                                let need = self.m5_render_need(cmd)?;
                                if !sr.plan_pool_holds(&need) { return Err(ENOMEM); }
                            } else {
                                let need = self.g17p_render_need()?;
                                if need > sr.g17p_pool_blocks() { return Err(ENOMEM); }
                            }
                            if sr.m5_install_end.is_some()
                                || (sr.is_m5
                                    && !self.spec.is_j813_forms()
                                    && (!sr.m5_installed || sr.needs_reconfig))
                            {
                                close_shared_wns(&mut render_wn, &mut compute_wn);
                            }
                            match self.install_m5_render(
                                sr, &rend_slot, prep_rgen, wait_ms, ring_prod.is_some(), &mut db,
                            )? {
                                Install::Ready => {}
                                Install::Recovered => continue 'retry,
                                Install::Pending(next_pass) => {
                                    blocked = Some((ci, tmp_cons, next_pass, KeepReason::Build));
                                    continue 'cmds;
                                }
                            }
                            let rec_slot = (sr.submitted as usize) % SKSM_RENDER_REC_SLOTS;
                            if !sr.rec_consumed(rec_slot) {
                                close_shared_wns(&mut render_wn, &mut compute_wn);
                            }
                            let (consumed, since) = self.await_consumed(
                                || sr.rec_consumed(rec_slot), sr.consume_since, ring_prod.is_some(),
                                "rend_slot_reuse", sr.fs_qid, rend_slot.in_flight() as u32, &mut db,
                            );
                            sr.consume_since = since;
                            if let Awaited::Pending(next_pass) = consumed? {
                                blocked = Some((ci, tmp_cons, next_pass, KeepReason::Room));
                                continue 'cmds;
                            }
                            if let Some(next) = acquire_sksm_wn_from(
                                &mut render_wn, rend_pair, &mut compute_wn, &self.fw, &self.vm,
                                sr.ctx.wn_words(), &mut sr.wn_since, prep_rgen, sr.ctx.va(), false,
                                ring_prod.is_some(), wait_ms, &mut db, &mut wn, &mut wn_share,
                            )? {
                                blocked = Some((ci, tmp_cons, next, KeepReason::Room));
                                continue 'cmds;
                            }
                            let ring = usize::from(self.policy.prio) * 3;
                            let shared_ring = sksm_render_uses_shared_work_ring(sr.is_m5);
                            let try_render_room = || -> Result<Option<(RingRoom<'_>, Option<RingRoom<'_>>)>> {
                                if shared_ring {
                                    return Ok(self.fw
                                        .try_reserve_room(SubmitRing::Sksm(ring + 2), 2)?
                                        .map(|r| (r, None)));
                                }
                                let Some(ta) =
                                    self.fw.try_reserve_room(SubmitRing::Sksm(ring + 1), 1)?
                                else { return Ok(None); };
                                Ok(self.fw.try_reserve_room(SubmitRing::Sksm(ring), 1)?
                                    .map(|fs| (ta, Some(fs))))
                            };
                            if let Some((r, r2)) = try_render_room()? {
                                sr.room_since = None;
                                room = Some(r);
                                room2 = r2;
                            } else {
                                drop(wn_share.take());
                                close_shared_wns(&mut render_wn, &mut compute_wn);
                                let (r, since) = self.await_fw(
                                    try_render_room,
                                    sr.room_since,
                                    ring_prod.is_some(),
                                    RING_ROOM_LIMIT_NS,
                                    || EAGAIN,
                                    &mut db,
                                );
                                sr.room_since = since;
                                match r? {
                                    Awaited::Ready((r, r2)) => {
                                        if wn.is_none() { continue 'retry; }
                                        room = Some(r);
                                        room2 = r2;
                                    }
                                    Awaited::Pending(next_pass) => {
                                        blocked = Some((ci, tmp_cons, next_pass, KeepReason::Room));
                                        continue 'cmds;
                                    }
                                }
                            }
                            let cur_sleep_epoch = self.fw.sleep_epoch();
                            if sr.registered_sleep_epoch != cur_sleep_epoch {
                                sr.registered = None;
                                sr.registered_sleep_epoch = cur_sleep_epoch;
                            }
                            if !sr.is_m5 && !sr.is_v26b123 {
                                let waits = g17p_render_power_waits(
                                    sr.registered, self.policy.prio,
                                    self.fw.render_power_release_pending(),
                                );
                                if prepare_on_worker(!waits, ring_prod.is_some()) {
                                    blocked = Some((ci, tmp_cons, None, KeepReason::Build));
                                    continue 'cmds;
                                }
                                if sr.registered != Some(self.policy.prio) {
                                    drop(wn_share.take());
                                    close_shared_wns(&mut render_wn, &mut compute_wn);
                                    db.flush();
                                    render_power = Some(self.fw.hold_render_power()?);
                                    if wn.is_none() {
                                        if let Some(next) = acquire_sksm_wn_from(
                                            &mut render_wn, rend_pair, &mut compute_wn, &self.fw,
                                            &self.vm, sr.ctx.wn_words(), &mut sr.wn_since,
                                            prep_rgen, sr.ctx.va(), false, ring_prod.is_some(),
                                            wait_ms, &mut db, &mut wn, &mut wn_share,
                                        )? {
                                            blocked = Some((ci, tmp_cons, next, KeepReason::Room));
                                            continue 'cmds;
                                        }
                                    }
                                } else if waits {
                                    drop(wn_share.take());
                                    close_shared_wns(&mut render_wn, &mut compute_wn);
                                    db.flush();
                                    self.fw.retry_render_power_release();
                                    if wn.is_none() {
                                        if let Some(next) = acquire_sksm_wn_from(
                                            &mut render_wn, rend_pair, &mut compute_wn, &self.fw,
                                            &self.vm, sr.ctx.wn_words(), &mut sr.wn_since,
                                            prep_rgen, sr.ctx.va(), false, ring_prod.is_some(),
                                            wait_ms, &mut db, &mut wn, &mut wn_share,
                                        )? {
                                            blocked = Some((ci, tmp_cons, next, KeepReason::Room));
                                            continue 'cmds;
                                        }
                                    }
                                }
                            }
                        }
                    }
                    let mut stamp_prep: StampPrep = if let Some((f, n, w)) = replay.as_ref() {
                        let slot = if is_compute { &comp_slot } else { &rend_slot };
                        slot.prepare_replay(f, is_compute, n.saturating_add(1), *w)
                    } else {
                        let prep = if is_compute {
                            comp_slot.prepare_reserved(true, &mut plan.fences)
                        } else if self.spec.is_classic() {
                            classic_render.as_ref().and_then(|(st, _)| st.as_ref()).ok_or(ENODEV)?
                                .stamp_slot.prepare_reserved(false, &mut plan.fences)
                        } else { rend_slot.prepare_reserved(false, &mut plan.fences) };
                        match prep {
                            Ok(p) => p,
                            Err(e) => {
                                if ring_prod.is_none() && e == ENOMEM { stamp_nowait_oom = true; }
                                drop(wn_share.take());
                                close_shared_wns(&mut render_wn, &mut compute_wn);
                                db.flush();
                                return Err(e);
                            }
                        }
                    };
                    stamp_prep.barriers = ring::barrier_bits(cmd);
                    let isolated = is_compute && classic_compute_isolated(cmd, scs);
                    // Keep the doorbell policy for builds even when they can share the engine.
                    let classic_rt = isolated || (is_compute && cmd.compute.compute_flags
                        & uapi::drm_aurora_compute_flags_DRM_AURORA_COMPUTE_AS_BUILD != 0);
                    let mut _manager_freed: Option<Arc<crate::vm::ClassicScsFw>> = None;
                    let mut classic_guard = if self.spec.is_classic() {
                        let turn = crate::fw::ClassicTurn {
                            queue: self.id,
                            prio: self.policy.prio,
                        };
                        let claim = if is_compute {
                            let pipe = self.stamp_slot.fence_context();
                            match self.fw.classic_begin_compute(
                                self.vm.id, pipe, turn, isolated,
                                self.classic_compute.as_ref().map_or(0, |c| c.owner.ewma_us()),
                            ) {
                                Ok(c) => c,
                                Err(e) => {
                                    if e == ENOMEM && head.is_some() { stamp_nowait_oom = true; }
                                    return Err(e);
                                }
                            }
                        } else {
                            let mesh = cmd.render.render_flags
                                & uapi::drm_aurora_render_flags_DRM_AURORA_RENDER_MESH_OUTPUT != 0;
                            let want_scs = render_scs.needed != 0;
                            let initbm = classic_render.as_ref().is_some_and(|(st, rgen)| {
                                st.as_ref().is_some_and(|st| {
                                    st.pipe.pool.as_deref().is_some_and(|rp| {
                                        Vm::classic_render_initbm(
                                            rp,
                                            self.vm.id,
                                            *rgen,
                                            st.pipe.scs_mode != want_scs,
                                            want_scs
                                                .then(|| self.vm.classic_scs_render_submitted()),
                                        )
                                    })
                                })
                            });
                            match self.fw.classic_begin_render(self.vm.id, mesh, initbm, turn) {
                                Ok(c) => c,
                                Err(e) => {
                                    if e == ENOMEM && head.is_some() { stamp_nowait_oom = true; }
                                    return Err(e);
                                }
                            }
                        };
                        match claim {
                            ClassicClaim::Held(guard) => Some(guard),
                            ClassicClaim::Blocked(f) => {
                                db.flush();
                                classic_engine_parked = true;
                                blocked = Some((ci, tmp_cons, f, KeepReason::ClassicSlot));
                                continue 'cmds;
                            }
                        }
                    } else { None };
                    let mut admitted_ticket: Option<Ticket> = None;
                    let exclusive = cmd.traces_rays() || (!is_compute && cmd.render.render_flags
                                & uapi::drm_aurora_render_flags_DRM_AURORA_RENDER_MESH_OUTPUT != 0);
                    if (exclusive || is_compute) && self.spec.sched_tier
                            == uapi::drm_aurora_sched_tier_DRM_AURORA_TIER_SKSM_HAL200 {
                        let lane = self.lane(cmd);
                        let mut ticket = g.mesh_ticket.get_mut(lane).and_then(Option::take)
                            .and_then(|(end, t)| (end == cmd.end_cons).then_some(t));
                        let mut mesh_flushed = false;
                        let admitted = self.fw.admit_mesh(
                            self.vm.id, exclusive, &mut ticket, wait_ms, ring_prod.is_some(),
                            || {
                                mesh_flushed = true;
                                drop(wn_share.take());
                                close_shared_wns(&mut render_wn, &mut compute_wn);
                                db.flush();
                            },
                        );
                        match admitted {
                            Ok(MeshAdmission::Behind(f)) => {
                                if let Some(slot) = g.mesh_ticket.get_mut(lane) {
                                    *slot = ticket.map(|t| (cmd.end_cons, t));
                                }
                                blocked = Some((ci, tmp_cons, f, KeepReason::Room));
                                continue 'cmds;
                            }
                            Ok(MeshAdmission::Admitted) => {
                                if mesh_flushed && wn.is_none() {
                                    if let Some(slot) = g.mesh_ticket.get_mut(lane) {
                                        *slot = ticket.map(|t| (cmd.end_cons, t));
                                    }
                                    continue 'retry;
                                }
                                admitted_ticket = ticket;
                            }
                            Err(e) => {
                                /* Keep a retryable worker's place in line; `prune_mesh_tickets`
                                 * drops it if this command is not requeued at the backlog head. */
                                if let Some(slot) = g.mesh_ticket.get_mut(lane) {
                                    *slot = ticket.map(|t| (cmd.end_cons, t));
                                }
                                if e == ENOMEM && head.is_some() { stamp_nowait_oom = true; }
                                return Err(e);
                            }
                        }
                    }
                    let mut gate_flushed = false;
                    let Some(_kick_guard) = db.kick_gate_with(ring_prod.is_some(), || {
                        gate_flushed = true;
                        drop(wn_share.take());
                        close_shared_wns(&mut render_wn, &mut compute_wn);
                    })? else {
                        blocked = Some((ci, tmp_cons, None, KeepReason::FwSettle));
                        continue 'cmds;
                    };
                    if gate_flushed && !self.spec.is_classic() && wn.is_none() {
                        if let Some(t) = admitted_ticket.take() {
                            if let Some(slot) = g.mesh_ticket.get_mut(self.lane(cmd)) {
                                *slot = Some((cmd.end_cons, t));
                            }
                        }
                        continue 'retry;
                    }
                    if !self.fw.is_healthy() { return Err(EIO); }
                    if self.vm.is_faulted() { return Err(EIO); }
                    /*
                     * A restart after a system sleep advances only the sleep epoch. A submission
                     * that waited at the gate through one has to register its queue again.
                     */
                    if self.fw.reset_generation() != prep_rgen
                        || self.fw.sleep_epoch() != prep_sleep_epoch
                    {
                        drop(wn_share.take());
                        close_shared_wns(&mut render_wn, &mut compute_wn);
                        db.flush();
                        clpc_poked = false;
                        continue 'retry;
                    }
                    if !clpc_poked {
                        self.fw.poke_clpc();
                        clpc_poked = true;
                    }
                    let has_replay = replay.is_some();
                    let rings_before = db.rings();
                    let fence = if is_compute {
                        if self.spec.is_classic() {
                            let compute = self.classic_compute.as_ref().ok_or(ENODEV)?;
                            let pipe = comp_pipe.as_mut().and_then(|p| p.as_deref_mut());
                            match self.submit_classic_compute(
                                &mut g, compute, pipe.ok_or(ENODEV)?, &mut db, &mut head,
                                prepared_ts, fw_waits, cmd, &cmds, ci,
                                &mut stamp_prep, &mut room, scs, classic_guard.take(),
                                prior_render_bar, channel, can_fw_wait, prep_rgen, is_g15_abi,
                                drained, long, classic_rt, has_replay, &mut _manager_freed,
                            )? {
                                ClassicComputeOutcome::Submitted(f) => f,
                                ClassicComputeOutcome::Blocked(blocker) => {
                                    blocked = Some((
                                        ci, tmp_cons, Some(blocker), KeepReason::FwSettle,
                                    ));
                                    continue 'cmds;
                                }
                            }
                        } else {
                            self.submit_sksm_compute(
                                &mut g, &mut db, &mut head, prepared_ts, fw_waits, cmd, &cmds, ci,
                                &mut stamp_prep, &mut room, &comp_slot, comp_ch, comp_qid, wn,
                                wn_share, &mut compute_wn, prep_rgen, drained, long, has_replay,
                            )?
                        }
                    } else if self.spec.is_classic() {
                        match self.submit_classic_render(
                            &mut g, &mut db, &mut head, prepared_ts, fw_waits, cmd, &cmds, ci,
                            &mut stamp_prep, &mut room, &mut room2, classic_render.take(),
                            classic_guard.take(), render_scs, channel, can_fw_wait, is_g15_abi,
                            drained, long, has_replay, &mut _manager_freed,
                        )? {
                            ClassicRenderOutcome::Submitted(f) => f,
                            ClassicRenderOutcome::Blocked(blocker) => {
                                blocked = Some((
                                    ci, tmp_cons, Some(blocker), KeepReason::FwSettle,
                                ));
                                continue 'cmds;
                            }
                        }
                    } else {
                        self.submit_sksm_render(
                            &mut g, &mut db, &mut head, prepared_ts, fw_waits, cmd,
                            &cmds, ci, &mut stamp_prep, &mut room, &mut room2, &rend_slot,
                            rend_pair, wn, wn_share, &mut render_wn, &mut render_power,
                            render_layout, mesh_storage, prep_rgen, drained, long, has_replay,
                        )?
                    };
                    if !self.spec.is_classic()
                        && should_close_shared_wns_after_submit(
                            rings_before, db.rings(), db.is_pending(),
                        )
                    {
                        close_shared_wns(&mut render_wn, &mut compute_wn);
                    }
                    if !self.fw.is_healthy() && (is_compute || !self.spec.is_classic()) {
                        if is_compute {
                            comp_slot.abort_all(EIO);
                        } else { rend_slot.abort_all(EIO); }
                    }
                    break 'retry (fence, admitted_ticket);
                };
                if let Some(ticket) = admitted_ticket {
                    ticket.commit(&fence);
                }
                last_fence = Some(fence);
                clpc_submitted = clpc_submitted.saturating_add(1);
                if let Some(h) = head.as_mut() { h.next += 1; continue; }
                kick_index += 1;
                g.took(cmd);
                g.advance_cons(cmd.end_cons);
            }
            if !drained && (blocked.is_some() || !db.has_classic_render_pending()) {
                close_shared_wns(&mut render_wn, &mut compute_wn);
                db.flush();
            }
            if let Some(b) = blocked.take() {
                if head.is_some() { blocked = Some(b); return Err(EAGAIN); }
                close_shared_wns(&mut render_wn, &mut compute_wn);
                db.flush();
                self.plan_blocked(plan, &mut g, &cmds, b, &mut kick_index)?;
            }
            g.advance_cons(tmp_cons);
            if drained {
                if share_backlog {
                    if let Some(h_ref) = head.as_ref() {
                        let open_has_outputs = if h_ref.lane == LANE_RENDER {
                            render_wn.iter().any(SharedWn::has_outputs)
                        } else {
                            compute_wn.iter().any(SharedWn::has_outputs)
                        };
                        if self.chain_completed_backlog(
                            &mut g, &mut completed_batch, &mut head, fw_waits, db.is_pending(),
                            open_has_outputs,
                        ) {
                            kick_long = false;
                            continue;
                        }
                    }
                }
                return Ok(());
            }
        })();
        if clpc_submitted > 1 {
            self.fw.note_clpc_submissions(clpc_submitted - 1);
        }
        drop(render_wn);
        drop(compute_wn);
        if res.is_err() || !plan.is_empty() { db.flush(); }
        let mut kept: Option<Result<Fence>> = None;
        let mut requeued: Option<Next> = None;
        let res = match res {
            Err(e)
                if ring_prod.is_some() && head.is_none() && !plan.is_empty()
                    && [EAGAIN, EINTR, ERESTARTSYS, ETIMEDOUT].contains(&e) => {
                plan.held = [true; LANES];
                match scratch.as_deref_mut() {
                    Some(s) if use_predecoded => {
                        if let Some(rem) = s.decoded.cmds.get_mut(kick_index..) {
                            self.plan_decoded(
                                plan, &mut g, rem, prod_bytes, (KeepReason::Room, &mut kick_index),
                            )
                        } else { Err(EINVAL) }
                    }
                    Some(s) => {
                        let cons = g.cons_bytes;
                        self.plan_ring(
                            plan, &mut g, (cons, prod_bytes), (KeepReason::Room, &mut kick_index),
                            ring_view, ring_mask, &render_limits, compute_resources.as_ref(),
                            pkt_buf, &mut s.cmd,
                        )
                    }
                    None => Err(EINVAL),
                }
            }
            other => other,
        };
        let deferring = blocked.is_some()
            || head.is_some()
            || !completed_batch.is_empty()
            || fw_waits.adopted
            || !plan.is_empty();
        if deferring {
            if let Some((_, _, blocker, reason)) = blocked.take() {
                if let Some(mut h) = head.take() {
                    if blocker.is_some() || reason == KeepReason::Replay {
                        self.trace_keep(h.cmds.get(h.next), (reason, h.next), blocker.as_ref());
                    }
                    let other = g.backlog.get(h.lane ^ 1).is_some_and(|b| !b.is_empty());
                    let advanced_replay = replay_from.is_some() && h.lane == LANE_COMPUTE
                        && last_fence.is_some() && !g.backlog[LANE_RENDER].is_empty();
                    if self.spec.is_classic() && !classic_engine_parked {
                        self.fw.classic_forget_waiter(self.id);
                    }
                    requeued = Some(blocked_next(
                        blocker.as_ref(), reason, other || advanced_replay,
                    ));
                    h.gate_fails = blocker.is_some() && reason == KeepReason::Replay;
                    h.gate = blocker;
                    Self::requeue_boxed(&mut g, h);
                }
            } else if ring_prod.is_some()
                && head.is_none()
                && res.is_ok()
                && (!plan.is_empty() || fw_waits.untaken())
            {
                if plan.is_empty() { db.flush(); }
                kept = Some(self.keep_suffix(
                    &mut g, plan, kick_index, prepared_ts, fw_waits, kick_no_query_access, out,
                ));
            }
        }
        if ring_prod.is_some() && head.is_none() && last_fence.is_none()
            && (res.is_err() || kept.as_ref().is_some_and(Result::is_err)) {
            g.ring_renders = kick_start_renders;
            g.ring_computes = kick_start_computes;
            g.advance_cons(kick_start_cons);
        }
        if !use_predecoded {
            cmds_buf.clear();
            g.cmds_scratch = cmds_buf;
        }
        if share_backlog && completed_batch.is_empty() {
            g.completed_backlog = core::mem::take(&mut completed_batch);
        }
        if let Err(e) = res.as_ref() {
            if [EAGAIN, EINTR, ERESTARTSYS, ETIMEDOUT].contains(e) {
                if let Some(h) = head.take() {
                    Self::requeue_boxed(&mut g, h);
                    requeued = Some(Next::Retry);
                }
            }
        }
        let last_was_compute = g.last_was_compute;
        if deferring {
            let finish = |g, db: &mut _| {
                finish_backlog_pass(g, db, last_fence.is_some(), || {
                    self.fw.arm_progress_watchdog();
                });
                if unclaim_sibling { self.unclaim_render_sibling_if_unclaimed(); }
            };
            if let Some(next) = requeued {
                g.prune_mesh_tickets();
                finish(g, &mut db);
                if !completed_batch.is_empty() {
                    self.finish_completed_backlog(completed_batch);
                }
                return Ok(next);
            }
            if let Some(mut h) = head.take() {
                if matches!(res, Err(ENOMEM)) && stamp_nowait_oom && h.nowait_retries < 4 {
                    h.nowait_retries += 1;
                    Self::requeue_boxed(&mut g, h);
                    g.prune_mesh_tickets();
                    finish(g, &mut db);
                    if !completed_batch.is_empty() {
                        self.finish_completed_backlog(completed_batch);
                    }
                    if self.spec.is_classic() {
                        self.fw.classic_forget_waiter(self.id);
                    }
                    return Ok(Next::Later);
                }
                g.part_ended(&h);
                g.prune_mesh_tickets();
                finish(g, &mut db);
                if self.spec.is_classic() && res.is_err() {
                    self.fw.classic_forget_waiter(self.id);
                }
                if !completed_batch.is_empty() {
                    self.finish_deferred_and_batch(completed_batch, h, res.err());
                } else {
                    self.finish_deferred_boxed(h, res.err());
                }
                return Ok(Next::Done);
            }
            if !completed_batch.is_empty() {
                g.prune_mesh_tickets();
                finish(g, &mut db);
                self.finish_completed_backlog(completed_batch);
                return Ok(Next::Done);
            }
        }
        if kept.is_none() && res.is_ok() {
            if let Some(sc) = scratch.as_deref_mut() {
                self.capture_pending(&mut g, &mut sc.pending_fences);
            }
        }
        g.prune_mesh_tickets();
        unlock_then_ring(g, &mut db);
        if unclaim_sibling { self.unclaim_render_sibling_if_unclaimed(); }
        if let Some(kept) = kept {
            if self.spec.is_classic() && kept.is_err() {
                self.fw.classic_forget_waiter(self.id);
            }
            return self.kept_outputs(kept, resumed || last_fence.is_some(), outputs, out);
        }
        if let Err(e) = res {
            if self.spec.is_classic() {
                self.fw.classic_forget_waiter(self.id);
            }
            let e = if e == ETIMEDOUT { EAGAIN } else { e };
            return self.kick_failed(e, resumed || last_fence.is_some(), outputs, out)
                .map(|()| Next::Done);
        }
        let pre_pending = scratch.as_deref_mut().map(|sc| &mut sc.pending_fences);
        self.kick_outputs(last_fence, last_was_compute, outputs, out, pre_pending)
    }
    #[inline(never)]
    fn capture_pending(&self, g: &mut QueueInner, dst: &mut PendingFences) {
        dst.capture(
            self.compute_pending_of(g),
            self.render_pending_of(g),
            g.foreign_ts_writers.snapshot_pending(),
        );
    }
    // Keep the pending fences and leaf arrays off the submission loop's stack frame.
    #[inline(never)]
    pub(super) fn kick_outputs(
        &self, last_fence: Option<Fence>, last_was_compute: bool, outputs: &mut KickOutputs,
        out: &mut OutFenceLease<'_>, pre_pending: Option<&mut PendingFences>,
    ) -> Result<Next> {
        outputs.published = false;
        if last_fence.is_some() { self.fw.arm_progress_watchdog(); }
        let (mut pending, mut rend, foreign) = pre_pending
            .and_then(PendingFences::take)
            .unwrap_or_else(|| self.pending());
        match last_fence {
            Some(lf) if last_was_compute => {
                if pending.iter().all(Option::is_none) { pending[0] = Some(lf); }
            }
            Some(lf) => {
                if rend.iter().all(Option::is_none) { rend[0] = Some(lf); }
            }
            None => {}
        }
        let compute_only = pending.iter().any(Option::is_some)
            && rend.iter().all(Option::is_none)
            && foreign.iter().all(Option::is_none);
        let mut all: [Option<Fence>; OUT_LEAVES] = [const { None }; OUT_LEAVES];
        for (a, p) in all.iter_mut().zip(core::iter::Iterator::chain(
            core::iter::Iterator::chain(pending.into_iter(), rend), foreign,
        )) {
            *a = p;
        }
        let mut leaves = [core::ptr::null_mut(); OUT_LEAVES];
        let mut n = 0;
        for f in all.iter().flatten() {
            leaves[n] = f.raw();
            n += 1;
        }
        let final_fence = match n {
            0 => shim::fence_stub(),
            1 => all.into_iter().flatten().next().unwrap_or_else(shim::fence_stub),
            _ => {
                let Some(of) = out.fence.take() else {
                    return self.kick_failed(EIO, true, outputs, out).map(|()| Next::Done);
                };
                of.arm(&leaves[..n], None)
            }
        };
        let track_waiters = self.spec.is_m5_family() && n != 0;
        let extra_out = if track_waiters && n == 1 && outputs.anchor.is_none() {
            out.fence.take()
        } else {
            None
        };
        outputs.attach(
            final_fence, Some(&self.progress_timeline), track_waiters, compute_only, extra_out,
        )?;
        Ok(Next::Done)
    }

    #[inline(never)]
    pub(super) fn kick_failed(
        &self, e: Error, published: bool, outputs: &mut KickOutputs, out: &mut OutFenceLease<'_>,
    ) -> Result {
        if published { self.fw.arm_progress_watchdog(); }
        if retry_kick(e) { outputs.published = published; return Err(e); }
        outputs.published = false;
        let refusal = e == ENOMEM || e == ENOSPC;
        if refusal && !published { return Err(e); }
        let failed = self.failed_fence(published, out);
        outputs.attach(failed, Some(&self.progress_timeline), false, false, None)?;
        Err(if refusal { EIO } else { e })
    }
    pub(super) fn failed_fence(&self, published: bool, out: &mut OutFenceLease<'_>) -> Fence {
        if !published { return self.failed.clone(); }
        let (comp, rend, foreign) = self.pending();
        let Some(of) = out.fence.take() else { return self.failed.clone(); };
        let mut leaves = [core::ptr::null_mut(); OUT_LEAVES];
        for (leaf, f) in leaves.iter_mut().zip(core::iter::Iterator::chain(
            core::iter::Iterator::chain(comp.iter(), rend.iter()), foreign.iter(),
        )) {
            *leaf = f.as_ref().map_or(core::ptr::null_mut(), |f| f.raw());
        }
        of.arm(&leaves, Some(EIO))
    }
}
