// SPDX-License-Identifier: GPL-2.0-only

//! Per-queue submission runtime with zero cross-queue locking, transactional
//! pre-commit refusal, shared-memory ring ingestion, syncobj wait/signal
//! management, and direct Classic 27.2 / SKSM hardware dispatch.

use core::mem::MaybeUninit;
use core::sync::atomic::{AtomicBool, AtomicU32, AtomicU64, AtomicUsize, Ordering};
use kernel::alloc::kvec::{InsertError, PushError};
use kernel::bindings;
use kernel::device::{Bound, Device};
use kernel::dma_fence::{Fence, FenceChain, RawDmaFence};
use kernel::drm::gem::{BaseObject, IntoGEMObject};
use kernel::drm::syncobj::SyncObj;
use kernel::prelude::*;
use kernel::sync::aref::ARef;
use kernel::sync::{new_condvar, new_mutex, Arc, CondVar, CondVarTimeoutResult, Mutex};
use kernel::time::{delay::fsleep, Delta, Instant, Monotonic};
use kernel::uapi;

use crate::abi::{put_u32, put_u64};
use crate::admission::Ticket;
use crate::chip::{ChipSpec, DEFAULT_RING_BYTES, MAX_RING_BYTES, MIN_RING_BYTES, PAGE_SIZE};
use crate::cmd::{
    self, ClassicGeometry, ClassicPassRefs, ClassicRenderRefs, ComputeEncodeParams, SksmComputeArgs,
    SksmPolicy, SksmRenderArgs, SKSM_G17P_COMPUTE_BLOCKS, SKSM_G17P_RENDER_BLOCKS,
    SKSM_ITEM_RING_ENTRIES, SKSM_PB_FIRST_SCENE, SKSM_PB_SCENES,
};
use crate::driver::AuroraDrmDevice;
use crate::fence::{
    self, ComputeOwner, EngineTime, FwSource, FwTimes, Parked, ReplayDecision, SetMember,
    StampMemory, StampPrep, StampSlot, TimestampWrite, TsDropNode,
};
use crate::file::{AuroraFile, FileQuota, QuotaClaim, QuotaKind};
use crate::fw::{
    ClassicClaim, ClassicCompPipe, Firmware, FwObj, IdleFlEntry, KickGateGuard, MeshAdmission,
    PooledGraph,
    RingRoom, SubmitRing, CL_FW_STAMP_OFF, CL_NOTIFIER_OFF, CL_QINFO_OFF, CL_QSTATE_OFF,
    CL_RING_OFF, CL_R_FS_FW_STAMP_OFF, CL_R_FS_NOTIFIER_OFF, CL_R_FS_QINFO_OFF, CL_R_FS_QSTATE_OFF,
    CL_R_FS_RING_OFF, CL_R_FS_USER_STAMP_OFF, CL_R_TA_FW_STAMP_OFF, CL_R_TA_NOTIFIER_OFF,
    CL_R_TA_QINFO_OFF, CL_R_TA_QSTATE_OFF, CL_R_TA_RING_OFF, CL_R_TA_USER_STAMP_OFF,
    CL_R_THRESHOLD_OFF, CL_R_WORK_SLOT_STRIDE, CL_THRESHOLD_OFF, CL_USER_STAMP_OFF, CL_WORK_SLOTS,
    CL_WORK_SLOT_STRIDE, SKSM_GRAPH_IDLE_SHRINK,
};
use crate::gem::{self, AuroraBo};
use crate::hal400;
use crate::qos::QosOwner;
use crate::resources::{self, M5Policy, PoolGeometry, DEFAULT_POOL_BLOCKS};
use crate::ring::{self, DecodedCmd};
use crate::shim::{self, PinnedPages};
use crate::target::{
    target_arena_end, target_arena_start, tvb, GrownObj, SksmTargetLayout, SksmTargets,
    TakenTargets, TpcGeometry, DEFAULT_RECORD_STRIDE,
};
use crate::template;
use crate::vm::{
    ClassicComputeLease, ClassicRenderLock, QueueAttach, Vm, WnLease, CLASSIC_RENDER_SLOTS,
    CLASSIC_TILEMAP_BYTES, CLASSIC_TPC_BYTES, M5_CANONICAL_RESV_END,
};

const MAX_IN_SYNCS: usize = 2048;
const MAX_OUT_SYNCS: usize = 2048;
const KICK_BATCH: usize = 32;
pub(crate) const FW_WAITS: usize = 8;
const DEP_COMPLETION: u64 = 1;
const DEP_TILING_BARRIER: u64 = 2;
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

fn sksm_compute_watch(qid: u32, is_m5: bool, ctx: &Arc<SksmContext>) -> crate::fw::ProgressWatch {
    crate::fw::ProgressWatch {
        timeout_ms: 0, tiling_stamp_cpu: 0, unit: qid,
        sksm: Some(crate::fw::SksmWatch { render: false, kill_ctx: is_m5.then(|| ctx.clone()) }),
    }
}

fn sksm_render_watch(graph: &SksmRenderGraph) -> crate::fw::ProgressWatch {
    crate::fw::ProgressWatch {
        timeout_ms: 0,
        tiling_stamp_cpu: if graph.is_m5 {
            graph.ta_support.cpu as usize + SKSM_SUPPORT_STAMP_OFF
        } else { 0 },
        unit: graph.fs_qid,
        sksm: Some(crate::fw::SksmWatch { render: true, kill_ctx: None }),
    }
}

pub(crate) struct FwWaits {
    srcs: [Option<FwSource>; FW_WAITS],
    fences: [Option<Fence>; FW_WAITS],
    taken: [u8; 2],
    generation: u64,
    adopted: bool,
    has_host_ts: bool,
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
    fn primary_pending(&self, rgen: u64) -> bool {
        self.adopted && (self.generation != rgen || self.taken[0] & 1 == 0)
            && self.srcs.iter().any(Option::is_some)
    }
    fn drain_into(&mut self, waits: &mut KVec<Fence>) -> Result {
        if !self.adopted { return Ok(()); }
        let count = self.fences.iter().flatten().count();
        waits.reserve(count, GFP_KERNEL)?;
        for f in self.fences.iter_mut() {
            if let Some(f) = f.take() { let _ = waits.push_within_capacity(f); }
        }
        self.clear();
        Ok(())
    }
    fn clear(&mut self) {
        self.srcs = [None; FW_WAITS];
        self.fences = [const { None }; FW_WAITS];
        self.taken = [0; 2];
        self.adopted = false;
        self.has_host_ts = false;
    }
}

pub(crate) const FOREIGN_TS_MAX: usize = 3;

pub(crate) struct ForeignTsWriters {
    fences: [Option<Fence>; FOREIGN_TS_MAX],
}

impl ForeignTsWriters {
    pub(crate) const fn new() -> Self {
        Self { fences: [const { None }; FOREIGN_TS_MAX] }
    }
    fn prune(&mut self) {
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
    fn insert(&mut self, f: &Fence) {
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

fn drop_signalled(fences: &mut KVec<Fence>, failed: &mut bool) {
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
fn paired_waits_fit(local: usize, foreign: usize, own: bool) -> bool {
    local + foreign + usize::from(own) <= 2
}

#[allow(clippy::too_many_arguments)]
fn collect_non_m5_render_producers(
    comp_slot: &StampSlot,
    other_slot: Option<&StampSlot>,
    fw_waits: &FwWaits,
    rend_slot: &StampSlot,
    paired_hal200: bool,
    stamp_val: u64,
    producer: Option<Fence>,
    other_stamp: Option<u64>,
) -> [Option<Fence>; 2] {
    if let Some(p) = producer.as_ref() {
        comp_slot.note_firmware_consumer(p);
        rend_slot.set_producer(stamp_val, p);
    }
    let mut saved = [producer, None];
    if paired_hal200 {
        if let (Some(slot), Some(stamp)) = (other_slot, other_stamp) {
            if let Some(p) = slot.pending_fence(stamp) {
                slot.note_firmware_consumer(&p);
                rend_slot.set_producer(stamp_val, &p);
                saved[1] = Some(p);
            }
        }
    }
    if let Some(p) = fw_waits.first_foreign_fence(None) {
        rend_slot.set_producer(stamp_val, &p);
        if !saved.iter().flatten().any(|s| s.raw() == p.raw()) {
            if let Some(dst) = saved.iter_mut().find(|slot| slot.is_none()) {
                *dst = Some(p);
            }
        }
    }
    saved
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

const SKSM_COMP_WINDOW: usize = 64;
const SKSM_COMP_DESC_SLOTS: usize = SKSM_COMP_WINDOW;
const SKSM_COMP_REC_SLOTS: usize = 64;
const SKSM_COMP_DESC_STRIDE: usize = 0x4000;
const SKSM_COMP_REC_STRIDE: usize = 0x2000;
pub(crate) const SKSM_COMP_PRED_OFF: usize = 0x400;
pub(crate) const SKSM_COMP_ANN_OFF: usize = 0x800;
pub(crate) const SKSM_QUEUE_CONFIG_BYTES: usize = 0xc0;
pub(crate) const SKSM_COMP_CFG_STRIDE: usize = 0x1000;
pub(crate) const SKSM_COMP_CFG_BYTES: usize = SKSM_COMP_REC_SLOTS * SKSM_COMP_CFG_STRIDE;
const _: () = assert!(
    SKSM_QUEUE_CONFIG_BYTES <= SKSM_COMP_CFG_STRIDE && SKSM_QUEUE_CONFIG_BYTES <= SKSM_COMP_PRED_OFF
    && SKSM_COMP_CFG_BYTES % crate::chip::PAGE_SIZE == 0
);

#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(crate) enum CompCfgAt {
    Cached(usize),
    Records(usize),
}

pub(crate) const fn sksm_comp_cfg_at(is_m5: bool, rslot: usize) -> CompCfgAt {
    if is_m5 {
        CompCfgAt::Cached(rslot * SKSM_COMP_CFG_STRIDE)
    } else { CompCfgAt::Records(rslot * SKSM_COMP_REC_STRIDE) }
}

pub(crate) const COMPUTE_CHANNELS_MAX: usize = 3;
const RENDER_PAIRS_MAX: usize = 2;
const OUT_LEAVES: usize = COMPUTE_CHANNELS_MAX + RENDER_PAIRS_MAX + FOREIGN_TS_MAX;
const _: () = assert!(OUT_LEAVES == 8);
const SIBLING_MIN_IN_FLIGHT: usize = 2;
const SIBLING_HEADROOM_BACKOFF_NS: u64 = 10_000_000;
pub(crate) fn compute_kick_count(is_m5: bool, shared: u64, local: u64) -> u32 {
    (if is_m5 { shared } else { local }) as u32
}

pub(crate) enum ComputeChannelPick {
    Channel(usize),
    VisibilityBarrier(Fence),
}

#[inline]
pub(crate) fn select_sksm_compute_channel<'a>(
    spec: &ChipSpec, cmd: &DecodedCmd, has_siblings: bool,
    vis: &[ComputeVisibility; COMPUTE_CHANNELS_MAX],
    mut sibling_slot: impl FnMut(usize) -> Option<&'a StampSlot>,
    pick: impl FnOnce() -> usize,
) -> ComputeChannelPick {
    if spec.is_classic() || !has_siblings {
        return ComputeChannelPick::Channel(0);
    }
    if cmd.compute.prior_compute != 0 && spec.compute_visible_completion() {
        for i in 0..COMPUTE_CHANNELS_MAX - 1 {
            let Some(slot) = sibling_slot(i) else { break; };
            if let Some(f) = vis[i + 1].pending(slot) {
                return ComputeChannelPick::VisibilityBarrier(f);
            }
        }
    }
    let cost = cmd.compute.compute_flags & ring::COST_MASK;
    if cost != 0 || spec.compute_channels() > 1 {
        ComputeChannelPick::Channel(pick())
    } else {
        ComputeChannelPick::Channel(0)
    }
}

pub(crate) fn pick_compute_channel(
    cmd: &DecodedCmd, primary_pending: bool, sustained: bool, chans: &[(usize, u64)],
    from_kick: bool, can_add: bool,
) -> Option<usize> {
    let cost = cmd.compute.compute_flags & ring::COST_MASK;
    let fans_out = cmd.compute.prior_compute == 0 && !primary_pending
        && compute_spread(cost, sustained);
    compute_channel(fans_out, chans, from_kick && can_add)
}

pub(crate) fn compute_spread(cost: u32, sustained: bool) -> bool {
    match cost {
        ring::COST_LIGHT => false,
        ring::COST_HEAVY => true,
        _ => sustained,
    }
}

pub(crate) fn compute_channel(
    fans_out: bool, chans: &[(usize, u64)], can_add: bool,
) -> Option<usize> {
    if !fans_out || chans.first().is_none_or(|c| c.0 == 0) { return Some(0); }
    if can_add && chans.iter().all(|c| c.0 > 0) {
        return (chans.iter().map(|c| c.0).sum::<usize>() < SIBLING_MIN_IN_FLIGHT).then_some(0);
    }
    chans.iter().enumerate().min_by_key(|&(i, c)| (c.0, c.1, i)).map(|(i, _)| i)
}

pub(crate) fn render_cluster_affinity(pair: usize, clusters: u32) -> u32 {
    (pair as u32) % clusters.max(1)
}

pub(crate) const fn render_depth(is_m5: bool, pairs: usize) -> usize {
    if pairs > 1 { 32 } else { sksm_render_slots(is_m5) }
}

pub(crate) fn cross_pair_prior(cmd: &DecodedCmd, exact: bool) -> Option<u64> {
    let r = &cmd.render;
    let back = match (r.ta_prior_render, r.frag_prior_render) {
        (0, 0) => return Some(0),
        (a, 0) | (0, a) => a,
        (a, b) => a.min(b),
    };
    (exact && back > 1 && back < cmd.rseq).then(|| cmd.rseq - back)
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) struct M5SamePairOrder {
    pub(crate) ta_wait_ts: Option<u64>,
    pub(crate) skip_same_pair_hazard_ta: bool,
    pub(crate) fs_parent_class: u64,
    pub(crate) fs_aux_control: u64,
}

pub(crate) fn same_pair_log_through(
    log: &RenderLog, rseq: u64, prior: u64, pair: usize,
) -> Through {
    if prior > 1 && prior < rseq { log.through(rseq - prior, pair) } else { Through::Newest }
}

/// The fragment waits in a render pair's tiling ring. The ring runs in order, so tiling is also
/// behind every wait that earlier tiling made.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub(crate) struct TilingWaits {
    /// The last fragment kick a wait names.
    waited: u64,
    /// The pair's newest fragment kick, and its stamp, when tiling last named a render.
    full: (u64, u64),
}

impl TilingWaits {
    /// The fragment kick the next tiling waits for, if any. `target` is the kick of the later of
    /// the renders its two stages name, `newest` the kick and stamp of the pair's previous render
    /// and `retired` the last stamp the pair retired.
    ///
    /// Tiling that names a render (`named`) waits for `target`. Other tiling relies on the ring: a
    /// wait for `newest` ahead of it would also keep its partial renders behind the fragment pass
    /// it depends on. An exact wait may leave that pass out, so such tiling waits for `target`
    /// itself, up to the newest pass a wait ahead of it could have named.
    pub(crate) fn next(
        &mut self, named: bool, target: Option<u64>, newest: (u64, u64), retired: u64,
    ) -> Option<u64> {
        if named { self.full = newest; }
        let mut kick = target?;
        if !named {
            let (full, stamp) = self.full;
            kick = kick.min(full);
            if stamp <= retired || kick <= self.waited { return None; }
        }
        self.waited = self.waited.max(kick);
        Some(kick)
    }
}

/// The fragment stamp a Classic render's tiling waits for, if any. When the tiler heap overflows,
/// a partial render runs this render's fragment work while it still tiles, so tiling that names a
/// render waits for the later of the two stages' renders. A pair's fragment ring runs in order, so
/// one stamp covers that render and those before it. InitBM takes the place of the wait of the
/// render that carries it. `own` is this render and `retired` the last kick the pair retired.
pub(crate) fn classic_ta_fs_wait(
    log: &RenderLog, cmd: &DecodedCmd, own: RenderMark, tiling: &mut TilingWaits, retired: u64,
    initbm_live: bool,
) -> Option<u32> {
    let newest = own.kick.saturating_sub(1);
    let target = if !render_covered(cmd) {
        None
    } else if initbm_live {
        Some(newest)
    } else {
        let back = cmd.rseq.saturating_sub(render_prefix_target(cmd));
        match same_pair_log_through(log, cmd.rseq, back, 0) {
            Through::Nothing => None,
            // A mark of an earlier pipe names no stamp this one has to reach.
            Through::At(m) if m.initbm || m.stamp != own.stamp || m.kick >= own.kick => {
                Some(newest)
            }
            Through::At(m) => (m.kick > retired).then_some(m.kick),
            Through::Newest => Some(newest),
        }
    };
    let named = cmd.render.ta_prior_render != 0 && !own.initbm;
    tiling.next(named, target, (newest, newest), retired)
        .map(|kick| RenderMark { kick, ..own }.classic_target())
}

/// The fragment stamp a Classic render's fragment stage explicitly waits for on `CL_R_FS_RING_OFF`,
/// if any. When `ta_prior_render == 0` and `frag_prior_render != 0`, tiling can overlap prior
/// fragment work (`classic_ta_fs_wait` returns `None` or an older inherited stamp), so the fragment
/// ring carries an explicit barrier on `rrefs.fw_stamp[1]` unless `fs_wait` already holds tiling at
/// or past that render.
pub(crate) fn classic_fs_prior_wait(
    log: &RenderLog, cmd: &DecodedCmd, own: RenderMark, fs_wait: Option<u32>, retired: u64,
    initbm_live: bool,
) -> Option<u32> {
    if cmd.render.frag_prior_render == 0 {
        return None;
    }
    let newest = own.kick.saturating_sub(1);
    let kick = if initbm_live {
        (newest > retired).then_some(newest)
    } else {
        match same_pair_log_through(log, cmd.rseq, cmd.render.frag_prior_render, 0) {
            Through::Nothing => None,
            // A mark of an earlier pipe names no stamp this one has to reach.
            Through::At(m) if m.initbm || m.stamp != own.stamp || m.kick >= own.kick => {
                (newest > retired).then_some(newest)
            }
            Through::At(m) => (m.kick > retired).then_some(m.kick),
            Through::Newest => (newest > retired).then_some(newest),
        }
    }?;
    let target = RenderMark { kick, ..own }.classic_target();
    if fs_wait.is_some_and(|ta| ta.wrapping_sub(target) < 0x8000_0000) {
        return None;
    }
    Some(target)
}

/// The tiling stamp a clustered Classic render waits for before it reuses an earlier render's
/// tilemap range: none when the fragment wait already covers that render.
pub(crate) fn classic_ct_wait(owner: Option<u32>, fs_wait: Option<u32>) -> Option<u32> {
    owner.filter(|&ta| fs_wait.is_none_or(|fs| fs.wrapping_sub(ta) >= 0x8000_0000))
}

/// Whether a compute command's barrier on a Classic render also holds until firmware is done with
/// the render's job, not only until its fragment stamp. The fragment stamp already covers what the
/// render wrote, so only an InitBM holds, on the render waited for or on any in flight. The barrier
/// from compute to render never holds on G15 outside an InitBM either.
pub(crate) const fn classic_fs_compute_hold(producer_initbm: bool, initbm_live: bool) -> bool {
    producer_initbm || initbm_live
}

/// The later of the renders the two stages of a HAL200 render name, unless it has retired.
pub(crate) fn hal200_ta_through(
    log: &RenderLog, cmd: &DecodedCmd, pair: usize, retired: u64,
) -> Through {
    if !render_covered(cmd) { return Through::Nothing; }
    let back = cmd.rseq.saturating_sub(render_prefix_target(cmd));
    match same_pair_log_through(log, cmd.rseq, back, pair) {
        Through::At(m) if m.stamp <= retired => Through::Nothing,
        through => through,
    }
}

/// The fragment kick the tiling of a HAL200 render waits for on a queue's only pair, if any, as
/// [`classic_ta_fs_wait`]. No dependency class of its kicks holds fragment work for the completion
/// of the pair's previous fragment, so tiling carries that wait. `through` is what
/// [`hal200_ta_through`] found and `newest` the kick and stamp of the pair's previous render.
pub(crate) fn hal200_ta_fs_wait(
    cmd: &DecodedCmd, through: Through, tiling: &mut TilingWaits, newest: (u64, u64), retired: u64,
) -> Option<u64> {
    let target = fs_kick_through(Some((0, newest.0)), through).map(|(_, ts)| ts);
    tiling.next(cmd.render.ta_prior_render != 0, target, newest, retired)
}

#[allow(clippy::too_many_arguments)]
// M5 TA-over-3D hazard: dependent passes must gate TA on prior 3D (class 2) even on same pair.
pub(crate) fn m5_same_pair_order(
    ordinal: u64, prev_ts: u64, prev_in_flight: bool, ta_prior_render: u64, frag_prior_render: u64,
    same_pair_hazard: bool, ta_log_through: Through, frag_log_through: Through, retired: u64,
) -> M5SamePairOrder {
    if ordinal == 0 || prev_ts == 0 {
        return M5SamePairOrder {
            ta_wait_ts: None, skip_same_pair_hazard_ta: false, fs_parent_class: 3,
            fs_aux_control: 3,
        };
    }
    let ta_wait_ts = match ta_prior_render {
        0 => None,
        1 => Some(prev_ts),
        _ => match ta_log_through {
            Through::Nothing => None,
            Through::At(m) if m.stamp <= retired => None,
            Through::At(m) => Some(prev_ts.min(m.kick)),
            Through::Newest => Some(prev_ts),
        },
    };
    let frag_dep = same_pair_hazard || ta_wait_ts == Some(prev_ts) || match frag_prior_render {
            0 => false,
            1 => true,
            _ => match frag_log_through {
                Through::Nothing => false,
                Through::Newest => true,
                Through::At(m) if m.stamp <= retired => false,
                Through::At(m) => m.kick >= prev_ts || prev_in_flight,
            },
        };

    let (fs_parent_class, fs_aux_control) = if frag_dep { (1, 0) } else { (3, 3) };
    M5SamePairOrder { ta_wait_ts, skip_same_pair_hazard_ta: true, fs_parent_class, fs_aux_control }
}

fn uncovered(ord: u64, after: u64) -> bool { ord == 0 || ord > after }
fn render_covered(cmd: &ring::DecodedCmd) -> bool {
    cmd.render.ta_prior_render != 0 || cmd.render.frag_prior_render != 0
}

fn backlog_max_fw_waits(
    is_m5: bool, render_cross_waits: bool, is_compute: bool, local_render_busy: bool,
) -> usize {
    if is_m5 && render_cross_waits {
        FW_WAITS
    } else if !is_compute && render_cross_waits {
        1
    } else if is_compute && !local_render_busy {
        1
    } else {
        0
    }
}
fn render_prefix_target(cmd: &DecodedCmd) -> u64 {
    let stage = |prior: u64| {
        if prior == 0 {
            0
        } else if prior >= cmd.rseq {
            cmd.rseq.saturating_sub(1)
        } else {
            cmd.rseq - prior
        }
    };
    stage(cmd.render.ta_prior_render).max(stage(cmd.render.frag_prior_render))
}

fn attachments_overlap(a: &ring::Attachments, b: &ring::Attachments) -> bool {
    let mine = &a.ranges[..a.count];
    let theirs = &b.ranges[..b.count];
    mine.iter().any(|x| theirs.iter().any(|y| x.0 < y.1 && y.0 < x.1))
}

fn renders_independent(cmds: &[DecodedCmd], i: usize, j: usize) -> bool {
    let (a, b) = (&cmds[i], &cmds[j]);
    if render_prefix_target(b) >= a.rseq { return false; }
    let has_a = a.attachments.count != 0;
    let has_b = b.attachments.count != 0;
    if render_covered(b) {
        if !(has_a && has_b && !attachments_overlap(&a.attachments, &b.attachments)) {
            return false;
        }
    } else if has_a && has_b && attachments_overlap(&a.attachments, &b.attachments) {
        return false;
    }
    let (ta_c, frag_c) = ring::render_compute_targets(b);
    if let Some(comp_t) = ta_c.max(frag_c) {
        let compute_dep = cmds[i + 1..j].iter().any(|c| {
            c.cseq <= comp_t && ring::render_target(c).is_some_and(|t| t >= a.rseq)
        });
        if compute_dep { return false; }
    }
    true
}

pub(crate) fn independent_render_burst(cmds: &[DecodedCmd], ci: usize) -> bool {
    let render_ty = uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER as u16;
    if cmds.get(ci).is_none_or(|c| c.pkt_type != render_ty) { return false; }
    for (other, c) in cmds.iter().enumerate() {
        if other == ci || c.pkt_type != render_ty { continue; }
        let (i, j) = if other < ci { (other, ci) } else { (ci, other) };
        if renders_independent(cmds, i, j) { return true; }
    }
    false
}

fn promote_frag_compute_to_ta(is_m5: bool, pairs: usize, other_busy: bool) -> bool {
    is_m5 && pairs > 1 && other_busy
}

const RENDER_SIBLING_BACKLOG: usize = 1;
pub(crate) fn render_pair(
    pairs: &[(usize, u64, bool)], depth: usize, join: Option<usize>, spread: bool,
) -> usize {
    if let Some(p) = join.filter(|&p| p < pairs.len()) {
        if pairs[p].0 < depth { return p; }
        return pairs.iter().enumerate().filter(|&(i, q)| i != p && q.0 < depth)
            .min_by_key(|&(i, q)| (q.0, u64::MAX - q.1, i)).map_or(p, |(i, _)| i);
    }
    if spread && pairs.len() > 1 {
        return pairs.iter().enumerate().min_by_key(|&(i, p)| (p.0, p.1, i)).map_or(0, |(i, _)| i);
    }
    let busy = || { pairs.iter().enumerate().filter(|(_, p)| p.0 != 0 && p.0 < depth) };
    if pairs.len() > 1 {
        if pairs.iter().any(|p| p.2) {
            if let Some((i, p)) = busy().min_by_key(|&(i, p)| (p.0, u64::MAX - p.1, i)) {
                if p.0 <= RENDER_SIBLING_BACKLOG { return i; }
            }
        } else if let Some((i, _)) = busy().max_by_key(|&(i, p)| (p.0, p.1, i)) { return i; }
    }
    if let Some((i, _)) = pairs.iter().enumerate().filter(|(_, p)| p.0 == 0)
        .max_by_key(|&(i, p)| (p.1, usize::MAX - i)) {
        return i;
    }
    pairs.iter().enumerate().min_by_key(|&(i, p)| (p.0, u64::MAX - p.1, i)).map_or(0, |(i, _)| i)
}

#[derive(Clone, Copy)]
pub(crate) struct Footprint {
    ranges: ring::Attachments,
    whole: bool,
    objects: crate::vm::ObjectSpans,
}

impl Footprint {
    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn of(cmd: &ring::DecodedCmd) -> Option<Self> {
        (cmd.attachments.count != 0).then_some(Self {
            ranges: cmd.attachments,
            whole: cmd.render.render_flags
                & uapi::drm_aurora_render_flags_DRM_AURORA_RENDER_WHOLE_ATTACHMENTS != 0,
            objects: crate::vm::ObjectSpans::empty(),
        })
    }

    pub(crate) fn empty() -> Self {
        Self {
            ranges: ring::Attachments {
                ranges: [(0, 0); ring::MAX_ATTACHMENTS],
                count: 0,
            },
            whole: false,
            objects: crate::vm::ObjectSpans::empty(),
        }
    }

    #[inline(never)]
    pub(crate) fn new_scratch() -> Result<KBox<Self>> {
        Ok(KBox::new(Self::empty(), GFP_KERNEL)?)
    }

    #[inline(never)]
    pub(crate) fn fill_empty(&mut self, ranges: ring::Attachments) {
        self.ranges = ranges;
        self.whole = false;
        self.objects = crate::vm::ObjectSpans::empty();
    }

    #[inline(never)]
    pub(crate) fn fill_in_vm(&mut self, cmd: &ring::DecodedCmd, vm: &Vm) {
        self.ranges = cmd.attachments;
        self.whole = cmd.render.render_flags
            & uapi::drm_aurora_render_flags_DRM_AURORA_RENDER_WHOLE_ATTACHMENTS != 0;
        self.objects = vm.attachment_objects(&cmd.attachments.ranges[..cmd.attachments.count]);
    }

    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn with_objects(ranges: ring::Attachments, objects: crate::vm::ObjectSpans) -> Self {
        Self { ranges, whole: false, objects }
    }

    pub(crate) fn overlaps(&self, other: &Self) -> bool {
        let mine = &self.ranges.ranges[..self.ranges.count];
        let theirs = &other.ranges.ranges[..other.ranges.count];
        if mine.iter().any(|a| theirs.iter().any(|b| a.0 < b.1 && b.0 < a.1)) {
            return true;
        }
        if self.objects.any && other.objects.any {
            if self.objects.overflow || other.objects.overflow { return true; }
            let my_objs = &self.objects.spans[..self.objects.count];
            let their_objs = &other.objects.spans[..other.objects.count];
            return my_objs.iter().any(|a| {
                their_objs.iter().any(|b| a.object == b.object && a.start < b.end && b.start < a.end)
            });
        }
        false
    }
}

#[derive(Clone, Copy)]
pub(crate) struct LiveRender {
    pub(crate) stamp: u64,
    pub(crate) seq: u64,
    pub(crate) ord: u64,
    pub(crate) fs_kick: (u32, u64),
    pub(crate) footprint: Footprint,
}

// HAL200 has no same-pair fragment dependency class for split passes. For
// each physical ring one wait on the last required fragment also orders
// all earlier fragments. A prefix does not cover later attachment aliases.
// An omitted attachment list supplies no proof that tile stores are disjoint.
fn hal200_fragment_wait(
    pair: &[Option<LiveRender>], retired: u64, prefix: u64, footprint: &Footprint,
) -> Option<((u32, u64), u64)> {
    pair.iter().flatten().filter(|e| e.stamp > retired).filter(|e| {
        (prefix != 0 && e.ord <= prefix)
            || footprint.ranges.count == 0
            || e.footprint.ranges.count == 0
            || footprint.overlaps(&e.footprint)
    }).max_by_key(|e| e.stamp).map(|e| (e.fs_kick, e.stamp))
}

fn prior_fragment(
    live: &[Option<LiveRender>], footprint: &Footprint, retired: u64, stamp: u64, single_pair: bool,
) -> Option<(u32, u64)> {
    for prev in (retired.saturating_add(1)..stamp).rev().take(live.len()) {
        if let Some(entry) = &live[prev as usize % live.len()] {
            if single_pair && footprint.whole && entry.footprint.whole { continue; }
            if entry.stamp == prev && footprint.overlaps(&entry.footprint) {
                return Some(entry.fs_kick);
            }
        }
    }
    None
}

pub(crate) fn render_join<'a>(
    footprint: &Footprint, live: impl IntoIterator<Item = (usize, u64, &'a Footprint)>,
) -> Option<usize> {
    let mut newest: [Option<u64>; RENDER_PAIRS_MAX] = [None; RENDER_PAIRS_MAX];
    for (pair, seq, other) in live {
        if footprint.overlaps(other) {
            newest[pair] = Some(newest[pair].map_or(seq, |s| s.max(seq)));
        }
    }
    newest.iter().enumerate().filter_map(|(pair, seq)| seq.map(|s| (s, pair)))
        .max().map(|(_, pair)| pair)
}

pub(crate) fn clear_live_render_pair(live: &mut [Option<LiveRender>], pair: usize, pairs: usize) {
    let per_pair = render_depth(true, pairs);
    if pair < pairs {
        if let Some(slot) = live.get_mut(pair * per_pair..(pair + 1) * per_pair) {
            slot.fill(None);
        }
    }
}

pub(crate) fn find_live_render_overlap(
    live: &[Option<LiveRender>], pairs: usize, retired: [u64; RENDER_PAIRS_MAX],
    footprint: &Footprint, pair: Option<usize>, after: u64,
) -> Option<(usize, (u32, u64), u64)> {
    let per_pair = render_depth(true, pairs);
    let entries = live.iter().enumerate().filter_map(|(i, e)| {
        let p = i / per_pair;
        if p >= pairs || p >= RENDER_PAIRS_MAX { return None; }
        e.as_ref().filter(|e| {
                pair.is_none_or(|want| want == p) && e.stamp > retired[p] && uncovered(e.ord, after)
            }).map(|e| (p, e))
    });
    let join = render_join(footprint, entries.clone().map(|(p, e)| (p, e.seq, &e.footprint)))?;
    entries.filter(|(p, e)| *p == join && footprint.overlaps(&e.footprint))
        .max_by_key(|(_, e)| e.seq).map(|(p, e)| (p, e.fs_kick, e.ord))
}

pub(crate) const fn classic_render_claim_at_kick(has_pair: bool, has_claim: bool) -> bool {
    !has_pair && !has_claim
}

#[derive(Debug, PartialEq, Eq)]
pub(crate) enum Built<T> {
    Nothing,
    Installed,
    Returned(T),
}

pub(crate) fn build_unlocked<S, W, T>(
    lock: &Mutex<S>, want: impl FnOnce(&mut S) -> Option<W>, build: impl FnOnce(W) -> Result<T>,
    install: impl FnOnce(&mut S, T) -> Option<T>,
) -> Result<Built<T>> {
    let Some(w) = want(&mut lock.lock()) else { return Ok(Built::Nothing); };
    let t = build(w)?;
    Ok(match install(&mut lock.lock(), t) {
        None => Built::Installed,
        Some(t) => Built::Returned(t),
    })
}

#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(crate) struct DoorbellKey {
    pub(crate) compute: bool,
    pub(crate) dm: u32,
    pub(crate) prio: u8,
}

impl DoorbellKey {
    pub(crate) const fn same_message(&self, other: &DoorbellKey) -> bool {
        self.dm == other.dm && self.prio == other.prio
    }
}

pub(crate) struct DeferredDoorbell<H> {
    pending: Option<(DoorbellKey, H)>,
    classic_mask: u8,
    classic_hold: Option<H>,
}

impl<H> DeferredDoorbell<H> {
    pub(crate) const fn new() -> Self {
        Self { pending: None, classic_mask: 0, classic_hold: None }
    }
    pub(crate) fn is_pending(&self) -> bool { self.pending.is_some() || self.classic_mask != 0 }
    pub(crate) fn has_classic_hold(&self) -> bool { self.classic_hold.is_some() }
    pub(crate) fn hold_classic(&mut self, hold: Option<H>) {
        if self.classic_hold.is_none() { self.classic_hold = hold; }
    }
    pub(crate) fn mark_classic_pending(&mut self, ch: u32) { self.classic_mask |= 1u8 << ch; }
    pub(crate) const fn classic_cross_engine(&self, ch: u32) -> bool {
        let other = if ch == 2 { 0b011u8 } else { 0b100u8 };
        (self.classic_mask & other) != 0
    }
    pub(crate) fn publish(
        &mut self, key: DoorbellKey, hold: Option<H>, mut ring: impl FnMut(DoorbellKey) -> Result,
    ) -> Result {
        let matched = self.pending.as_ref().is_some_and(|(k, _)| k.same_message(&key));
        if !matched { self.flush(&mut ring)?; }
        match hold {
            Some(hold) => { self.pending = Some((key, hold)); Ok(()) }
            None => {
                let rung = ring(key);
                drop(self.pending.take());
                rung
            }
        }
    }
    pub(crate) fn flush(&mut self, mut ring: impl FnMut(DoorbellKey) -> Result) -> Result {
        let Some((key, hold)) = self.pending.take() else { return Ok(()); };
        let rung = ring(key);
        drop(hold);
        rung
    }
    pub(crate) fn publish_classic(
        &mut self, ch: u32, defer: bool, hold: Option<H>, mut ring: impl FnMut(u32) -> Result,
    ) -> Result {
        if self.classic_cross_engine(ch) {
            self.flush_classic(&mut ring)?;
        }
        if defer && (self.classic_hold.is_some() || hold.is_some()) {
            self.classic_mask |= 1u8 << ch;
            if self.classic_hold.is_none() { self.classic_hold = hold; }
            return Ok(());
        }
        drop(hold);
        let mut res = Ok(());
        // Preserve FS-before-TA ordering when TA rings immediately after a deferred FS.
        if ch == 0 && (self.classic_mask & (1u8 << 1)) != 0 {
            self.classic_mask &= !(1u8 << 1);
            res = ring(1);
        }
        self.classic_mask &= !(1u8 << ch);
        if res.is_ok() {
            res = ring(ch);
        }
        if self.classic_mask == 0 {
            drop(self.classic_hold.take());
        }
        res
    }
    pub(crate) fn flush_classic(&mut self, mut ring: impl FnMut(u32) -> Result) -> Result {
        let mask = core::mem::replace(&mut self.classic_mask, 0);
        let hold = self.classic_hold.take();
        if mask == 0 {
            drop(hold);
            return Ok(());
        }
        let mut res = Ok(());
        // Ring FS (1) before TA (0) so FS barriers are armed before TA starts, then Compute (2).
        for ch in [1u32, 0u32, 2u32] {
            if (mask & (1u8 << ch)) != 0 {
                if let Err(e) = ring(ch) {
                    if res.is_ok() { res = Err(e); }
                }
            }
        }
        drop(hold);
        res
    }
}

/// Whether SKSM render pairs submit onto the shared M5 work ring (`prio * 3 + 2`, `dm = 2`).
/// All M5 chips (including T8142/J813/J704) use the shared ring; G17P uses dedicated FS/TA rings.
#[inline]
pub(crate) const fn sksm_render_uses_shared_work_ring(is_m5: bool) -> bool {
    is_m5
}

/// Mailbox doorbell pipe (`dm` low bits of `0x83 | (prio << 2) | pipe`) for SKSM renders.
/// M5 Pro/Max/Ultra (`!j813`) ring pipe 2; G17P and T8142/J813/J704 (`j813`) ring pipe 0.
#[inline]
pub(crate) const fn sksm_render_doorbell_dm(is_m5: bool, j813: bool) -> u32 {
    if is_m5 && !j813 { 2 } else { 0 }
}

/// Whether an inline render `QueueConfig` carries `qos_update`, `context_update`, and a
/// completion seed. On steady J813 renders the config record is still emitted, but without
/// reloading identity or completion-seed state.
#[inline]
pub(crate) const fn sksm_render_cfg_identity_update(is_first: bool, needs_reconfig: bool) -> bool {
    is_first || needs_reconfig
}

pub(crate) fn may_defer_doorbell(
    batch: bool, target_busy: bool, next: Option<&DecodedCmd>, ends_run: bool,
) -> bool {
    batch && match next { Some(cmd) => target_busy && !cmd.has_timestamps, None => ends_run }
}

/// Whether `next` rings the same SKSM doorbell as this kick where render (`dm = 0`) and
/// compute (`dm = 2`) are separate messages (G17P, J813 compute): only same-engine runs merge.
pub(crate) fn next_shares_split_doorbell(compute: bool, next: Option<&DecodedCmd>) -> bool {
    let kind = if compute {
        uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE
    } else {
        uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER
    };
    next.is_some_and(|cmd| cmd.pkt_type == kind as u16)
}

pub(crate) fn check_classic_target(
    geo: &ClassicGeometry, warn: impl FnOnce(&shim::RenderTargetBytes),
) -> Result {
    let (need, avail) = if geo.tilemap_bytes > CLASSIC_TILEMAP_BYTES as u64 {
        (geo.tilemap_bytes, CLASSIC_TILEMAP_BYTES as u64)
    } else if geo.tpc_bytes > CLASSIC_TPC_BYTES as u64 {
        (geo.tpc_bytes, CLASSIC_TPC_BYTES as u64)
    } else {
        return Ok(());
    };
    warn(&shim::RenderTargetBytes {
        tilemap: geo.tilemap_bytes,
        record: geo.tilemap_bytes,
        tpc: geo.tpc_bytes,
        need,
        avail,
    });
    Err(E2BIG)
}

/// Scratch for a clustered TA is live until that TA completes. Keep the existing
/// pool allocation but give consecutive passes distinct page-aligned slices.
/// The render pipe lock protects both this cursor and the pass stamp ring.
pub(crate) struct ClassicTilemaps {
    next: u32,
    spans: [(u32, u32); CLASSIC_RENDER_SLOTS],
    history: [u8; CLASSIC_RENDER_SLOTS],
    hist_len: usize,
    hist_pos: usize,
}

impl ClassicTilemaps {
    pub(crate) const fn new() -> Self {
        Self {
            next: 0,
            spans: [(0, 0); CLASSIC_RENDER_SLOTS],
            history: [0; CLASSIC_RENDER_SLOTS],
            hist_len: 0,
            hist_pos: 0,
        }
    }

    fn record_history(&mut self, slot: usize) {
        self.history[self.hist_pos] = slot as u8;
        self.hist_pos = (self.hist_pos + 1) % CLASSIC_RENDER_SLOTS;
        if self.hist_len < CLASSIC_RENDER_SLOTS {
            self.hist_len += 1;
        }
    }

    /// Called once per render, including passes that do not use clustered tiling.
    /// The caller has checked the layout against the mapped pool. Only the suffix
    /// of outstanding passes can still own bytes. Their TA stamps share a timeline,
    /// so the newest overlapping writer covers all older overlapping writers.
    pub(crate) fn reserve(
        &mut self, slot: usize, pending: usize, bytes: u64,
    ) -> (u64, Option<usize>) {
        if bytes == 0 {
            self.spans[slot] = (0, 0);
            self.record_history(slot);
            return (0, None);
        }
        let size = (bytes as u32).next_multiple_of(PAGE_SIZE as u32);
        let start = if pending == 0 || self.next + size > crate::vm::CLASSIC_CT_BYTES as u32 {
            0
        } else {
            self.next
        };
        let end = start + size;
        // The current slot has passed classic_pass_slot_retired, even when
        // retirement of its host fence lags behind the two device stamps.
        let mut idx = self.hist_pos;
        let mut owner = None;
        for _ in 0..pending.min(self.hist_len) {
            idx = if idx == 0 { CLASSIC_RENDER_SLOTS - 1 } else { idx - 1 };
            let prior = self.history[idx] as usize;
            if prior == slot {
                break;
            }
            let (lo, hi) = self.spans[prior];
            if lo < end && start < hi {
                owner = Some(prior);
                break;
            }
        }
        self.spans[slot] = (start, end);
        self.next = end;
        self.record_history(slot);
        (u64::from(start), owner)
    }
}

pub(crate) fn may_defer_classic_doorbell(
    engine_busy: bool, is_compute: bool, is_first: bool, next: Option<&DecodedCmd>, ends_run: bool,
) -> bool {
    if is_first || !engine_busy {
        return false;
    }
    match next {
        Some(cmd) => {
            let next_is_compute =
                cmd.pkt_type == uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE as u16;
            next_is_compute == is_compute && !cmd.has_timestamps
        }
        None => ends_run,
    }
}

pub(crate) fn unlock_then_ring<G, P: DoorbellPort>(g: G, db: &mut DoorbellBatch<P>) {
    drop(g);
    db.flush();
}

pub(crate) const CLASSIC_RENDER_COALESCE_MAX_RING_ENTRIES: u32 = 240;
pub(crate) const CLASSIC_COMPUTE_COALESCE_MAX_RING_ENTRIES: u32 = 240;

#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(crate) struct ClassicComputeSubmit {
    pub(crate) qinfo_va: u64,
    pub(crate) head: u16,
    pub(crate) event_id: u8,
    pub(crate) new_queue: bool,
    pub(crate) entries: u32,
    pub(crate) pipe_id: u32,
    pub(crate) seq: u64,
}

#[inline]
pub(crate) const fn can_coalesce_classic_compute(
    existing: &ClassicComputeSubmit, next: &ClassicComputeSubmit,
) -> bool {
    !next.new_queue
        && !existing.new_queue
        && existing.qinfo_va == next.qinfo_va
        && existing.event_id == next.event_id
        && existing.entries.saturating_add(next.entries)
            <= CLASSIC_COMPUTE_COALESCE_MAX_RING_ENTRIES
}

struct PendingClassicCompute<R> {
    rec: ClassicComputeSubmit,
    room: R,
}

#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(crate) struct ClassicRenderSubmit {
    pub(crate) fs_qinfo_va: u64,
    pub(crate) ta_qinfo_va: u64,
    pub(crate) fs_head: u16,
    pub(crate) ta_head: u16,
    pub(crate) fs_event_id: u8,
    pub(crate) ta_event_id: u8,
    pub(crate) new_queue: bool,
    pub(crate) ta_entries: u32,
    pub(crate) fs_entries: u32,
    pub(crate) pair_id: u32,
    pub(crate) seq: u64,
}

#[inline]
pub(crate) const fn can_coalesce_classic_render(
    existing: &ClassicRenderSubmit, next: &ClassicRenderSubmit, init_buffer: bool,
) -> bool {
    !init_buffer
        && !next.new_queue
        && !existing.new_queue
        && existing.pair_id == next.pair_id
        && existing.fs_qinfo_va == next.fs_qinfo_va
        && existing.ta_qinfo_va == next.ta_qinfo_va
        && existing.fs_event_id == next.fs_event_id
        && existing.ta_event_id == next.ta_event_id
        && existing.ta_entries.saturating_add(next.ta_entries)
            <= CLASSIC_RENDER_COALESCE_MAX_RING_ENTRIES
        && existing.fs_entries.saturating_add(next.fs_entries)
            <= CLASSIC_RENDER_COALESCE_MAX_RING_ENTRIES
}

struct PendingClassicRender<R> {
    rec: ClassicRenderSubmit,
    fs_room: R,
    ta_room: R,
}

pub(crate) trait DoorbellPort {
    type Hold;
    type Room;
    fn hold(&self) -> Option<Self::Hold>;
    fn ring(&self, key: DoorbellKey) -> Result;
    fn refused(&self, key: DoorbellKey, error: Error);
    fn enqueue_classic(
        &self, room: &mut Self::Room, qinfo_va: u64, head: u16, event_slot: u8, new_queue: bool,
        order: Option<(u32, u64)>,
    ) -> Result<u32>;
    fn enqueue_classic_render_pair(
        &self, fs_room: &mut Self::Room, ta_room: &mut Self::Room, rec: &ClassicRenderSubmit,
    ) -> Result<(u32, u32)> {
        let order = Some((rec.pair_id, rec.seq));
        let fs_ch = self.enqueue_classic(
            fs_room, rec.fs_qinfo_va, rec.fs_head, rec.fs_event_id, rec.new_queue, order,
        )?;
        let ta_ch = self.enqueue_classic(
            ta_room, rec.ta_qinfo_va, rec.ta_head, rec.ta_event_id, rec.new_queue, order,
        )?;
        Ok((fs_ch, ta_ch))
    }
    fn ring_classic(&self, ch: u32) -> Result;
    fn refused_classic(&self, ch: u32, error: Error);
}

pub(crate) struct DoorbellBatch<P: DoorbellPort> {
    port: P,
    state: DeferredDoorbell<P::Hold>,
    classic_render_pending: Option<PendingClassicRender<P::Room>>,
    classic_compute_pending: Option<PendingClassicCompute<P::Room>>,
}

impl<P: DoorbellPort> DoorbellBatch<P> {
    pub(crate) fn new(port: P) -> Self {
        Self {
            port,
            state: DeferredDoorbell::new(),
            classic_render_pending: None,
            classic_compute_pending: None,
        }
    }
    pub(crate) fn is_pending(&self) -> bool {
        self.state.is_pending()
            || self.classic_render_pending.is_some()
            || self.classic_compute_pending.is_some()
    }
    fn enqueue_pending_classic_render(&mut self, defer_doorbell: bool) {
        let Some(mut p) = self.classic_render_pending.take() else { return; };
        let port = &self.port;
        match port.enqueue_classic_render_pair(&mut p.fs_room, &mut p.ta_room, &p.rec) {
            Ok((fs_ch, ta_ch)) => {
                self.state.mark_classic_pending(fs_ch);
                self.state.mark_classic_pending(ta_ch);
            }
            Err(e) => port.refused_classic(1, e),
        }
        drop(p.fs_room);
        drop(p.ta_room);
        if defer_doorbell && self.state.has_classic_hold() {
            return;
        }
        let mut classic_rang = None;
        let classic_rung = self.state.flush_classic(|ch| {
            classic_rang = Some(ch);
            port.ring_classic(ch)
        });
        if let (Err(error), Some(ch)) = (classic_rung, classic_rang) {
            port.refused_classic(ch, error);
        }
    }
    fn enqueue_pending_classic_compute(&mut self, defer_doorbell: bool) {
        let Some(mut p) = self.classic_compute_pending.take() else { return; };
        let port = &self.port;
        match port.enqueue_classic(
            &mut p.room, p.rec.qinfo_va, p.rec.head, p.rec.event_id, p.rec.new_queue,
            Some((p.rec.pipe_id, p.rec.seq)),
        ) {
            Ok(ch) => self.state.mark_classic_pending(ch),
            Err(e) => port.refused_classic(2, e),
        }
        drop(p.room);
        if defer_doorbell && self.state.has_classic_hold() {
            return;
        }
        let mut classic_rang = None;
        let classic_rung = self.state.flush_classic(|ch| {
            classic_rang = Some(ch);
            port.ring_classic(ch)
        });
        if let (Err(error), Some(ch)) = (classic_rung, classic_rang) {
            port.refused_classic(ch, error);
        }
    }
    fn flush_classic_render(&mut self) {
        self.enqueue_pending_classic_render(false);
    }
    fn flush_classic_compute(&mut self) {
        self.enqueue_pending_classic_compute(false);
    }
    pub(crate) fn flush(&mut self) {
        let port = &self.port;
        let mut rang = None;
        let rung = self.state.flush(|key| {
            rang = Some(key);
            port.ring(key)
        });
        if let (Err(error), Some(key)) = (rung, rang) { port.refused(key, error); }
        self.flush_classic_render();
        self.flush_classic_compute();
        let port = &self.port;
        let mut classic_rang = None;
        let classic_rung = self.state.flush_classic(|ch| {
            classic_rang = Some(ch);
            port.ring_classic(ch)
        });
        if let (Err(error), Some(ch)) = (classic_rung, classic_rang) {
            port.refused_classic(ch, error);
        }
    }
    pub(crate) fn publish(&mut self, key: DoorbellKey, defer: bool) {
        let port = &self.port;
        let hold = if defer { port.hold() } else { None };
        let mut rang = key;
        let rung = self.state.publish(key, hold, |k| {
            rang = k;
            port.ring(k)
        });
        if let Err(error) = rung { port.refused(rang, error); }
    }
    pub(crate) fn publish_classic(&mut self, ch: u32, defer: bool) {
        if self.classic_render_pending.is_some()
            || self.classic_compute_pending.is_some()
            || self.state.classic_cross_engine(ch)
        {
            self.flush();
        }
        let port = &self.port;
        let hold = if defer && !self.state.has_classic_hold() { port.hold() } else { None };
        let defer_ok = defer && (self.state.has_classic_hold() || hold.is_some());
        let mut rang = ch;
        let rung = self.state.publish_classic(ch, defer_ok, hold, |c| {
            rang = c;
            port.ring_classic(c)
        });
        if let Err(error) = rung { port.refused_classic(rang, error); }
    }
    pub(crate) fn publish_classic_compute(
        &mut self, rec: ClassicComputeSubmit, mut room: P::Room,
        coalesce_tx: bool, defer_doorbell: bool,
    ) {
        if self.classic_render_pending.is_some() || self.state.classic_cross_engine(2) {
            self.flush();
        }
        if let Some(p) = self.classic_compute_pending.as_mut() {
            if can_coalesce_classic_compute(&p.rec, &rec) {
                p.rec.head = rec.head;
                p.rec.seq = rec.seq;
                p.rec.entries = p.rec.entries.saturating_add(rec.entries);
                drop(room);
                if !coalesce_tx {
                    self.enqueue_pending_classic_compute(defer_doorbell);
                }
                return;
            }
            self.flush_classic_compute();
        }
        if coalesce_tx && !rec.new_queue {
            let hold = if !self.state.has_classic_hold() { self.port.hold() } else { None };
            if self.state.has_classic_hold() || hold.is_some() {
                self.state.hold_classic(hold);
                self.classic_compute_pending = Some(PendingClassicCompute { rec, room });
                return;
            }
        }
        let ring_defer = defer_doorbell && !rec.new_queue;
        match self.port.enqueue_classic(
            &mut room, rec.qinfo_va, rec.head, rec.event_id, rec.new_queue,
            Some((rec.pipe_id, rec.seq)),
        ) {
            Ok(ch) => self.publish_classic(ch, ring_defer),
            Err(e) => self.port.refused_classic(2, e),
        }
    }
    pub(crate) fn publish_classic_render(
        &mut self, rec: ClassicRenderSubmit, mut fs_room: P::Room, mut ta_room: P::Room,
        coalesce_tx: bool, defer_doorbell: bool, init_buffer: bool,
    ) {
        if self.classic_compute_pending.is_some() || self.state.classic_cross_engine(1) {
            self.flush();
        }
        if let Some(p) = self.classic_render_pending.as_mut() {
            if can_coalesce_classic_render(&p.rec, &rec, init_buffer) {
                p.rec.fs_head = rec.fs_head;
                p.rec.ta_head = rec.ta_head;
                p.rec.seq = rec.seq;
                p.rec.ta_entries = p.rec.ta_entries.saturating_add(rec.ta_entries);
                p.rec.fs_entries = p.rec.fs_entries.saturating_add(rec.fs_entries);
                drop(fs_room);
                drop(ta_room);
                if !coalesce_tx {
                    self.enqueue_pending_classic_render(defer_doorbell);
                }
                return;
            }
            self.flush_classic_render();
        }
        if coalesce_tx && !init_buffer && !rec.new_queue {
            let hold = if !self.state.has_classic_hold() { self.port.hold() } else { None };
            if self.state.has_classic_hold() || hold.is_some() {
                self.state.hold_classic(hold);
                self.classic_render_pending =
                    Some(PendingClassicRender { rec, fs_room, ta_room });
                return;
            }
        }
        let ring_defer = defer_doorbell && !init_buffer && !rec.new_queue;
        // Emit FS before TA under one `classic_tx` lock inside `rp_guard` so TX heads stay
        // monotonic and FS barriers are armed before TA starts; only the RTKit doorbell may be
        // deferred past unlock.
        match self.port.enqueue_classic_render_pair(&mut fs_room, &mut ta_room, &rec) {
            Ok((fs_ch, ta_ch)) => {
                self.publish_classic(fs_ch, ring_defer);
                self.publish_classic(ta_ch, ring_defer);
            }
            Err(e) => self.port.refused_classic(1, e),
        }
    }
}

impl<P: DoorbellPort> Drop for DoorbellBatch<P> {
    fn drop(&mut self) { self.flush(); }
}

impl<'a> DoorbellPort for &'a Firmware {
    type Hold = KickGateGuard<'a>;
    type Room = RingRoom<'a>;
    fn hold(&self) -> Option<KickGateGuard<'a>> {
        let fw: &'a Firmware = self;
        fw.kick_gate(true).ok().flatten()
    }
    fn ring(&self, key: DoorbellKey) -> Result { self.ring_sksm_mailbox_doorbell(key.dm, key.prio) }
    fn refused(&self, key: DoorbellKey, error: Error) {
        let what = if key.compute { "compute doorbell refused" } else { "render doorbell refused" };
        self.published_or_lost(Err(error), what);
    }
    fn enqueue_classic(
        &self, room: &mut RingRoom<'a>, qinfo_va: u64, head: u16, event_slot: u8, new_queue: bool,
        order: Option<(u32, u64)>,
    ) -> Result<u32> {
        self.enqueue_classic_work_ordered(room, qinfo_va, head, event_slot, new_queue, order)
    }
    fn enqueue_classic_render_pair(
        &self, fs_room: &mut RingRoom<'a>, ta_room: &mut RingRoom<'a>, rec: &ClassicRenderSubmit,
    ) -> Result<(u32, u32)> {
        Firmware::enqueue_classic_render_pair(
            self, fs_room, ta_room,
            rec.fs_qinfo_va, rec.fs_head, rec.fs_event_id,
            rec.ta_qinfo_va, rec.ta_head, rec.ta_event_id,
            rec.new_queue, rec.pair_id, rec.seq,
        )
    }
    fn ring_classic(&self, ch: u32) -> Result { self.ring_classic_doorbell(ch) }
    fn refused_classic(&self, ch: u32, error: Error) {
        let what = match ch {
            0 => "TA doorbell refused",
            1 => "FS doorbell refused",
            _ => "compute doorbell refused",
        };
        self.published_or_lost(Err(error), what);
    }
}

type KickDoorbells<'a> = DoorbellBatch<&'a Firmware>;

impl<'a> DoorbellBatch<&'a Firmware> {
    fn kick_gate(&mut self, from_kick: bool) -> Result<Option<KickGateGuard<'a>>> {
        let fw: &'a Firmware = self.port;
        if self.is_pending() {
            if let Some(gate) = fw.kick_gate(true)? { return Ok(Some(gate)); }
            self.flush();
        }
        fw.kick_gate(from_kick)
    }
}

#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(crate) enum ConsumeWait {
    Proceed,
    KeepForWorker,
    RetryLater,
    TimedOut,
}

pub(crate) const fn consume_wait(
    consumed: bool, from_kick: bool, waited_ns: u64, limit_ns: u64,
) -> ConsumeWait {
    if consumed {
        ConsumeWait::Proceed
    } else if from_kick { ConsumeWait::KeepForWorker } else if waited_ns >= limit_ns {
        ConsumeWait::TimedOut
    } else { ConsumeWait::RetryLater }
}

pub(crate) const SLOT_REUSE_LIMIT_NS: u64 = 500_000_000;
pub(crate) const RING_ROOM_LIMIT_NS: u64 = 10_000_000;
pub(crate) const fn classic_room_rings(is_compute: bool) -> (SubmitRing, Option<SubmitRing>) {
    if is_compute {
        (SubmitRing::Classic(2), None)
    } else { (SubmitRing::Classic(1), Some(SubmitRing::Classic(0))) }
}

pub(crate) const ADMISSION_SLICE_NS: u64 = 10_000_000;
pub(crate) const fn install_slice_ns(waited_ns: u64, limit_ns: u64) -> u64 {
    let left = limit_ns.saturating_sub(waited_ns);
    if left < ADMISSION_SLICE_NS { left } else { ADMISSION_SLICE_NS }
}

#[derive(Debug, PartialEq, Eq)]
pub(crate) enum PoolWait<F> {
    Grow,
    KeepForWorker,
    Retire(F),
}

pub(crate) fn pool_wait<F>(from_kick: bool, retire: Option<F>) -> PoolWait<F> {
    match (from_kick, retire) {
        (true, _) => PoolWait::KeepForWorker,
        (false, Some(f)) => PoolWait::Retire(f),
        (false, None) => PoolWait::Grow,
    }
}

pub(crate) fn compute_pool_covers(
    is_hal400: bool,
    pool_blocks: usize,
    g18_hwm: Option<hal400::ComputePoolHwm>,
    cmd: &DecodedCmd,
    need: usize,
) -> bool {
    if is_hal400 && cmd.has_resources {
        let req = cmd.compute_plan.g18_hwm();
        g18_hwm.is_some_and(|cur| cur.covers(&req) && pool_blocks >= cur.blocks)
    } else {
        pool_blocks >= need
    }
}

/// Whether a compute dispatch must wait for its stamp slot to drain before growing or
/// reconfiguring an SKSM compute pool. Classic queues have no SKSM compute graph or
/// dynamic compute pool, so they never block on `KeepReason::Pool`.
pub(crate) fn compute_pool_retire<F>(
    spec: &ChipSpec,
    need: impl FnOnce() -> Result<usize>,
    covers: impl FnOnce(usize) -> Result<bool>,
    latest_pending: impl FnOnce() -> Option<F>,
) -> Result<Option<Option<F>>> {
    if spec.is_classic() {
        return Ok(None);
    }
    let need = need()?;
    let covered = covers(need).is_ok_and(|ok| ok);
    Ok((!covered).then(latest_pending))
}

pub(crate) fn pool_keep<F>(
    from_kick: bool,
    pool_retire: Option<Option<F>>,
) -> Option<(Option<F>, KeepReason)> {
    let retire = pool_retire?;
    match pool_wait(from_kick, retire) {
        PoolWait::Grow => None,
        PoolWait::KeepForWorker => Some((None, KeepReason::Pool)),
        PoolWait::Retire(f) => Some((Some(f), KeepReason::Pool)),
    }
}

/// Whether render graphs of this GPU grow their USC render pool to the GPU-shape floor instead
/// of keeping the fixed 44-block pool in their slot: G17P parts with more than two clusters
/// (T6041). Four-cluster tiling runs vertex work on every cluster beside fragment work; with 44
/// blocks the firmware restarts the GPU on small depth/stencil passes that make no progress
/// (reason 0), and stock sizes the pool at three blocks per enabled core
/// (`render_rt::base_blocks`, g17/fw/render_rt.rs:70-88).
pub(crate) const fn g17p_wide_render_pools(spec: &crate::chip::ChipSpec, clusters: u32) -> bool {
    spec.is_sksm_v26b123() && clusters > 2
}

/// The two G17P pool windows of this GPU (`target::G17P_POOL_WINDOW`, or
/// `target::G17P_WIDE_POOL_WINDOW` with [`g17p_wide_render_pools`]).
pub(crate) fn g17p_pool_window(
    spec: &crate::chip::ChipSpec, clusters: u32,
) -> [core::ops::Range<u64>; 2] {
    if g17p_wide_render_pools(spec, clusters) {
        crate::target::G17P_WIDE_POOL_WINDOW
    } else {
        crate::target::G17P_POOL_WINDOW
    }
}

/// Dynamic SKSM pool VA windows for `spec`: one 48 GiB unified arena on M5/M6
/// (`target::M5_POOL_ARENA`), the two G17P lower-window gaps on G17P (`g17p_pool_window`), and
/// empty ranges on Classic/Tier 3.
pub(crate) fn sksm_pool_windows(
    spec: &crate::chip::ChipSpec, clusters: u32,
) -> [core::ops::Range<u64>; 2] {
    if spec.is_m5_family() {
        [crate::target::M5_POOL_ARENA, 0..0]
    } else if spec.is_classic_or_tier3() {
        [0..0, 0..0]
    } else {
        g17p_pool_window(spec, clusters)
    }
}

pub(crate) fn g17p_pool_fits(blocks: usize) -> Result {
    let total = u64::try_from(SksmPoolLayout::g17p_with_blocks(false, 0, blocks).total)
        .map_err(|_| E2BIG)?;
    if total > crate::target::G17P_POOL_MAX_BYTES { return Err(E2BIG); }
    Ok(())
}

/// Idle window after which an open G17P compute queue's grown lower-VA pool is vacated.
pub(crate) const COMPUTE_OPEN_IDLE_NS: u64 = 30_000_000_000;
/// How long a G17P pool placement that found the pool window full waits for another client's
/// render pool to become free to give back (`vacate_open_g17p_render_pools`) before it fails
/// with ENOSPC.
pub(crate) const G17P_PRESSURE_WAIT_NS: u64 = 1_000_000_000;

#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(crate) enum OpenPoolVacate {
    Skip,
    VacateNow,
    Wait(u64),
}

#[derive(Copy, Clone, Debug)]
pub(crate) struct OpenComputePoolVacateState {
    pub(crate) has_grown_pool: bool,
    pub(crate) open: bool,
    pub(crate) claimed: bool,
    pub(crate) has_backlog: bool,
    pub(crate) drained: bool,
    pub(crate) pool_settled: bool,
    pub(crate) killed: bool,
    pub(crate) channel_ack_pending: bool,
    pub(crate) traversal_running: bool,
    pub(crate) restart_pending: bool,
}

pub(crate) const fn g17p_open_compute_pool_vacate_due(
    s: OpenComputePoolVacateState, now_ns: u64, last_pub_ns: u64, require_idle: bool,
) -> OpenPoolVacate {
    if !s.has_grown_pool || !s.open || s.claimed || s.has_backlog || !s.drained || !s.pool_settled
        || s.killed || s.channel_ack_pending || s.traversal_running || s.restart_pending {
        return OpenPoolVacate::Skip;
    }
    if !require_idle { return OpenPoolVacate::VacateNow; }
    let elapsed = now_ns.saturating_sub(last_pub_ns);
    if elapsed >= COMPUTE_OPEN_IDLE_NS {
        OpenPoolVacate::VacateNow
    } else {
        OpenPoolVacate::Wait(COMPUTE_OPEN_IDLE_NS - elapsed)
    }
}

enum Awaited<T> {
    Ready(T),
    Pending(Option<Fence>),
}

enum Install {
    Ready,
    Recovered,
    Pending(Option<Fence>),
}

pub(crate) const fn sksm_render_slots(is_m5: bool) -> usize {
    if is_m5 { 64 } else { 32 }
}
pub(crate) const SKSM_RENDER_SLOTS_MAX: usize = sksm_render_slots(true);
const SKSM_RENDER_REC_SLOTS: usize = 64;
const SKSM_RENDER_DESC_STRIDE: usize = 0x8000;
const SKSM_RENDER_REC_STRIDE: usize = 0x4000;
const SKSM_REC_TS_OFF: usize = 0x1000;
const _: () = assert!(SKSM_RENDER_SLOTS_MAX <= SKSM_RENDER_REC_SLOTS);
const _: () = assert!(
    sksm_render_slots(false) <= 0x24
        && SKSM_PB_FIRST_SCENE + sksm_render_slots(false) <= SKSM_PB_SCENES
);
const _: () = assert!(SKSM_COMP_WINDOW <= SKSM_COMP_REC_SLOTS);
const _: () = assert!(SKSM_RENDER_SLOTS_MAX <= crate::fence::STAMP_RING_SIZE);
const _: () = assert!(SKSM_COMP_WINDOW <= crate::fence::STAMP_RING_SIZE);
const _: () = assert!(CL_WORK_SLOTS <= crate::fence::STAMP_RING_SIZE);
const _: () = assert!(
    (4 * SKSM_COMP_WINDOW) as u32 <= SKSM_ITEM_RING_ENTRIES
        && (4 * SKSM_RENDER_SLOTS_MAX) as u32 <= SKSM_ITEM_RING_ENTRIES
);
const SKSM_STATE_SLOT_STRIDE: usize = 0x18000;
const SKSM_STATE_SLOT_STRIDE_HAL400: usize = 0x24000;
const CL_COMPUTE_TICKS_OFF: usize = 0x7ec;
const fn sksm_state_slot_stride(is_hal400: bool) -> usize {
    if is_hal400 { SKSM_STATE_SLOT_STRIDE_HAL400 } else { SKSM_STATE_SLOT_STRIDE }
}
const fn sksm_state_pages(_is_m5: bool, clusters: u32) -> (usize, usize, usize) {
    let n = if clusters >= 4 { clusters as usize } else { 2 };
    let aux = (0x20 + 0x40 * n + 63) & !63;
    let stream = aux + ((0x2e0 * (n + 1) + 63) & !63);
    let extent = stream + 0x680 * n + 0x800;
    let status = (extent + PAGE_SIZE - 1) & !(PAGE_SIZE - 1);
    (status, status + PAGE_SIZE, status + 2 * PAGE_SIZE)
}
const fn sksm_state_pages_for(
    is_m5: bool, is_hal400: bool, clusters: u32,
) -> (usize, usize, usize) {
    if is_hal400 {
        (0xc000, 0x10000, 0x14000)
    } else {
        sksm_state_pages(is_m5, clusters)
    }
}

const _: () = {
    assert!(matches!(sksm_state_pages(true, 2), (0x4000, 0x8000, 0xc000)));
    assert!(matches!(sksm_state_pages(true, 4), (0x4000, 0x8000, 0xc000)));
    assert!(matches!(sksm_state_pages(true, 8), (0x8000, 0xc000, 0x10000)));
    assert!(matches!(sksm_state_pages(false, 1), (0x4000, 0x8000, 0xc000)));
    assert!(sksm_state_pages(true, 8).2 + 0x8000 <= SKSM_STATE_SLOT_STRIDE);
    assert!(
        sksm_state_pages_for(true, true, 2).2 + hal400::AUX_FB_BYTES
            <= SKSM_STATE_SLOT_STRIDE_HAL400
    );
    assert!(
        0x0008_0000 + (sksm_render_slots(true) as u64) * (SKSM_STATE_SLOT_STRIDE_HAL400 as u64)
            <= 0x0098_0000
    );
    assert!(
        0x0098_0000
            + (sksm_render_slots(true) as u64) * DEFAULT_RECORD_STRIDE
            + TpcGeometry::default_for(true).bytes(true)
            <= 0x01c0_0000
    );
};
const SKSM_PB_AUX_BYTES: usize = 0x18000;
const SKSM_PB_CLUSTER_AFFINITY_OFF: usize = 0x10;
const SKSM_GRAPH_CURSORS_OFF: usize = 0x8000;
const SKSM_GRAPH_ITEMS_OFF: usize = 0x4000;
const SKSM_SUPPORT_STAMP_OFF: usize = 0x300;
const M5_USAGE_BYTES: usize = 64;
const M5_USAGE_BASE: usize = PAGE_SIZE / 2;
const _: () = {
    assert!(SKSM_SUPPORT_STAMP_OFF + 64 <= M5_USAGE_BASE);
    assert!(M5_USAGE_BASE + SKSM_RENDER_SLOTS_MAX * 2 * M5_USAGE_BYTES <= PAGE_SIZE);
};

fn m5_render_usage(support: u64, slot: usize) -> (usize, [u64; 2]) {
    let offset = M5_USAGE_BASE + slot * 2 * M5_USAGE_BYTES;
    let ta = support + offset as u64;
    (offset, [ta, ta + M5_USAGE_BYTES as u64])
}

const M5_RENDER_CTRL_END: u64 = 0x81_0000_0000 + 32 * 0x0800_0000;

pub(crate) fn m5_render_pool_fits(geometry: &PoolGeometry) -> Result {
    if geometry.backing_bytes()? as u64
        > crate::target::M5_POOL_ARENA.end - crate::target::M5_POOL_ARENA.start
    {
        return Err(ENOMEM);
    }
    Ok(())
}

const _: () = {
    assert!(crate::target::M5_DEFAULT_POOLS >= M5_RENDER_CTRL_END);
    assert!(crate::target::M5_POOL_ARENA.start == crate::target::M5_POOL_ARENA_START);
    assert!(crate::target::M5_POOL_ARENA.end == M5_CANONICAL_RESV_END);
    assert!(crate::target::M5_POOL_ARENA.start < crate::target::M5_POOL_ARENA.end);
    let max = SksmPoolLayout::m5_with_blocks(&crate::chip::M5_J716C, false, 0, DEFAULT_POOL_BLOCKS);
    let pro = SksmPoolLayout::m5_with_blocks(&crate::chip::M5_J714, false, 0, DEFAULT_POOL_BLOCKS);
    let ultra =
        SksmPoolLayout::m5_with_blocks(&crate::chip::M5_J775D, false, 0, DEFAULT_POOL_BLOCKS);
    let air = SksmPoolLayout::m5_with_blocks(&crate::chip::M5_J813, false, 0, DEFAULT_POOL_BLOCKS);
    let mbp = SksmPoolLayout::m5_with_blocks(&crate::chip::M5_J704, false, 0, DEFAULT_POOL_BLOCKS);
    assert!(max.total as u64 <= crate::target::M5_DEFAULT_POOL_SLOT);
    assert!(pro.total as u64 <= crate::target::M5_DEFAULT_POOL_SLOT);
    assert!(ultra.total as u64 <= crate::target::M5_DEFAULT_POOL_SLOT);
    assert!(air.total as u64 <= crate::target::M5_DEFAULT_POOL_SLOT);
    assert!(mbp.total as u64 <= crate::target::M5_DEFAULT_POOL_SLOT);
};

fn render_wait_on_compute_class(is_m5: bool) -> u64 {
    if is_m5 && !crate::chip::m5_board().g17d_forms { 1 } else { 2 }
}

struct GrownPool {
    obj: GrownObj,
    blocks: usize,
    /// Free-list generation this pool was installed or last used under.
    fl_gen: u64,
    /// When a kick last needed a pool of this size, see [`pool_needed_ns`].
    needed_ns: u64,
}

impl GrownPool {
    fn new(obj: GrownObj, blocks: usize, fl_gen: u64) -> Self {
        Self { obj, blocks, fl_gen, needed_ns: shim::coarse_now_ns() }
    }
    fn note_need(&mut self, blocks: usize) {
        self.needed_ns =
            pool_needed_ns(self.needed_ns, self.blocks, blocks, shim::coarse_now_ns());
    }
}

type OutSync = (SyncObj, u32, u64, Option<FenceChain>);

struct OutputAnchor {
    index: usize,
    scope: Option<(Fence, shim::OutFence)>,
    anchor_out: Option<shim::OutFence>,
    tl_node: Option<shim::TimelineNode>,
}

#[derive(Default)]
struct KickOutputs {
    stack: [Option<OutSync>; 4],
    len: usize,
    heap: KVec<OutSync>,
    anchor: Option<OutputAnchor>,
    published: bool,
}

struct PendingKick {
    caller: ARef<kernel::task::Task>,
    request: uapi::drm_aurora_kick,
    outputs: KickOutputs,
    fence: Option<shim::OutFence>,
}

impl PendingKick {
    fn matches(&self, args: &uapi::drm_aurora_kick) -> bool {
        let old = &self.request;
        self.caller.as_ptr() == kernel::task::Task::current_raw() && old.flags == args.flags
            && old.prod_bytes == args.prod_bytes && old.in_sync_count == args.in_sync_count
            && old.out_sync_count == args.out_sync_count && old.syncs_ptr == args.syncs_ptr
    }
}

const RENDER_TARGETS_SCRATCH_CAP: usize = 16;
const PREPARED_TS_SCRATCH_CAP: usize = 16;
const IN_FENCES_SCRATCH_CAP: usize = 16;

struct ScratchVec<'a, T> {
    vec: &'a mut KVec<T>,
    max_cap: usize,
}

impl<'a, T> ScratchVec<'a, T> {
    fn new(vec: &'a mut KVec<T>, max_cap: usize) -> Self {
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

struct DecodedRing {
    cmds: KVVec<DecodedCmd>,
    cons_start: u32,
    prod_bytes: u32,
    complete: bool,
}

impl DecodedRing {
    fn new() -> Self {
        Self { cmds: KVVec::new(), cons_start: 0, prod_bytes: 0, complete: false }
    }
    fn clear(&mut self) {
        self.cmds.clear();
        self.cons_start = 0;
        self.prod_bytes = 0;
        self.complete = false;
    }
    fn begin(&mut self, cons_start: u32, prod_bytes: u32) {
        self.cmds.clear();
        self.cons_start = cons_start;
        self.prod_bytes = prod_bytes;
        self.complete = true;
    }
    fn push(&mut self, cmd: &DecodedCmd) {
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
    fn finish(&mut self, cons_end: u32) {
        if cons_end != self.prod_bytes {
            self.cmds.clear();
            self.complete = false;
        }
    }
    fn matches(&self, cons_start: u32, prod_bytes: u32) -> bool {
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

struct KickScratch {
    cmd: KBox<DecodedCmd>,
    decoded: DecodedRing,
    render_targets: KVec<(SksmTargetLayout, uapi::drm_aurora_pkt_render)>,
    prepared_ts: KVec<(u32, KBox<TsDropNode>)>,
    in_fences: KVec<Fence>,
    pending_fences: PendingFences,
}

impl KickScratch {
    #[inline(never)]
    fn new_boxed() -> Result<KBox<Self>> {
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
    fn recycle_prepared_ts(&mut self, mut prepared_ts: KVec<(u32, KBox<TsDropNode>)>) {
        prepared_ts.clear();
        if prepared_ts.capacity() <= PREPARED_TS_SCRATCH_CAP {
            self.prepared_ts = prepared_ts;
        } else {
            self.prepared_ts = KVec::new();
        }
    }
    fn clear_and_trim(&mut self) {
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

struct KickScratchReset<'a>(&'a mut KickScratch);

impl Drop for KickScratchReset<'_> {
    fn drop(&mut self) {
        self.0.clear_and_trim();
    }
}

struct KickState {
    pending: Option<PendingKick>,
    pkt_buf: KVec<u8>,
    scratch: KBox<KickScratch>,
}

fn retry_kick(e: Error) -> bool { matches!(e, EAGAIN | EINTR | ERESTARTSYS) }

/// The fence a KICK in-sync waits for, or `None` if its timeline point has been reached. A syncobj
/// that has no fence yet is refused, as by `drm_syncobj_find_fence()` and drm/asahi: running the
/// packets without the wait would silently drop the dependency. Timelines start at point 0, so
/// that one needs no fence.
fn in_sync_fence(obj: &SyncObj, s: &uapi::drm_aurora_sync) -> Result<Option<Fence>> {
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

struct StampRollback<'a> {
    fw: &'a Firmware,
    ev: u32,
    slot: &'a StampSlot,
    stamp: u64,
    armed: bool,
}

impl<'a> StampRollback<'a> {
    fn new(fw: &'a Firmware, ev: u32, slot: &'a StampSlot, stamp: u64) -> Self {
        fw.note_slot_active(ev);
        Self { fw, ev, slot, stamp, armed: true }
    }
    fn commit(mut self) {
        self.armed = false;
        self.fw.note_pmp_gpu_busy();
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

#[inline]
fn pages_span(pages: &[u64]) -> u64 { (pages.len() as u64) * (PAGE_SIZE as u64) }
#[derive(Copy, Clone, PartialEq, Eq, Debug)]
pub(crate) enum ClientPerm {
    None,
    Rw,
    Ro,
    FwRw,
    PoolSplit,
}

#[derive(Copy, Clone, PartialEq, Eq, Debug)]
pub(crate) enum LowerMap {
    None,
    SharedRw,
    PoolSplit,
}

#[derive(Copy, Clone)]
pub(crate) struct GraphMap<O> {
    pub(crate) obj: O,
    m5: ClientPerm,
    g17p: ClientPerm,
    pub(crate) lower: bool,
    pub(crate) bulk: bool,
}

impl<O: Copy> GraphMap<O> {
    const fn retained(obj: O, m5: ClientPerm, g17p: ClientPerm, lower: bool) -> Self {
        Self { obj, m5, g17p, lower, bulk: false }
    }
    const fn bulk(obj: O, m5: ClientPerm, g17p: ClientPerm, lower: bool) -> Self {
        Self { obj, m5, g17p, lower, bulk: true }
    }
    #[inline]
    pub(crate) const fn perm(&self, is_m5: bool) -> ClientPerm {
        if is_m5 { self.m5 } else { self.g17p }
    }
    #[inline]
    pub(crate) const fn lower_map(&self, is_m5: bool, need_lower: bool) -> LowerMap {
        if !need_lower {
            LowerMap::None
        } else if matches!(self.perm(is_m5), ClientPerm::PoolSplit) {
            LowerMap::PoolSplit
        } else {
            LowerMap::SharedRw
        }
    }
}

fn table_ranges<O: Copy, const N: usize>(
    maps: &[GraphMap<O>; N], is_m5: bool, lower: bool, range: impl Fn(O) -> (u64, u64),
) -> [(u64, u64); N] {
    let mut out = [(0u64, 0u64); N];
    for (r, m) in out.iter_mut().zip(maps.iter()) {
        let used = if lower { m.lower } else { m.perm(is_m5) != ClientPerm::None };
        if used {
            *r = range(m.obj);
        }
    }
    out
}

fn bulk_only<O: Copy, const N: usize>(
    maps: &[GraphMap<O>; N], mut ranges: [(u64, u64); N],
) -> [(u64, u64); N] {
    for (r, m) in ranges.iter_mut().zip(maps.iter()) {
        if !m.bulk {
            *r = (0, 0);
        }
    }
    ranges
}

enum MapPages<'a> {
    None,
    Pages(&'a [u64]),
    SplitCachedTail { pages: &'a [u64], table_bytes: usize },
    Blocks { pages: &'a [u64], n: usize, blk: usize, stride: u64 },
}

fn map_pages_at(
    vm: Option<&Vm>, fw: &Firmware, gva: u64, pages: &[u64], perm: ClientPerm, lower: LowerMap,
) -> Result {
    match perm {
        ClientPerm::None => {}
        ClientPerm::Rw => vm.ok_or(EINVAL)?.map_internal_pages(gva, pages)?,
        ClientPerm::Ro => vm.ok_or(EINVAL)?.map_internal_ro_pages(gva, pages)?,
        ClientPerm::FwRw => vm.ok_or(EINVAL)?.map_internal_fw_pages(gva, pages)?,
        ClientPerm::PoolSplit => return Err(EINVAL),
    }
    match lower {
        LowerMap::None => {}
        LowerMap::SharedRw => fw.map_lower_pages(gva, pages)?,
        LowerMap::PoolSplit => return Err(EINVAL),
    }
    Ok(())
}

fn map_graph_range(
    vm: Option<&Vm>, fw: &Firmware, (gva, bytes): (u64, u64), perm: ClientPerm, lower: LowerMap,
    src: MapPages<'_>,
) -> Result {
    if perm == ClientPerm::None && lower == LowerMap::None { return Ok(()); }
    match src {
        MapPages::None => Ok(()),
        MapPages::Pages(pages) => {
            if pages.is_empty() || pages_span(pages) > bytes { return Err(EINVAL); }
            map_pages_at(vm, fw, gva, pages, perm, lower)
        }
        MapPages::SplitCachedTail { pages, table_bytes } => {
            if pages.is_empty() || pages_span(pages) > bytes { return Err(EINVAL); }
            if !matches!(perm, ClientPerm::None | ClientPerm::PoolSplit)
                || !matches!(lower, LowerMap::None | LowerMap::PoolSplit)
            {
                return Err(EINVAL);
            }
            if perm == ClientPerm::PoolSplit {
                vm.ok_or(EINVAL)?.map_internal_split_pool_pages(gva, pages, table_bytes)?;
            }
            if lower == LowerMap::PoolSplit {
                fw.map_lower_split_pool_pages(gva, pages, table_bytes)?;
            }
            Ok(())
        }
        MapPages::Blocks { pages, n, blk, stride } => {
            let span = (n as u64).checked_sub(1)
                .and_then(|k| k.checked_mul(stride)).and_then(|s| s.checked_add(blk as u64))
                .ok_or(EINVAL)?;
            if span > bytes || blk == 0 || blk % PAGE_SIZE != 0 || (blk as u64) > stride {
                return Err(EINVAL);
            }
            let per_blk = blk / PAGE_SIZE;
            let pages = pages.get(..n.checked_mul(per_blk).ok_or(EINVAL)?).ok_or(EINVAL)?;
            for (i, blk_pages) in pages.chunks(per_blk).enumerate() {
                map_pages_at(vm, fw, gva + (i as u64) * stride, blk_pages, perm, lower)?;
            }
            Ok(())
        }
    }
}

#[derive(Copy, Clone, PartialEq, Eq, Debug)]
pub(crate) enum CompObj {
    KickRing,
    Descriptors,
    Preempt,
    Usage,
    Operand,
    Pool,
}

pub(crate) const SKSM_COMPUTE_MAPS: [GraphMap<CompObj>; 6] = [
    GraphMap::retained(CompObj::KickRing, ClientPerm::None, ClientPerm::Ro, false),
    GraphMap::retained(CompObj::Descriptors, ClientPerm::None, ClientPerm::Ro, false),
    GraphMap::retained(CompObj::Preempt, ClientPerm::Rw, ClientPerm::FwRw, false),
    GraphMap::retained(CompObj::Usage, ClientPerm::Rw, ClientPerm::FwRw, false),
    GraphMap::retained(CompObj::Operand, ClientPerm::Rw, ClientPerm::FwRw, false),
    GraphMap::bulk(CompObj::Pool, ClientPerm::PoolSplit, ClientPerm::PoolSplit, true),
];

#[derive(Copy, Clone)]
pub(crate) struct SksmComputeLayout {
    is_m5: bool,
    is_v26b123: bool,
    is_hal400: bool,
    clusters: u32,
    ctrl_base: u64,
    user_base: u64,
    pool: SksmPoolLayout,
}

impl SksmComputeLayout {
    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn new(is_m5: bool, qid: u32) -> Self { Self::new_for(is_m5, false, qid) }
    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn new_for(is_m5: bool, is_v26b123: bool, qid: u32) -> Self {
        Self::new_for_clusters(is_m5, is_v26b123, 2, qid)
    }
    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn new_for_clusters(is_m5: bool, is_v26b123: bool, clusters: u32, qid: u32) -> Self {
        let (ctrl_base, user_base, pool_base) = Self::bases(is_m5, is_v26b123, clusters, qid);
        let pool = SksmPoolLayout::new(is_m5, false, pool_base);
        Self { is_m5, is_v26b123, is_hal400: false, clusters, ctrl_base, user_base, pool }
    }
    fn bases(is_m5: bool, is_v26b123: bool, clusters: u32, qid: u32) -> (u64, u64, u64) {
        let slot = u64::from(qid) & 31;
        if is_m5 {
            (
                0x80_0400_0000 + slot * 0x0400_0000, 0x11_0400_0000 + slot * 0x0400_0000,
                crate::target::M5_DEFAULT_POOLS + slot * crate::target::M5_DEFAULT_POOL_SLOT,
            )
        } else {
            let b = 0x70_0400_0000 + slot * 0x0200_0000;
            let pool_off = if is_v26b123 && clusters >= 4 { 0x0030_0000 } else { 0x0020_0000 };
            (b, b + 0x0010_0000, b + pool_off)
        }
    }
    pub(crate) fn new_for_spec(
        is_m5: bool, is_v26b123: bool, is_hal400: bool, clusters: u32, uscs: u32, dir_lanes: u32,
        qid: u32,
    ) -> Result<Self> {
        let (ctrl_base, user_base, pool_base) = Self::bases(is_m5, is_v26b123, clusters, qid);
        let pool = if is_hal400 {
            SksmPoolLayout::g18_with_blocks(
                false, pool_base, hal400::DEFAULT_COMPUTE_BLOCKS, uscs, dir_lanes,
            )?
        } else {
            SksmPoolLayout::new(is_m5, false, pool_base)
        };
        Ok(Self { is_m5, is_v26b123, is_hal400, clusters, ctrl_base, user_base, pool })
    }
    #[inline]
    fn desc_slots(&self) -> usize { SKSM_COMP_DESC_SLOTS }
    #[inline]
    fn operand_bytes(&self) -> u64 {
        if self.is_m5 {
            crate::chip::m5_board().operand.size
        } else if self.is_v26b123 && self.clusters >= 4 {
            0x80000
        } else if self.is_v26b123 { 0x44000 } else { 0x14000 }
    }
    #[inline]
    pub(crate) fn pool(&self) -> SksmPoolLayout { self.pool }
    pub(crate) fn range(&self, obj: CompObj) -> (u64, u64) {
        match obj {
            CompObj::KickRing => (self.ctrl_base, 0x20000),
            CompObj::Descriptors => (
                self.ctrl_base + 0x0004_0000, (self.desc_slots() * SKSM_COMP_DESC_STRIDE) as u64,
            ),
            CompObj::Preempt => (
                self.user_base + 0x0008_0000, if self.is_hal400 { 0xc000 } else { 0x4000 },
            ),
            CompObj::Usage => (self.user_base + 0x0009_0000, PAGE_SIZE as u64),
            CompObj::Operand => (self.user_base + 0x000a_0000, self.operand_bytes()),
            CompObj::Pool => { let p = self.pool(); (p.gva, p.total as u64) }
        }
    }
    pub(crate) fn client_ranges(&self) -> [(u64, u64); SKSM_COMPUTE_MAPS.len()] {
        table_ranges(&SKSM_COMPUTE_MAPS, self.is_m5, false, |o| self.range(o))
    }
    pub(crate) fn pinned_bytes(&self) -> usize { self.pool().total }
    pub(crate) fn lower_ranges(&self) -> [(u64, u64); SKSM_COMPUTE_MAPS.len()] {
        table_ranges(&SKSM_COMPUTE_MAPS, self.is_m5, true, |o| self.range(o))
    }
    pub(crate) fn bulk_client_ranges(&self) -> [(u64, u64); SKSM_COMPUTE_MAPS.len()] {
        bulk_only(&SKSM_COMPUTE_MAPS, self.client_ranges())
    }
    pub(crate) fn bulk_lower_ranges(&self) -> [(u64, u64); SKSM_COMPUTE_MAPS.len()] {
        bulk_only(&SKSM_COMPUTE_MAPS, self.lower_ranges())
    }
}

#[derive(Copy, Clone, PartialEq, Eq, Debug)]
pub(crate) enum RendObj {
    TaKickRing,
    FsKickRing,
    Descriptors,
    State,
    PbPageList,
    Metrics,
    PbScratch,
    PbDiscard,
    Tvb,
    TargetRec,
    Tpc,
    Pool,
}

pub(crate) const SKSM_RENDER_MAPS: [GraphMap<RendObj>; 12] = [
    GraphMap::retained(RendObj::TaKickRing, ClientPerm::Ro, ClientPerm::Ro, false),
    GraphMap::retained(RendObj::FsKickRing, ClientPerm::Ro, ClientPerm::Ro, false),
    GraphMap::retained(RendObj::Descriptors, ClientPerm::Ro, ClientPerm::Ro, false),
    GraphMap::bulk(RendObj::State, ClientPerm::Rw, ClientPerm::Rw, false),
    GraphMap::retained(RendObj::PbPageList, ClientPerm::Rw, ClientPerm::Rw, true),
    GraphMap::retained(RendObj::Metrics, ClientPerm::Rw, ClientPerm::Rw, false),
    GraphMap::bulk(RendObj::PbScratch, ClientPerm::Rw, ClientPerm::Rw, true),
    GraphMap::bulk(RendObj::PbDiscard, ClientPerm::Rw, ClientPerm::Rw, true),
    GraphMap::bulk(RendObj::Tvb, ClientPerm::Rw, ClientPerm::Rw, true),
    GraphMap::bulk(RendObj::TargetRec, ClientPerm::Rw, ClientPerm::Rw, false),
    GraphMap::bulk(RendObj::Tpc, ClientPerm::Rw, ClientPerm::Rw, true),
    GraphMap::bulk(RendObj::Pool, ClientPerm::PoolSplit, ClientPerm::PoolSplit, true),
];

pub(crate) const SKSM_RENDER_COMPACT_BASE: u64 = 0x10_0200_0000;
pub(crate) const fn sksm_render_compact_slice(is_m5: bool, g17p_compact: bool) -> u64 {
    if !is_m5 {
        0x0200_0000
    } else if g17p_compact {
        0x0360_0000
    } else {
        0x0400_0000
    }
}
const _: () = assert!(
    SKSM_RENDER_COMPACT_BASE + 32 * sksm_render_compact_slice(true, false)
        == target_arena_start(true, false)
        && SKSM_RENDER_COMPACT_BASE + 32 * sksm_render_compact_slice(true, true)
            == target_arena_start(true, true)
        && SKSM_RENDER_COMPACT_BASE + 32 * sksm_render_compact_slice(false, true)
            == target_arena_start(false, true)
        && target_arena_start(true, true) < target_arena_end(true, true)
);
const _: () = assert!(crate::fw::SKSM_RENDER_GRAPH_SLOTS == 32);
const _: () = assert!(
    0x01c0_0000 + (cmd::M5_TVB_BLOCKS as u64 - 1) * 0x88000 + 0x80000
        <= sksm_render_compact_slice(true, false)
        && 0x01c0_0000 + (cmd::M5_TVB_BLOCKS as u64 - 1) * 0x88000 + 0x80000
            <= sksm_render_compact_slice(true, true)
        && cmd::M5_TVB_BLOCKS <= 48
        && cmd::G17P_TVB_BLOCKS <= 48
);

const G17P_MESH_TVB_BLOCKS: usize = cmd::G17P_PB_NORMAL_BLOCKS;
const TVB_EXTENSION_BLOCKS: usize = 64;
const TVB_GROWTH_RETRY: Delta = Delta::from_secs(1);
#[derive(Copy, Clone, PartialEq, Eq, Debug)]
pub(crate) enum TvbStep {
    Hold,
    Defer,
    Grow { idle: bool },
}

pub(crate) const fn tvb_step(
    blocks: usize, required: usize, idle: bool, deferred: bool, admitted: bool,
) -> TvbStep {
    if blocks >= required || (!idle && deferred) {
        TvbStep::Hold
    } else if !idle && !admitted { TvbStep::Defer } else {
        TvbStep::Grow { idle }
    }
}

pub(crate) const fn g17p_tvb_auto_target(
    used_pages: usize, current: usize, max_blocks: usize,
) -> Option<usize> {
    const PAGES: usize = cmd::G17P_PB_BLOCK_PAGES;
    if current >= max_blocks { return None; }
    let need = used_pages.saturating_mul(2).div_ceil(PAGES);
    let need = if need > max_blocks { max_blocks } else { need };
    if need <= current { return None; }
    let target = used_pages.saturating_mul(3).div_ceil(PAGES);
    Some(if target > max_blocks { max_blocks } else { target })
}

/// The share of the device's grown-target arena (`Firmware::alloc_target_va`, one arena for
/// every client) automatic heap growth leaves free, for other clients' heaps and grown targets:
/// a quarter. It is checked before the growth allocates, so clients growing at the same time
/// can each pass it; firmware grow requests and mesh growth are not limited by it.
const G17P_TVB_ARENA_RESERVE_DIV: u64 = 4;

/// `target` of an automatic G17P heap growth from `blocks`, cut so its extensions (`stride`
/// bytes of VA per block) fit in the arena's largest free range (`largest_free` of
/// `arena_bytes`) above the reserve. At most `blocks` when nothing fits.
pub(crate) const fn g17p_tvb_host_room(
    target: usize, blocks: usize, arena_bytes: u64, largest_free: u64, stride: u64,
) -> usize {
    if target <= blocks || stride == 0 { return target; }
    let room = largest_free.saturating_sub(arena_bytes / G17P_TVB_ARENA_RESERVE_DIV) / stride;
    let want = (target - blocks) as u64;
    if room >= want { target } else { blocks + room as usize }
}

pub(crate) const fn tvb_auto_step(
    blocks: usize, target: usize, idle: bool, deferred: bool, admitted: bool,
) -> TvbStep {
    if blocks >= target || deferred {
        TvbStep::Hold
    } else if !admitted { TvbStep::Defer } else {
        TvbStep::Grow { idle }
    }
}

fn should_defer_tvb(installed: &Result, added: usize, want: usize) -> bool {
    matches!(installed, Err(e) if *e != EAGAIN) || added < want
}

pub(crate) fn tvb_chunks(
    want: usize, partial: bool, mut allocate: impl FnMut(usize) -> Result,
) -> Result {
    let mut left = want;
    while left != 0 {
        let n = left.min(TVB_EXTENSION_BLOCKS);
        match allocate(n) {
            Ok(()) => left -= n,
            Err(e) if partial && left < want && (e == ENOMEM || e == ENOSPC) => break,
            Err(e) => return Err(e),
        }
    }
    Ok(())
}

struct PendingExtensions<'a> {
    vm: &'a Vm,
    exts: KVec<GrownObj>,
}

impl PendingExtensions<'_> {
    fn commit(&mut self, growth: &mut tvb::Growth, added: usize) {
        while let Some(ext) = self.exts.pop() {
            if let Err(PushError(ext)) = growth.exts.push_within_capacity(ext) {
                core::mem::forget(ext);
            }
        }
        growth.grown += added;
    }
}

impl Drop for PendingExtensions<'_> {
    fn drop(&mut self) {
        while let Some(ext) = self.exts.pop() {
            ext.discard(self.vm);
        }
    }
}

/// Idle window after which a drained SKSM render queue shrinks its grown TVB
/// extensions back to the base parameter buffer inventory, or an idle open SKSM
/// compute/render graph releases its bulk memory back to the OS.
pub(crate) const TVB_SHRINK_IDLE_NS: u64 = 5_000_000_000;
pub(crate) const SKSM_BULK_RECLAIM_IDLE_NS: u64 = TVB_SHRINK_IDLE_NS;
const TVB_SHRINK_IDLE_MS: u32 = 5_000;
const TVB_SHRINK_RETRY_MS: u32 = 1_000;

#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(crate) enum BulkReclaimDecision {
    Skip,
    ReclaimNow,
    Wait(u64),
}

#[derive(Copy, Clone, Debug)]
pub(crate) struct BulkReclaimState {
    pub(crate) has_bulk: bool,
    pub(crate) open: bool,
    pub(crate) claimed: bool,
    pub(crate) has_lane_backlog: bool,
    pub(crate) in_flight: bool,
    pub(crate) drained: bool,
    pub(crate) pool_settled: bool,
    pub(crate) healthy: bool,
    pub(crate) killed: bool,
    pub(crate) channel_ack_pending: bool,
    pub(crate) traversal_running: bool,
    pub(crate) restart_pending: bool,
    pub(crate) m5_install_pending: bool,
}

pub(crate) const fn sksm_idle_shrink_deferred(sleep_paused: bool, sksm_parked: bool) -> bool {
    sleep_paused || sksm_parked
}

/// When an engine's graphs last published a job. A kick restores the bulk memory of every graph
/// of its engine, so none of them is idle before the whole engine is.
pub(crate) fn engine_last_pub_ns(
    first: Option<u64>, siblings: impl Iterator<Item = u64>,
) -> u64 {
    siblings.fold(first.unwrap_or(0), u64::max)
}

/// When a kick last needed a grown pool of `pool_blocks` blocks: `now_ns` if this one asks for at
/// least half of them. Smaller steps are not worth a reclaim, which costs the next kick some ms.
pub(crate) const fn pool_needed_ns(
    needed_ns: u64, pool_blocks: usize, blocks: usize, now_ns: u64,
) -> u64 {
    if blocks.saturating_mul(2) >= pool_blocks { now_ns } else { needed_ns }
}

/// When one graph of an engine counts as last used. Its memory stays while the engine works, as
/// the next kick would restore it. But a kick only restores a grown pool in the size it asks for,
/// so a grown pool counts as used only by jobs that need about its size: a shader with a lot of
/// private memory can make it hundreds of MiB per graph.
pub(crate) fn graph_last_use_ns(engine_ns: u64, needed_ns: Option<u64>) -> u64 {
    needed_ns.unwrap_or(engine_ns)
}

pub(crate) const fn sksm_bulk_reclaim_due(
    s: BulkReclaimState,
    now_ns: u64,
    last_pub_ns: u64,
    pressed: bool,
) -> BulkReclaimDecision {
    if !s.has_bulk || !s.open || s.claimed || s.has_lane_backlog || s.in_flight
        || !s.drained || !s.pool_settled || !s.healthy || s.killed || s.channel_ack_pending
        || s.traversal_running || s.restart_pending || s.m5_install_pending
    {
        return BulkReclaimDecision::Skip;
    }
    if pressed {
        return BulkReclaimDecision::ReclaimNow;
    }
    let elapsed = now_ns.saturating_sub(last_pub_ns);
    if elapsed >= SKSM_BULK_RECLAIM_IDLE_NS {
        BulkReclaimDecision::ReclaimNow
    } else {
        BulkReclaimDecision::Wait(SKSM_BULK_RECLAIM_IDLE_NS - elapsed)
    }
}

#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(crate) enum TvbShrinkDecision {
    Skip,
    ShrinkNow,
    Wait(u64),
}

#[derive(Copy, Clone, Debug)]
pub(crate) struct TvbShrinkState {
    pub(crate) has_grown_tvb: bool,
    pub(crate) open: bool,
    pub(crate) claimed: bool,
    pub(crate) has_render_backlog: bool,
    pub(crate) in_flight: bool,
    pub(crate) drained: bool,
    pub(crate) healthy: bool,
    pub(crate) killed: bool,
    pub(crate) channel_ack_pending: bool,
    pub(crate) restart_pending: bool,
    pub(crate) m5_install_pending: bool,
}

pub(crate) const fn sksm_tvb_shrink_due(
    s: TvbShrinkState,
    now_ns: u64,
    last_pub_ns: u64,
    pressed: bool,
) -> TvbShrinkDecision {
    if !s.has_grown_tvb || !s.open || s.claimed || s.has_render_backlog || s.in_flight
        || !s.drained || !s.healthy || s.killed || s.channel_ack_pending || s.restart_pending
        || s.m5_install_pending
    {
        return TvbShrinkDecision::Skip;
    }
    if pressed {
        return TvbShrinkDecision::ShrinkNow;
    }
    let elapsed = now_ns.saturating_sub(last_pub_ns);
    if elapsed >= TVB_SHRINK_IDLE_NS {
        TvbShrinkDecision::ShrinkNow
    } else {
        TvbShrinkDecision::Wait(TVB_SHRINK_IDLE_NS - elapsed)
    }
}

struct TvbShrinkMeta {
    pb_layout: cmd::PbLayout,
    tvb_published: bool,
    pb_initialized: bool,
    needs_reconfig: bool,
    pb_token: u64,
}

/// Readies a retained M5 heap for its next VM. An owner that closes after its grown heap was
/// reclaimed leaves the header and block table at the grown size, so the page list alone is not
/// enough.
fn rebind_m5_heap(pb: &mut [u8], layout: cmd::PbLayout, base_blocks: &[u64]) -> Result {
    cmd::encode_sksm_pb_shrink(pb, layout, base_blocks).map(|_| ())
}

fn apply_tvb_shrink<E>(
    pb: &mut [u8],
    meta: &mut TvbShrinkMeta,
    base_blocks: &[u64],
    drained: bool,
    exts: &mut KVec<E>,
    grown: &mut usize,
    next_token: impl FnOnce() -> u64,
) -> Option<(u32, usize, KVec<E>)> {
    if !drained || (exts.is_empty() && *grown == 0) {
        return None;
    }
    let pages = cmd::encode_sksm_pb_shrink(pb, meta.pb_layout, base_blocks).ok()?;
    let freed_blocks = core::mem::take(grown);
    let freed_exts = core::mem::take(exts);
    meta.tvb_published = false;
    meta.pb_initialized = false;
    meta.needs_reconfig = true;
    meta.pb_token = next_token();
    Some((pages, freed_blocks, freed_exts))
}

const _: () = {
    let tpc_gtp_end = 0x0080_0000 + (sksm_render_slots(false) as u64) * DEFAULT_RECORD_STRIDE
        + TpcGeometry::default_for(true).bytes(true);
    let tvb_start = 0x0180_0000u64;
    let tvb_end = tvb_start + (cmd::G17P_TVB_BLOCKS as u64 - 1) * 0x28000 + 0x20000;
    assert!(tpc_gtp_end <= tvb_start);
    assert!(tvb_end <= sksm_render_compact_slice(false, false));
};
#[derive(Copy, Clone)]
pub(crate) struct SksmRenderLayout {
    is_m5: bool,
    is_hal400: bool,
    g17p_compact: bool,
    pb: cmd::PbLayout,
    has_gtp: bool,
    cbase: u64,
    ctrl_base: u64,
    pool_gva: u64,
}

impl SksmRenderLayout {
    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn new(pb: cmd::PbLayout, pair_idx: u32) -> Self {
        Self::new_for(pb, pb.m5, pair_idx)
    }
    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn new_for(pb: cmd::PbLayout, has_gtp: bool, pair_idx: u32) -> Self {
        Self::new_for_compact(pb, false, has_gtp, pair_idx)
    }
    pub(crate) fn new_for_compact(
        pb: cmd::PbLayout, g17p_compact: bool, has_gtp: bool, pair_idx: u32,
    ) -> Self {
        Self::new_for_compact_hal(pb, g17p_compact, has_gtp, false, pair_idx)
    }
    pub(crate) fn new_for_compact_hal(
        pb: cmd::PbLayout, g17p_compact: bool, has_gtp: bool, is_hal400: bool, pair_idx: u32,
    ) -> Self {
        let is_m5 = pb.m5;
        let slot = u64::from(pair_idx) & 31;
        let cbase = SKSM_RENDER_COMPACT_BASE + slot * sksm_render_compact_slice(is_m5, g17p_compact);
        let (ctrl_base, pool_gva) = if is_m5 { (0x81_0000_0000u64 + slot * 0x0800_0000, 0) } else if pb.wide_render_pool {
            (
                crate::target::G17P_WIDE_RENDER_CTRL_BASE
                    + slot * crate::target::G17P_WIDE_RENDER_CTRL_STRIDE,
                0,
            )
        } else {
            let rb = 0x70_6000_0000u64 + slot * 0x0400_0000;
            (rb, rb + 0x0020_0000)
        };
        Self { is_m5, is_hal400, g17p_compact, pb, has_gtp, cbase, ctrl_base, pool_gva }
    }
    #[inline]
    pub(crate) fn pb_page_bytes(&self) -> u64 { self.pb.page_bytes as u64 }
    #[inline]
    pub(crate) fn slots(&self) -> usize { sksm_render_slots(self.is_m5) }
    #[inline]
    pub(crate) fn tvb_geometry(&self) -> (usize, usize, u64) {
        if self.is_m5 {
            (cmd::M5_TVB_BLOCKS, 0x80000, 0x88000)
        } else {
            (cmd::G17P_TVB_BLOCKS, 0x20000, 0x28000)
        }
    }
    #[inline]
    pub(crate) fn target_bytes(&self) -> usize {
        TpcGeometry::default_for(self.has_gtp).bytes(self.has_gtp) as usize
    }
    #[inline]
    fn pool(&self) -> Option<SksmPoolLayout> {
        (!self.is_m5 && !self.pb.wide_render_pool)
            .then(|| SksmPoolLayout::new(false, true, self.pool_gva))
    }
    pub(crate) fn range(&self, obj: RendObj) -> (u64, u64) {
        let slots = self.slots() as u64;
        let target_gva = self.cbase + if self.is_hal400 { 0x0098_0000 } else { 0x0080_0000 };
        match obj {
            RendObj::TaKickRing => (self.ctrl_base, 0x20000),
            RendObj::FsKickRing => (self.ctrl_base + 0x0004_0000, 0x20000),
            RendObj::Descriptors => (
                self.ctrl_base + 0x0008_0000, slots * SKSM_RENDER_DESC_STRIDE as u64,
            ),
            RendObj::State => (
                self.cbase + 0x0008_0000, slots * sksm_state_slot_stride(self.is_hal400) as u64,
            ),
            RendObj::PbPageList => (self.cbase, self.pb_page_bytes()),
            RendObj::Metrics => {
                let off = if self.is_m5 { 0x30000 } else { 0x20000 };
                (self.cbase + off, PAGE_SIZE as u64)
            }
            RendObj::PbScratch => (self.cbase + 0x0004_0000, 4 * PAGE_SIZE as u64),
            RendObj::PbDiscard => (self.cbase + 0x0006_0000, 2 * PAGE_SIZE as u64),
            RendObj::Tvb => {
                let (n, blk, stride) = self.tvb_geometry();
                let at = if self.is_m5 { 0x01c0_0000 } else if self.has_gtp {
                    0x0180_0000
                } else { 0x0100_0000 };
                (self.cbase + at, ((n - 1) as u64) * stride + blk as u64)
            }
            RendObj::TargetRec => (target_gva, slots * DEFAULT_RECORD_STRIDE),
            RendObj::Tpc => (
                target_gva + slots * DEFAULT_RECORD_STRIDE, self.target_bytes() as u64,
            ),
            RendObj::Pool => self.pool().map_or((0, 0), |p| (p.gva, p.total as u64)),
        }
    }
    pub(crate) fn client_ranges(&self) -> [(u64, u64); SKSM_RENDER_MAPS.len()] {
        table_ranges(&SKSM_RENDER_MAPS, self.is_m5, false, |o| self.range(o))
    }
    #[inline]
    pub(crate) fn tvb_bytes(&self) -> usize { let (n, blk, _) = self.tvb_geometry(); n * blk }
    pub(crate) fn pinned_bytes(&self) -> usize {
        self.range(RendObj::State).1 as usize
            + SKSM_PB_AUX_BYTES
            + self.tvb_bytes()
            + self.range(RendObj::TargetRec).1 as usize
            + self.target_bytes()
            + self.pool().map_or(0, |p| p.total)
    }
    pub(crate) fn lower_ranges(&self) -> [(u64, u64); SKSM_RENDER_MAPS.len()] {
        let mut ranges = table_ranges(&SKSM_RENDER_MAPS, self.is_m5, true, |o| self.range(o));
        if self.is_m5 && self.g17p_compact {
            for (slot, m) in ranges.iter_mut().zip(SKSM_RENDER_MAPS.iter()) {
                if matches!(m.obj, RendObj::Metrics) {
                    *slot = self.range(m.obj);
                }
            }
        }
        ranges
    }
    pub(crate) fn bulk_client_ranges(&self) -> [(u64, u64); SKSM_RENDER_MAPS.len()] {
        bulk_only(&SKSM_RENDER_MAPS, self.client_ranges())
    }
    pub(crate) fn bulk_lower_ranges(&self) -> [(u64, u64); SKSM_RENDER_MAPS.len()] {
        bulk_only(&SKSM_RENDER_MAPS, self.lower_ranges())
    }
}

#[derive(Copy, Clone)]
pub(crate) struct SksmPoolLayout {
    is_m5: bool,
    j813: bool,
    is_hal400: bool,
    g17p_regs: bool,
    is_render: bool,
    gva: u64,
    dir_entries: u32,
    g18_block_list_off: usize,
    g18_dir_stride: u64,
    g18_dir_base_off: u64,
    g18_chunks: [u32; 2],
    g18_policy: u32,
    pub(crate) blocks: usize,
    pub(crate) blk_bytes: usize,
    pub(crate) table_bytes: usize,
    pub(crate) total: usize,
}

pub(crate) const G17P_POOL_PAGE_LIST_BYTES: usize = 0x20_0000;
const G17P_POOL_RUN_LIST_BYTES: usize = 0x1_0000;
const G17P_POOL_BLOCK_BYTES: usize = 0x10_0000;

impl SksmPoolLayout {
    pub(crate) fn new(is_m5: bool, is_render: bool, gva: u64) -> Self {
        if is_m5 {
            let board = crate::chip::m5_board();
            Self::m5_with_blocks(board, is_render, gva, DEFAULT_POOL_BLOCKS)
        } else {
            let blocks = if is_render { SKSM_G17P_RENDER_BLOCKS } else { SKSM_G17P_COMPUTE_BLOCKS };
            Self::g17p_with_blocks(is_render, gva, blocks)
        }
    }
    pub(crate) const fn g17p_with_blocks(is_render: bool, gva: u64, blocks: usize) -> Self {
        let table_bytes = G17P_POOL_PAGE_LIST_BYTES + G17P_POOL_RUN_LIST_BYTES;
        Self {
            is_m5: false, j813: false, is_hal400: false, g17p_regs: false, is_render, gva,
            dir_entries: 0, g18_block_list_off: 0, g18_dir_stride: 0, g18_dir_base_off: 0,
            g18_chunks: [0; 2], g18_policy: 0, blocks,
            blk_bytes: G17P_POOL_BLOCK_BYTES, table_bytes,
            total: table_bytes + blocks * G17P_POOL_BLOCK_BYTES,
        }
    }
    pub(crate) const fn m5_with_blocks(
        board: &crate::chip::M5Board, is_render: bool, gva: u64, blocks: usize,
    ) -> Self {
        let dir_entries = board.dir_entries();
        let blk_bytes = board.block_bytes();
        let stride = if board.j813_forms { 0x40 } else { 8 };
        let fl_bytes = if blocks == 0 {
            PAGE_SIZE
        } else {
            (blocks * stride + PAGE_SIZE - 1) & !(PAGE_SIZE - 1)
        };
        let table_bytes = (dir_entries as usize) * 8 + fl_bytes;
        Self {
            is_m5: true, j813: board.j813_forms, is_hal400: false, g17p_regs: board.g17p_regs,
            is_render, gva, dir_entries, g18_block_list_off: 0, g18_dir_stride: 0,
            g18_dir_base_off: 0, g18_chunks: [0; 2], g18_policy: 0, blocks, blk_bytes, table_bytes,
            total: table_bytes + blocks * blk_bytes,
        }
    }
    pub(crate) fn g18_with_blocks(
        is_render: bool, gva: u64, blocks: usize, uscs: u32, dir_lanes: u32,
    ) -> Result<Self> {
        let plan = hal400::UmaPlan::for_topology(uscs, dir_lanes)?;
        let blk_bytes = hal400::UMA_BLOCK_BYTES;
        if blocks == 0 || blocks > plan.block_count as usize {
            return Err(EINVAL);
        }
        let total = plan.table_bytes
            .checked_add(blocks.checked_mul(blk_bytes).ok_or(EINVAL)?)
            .ok_or(EINVAL)?;
        Ok(Self {
            is_m5: true, j813: true, is_hal400: true, g17p_regs: false, is_render, gva,
            dir_entries: plan.block_count, g18_block_list_off: plan.block_list_off,
            g18_dir_stride: plan.dir_stride, g18_dir_base_off: plan.dir_gpu_off,
            g18_chunks: if is_render {
                hal400::RENDER_CHUNK_COUNTERS
            } else {
                hal400::COMPUTE_CHUNK_COUNTERS
            },
            g18_policy: hal400::DEFAULT_POOL_POLICY,
            blocks, blk_bytes, table_bytes: plan.table_bytes, total,
        })
    }
    const fn with_g18_compute_plan(mut self, chunk_demand: u32) -> Self {
        self.g18_chunks = [0, chunk_demand];
        self.g18_policy = hal400::COMPUTE_PLANNED_POLICY;
        self
    }
    fn for_spec(
        spec: &crate::chip::ChipSpec, is_render: bool, gva: u64, blocks: usize, uscs: u32,
        dir_lanes: u32,
    ) -> Result<Self> {
        if spec.is_hal400() {
            Self::g18_with_blocks(is_render, gva, blocks, uscs, dir_lanes)
        } else {
            Ok(Self::m5_with_blocks(crate::chip::m5_board(), is_render, gva, blocks))
        }
    }
    #[inline]
    const fn m5_dir_bytes(&self) -> usize { (self.dir_entries as usize) * 8 }
    pub(crate) fn seed_tables(&self, mem: &PinnedPages) -> Result {
        if mem.size() < self.total { return Err(EINVAL); }
        if self.is_hal400 {
            let mut list: KVec<u8> = KVec::from_elem(0u8, 0x4000, GFP_KERNEL)?;
            let blocks_gva = self.gva + self.table_bytes as u64;
            for blk in 0..self.blocks {
                let va = blocks_gva + (blk as u64) * (self.blk_bytes as u64);
                let ent = hal400::encode_uma_block_slot(va, 0).ok_or(EINVAL)?;
                if blk * 4 + 4 > list.len() { return Err(EINVAL); }
                put_u32(&mut list, blk * 4, ent);
            }
            mem.write(self.g18_block_list_off, &list)?;
            return Ok(());
        }
        const CHUNK: usize = 0x1000;
        let mut chunk: KVec<u8> = KVec::with_capacity(CHUNK, GFP_KERNEL)?;
        chunk.resize(CHUNK, 0, GFP_KERNEL)?;
        for (off, len) in self.table_spans() {
            let mut at = off;
            while at < off + len {
                let n = (off + len - at).min(CHUNK);
                for i in 0..n / 8 { put_u64(&mut chunk, i * 8, self.table_qword(at / 8 + i)); }
                mem.write(at, &chunk[..n])?;
                at += n;
            }
        }
        Ok(())
    }
    fn reseed_tables(&self, mem: &PinnedPages) -> Result {
        if mem.size() < self.total { return Err(EINVAL); }
        mem.zero(0, self.table_bytes)?;
        self.seed_tables(mem)
    }
    pub(crate) fn table_spans(&self) -> [(usize, usize); 2] {
        if self.blocks == 0 { return [(0, 0); 2]; }
        if self.is_m5 {
            let pages_per_blk = self.blk_bytes / 0x1000;
            let fl_len = if self.j813 { (self.blocks - 1) * 0x40 + 8 } else { self.blocks * 8 };
            [(0, self.blocks * pages_per_blk * 8), (self.m5_dir_bytes(), fl_len)]
        } else {
            let run_stride = if self.is_render { 0x40 } else { 8 };
            [
                (0, self.blocks * 0x100 * 8),
                (G17P_POOL_PAGE_LIST_BYTES, (self.blocks - 1) * run_stride + 8),
            ]
        }
    }
    pub(crate) fn table_qword(&self, q: usize) -> u64 {
        let blocks_gva = self.gva + self.table_bytes as u64;
        let bva = |blk: usize| blocks_gva + (blk as u64) * (self.blk_bytes as u64);
        if self.is_m5 {
            let pages_per_blk = self.blk_bytes / 0x1000;
            let dir_q = self.m5_dir_bytes() / 8;
            if pages_per_blk != 0 && q < self.blocks * pages_per_blk {
                return bva(q / pages_per_blk) + ((q % pages_per_blk) as u64) * 0x1000;
            }
            if self.j813 {
                if q >= dir_q && (q - dir_q) % 8 == 0 && (q - dir_q) / 8 < self.blocks {
                    return bva((q - dir_q) / 8) | (((self.blk_bytes as u64) >> 12) << 52);
                }
            } else if q >= dir_q && q < dir_q + self.blocks {
                return bva(q - dir_q);
            }
            0
        } else {
            if q < self.blocks * 0x100 { return bva(q / 0x100) + ((q % 0x100) as u64) * 0x1000; }
            let run_q = G17P_POOL_PAGE_LIST_BYTES / 8;
            let stride_q = if self.is_render { 0x40 / 8 } else { 1 };
            if q >= run_q && (q - run_q) % stride_q == 0 && (q - run_q) / stride_q < self.blocks {
                let b = bva((q - run_q) / stride_q);
                return (b & 0x0000_ffff_ffff_f000) | (0x100u64 << 52);
            }
            0
        }
    }
    pub(crate) fn encode_m5_freelist(
        &self, fl_slot: u32, state_va: u64, completed: [u8; 8], ctrl: &mut [u8],
        row: &mut [u8; 0x40],
    ) {
        let freelist_gva = self.gva + self.m5_dir_bytes() as u64;
        if self.j813 {
            cmd::encode_sksm_freelist_j813(
                ctrl, fl_slot, self.gva, freelist_gva, state_va, self.blocks as u32,
                self.dir_entries, self.blk_bytes, self.is_render,
            );
            ctrl[0x54..0x5c].copy_from_slice(&completed);
        } else {
            cmd::encode_sksm_freelist_m5(
                ctrl, fl_slot, self.gva, freelist_gva, state_va, self.blocks as u32,
                self.dir_entries, self.blk_bytes, PAGE_SIZE, self.is_render,
            );
            ctrl[0x74..0x7c].copy_from_slice(&completed);
        }
        if self.g17p_regs {
            cmd::encode_sksm_page_pool_g17p_m5(
                row, self.gva, self.blocks, self.dir_entries, self.blk_bytes,
            );
        } else {
            cmd::encode_sksm_page_pool_m5(
                row, self.gva, freelist_gva, self.blocks, self.dir_entries, self.blk_bytes,
            );
        }
    }
    fn install_g18(
        &self, fw: &Firmware, fl_slot: u32, fl_ctrl: &FwObj, fl_state: &FwObj, zero_state: bool,
    ) {
        let preempt_val = if zero_state {
            0
        } else {
            fl_state.sync_for_cpu(0, 64);
            // SAFETY: `fl_state` is a 16 KiB coherent DMA page; preempt counter is at +0.
            unsafe { u64::from_le(core::ptr::read_volatile(fl_state.cpu.cast::<u64>())) }
        };
        let mut state_bytes = hal400::encode_pool_ctrl(&hal400::PoolCtrl {
            stats_id: 1,
            grow_eng: 2,
            prio: 2,
            dir_gva: self.gva + self.g18_dir_base_off,
            dir_stride: self.g18_dir_stride,
            chunks: self.g18_chunks,
            list_gva: self.gva + self.g18_block_list_off as u64,
            blocks: self.blocks as u32,
            units_64k: (self.blk_bytes >> 16) as u32,
            sma_mode: 0,
            preempt_gva: fl_state.gpu_va,
            preempt_val,
            is_compute: !self.is_render,
            policy: self.g18_policy,
        });
        put_u32(&mut state_bytes, 0x08, fl_slot);
        let mut prefix = [0u8; hal400::UMA_STATE_PREFIX_BYTES];
        prefix.copy_from_slice(&state_bytes[..hal400::UMA_STATE_PREFIX_BYTES]);
        let desc = hal400::pack_uma_desc(&prefix, fw.g18_sma_masks());
        // SAFETY: `fl_ctrl` & `fl_state` are 16 KiB coherent DMA pages.
        unsafe {
            core::ptr::write_bytes(fl_ctrl.cpu, 0, 0x100);
            core::ptr::copy_nonoverlapping(
                state_bytes.as_ptr(), fl_ctrl.cpu, hal400::UMA_POOL_CTRL_BYTES,
            );
            if zero_state {
                core::ptr::write_bytes(fl_state.cpu, 0, 0x40);
            }
        }
        fl_ctrl.clean_range(0, 0x100);
        if zero_state {
            fl_state.clean_range(0, 0x40);
        }
        fw.sksm_install_page_pool_g18(fl_slot, &desc);
    }
    fn install(&self, fw: &Firmware, fl_slot: u32, fl_ctrl: &FwObj, fl_state: &FwObj) {
        if self.is_hal400 {
            self.install_g18(fw, fl_slot, fl_ctrl, fl_state, true);
            return;
        }
        if self.is_m5 {
            let mut row = [0u8; 0x40];
            // SAFETY: `fl_ctrl` & `fl_state` are 16 KiB coherent DMA pages.
            unsafe {
                let cs = core::slice::from_raw_parts_mut(fl_ctrl.cpu, 0x100);
                self.encode_m5_freelist(fl_slot, fl_state.gpu_va, [0; 8], cs, &mut row);
                core::ptr::write_bytes(fl_state.cpu, 0, 0x40);
            }
            fl_ctrl.clean_range(0, 0x100);
            fl_state.clean_range(0, 0x40);
            fw.sksm_install_page_pool_m5(fl_slot, &row);
        } else {
            // SAFETY: `fl_ctrl` & `fl_state` are 16 KiB coherent DMA pages.
            unsafe {
                let cs = core::slice::from_raw_parts_mut(fl_ctrl.cpu, 0x80);
                let ss = core::slice::from_raw_parts_mut(fl_state.cpu, 0x40);
                cmd::encode_sksm_freelist_g17p(
                    cs, ss, fl_slot, self.gva, self.gva + G17P_POOL_PAGE_LIST_BYTES as u64,
                    fl_state.gpu_va, self.blocks as u32, self.is_render,
                );
            }
            fl_ctrl.clean_range(0, 0x80);
            fl_state.clean_range(0, 0x40);
            fw.sksm_install_page_pool_g17p(fl_slot, self.gva, self.blocks, self.is_render);
        }
    }
    fn reinstall_m5(&self, fw: &Firmware, fl_slot: u32, fl_ctrl: &FwObj, fl_state: &FwObj) {
        if self.is_hal400 {
            self.install_g18(fw, fl_slot, fl_ctrl, fl_state, false);
            return;
        }
        let mut completed = [0u8; 8];
        let off = if self.j813 { 0x54 } else { 0x74 };
        fl_ctrl.sync_for_cpu(0x40, 64);
        // SAFETY: `fl_ctrl` is a 16 KiB coherent DMA page; `off + 8` is inside its first 0x100.
        unsafe { core::ptr::copy_nonoverlapping(fl_ctrl.cpu.add(off), completed.as_mut_ptr(), 8); }
        self.reinstall_m5_completed(fw, fl_slot, fl_ctrl, fl_state, completed);
    }
    fn reinstall_m5_completed(
        &self, fw: &Firmware, fl_slot: u32, fl_ctrl: &FwObj, fl_state: &FwObj, completed: [u8; 8],
    ) {
        if self.is_hal400 {
            self.install_g18(fw, fl_slot, fl_ctrl, fl_state, false);
            return;
        }
        let mut row = [0u8; 0x40];
        // SAFETY: `fl_ctrl` is a 16 KiB coherent DMA page; only its first 0x100 bytes are used.
        unsafe {
            let cs = core::slice::from_raw_parts_mut(fl_ctrl.cpu, 0x100);
            self.encode_m5_freelist(fl_slot, fl_state.gpu_va, completed, cs, &mut row);
        }
        fl_ctrl.clean_range(0, 0x100);
        fw.sksm_install_page_pool_m5(fl_slot, &row);
    }
    fn reinstall_g17p_submitted(
        &self, fw: &Firmware, fl_slot: u32, fl_ctrl: &FwObj, fl_state: &FwObj,
    ) {
        fl_state.sync_for_cpu(0, 64);
        // SAFETY: `fl_state` is a 16 KiB coherent DMA page; the host submitted counter is at +0.
        let submitted = unsafe {
            u64::from_le(core::ptr::read_volatile(fl_state.cpu.cast::<u64>()))
        }
        .to_le_bytes();
        self.reinstall_g17p_completed(fw, fl_slot, fl_ctrl, fl_state, submitted);
    }
    fn reinstall_g17p_completed(
        &self, fw: &Firmware, fl_slot: u32, fl_ctrl: &FwObj, fl_state: &FwObj, completed: [u8; 8],
    ) {
        let len = if self.is_render { fl_ctrl.size } else { 0x80 };
        // SAFETY: `fl_ctrl` is a coherent DMA page of `fl_ctrl.size >= 0x80` bytes; render
        // reloads rewrite the complete control page (matching stock `RenderPool::repopulate()`)
        // while preserving `completed` at `+0x54..+0x5c`.
        unsafe {
            let cs = core::slice::from_raw_parts_mut(fl_ctrl.cpu, len);
            encode_g17p_reinstall_ctrl(
                cs, fl_slot, self.gva, fl_state.gpu_va, self.blocks as u32, self.is_render,
                completed,
            );
        }
        if self.is_render {
            fl_ctrl.clean_all();
            shim::dsb_sy();
        } else {
            fl_ctrl.clean_range(0, 0x80);
        }
        fw.sksm_install_page_pool_g17p(fl_slot, self.gva, self.blocks, self.is_render);
    }
}

pub(crate) fn encode_g17p_reinstall_ctrl(
    ctrl: &mut [u8], fl_slot: u32, page_list_gva: u64, state_gva: u64, blocks: u32,
    is_render: bool, completed: [u8; 8],
) {
    if ctrl.len() > 0x80 {
        ctrl[0x80..].fill(0);
    }
    let mut state = [0u8; 0x40];
    cmd::encode_sksm_freelist_g17p(
        ctrl, &mut state, fl_slot, page_list_gva, page_list_gva + G17P_POOL_PAGE_LIST_BYTES as u64,
        state_gva, blocks, is_render,
    );
    ctrl[0x54..0x5c].copy_from_slice(&completed);
}

pub(crate) fn freelist_counters_match(
    submitted: u64, first: [u8; 8], second: [u8; 8],
) -> bool {
    u64::from_le_bytes(first) == submitted && second == first
}

fn sksm_freelist_counters_settled(
    is_hal400: bool, is_m5_non_j813: bool, fl_ctrl: &FwObj, fl_state: &FwObj,
) -> bool {
    // HAL400 UMA pools do not expose the M5 64-bit freelist submitted/completed
    // counters at fl_ctrl + 0x54/0x74; return true until HAL400 UMA idle
    // readback is wired for PB-grow/S2R.
    if is_hal400 { return true; }
    let completed_off = if is_m5_non_j813 { 0x74 } else { 0x54 };
    let read_completed = || -> [u8; 8] {
        let mut bytes = [0u8; 8];
        fl_ctrl.sync_for_cpu(0x40, 64);
        // SAFETY: `fl_ctrl` is a 16 KiB coherent DMA page; `completed_off + 8 <= 0x80`.
        unsafe {
            let ptr = fl_ctrl.cpu.add(completed_off);
            for (i, b) in bytes.iter_mut().enumerate() {
                *b = core::ptr::read_volatile(ptr.add(i));
            }
        }
        bytes
    };
    fl_state.sync_for_cpu(0, 64);
    // SAFETY: `fl_state` is a 16 KiB coherent DMA page; offset 0 holds the u64 submitted count.
    let submitted = unsafe { u64::from_le(core::ptr::read_volatile(fl_state.cpu.cast::<u64>())) };
    core::sync::atomic::fence(Ordering::Acquire);
    let first = read_completed();
    core::sync::atomic::fence(Ordering::Acquire);
    let second = read_completed();
    core::sync::atomic::fence(Ordering::Acquire);
    freelist_counters_match(submitted, first, second)
}

pub(crate) fn sksm_pool_settled(
    is_m5: bool, pool_used: bool, cur_rgen: u64, fl_synced_rgen: u64,
    counters_settled: impl FnOnce() -> bool,
) -> bool {
    is_m5 || !pool_used || cur_rgen != fl_synced_rgen || counters_settled()
}

pub(crate) fn sksm_render_pool_settled(
    is_m5: bool, pool_used: bool, cur_rgen: u64, fl_synced_rgen: u64,
    counters_settled: impl FnOnce() -> bool,
) -> bool {
    sksm_pool_settled(is_m5, pool_used, cur_rgen, fl_synced_rgen, counters_settled)
}

pub(crate) fn sksm_render_pool_rgen_on_kick(
    is_m5: bool, pool_used: bool, fl_synced_rgen: u64, prep_rgen: u64,
    counters_settled: impl FnOnce() -> bool,
) -> u64 {
    if !is_m5 && (!pool_used || counters_settled()) {
        prep_rgen
    } else {
        fl_synced_rgen
    }
}

pub(crate) const fn sksm_idle_shrink_claimed(
    comp_claimed: bool, render_claimed: bool, is_render: bool,
) -> bool {
    if is_render { render_claimed } else { comp_claimed }
}

pub(crate) struct SksmComputeGraph {
    fw: Arc<Firmware>,
    _retained_charge: gem::MemReservation,
    pub(crate) qid: u32,
    is_m5: bool,
    is_v26b123: bool,
    is_hal400: bool,
    lay: SksmComputeLayout,
    registered: Option<u8>,
    registered_sleep_epoch: u64,
    mapped_vm_id: u32,
    mapped_asid: u32,
    stamp_base: u64,
    last_reset_gen: u64,
    needs_reconfig: bool,
    needs_steady_cfg: bool,
    kick_ring: FwObj,
    kick_gva: u64,
    descriptors: FwObj,
    desc_gva: u64,
    graph: FwObj,
    support: FwObj,
    records: FwObj,
    cfg_records: Option<FwObj>,
    m5_ticks: Option<FwObj>,
    pub(crate) ctx: ContextBinding<Arc<SksmContext>>,
    preempt: FwObj,
    preempt_gva: u64,
    usage: FwObj,
    usage_gva: u64,
    operand: FwObj,
    operand_gva: u64,
    context_high: Option<FwObj>,
    fl_ctrl: FwObj,
    fl_state: FwObj,
    bulk: Option<SksmComputeBulk>,
    bulk_scrub: BulkScrub,
    pool_bytes: usize,
    grown_pool: Option<GrownPool>,
    g18_hwm: Option<hal400::ComputePoolHwm>,
    comp_last_pub_ns: u64,
    grown_pool_last_pub_ns: u64,
    fl_slot: u32,
    fl_gen: u64,
    /// Reset generation at which `fl_ctrl + 0x54` was last known synced with `fl_state + 0`.
    fl_synced_rgen: u64,
    pool_used: bool,
    item_prod: u32,
    desc_slots: usize,
    rec_item_end: [Option<u32>; SKSM_COMP_REC_SLOTS],
    desc_item_end: [Option<u32>; SKSM_COMP_DESC_SLOTS],
    last_target_stamp: Option<u32>,
    submitted: u64,
    binding_start: u64,
    wn_since: Option<u64>,
    room_since: Option<u64>,
    m5_installed: bool,
    m5_cfg_published: bool,
    m5_install_end: Option<(u32, u64, u64)>,
    consume_since: Option<u64>,
    policy: SksmPolicy,
    owner_pid: u32,
    started: u8,
    kick_parent: KickParent,
    kill_cookie: u64,
    /// Persists firmware kill ack even if the rolling cookie ring wraps.
    kill_acked: AtomicBool,
    /// Reset generation (+1) at which `ContextKilled` was first observed settled.
    kill_ack_rgen: AtomicU64,
    quarantine_rgen: u64,
    quarantined_undrained: bool,
    pinned_vm: Option<Arc<Vm>>,
    quarantine_claim: Option<QuotaClaim>,
    pub(crate) held_until_stop: bool,
}

struct SksmComputeBulk {
    pool: Arc<PinnedPages>,
    _charge: gem::MemReservation,
}

struct ReclaimedComputeBulk {
    _bulk: SksmComputeBulk,
    client_ranges: [(u64, u64); SKSM_COMPUTE_MAPS.len()],
    grown_pool: Option<GrownPool>,
}

impl ReclaimedComputeBulk {
    #[inline(never)]
    fn discard(mut self: KBox<Self>, vm: &Vm) {
        vm.unmap_internal_ranges(&self.client_ranges);
        if let Some(gp) = self.grown_pool.take() {
            vm.unmap_internal_ranges(&[(gp.obj.gva, gp.obj.bytes)]);
            drop(gp);
        }
        drop(self);
    }
}

fn map_compute_bulk_client(
    vm: &Vm, fw: &Firmware, lay: &SksmComputeLayout, bulk: &SksmComputeBulk,
) -> Result {
    for m in SKSM_COMPUTE_MAPS.iter().filter(|m| m.bulk) {
        let src = match m.obj {
            CompObj::Pool => {
                let pool = lay.pool();
                MapPages::SplitCachedTail {
                    pages: bulk.pool.range(0, pool.total)?,
                    table_bytes: pool.table_bytes,
                }
            }
            _ => MapPages::None,
        };
        if let Err(e) = map_graph_range(
            Some(vm), fw, lay.range(m.obj), m.perm(lay.is_m5), LowerMap::None, src,
        ) {
            vm.unmap_internal_ranges(&lay.bulk_client_ranges());
            return Err(e);
        }
    }
    Ok(())
}

fn charge_retained(
    ddev: &AuroraDrmDevice<kernel::drm::Registered>, objs: &[&FwObj], extras: &[Option<&FwObj>],
) -> gem::MemReservation {
    let bytes = retained_bytes(
        objs.iter().map(|o| o.size), extras.iter().map(|o| o.map(|o| o.size)),
    );
    ddev.registration_data_with(|reg| gem::MemReservation::kernel(&reg.ledger, bytes))
}

pub(crate) fn retained_bytes(
    objs: impl Iterator<Item = usize>, extras: impl Iterator<Item = Option<usize>>,
) -> u64 { objs.chain(extras.flatten()).map(|size| size as u64).sum() }

pub(crate) struct WnWords {
    next: core::sync::atomic::AtomicU32,
}

impl WnWords {
    pub(crate) const fn new() -> Self {
        Self { next: core::sync::atomic::AtomicU32::new(0x40) }
    }
    pub(crate) fn claim_with(
        &self, claim: impl FnOnce(u64, &mut u32) -> Option<(usize, u32)>,
    ) -> Option<(usize, u32)> {
        let owner = core::ptr::from_ref(self) as usize as u64;
        let mut next = self.next.load(Ordering::Relaxed);
        let claimed = claim(owner, &mut next);
        self.next.store(next, Ordering::Relaxed);
        claimed
    }
}

pub(crate) struct ContextBinding<T> {
    current: T,
    bound: Option<T>,
}

impl<T> ContextBinding<T> {
    pub(crate) fn new(current: T) -> Self {
        Self { current, bound: None }
    }
    pub(crate) fn rebind(&mut self, ctx: T) -> Option<T> {
        let old = core::mem::replace(&mut self.current, ctx);
        if self.bound.is_none() {
            self.bound = Some(old);
            None
        } else { Some(old) }
    }
    pub(crate) fn consumed(&mut self) -> Option<T> { self.bound.take() }
    pub(crate) fn current(&self) -> &T { &self.current }
}

impl<T> core::ops::Deref for ContextBinding<T> {
    type Target = T;
    fn deref(&self) -> &T { &self.current }
}

impl ContextBinding<Arc<SksmContext>> {
    pub(crate) fn note_retained(&self) {
        self.current.mark.note_retained();
        if let Some(ctx) = &self.bound { ctx.mark.note_retained(); }
    }
    pub(crate) fn poison(&self) {
        self.current.poison();
        if let Some(ctx) = &self.bound { ctx.poison(); }
    }
    fn release_freelist(&self, generation: u64, slot: u32) -> bool {
        let released = self.current.fw.sksm_release_freelist(generation, slot);
        if !released { self.poison(); }
        released
    }
}

pub(crate) struct CtxReturnMark(AtomicU64);

impl CtxReturnMark {
    const UNSEEN: u64 = 0;
    const STRICT: u64 = u64::MAX - 1;
    const RETAINED: u64 = u64::MAX;
    pub(crate) fn new() -> Self { Self(AtomicU64::new(Self::UNSEEN)) }
    pub(crate) fn expose(&self) {
        let _ = self.0.compare_exchange(
            Self::UNSEEN, Self::STRICT, Ordering::AcqRel, Ordering::Acquire,
        );
    }
    pub(crate) fn note_retained(&self) { self.0.store(Self::RETAINED, Ordering::Release); }
    pub(crate) fn note_released(&self, witnessed: u64) {
        let _ = self.0.compare_exchange(
            Self::STRICT, witnessed.clamp(1, Self::STRICT - 1), Ordering::AcqRel, Ordering::Acquire,
        );
    }
    pub(crate) fn fence(&self, strict: impl FnOnce() -> u64) -> u64 {
        match self.0.load(Ordering::Acquire) {
            Self::STRICT | Self::RETAINED => strict(),
            witnessed => witnessed,
        }
    }
}

#[pin_data(PinnedDrop)]
pub(crate) struct SksmContext {
    fw: Arc<Firmware>,
    page: FwObj,
    mark: CtxReturnMark,
    poisoned: AtomicBool,
    _charge: gem::MemReservation,
    qids: [core::sync::atomic::AtomicU64; 2],
    qos_id: u8,
    #[pin]
    kill_lock: Mutex<()>,
    kill_cookie: core::sync::atomic::AtomicU64,
    released: AtomicBool,
    published: core::sync::atomic::AtomicBool,
    wn_words: WnWords,
}

impl SksmContext {
    #[inline(never)]
    fn new(
        ddev: &AuroraDrmDevice<kernel::drm::Registered>, fw: &Arc<Firmware>,
    ) -> Result<Arc<Self>> {
        let mut page = fw.alloc_sksm_context_page_nosync()?;
        if fw.is_killed_sched_page(page.gpu_va) {
            page.set_cached_return(0, true);
            return Err(EBUSY);
        }
        let charge = ddev.registration_data_with(|reg| {
            gem::MemReservation::kernel(&reg.ledger, page.size as u64)
        });
        let qos_id = fw.sksm_qos_acquire_id().ok_or(EBUSY)?;
        // SAFETY: `page` is 48 KiB of zeroed WriteCombined DMA memory.
        unsafe { seed_sksm_ctx_state_wc(page.cpu, page.gpu_va) };
        fw.sync_and_tlbi_fw();
        Arc::pin_init(
            pin_init!(Self {
                fw: fw.clone(),
                page,
                mark: CtxReturnMark::new(),
                poisoned: AtomicBool::new(false),
                _charge: charge,
                qos_id,
                qids: [
                    core::sync::atomic::AtomicU64::new(0), core::sync::atomic::AtomicU64::new(0),
                ],
                kill_lock <- new_mutex!(()),
                kill_cookie: core::sync::atomic::AtomicU64::new(0),
                released: AtomicBool::new(false),
                published: core::sync::atomic::AtomicBool::new(false),
                wn_words: WnWords::new(),
            }),
            GFP_KERNEL,
        )
    }
    pub(crate) fn scheduler_va(&self) -> u64 { self.page.gpu_va }
    fn va(&self) -> u64 { self.page.gpu_va }
    fn work_head_va(&self) -> u64 { self.page.gpu_va + 0x8100 }
    fn wn_words(&self) -> &WnWords { &self.wn_words }
    fn qos_id(&self) -> u32 { u32::from(self.qos_id) }
    fn cpu(&self) -> *mut u8 { self.page.cpu }
    fn note_qid(&self, qid: u32) {
        self.mark.expose();
        if qid < 128 {
            self.qids[(qid / 64) as usize].fetch_or(1u64 << (qid % 64), Ordering::Relaxed);
        }
    }
    pub(crate) fn qid_mask(&self) -> u128 {
        u128::from(self.qids[0].load(Ordering::Relaxed))
            | (u128::from(self.qids[1].load(Ordering::Relaxed)) << 64)
    }
    pub(crate) fn kill(self: &Arc<Self>, cookie: u64, post: bool, failed: bool) -> u64 {
        let _guard = self.kill_lock.lock();
        if self.released.load(Ordering::Acquire) { return 0; }
        self.poison();
        let held = self.kill_cookie.load(Ordering::Acquire);
        if held != 0 || !post { return held; }
        self.kill_cookie.store(cookie, Ordering::Release);
        self.fw.kill_or_hold(self, cookie, failed);
        cookie
    }
    pub(crate) fn watchdog_kill(&self, cookie: u64) -> Option<bool> {
        let _guard = self.kill_lock.lock();
        if self.kill_cookie.load(Ordering::Acquire) != 0 || self.released.load(Ordering::Acquire) {
            return None;
        }
        let killed = self.fw.sksm_context_kill(self.scheduler_va(), cookie);
        if killed { self.poison(); self.kill_cookie.store(cookie, Ordering::Release); }
        Some(killed)
    }
    fn release_scheduler_state(self: &Arc<Self>, fallback_cookie: u64) {
        let _guard = self.kill_lock.lock();
        if self.kill_cookie.load(Ordering::Acquire) != 0 || self.released.load(Ordering::Acquire) {
            return;
        }
        if self.fw.sksm_release_scheduler_state(self.cpu(), self.scheduler_va()) {
            self.released.store(true, Ordering::Release);
            self.mark.note_released(self.fw.sksm_control_witnessed());
        } else {
            self.poison();
            self.kill_cookie.store(fallback_cookie, Ordering::Release);
            self.fw.kill_or_hold(self, fallback_cookie, false);
        }
    }
    fn note_published(&self) { self.mark.expose(); self.published.store(true, Ordering::Relaxed); }
    pub(crate) fn poison(&self) { self.poisoned.store(true, Ordering::Release); }
    fn poisoned(&self) -> bool { self.poisoned.load(Ordering::Acquire) }
    fn kill_cookie(&self) -> u64 { self.kill_cookie.load(Ordering::Acquire) }
    fn killed(&self) -> bool { self.kill_cookie() != 0 }
}

#[pinned_drop]
impl PinnedDrop for SksmContext {
    fn drop(self: Pin<&mut Self>) {
        let seen = self.qid_mask() != 0;
        let killed = self.killed();
        let poisoned = self.poisoned();
        let qid_mask = self.qid_mask();
        let qos_id = self.qos_id;
        // SAFETY: `page` (`FwObj`) is `Unpin` and `self` is being dropped.
        let this = unsafe { self.get_unchecked_mut() };
        if killed || poisoned {
            this.page.set_cached_return(0, true);
            if killed {
                let page = core::mem::replace(&mut this.page, FwObj::empty());
                this.fw.park_killed_sched_page(qid_mask, page);
            }
        } else {
            let fence = this.mark.fence(|| this.fw.control_fence());
            this.page.set_cached_return(fence, false);
        }
        this.fw.sksm_qos_release_id(qos_id, seen);
    }
}

impl SksmComputeBulk {
    #[inline(never)]
    fn new(
        ddev: &AuroraDrmDevice<kernel::drm::Registered>, lay: &SksmComputeLayout,
    ) -> Result<Self> {
        let charge = ddev.registration_data_with(|reg| {
            gem::MemReservation::kernel(&reg.ledger, lay.pinned_bytes() as u64)
        });
        let bound_dev: &Device<Bound> = ddev.as_ref().as_ref();
        let pool = lay.pool();
        let mem = Arc::new(PinnedPages::new(bound_dev.as_raw(), pool.total)?, GFP_KERNEL)?;
        pool.seed_tables(&mem)?;
        Ok(Self { pool: mem, _charge: charge })
    }
}

#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(crate) struct KickParent {
    previous: bool,
}

impl KickParent {
    pub(crate) const fn none() -> Self {
        Self { previous: false }
    }
    pub(crate) fn take(&mut self, prev_ts: u64) -> u64 {
        let parent = if self.previous { prev_ts } else { 0 };
        self.previous = true;
        parent
    }
    pub(crate) fn clear(&mut self) { self.previous = false; }
}

#[derive(Copy, Clone, Default)]
pub(crate) struct BulkScrub {
    state: BulkState,
    gen: u32,
}

#[derive(Copy, Clone, Default)]
enum BulkState {
    #[default]
    Dirty,
    Scrubbing,
    Scrubbed,
    Failed,
    Fresh,
}

impl BulkScrub {
    pub(crate) fn fresh(&mut self) {
        self.gen = self.gen.wrapping_add(1);
        self.state = BulkState::Fresh;
    }
    pub(crate) fn dropped(&mut self) {
        self.gen = self.gen.wrapping_add(1);
        self.state = BulkState::Dirty;
    }
    pub(crate) fn mapped(&mut self) { self.state = BulkState::Dirty; }
    pub(crate) const fn pending(&self) -> bool { matches!(self.state, BulkState::Dirty) }
    pub(crate) fn begin(&mut self) -> Option<u32> {
        if !self.pending() { return None; }
        self.state = BulkState::Scrubbing;
        Some(self.gen)
    }
    pub(crate) fn finish(&mut self, gen: u32, ok: bool) {
        if matches!(self.state, BulkState::Scrubbing) && self.gen == gen {
            self.state = if ok { BulkState::Scrubbed } else { BulkState::Failed };
        }
    }
    pub(crate) const fn usable(&self) -> bool {
        matches!(self.state, BulkState::Scrubbed | BulkState::Fresh)
    }
}

pub(crate) struct BulkScrubJob {
    gen: u32,
    mem: Arc<PinnedPages>,
    pool: SksmPoolLayout,
    pool_bytes: usize,
}

impl BulkScrubJob {
    pub(crate) fn begin_compute(
        scrub: &mut BulkScrub,
        mem: Arc<PinnedPages>,
        lay: &SksmComputeLayout,
    ) -> Option<Self> {
        let gen = scrub.begin()?;
        let pool = lay.pool();
        Some(Self { gen, mem, pool, pool_bytes: pool.total })
    }
    pub(crate) fn gen(&self) -> u32 { self.gen }
    pub(crate) fn run(&self) -> Result {
        let data = self.pool_bytes.saturating_sub(self.pool.table_bytes);
        self.mem.zero(self.pool.table_bytes, data)?;
        self.pool.reseed_tables(&self.mem)?;
        shim::dsb_sy();
        Ok(())
    }
}

pub(crate) fn release_after_unmap<B>(unmap: impl FnOnce(), bulk: B) { unmap(); drop(bulk); }
fn zero_fw_obj(obj: &FwObj) { zero_fw_obj_except(obj, 0, 0); }
fn zero_fw_obj_except(obj: &FwObj, keep_off: usize, keep_len: usize) {
    if obj.cpu.is_null() || obj.size == 0 { return; }
    let keep_off = keep_off.min(obj.size);
    let keep_end = keep_off.saturating_add(keep_len).min(obj.size);
    // SAFETY: both ranges lie within the `obj.size` bytes of coherent DMA memory at `obj.cpu`.
    unsafe {
        core::ptr::write_bytes(obj.cpu, 0, keep_off);
        core::ptr::write_bytes(obj.cpu.add(keep_end), 0, obj.size - keep_end);
    }
    obj.clean_all();
}

fn seed_pointer_blocks(buf: &mut [u8], offsets: [usize; 2], v26: bool) {
    for off in offsets {
        let block = &mut buf[off..off + 0x80];
        if v26 {
            cmd::encode_sksm_pointer_block_v25g83(block);
        } else { cmd::encode_sksm_pointer_block(block); }
    }
}

#[inline]
fn kick_entry_off(ts: u64) -> usize { ((ts & 0xff) as usize) * 0x200 }
#[inline]
pub(crate) fn sksm_item_consumed(prod: u32, done: u32, end: u32) -> bool {
    let count = SKSM_ITEM_RING_ENTRIES;
    let p = prod % count;
    let c = done % count;
    let unconsumed = (p + count - c) % count;
    let following = (p + count - (end % count)) % count;
    unconsumed <= following
}

struct WnClaim<'a> {
    vm: &'a Vm,
    idx: usize,
    word: u32,
}

impl WnClaim<'_> {
    fn keep(self, slot: &StampSlot, stamp: u64, ctx_cpu: *mut u8, min_comp: u32) -> (u32, usize) {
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

struct SharedWn<'a> {
    open: Option<WnShare<'a>>,
    limit: usize,
}

struct WnShare<'a> {
    vm: &'a Vm,
    idx: usize,
    word: u32,
    rgen: u64,
    len: usize,
    kicks: u32,
    outputs: bool,
}

impl Drop for WnShare<'_> {
    fn drop(&mut self) { self.vm.close_sksm_wn(self.idx); }
}

enum WnTurn<'a> {
    Own(WnClaim<'a>),
    Shared(WnShare<'a>),
}

const RENDER_WN_KICKS: u32 = 2;
const COMPUTE_WN_KICKS: u32 = 1;

impl<'a> SharedWn<'a> {
    fn new(is_m5: bool) -> Self {
        Self { open: None, limit: wn_batch_limit(is_m5) }
    }
    fn take_share(&mut self, rgen: u64, query_access: bool) -> Option<WnShare<'a>> {
        let share = self.open.take()?;
        (share.rgen == rgen && !wn_split_before(share.len, self.limit, share.outputs, query_access))
            .then_some(share)
    }
}

impl<'a> WnTurn<'a> {
    #[allow(clippy::too_many_arguments)]
    fn commit(
        self, slot: &StampSlot, stamp: u64, ctx_cpu: *mut u8, rgen: u64, outputs: bool, kicks: u32,
    ) -> (WnShare<'a>, Option<u32>) {
        match self {
            Self::Own(claim) => {
                let vm = claim.vm;
                let (word, idx) = claim.keep(slot, stamp, ctx_cpu, kicks);
                let share = WnShare { vm, idx, word, rgen, len: 1, kicks, outputs };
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

enum WnClaimed<'a> {
    Claimed(WnClaim<'a>),
    Busy(Option<Fence>),
}

#[inline(always)]
#[allow(clippy::too_many_arguments)]
fn acquire_sksm_wn<'a>(
    shared: &mut SharedWn<'a>, fw: &Firmware, vm: &'a Vm, wn_words: &WnWords,
    wn_since: &mut Option<u64>, prep_rgen: u64, query_access: bool, from_kick: bool, wait_ms: u32,
    db: &mut KickDoorbells<'_>, wn: &mut Option<WnClaim<'a>>, wn_share: &mut Option<WnShare<'a>>,
) -> Result<Option<Option<Fence>>> {
    *wn_share = shared.take_share(prep_rgen, query_access);
    if wn_share.is_none() {
        match claim_sksm_wn(fw, vm, wn_words, wn_since, from_kick, wait_ms, db)? {
            WnClaimed::Claimed(c) => *wn = Some(c),
            WnClaimed::Busy(next) => return Ok(Some(next)),
        }
    }
    Ok(None)
}

fn claim_sksm_wn<'a>(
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

/// # Safety
/// `ctx_cpu` must point to the 48 KiB WriteCombined context object (`SksmContext`) and
/// `wn_idx < 63`.
unsafe fn init_sksm_work_node_wc(
    ctx_cpu: *mut u8, ctx_gpu_va: u64, wn_idx: usize, wn_word: u32, kicks: u32,
) {
    let wn_off = 0x4000 + wn_idx * 0x100;
    let wn_cnt_off = 0x8200 + wn_idx * 0x40;
    // SAFETY: Caller guarantees `ctx_cpu` covers `0xc000` bytes and `wn_idx < 63`.
    unsafe {
        let wn_ptr = ctx_cpu.add(wn_off);
        shim::zero_region(wn_ptr, 0xc8, false);
        core::ptr::write_volatile(wn_ptr.cast::<u64>(), (ctx_gpu_va + wn_cnt_off as u64).to_le());
        core::ptr::write_volatile(wn_ptr.add(0x08).cast::<u32>(), wn_word.to_le());
        core::ptr::write_volatile(wn_ptr.add(0x0c).cast::<u32>(), 0u32);
        core::ptr::write_volatile(wn_ptr.add(0x10).cast::<u32>(), 0x50u32.to_le());
        let wn_cnt = ctx_cpu.add(wn_cnt_off).cast::<u32>();
        core::ptr::write_volatile(wn_cnt, 0u32);
        shim::dsb_st();
        core::ptr::write_volatile(wn_cnt, kicks.to_le());
        shim::dsb_st();
    }
}

/// # Safety
/// As [`init_sksm_work_node_wc`].
unsafe fn publish_sksm_work_node_wc(
    ctx_cpu: *mut u8, ctx_gpu_va: u64, wn_idx: usize, wn_word: u32, kicks: u32, shared: Option<u32>,
) {
    let Some(count) = shared else {
        // SAFETY: as the caller's.
        unsafe { init_sksm_work_node_wc(ctx_cpu, ctx_gpu_va, wn_idx, wn_word, kicks) };
        return;
    };
    // SAFETY: Caller guarantees `ctx_cpu` covers `0xc000` bytes and `wn_idx < 63`.
    unsafe {
        let wn_cnt = ctx_cpu.add(0x8200 + wn_idx * 0x40).cast::<u32>();
        core::ptr::write_volatile(wn_cnt, count.to_le());
    }
    shim::dsb_st();
}

/// # Safety
/// `ctx_cpu` must point to 48 KiB zeroed by `fw_alloc_wc` or `take_cached_ctx`.
unsafe fn seed_sksm_ctx_state_wc(ctx_cpu: *mut u8, ctx_gpu_va: u64) {
    let work_head_va = ctx_gpu_va + 0x8100;
    // SAFETY: Caller guarantees `ctx_cpu` covers `0xc000` bytes.
    unsafe {
        core::ptr::write_volatile(ctx_cpu.cast::<u64>(), 0x0000_0100_0000_ffffu64.to_le());
        core::ptr::write_volatile(
            ctx_cpu.add(0x0020).cast::<u64>(), 0x0002_0000_0000_0000u64.to_le(),
        );
        core::ptr::write_volatile(
            ctx_cpu.add(0x0030).cast::<u64>(), 0x0000_0000_ff00_0000u64.to_le(),
        );
        core::ptr::write_volatile(ctx_cpu.add(0x8108).cast::<u64>(), work_head_va.to_le());
        shim::dsb_sy();
    }
}

pub(crate) const fn sksm_owner_published(
    submitted: u64, binding_start: u64, m5_cfg_published: bool,
) -> bool {
    submitted != binding_start || m5_cfg_published
}

pub(crate) const fn sksm_quarantine_releases_bound_ctx(
    published: bool, previous_queues_none: bool,
) -> bool {
    published && previous_queues_none
}

/// Queue-object lifecycle action taken by `SksmRenderGraph::rebind_g17p_queues`.
#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(crate) enum RebindQueuesAction {
    /// Same owner, policy, and context: keep the current `queues` object and `binding_start`.
    KeepCurrent,
    /// Binding changed after the current `queues` object published: install fresh queues and retain
    /// the previous firmware-installed object until the new binding publishes.
    RetainOld,
    /// Binding changed before the current `queues` object ever published: install fresh queues and
    /// retire the unused current object immediately.
    RetireOld,
}

#[inline]
pub(crate) const fn sksm_rebind_queues_action(
    same_binding: bool, submitted: u64, binding_start: u64,
) -> RebindQueuesAction {
    if same_binding {
        RebindQueuesAction::KeepCurrent
    } else if submitted != binding_start {
        RebindQueuesAction::RetainOld
    } else {
        RebindQueuesAction::RetireOld
    }
}

/// Applies `action` to `previous` when replacing an installed `queues` object (`old`), returning
/// any object that should be retired immediately via `retire_queues()`.
#[inline]
pub(crate) fn sksm_replace_queues_slot<T>(
    action: RebindQueuesAction, previous: &mut Option<T>, old: T,
) -> Option<T> {
    match action {
        RebindQueuesAction::RetainOld => previous.replace(old),
        RebindQueuesAction::RetireOld => Some(old),
        RebindQueuesAction::KeepCurrent => None,
    }
}

/// Takes any retained `previous_queues` object to retire on `reset_for_pool()` once the current
/// binding has published at least one kick.
#[inline]
pub(crate) fn sksm_take_retired_previous_queues<T>(
    queues_published: bool, previous: &mut Option<T>,
) -> Option<T> {
    if queues_published { previous.take() } else { None }
}

/// Whether a recycled SKSM render graph allocates a fresh seeded `queues` object
/// (`rebind_g17p_queues`) when owner/policy/context changes instead of mutating `QueueRecord`s
/// in place. Only M5/M6 rebinds in place; all G17P/HAL200 chips (including T6040/T6041 `v26b123`)
/// allocate fresh seeded queue objects so firmware-mutated/cached `0xc0` records and job lists
/// are never rewritten under a live firmware instance.
#[inline]
pub(crate) const fn sksm_render_rebinds_fresh_queues(spec: &ChipSpec) -> bool {
    !spec.is_m5_family()
}

pub(crate) fn rebind_sksm_render_queue_records(
    queues: &mut [u8], is_m5: bool, qids: [u32; 2], work_head_va: u64, scheduler_va: u64,
) {
    let stride = if is_m5 { 0x80 } else { 0xc0 };
    for qid in qids {
        let off = qid as usize * stride;
        if let Some(rec) = queues.get_mut(off..off + stride) {
            cmd::put_sksm_queue_record_new_owner(rec, is_m5, work_head_va, scheduler_va);
        }
    }
}

impl SksmComputeGraph {
    fn owner_published(&self) -> bool {
        sksm_owner_published(self.submitted, self.binding_start, self.m5_cfg_published)
    }
    #[inline]
    fn layout(&self) -> SksmComputeLayout { self.lay }
    fn client_ranges(&self) -> [(u64, u64); SKSM_COMPUTE_MAPS.len()] {
        self.layout().client_ranges()
    }
    fn pages_of(&self, obj: CompObj) -> Result<MapPages<'_>> {
        Ok(match obj {
            CompObj::KickRing => MapPages::Pages(&self.kick_ring.pages),
            CompObj::Descriptors => MapPages::Pages(&self.descriptors.pages),
            CompObj::Preempt => MapPages::Pages(&self.preempt.pages),
            CompObj::Usage => MapPages::Pages(&self.usage.pages),
            CompObj::Operand => MapPages::Pages(&self.operand.pages),
            CompObj::Pool => MapPages::SplitCachedTail {
                pages: self.bulk.as_ref().ok_or(EINVAL)?.pool.range(0, self.pool_bytes)?,
                table_bytes: self.layout().pool().table_bytes,
            },
        })
    }
    fn map_ranges(&self, vm: &Vm, with_lower: bool) -> Result {
        let lay = self.layout();
        for m in SKSM_COMPUTE_MAPS.iter() {
            map_graph_range(
                Some(vm), &self.fw, lay.range(m.obj), m.perm(self.is_m5),
                m.lower_map(self.is_m5, with_lower && m.lower), self.pages_of(m.obj)?,
            )?;
        }
        Ok(())
    }
    fn map_bulk_lower(&self) -> Result {
        let lay = self.layout();
        for m in SKSM_COMPUTE_MAPS.iter().filter(|m| m.bulk && m.lower) {
            map_graph_range(
                None, &self.fw, lay.range(m.obj), ClientPerm::None,
                m.lower_map(self.is_m5, true), self.pages_of(m.obj)?,
            )?;
        }
        Ok(())
    }
    fn free_bulk(&mut self) {
        if let Some(bulk) = self.bulk.take() {
            let ranges = self.layout().bulk_lower_ranges();
            release_after_unmap(|| self.fw.unmap_lower_ranges(&ranges), bulk);
            self.bulk_scrub.dropped();
        }
    }
    fn begin_bulk_scrub(&mut self) -> Option<BulkScrubJob> {
        let mem = self.bulk.as_ref()?.pool.clone();
        BulkScrubJob::begin_compute(&mut self.bulk_scrub, mem, &self.lay)
    }
    pub(crate) fn scrub_given_back(&mut self) {
        let Some(job) = self.begin_bulk_scrub() else { return; };
        let ranges = self.layout().bulk_lower_ranges();
        self.fw.unmap_lower_ranges(&ranges);
        let ok = job.run().is_ok() && self.map_bulk_lower().is_ok();
        if ok {
            self.fw.sync_and_tlbi_fw();
        } else {
            self.fw.unmap_lower_ranges(&ranges);
        }
        self.bulk_scrub.finish(job.gen(), ok);
    }
    fn restore_bulk(&mut self, ddev: &AuroraDrmDevice<kernel::drm::Registered>) -> Result {
        if self.bulk.is_some() { return Ok(()); }
        self.bulk = Some(SksmComputeBulk::new(ddev, &self.layout())?);
        if let Err(e) = self.map_bulk_lower() { self.free_bulk(); return Err(e); }
        self.bulk_scrub.fresh();
        self.fw.sync_and_tlbi_fw();
        Ok(())
    }
    #[inline(never)]
    fn reclaim_open_bulk_take(&mut self) -> Option<KBox<ReclaimedComputeBulk>> {
        if self.bulk.is_none() || !self.is_drained() || !self.pool_settled()
            || !self.fw.is_healthy() || self.fw.stopped() || self.fw.is_classic_recovering()
            || self.fw.is_sleep_paused_or_parked()
        {
            return None;
        }
        // The backlog worker may wait for the queue lock held here, so this must not reclaim.
        let slot = KBox::<ReclaimedComputeBulk>::new_uninit(GFP_NOWAIT).ok()?;
        let fw = self.fw.clone();
        // Hold the kick gate across `release_freelist()` so `stage_c_drain()` waits
        // for completion instead of stopping firmware mid-release and poisoning the ctx.
        let _gate = fw.try_enter_kick_gate()?;
        if fw.is_sleep_paused_or_parked() {
            return None;
        }
        if self.pool_used {
            if !self.ctx.release_freelist(self.fl_gen, self.fl_slot) {
                return None;
            }
            self.fl_gen = next_freelist_gen(self.fl_gen);
            self.needs_reconfig = true;
            self.pool_used = false;
        }
        drop(_gate);
        let bulk = self.bulk.take()?;
        let grown_pool = self.grown_pool.take();
        if !self.is_m5 {
            if let Some(ref p) = grown_pool {
                self.fw.note_vacated_pool(
                    self.mapped_asid, self.fl_slot, p.fl_gen, p.obj.gva, p.obj.bytes,
                    crate::fw::VacatedPoolKind::ComputeBulkReclaim,
                );
            }
        }
        self.g18_hwm = None;
        let lay = self.layout();
        self.fw.unmap_lower_ranges(&lay.bulk_lower_ranges());
        self.bulk_scrub.dropped();
        self.comp_last_pub_ns = 0;
        self.grown_pool_last_pub_ns = 0;
        Some(slot.write(ReclaimedComputeBulk {
            _bulk: bulk,
            client_ranges: lay.bulk_client_ranges(),
            grown_pool,
        }))
    }
    fn install_open_bulk(&mut self, bulk: &mut Option<SksmComputeBulk>) -> Result {
        let taken = bulk.take().ok_or(EINVAL)?;
        self.bulk = Some(taken);
        if let Err(e) = self.map_bulk_lower() {
            self.fw.unmap_lower_ranges(&self.layout().bulk_lower_ranges());
            self.bulk_scrub.dropped();
            *bulk = self.bulk.take();
            return Err(e);
        }
        let pool = self.layout().pool();
        if self.is_m5 {
            pool.reinstall_m5(&self.fw, self.fl_slot, &self.fl_ctrl, &self.fl_state);
        } else {
            pool.reinstall_g17p_submitted(&self.fw, self.fl_slot, &self.fl_ctrl, &self.fl_state);
            self.fl_synced_rgen = self.fw.reset_generation();
        }
        self.bulk_scrub.fresh();
        self.bulk_scrub.mapped();
        self.needs_reconfig = true;
        self.comp_last_pub_ns = shim::coarse_now_ns();
        self.fw.sync_and_tlbi_fw();
        Ok(())
    }
    pub(crate) fn unbind_vm(&mut self, vm: &Vm) {
        vm.unmap_internal_ranges(&self.client_ranges());
        if let Some(p) = self.grown_pool.take() {
            if !self.is_m5 {
                self.fw.note_vacated_pool(
                    vm.asid(), self.fl_slot, p.fl_gen, p.obj.gva, p.obj.bytes,
                    crate::fw::VacatedPoolKind::ComputeUnbind,
                );
            }
            vm.unmap_internal_ranges(&[(p.obj.gva, p.obj.bytes)]);
        }
        if self.mapped_vm_id == vm.id {
            self.mapped_vm_id = 0;
            self.wn_since = None;
            self.room_since = None;
            self.consume_since = None;
        }
    }
    pub(crate) fn unbind_pinned_vm(&mut self) {
        if let Some(vm) = self.pinned_vm.take() {
            vm.note_asid_fence(self.fw.control_fence());
            self.unbind_vm(&vm);
        }
    }
    fn observe_kill_ack(&self, was_killed: impl Fn(u64) -> bool) -> bool {
        persist_kill_ack(&self.kill_acked, self.kill_cookie, was_killed)
    }

    /// Whether a deep sleep may stop firmware with this graph still in quarantine: its context is
    /// dead there, even if the graph is not fit for reuse. Leaves `kill_ack_rgen` alone, which
    /// only a sweep outside a recovery may set.
    pub(crate) fn lets_firmware_stop(&self, was_killed: impl Fn(u64) -> bool) -> bool {
        self.held_until_stop || self.observe_kill_ack(was_killed)
    }

    fn v26_counters_settled(&self) -> bool {
        !self.pool_used || self.freelist_counters_settled()
    }

    fn kill_cookie_seed(&self) -> u64 {
        (u64::from(self.qid) + 1) | (self.submitted.wrapping_add(1) << 16)
    }

    pub(crate) fn hold_log_info(&self) -> (u32, u32, u64, u32, u32) {
        (self.qid, self.mapped_asid, self.submitted, self.item_prod, self.read_item_done())
    }

    /// Under the quarantine lock, checks whether an unkilled `v26b123` graph needs kill
    /// escalation (either because a sibling killed the shared `SksmContext`, or because it is
    /// still undrained/unsettled after a recovery restart). If `ctx` already carries a kill
    /// cookie, attaches it immediately under the lock; otherwise reserves `seed` on
    /// `self.kill_cookie` so no concurrent sweep can recycle or re-pick the graph while
    /// `ctx.kill(seed, true, false)` runs outside the quarantine lock.
    pub(crate) fn begin_v26b123_kill_escalation(
        &mut self, cur_rgen: u64,
    ) -> Option<(Arc<SksmContext>, u64)> {
        if !self.is_v26b123 || self.held_until_stop || self.kill_cookie != 0 {
            return None;
        }
        let existing = self.ctx.kill_cookie();
        let ctx_killed = existing != 0;
        if !ctx_killed && cur_rgen <= self.quarantine_rgen {
            return None;
        }
        let drained = !ctx_killed && self.is_drained();
        let counters_settled = !ctx_killed && self.v26_counters_settled();
        if !sksm_v26b123_needs_kill_escalation(
            self.is_v26b123, self.held_until_stop, false, ctx_killed, drained, counters_settled,
            cur_rgen, self.quarantine_rgen,
        ) {
            return None;
        }
        if existing != 0 {
            self.kill_cookie = existing;
            self.kill_acked.store(false, Ordering::Release);
            self.kill_ack_rgen.store(0, Ordering::Release);
            return None;
        }
        let seed = self.kill_cookie_seed();
        self.kill_cookie = seed;
        self.kill_acked.store(false, Ordering::Release);
        self.kill_ack_rgen.store(0, Ordering::Release);
        Some((self.ctx.current().clone(), seed))
    }

    pub(crate) fn finish_v26b123_kill_escalation(
        &mut self, ctx: &Arc<SksmContext>, seed: u64, actual: u64,
    ) {
        if Arc::ptr_eq(self.ctx.current(), ctx) {
            sksm_finish_kill_escalation(
                &mut self.kill_cookie, &self.kill_acked, &self.kill_ack_rgen, seed, actual,
            );
        }
    }

    /// Whether an acked undrained `v26b123` graph should be moved to `held_until_stop` so
    /// quarantine sweeps and sleep settle stop polling it while keeping its slot held until
    /// firmware stops for good (`stopped() == crashed || halted`).
    pub(crate) fn should_hold_until_stop(
        &self, channel_ack_pending: bool, was_killed: impl Fn(u64) -> bool,
    ) -> bool {
        if !self.is_v26b123 || self.held_until_stop || self.kill_cookie == 0 {
            return false;
        }
        let acked = self.observe_kill_ack(was_killed);
        let v26_settled =
            !self.quarantined_undrained && self.is_drained() && self.v26_counters_settled();
        sksm_v26b123_hold_until_stop(
            self.is_v26b123, self.held_until_stop, true, v26_settled, acked, channel_ack_pending,
        )
    }

    pub(crate) fn can_reclaim(
        &self, cur_rgen: u64, stopped: bool, was_killed: impl Fn(u64) -> bool,
    ) -> bool {
        sksm_graph_can_reclaim(
            self.is_m5,
            self.is_v26b123,
            false,
            self.held_until_stop,
            self.quarantined_undrained,
            self.kill_cookie,
            self.ctx.killed(),
            &self.kill_acked,
            &self.kill_ack_rgen,
            self.quarantine_rgen,
            cur_rgen,
            stopped,
            self.pool_used,
            false,
            || self.is_drained(),
            || self.pool_settled(),
            || self.freelist_counters_settled(),
            was_killed,
        )
    }
    fn scrub_client_state(&self) {
        zero_fw_obj(&self.preempt);
        zero_fw_obj(&self.usage);
        zero_fw_obj(&self.operand);
        if !self.is_m5 { zero_fw_obj(&self.kick_ring); zero_fw_obj(&self.descriptors); }
    }
    fn bind_vm(&mut self, vm: &Vm) -> Result {
        if self.mapped_vm_id == vm.id { return Ok(()); }
        if !self.bulk_scrub.usable() { return Err(EINVAL); }
        self.scrub_client_state();
        self.bulk_scrub.mapped();
        if !self.is_m5 { self.kick_parent.clear(); }
        self.map_ranges(vm, false)?;
        let pool = self.layout().pool();
        if self.is_m5 {
            pool.reinstall_m5(&self.fw, self.fl_slot, &self.fl_ctrl, &self.fl_state);
        } else {
            pool.reinstall_g17p_submitted(&self.fw, self.fl_slot, &self.fl_ctrl, &self.fl_state);
            self.fl_synced_rgen = self.fw.reset_generation();
        }
        self.fw.sync_and_tlbi_fw();
        if self.mapped_asid != vm.asid() {
            self.needs_reconfig = true;
            self.mapped_asid = vm.asid();
        }
        self.mapped_vm_id = vm.id;
        self.comp_last_pub_ns = shim::coarse_now_ns();
        Ok(())
    }
    #[allow(clippy::too_many_arguments)]
    fn checkout_or_create(
        ddev: &AuroraDrmDevice<kernel::drm::Registered>, fw: &Arc<Firmware>, vm: &Vm,
        spec: &ChipSpec, qid: u32, policy: &SksmPolicy, owner_pid: u32, ctx: &Arc<SksmContext>,
        stamp_slot: &Arc<StampSlot>,
    ) -> Result<KBox<Self>> {
        if let Some(mut sc) = fw.take_sksm_comp_graph(qid) {
            if !sc.bulk_scrub.usable() { sc.free_bulk(); }
            if let Err(e) = sc.restore_bulk(ddev) {
                fw.return_sksm_comp_graph(sc);
                return Err(e);
            }
            if let Err(e) = sc.bind_vm(vm) {
                sc.unbind_vm(vm);
                fw.return_sksm_comp_graph(sc);
                return Err(e);
            }
            sc.set_policy(policy);
            sc.set_owner(owner_pid);
            sc.set_context(ctx);
            sc.binding_start = sc.submitted;
            sc.m5_cfg_published = false;
            stamp_slot.set_base(sc.stamp_base);
            fw.register_slot(
                qid, stamp_slot.clone(), (sc.support.cpu as usize) + SKSM_SUPPORT_STAMP_OFF,
                vm.asid(), u32::MAX, Some(sksm_compute_watch(qid, sc.is_m5, ctx)),
            );
            return Ok(sc);
        }
        Self::create(ddev, fw.clone(), vm, spec, qid, policy, owner_pid, ctx, stamp_slot)
    }
    fn set_policy(&mut self, policy: &SksmPolicy) {
        if self.policy == *policy { return; }
        // SAFETY: `graph.cpu` is 48 KiB coherent DMA memory, the record its first 0xc0 bytes.
        let rec = unsafe { core::slice::from_raw_parts_mut(self.graph.cpu, 0xc0) };
        cmd::put_sksm_queue_record_policy(rec, self.is_m5, policy);
        self.graph.clean_range(0, 0xc0);
        self.policy = *policy;
        if self.is_m5 { self.m5_installed = false; }
        self.needs_reconfig = true;
    }
    fn set_owner(&mut self, owner_pid: u32) {
        if self.owner_pid == owner_pid { return; }
        // SAFETY: `graph.cpu` is 48 KiB coherent DMA memory, the record its first 0xc0 bytes.
        let rec = unsafe { core::slice::from_raw_parts_mut(self.graph.cpu, 0xc0) };
        cmd::put_sksm_queue_record_owner(rec, self.is_m5, owner_pid);
        self.graph.clean_range(0, 0xc0);
        self.owner_pid = owner_pid;
        self.needs_reconfig = true;
    }
    fn set_context(&mut self, ctx: &Arc<SksmContext>) {
        ctx.note_qid(self.qid);
        if Arc::ptr_eq(self.ctx.current(), ctx) { return; }
        // SAFETY: `graph.cpu` is 48 KiB coherent DMA memory, the record its first 0xc0 bytes.
        let rec = unsafe { core::slice::from_raw_parts_mut(self.graph.cpu, 0xc0) };
        cmd::put_sksm_queue_record_new_owner(
            rec, self.is_m5, ctx.work_head_va(), ctx.scheduler_va(),
        );
        self.graph.clean_range(0, 0xc0);
        drop(self.ctx.rebind(ctx.clone()));
        self.needs_reconfig = true;
    }
    #[inline(never)]
    fn init_buffers(
        &mut self, ddev: &AuroraDrmDevice<kernel::drm::Registered>, policy: &SksmPolicy,
        owner_pid: u32, work_head_va: u64, scheduler_va: u64,
    ) -> Result {
        self.bulk = Some(SksmComputeBulk::new(ddev, &self.lay)?);
        // SAFETY: `support` is 16 KiB (M5) or 48 KiB (G17P).
        unsafe {
            let ss = core::slice::from_raw_parts_mut(self.support.cpu, self.support.size);
            if !self.is_m5 {
                let sva = self.support.gpu_va;
                put_u64(ss, 0x000, sva + PAGE_SIZE as u64);
                put_u64(ss, 0x100, sva + PAGE_SIZE as u64 + 4);
                put_u32(ss, 0x110, 0x50);
                put_u32(ss, PAGE_SIZE + 4, 1);
            }
        }
        self.support.clean_all();
        let gva = self.graph.gpu_va;
        // SAFETY: `graph` is 48 KiB coherent DMA memory.
        unsafe {
            let gs = core::slice::from_raw_parts_mut(self.graph.cpu, 0xc000);
            seed_pointer_blocks(gs, [0x0100, SKSM_GRAPH_CURSORS_OFF], self.is_v26b123);
            put_u64(gs, 0x0208, gva + 0x0200);
            cmd::encode_sksm_queue_record(
                &mut gs[0x0000..0x00c0], self.is_m5, gva + SKSM_GRAPH_CURSORS_OFF as u64,
                gva + SKSM_GRAPH_ITEMS_OFF as u64, work_head_va, scheduler_va, policy, owner_pid,
            );
        }
        self.graph.clean_all();
        Ok(())
    }
    #[inline(never)]
    #[allow(clippy::too_many_arguments)]
    fn alloc_graph_box(
        ddev: &AuroraDrmDevice<kernel::drm::Registered>, fw: Arc<Firmware>, vm: &Vm,
        lay: SksmComputeLayout, qid: u32, policy: &SksmPolicy, owner_pid: u32,
        ctx: &Arc<SksmContext>,
    ) -> Result<KBox<Self>> {
        let is_m5 = lay.is_m5;
        let is_v26b123 = lay.is_v26b123;
        let is_hal400 = lay.is_hal400;
        let fl_slot = qid + 1;
        let sleep_epoch = fw.sleep_epoch();
        let zero_charge =
            ddev.registration_data_with(|reg| gem::MemReservation::kernel(&reg.ledger, 0));
        let mut g = KBox::try_init(
            try_init!(Self {
                kick_ring: {
                    let (gva, bytes) = lay.range(CompObj::KickRing);
                    fw.alloc_fw_obj_with_lower_wc_nosync(bytes as usize, gva)?
                },
                descriptors: {
                    let (gva, bytes) = lay.range(CompObj::Descriptors);
                    fw.alloc_fw_obj_with_lower_wc_fw_cached_nosync(bytes as usize, gva, !is_m5)?
                },
                graph: fw.alloc_fw_obj_wc_nosync(0xc000, false)?,
                support: fw.alloc_fw_obj_wc_nosync(if is_m5 { PAGE_SIZE } else { 0xc000 }, false)?,
                records: fw.alloc_fw_obj_wc_nosync(
                    SKSM_COMP_REC_SLOTS * SKSM_COMP_REC_STRIDE, false,
                )?,
                m5_ticks: if is_m5 {
                    Some(fw.alloc_fw_obj_wc_nosync(SKSM_COMP_REC_SLOTS * 16, true)?)
                } else { None },
                cfg_records: if is_m5 {
                    Some(fw.alloc_fw_obj_wc_fw_cached_nosync(SKSM_COMP_CFG_BYTES)?)
                } else { None },
                preempt: {
                    let (gva, bytes) = lay.range(CompObj::Preempt);
                    fw.alloc_fw_obj_with_lower_wc_nosync(bytes as usize, gva)?
                },
                usage: {
                    let (gva, bytes) = lay.range(CompObj::Usage);
                    fw.alloc_fw_obj_with_lower_wc_nosync(bytes as usize, gva)?
                },
                operand: {
                    let (gva, bytes) = lay.range(CompObj::Operand);
                    fw.alloc_fw_obj_with_lower_wc_nosync(bytes as usize, gva)?
                },
                context_high: if is_m5 {
                    None
                } else {
                    Some(fw.alloc_fw_obj_nosync(0x20000, false)?)
                },
                fl_ctrl: fw.alloc_fw_obj_wc_nosync(PAGE_SIZE, true)?,
                fl_state: fw.alloc_fw_obj_wc_nosync(PAGE_SIZE, true)?,
                bulk: None,
                fw, _retained_charge: zero_charge, qid, is_m5, is_v26b123, is_hal400, lay,
                registered: None, registered_sleep_epoch: sleep_epoch,
                mapped_vm_id: 0, mapped_asid: vm.asid(), stamp_base: 0, last_reset_gen: 0,
                needs_reconfig: false, needs_steady_cfg: false,
                kick_gva: lay.range(CompObj::KickRing).0,
                desc_gva: lay.range(CompObj::Descriptors).0,
                ctx: ContextBinding::new(ctx.clone()),
                preempt_gva: lay.range(CompObj::Preempt).0,
                usage_gva: lay.range(CompObj::Usage).0,
                operand_gva: lay.range(CompObj::Operand).0,
                bulk_scrub: BulkScrub::default(),
                pool_bytes: lay.pool().total,
                grown_pool: None, g18_hwm: None,
                comp_last_pub_ns: shim::coarse_now_ns(), grown_pool_last_pub_ns: 0,
                fl_slot, fl_gen: 1, fl_synced_rgen: 0, pool_used: false, item_prod: 0,
                desc_slots: lay.desc_slots(),
                rec_item_end <- pin_init::init_array_from_fn(|_| None),
                desc_item_end <- pin_init::init_array_from_fn(|_| None),
                last_target_stamp: None, submitted: 0, binding_start: 0, wn_since: None,
                room_since: None, m5_installed: false, m5_cfg_published: false,
                m5_install_end: None, consume_since: None, policy: *policy,
                owner_pid, started: 0, kick_parent: KickParent::none(), kill_cookie: 0,
                kill_acked: AtomicBool::new(false), kill_ack_rgen: AtomicU64::new(0),
                quarantine_rgen: 0, quarantined_undrained: false, pinned_vm: None,
                quarantine_claim: None, held_until_stop: false,
            }? Error),
            GFP_KERNEL,
        )?;
        g._retained_charge = charge_retained(
            ddev,
            &[
                &g.kick_ring, &g.descriptors, &g.graph, &g.support, &g.records,
                &g.preempt, &g.usage, &g.operand, &g.fl_ctrl, &g.fl_state,
            ],
            &[g.context_high.as_ref(), g.cfg_records.as_ref(), g.m5_ticks.as_ref()],
        );
        Ok(g)
    }
    #[inline(never)]
    #[allow(clippy::too_many_arguments)]
    fn create(
        ddev: &AuroraDrmDevice<kernel::drm::Registered>, fw: Arc<Firmware>, vm: &Vm,
        spec: &ChipSpec, qid: u32, policy: &SksmPolicy, owner_pid: u32, ctx: &Arc<SksmContext>,
        stamp_slot: &Arc<StampSlot>,
    ) -> Result<KBox<Self>> {
        let is_m5 = spec.is_m5_family();
        let is_v26b123 = spec.is_sksm_v26b123();
        let is_hal400 = spec.is_hal400();
        let (clusters, uscs) = ddev.registration_data_with(|reg| {
            (reg.topo.num_clusters_total, reg.topo.num_cores_total)
        });
        let lay = SksmComputeLayout::new_for_spec(
            is_m5, is_v26b123, is_hal400, clusters, uscs, fw.g18_dir_lanes(), qid,
        )?;
        let pool = lay.pool();
        let fl_slot = qid + 1;
        let scheduler_va = ctx.scheduler_va();
        let work_head_va = ctx.work_head_va();
        let mut g = Self::alloc_graph_box(ddev, fw, vm, lay, qid, policy, owner_pid, ctx)?;
        g.init_buffers(ddev, policy, owner_pid, work_head_va, scheduler_va)?;
        if let Err(e) = g.map_ranges(vm, true) { g.unbind_vm(vm); return Err(e); }
        g.mapped_vm_id = vm.id;
        // Only a prepared graph can name this context in firmware.
        ctx.note_qid(qid);
        pool.install(&g.fw, fl_slot, &g.fl_ctrl, &g.fl_state);
        g.fw.sync_and_tlbi_fw();
        g.fw.register_slot(
            qid, stamp_slot.clone(), (g.support.cpu as usize) + SKSM_SUPPORT_STAMP_OFF, vm.asid(),
            u32::MAX, Some(sksm_compute_watch(qid, g.is_m5, &g.ctx)),
        );
        g.fw.register_sksm_queue(
            qid, g.graph.gpu_va, (g.graph.cpu as usize) + SKSM_GRAPH_CURSORS_OFF,
        );
        g.last_reset_gen = g.fw.reset_generation();
        g.fl_synced_rgen = g.last_reset_gen;
        Ok(g)
    }
    fn append_item(&mut self, item_va: u64) {
        let idx = (self.item_prod % SKSM_ITEM_RING_ENTRIES) as usize;
        let off = SKSM_GRAPH_ITEMS_OFF + idx * 8;
        // SAFETY: `off + 8 <= 0x8000` inside `graph`.
        unsafe {
            core::ptr::write_volatile(self.graph.cpu.add(off).cast::<u64>(), item_va.to_le());
        }
        self.item_prod = (self.item_prod + 1) % SKSM_ITEM_RING_ENTRIES;
    }
    /// Publish the compute item-ring producer pointer after ordering all prior descriptor,
    /// record, and item-ring stores in the full-system domain. Callers immediately follow with
    /// `submit_sksm_work_slot`, which orders this producer store before work-ring publication
    /// and doorbell ringing.
    fn publish_item_prod(&self) {
        shim::dsb_st();
        let prod_off = SKSM_GRAPH_CURSORS_OFF + cmd::sksm_pointer_prod_off(self.is_v26b123);
        // SAFETY: `prod_off + 4 <= 0xc000` inside `graph`.
        unsafe {
            core::ptr::write_volatile(
                self.graph.cpu.add(prod_off).cast::<u32>(), self.item_prod.to_le(),
            );
        }
    }
    fn read_item_done(&self) -> u32 {
        // SAFETY: `SKSM_GRAPH_CURSORS_OFF` is inside `graph`.
        unsafe {
            u32::from_le(core::ptr::read_volatile(
                self.graph.cpu.add(SKSM_GRAPH_CURSORS_OFF).cast::<u32>(),
            ))
        }
    }
    fn slot_consumed(&self, dslot: usize, rslot: usize) -> bool {
        let done = self.read_item_done();
        let ok = |need: Option<u32>| {
            need.is_none_or(|end| sksm_item_consumed(self.item_prod, done, end))
        };
        ok(self.desc_item_end[dslot]) && ok(self.rec_item_end[rslot])
    }
    fn ticks(&self, rslot: usize) -> (*mut u8, u64) {
        match &self.m5_ticks {
            // SAFETY: `rslot < SKSM_COMP_REC_SLOTS`, so `rslot * 16 + 16 <= m5_ticks.size`.
            Some(t) => (unsafe { t.cpu.add(rslot * 16) }, t.gpu_va + (rslot * 16) as u64),
            None => {
                let at = rslot * SKSM_COMP_REC_STRIDE + SKSM_REC_TS_OFF;
                // SAFETY: `rslot < SKSM_COMP_REC_SLOTS`, so `at + 0x10 <= records.size`.
                (unsafe { self.records.cpu.add(at) }, self.records.gpu_va + at as u64)
            }
        }
    }
    fn cfg_record(&self, rslot: usize) -> (*mut u8, u64) {
        let (obj, off) = match (sksm_comp_cfg_at(self.is_m5, rslot), &self.cfg_records) {
            (CompCfgAt::Cached(off), Some(cfg)) => (cfg, off),
            (CompCfgAt::Records(off), _) => (&self.records, off),
            (CompCfgAt::Cached(_), None) => (&self.records, rslot * SKSM_COMP_REC_STRIDE),
        };
        // SAFETY: `rslot < SKSM_COMP_REC_SLOTS`, so `off + SKSM_QUEUE_CONFIG_BYTES <= obj.size`.
        (unsafe { obj.cpu.add(off) }, obj.gpu_va + off as u64)
    }
    fn pool_blocks(&self) -> usize {
        self.grown_pool.as_ref().map_or(self.layout().pool().blocks, |p| p.blocks)
    }
    fn current_pool_gva(&self) -> u64 {
        self.grown_pool.as_ref().map_or(self.layout().pool().gva, |p| p.obj.gva)
    }
    fn pool_covers_compute(&self, cmd: &DecodedCmd, need: usize) -> bool {
        compute_pool_covers(self.is_hal400, self.pool_blocks(), self.g18_hwm, cmd, need)
    }
    fn install_g18_pool_unlocked(
        &mut self, vm_id: u32, asid: u32, obj: &mut Option<GrownObj>,
        hwm: hal400::ComputePoolHwm, pool: SksmPoolLayout,
    ) -> Result<Option<GrownPool>> {
        if self.mapped_vm_id != vm_id || !self.is_hal400 { return Err(EINVAL); }
        if self.g18_hwm.is_some_and(|cur| cur.covers(&hwm) && self.pool_blocks() >= cur.blocks) {
            return Ok(None);
        }
        if !self.is_drained() || !self.pool_settled() { return Err(EAGAIN); }
        if self.pool_used {
            if !self.ctx.release_freelist(self.fl_gen, self.fl_slot) { return Err(EIO); }
            self.fl_gen = next_freelist_gen(self.fl_gen);
            self.pool_used = false;
        }
        let replaced = if let Some(new_obj) = obj.take() {
            pool.reinstall_m5(&self.fw, self.fl_slot, &self.fl_ctrl, &self.fl_state);
            self.fw.sync_and_tlbi_fw();
            self.fw.log_m5_compute_pool_grown(self.qid, asid, pool.blocks, new_obj.gva);
            self.grown_pool_last_pub_ns = shim::coarse_now_ns();
            self.grown_pool.replace(GrownPool::new(new_obj, pool.blocks, self.fl_gen))
        } else {
            if self.pool_blocks() < hwm.blocks { return Err(EINVAL); }
            pool.reinstall_m5(&self.fw, self.fl_slot, &self.fl_ctrl, &self.fl_state);
            self.fw.sync_and_tlbi_fw();
            None
        };
        let mut stored = hwm;
        stored.blocks = self.pool_blocks();
        self.g18_hwm = Some(stored);
        Ok(replaced)
    }
    fn install_pool_unlocked(
        &mut self, vm_id: u32, asid: u32, obj: &mut Option<GrownObj>, blocks: usize,
        pool: SksmPoolLayout,
    ) -> Result<Option<GrownPool>> {
        if self.mapped_vm_id != vm_id { return Err(EINVAL); }
        if self.pool_blocks() >= blocks { return Ok(None); }
        if !self.is_drained() || !self.pool_settled() { return Err(EAGAIN); }
        if self.pool_used {
            if !self.ctx.release_freelist(self.fl_gen, self.fl_slot) { return Err(EIO); }
            self.fl_gen = next_freelist_gen(self.fl_gen);
            self.needs_reconfig |= !self.is_m5;
            self.pool_used = false;
        }
        let obj = obj.take().ok_or(EINVAL)?;
        if self.is_m5 {
            pool.reinstall_m5(&self.fw, self.fl_slot, &self.fl_ctrl, &self.fl_state);
            self.fw.sync_and_tlbi_fw();
            self.fw.log_m5_compute_pool_grown(self.qid, asid, blocks, obj.gva);
        } else {
            pool.reinstall_g17p_submitted(&self.fw, self.fl_slot, &self.fl_ctrl, &self.fl_state);
            self.fl_synced_rgen = self.fw.reset_generation();
            self.fw.sync_and_tlbi_fw();
        }
        self.grown_pool_last_pub_ns = shim::coarse_now_ns();
        let old = self.grown_pool.replace(GrownPool::new(obj, blocks, self.fl_gen));
        if !self.is_m5 {
            if let Some(ref prev) = old {
                self.fw.note_vacated_pool(
                    asid, self.fl_slot, prev.fl_gen, prev.obj.gva, prev.obj.bytes,
                    crate::fw::VacatedPoolKind::ComputeReplace,
                );
            }
        }
        Ok(old)
    }
    fn vacate_grown_pool(&mut self) -> Option<GrownPool> {
        if self.grown_pool.is_none() || self.bulk.is_none() { return None; }
        if !self.is_drained() || !self.pool_settled() || self.m5_install_end.is_some() {
            return None;
        }
        if self.pool_used {
            if !self.ctx.release_freelist(self.fl_gen, self.fl_slot) { return None; }
            self.fl_gen = next_freelist_gen(self.fl_gen);
            self.needs_reconfig = true;
            self.pool_used = false;
        }
        self.restore_default_pool();
        let old = self.grown_pool.take();
        self.grown_pool_last_pub_ns = 0;
        if !self.is_m5 {
            if let Some(ref p) = old {
                self.fw.note_vacated_pool(
                    self.mapped_asid, self.fl_slot, p.fl_gen, p.obj.gva, p.obj.bytes,
                    crate::fw::VacatedPoolKind::ComputeVacate,
                );
            }
        }
        old
    }
    /// As [`SksmRenderGraph::settle_for_park`], for a compute graph.
    fn settle_for_park(&mut self) -> bool {
        if !self.is_drained() || !self.pool_settled() || self.m5_install_end.is_some() {
            return false;
        }
        if self.pool_used {
            if !self.ctx.release_freelist(self.fl_gen, self.fl_slot) { return false; }
            self.fl_gen = next_freelist_gen(self.fl_gen);
            self.needs_reconfig = true;
            self.pool_used = false;
        }
        true
    }
    fn restore_default_pool(&mut self) {
        if self.grown_pool.is_none() && self.g18_hwm.is_none() { return; }
        self.g18_hwm = None;
        let pool = self.layout().pool();
        if self.is_m5 {
            pool.reinstall_m5(&self.fw, self.fl_slot, &self.fl_ctrl, &self.fl_state);
        } else {
            pool.reinstall_g17p_submitted(&self.fw, self.fl_slot, &self.fl_ctrl, &self.fl_state);
            self.fl_synced_rgen = self.fw.reset_generation();
        }
        self.fw.sync_and_tlbi_fw();
    }
    fn reset_for_pool(&mut self) {
        self.fl_gen = next_freelist_gen(self.fl_gen);
        self.pool_used = false;
        self.rec_item_end = [None; SKSM_COMP_REC_SLOTS];
        self.desc_item_end = [None; SKSM_COMP_DESC_SLOTS];
        self.last_target_stamp = None;
        self.m5_cfg_published = false;
        if self.m5_install_end.take().is_some_and(|(_, at, _)| at == self.fw.reset_generation()) {
            self.m5_installed = true;
        }
        self.needs_reconfig = true;
        self.restore_default_pool();
    }
    pub(crate) fn leave_quarantine(mut g: KBox<Self>, fw: &Firmware, stopped: bool) {
        let qid = g.qid;
        match quarantine_exit(stopped, || g.items_consumed()) {
            QuarantineExit::Free => {
                fw.finish_slot(qid);
                g.unbind_pinned_vm();
                drop(g);
                fw.free_qid(qid);
            }
            QuarantineExit::Keep => fw.quarantine_sksm_comp_graph(g),
            QuarantineExit::Recycle => {
                let published = g.owner_published();
                if published && g.pool_used && !g.ctx.release_freelist(g.fl_gen, g.fl_slot) {
                    if !g.held_until_stop {
                        g.held_until_stop = true;
                        fw.note_quarantine_held(false);
                    }
                    fw.quarantine_sksm_comp_graph(g);
                    return;
                }
                fw.finish_slot(qid);
                g.reset_for_pool();
                g.unbind_pinned_vm();
                g.last_target_stamp = None;
                g.kill_cookie = 0;
                g.quarantined_undrained = false;
                g.kill_acked.store(false, Ordering::Release);
                g.kill_ack_rgen.store(0, Ordering::Release);
                drop(g.quarantine_claim.take());
                if published {
                    drop(g.ctx.consumed());
                }
                fw.return_sksm_comp_graph(g);
                if published {
                    fw.release_killed_sched_page(qid);
                }
                fw.free_qid(qid);
            }
        }
    }
    fn is_drained(&self) -> bool {
        if !self.owner_published() { return true; }
        if !self.items_consumed() { return false; }
        let Some(target) = self.last_target_stamp else { return true; };
        target_stamp_drained(self.stored_stamp(), Some(target), self.is_m5)
    }
    fn freelist_counters_settled(&self) -> bool {
        sksm_freelist_counters_settled(
            self.is_hal400, self.is_m5 && !self.fw.spec().is_j813_forms(), &self.fl_ctrl,
            &self.fl_state,
        )
    }
    fn pool_settled(&self) -> bool {
        sksm_pool_settled(
            self.is_m5, self.pool_used, self.fw.reset_generation(), self.fl_synced_rgen,
            || self.freelist_counters_settled(),
        )
    }
    fn item_cursors(&self) -> (u32, u32, u32) {
        self.graph.sync_for_cpu(SKSM_GRAPH_CURSORS_OFF, 0x80);
        // SAFETY: `SKSM_GRAPH_CURSORS_OFF + 0x80 <= 0xc000`.
        unsafe {
            let done = u32::from_le(core::ptr::read_volatile(
                self.graph.cpu.add(SKSM_GRAPH_CURSORS_OFF).cast::<u32>(),
            ));
            let read = u32::from_le(core::ptr::read_volatile(
                self.graph.cpu.add(SKSM_GRAPH_CURSORS_OFF + 0x30).cast::<u32>(),
            ));
            (done, read, self.item_prod)
        }
    }
    fn items_consumed(&self) -> bool {
        let (done, read, prod) = self.item_cursors();
        done == prod && read == prod
    }
    fn stored_stamp(&self) -> u32 {
        self.support.sync_for_cpu(SKSM_SUPPORT_STAMP_OFF, 64);
        // SAFETY: `SKSM_SUPPORT_STAMP_OFF + 4 <= PAGE_SIZE`.
        unsafe {
            u32::from_le(core::ptr::read_volatile(
                self.support.cpu.add(SKSM_SUPPORT_STAMP_OFF).cast::<u32>(),
            ))
        }
    }
    fn fault_pending(&self, fault: Option<u32>) -> bool {
        let Some(target) = self.last_target_stamp else { return false; };
        fault.is_some() && self.submitted != 0
            && compute_fault_pending(fault, self.items_consumed(), self.stored_stamp(), target)
    }
}

pub(crate) fn target_stamp_drained(cur: u32, target: Option<u32>, is_m5: bool) -> bool {
    target.is_none_or(|t| crate::target::stamp_passed(cur, t, is_m5))
}

pub(crate) const fn compute_fault_pending(
    fault: Option<u32>, consumed: bool, stored: u32, target: u32,
) -> bool {
    let Some(fault) = fault else { return false; };
    let witness = if crate::fence::stamp_newer(fault, stored) { fault } else { stored };
    !(consumed && (target == 0 || witness.wrapping_sub(target) < 0x8000_0000))
}

impl PooledGraph for SksmComputeGraph {
    fn warm(&self) -> bool { self.bulk.is_some() }
    fn named_asid(&self) -> u32 { self.mapped_asid }
    fn firmware_done(&self) -> bool { self.is_drained() }
    fn shrink(&mut self) { self.free_bulk(); }
    fn scrub_pending(&self) -> bool { self.bulk.is_some() && self.bulk_scrub.pending() }
}

impl Drop for SksmComputeGraph {
    fn drop(&mut self) {
        self.fw.finish_slot(self.qid);
        self.unbind_pinned_vm();
        self.fw.unregister_sksm_queue(self.qid);
        self.fw.unmap_lower_ranges(&self.layout().lower_ranges());
    }
}

pub(crate) struct SksmRenderGraph {
    fw: Arc<Firmware>,
    _retained_charge: gem::MemReservation,
    pub(crate) slot_id: u32,
    is_m5: bool,
    g17p_compact: bool,
    is_v26b123: bool,
    is_hal400: bool,
    has_gtp: bool,
    pb_initialized: bool,
    mapped_vm_id: u32,
    mapped_asid: u32,
    stamp_base: u64,
    last_reset_gen: u64,
    needs_reconfig: bool,
    ta_qid: u32,
    pub(crate) fs_qid: u32,
    pb_slot: u32,
    pb_token: u64,
    fl_slot: u32,
    fl_gen: u64,
    /// Reset generation at which `fl_ctrl + 0x54` was last known synced with `fl_state + 0`.
    fl_synced_rgen: u64,
    ta_kick_ring: FwObj,
    ta_kick_gva: u64,
    fs_kick_ring: FwObj,
    fs_kick_gva: u64,
    descriptors: FwObj,
    template: Option<KVBox<template::TemplateSlot>>,
    desc_gva: u64,
    queues: FwObj,
    previous_queues: Option<FwObj>,
    binding_start: u64,
    ta_qva: u64,
    fs_qva: u64,
    ta_support: FwObj,
    fs_support: FwObj,
    records: FwObj,
    pub(crate) ctx: ContextBinding<Arc<SksmContext>>,
    pb_graph: Arc<FwObj>,
    pb_page_list_client: u64,
    pb_layout: cmd::PbLayout,
    metrics: FwObj,
    metrics_client_gva: u64,
    pb_scratch_gva: u64,
    pb_discard_gva: u64,
    tvb_gva: u64,
    tvb_blocks: usize,
    tvb_blk_bytes: usize,
    tvb_stride: u64,
    tvb_growth: Arc<Mutex<tvb::Growth>>,
    tvb_published: bool,
    tvb_deferred: Option<Instant<Monotonic>>,
    tvb_last_pub_ns: u64,
    mesh_storage: Option<GrownObj>,
    state_gva: u64,
    target_rec_gva: u64,
    target_bytes: usize,
    tpc_gva: u64,
    targets: SksmTargets,
    fl_ctrl: FwObj,
    fl_state: FwObj,
    bulk: Option<SksmRenderBulk>,
    bulk_scrub: BulkScrub,
    rpool_bytes: usize,
    plan_pool: Option<GrownPool>,
    plan_pool_used: bool,
    /// When this graph last installed [`Self::plan_pool`] or published a render on it: the idle
    /// clock of [`vacate_open_g17p_render_pools`].
    plan_pool_last_pub_ns: u64,
    ta_item_prod: u32,
    fs_item_prod: u32,
    ta_rec_item_end: [Option<u32>; SKSM_RENDER_REC_SLOTS],
    fs_rec_item_end: [Option<u32>; SKSM_RENDER_REC_SLOTS],
    last_target_stamp: Option<u32>,
    submitted: u64,
    tiling: TilingWaits,
    wn_since: Option<u64>,
    room_since: Option<u64>,
    obj_pred: u32,
    m5_installed: bool,
    m5_cfg_published: bool,
    m5_install_end: Option<((u32, u32), u64, u64)>,
    consume_since: Option<u64>,
    policy: SksmPolicy,
    owner_pid: u32,
    started: u8,
    registered: Option<u8>,
    registered_sleep_epoch: u64,
    cluster_affinity: u32,
    aux_fb_dirty: [bool; SKSM_RENDER_SLOTS_MAX],
    kill_cookie: u64,
    /// Persists firmware kill ack even if the rolling cookie ring wraps.
    kill_acked: AtomicBool,
    /// Reset generation (+1) at which `ContextKilled` was first observed settled.
    kill_ack_rgen: AtomicU64,
    quarantine_rgen: u64,
    quarantined_undrained: bool,
    pinned_vm: Option<Arc<Vm>>,
    quarantine_claim: Option<QuotaClaim>,
    pub(crate) held_until_stop: bool,
    _qids: RenderQids,
}

struct SksmRenderBulk {
    state_obj: FwObj,
    pb_aux: PinnedPages,
    tvb: PinnedPages,
    target_rec: FwObj,
    target: PinnedPages,
    rpool: Option<PinnedPages>,
    _charge: gem::MemReservation,
}

struct ReclaimedRenderBulk {
    _bulk: SksmRenderBulk,
    client_ranges: [(u64, u64); SKSM_RENDER_MAPS.len()],
    plan_pool: Option<GrownPool>,
    mesh_storage: Option<GrownObj>,
    tvb_exts: KVec<GrownObj>,
    targets: TakenTargets,
}

impl ReclaimedRenderBulk {
    #[inline(never)]
    fn discard(mut self: KBox<Self>, vm: &Vm) {
        vm.unmap_internal_ranges(&self.client_ranges);
        while let Some(ext) = self.tvb_exts.pop() {
            ext.discard(vm);
        }
        if let Some(pp) = self.plan_pool.take() {
            vm.unmap_internal_ranges(&[(pp.obj.gva, pp.obj.bytes)]);
            drop(pp);
        }
        if let Some(ms) = self.mesh_storage.take() {
            ms.discard(vm);
        }
        self.targets.discard_in_place(vm);
        drop(self);
    }
}

fn map_render_bulk_client(
    vm: &Vm, fw: &Firmware, lay: &SksmRenderLayout, bulk: &SksmRenderBulk,
) -> Result {
    let (tvb_blocks, tvb_blk_bytes, tvb_stride) = lay.tvb_geometry();
    let target_bytes = lay.target_bytes();
    let (_, rpool_bytes) = lay.range(RendObj::Pool);
    for m in SKSM_RENDER_MAPS.iter().filter(|m| m.bulk) {
        let src = match m.obj {
            RendObj::State => MapPages::Pages(&bulk.state_obj.pages),
            RendObj::PbScratch => MapPages::Pages(bulk.pb_aux.range(0, 4 * PAGE_SIZE)?),
            RendObj::PbDiscard => MapPages::Pages(bulk.pb_aux.range(4 * PAGE_SIZE, 2 * PAGE_SIZE)?),
            RendObj::Tvb => MapPages::Blocks {
                pages: bulk.tvb.pages(), n: tvb_blocks, blk: tvb_blk_bytes, stride: tvb_stride,
            },
            RendObj::TargetRec => MapPages::Pages(&bulk.target_rec.pages),
            RendObj::Tpc => MapPages::Pages(bulk.target.range(0, target_bytes)?),
            RendObj::Pool => match (lay.pool(), &bulk.rpool) {
                (Some(pool), Some(mem)) => MapPages::SplitCachedTail {
                    pages: mem.range(0, rpool_bytes as usize)?,
                    table_bytes: pool.table_bytes,
                },
                _ => MapPages::None,
            },
            _ => MapPages::None,
        };
        if let Err(e) = map_graph_range(
            Some(vm), fw, lay.range(m.obj), m.perm(lay.is_m5), LowerMap::None, src,
        ) {
            vm.unmap_internal_ranges(&lay.bulk_client_ranges());
            return Err(e);
        }
    }
    Ok(())
}

impl SksmRenderBulk {
    #[inline(never)]
    fn new(
        ddev: &AuroraDrmDevice<kernel::drm::Registered>, fw: &Firmware, lay: &SksmRenderLayout,
    ) -> Result<Self> {
        let charge = ddev.registration_data_with(|reg| {
            gem::MemReservation::kernel(&reg.ledger, lay.pinned_bytes() as u64)
        });
        let dev = {
            let bound_dev: &Device<Bound> = ddev.as_ref().as_ref();
            bound_dev.as_raw()
        };
        let (state_gva, state_bytes) = lay.range(RendObj::State);
        let state_obj = fw.alloc_fw_obj_with_lower_wc_nosync(state_bytes as usize, state_gva)?;
        let pb_aux = PinnedPages::new(dev, SKSM_PB_AUX_BYTES)?;
        let tvb = PinnedPages::new(dev, lay.tvb_bytes())?;
        let (target_gva, target_rec_bytes) = lay.range(RendObj::TargetRec);
        let target_rec =
            fw.alloc_fw_obj_with_lower_wc_nosync(target_rec_bytes as usize, target_gva)?;
        let target = PinnedPages::new(dev, lay.target_bytes())?;
        let rpool = match lay.pool() {
            Some(pool) => {
                let mem = PinnedPages::new(dev, pool.total)?;
                pool.seed_tables(&mem)?;
                Some(mem)
            }
            None => None,
        };
        Ok(Self { state_obj, pb_aux, tvb, target_rec, target, rpool, _charge: charge })
    }
}

struct RenderQids {
    fw: Arc<Firmware>,
    ta: u32,
    fs: u32,
}

impl Drop for RenderQids {
    fn drop(&mut self) { self.fw.free_qid(self.ta); self.fw.free_qid(self.fs); }
}

impl SksmRenderGraph {
    #[inline]
    fn layout(&self) -> SksmRenderLayout {
        SksmRenderLayout::new_for_compact_hal(
            self.pb_layout, self.g17p_compact, self.has_gtp, self.is_hal400,
            crate::fw::sksm_render_pair_of(self.ta_qid),
        )
    }
    fn client_ranges(&self) -> [(u64, u64); SKSM_RENDER_MAPS.len()] {
        self.layout().client_ranges()
    }
    fn lower_ranges(&self) -> [(u64, u64); SKSM_RENDER_MAPS.len()] { self.layout().lower_ranges() }
    fn pages_of(&self, obj: RendObj) -> Result<MapPages<'_>> {
        let bulk = || self.bulk.as_ref().ok_or(EINVAL);
        Ok(match obj {
            RendObj::TaKickRing => MapPages::Pages(&self.ta_kick_ring.pages),
            RendObj::FsKickRing => MapPages::Pages(&self.fs_kick_ring.pages),
            RendObj::Descriptors => MapPages::Pages(&self.descriptors.pages),
            RendObj::State => MapPages::Pages(&bulk()?.state_obj.pages),
            RendObj::PbPageList => MapPages::Pages(
                self.pb_graph .pages_slice(self.pb_layout.pages_off, self.pb_layout.page_bytes),
            ),
            RendObj::Metrics => MapPages::Pages(&self.metrics.pages),
            RendObj::PbScratch => MapPages::Pages(bulk()?.pb_aux.range(0, 4 * PAGE_SIZE)?),
            RendObj::PbDiscard => {
                MapPages::Pages(bulk()?.pb_aux.range(4 * PAGE_SIZE, 2 * PAGE_SIZE)?)
            }
            RendObj::Tvb => MapPages::Blocks {
                pages: bulk()?.tvb.pages(), n: self.tvb_blocks, blk: self.tvb_blk_bytes,
                stride: self.tvb_stride,
            },
            RendObj::TargetRec => MapPages::Pages(&bulk()?.target_rec.pages),
            RendObj::Tpc => MapPages::Pages(bulk()?.target.range(0, self.target_bytes)?),
            RendObj::Pool => match (self.layout().pool(), &bulk()?.rpool) {
                (Some(pool), Some(mem)) => MapPages::SplitCachedTail {
                    pages: mem.range(0, self.rpool_bytes)?,
                    table_bytes: pool.table_bytes,
                },
                _ => MapPages::None,
            },
        })
    }
    fn map_ranges(&self, vm: &Vm, with_lower: bool) -> Result {
        let lay = self.layout();
        for m in SKSM_RENDER_MAPS.iter() {
            let need_lower =
                m.lower || (self.is_m5 && self.g17p_compact && matches!(m.obj, RendObj::Metrics));
            map_graph_range(
                Some(vm), &self.fw, lay.range(m.obj), m.perm(self.is_m5),
                m.lower_map(self.is_m5, with_lower && need_lower), self.pages_of(m.obj)?,
            )?;
        }
        Ok(())
    }
    fn map_bulk_lower(&self) -> Result {
        let lay = self.layout();
        for m in SKSM_RENDER_MAPS.iter().filter(|m| m.bulk && m.lower) {
            map_graph_range(
                None, &self.fw, lay.range(m.obj), ClientPerm::None,
                m.lower_map(self.is_m5, true), self.pages_of(m.obj)?,
            )?;
        }
        Ok(())
    }
    fn free_bulk(&mut self) {
        if let Some(bulk) = self.bulk.take() {
            let ranges = self.layout().bulk_lower_ranges();
            release_after_unmap(|| self.fw.unmap_lower_ranges(&ranges), bulk);
            self.bulk_scrub.dropped();
        }
    }
    pub(crate) fn scrub_given_back(&mut self) {
        if self.bulk.is_none() { return; }
        let Some(gen) = self.bulk_scrub.begin() else { return; };
        let ranges = self.layout().bulk_lower_ranges();
        self.fw.unmap_lower_ranges(&ranges);
        let ok = self.scrub_bulk().is_ok() && self.map_bulk_lower().is_ok();
        if ok {
            self.fw.sync_and_tlbi_fw();
        } else {
            self.fw.unmap_lower_ranges(&ranges);
        }
        self.bulk_scrub.finish(gen, ok);
    }
    fn restore_bulk(&mut self, ddev: &AuroraDrmDevice<kernel::drm::Registered>) -> Result {
        if self.bulk.is_some() { return Ok(()); }
        let lay = self.layout();
        self.bulk = Some(SksmRenderBulk::new(ddev, &self.fw, &lay)?);
        if let Err(e) = self.map_bulk_lower() { self.free_bulk(); return Err(e); }
        self.bulk_scrub.fresh();
        if self.is_m5 {
            let (tvb_blocks, tvb_blk_bytes, _) = lay.tvb_geometry();
            self.fw.sksm_install_pb_desc(
                self.pb_slot, self.pb_page_list_client,
                (tvb_blocks * (tvb_blk_bytes / 0x8000)) as u32,
            );
        }
        self.fw.sync_and_tlbi_fw();
        Ok(())
    }
    #[inline(never)]
    fn reclaim_open_bulk_take(&mut self) -> Option<KBox<ReclaimedRenderBulk>> {
        if self.bulk.is_none() || !self.is_drained() || !self.pool_settled()
            || !self.fw.is_healthy() || self.fw.stopped() || self.fw.is_classic_recovering()
            || self.fw.is_sleep_paused_or_parked()
        {
            return None;
        }
        // The backlog worker may wait for the queue lock held here, so this must not reclaim.
        let slot = KBox::<ReclaimedRenderBulk>::new_uninit(GFP_NOWAIT).ok()?;
        let fw = self.fw.clone();
        // Unpublish TVB before releasing freelist/bulk so no firmware TVB-grow worker can
        // commit an extension concurrently, and hold the kick gate across freelist release
        // so `stage_c_drain()` waits instead of stopping firmware mid-release. Lock order
        // matches `reply_tvb` and `shrink_grown_tvb_take`: `tvb_growth` -> nonblocking gate.
        let _gate = {
            let _growth = self.tvb_growth.lock();
            let gate = fw.try_enter_kick_gate()?;
            if fw.is_sleep_paused_or_parked() {
                return None;
            }
            if self.tvb_published {
                fw.unregister_tvb(self.pb_slot, self.pb_token);
                self.tvb_published = false;
            }
            gate
        };
        if self.plan_pool_used {
            if !self.release_freelist_if_needed() {
                return None;
            }
            self.fl_gen = next_freelist_gen(self.fl_gen);
            self.needs_reconfig = true;
            self.plan_pool_used = false;
        }
        drop(_gate);
        let (grown, tvb_exts) = {
            let mut tg = self.tvb_growth.lock();
            (core::mem::take(&mut tg.grown), core::mem::take(&mut tg.exts))
        };
        self.note_heap(
            tvb::HeapEventKind::Reclaim, shim::timer_ns(), self.tvb_blocks + grown, 0, true,
            self.heap_words(),
        );
        self.tvb_deferred = None;
        self.tvb_last_pub_ns = 0;
        self.pb_initialized = false;
        self.pb_token = self.fw.next_pb_token();
        self.needs_reconfig = true;
        self.fw.clear_idle_fl_slot(self.slot_id);
        let plan_pool = self.plan_pool.take();
        if !self.is_m5 {
            if let Some(ref p) = plan_pool {
                self.fw.note_vacated_pool(
                    self.mapped_asid, self.fl_slot, p.fl_gen, p.obj.gva, p.obj.bytes,
                    crate::fw::VacatedPoolKind::RenderBulkReclaim,
                );
            }
        }
        let mesh_storage = self.mesh_storage.take();
        let targets = self.targets.take_all();
        let bulk = self.bulk.take()?;
        let lay = self.layout();
        self.fw.unmap_lower_ranges(&lay.bulk_lower_ranges());
        self.bulk_scrub.dropped();
        Some(slot.write(ReclaimedRenderBulk {
            _bulk: bulk,
            client_ranges: lay.bulk_client_ranges(),
            plan_pool,
            mesh_storage,
            tvb_exts,
            targets,
        }))
    }
    fn install_open_bulk(&mut self, bulk: &mut Option<SksmRenderBulk>) -> Result {
        let lay = self.layout();
        let taken = bulk.take().ok_or(EINVAL)?;
        self.bulk = Some(taken);
        if let Err(e) = self.map_bulk_lower() {
            self.fw.unmap_lower_ranges(&lay.bulk_lower_ranges());
            self.bulk_scrub.dropped();
            *bulk = self.bulk.take();
            return Err(e);
        }
        let mut block_gvas = [0u64; 48];
        let n = self.tvb_blocks.min(block_gvas.len());
        for (i, bva) in block_gvas.iter_mut().take(n).enumerate() {
            *bva = self.tvb_gva + (i as u64) * self.tvb_stride;
        }
        // SAFETY: `pb_graph.cpu` covers `pb_graph.size` bytes (`>= pb_layout.bytes()`).
        let pb = unsafe { core::slice::from_raw_parts_mut(self.pb_graph.cpu, self.pb_graph.size) };
        let pages = match cmd::encode_sksm_pb_shrink(pb, self.pb_layout, &block_gvas[..n]) {
            Ok(pages) => pages,
            Err(e) => {
                self.fw.unmap_lower_ranges(&lay.bulk_lower_ranges());
                self.bulk_scrub.dropped();
                *bulk = self.bulk.take();
                return Err(e);
            }
        };
        self.clean_reset_heap();
        self.fw.sksm_install_pb_desc(self.pb_slot, self.pb_page_list_client, pages);
        if let Some(pool) = lay.pool() {
            pool.reinstall_g17p_submitted(&self.fw, self.fl_slot, &self.fl_ctrl, &self.fl_state);
            self.fl_synced_rgen = self.fw.reset_generation();
        }
        self.bulk_scrub.fresh();
        self.bulk_scrub.mapped();
        self.aux_fb_dirty = [true; SKSM_RENDER_SLOTS_MAX];
        self.pb_initialized = false;
        self.needs_reconfig = true;
        self.tvb_last_pub_ns = shim::coarse_now_ns();
        self.fw.sync_and_tlbi_fw();
        Ok(())
    }
    fn g17p_pool_blocks(&self) -> usize {
        match self.plan_pool.as_ref() {
            Some(p) => p.blocks,
            None => self.layout().pool().map_or(0, |p| p.blocks),
        }
    }
    fn release_freelist_if_needed(&self) -> bool {
        if let Some(posted_seq) = self.fw.claim_idle_fl_slot(self.slot_id) {
            let released = self.fw.wait_sksm_devctl_seq_consumed(posted_seq);
            if !released { self.ctx.poison(); }
            released
        } else {
            self.ctx.release_freelist(self.fl_gen, self.fl_slot)
        }
    }
    fn install_render_pool_unlocked(
        &mut self, vm_id: u32, asid: u32, obj: &mut Option<GrownObj>, blocks: usize,
        pool: SksmPoolLayout,
    ) -> Result<Option<GrownPool>> {
        if self.mapped_vm_id != vm_id { return Err(EINVAL); }
        let already = if self.is_m5 {
            self.plan_pool.as_ref().is_some_and(|p| p.blocks >= blocks)
        } else { self.g17p_pool_blocks() >= blocks };
        if already { return Ok(None); }
        if self.plan_pool_used && (!self.is_drained() || !self.pool_settled()) {
            return Err(EAGAIN);
        }
        if self.plan_pool_used {
            if !self.release_freelist_if_needed() { return Err(EIO); }
            self.fl_gen = next_freelist_gen(self.fl_gen);
            self.needs_reconfig = true;
        }
        let obj = obj.take().ok_or(EINVAL)?;
        let gva = obj.gva;
        if self.is_m5 {
            if self.plan_pool.is_some() {
                pool.reinstall_m5(&self.fw, self.fl_slot, &self.fl_ctrl, &self.fl_state);
            } else {
                let mut submitted = [0u8; 8];
                self.fl_state.sync_for_cpu(0, 64);
                // SAFETY: `fl_state` is a 16 KiB coherent DMA page; the host counter is at +0.
                unsafe {
                    core::ptr::copy_nonoverlapping(self.fl_state.cpu, submitted.as_mut_ptr(), 8);
                }
                pool.reinstall_m5_completed(
                    &self.fw, self.fl_slot, &self.fl_ctrl, &self.fl_state, submitted,
                );
            }
            self.fw.sync_and_tlbi_fw();
            self.fw.log_m5_render_pool_grown(self.fs_qid, asid, blocks, gva);
        } else {
            /* Both first/re-install of a wide render pool (after vacate/bulk-reclaim/rebind)
             * and replacing a drained G17P pool carry the monotonic host counter in `fl_state`
             * into `fl_ctrl`'s completed field, keeping both synchronized across pool reuse
             * and recovery (matches `pool.install()` on a brand-new graph where `fl_state`
             * starts at 0). */
            pool.reinstall_g17p_submitted(&self.fw, self.fl_slot, &self.fl_ctrl, &self.fl_state);
            self.fl_synced_rgen = self.fw.reset_generation();
            self.fw.sync_and_tlbi_fw();
        }
        let old = self.plan_pool.replace(GrownPool::new(obj, blocks, self.fl_gen));
        if !self.is_m5 {
            if let Some(ref prev) = old {
                self.fw.note_vacated_pool(
                    asid, self.fl_slot, prev.fl_gen, prev.obj.gva, prev.obj.bytes,
                    crate::fw::VacatedPoolKind::RenderReplace,
                );
            }
        }
        self.plan_pool_used = false;
        self.plan_pool_last_pub_ns = shim::coarse_now_ns();
        Ok(old)
    }
    /// Whether this graph holds a dynamic render pool (`plan_pool`) placed in the shared SKSM
    /// pool arena (M5/M6 render pools, wide G17P render pools, or grown G17P RT render pools).
    fn holds_dynamic_plan_pool(&self) -> bool {
        self.plan_pool.is_some()
    }
    /// Before a park ([`park_idle_queue`]): releases the free list of this drained graph in
    /// place, as before a pool goes back, so its release at the park needs nothing more of the
    /// firmware and cannot end in a quarantine that kills the still-open client's context.
    /// False, and the graph stays with its queue, when the firmware did not acknowledge.
    fn settle_for_park(&mut self) -> bool {
        if !self.is_drained() || !self.pool_settled() || self.m5_install_end.is_some() {
            return false;
        }
        if self.plan_pool_used {
            if !self.release_freelist_if_needed() { return false; }
            self.fl_gen = next_freelist_gen(self.fl_gen);
            self.needs_reconfig = true;
            self.plan_pool_used = false;
        }
        true
    }
    /// Takes back a dynamic render pool from a drained graph across all SKSM chips (M5/M6 and
    /// G17P): firmware acknowledges the free-list release before anything is unmapped, the
    /// generation advances so the next render reconfigures the graph, and on non-wide G17P the
    /// fixed default pool is reinstalled. The caller unmaps and drops the returned pool outside
    /// the queue lock.
    fn vacate_plan_pool(&mut self, idle: bool) -> Option<GrownPool> {
        if !self.holds_dynamic_plan_pool()
            || self.bulk.is_none()
            || !self.is_drained()
            || !self.pool_settled()
            || self.m5_install_end.is_some()
        {
            return None;
        }
        if self.plan_pool_used {
            if !self.release_freelist_if_needed() { return None; }
            self.fl_gen = next_freelist_gen(self.fl_gen);
            self.needs_reconfig = true;
            self.plan_pool_used = false;
        }
        self.fw.clear_idle_fl_slot(self.slot_id);
        if !self.is_m5 && !self.pb_layout.wide_render_pool {
            if let Some(pool) = self.layout().pool() {
                pool.reinstall_g17p_submitted(&self.fw, self.fl_slot, &self.fl_ctrl, &self.fl_state);
                self.fl_synced_rgen = self.fw.reset_generation();
                self.fw.sync_and_tlbi_fw();
            }
        }
        let old = self.plan_pool.take();
        self.plan_pool_last_pub_ns = 0;
        if !self.is_m5 {
            if let Some(ref p) = old {
                let kind = if idle {
                    crate::fw::VacatedPoolKind::RenderIdleVacate
                } else {
                    crate::fw::VacatedPoolKind::RenderPressureVacate
                };
                self.fw.note_vacated_pool(
                    self.mapped_asid, self.fl_slot, p.fl_gen, p.obj.gva, p.obj.bytes, kind,
                );
            }
        }
        old
    }
    fn plan_pool_holds(&self, geometry: &PoolGeometry) -> bool {
        self.plan_pool.as_ref().is_some_and(|p| p.blocks >= geometry.blocks)
    }
    /// Whether this render graph has every backing resource ready to execute a render with
    /// `layout`, `need_mesh`, and pool requirement (`m5_need` on M5/M6, `g17p_need` on G17P).
    fn ready_for_render(
        &self,
        layout: &SksmTargetLayout,
        need_mesh: bool,
        m5_need: Option<&PoolGeometry>,
        g17p_need: usize,
    ) -> bool {
        let pool_holds = if self.is_m5 {
            m5_need.is_none_or(|g| self.plan_pool_holds(g))
        } else {
            g17p_need == 0 || self.g17p_pool_blocks() >= g17p_need
        };
        sksm_render_pair_ready(
            self.bulk.is_some(),
            self.targets.holds(layout),
            need_mesh,
            self.mesh_storage.is_some(),
            pool_holds,
        )
    }
    fn note_heap(
        &self, kind: tvb::HeapEventKind, since: u64, blocks: usize, added: usize, granted: bool,
        words: tvb::HeapWords,
    ) {
        self.fw.note_heap(self.pb_slot, since, tvb::HeapEvent {
            kind, blocks: blocks as u16, added: added as u16, granted, words, ..Default::default()
        });
    }
    fn heap_words(&self) -> tvb::HeapWords { tvb::HeapWords::read(&self.pb_graph, self.pb_layout) }
    /// Warns that a drained heap of `blocks` blocks lists only `listed` of them. `inventory` holds
    /// its total, committed, read and reset words before it grows.
    fn warn_missing_blocks(&self, listed: usize, blocks: usize, inventory: [u32; 4]) {
        if !self.fw.allow_fw_event_log() { return; }
        let Some(dev) = self.fw.dev() else { return; };
        dev_warn!(dev,
            "tiler heap {} of asid {} lists only {} of its {} blocks: {:?}\n",
            self.slot_id, self.mapped_asid, listed, blocks, inventory,
        );
    }
    fn publish_tvb(&self, vm: &Arc<Vm>) {
        self.fw.register_tvb(
            self.pb_slot,
            tvb::Owner {
                token: self.pb_token, asid: self.mapped_asid, generation: vm.asid_generation(),
                vm: vm.clone(), pb: self.pb_graph.clone(), pb_layout: self.pb_layout,
                growth: self.tvb_growth.clone(),
            },
        );
    }
    fn unpublish_tvb(&mut self) {
        if self.tvb_published {
            let _growth = self.tvb_growth.lock();
            self.fw.unregister_tvb(self.pb_slot, self.pb_token);
            self.tvb_published = false;
        }
    }
    pub(crate) fn unbind_vm(&mut self, vm: &Vm) {
        self.unpublish_tvb();
        vm.unmap_internal_ranges(&self.client_ranges());
        self.targets.release(vm);
        let growth = core::mem::take(&mut *self.tvb_growth.lock());
        for ext in growth.exts { ext.discard(vm); }
        self.tvb_last_pub_ns = 0;
        if let Some(pool) = self.plan_pool.take() {
            if !self.is_m5 {
                self.fw.note_vacated_pool(
                    vm.asid(), self.fl_slot, pool.fl_gen, pool.obj.gva, pool.obj.bytes,
                    crate::fw::VacatedPoolKind::RenderUnbind,
                );
            }
            vm.unmap_internal_ranges(&[(pool.obj.gva, pool.obj.bytes)]);
        }
        self.plan_pool_used = false;
        if let Some(storage) = self.mesh_storage.take() { storage.discard(vm); }
        if self.mapped_vm_id == vm.id {
            self.mapped_vm_id = 0;
            self.wn_since = None;
            self.room_since = None;
            self.consume_since = None;
        }
    }
    fn support_stamps(&self) -> (u32, u32) {
        self.ta_support.sync_for_cpu(SKSM_SUPPORT_STAMP_OFF, 64);
        self.fs_support.sync_for_cpu(SKSM_SUPPORT_STAMP_OFF, 64);
        // SAFETY: `ta_support` & `fs_support` are PAGE_SIZE coherent DMA pages and
        // `SKSM_SUPPORT_STAMP_OFF + 64 <= PAGE_SIZE`.
        unsafe {
            (
                u32::from_le(core::ptr::read_volatile(
                    self.ta_support .cpu .add(SKSM_SUPPORT_STAMP_OFF) .cast::<u32>(),
                )),
                u32::from_le(core::ptr::read_volatile(
                    self.fs_support .cpu .add(SKSM_SUPPORT_STAMP_OFF) .cast::<u32>(),
                )),
            )
        }
    }
    fn mesh_storage_register_noalloc(&self) -> Result<u64> {
        let storage = self.mesh_storage.as_ref().ok_or(ENOMEM)?;
        Ok((storage.gva & 0xffff_ffff_ffff) | (crate::target::MESH_STORAGE_CHUNKS << 48))
    }
    const M5_PB_PEAK_PAGES: usize = 0x340;
    const M5_PB_RESET: usize = 0x360;
    fn m5_pb_word(&self, off: usize) -> u32 {
        // SAFETY: aligned words of the M5 PB control, kept by this graph.
        unsafe { u32::from_le(core::ptr::read_volatile(self.pb_graph.cpu.add(off).cast::<u32>())) }
    }
    fn m5_inventory(&self) -> [u32; 4] {
        [0x300, 0x304, 0x308, Self::M5_PB_RESET].map(|o| self.m5_pb_word(o))
    }
    fn idle_heap_target(&self) -> Option<usize> {
        if !self.is_drained() { return None; }
        let peak = self.m5_pb_word(Self::M5_PB_PEAK_PAGES);
        self.pb_layout.m5_idle_target(peak, self.tvb_blocks)?;
        let blocks = self.tvb_blocks + self.tvb_growth.try_lock()?.grown;
        let target = self.pb_layout.m5_idle_target(peak, blocks)?;
        if self.tvb_deferred.is_some_and(|t| Instant::<Monotonic>::now() - t < TVB_GROWTH_RETRY) {
            return None;
        }
        Some(target)
    }
    fn install_idle_heap(
        &self, blocks: usize, added: impl ExactSizeIterator<Item = u64>, read: usize,
    ) {
        let base = self.pb_graph.cpu;
        let layout = self.pb_layout;
        let off = layout.pages_off;
        // SAFETY: the private state and block table end at the first client page.
        let header = unsafe { core::slice::from_raw_parts_mut(base, off) };
        let (total, pages) = layout.m5_idle_heap(header, blocks, added, read, |i, p| {
            // SAFETY: every inventory slot has space for all its aligned page words.
            unsafe { core::ptr::write_volatile(base.add(off + i * 4).cast::<u32>(), p.to_le()) }
        });
        self.pb_graph.clean_range(0, 0xc0);
        self.pb_graph.clean_range(0x4000, layout.slots * 8);
        self.pb_graph.clean_range(off, layout.page_bytes);
        shim::dsb_sy();
        put_u32(header, 0x300, total);
        self.pb_graph.clean_range(0x300, 64);
        shim::dsb_sy();
        put_u32(header, 0x304, total);
        self.pb_graph.clean_range(0x300, 64);
        shim::dsb_sy();
        self.fw.sksm_install_pb_desc(self.pb_slot, self.pb_page_list_client, pages);
    }
    fn g17p_auto_tvb_target(&self) -> Option<usize> {
        let blocks = self.tvb_blocks + self.tvb_growth.lock().grown;
        let max_blocks = self.pb_layout.normal_blocks;
        if blocks >= max_blocks { return None; }
        let since_bind = self.submitted.wrapping_sub(self.binding_start);
        if since_bind == 0 || (since_bind >= 8 && since_bind % 8 != 0) { return None; }
        if self.tvb_deferred.is_some_and(|t| Instant::<Monotonic>::now() - t < TVB_GROWTH_RETRY) {
            return None;
        }
        self.pb_graph.sync_for_cpu(cmd::G17P_PB_MAX_PAGES_OFF, 64);
        // SAFETY: `pb_graph` covers `G17P_PB_CONTROL + 0x80`; firmware writes `max_pages` at +0x40.
        let used_pages = unsafe {
            u32::from_le(core::ptr::read_volatile(
                self.pb_graph .cpu .add(cmd::G17P_PB_MAX_PAGES_OFF) .cast::<u32>(),
            ))
        };
        g17p_tvb_auto_target(used_pages as usize, blocks, max_blocks)
    }
    fn tvb_growth(
        &mut self, ddev: &AuroraDrmDevice<kernel::drm::Registered>, required: usize,
        mandatory: bool,
    ) -> TvbStep {
        let blocks = self.tvb_blocks + self.tvb_growth.lock().grown;
        if blocks >= required { return TvbStep::Hold; }
        let idle = self.is_drained();
        let now = Instant::<Monotonic>::now();
        let deferred = self.tvb_deferred.is_some_and(|t| now - t < TVB_GROWTH_RETRY);
        let bytes = ((required - blocks) * self.tvb_blk_bytes) as u64;
        let admitted = (idle && mandatory)
            || ddev.registration_data_with(|reg| reg.ledger.growth_fits(bytes));
        let step = if mandatory { tvb_step(blocks, required, idle, deferred, admitted) } else {
            tvb_auto_step(blocks, required, idle, deferred, admitted)
        };
        if step == TvbStep::Defer { self.tvb_deferred = Some(now); }
        step
    }
    fn install_tvb_growth(&self, blocks: usize, added: &[u64], idle: bool) -> Result {
        let size = self.pb_graph.size;
        let before = self.heap_words();
        self.pb_graph.sync_for_cpu(cmd::G17P_PB_CONTROL, 64);
        self.pb_graph.sync_for_cpu(cmd::G17P_PB_BLOCK_TABLE, cmd::G17P_PB_BLOCK_SLOTS * 8);
        // SAFETY: `pb_graph` is the G17P PB graph `create` encoded, `size` bytes; this queue holds
        // the pair. The block table and control are read as firmware last wrote them.
        let pb = unsafe { core::slice::from_raw_parts_mut(self.pb_graph.cpu, size) };
        let grown = cmd::encode_sksm_pb_growth(pb, blocks, added, idle)?;
        self.pb_graph.clean_range(cmd::G17P_PB_BLOCK_TABLE, cmd::G17P_PB_BLOCK_SLOTS * 8);
        if grown.pages.is_some() {
            self.pb_graph.clean_range(0, 0xc0);
            self.pb_graph.clean_range(cmd::G17P_PB_PAGE_LIST, self.pb_layout.page_bytes);
        }
        shim::dsb_sy();
        put_u32(pb, cmd::G17P_PB_CONTROL, grown.total);
        self.pb_graph.clean_range(cmd::G17P_PB_CONTROL, 64);
        shim::dsb_sy();
        put_u32(pb, cmd::G17P_PB_CONTROL + 4, grown.total);
        self.pb_graph.clean_range(cmd::G17P_PB_CONTROL, 64);
        shim::dsb_sy();
        if let Some(pages) = grown.pages {
            self.fw.sksm_install_pb_desc(self.pb_slot, self.pb_page_list_client, pages);
            let listed = pages as usize / cmd::G17P_PB_BLOCK_PAGES - added.len();
            if listed < blocks {
                let inventory = [before.total, before.committed, before.read, before.reset];
                self.warn_missing_blocks(listed, blocks, inventory);
            }
        }
        Ok(())
    }
    #[inline]
    fn records_in_use(&self, bulk: &SksmRenderBulk) -> (u64, *mut u8, usize) {
        self.targets.records().unwrap_or((
            self.target_rec_gva, bulk.target_rec.cpu, bulk.target_rec.size,
        ))
    }
    #[inline]
    fn tpc_in_use(&self) -> u64 { self.targets.tpc_va().unwrap_or(self.tpc_gva) }
    pub(crate) fn unbind_pinned_vm(&mut self) {
        if let Some(vm) = self.pinned_vm.take() {
            vm.note_asid_fence(self.fw.control_fence());
            self.unbind_vm(&vm);
        }
    }
    fn observe_kill_ack(&self, was_killed: impl Fn(u64) -> bool) -> bool {
        persist_kill_ack(&self.kill_acked, self.kill_cookie, was_killed)
    }

    /// Whether a deep sleep may stop firmware with this graph still in quarantine: its context is
    /// dead there, even if the graph is not fit for reuse. Leaves `kill_ack_rgen` alone, which
    /// only a sweep outside a recovery may set.
    pub(crate) fn lets_firmware_stop(&self, was_killed: impl Fn(u64) -> bool) -> bool {
        self.held_until_stop || self.observe_kill_ack(was_killed)
    }

    fn v26_counters_settled(&self) -> bool {
        !self.plan_pool_used || self.freelist_counters_settled()
    }

    fn kill_cookie_seed(&self) -> u64 {
        (u64::from(self.fs_qid) + 1) | (self.submitted.wrapping_add(1) << 16) | (1u64 << 63)
    }

    pub(crate) fn hold_log_info(&self) -> (u32, u32, u64, u32, u32) {
        let (d_ta, d_fs) = self.read_pair_done();
        (
            self.fs_qid,
            self.mapped_asid,
            self.submitted,
            (self.ta_item_prod << 16) | (self.fs_item_prod & 0xffff),
            (d_ta << 16) | (d_fs & 0xffff),
        )
    }

    /// As [`SksmComputeGraph::begin_v26b123_kill_escalation`], for a render graph.
    pub(crate) fn begin_v26b123_kill_escalation(
        &mut self, cur_rgen: u64,
    ) -> Option<(Arc<SksmContext>, u64)> {
        if !self.is_v26b123 || self.held_until_stop || self.kill_cookie != 0 {
            return None;
        }
        let existing = self.ctx.kill_cookie();
        let ctx_killed = existing != 0;
        if !ctx_killed && cur_rgen <= self.quarantine_rgen {
            return None;
        }
        let drained = !ctx_killed && self.is_drained();
        let counters_settled = !ctx_killed && self.v26_counters_settled();
        if !sksm_v26b123_needs_kill_escalation(
            self.is_v26b123, self.held_until_stop, false, ctx_killed, drained, counters_settled,
            cur_rgen, self.quarantine_rgen,
        ) {
            return None;
        }
        if existing != 0 {
            self.kill_cookie = existing;
            self.kill_acked.store(false, Ordering::Release);
            self.kill_ack_rgen.store(0, Ordering::Release);
            return None;
        }
        let seed = self.kill_cookie_seed();
        self.kill_cookie = seed;
        self.kill_acked.store(false, Ordering::Release);
        self.kill_ack_rgen.store(0, Ordering::Release);
        Some((self.ctx.current().clone(), seed))
    }

    pub(crate) fn finish_v26b123_kill_escalation(
        &mut self, ctx: &Arc<SksmContext>, seed: u64, actual: u64,
    ) {
        if Arc::ptr_eq(self.ctx.current(), ctx) {
            sksm_finish_kill_escalation(
                &mut self.kill_cookie, &self.kill_acked, &self.kill_ack_rgen, seed, actual,
            );
        }
    }

    /// Whether an acked undrained `v26b123` graph should be moved to `held_until_stop` so
    /// quarantine sweeps and sleep settle stop polling it while keeping its slot held until
    /// firmware stops for good (`stopped() == crashed || halted`).
    pub(crate) fn should_hold_until_stop(
        &self, channel_ack_pending: bool, was_killed: impl Fn(u64) -> bool,
    ) -> bool {
        if !self.is_v26b123 || self.held_until_stop || self.kill_cookie == 0 {
            return false;
        }
        let acked = self.observe_kill_ack(was_killed);
        let v26_settled =
            !self.quarantined_undrained && self.is_drained() && self.v26_counters_settled();
        sksm_v26b123_hold_until_stop(
            self.is_v26b123, self.held_until_stop, true, v26_settled, acked, channel_ack_pending,
        )
    }

    pub(crate) fn can_reclaim(
        &self, cur_rgen: u64, stopped: bool, was_killed: impl Fn(u64) -> bool,
    ) -> bool {
        sksm_graph_can_reclaim(
            self.is_m5,
            self.is_v26b123,
            true,
            self.held_until_stop,
            self.quarantined_undrained,
            self.kill_cookie,
            self.ctx.killed(),
            &self.kill_acked,
            &self.kill_ack_rgen,
            self.quarantine_rgen,
            cur_rgen,
            stopped,
            self.plan_pool_used,
            self.queues_published(),
            || self.is_drained(),
            || self.pool_settled(),
            || self.freelist_counters_settled(),
            was_killed,
        )
    }
    pub(crate) fn qids(&self) -> [u32; 2] { [self.ta_qid, self.fs_qid] }
    fn scrub_bulk(&self) -> Result {
        let bulk = self.bulk.as_ref().ok_or(EINVAL)?;
        bulk.pb_aux.zero(0, SKSM_PB_AUX_BYTES)?;
        bulk.tvb.zero(0, self.tvb_blocks * self.tvb_blk_bytes)?;
        bulk.target.zero(0, self.target_bytes)?;
        if let (Some(pool), Some(mem)) = (self.layout().pool(), &bulk.rpool) {
            mem.zero(pool.table_bytes, self.rpool_bytes.saturating_sub(pool.table_bytes))?;
            pool.reseed_tables(mem)?;
        }
        zero_fw_obj(&bulk.state_obj);
        zero_fw_obj(&bulk.target_rec);
        Ok(())
    }
    /// Writes back everything `encode_sksm_pb_shrink` resets, the control words last.
    fn clean_reset_heap(&self) {
        let layout = self.pb_layout;
        self.pb_graph.clean_range(0, 0xc0);
        self.pb_graph.clean_range(layout.blocks_off(), layout.slots * 8);
        self.pb_graph.clean_range(layout.pages_off, layout.page_bytes);
        shim::dsb_sy();
        self.pb_graph.clean_range(layout.control_off(), 0x80);
        shim::dsb_sy();
    }
    fn scrub_retained(&mut self) -> Result {
        if self.is_m5 {
            let parent = kick_entry_off(self.fw.qid_last_ts(self.ta_qid));
            zero_fw_obj_except(&self.ta_kick_ring, parent, 0x200);
            zero_fw_obj_except(&self.fs_kick_ring, parent, 0x200);
        } else {
            zero_fw_obj(&self.ta_kick_ring);
            zero_fw_obj(&self.fs_kick_ring);
        }
        zero_fw_obj(&self.descriptors);
        if let Some(t) = self.template.as_deref_mut() { t.forget_slots(); }
        zero_fw_obj(&self.metrics);
        let mut block_gvas = [0u64; 48];
        let n = self.tvb_blocks.min(block_gvas.len());
        for (i, bva) in block_gvas.iter_mut().take(n).enumerate() {
            *bva = self.tvb_gva + (i as u64) * self.tvb_stride;
        }
        // SAFETY: `pb_graph.cpu` covers `pb_graph.size` bytes, the PB graph `create` encoded.
        let pb = unsafe { core::slice::from_raw_parts_mut(self.pb_graph.cpu, self.pb_graph.size) };
        if self.is_m5 {
            rebind_m5_heap(pb, self.pb_layout, &block_gvas[..n])?;
            self.clean_reset_heap();
        } else {
            cmd::encode_sksm_pb_graph(
                pb, self.pb_layout, self.pb_graph.gpu_va, self.pb_page_list_client,
                self.metrics_client_gva, self.metrics.gpu_va, &block_gvas[..n], self.pb_scratch_gva,
                self.pb_discard_gva, self.pb_slot,
            );
            self.pb_graph.clean_all();
            self.cluster_affinity = 0;
        }
        Ok(())
    }
    fn bind_vm(&mut self, vm: &Vm) -> Result {
        if self.mapped_vm_id == vm.id { return Ok(()); }
        if !self.bulk_scrub.usable() { return Err(EINVAL); }
        self.scrub_retained()?;
        self.bulk_scrub.mapped();
        self.map_ranges(vm, false)?;
        let (tvb_blocks, tvb_blk_bytes, _) = self.layout().tvb_geometry();
        self.fw.sksm_install_pb_desc(
            self.pb_slot, self.pb_page_list_client,
            (tvb_blocks * (tvb_blk_bytes / 0x8000)) as u32,
        );
        if !self.is_m5 {
            if let Some(pool) = self.layout().pool() {
                pool.reinstall_g17p_submitted(
                    &self.fw, self.fl_slot, &self.fl_ctrl, &self.fl_state,
                );
                self.fl_synced_rgen = self.fw.reset_generation();
            }
        }
        self.fw.sync_and_tlbi_fw();
        if self.mapped_asid != vm.asid() {
            self.needs_reconfig = true;
            self.mapped_asid = vm.asid();
            self.pb_token = self.fw.next_pb_token();
        }
        self.aux_fb_dirty = [true; SKSM_RENDER_SLOTS_MAX];
        self.mapped_vm_id = vm.id;
        self.tvb_last_pub_ns = shim::coarse_now_ns();
        let words = self.heap_words();
        let desc_pages = self.fw.sksm_pb_desc_pages(self.pb_slot);
        let base = (self.tvb_blocks * self.pb_layout.block_pages()) as u32;
        if (words.pages != base || desc_pages != base) && self.fw.allow_fw_event_log() {
            if let Some(dev) = self.fw.dev() {
                dev_warn!(dev,
                    "tiler heap {} bound to asid {} with {} pages in its header and {} in its descriptor, not {}: {:?}\n",
                    self.slot_id, self.mapped_asid, words.pages, desc_pages, base, words,
                );
            }
        }
        self.note_heap(
            tvb::HeapEventKind::Bind, shim::timer_ns(), self.tvb_blocks, 0, true, words,
        );
        Ok(())
    }
    fn set_cluster_affinity(&mut self, affinity: u32) {
        if self.cluster_affinity == affinity { return; }
        // SAFETY: `pb_graph` covers the parameter buffer state, its first 0xc0 bytes.
        unsafe {
            core::ptr::write_volatile(
                self.pb_graph .cpu .add(SKSM_PB_CLUSTER_AFFINITY_OFF) .cast::<u32>(),
                affinity.to_le(),
            );
        }
        self.pb_graph.clean_range(0, 64);
        self.cluster_affinity = affinity;
    }
    #[allow(clippy::too_many_arguments)]
    fn checkout_or_create(
        ddev: &AuroraDrmDevice<kernel::drm::Registered>, fw: Arc<Firmware>, vm: &Vm,
        spec: &ChipSpec, policy: &SksmPolicy, owner_pid: u32, ctx: &Arc<SksmContext>,
        render_stamp_slot: &Arc<StampSlot>, pair: usize,
    ) -> Result<KBox<Self>> {
        let affinity = if spec.is_m5_family() {
            render_cluster_affinity(pair, crate::chip::m5_board().clusters)
        } else if pair > 0 {
            let clusters = ddev.registration_data_with(|reg| reg.topo.num_clusters_total);
            render_cluster_affinity(pair, clusters)
        } else { 0 };
        let (slot_id, existing) = fw.checkout_sksm_render_slot()?;
        if let Some(mut sr) = existing {
            if !sr.bulk_scrub.usable() { sr.free_bulk(); }
            if let Err(e) = sr.restore_bulk(ddev) {
                fw.return_sksm_render_graph(slot_id, Some(sr));
                return Err(e);
            }
            if let Err(e) = sr.bind_vm(vm) {
                sr.unbind_vm(vm);
                fw.return_sksm_render_graph(slot_id, Some(sr));
                return Err(e);
            }
            if !sksm_render_rebinds_fresh_queues(spec) {
                sr.set_policy(policy);
                sr.set_owner(owner_pid);
                sr.set_context(ctx);
                sr.binding_start = sr.submitted;
                sr.m5_cfg_published = false;
            } else if let Err(e) = sr.rebind_g17p_queues(spec, policy, owner_pid, ctx) {
                sr.unbind_vm(vm);
                fw.return_sksm_render_graph(slot_id, Some(sr));
                return Err(e);
            }
            sr.set_cluster_affinity(affinity);
            render_stamp_slot.set_base(sr.stamp_base);
            fw.register_slot(
                sr.fs_qid, render_stamp_slot.clone(),
                (sr.fs_support.cpu as usize) + SKSM_SUPPORT_STAMP_OFF, vm.asid(), sr.ta_qid,
                Some(sksm_render_watch(&sr)),
            );
            return Ok(sr);
        }
        match Self::create(
            ddev, fw.clone(), slot_id, vm, spec, policy, owner_pid, ctx, render_stamp_slot,
        ) {
            Ok(mut sr) => { sr.set_cluster_affinity(affinity); Ok(sr) }
            Err(e) => { fw.return_sksm_render_graph(slot_id, None); Err(e) }
        }
    }
    fn queues_published(&self) -> bool { self.submitted != self.binding_start }
    fn owner_published(&self) -> bool {
        sksm_owner_published(self.submitted, self.binding_start, self.m5_cfg_published)
    }
    fn rebind_g17p_queues(
        &mut self, spec: &ChipSpec, policy: &SksmPolicy, owner_pid: u32, ctx: &Arc<SksmContext>,
    ) -> Result {
        let context_changed = !Arc::ptr_eq(self.ctx.current(), ctx);
        let same_binding = self.policy == *policy && self.owner_pid == owner_pid && !context_changed;
        let action = sksm_rebind_queues_action(same_binding, self.submitted, self.binding_start);
        if action == RebindQueuesAction::KeepCurrent {
            return Ok(());
        }
        let queues = self.fw.alloc_render_queues_nosync()?;
        let [ta, fs] = Self::seed_queues(&queues, spec, self.qids(), policy, owner_pid, ctx);
        self.fw.sync_and_tlbi_fw();
        let gate = self.fw.enter_kick_gate()?;
        let mut old = core::mem::replace(&mut self.queues, queues);
        self.ta_qva = ta;
        self.fs_qva = fs;
        self.register_queues();
        drop(gate);
        if self.ctx.poisoned() { old.set_cached_return(0, true); }
        if let Some(retire) = sksm_replace_queues_slot(action, &mut self.previous_queues, old) {
            self.retire_queues(retire);
        }
        self.ta_item_prod = 0;
        self.fs_item_prod = 0;
        self.ta_rec_item_end.fill(None);
        self.fs_rec_item_end.fill(None);
        self.binding_start = self.submitted;
        self.last_target_stamp = None;
        ctx.note_qid(self.ta_qid);
        ctx.note_qid(self.fs_qid);
        if context_changed { drop(self.ctx.rebind(ctx.clone())); }
        self.policy = *policy;
        self.owner_pid = owner_pid;
        self.needs_reconfig = true;
        Ok(())
    }
    fn set_policy(&mut self, policy: &SksmPolicy) {
        if self.policy == *policy { return; }
        let stride = if self.is_m5 { 0x80 } else { 0xc0 };
        for qid in [self.ta_qid, self.fs_qid] {
            let off = qid as usize * stride;
            // SAFETY: `queues` is 0x1c000 bytes and every QID's record ends below 0x9000.
            let rec = unsafe { core::slice::from_raw_parts_mut(self.queues.cpu.add(off), stride) };
            cmd::put_sksm_queue_record_policy(rec, self.is_m5, policy);
            self.queues.clean_range(off, stride);
        }
        self.policy = *policy;
        self.needs_reconfig = true;
    }
    fn set_owner(&mut self, owner_pid: u32) {
        if self.owner_pid == owner_pid { return; }
        let stride = if self.is_m5 { 0x80 } else { 0xc0 };
        for qid in [self.ta_qid, self.fs_qid] {
            let off = qid as usize * stride;
            // SAFETY: `queues` is 0x1c000 bytes and every QID's record ends below 0x9000.
            let rec = unsafe { core::slice::from_raw_parts_mut(self.queues.cpu.add(off), stride) };
            cmd::put_sksm_queue_record_owner(rec, self.is_m5, owner_pid);
            self.queues.clean_range(off, stride);
        }
        self.owner_pid = owner_pid;
        self.needs_reconfig = true;
    }
    fn set_context(&mut self, ctx: &Arc<SksmContext>) {
        ctx.note_qid(self.ta_qid);
        ctx.note_qid(self.fs_qid);
        if Arc::ptr_eq(self.ctx.current(), ctx) { return; }
        let stride = if self.is_m5 { 0x80 } else { 0xc0 };
        // SAFETY: `queues` is 0x1c000 bytes and every QID's record ends below 0x9000.
        let qs = unsafe {
            core::slice::from_raw_parts_mut(self.queues.cpu, crate::fw::SKSM_RENDER_QUEUE_SIZE)
        };
        rebind_sksm_render_queue_records(
            qs, self.is_m5, [self.ta_qid, self.fs_qid], ctx.work_head_va(), ctx.scheduler_va(),
        );
        for qid in [self.ta_qid, self.fs_qid] {
            self.queues.clean_range(qid as usize * stride, stride);
        }
        drop(self.ctx.rebind(ctx.clone()));
        self.needs_reconfig = true;
    }
    fn seed_queues(
        queues: &FwObj, spec: &ChipSpec, qids: [u32; 2], policy: &SksmPolicy, owner_pid: u32,
        ctx: &SksmContext,
    ) -> [u64; 2] {
        let base = queues.gpu_va;
        let is_m5 = spec.is_m5_family();
        let stride = if is_m5 { 0x80 } else { 0xc0 };
        // SAFETY: alloc_render_queues_nosync supplies 0x1c000 zeroed WC bytes.
        let qs = unsafe {
            core::slice::from_raw_parts_mut(queues.cpu, crate::fw::SKSM_RENDER_QUEUE_SIZE)
        };
        seed_pointer_blocks(qs, [0x9000, 0x9080], spec.is_sksm_v26b123());
        put_u64(qs, 0xa008, base + 0xa000);
        let mut vas = [0; 2];
        for (stage, qid) in qids.into_iter().enumerate() {
            let off = qid as usize * stride;
            let pointers = 0x9000 + stage * 0x80;
            let items = 0xc000 + stage * 0x4000;
            cmd::encode_sksm_queue_record(
                &mut qs[off..off + stride], is_m5, base + pointers as u64, base + items as u64,
                ctx.work_head_va(), ctx.scheduler_va(), policy, owner_pid,
            );
            vas[stage] = base + off as u64;
        }
        queues.clean_all();
        vas
    }
    fn register_queues(&self) {
        let cpu = self.queues.cpu as usize;
        self.fw.register_sksm_queue(self.ta_qid, self.ta_qva, cpu + 0x9000);
        self.fw.register_sksm_queue(self.fs_qid, self.fs_qva, cpu + 0x9080);
    }
    fn retire_queues(&self, mut queues: FwObj) {
        if queues.cached_qrec() {
            let poisoned =
                self.ctx.poisoned() || self.ctx.bound.as_ref().is_some_and(|c| c.poisoned());
            queues.set_cached_return(self.fw.control_fence(), poisoned);
        }
    }
    #[inline(never)]
    fn init_buffers(
        &mut self, spec: &ChipSpec, policy: &SksmPolicy, owner_pid: u32, ctx: &Arc<SksmContext>,
    ) {
        let pb_bytes = self.pb_layout.bytes();
        let mut block_gvas = [0u64; 48];
        for (i, bva) in block_gvas.iter_mut().take(self.tvb_blocks).enumerate() {
            *bva = self.tvb_gva + (i as u64) * self.tvb_stride;
        }
        // SAFETY: `pb_graph.cpu` covers `pb_bytes`.
        unsafe {
            let pb_slice = core::slice::from_raw_parts_mut(self.pb_graph.cpu, pb_bytes);
            cmd::encode_sksm_pb_graph(
                pb_slice, self.pb_layout, self.pb_graph.gpu_va, self.pb_page_list_client,
                self.metrics_client_gva, self.metrics.gpu_va, &block_gvas[..self.tvb_blocks],
                self.pb_scratch_gva, self.pb_discard_gva, self.pb_slot,
            );
        }
        self.pb_graph.clean_all();
        self.ta_support.clean_all();
        self.fs_support.clean_all();
        let [ta_qva, fs_qva] = Self::seed_queues(
            &self.queues, spec, [self.ta_qid, self.fs_qid], policy, owner_pid, ctx,
        );
        self.ta_qva = ta_qva;
        self.fs_qva = fs_qva;
    }
    #[inline(never)]
    #[allow(clippy::too_many_arguments)]
    fn alloc_graph_box(
        ddev: &AuroraDrmDevice<kernel::drm::Registered>, fw: &Arc<Firmware>, slot_id: u32,
        vm: &Vm, spec: &ChipSpec, policy: &SksmPolicy, owner_pid: u32, ctx: &Arc<SksmContext>,
        ta_qid: u32, fs_qid: u32, pb_slot: u32, fl_slot: u32, pb_layout: cmd::PbLayout,
        lay: &SksmRenderLayout,
    ) -> Result<KBox<Self>> {
        let is_m5 = spec.is_m5_family();
        let g17p_compact = spec.is_g17p_silicon();
        let is_v26b123 = spec.is_sksm_v26b123();
        let is_hal400 = spec.is_hal400();
        let has_gtp = spec.has_sksm_gtp_slices();
        let (metrics_client_gva, metrics_bytes) = lay.range(RendObj::Metrics);
        let (ta_kick_gva, ta_kick_bytes) = lay.range(RendObj::TaKickRing);
        let (fs_kick_gva, fs_kick_bytes) = lay.range(RendObj::FsKickRing);
        let (desc_gva, desc_bytes) = lay.range(RendObj::Descriptors);
        let per_render_meta = (pb_layout.wide_render_pool || is_v26b123) && !is_hal400;
        let pb_bytes = pb_layout.bytes();
        let obj_pred = cmd::render_graph_object().ok_or(EOVERFLOW)?;
        let pb_token = fw.next_pb_token();
        let registered_sleep_epoch = fw.sleep_epoch();
        let fw_ref: &Firmware = fw;
        let fw_self = fw.clone();
        let fw_qids = fw.clone();
        let zero_charge =
            ddev.registration_data_with(|reg| gem::MemReservation::kernel(&reg.ledger, 0));
        let mut g = KBox::try_init(
            try_init!(Self {
                ta_kick_ring: fw_ref.alloc_fw_obj_with_lower_wc_nosync(
                    ta_kick_bytes as usize, ta_kick_gva,
                )?,
                fs_kick_ring: fw_ref.alloc_fw_obj_with_lower_wc_nosync(
                    fs_kick_bytes as usize, fs_kick_gva,
                )?,
                descriptors: fw_ref.alloc_fw_obj_with_lower_wc_fw_cached_nosync(
                    desc_bytes as usize, desc_gva, !is_m5 || spec.render_pairs() > 1,
                )?,
                template: None,
                queues: fw_ref.alloc_render_queues_nosync()?,
                ta_support: fw_ref.alloc_fw_obj_wc_nosync(PAGE_SIZE, false)?,
                fs_support: fw_ref.alloc_fw_obj_wc_nosync(PAGE_SIZE, false)?,
                records: fw_ref.alloc_fw_obj_wc_nosync(
                    SKSM_RENDER_REC_SLOTS * SKSM_RENDER_REC_STRIDE, false,
                )?,
                pb_graph: Arc::new(
                    fw_ref.alloc_fw_obj_wc_nosync(pb_bytes, true)?, GFP_KERNEL,
                )?,
                metrics: fw_ref.alloc_fw_obj_with_lower_nosync(
                    metrics_bytes as usize, metrics_client_gva,
                )?,
                fl_ctrl: fw_ref.alloc_fw_obj_wc_nosync(PAGE_SIZE, false)?,
                fl_state: fw_ref.alloc_fw_obj_wc_nosync(PAGE_SIZE, false)?,
                bulk: None,
                tvb_growth: Arc::pin_init(new_mutex!(tvb::Growth::default()), GFP_KERNEL)?,
                fw: fw_self, _retained_charge: zero_charge, slot_id, is_m5,
                g17p_compact, is_v26b123, is_hal400, has_gtp, pb_initialized: false,
                mapped_vm_id: 0, mapped_asid: vm.asid(),
                stamp_base: 0, last_reset_gen: 0, needs_reconfig: false, ta_qid, fs_qid,
                pb_slot, pb_token, fl_slot, fl_gen: 1, fl_synced_rgen: 0, ta_kick_gva, fs_kick_gva, desc_gva,
                previous_queues: None, binding_start: 0, ta_qva: 0, fs_qva: 0,
                ctx: ContextBinding::new(ctx.clone()),
                pb_page_list_client: lay.range(RendObj::PbPageList).0, pb_layout,
                metrics_client_gva,
                pb_scratch_gva: lay.range(RendObj::PbScratch).0,
                pb_discard_gva: lay.range(RendObj::PbDiscard).0,
                tvb_gva: lay.range(RendObj::Tvb).0,
                tvb_blocks: lay.tvb_geometry().0,
                tvb_blk_bytes: lay.tvb_geometry().1,
                tvb_stride: lay.tvb_geometry().2,
                tvb_published: false, tvb_last_pub_ns: shim::coarse_now_ns(),
                mesh_storage: None, tvb_deferred: None,
                state_gva: lay.range(RendObj::State).0,
                target_rec_gva: lay.range(RendObj::TargetRec).0,
                target_bytes: lay.target_bytes(),
                tpc_gva: lay.range(RendObj::Tpc).0,
                targets: SksmTargets::new(*is_m5, *has_gtp, per_render_meta),
                bulk_scrub: BulkScrub::default(),
                rpool_bytes: lay.range(RendObj::Pool).1 as usize,
                plan_pool: None, plan_pool_used: false,
                plan_pool_last_pub_ns: 0,
                ta_item_prod: 0, fs_item_prod: 0,
                ta_rec_item_end <- pin_init::init_array_from_fn(|_| None),
                fs_rec_item_end <- pin_init::init_array_from_fn(|_| None),
                last_target_stamp: None,
                submitted: 0, tiling: TilingWaits::default(), wn_since: None, room_since: None,
                obj_pred, cluster_affinity: 0,
                m5_installed: false, m5_cfg_published: false, m5_install_end: None,
                consume_since: None,
                policy: *policy, owner_pid, started: 0, registered: None,
                registered_sleep_epoch,
                aux_fb_dirty <- pin_init::init_array_from_fn(|_| true),
                kill_cookie: 0, kill_acked: AtomicBool::new(false),
                kill_ack_rgen: AtomicU64::new(0),
                quarantine_rgen: 0, quarantined_undrained: false, pinned_vm: None,
                quarantine_claim: None, held_until_stop: false,
                _qids: RenderQids { fw: fw_qids, ta: *ta_qid, fs: *fs_qid },
            }? Error),
            GFP_KERNEL,
        )?;
        g._retained_charge = charge_retained(
            ddev,
            &[
                &g.ta_kick_ring, &g.fs_kick_ring, &g.descriptors, &g.queues,
                &g.ta_support, &g.fs_support, &g.records, &g.pb_graph, &g.metrics,
                &g.fl_ctrl, &g.fl_state,
            ],
            &[],
        );
        Ok(g)
    }
    #[inline(never)]
    #[allow(clippy::too_many_arguments)]
    fn attach_bulk_and_init(
        &mut self, ddev: &AuroraDrmDevice<kernel::drm::Registered>, fw: &Firmware, spec: &ChipSpec,
        policy: &SksmPolicy, owner_pid: u32, ctx: &Arc<SksmContext>, lay: &SksmRenderLayout,
        ta_mode_1: bool,
    ) -> Result {
        if !self.is_hal400 {
            let variant = if self.is_m5 {
                template::Variant::M5
            } else if self.is_v26b123 {
                template::Variant::V25g83 { ta_mode_1 }
            } else {
                template::Variant::G17p
            };
            self.template = Some(template::TemplateSlot::new_for_variant(variant)?);
        }
        self.bulk = Some(SksmRenderBulk::new(ddev, fw, lay)?);
        self.init_buffers(spec, policy, owner_pid, ctx);
        Ok(())
    }
    #[inline(never)]
    #[allow(clippy::too_many_arguments)]
    fn create(
        ddev: &AuroraDrmDevice<kernel::drm::Registered>, fw: Arc<Firmware>, slot_id: u32, vm: &Vm,
        spec: &ChipSpec, policy: &SksmPolicy, owner_pid: u32, ctx: &Arc<SksmContext>,
        render_stamp_slot: &Arc<StampSlot>,
    ) -> Result<KBox<Self>> {
        let is_m5 = spec.is_m5_family();
        let g17p_compact = spec.is_g17p_silicon();
        let is_hal400 = spec.is_hal400();
        let has_gtp = spec.has_sksm_gtp_slices();
        let (ta_qid, fs_qid) = fw.alloc_render_qid_pair()?;
        let pair_idx = crate::fw::sksm_render_pair_of(ta_qid);
        let pb_slot = 2 + pair_idx;
        let fl_slot = 129 + pair_idx;
        let (ram, clusters, cores) = ddev.registration_data_with(|reg| (
            reg.topo.total_system_ram, reg.topo.num_clusters_total, reg.topo.num_cores_total,
        ));
        let pb_layout = cmd::PbLayout::new_for(
            is_m5, ram, spec.wide_pb(clusters, cores),
        ).with_wide_render_pool(g17p_wide_render_pools(spec, clusters));
        let lay = SksmRenderLayout::new_for_compact_hal(
            pb_layout, g17p_compact, has_gtp, is_hal400, pair_idx,
        );
        let res = Self::alloc_graph_box(
            ddev, &fw, slot_id, vm, spec, policy, owner_pid, ctx, ta_qid, fs_qid, pb_slot,
            fl_slot, pb_layout, &lay,
        );
        let mut g = match res {
            Ok(g) => g,
            Err(e) => {
                fw.free_qid(ta_qid);
                fw.free_qid(fs_qid);
                return Err(e);
            }
        };
        g.attach_bulk_and_init(
            ddev, &fw, spec, policy, owner_pid, ctx, &lay, clusters >= 4 && cores > 32,
        )?;
        if let Err(e) = g.map_ranges(vm, true) { g.unbind_vm(vm); return Err(e); }
        g.mapped_vm_id = vm.id;
        // A failed mapping returns both QIDs without exposing this pair.
        ctx.note_qid(ta_qid);
        ctx.note_qid(fs_qid);
        let (tvb_blocks, tvb_blk_bytes, _) = g.layout().tvb_geometry();
        let tvb_pages_32k = (tvb_blocks * (tvb_blk_bytes / 0x8000)) as u32;
        fw.sksm_install_pb_desc(pb_slot, g.pb_page_list_client, tvb_pages_32k);
        if let Some(pool) = g.layout().pool() {
            pool.install(&fw, fl_slot, &g.fl_ctrl, &g.fl_state);
        }
        fw.sync_and_tlbi_fw();
        fw.register_slot(
            fs_qid, render_stamp_slot.clone(), (g.fs_support.cpu as usize) + SKSM_SUPPORT_STAMP_OFF,
            vm.asid(), ta_qid, Some(sksm_render_watch(&g)),
        );
        g.register_queues();
        g.last_reset_gen = fw.reset_generation();
        g.fl_synced_rgen = g.last_reset_gen;
        Ok(g)
    }
    fn append_ta_item(&mut self, item_va: u64) {
        let idx = (self.ta_item_prod % SKSM_ITEM_RING_ENTRIES) as usize;
        let off = 0xc000 + idx * 8;
        // SAFETY: `off + 8 <= 0x10000` inside `queues`.
        unsafe {
            core::ptr::write_volatile(self.queues.cpu.add(off).cast::<u64>(), item_va.to_le());
        }
        self.ta_item_prod = (self.ta_item_prod + 1) % SKSM_ITEM_RING_ENTRIES;
    }
    fn append_fs_item(&mut self, item_va: u64) {
        let idx = (self.fs_item_prod % SKSM_ITEM_RING_ENTRIES) as usize;
        let off = 0x10000 + idx * 8;
        // SAFETY: `off + 8 <= 0x14000` inside `queues`.
        unsafe {
            core::ptr::write_volatile(self.queues.cpu.add(off).cast::<u64>(), item_va.to_le());
        }
        self.fs_item_prod = (self.fs_item_prod + 1) % SKSM_ITEM_RING_ENTRIES;
    }
    /// Publish both fragment and tiling item-ring producer pointers after ordering all prior
    /// descriptor, record, kick-ring, work-node, and item-ring stores in the full-system domain.
    /// Callers follow with work-ring submission (or an explicit `dsb_st`) before ringing the
    /// mailbox doorbell.
    fn publish_item_prods(&self) {
        shim::dsb_st();
        let rel = cmd::sksm_pointer_prod_off(self.is_v26b123);
        // SAFETY: both pointer blocks lie within queues[0x9000..0x9100].
        unsafe {
            let fs = self.queues.cpu.add(0x9080 + rel).cast::<u32>();
            core::ptr::write_volatile(fs, self.fs_item_prod.to_le());
            let ta = self.queues.cpu.add(0x9000 + rel).cast::<u32>();
            core::ptr::write_volatile(ta, self.ta_item_prod.to_le());
        }
    }
    fn read_pair_done(&self) -> (u32, u32) {
        // SAFETY: `0x9000` and `0x9080` lie inside `queues`.
        unsafe {
            (
                u32::from_le(core::ptr::read_volatile(self.queues.cpu.add(0x9000).cast::<u32>())),
                u32::from_le(core::ptr::read_volatile(self.queues.cpu.add(0x9080).cast::<u32>())),
            )
        }
    }
    fn rec_consumed(&self, rec_slot: usize) -> bool {
        let (d_ta, d_fs) = self.read_pair_done();
        self.ta_rec_item_end[rec_slot]
            .is_none_or(|end| sksm_item_consumed(self.ta_item_prod, d_ta, end))
            && self.fs_rec_item_end[rec_slot]
                .is_none_or(|end| sksm_item_consumed(self.fs_item_prod, d_fs, end))
    }
    fn reset_for_pool(&mut self, fw: &Firmware) {
        self.unpublish_tvb();
        if let Some(old) = sksm_take_retired_previous_queues(
            self.queues_published(), &mut self.previous_queues,
        ) {
            self.retire_queues(old);
        }
        let grown = self.tvb_growth.lock().grown;
        self.note_heap(
            tvb::HeapEventKind::Close, shim::timer_ns(), self.tvb_blocks + grown, 0, true,
            self.heap_words(),
        );
        if self.is_m5 && self.tvb_growth.lock().grown != 0 {
            let primary = (0..self.tvb_blocks).map(|i| self.tvb_gva + i as u64 * self.tvb_stride);
            self.install_idle_heap(0, primary, 0);
        }
        self.tvb_deferred = None;
        let control_off: usize = if self.is_m5 { 0x300 } else { 0x20000 };
        // SAFETY: `pb_graph` covers `control_off + 0x80`.
        unsafe {
            let ctrl = core::slice::from_raw_parts_mut(self.pb_graph.cpu.add(control_off), 0x80);
            ctrl.fill(0);
            put_u32(ctrl, 0x00, self.tvb_blocks as u32);
            put_u32(ctrl, 0x04, self.tvb_blocks as u32);
            put_u32(ctrl, 0x60, 1);
            self.pb_graph.clean_range(control_off, 0x80);
        }
        self.pb_token = fw.next_pb_token();
        self.fl_gen = next_freelist_gen(self.fl_gen);
        self.plan_pool_used = false;
        self.ta_rec_item_end = [None; SKSM_RENDER_REC_SLOTS];
        self.fs_rec_item_end = [None; SKSM_RENDER_REC_SLOTS];
        self.last_target_stamp = None;
        self.m5_cfg_published = false;
        if self.m5_install_end.take().is_some_and(|(_, at, _)| at == fw.reset_generation()) {
            self.m5_installed = true;
        }
        self.pb_initialized = false;
        self.needs_reconfig = true;
        fw.clear_idle_fl_slot(self.slot_id);
    }
    fn grown_tvb_state_trylock(&self) -> Option<bool> {
        self.tvb_growth.try_lock().map(|tg| !tg.exts.is_empty() || tg.grown != 0)
    }
    fn shrink_grown_tvb_take(&mut self) -> Option<(usize, KVec<GrownObj>)> {
        if !self.is_drained() || !self.fw.is_healthy() || self.fw.stopped()
            || self.fw.is_classic_recovering()
        {
            return None;
        }
        {
            let tg = self.tvb_growth.lock();
            if tg.exts.is_empty() && tg.grown == 0 {
                return None;
            }
        }
        let mut block_gvas = [0u64; 48];
        if self.tvb_blocks == 0 || self.tvb_blocks > block_gvas.len() {
            return None;
        }
        let n = self.tvb_blocks;
        for (i, bva) in block_gvas.iter_mut().take(n).enumerate() {
            *bva = self.tvb_gva + (i as u64) * self.tvb_stride;
        }
        // Unpublish before locking `tvb_growth` for the PB reset so no firmware TVB-grow
        // worker can commit a concurrent extension.
        self.unpublish_tvb();
        let mut meta = TvbShrinkMeta {
            pb_layout: self.pb_layout,
            tvb_published: self.tvb_published,
            pb_initialized: self.pb_initialized,
            needs_reconfig: self.needs_reconfig,
            pb_token: self.pb_token,
        };
        let (freed_blocks, freed_exts) = {
            // Lock order matches `reply_tvb`: `tvb_growth` -> nonblocking kick gate.
            let mut tg = self.tvb_growth.lock();
            let _gate = self.fw.try_enter_kick_gate()?;
            let drained = self.is_drained() && self.fw.is_healthy() && !self.fw.stopped();
            // SAFETY: `pb_graph.cpu` covers `pb_graph.size` bytes (`>= pb_layout.bytes()`).
            let pb = unsafe {
                core::slice::from_raw_parts_mut(self.pb_graph.cpu, self.pb_graph.size)
            };
            let growth = &mut *tg;
            let (pages, freed_blocks, freed_exts) = apply_tvb_shrink(
                pb,
                &mut meta,
                &block_gvas[..n],
                drained,
                &mut growth.exts,
                &mut growth.grown,
                || self.fw.next_pb_token(),
            )?;
            self.clean_reset_heap();
            self.fw.sksm_install_pb_desc(self.pb_slot, self.pb_page_list_client, pages);
            (freed_blocks, freed_exts)
        };
        self.note_heap(
            tvb::HeapEventKind::Shrink, shim::timer_ns(), self.tvb_blocks + freed_blocks, 0, true,
            self.heap_words(),
        );
        self.tvb_published = meta.tvb_published;
        self.pb_initialized = meta.pb_initialized;
        self.needs_reconfig = meta.needs_reconfig;
        self.pb_token = meta.pb_token;
        self.tvb_deferred = None;
        self.tvb_last_pub_ns = 0;
        Some((freed_blocks, freed_exts))
    }
    pub(crate) fn leave_quarantine(mut g: KBox<Self>, fw: &Firmware, stopped: bool) {
        let slot_id = g.slot_id;
        match quarantine_exit(stopped, || g.items_consumed()) {
            QuarantineExit::Free => {
                fw.clear_idle_fl_slot(slot_id);
                fw.finish_slot(g.fs_qid);
                g.unbind_pinned_vm();
                drop(g);
                fw.return_sksm_render_graph(slot_id, None);
            }
            QuarantineExit::Keep => fw.quarantine_sksm_render_graph(slot_id, g),
            QuarantineExit::Recycle => {
                let published = g.owner_published();
                if published && g.plan_pool_used && !g.release_freelist_if_needed() {
                    if !g.held_until_stop {
                        g.held_until_stop = true;
                        fw.note_quarantine_held(true);
                    }
                    fw.quarantine_sksm_render_graph(slot_id, g);
                    return;
                }
                fw.finish_slot(g.fs_qid);
                g.reset_for_pool(fw);
                g.unbind_pinned_vm();
                g.last_target_stamp = None;
                g.kill_cookie = 0;
                g.quarantined_undrained = false;
                g.kill_acked.store(false, Ordering::Release);
                g.kill_ack_rgen.store(0, Ordering::Release);
                drop(g.quarantine_claim.take());
                let rebound =
                    sksm_quarantine_releases_bound_ctx(published, g.previous_queues.is_none());
                if rebound { drop(g.ctx.consumed()); }
                let qids = g.qids();
                fw.return_sksm_render_graph(slot_id, Some(g));
                if rebound {
                    for qid in qids { fw.release_killed_sched_page(qid); }
                }
            }
        }
    }
    fn item_cursors(&self) -> [(u32, u32, u32); 2] {
        self.queues.sync_for_cpu(0x9000, 0x100);
        // SAFETY: `0x9000..0x9100` lies inside `queues`.
        unsafe {
            let d_ta = u32::from_le(core::ptr::read_volatile(
                self.queues.cpu.add(0x9000).cast::<u32>(),
            ));
            let r_ta = u32::from_le(core::ptr::read_volatile(
                self.queues.cpu.add(0x9030).cast::<u32>(),
            ));
            let d_fs = u32::from_le(core::ptr::read_volatile(
                self.queues.cpu.add(0x9080).cast::<u32>(),
            ));
            let r_fs = u32::from_le(core::ptr::read_volatile(
                self.queues.cpu.add(0x90b0).cast::<u32>(),
            ));
            [(d_ta, r_ta, self.ta_item_prod), (d_fs, r_fs, self.fs_item_prod)]
        }
    }
    fn items_consumed(&self) -> bool {
        let [(d_ta, r_ta, p_ta), (d_fs, r_fs, p_fs)] = self.item_cursors();
        d_ta == p_ta && r_ta == p_ta && d_fs == p_fs && r_fs == p_fs
    }
    fn is_drained(&self) -> bool {
        if !self.owner_published() { return true; }
        if !self.items_consumed() { return false; }
        let Some(target) = self.last_target_stamp else { return true; };
        self.ta_support.sync_for_cpu(SKSM_SUPPORT_STAMP_OFF, 64);
        // SAFETY: `SKSM_SUPPORT_STAMP_OFF + 4 <= PAGE_SIZE`.
        unsafe {
            let ta_cur = u32::from_le(core::ptr::read_volatile(
                self.ta_support .cpu .add(SKSM_SUPPORT_STAMP_OFF) .cast::<u32>(),
            ));
            if !target_stamp_drained(ta_cur, Some(target), self.is_m5) { return false; }
            self.fs_support.sync_for_cpu(SKSM_SUPPORT_STAMP_OFF, 64);
            let fs_cur = u32::from_le(core::ptr::read_volatile(
                self.fs_support .cpu .add(SKSM_SUPPORT_STAMP_OFF) .cast::<u32>(),
            ));
            target_stamp_drained(fs_cur, Some(target), self.is_m5)
        }
    }
    fn freelist_counters_settled(&self) -> bool {
        sksm_freelist_counters_settled(
            self.is_hal400, self.is_m5 && !self.fw.spec().is_j813_forms(), &self.fl_ctrl,
            &self.fl_state,
        )
    }
    fn pool_settled(&self) -> bool {
        sksm_render_pool_settled(
            self.is_m5, self.plan_pool_used, self.fw.reset_generation(), self.fl_synced_rgen,
            || self.freelist_counters_settled(),
        )
    }
}

impl PooledGraph for SksmRenderGraph {
    fn warm(&self) -> bool { self.bulk.is_some() }
    fn named_asid(&self) -> u32 { self.mapped_asid }
    fn firmware_done(&self) -> bool { self.is_drained() }
    fn shrink(&mut self) { self.free_bulk(); }
    fn ready(&self) -> bool { self.bulk.is_some() && self.bulk_scrub.usable() }
    fn scrub_pending(&self) -> bool { self.bulk.is_some() && self.bulk_scrub.pending() }
}

impl Drop for SksmRenderGraph {
    fn drop(&mut self) {
        self.fw.clear_idle_fl_slot(self.slot_id);
        self.unpublish_tvb();
        self.fw.finish_slot(self.fs_qid);
        self.unbind_pinned_vm();
        self.fw.unregister_sksm_queue(self.ta_qid);
        self.fw.unregister_sksm_queue(self.fs_qid);
        if self.queues.cached_qrec() {
            self.queues.set_cached_return(self.fw.control_fence(), self.ctx.poisoned());
        }
        if let Some(old) = self.previous_queues.take() { self.retire_queues(old); }
        self.fw.unmap_lower_ranges(&self.lower_ranges());
    }
}

pub(crate) const M5_TVB_PROMOTE_THRESHOLD_PAGES: u32 =
    ((cmd::M5_TVB_BLOCKS * cmd::M5_PB_BLOCK_PAGES) * 3 / 4) as u32;
pub(crate) const M5_TVB_LARGE_RENDER_PIXELS: u64 = 1920 * 1080;
pub(crate) const fn m5_tvb_should_latch(peak_pages: u32, width_px: u32, height_px: u32) -> bool {
    peak_pages >= M5_TVB_PROMOTE_THRESHOLD_PAGES
        || (width_px as u64) * (height_px as u64) >= M5_TVB_LARGE_RENDER_PIXELS
}

pub(crate) fn m5_tvb_should_promote(
    want: bool, promoted: bool, submitted: u64, in_flight: usize, deferred: impl FnOnce() -> bool,
    drained: impl FnOnce() -> bool,
) -> bool { want && !promoted && submitted != 0 && in_flight == 0 && !deferred() && drained() }

impl KickOutputs {
    fn attach(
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
fn attach_out_syncs(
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

struct ComputeSibling {
    graph: KBox<SksmComputeGraph>,
    slot: Arc<StampSlot>,
    claim: Option<QuotaClaim>,
}

struct RenderSibling {
    graph: KBox<SksmRenderGraph>,
    slot: Arc<StampSlot>,
    claim: Option<QuotaClaim>,
    // Kept render stamps are local to this slot, including after a new
    // sibling acquires the same physical QID. Drop its history with it.
    retained: KVVec<Option<Retained>>,
    replay_seen: u64,
    drain_wait_since: u64,
}

struct G17pCompPoolClaim<'a>(&'a AtomicU32);

impl Drop for G17pCompPoolClaim<'_> {
    fn drop(&mut self) { self.0.fetch_sub(1, Ordering::AcqRel); }
}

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
        KVec::with_capacity(crate::fw::SKSM_COMP_GRAPH_SLOTS, GFP_KERNEL).unwrap_or_default();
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
                        if let Some(old) = sc.vacate_grown_pool() {
                            if let Err(err) = vacated.push_within_capacity((old, q.vm.clone())) {
                                let (old, vm) = err.0;
                                vm.unmap_internal_ranges(&[(old.obj.gva, old.obj.bytes)]);
                                drop(old);
                            }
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
        KVec::with_capacity(crate::fw::SKSM_RENDER_GRAPH_SLOTS, GFP_KERNEL).unwrap_or_default();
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
                        if let Some(old) = sr.vacate_plan_pool(require_idle) {
                            if let Err(err) = vacated.push_within_capacity((old, q.vm.clone())) {
                                let (old, vm) = err.0;
                                vm.unmap_internal_ranges(&[(old.obj.gva, old.obj.bytes)]);
                                drop(old);
                            }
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
fn vacate_one_sksm_pool(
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
                let has_backlog = g.kept_any() && (!sib.graph.is_m5 || !is_caller);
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
            let kept_any = g.kept_any();
            let sib = g.render_sibling.as_mut()?;
            let has_backlog = kept_any && (!sib.graph.is_m5 || !is_caller);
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
    /// Give up: the failure is not slot exhaustion.
    Fail,
    /// Park an idle queue of another client, then check out again.
    Park,
    /// Wait for the park turn or an idle queue, then check out again.
    Wait,
}

/// The next [`ParkStep`] once a checkout failed, with every slot taken (`full`) or not, and the
/// park turn held (`turn`) or not. With a slot free, one came free since the checkout looked (a
/// close, another park, a peer giving one back): check out again. Only `not_full` such failures
/// in a row while holding the turn, so that no other parking client took the slot, are not
/// slot exhaustion; without the turn they wait, and a full pool starts the count again.
pub(crate) fn park_retry_step(full: bool, turn: bool, not_full: &mut u32) -> ParkStep {
    if full {
        *not_full = 0;
        return if turn { ParkStep::Park } else { ParkStep::Wait };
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
    /// Its compute QID, with its compute graph if it has one.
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
/// back now: under the gates [`vacate_open_g17p_render_pools`] uses for a pool, on an open queue
/// with no submit claim and no backlog whose graph is drained and whose stamps all retired, with
/// no pending kill, channel ack, timestamp query or restart, and no sibling of that engine.
fn park_candidate(fw: &Firmware, q: &Queue, g: &QueueInner, park: Park) -> Option<u64> {
    if q.vm.is_faulted() { return None; }
    let (slot, pending_ts) = match park {
        Park::Render => (&q.render_stamp_slot, g.pending_render_ts),
        Park::Qid => (&q.stamp_slot, g.pending_comp_ts),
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
            if q.qid() == NO_QID || !g.sksm_siblings.is_empty() { return None; }
            match g.sksm_compute.as_deref() {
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
    let quarantined = match park {
        Park::Render => {
            if !g.sksm_render.as_deref_mut().is_some_and(|sr| sr.settle_for_park()) {
                return false;
            }
            let Some(sr) = g.sksm_render.take() else { return false; };
            g.last_fs_kick[0] = None;
            g.render_order[0] = 0;
            g.forget_live(0, q.spec.render_pairs());
            /* The queue's render graph quota entry goes back with the graph: a parked queue
             * claims one again at its next render, as at its first. */
            let mut claim = g.sksm_render_claim.take();
            let kept = Queue::release_sksm_render_of(
                &q.fw, &q.vm, sr, &q.render_stamp_slot, &mut claim, false,
            );
            drop(claim);
            kept
        }
        Park::Qid => {
            if !g.sksm_compute.as_deref_mut().is_none_or(|sc| sc.settle_for_park()) {
                return false;
            }
            let qid = q.qid.swap(NO_QID, Ordering::AcqRel);
            let kept = match g.sksm_compute.take() {
                Some(sc) => {
                    g.last_comp_kick[0] = None;
                    g.comp_order[0] = 0;
                    q.release_sksm_compute(sc, &q.stamp_slot, &mut None, false)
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
    fw.note_queue_parked(park == Park::Render);
    /* A quarantined graph keeps its slot (and its QID) until it leaves the quarantine: nothing
     * came free for the caller. */
    !quarantined
}

#[derive(Clone, Copy)]
pub(crate) struct SiblingOwner(*const Queue);

// SAFETY: dereferenced only under the list's lock; a queue's drop leaves the list under that lock
// before it frees anything.
unsafe impl Send for SiblingOwner {}
#[derive(Clone)]
struct Retained {
    stamp: u64,
    cmd: DecodedCmd,
    producers: [Option<Fence>; 2],
}

const RETAINED: [usize; 2] = [SKSM_COMP_WINDOW, render_depth(false, 1)];
const RETAINED_COMPUTE: usize = 0;
const RETAINED_RENDER: usize = 1;
const RETAINED_SIBLING: usize = RETAINED_RENDER + 1;
const _: () = assert!(RENDER_PAIRS_MAX == 2);

fn render_engine(pair: usize) -> usize {
    RETAINED_RENDER + pair
}

fn retained_index(engine: usize, stamp: u64) -> usize {
    let depth = match engine {
        RETAINED_COMPUTE => SKSM_COMP_WINDOW,
        RETAINED_SIBLING => render_depth(false, 2),
        _ => render_depth(false, 1),
    };
    stamp as usize % depth
}
#[derive(Clone, Copy, Default)]
pub(crate) struct ComputeVisibility {
    last_unflushed: Option<u64>,
}

impl ComputeVisibility {
    pub(crate) fn publish(&mut self, stamp: u64, visible: bool) {
        if !visible { self.last_unflushed = Some(stamp); }
    }
    pub(crate) fn pending(&self, slot: &StampSlot) -> Option<Fence> {
        let stamp = self.last_unflushed?;
        if stamp <= slot.retired_lockless() { return None; }
        slot.pending_fence(stamp)
    }
}

/// The compute a Classic queue published itself: its stamp slot holds that of every queue on the
/// pipe.
#[derive(Default)]
pub(crate) struct OwnCompute {
    newest: u64,
    timestamps: u64,
}

impl OwnCompute {
    /// Only a stamp that is not rolled back counts, as the next command takes that one again.
    pub(crate) fn publish(&mut self, stamp: u64, timestamps: bool) {
        self.newest = stamp;
        if timestamps { self.timestamps = stamp; }
    }
    pub(crate) fn pending(&self, slot: &StampSlot) -> Option<Fence> {
        slot.pending_fence(self.newest)
    }
    pub(crate) fn timestamps_writer(&self, slot: &StampSlot) -> Option<Fence> {
        slot.pending_fence(self.timestamps)
    }
    /// The user stamp value that completes the newest one.
    pub(crate) fn target(&self) -> u32 { (self.newest as u32).wrapping_mul(0x100) }
    /// What other queues wait for in firmware to have the newest one done. Waits for one ring
    /// merge to the latest ([`fw_wait_merge`]), so it tells of the timestamps that the host has
    /// yet to write for any queue on the ring.
    pub(crate) fn source(&self, slot: &StampSlot, qid: u32, vm: u32, gen: u64) -> FwSource {
        FwSource {
            qid, ts: u64::from(self.target()), render: false, vm, gen,
            has_host_ts: slot.host_timestamps_pending(),
        }
    }
}

struct QueueInner {
    cons_bytes: u32,
    own_compute: OwnCompute,
    sksm_compute: Option<KBox<SksmComputeGraph>>,
    sksm_siblings: KVec<ComputeSibling>,
    sibling_backoff_until: u64,
    /// After memory for a second render graph was refused.
    render_sibling_backoff_until: u64,
    comp_order: [u64; COMPUTE_CHANNELS_MAX],
    comp_visibility: [ComputeVisibility; COMPUTE_CHANNELS_MAX],
    comp_seq: u64,
    sksm_render: Option<KBox<SksmRenderGraph>>,
    render_sibling: Option<RenderSibling>,
    render_sibling_claimed: bool,
    render_order: [u64; RENDER_PAIRS_MAX],
    render_seq: u64,
    ring_renders: u64,
    renders_published: u64,
    render_log: RenderLog,
    ring_computes: u64,
    computes_published: u64,
    comp_log: ComputeLog,
    qid_claim: Option<QuotaClaim>,
    sksm_render_claim: Option<QuotaClaim>,
    /// When this queue last prepared compute (`[0]`) and render (`[1]`) work: an idle client's
    /// least recently used graph or QID is parked first ([`park_idle_queue`]).
    last_use_ns: [u64; 2],
    last_was_compute: bool,
    tier3_comp_fence: Option<Fence>,
    tier3_comp_qi: Option<usize>,
    tier3_render_fence: Option<Fence>,
    tier3_comp_ts_fence: Option<Fence>,
    tier3_render_ts_fence: Option<Fence>,
    last_comp_kick: [Option<(u32, u64)>; COMPUTE_CHANNELS_MAX],
    last_fs_kick: [Option<(u32, u64)>; RENDER_PAIRS_MAX],
    render_live: Option<KVVec<Option<LiveRender>>>,
    render_scratch_fp: Option<KBox<Footprint>>,
    render_scratch_fp_valid: bool,
    render_live_seq: u64,
    pending_render_ts: bool,
    pending_comp_ts: bool,
    foreign_ts_writers: ForeignTsWriters,
    kept_seq: u64,
    last_sksm_reset_gen: u64,
    classic_room_since: Option<u64>,
    classic_slot_since: Option<u64>,
    replay_seen: [u64; 2],
    drain_wait_since: [u64; 2],
    destroyed: bool,
    closed: Closed,
    cmds_scratch: KVVec<DecodedCmd>,
    retained: [KVVec<Option<Retained>>; 2],
    replay_members: KVec<SetMember>,
    mesh_ticket: [Option<(u32, Ticket)>; LANES],
    backlog: [Fifo<Deferred>; LANES],
    lane_seq: [u64; LANES],
    lane_done: [u64; LANES],
    /// The memory for the one part that `pop_backlog_head()` has taken out, away only while the
    /// part is in it. It is allocated with the queue, as the worker must not reclaim. Only the
    /// worker takes it, and `close_backlog()` once the worker has ended.
    head_box: Option<KBox<MaybeUninit<Deferred>>>,
    worker: Option<shim::Backlog>,
    want_tvb_promote: bool,
    ring_vmap_ptr: *mut u8,
    progress_vmap_ptr: *mut uapi::drm_aurora_queue_progress,
}

// SAFETY: pointers refer to pinned GEM shmem vmaps owned by `Queue` for its lifetime.
unsafe impl Send for QueueInner {}

impl QueueInner {
    fn kept_any(&self) -> bool { self.backlog.iter().any(|b| !b.is_empty()) }
    fn newest_seq(&self, lane: usize) -> Option<u64> {
        let held = self.backlog.get(lane).is_some_and(|b| !b.is_empty());
        held.then(|| self.lane_seq.get(lane).map_or(0, |s| s.saturating_sub(1)))
    }
    fn part_ended(&mut self, d: &Deferred) {
        if let Some(done) = self.lane_done.get_mut(d.lane) {
            *done = (*done).max(d.seq);
        }
    }
    fn took(&mut self, cmd: &DecodedCmd) {
        if cmd.pkt_type == uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER as u16 {
            self.ring_renders = cmd.rseq;
        } else if cmd.pkt_type == uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE as u16 {
            self.ring_computes = cmd.cseq;
        }
    }
    fn published_render(&mut self, cmd: &DecodedCmd, mark: RenderMark) {
        self.render_log.note(mark);
        self.renders_published = self.renders_published.max(cmd.rseq);
    }
    fn published_compute(&mut self, cmd: &DecodedCmd, mark: ComputeMark) {
        self.comp_log.note(mark);
        self.computes_published = self.computes_published.max(cmd.cseq);
    }
    fn advance_cons(&mut self, to: u32) {
        self.cons_bytes = to;
        if !self.progress_vmap_ptr.is_null() {
            core::sync::atomic::fence(Ordering::Release);
            // SAFETY: `progress_vmap_ptr` is pinned for the lifetime of `Queue`.
            unsafe { core::ptr::write_volatile(&raw mut (*self.progress_vmap_ptr).ring_cons, to) };
        }
    }
    // A fault can release the graphs while the queue and its worker
    // remain live. Disconnect the slot before handing it to teardown.
    fn take_render_sibling(&mut self) -> Option<RenderSibling> {
        let sibling = self.render_sibling.take()?;
        if !sibling.retained.is_empty() {
            sibling.slot.set_replay_worker(core::ptr::null_mut());
        }
        Some(sibling)
    }
    fn take_held(&mut self) -> Held {
        Held {
            sksm_comp: self.sksm_compute.take(),
            sksm_siblings: core::mem::take(&mut self.sksm_siblings),
            sksm_rend: self.sksm_render.take(), rend_sib: self.take_render_sibling(),
            qid_claim: self.qid_claim.take(), rend_claim: self.sksm_render_claim.take(),
        }
    }
    #[inline(never)]
    fn retain(
        &mut self, engine: usize, stamp: u64, cmd: &DecodedCmd, producers: [Option<Fence>; 2],
    ) {
        let store = if engine == RETAINED_SIBLING {
            self.render_sibling.as_mut().map(|s| &mut s.retained)
        } else {
            self.retained.get_mut(engine)
        };
        let Some(store) = store else { return; };
        if let Some(r) = store.get_mut(retained_index(engine, stamp)) {
            *r = Some(Retained {
                stamp,
                cmd: cmd.clone(),
                producers,
            });
        }
    }
    fn retained(&self, engine: usize, stamp: u64) -> Option<&Retained> {
        let store = if engine == RETAINED_SIBLING {
            &self.render_sibling.as_ref()?.retained
        } else {
            self.retained.get(engine)?
        };
        store.get(retained_index(engine, stamp))?.as_ref().filter(|r| r.stamp == stamp)
    }
    fn comp_graph(&mut self, ch: usize) -> Result<&mut SksmComputeGraph> {
        match ch {
            0 => self.sksm_compute.as_deref_mut().ok_or(ENODEV),
            _ => self.sksm_siblings.get_mut(ch - 1).map(|sib| &mut *sib.graph).ok_or(ENODEV),
        }
    }
    fn forget_live(&mut self, pair: usize, pairs: usize) {
        if let Some(live) = self.render_live.as_mut() { clear_live_render_pair(live, pair, pairs); }
    }
    fn render_graph(&mut self, pair: usize) -> Result<&mut SksmRenderGraph> {
        match pair {
            0 => self.sksm_render.as_deref_mut().ok_or(ENODEV),
            _ => self.render_sibling.as_mut().map(|sib| &mut *sib.graph).ok_or(ENODEV),
        }
    }
}

/// Commands a queue may keep pending in its deferred backlog when holding no extra fence
/// references (drm/asahi #3602 `queue::budget::COMMANDS`).
pub(crate) const BUDGET_COMMANDS: usize = 2048;
/// Units charged for one deferred command's own state (`queue::budget::COMMAND_UNITS`).
pub(crate) const BUDGET_COMMAND_UNITS: usize = 128;
/// Total per-queue deferred backlog budget in units (`2048 * 128`).
pub(crate) const BUDGET_UNITS: usize = BUDGET_COMMANDS * BUDGET_COMMAND_UNITS;

/// Per-queue pending command and fence reference budget (drm/asahi #3602 `g17::queue::budget`).
/// Bounds how much deferred work a client can accumulate behind a stalled job or foreign fence.
/// Submissions sleep interruptibly while the queue holds its full budget, without holding any
/// queue, VM, or device lock, and wake as soon as deferred entries drop or the queue closes.
#[pin_data]
pub(crate) struct QueueBudget {
    used: AtomicUsize,
    limit: usize,
    closed: AtomicBool,
    #[pin]
    wait: Mutex<()>,
    #[pin]
    freed: CondVar,
}

impl QueueBudget {
    pub(crate) fn new() -> Result<Arc<Self>> {
        Self::with_limit(BUDGET_UNITS)
    }

    pub(crate) fn with_limit(limit: usize) -> Result<Arc<Self>> {
        Arc::pin_init(
            pin_init!(Self {
                used: AtomicUsize::new(0),
                limit,
                closed: AtomicBool::new(false),
                wait <- new_mutex!((), "aurora::QueueBudget::wait"),
                freed <- new_condvar!("aurora::QueueBudget::freed"),
            }),
            GFP_KERNEL,
        )
    }

    /// True while the queue has reached its pending budget and has not been closed/destroyed.
    pub(crate) fn full(&self) -> bool {
        !self.closed.load(Ordering::Acquire) && self.used.load(Ordering::Acquire) >= self.limit
    }

    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn used(&self) -> usize {
        self.used.load(Ordering::Acquire)
    }

    /// Charge `units` until the returned RAII guard drops. Never refused so a submission admitted
    /// below the limit completes whole.
    pub(crate) fn charge(self: &Arc<Self>, units: usize) -> BudgetCharge {
        if units > 0 {
            self.used.fetch_add(units, Ordering::AcqRel);
        }
        BudgetCharge {
            budget: self.clone(),
            units,
        }
    }

    /// Mark the queue closed/destroyed and wake any submitters sleeping on the budget so they
    /// observe the terminal queue error and attach error fences to their outputs.
    pub(crate) fn close(&self) {
        let _guard = self.wait.lock();
        self.closed.store(true, Ordering::Release);
        self.freed.notify_all();
    }

    /// Sleep interruptibly until the queue has room, closes, or `can_wait()` becomes false
    /// (e.g. firmware crash or VM fault). Must be called without holding `Queue::inner`,
    /// `Queue::pending_kick`, VM, or device locks.
    pub(crate) fn wait_for_room_while(&self, mut can_wait: impl FnMut() -> bool) -> Result {
        let mut guard = self.wait.lock();
        while self.full() && can_wait() {
            match self.freed.wait_interruptible_timeout(
                &mut guard,
                kernel::time::msecs_to_jiffies(25),
            ) {
                CondVarTimeoutResult::Signal { .. } => return Err(ERESTARTSYS),
                CondVarTimeoutResult::Woken { .. } | CondVarTimeoutResult::Timeout => {}
            }
        }
        Ok(())
    }

    /// Sleep interruptibly until the queue has room or closes.
    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn wait_for_room(&self) -> Result {
        self.wait_for_room_while(|| true)
    }
}

/// Charge for a single retained deferred backlog entry: at least one command's worth of budget so
/// empty or padding-only KICKs cannot accumulate unbounded FIFO entries behind a foreign fence.
pub(crate) const fn deferred_budget_units(cmds: usize, waits: usize, inputs: usize) -> usize {
    let raw = cmds
        .saturating_mul(BUDGET_COMMAND_UNITS)
        .saturating_add(waits)
        .saturating_add(inputs);
    if raw < BUDGET_COMMAND_UNITS {
        BUDGET_COMMAND_UNITS
    } else {
        raw
    }
}

/// Units of a [`QueueBudget`] held by a deferred backlog entry until it drains or is cancelled.
pub(crate) struct BudgetCharge {
    budget: Arc<QueueBudget>,
    units: usize,
}

impl Drop for BudgetCharge {
    fn drop(&mut self) {
        if self.units == 0 {
            return;
        }
        let budget = &self.budget;
        let before = budget.used.fetch_sub(self.units, Ordering::AcqRel);
        /* Only dropping below the limit can admit a waiter; taking `wait` orders notify_all()
         * after any concurrent waiter's `full()` check. */
        if before >= budget.limit && before.saturating_sub(self.units) < budget.limit {
            let _guard = budget.wait.lock();
            budget.freed.notify_all();
        }
    }
}

struct Tier3QueueLease(Arc<Firmware>);

impl Tier3QueueLease {
    fn acquire(fw: Arc<Firmware>) -> Result<Self> {
        fw.try_take_tier3_queue()?;
        Ok(Self(fw))
    }
}

impl Drop for Tier3QueueLease {
    fn drop(&mut self) {
        self.0.release_tier3_queue();
    }
}

#[pin_data(PinnedDrop)]
pub(crate) struct Queue {
    pub(crate) id: u32,
    /// The compute QID this queue holds, [`NO_QID`] while it holds none: Tier 3 queues share
    /// the firmware's fixed rings and never allocate a hardware QID; a G17P queue opened when
    /// every QID was taken gets one at its first compute, and an idle queue's goes back when
    /// another client needs one ([`park_idle_queue`]).
    qid: AtomicU32,
    event_id: u32,
    pub(crate) usc_exec_base: u64,
    pub(crate) compute_timeout_ms: u32,
    render_scs: [u16; 2],
    usage: Arc<EngineTime>,
    mem: Arc<gem::FileMem>,
    policy: SksmPolicy,
    owner_pid: u32,
    sksm_ctx: Option<Arc<SksmContext>>,
    pub(crate) ring_bytes: u32,
    pub(crate) ring_mmap_offset: u64,
    pub(crate) progress_mmap_offset: u64,
    pub(crate) vm: Arc<Vm>,
    spec: &'static ChipSpec,
    num_clusters: u32,
    num_cores: u32,
    render_pairs: usize,
    compute_policy: Option<M5Policy>,
    fw: Arc<Firmware>,
    _tier3_lease: Option<Tier3QueueLease>,
    dev: ARef<AuroraDrmDevice>,
    ring_bo: ARef<AuroraBo>,
    progress_bo: ARef<AuroraBo>,
    owner_file: *mut bindings::drm_file,
    quota: Arc<FileQuota>,
    _ring_vmap: kernel::drm::gem::shmem::VMapOwned<gem::AuroraGemData, 0>,
    _progress_vmap: kernel::drm::gem::shmem::VMapOwned<gem::AuroraGemData, PAGE_SIZE>,
    progress_timeline: shim::ProgressTimeline,
    /// On Classic, the slot of the compute pipe (`ClassicCompute::lease`).
    pub(crate) stamp_slot: Arc<StampSlot>,
    pub(crate) render_stamp_slot: Arc<StampSlot>,
    classic_compute: Option<ClassicCompute>,
    failed: Fence,
    #[pin]
    pending_kick: Mutex<KickState>,
    /// Bounds pending deferred commands and fence references queued behind stalled work.
    budget: Arc<QueueBudget>,
    out_fence: core::sync::atomic::AtomicPtr<core::ffi::c_void>,
    /// Submits of compute work between their checkout and their kick: keeps the compute pool
    /// vacate passes and [`park_idle_queue`] (`Park::Qid`) away from this queue's compute graph
    /// and QID.
    g17p_comp_pool_claimed: AtomicU32,
    /// As `g17p_comp_pool_claimed`, for render work and this queue's render graph and pool,
    /// so a client submitting only compute can still give back an idle render graph, and the
    /// other way round.
    g17p_render_claimed: AtomicU32,
    tvb_idle_work: AtomicU64,
    tvb_idle_armed: AtomicBool,
    tvb_pressure_shrink: AtomicBool,
    has_sibling_stamps: AtomicBool,
    #[pin]
    inner: Mutex<QueueInner>,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
#[repr(u8)]
pub(crate) enum KeepReason {
    Waits = 0,
    Inputs = 1,
    BehindEngine = 2,
    Window = 3,
    Pool = 4,
    TsBarrier = 5,
    Build = 6,
    FwSettle = 7,
    Barrier = 8,
    Room = 9,
    ClassicSlot = 10,
    Replay = 11,
}

pub(crate) const LANES: usize = 2;
pub(crate) const LANE_RENDER: usize = 0;
pub(crate) const LANE_COMPUTE: usize = 1;
#[derive(Clone, Copy, Debug)]
pub(crate) enum After {
    Part(usize),
    Seq(u64),
}

/// What the parts of one kept kick share.
#[pin_data]
pub(crate) struct KickParts {
    left: core::sync::atomic::AtomicU32,
    error: core::sync::atomic::AtomicI32,
    #[pin]
    waits: Mutex<KickWaits>,
    /// The budget units of `waits`, which live as long as the last part.
    _charge: BudgetCharge,
}

/// The fences every part of one kick waits for. One list for all parts: a kick can have thousands
/// of both, so a copy per part would be their product.
struct KickWaits {
    waits: KVec<Fence>,
    inputs: KVec<Fence>,
    failed: bool,
}

impl KickParts {
    pub(crate) fn new(
        parts: usize, waits: KVec<Fence>, inputs: KVec<Fence>, budget: &Arc<QueueBudget>,
    ) -> Result<Arc<Self>> {
        let charge = budget.charge(waits.len() + inputs.len());
        Arc::pin_init(
            pin_init!(Self {
                left: core::sync::atomic::AtomicU32::new(parts as u32),
                error: core::sync::atomic::AtomicI32::new(0),
                waits <- new_mutex!(KickWaits { waits, inputs, failed: false }),
                _charge: charge,
            }),
            GFP_KERNEL,
        )
    }

    /// The next host wait of the kick. A wait that is over is dropped for all parts, its error
    /// kept for the parts that ask later.
    pub(crate) fn next_wait(&self, failed: &mut bool) -> Option<Fence> {
        let mut shared = self.waits.lock();
        let KickWaits { waits, failed: any, .. } = &mut *shared;
        let next = next_wait(&mut None, waits, any);
        *failed |= *any;
        next
    }

    /// Gives a part that is about to run its own list of the inputs still pending. It may hand
    /// them to the firmware or turn them into host waits, which differs from part to part.
    ///
    /// Runs on the backlog worker, so it must not reclaim. Without memory for a copy, it returns
    /// one pending input to wait for on the host instead of copying the list.
    pub(crate) fn copy_inputs(&self, into: &mut KVec<Fence>, failed: &mut bool) -> Option<Fence> {
        let mut shared = self.waits.lock();
        let KickWaits { inputs, failed: any, .. } = &mut *shared;
        drop_signalled(inputs, any);
        *failed |= *any;
        if inputs.is_empty() { return None; }
        if into.reserve(inputs.len(), GFP_NOWAIT).is_err() {
            return inputs.last().cloned();
        }
        for f in inputs.iter() { let _ = into.push_within_capacity(f.clone()); }
        None
    }
}

pub(crate) struct PlannedPart {
    pub(crate) lane: usize,
    pub(crate) cmds: KVVec<DecodedCmd>,
    gate: Option<Fence>,
    pub(crate) after: Option<After>,
    why: (KeepReason, usize),
}

/// Whether a KICK has to wait for a fence, so that all of it goes to the backlog.
fn waits_first(waits: &[Fence], inputs: &[Fence]) -> bool {
    !waits.is_empty() || !inputs.is_empty()
}

pub(crate) struct KeepPlan {
    pub(crate) parts: KVVec<PlannedPart>,
    pub(crate) classic_cmds: Option<KVVec<DecodedCmd>>,
    open: [Option<usize>; LANES],
    newest: [Option<usize>; LANES],
    pub(crate) held: [bool; LANES],
    kept: usize,
    /// Memory for the fences of the commands this kick publishes.
    pub(crate) fences: KVVec<StampMemory>,
}

impl KeepPlan {
    pub(crate) fn new(held: [bool; LANES]) -> Self {
        Self {
            parts: KVVec::new(), classic_cmds: None, open: [None; LANES],
            newest: [None; LANES], held, kept: 0, fences: KVVec::new(),
        }
    }
    // Commands are published under the queue mutex, where reclaim could wait for an earlier
    // fence of the same queue. Allocate during the unlocked scan, while a refusal still leaves
    // the kick untouched. The fences are made later, in the order of publication. A queue has
    // no more commands in flight than its stamp slots hold, so do not allocate for more.
    #[inline(never)]
    pub(crate) fn reserve_fences(&mut self, count: usize) -> Result {
        let count = count.min((COMPUTE_CHANNELS_MAX + RENDER_PAIRS_MAX) * fence::STAMP_RING_SIZE);
        self.fences.reserve(count, GFP_KERNEL)?;
        for _ in 0..count {
            self.fences.push(StampMemory::new(GFP_KERNEL)?, GFP_KERNEL)?;
        }
        Ok(())
    }
    // Both Classic engines share a single part. Reserve large kicks during the unlocked
    // scan, before either a whole kick or a blocked suffix can be retained.
    pub(crate) fn reserve_classic(&mut self, count: usize) -> Result {
        let per_page = kernel::page::PAGE_SIZE / core::mem::size_of::<DecodedCmd>();
        if count > KICK_BATCH.min(per_page) {
            self.parts.reserve(1, GFP_KERNEL)?;
            self.classic_cmds = Some(KVVec::with_capacity(count, GFP_KERNEL)?);
        }
        Ok(())
    }
    fn is_empty(&self) -> bool { self.parts.is_empty() }
    pub(crate) fn ensure_part(&mut self, why: (KeepReason, usize)) -> Result {
        if self.is_empty() {
            self.parts.push(
                PlannedPart { lane: LANE_RENDER, cmds: KVVec::new(), gate: None, after: None, why },
                GFP_KERNEL,
            )?;
        }
        Ok(())
    }
    #[inline(never)]
    pub(crate) fn keep(
        &mut self, lane: usize, cmd: &DecodedCmd, gate: Option<Fence>, why: (KeepReason, usize),
        after: Option<After>,
    ) -> Result {
        // `prepare_kick_unlocked` refused larger kicks, but userspace can rewrite the ring since.
        if self.kept >= BUDGET_COMMANDS { return Err(EINVAL); }
        self.kept += 1;
        let open = self.open.get(lane).copied().flatten().filter(|_| after.is_none());
        let i = match open {
            Some(i) => i,
            None => {
                let cmds = self.classic_cmds.as_mut().map(core::mem::take).unwrap_or_default();
                let part = PlannedPart { lane, cmds, gate, after, why };
                if self.classic_cmds.is_some() {
                    self.parts.push_within_capacity(part).map_err(|_| EINVAL)?;
                } else {
                    self.parts.push(part, GFP_KERNEL)?;
                }
                let i = self.parts.len() - 1;
                if let (Some(o), Some(n)) = (self.open.get_mut(lane), self.newest.get_mut(lane)) {
                    *o = Some(i);
                    *n = Some(i);
                }
                i
            }
        };
        let cmds = &mut self.parts.get_mut(i).ok_or(EINVAL)?.cmds;
        if self.classic_cmds.is_some() {
            // Userspace can rewrite the ring between scans. Never outgrow the reservation.
            if cmds.len() == cmds.capacity() { return Err(EINVAL); }
            DecodedCmd::push_into_capacity(cmds, cmd)?;
        } else {
            // Split lanes have data-dependent part sizes. The queue mutex can sleep and
            // callers flush pending doorbells before planning.
            DecodedCmd::push_growing(cmds, cmd)?;
        }
        if let Some(h) = self.held.get_mut(lane) {
            *h = true;
        }
        Ok(())
    }
    pub(crate) fn after_other(&mut self, lane: usize, backlog_seq: Option<u64>) -> Option<After> {
        let o = LANES - 1 - lane;
        if let Some(i) = self.newest.get(o).copied().flatten() {
            if let Some(open) = self.open.get_mut(o) {
                *open = None;
            }
            return Some(After::Part(i));
        }
        backlog_seq.map(After::Seq)
    }
}

struct Deferred {
    waits: KVec<Fence>,
    inputs: KVec<Fence>,
    gate: Option<Fence>,
    gate_fails: bool,
    failed: bool,
    no_query_access: bool,
    cmds: KVVec<DecodedCmd>,
    next: usize,
    out: Option<Fence>,
    replay: KVec<Replayed>,
    parked_at: u64,
    lane: usize,
    seq: u64,
    after: Option<(usize, u64)>,
    nowait_retries: u8,
    ts_writes: KVec<(u32, KBox<TsDropNode>)>,
    parts: Option<Arc<KickParts>>,
    /// The waits and inputs in `parts` still apply to this part.
    shared_waits: bool,
    /// Per-queue pending command/fence budget units released when this deferred entry drops.
    _charge: BudgetCharge,
}

// Each restart set is FIFO within one physical pair. Restore logical
// render order across pairs before publishing either set. Move parked
// fences and producer references with the command, leaving an already
// consumed prefix alone. No allocations under the queue lock.
#[inline(never)]
fn swap_replay_elem<T>(a: &mut T, b: &mut T) {
    core::mem::swap(a, b);
}

#[inline(never)]
fn shift_replay_left_one<T>(slice: &mut [T]) {
    for i in 1..slice.len() {
        let (left, right) = slice.split_at_mut(i);
        swap_replay_elem(&mut left[i - 1], &mut right[0]);
    }
}

fn merge_render_replays<C, R>(
    front: &mut [C], saved: &mut [R], tail: &mut [C], pending: &mut [R],
    order: impl Fn(&C) -> u64,
) {
    // Insert one front item at a time into the sorted tail. The smallest
    // item replaces it. Both runs are bounded by the per-pair ring depth.
    for (cmd, state) in front.iter_mut().zip(saved.iter_mut()) {
        let n = tail.partition_point(|c| order(c) < order(cmd));
        if n == 0 { continue; }
        swap_replay_elem(cmd, &mut tail[0]);
        swap_replay_elem(state, &mut pending[0]);
        shift_replay_left_one(&mut tail[..n]);
        shift_replay_left_one(&mut pending[..n]);
    }
}

fn order_render_replays(backlog: &mut Fifo<Deferred>) {
    // A second reset may leave several short, partly consumed batches.
    // Finish each prefix against every remaining run. Comparing neighbours
    // alone cannot move enough entries through a shorter intervening run.
    let pending = &mut backlog.slots[backlog.head..];
    let count = pending.iter().take_while(|d| d.as_ref()
        .is_some_and(|d| !d.failed && d.next < d.replay.len())).count();
    let mut runs = &mut pending[..count];
    while let Some((current, rest)) = runs.split_first_mut() {
        let Some(front) = current.as_mut() else { break; };
        for tail in rest.iter_mut().flatten() {
            merge_render_replays(
                &mut front.cmds[front.next..], &mut front.replay[front.next..],
                &mut tail.cmds[tail.next..], &mut tail.replay[tail.next..], |c| c.rseq,
            );
        }
        runs = rest;
    }
}

struct Replayed {
    // A recycled sibling has a different stamp and fence namespace.
    sibling: Option<Arc<StampSlot>>,
    parked: Parked,
    producers: [Option<Fence>; 2],
}

pub(crate) struct RestartList {
    buf: [u8; 384],
    len: usize,
}

impl RestartList {
    pub(crate) const fn new() -> Self {
        Self { buf: [0; 384], len: 0 }
    }
    pub(crate) fn push(&mut self, m: &SetMember, retained: bool) {
        let g = m.group;
        let what = if m.released { 'x' } else if !g.innocent {
            'F'
        } else if g.ran { 'R' } else if g.lost { 'L' } else if g.abandoned { 'D' } else { 'W' };
        let star = if g.exhausted { "*" } else { "" };
        let q = if retained { "" } else { "?" };
        let _ =
            core::fmt::Write::write_fmt(self, format_args!(" {}:{}{}{}", m.stamp, what, star, q));
    }
    pub(crate) fn as_str(&self) -> &str {
        self.buf.get(..self.len).and_then(|b| core::str::from_utf8(b).ok()).unwrap_or("")
    }
}

impl core::fmt::Write for RestartList {
    fn write_str(&mut self, s: &str) -> core::fmt::Result {
        const MORE: &[u8] = b" ...";
        let room = self.buf.len() - MORE.len();
        if self.len > room { return Err(core::fmt::Error); }
        let take = s.len().min(room - self.len);
        let (Some(dst), Some(src)) = (
            self.buf.get_mut(self.len..self.len + take), s.as_bytes().get(..take),
        ) else { return Err(core::fmt::Error); };
        dst.copy_from_slice(src);
        self.len += take;
        if take < s.len() {
            if let Some(dst) = self.buf.get_mut(self.len..self.len + MORE.len()) {
                dst.copy_from_slice(MORE);
                self.len += MORE.len();
            }
            return Err(core::fmt::Error);
        }
        Ok(())
    }
}

impl Deferred {
    fn copy_batch(&self, cmds: &mut KVVec<DecodedCmd>) -> Result<bool> {
        for cmd in self.cmds.iter().skip(self.next).take(KICK_BATCH) {
            DecodedCmd::push_into_capacity(cmds, cmd)?;
        }
        Ok(self.next + cmds.len() == self.cmds.len())
    }

    fn pending_wait(&mut self) -> Option<Fence> {
        let own = next_wait_gated(&mut self.gate, self.gate_fails, &mut self.waits, &mut self.failed);
        if own.is_some() || !self.shared_waits { return own; }
        self.parts.as_ref()?.next_wait(&mut self.failed)
    }

    /// Call once `pending_wait` has nothing left. Returns a host wait if the shared inputs
    /// could not be copied without reclaim.
    fn take_shared_inputs(&mut self) -> Option<Fence> {
        if !self.shared_waits { return None; }
        if let Some(wait) =
            self.parts.as_ref().and_then(|p| p.copy_inputs(&mut self.inputs, &mut self.failed))
        {
            return Some(wait);
        }
        self.shared_waits = false;
        None
    }
}

#[cfg(CONFIG_KUNIT = "y")]
#[inline(never)]
pub(crate) fn drain_classic_for_test(part: PlannedPart) -> Result<(usize, usize)> {
    let mut backlog = Fifo::with_capacity(1)?;
    let mut batch = KVVec::with_capacity(KICK_BATCH, GFP_KERNEL)?;
    let budget = QueueBudget::new()?;
    let units = deferred_budget_units(part.cmds.len(), 0, 0);
    let d = Deferred {
        waits: KVec::new(), inputs: KVec::new(), gate: part.gate, gate_fails: false, failed: false,
        no_query_access: false, cmds: part.cmds, next: 0, out: None, replay: KVec::new(),
        parked_at: 0, lane: part.lane, seq: 0, after: None, nowait_retries: 0,
        ts_writes: KVec::new(), parts: None, shared_waits: false, _charge: budget.charge(units),
    };
    backlog.push_back(d).map_err(|_| EINVAL)?;
    let mut head = backlog.pop_front().ok_or(EINVAL)?;
    let mut first = 0;
    loop {
        batch.clear();
        let drained = head.copy_batch(&mut batch)?;
        if batch.is_empty() { return Err(EINVAL); }
        if head.next == 0 { first = batch.len(); }
        for cmd in batch.iter() {
            let src = head.cmds.get(head.next).ok_or(EINVAL)?;
            if (cmd.end_cons, cmd.rseq, cmd.cseq) != (src.end_cons, src.rseq, src.cseq) {
                return Err(EINVAL);
            }
            head.next += 1;
        }
        if drained { break; }
    }
    let total = head.next;
    drop(head);
    if budget.used() != 0 { return Err(EINVAL); }
    Ok((first, total))
}

/// A kept part of a kick with several, as the backlog worker sees it.
#[cfg(CONFIG_KUNIT = "y")]
pub(crate) struct PartForTest(Deferred);

#[cfg(CONFIG_KUNIT = "y")]
impl PartForTest {
    pub(crate) fn new(parts: &Arc<KickParts>, budget: &Arc<QueueBudget>) -> Self {
        Self(Deferred {
            waits: KVec::new(), inputs: KVec::new(), gate: None, gate_fails: false, failed: false,
            no_query_access: false, cmds: KVVec::new(), next: 0, out: None, replay: KVec::new(),
            parked_at: 0, lane: 0, seq: 0, after: None, nowait_retries: 0, ts_writes: KVec::new(),
            parts: Some(parts.clone()), shared_waits: true, _charge: budget.charge(0),
        })
    }
    pub(crate) fn wait(&mut self) -> Option<Fence> { self.0.pending_wait() }
    pub(crate) fn failed(&self) -> bool { self.0.failed }
    /// Takes the shared inputs and returns how many the part holds.
    pub(crate) fn take_inputs(&mut self) -> Result<usize> {
        if self.0.take_shared_inputs().is_some() { return Err(ENOMEM); }
        Ok(self.0.inputs.len())
    }
}

pub(crate) const RENDER_LOG: usize = 128;
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) struct RenderMark {
    pub(crate) seq: u64,
    pub(crate) kick: u64,
    pub(crate) stamp: u64,
    pub(crate) pair: u8,
    pub(crate) initbm: bool,
}

impl RenderMark {
    pub(crate) const fn classic_target(self) -> u32 { (self.kick as u32).wrapping_mul(0x100) }
    const EMPTY: Self = Self { seq: 0, kick: 0, stamp: 0, pair: 0, initbm: false };
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum Through {
    Nothing,
    At(RenderMark),
    Newest,
}

pub(crate) struct RenderLog {
    marks: KVec<RenderMark>,
    newest: u64,
}

impl RenderLog {
    pub(crate) fn new() -> Result<Self> {
        let mut marks = KVec::with_capacity(RENDER_LOG, GFP_KERNEL)?;
        for _ in 0..RENDER_LOG {
            marks.push_within_capacity(RenderMark::EMPTY).map_err(|_| ENOMEM)?;
        }
        Ok(Self { marks, newest: 0 })
    }
    pub(crate) fn note(&mut self, m: RenderMark) {
        if m.seq == 0 { return; }
        let i = (m.seq % RENDER_LOG as u64) as usize;
        if let Some(e) = self.marks.get_mut(i).filter(|e| e.seq <= m.seq) {
            *e = m;
        }
        self.newest = self.newest.max(m.seq);
    }
    pub(crate) fn render_wait(
        &self, target: u64, pair: usize, last: Option<(u32, u64)>, overlap: Option<(u32, u64)>,
    ) -> Option<(u32, u64)> {
        if overlap.is_some() && overlap == last { return last; }
        overlap.max(fs_kick_through(last, self.through(target, pair)))
    }
    pub(crate) fn clear_pair(&mut self, pair: usize) {
        for m in self.marks.iter_mut() {
            if m.seq != 0 && usize::from(m.pair) == pair {
                *m = RenderMark::EMPTY;
            }
        }
    }
    pub(crate) fn through(&self, target: u64, pair: usize) -> Through {
        let floor = self.newest.saturating_sub(RENDER_LOG as u64);
        let at = self.marks
            .iter().filter(|m| m.seq > floor && m.seq <= target && usize::from(m.pair) == pair)
            .max_by_key(|m| m.seq);
        match at {
            Some(m) => Through::At(*m),
            None if self.newest > RENDER_LOG as u64 => Through::Newest,
            None => Through::Nothing,
        }
    }
}

pub(crate) fn fs_kick_through(last: Option<(u32, u64)>, through: Through) -> Option<(u32, u64)> {
    match through {
        Through::Nothing => None,
        Through::At(m) => last.map(|(qid, ts)| (qid, ts.min(m.kick))),
        Through::Newest => last,
    }
}

pub(crate) fn render_compute_hold(
    cmd: &DecodedCmd, published: u64, replay_from: Option<u64>,
) -> Option<KeepReason> {
    let (ta, frag) = ring::render_compute_targets(cmd);
    let target = ta.max(frag)?;
    if target > published {
        Some(KeepReason::Barrier)
    } else if replay_from.is_some_and(|first| target >= first) {
        Some(KeepReason::Replay)
    } else { None }
}

pub(crate) const COMPUTE_LOG: usize = 128;
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) struct ComputeMark {
    pub(crate) seq: u64,
    pub(crate) kick: u64,
    pub(crate) stamp: u64,
    pub(crate) ch: u8,
}

impl ComputeMark {
    pub(crate) const fn classic_target(self) -> u32 { (self.kick as u32).wrapping_mul(0x100) }
    const EMPTY: Self = Self { seq: 0, kick: 0, stamp: 0, ch: 0 };
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum CompThrough {
    Nothing,
    At(ComputeMark),
    Newest,
}

pub(crate) struct ComputeLog {
    marks: KVec<ComputeMark>,
    newest: u64,
}

impl ComputeLog {
    pub(crate) fn new() -> Result<Self> {
        let mut marks = KVec::with_capacity(COMPUTE_LOG, GFP_KERNEL)?;
        for _ in 0..COMPUTE_LOG {
            marks.push_within_capacity(ComputeMark::EMPTY).map_err(|_| ENOMEM)?;
        }
        Ok(Self { marks, newest: 0 })
    }
    pub(crate) fn note(&mut self, m: ComputeMark) {
        if m.seq == 0 { return; }
        let i = (m.seq % COMPUTE_LOG as u64) as usize;
        if let Some(e) = self.marks.get_mut(i).filter(|e| e.seq <= m.seq) {
            *e = m;
        }
        self.newest = self.newest.max(m.seq);
    }
    pub(crate) fn compute_prior(&self, seq: u64, back: u64, ch: usize) -> CompThrough {
        if back == 1 { return CompThrough::Newest; }
        match ring::compute_target(back, seq.saturating_sub(1)) {
            Some(target) => self.through(target, ch),
            None => CompThrough::Nothing,
        }
    }
    pub(crate) fn through(&self, target: u64, ch: usize) -> CompThrough {
        let floor = self.newest.saturating_sub(COMPUTE_LOG as u64);
        let at = self.marks
            .iter().filter(|m| m.seq > floor && m.seq <= target && usize::from(m.ch) == ch)
            .max_by_key(|m| m.kick);
        match at {
            Some(m) => CompThrough::At(*m),
            None if self.newest > COMPUTE_LOG as u64 => CompThrough::Newest,
            None => CompThrough::Nothing,
        }
    }
}

pub(crate) fn resolve_classic_comp_bar(
    comp_log: &ComputeLog, target_seq: u64, in_flight: bool,
    pipe_info: Option<(u64, u32, u32)>, retired_kick: u64,
) -> Option<(u64, u32, u32, u64)> {
    if !in_flight { return None; }
    let (va, last_target, ev) = pipe_info?;
    match comp_log.through(target_seq, 0) {
        CompThrough::Nothing => None,
        CompThrough::At(m) => {
            (m.kick > retired_kick).then_some((va, m.classic_target(), ev, m.kick))
        }
        CompThrough::Newest => Some((va, last_target, ev, u64::MAX)),
    }
}

pub(crate) fn comp_kick_through(
    last: Option<(u32, u64)>, through: CompThrough,
) -> Option<(u32, u64)> {
    match through {
        CompThrough::Nothing => None,
        CompThrough::At(m) => last.map(|(qid, ts)| (qid, ts.min(m.kick))),
        CompThrough::Newest => last,
    }
}

#[allow(clippy::too_many_arguments)]
pub(crate) fn resolve_render_compute_deps(
    comp_log: &ComputeLog, prior_comp_kicks: &[Option<(u32, u64)>; COMPUTE_CHANNELS_MAX],
    ta_target: Option<u64>, frag_target: Option<u64>, promote_frag_to_ta: bool, dep_class: u64,
    ta_out: &mut [(u32, u64, u64)], fs_out: &mut [(u32, u64, u64)],
) -> (usize, usize) {
    let eff_ta = if promote_frag_to_ta { ta_target.max(frag_target) } else { ta_target };
    let mut ta_n = 0usize;
    let mut fs_n = 0usize;
    for (ch, &last) in prior_comp_kicks.iter().enumerate() {
        let Some((qid, latest_ts)) = last else { continue; };
        let ta_kick =
            eff_ta.and_then(|t| comp_kick_through(Some((qid, latest_ts)), comp_log.through(t, ch)));
        if let Some((cqid, cts)) = ta_kick {
            if let Some(slot) = ta_out.get_mut(ta_n) {
                *slot = (cqid, cts, dep_class);
                ta_n += 1;
            }
        }
        if !promote_frag_to_ta && frag_target > ta_target {
            if let Some((cqid, cts)) = frag_target
                .and_then(|t| comp_kick_through(Some((qid, latest_ts)), comp_log.through(t, ch))) {
                if ta_kick.is_none_or(|(_, tk)| cts > tk) {
                    if let Some(slot) = fs_out.get_mut(fs_n) {
                        *slot = (cqid, cts, dep_class);
                        fs_n += 1;
                    }
                }
            }
        }
    }
    (ta_n, fs_n)
}

pub(crate) fn surviving_kick(last: Option<(u32, u64)>, kept: Option<u64>) -> Option<(u32, u64)> {
    last.zip(kept).map(|((qid, _), ts)| (qid, ts))
}

pub(crate) fn g17p_uncovered_render_fence(
    slot: &StampSlot, last_kick: Option<(u32, u64)>, through: Through,
) -> Option<Fence> {
    match through {
        Through::Nothing => None,
        Through::At(m) => {
            if last_kick.is_some_and(|(_, ts)| ts >= m.kick)
                && !slot.has_recovery_cancelled_through(m.stamp)
            {
                return None;
            }
            slot.pending_fence(m.stamp)
        }
        Through::Newest => {
            if last_kick.is_some() && !slot.has_recovery_cancelled() {
                return None;
            }
            slot.latest_pending()
        }
    }
}

pub(crate) fn g17p_uncovered_compute_fence(
    slot: &StampSlot, last_kick: Option<(u32, u64)>, through: CompThrough,
) -> Option<Fence> {
    match through {
        CompThrough::Nothing => None,
        CompThrough::At(m) => {
            if last_kick.is_some_and(|(_, ts)| ts >= m.kick)
                && !slot.has_recovery_cancelled_through(m.stamp)
            {
                return None;
            }
            slot.pending_fence(m.stamp)
        }
        CompThrough::Newest => {
            if last_kick.is_some() && !slot.has_recovery_cancelled() {
                return None;
            }
            slot.latest_pending()
        }
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum G17pWaitAction {
    Watch,
    PollLater,
    FailKeptCompute,
    FailCancelledDrain,
}

pub(crate) fn g17p_wait_action(
    waiting_drain: bool, live_uncovered: bool, kept_compute: bool, now: u64, kept_at: u64,
    drain_since: &mut u64,
) -> G17pWaitAction {
    if kept_compute {
        *drain_since = 0;
        return if now.saturating_sub(kept_at) < KEPT_COMPUTE_NS {
            G17pWaitAction::PollLater
        } else {
            G17pWaitAction::FailKeptCompute
        };
    }
    if !waiting_drain || live_uncovered {
        *drain_since = 0;
        return G17pWaitAction::Watch;
    }
    if *drain_since == 0 || *drain_since < kept_at {
        *drain_since = now;
        return G17pWaitAction::PollLater;
    }
    if now.saturating_sub(*drain_since) < KEPT_COMPUTE_NS {
        G17pWaitAction::PollLater
    } else {
        *drain_since = 0;
        G17pWaitAction::FailCancelledDrain
    }
}

pub(crate) fn next_wait_gated(
    gate: &mut Option<Fence>, gate_fails: bool, waits: &mut KVec<Fence>, failed: &mut bool,
) -> Option<Fence> {
    if let Some(f) = gate.as_ref() {
        if !shim::fence_is_signaled(f.raw()) { return Some(f.clone()); }
        if gate_fails {
            *failed |= shim::fence_error(f.raw()) < 0;
        }
        *gate = None;
    }
    while let Some(f) = waits.last() {
        if !shim::fence_is_signaled(f.raw()) { return Some(f.clone()); }
        *failed |= shim::fence_error(f.raw()) < 0;
        waits.pop();
    }
    None
}

pub(crate) fn next_wait(
    gate: &mut Option<Fence>, waits: &mut KVec<Fence>, failed: &mut bool,
) -> Option<Fence> {
    next_wait_gated(gate, false, waits, failed)
}

/// Moves the value out of `b` and keeps the memory for the next one.
pub(crate) fn unbox<T>(b: KBox<T>) -> (T, KBox<MaybeUninit<T>>) {
    let raw = KBox::into_raw(b).cast::<MaybeUninit<T>>();
    // SAFETY: `raw` comes from `KBox::into_raw()`, and `MaybeUninit<T>` has the layout of `T`.
    let slot = unsafe { KBox::from_raw(raw) };
    // SAFETY: the box held a valid value. It is read once, as `slot` does not drop it.
    let v = unsafe { slot.assume_init_read() };
    (v, slot)
}

pub(crate) struct Fifo<T> {
    slots: KVVec<Option<T>>,
    head: usize,
}

const FIFO_KEEP: usize = 64;

impl<T> Fifo<T> {
    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) const fn new() -> Self {
        Self { slots: KVVec::new(), head: 0 }
    }
    pub(crate) fn with_capacity(cap: usize) -> Result<Self> {
        Ok(Self { slots: KVVec::with_capacity(cap, GFP_KERNEL)?, head: 0 })
    }
    pub(crate) fn is_empty(&self) -> bool { self.head == self.slots.len() }
    pub(crate) fn len(&self) -> usize { self.slots.len().saturating_sub(self.head) }
    pub(crate) fn first(&self) -> Option<&T> { self.slots.get(self.head).and_then(Option::as_ref) }
    pub(crate) fn first_mut(&mut self) -> Option<&mut T> {
        self.slots.get_mut(self.head).and_then(Option::as_mut)
    }
    pub(crate) fn iter(&self) -> impl Iterator<Item = &T> {
        self.slots[self.head..].iter().flatten()
    }
    pub(crate) fn reserve(&mut self) -> Result { self.reserve_for(1) }
    fn reserve_for(&mut self, n: usize) -> Result {
        if self.is_empty() {
            self.slots.clear();
            self.head = 0;
        } else if self.head > FIFO_KEEP && 2 * self.head >= self.slots.len() {
            self.slots.retain(|s| s.is_some());
            self.head = 0;
        }
        Ok(self.slots.reserve(n, GFP_KERNEL)?)
    }
    pub(crate) fn needs_grow(&self, n: usize) -> Option<usize> {
        let live = self.len();
        let need = live.saturating_add(n);
        if self.slots.capacity().saturating_sub(self.slots.len()) >= n { return None; }
        Some(need.max(self.slots.capacity().saturating_mul(2)).max(FIFO_KEEP))
    }
    pub(crate) fn grow_into(&mut self, mut new_slots: KVVec<Option<T>>) -> KVVec<Option<T>> {
        if new_slots.capacity() < self.len() { return new_slots; }
        let mut old = core::mem::take(&mut self.slots);
        let head = core::mem::replace(&mut self.head, 0);
        for v in old.drain_all().skip(head).flatten() {
            let _ = new_slots.push_within_capacity(Some(v));
        }
        self.slots = new_slots;
        old
    }
    pub(crate) fn trim(&mut self) {
        if self.is_empty() && self.slots.capacity() > FIFO_KEEP {
            self.slots = KVVec::new();
            self.head = 0;
        }
    }
    pub(crate) fn push_back(&mut self, v: T) -> Result<(), T> {
        match self.slots.push_within_capacity(Some(v)) {
            Ok(()) => Ok(()),
            Err(PushError(v)) => v.map_or(Ok(()), Err),
        }
    }
    pub(crate) fn push_front(&mut self, v: T) -> Result<(), T> {
        if let Some(h) = self.head.checked_sub(1) {
            if let Some(slot) = self.slots.get_mut(h) {
                *slot = Some(v);
                self.head = h;
                return Ok(());
            }
        }
        match self.slots.insert_within_capacity(0, Some(v)) {
            Ok(()) => Ok(()),
            Err(InsertError::IndexOutOfBounds(v) | InsertError::OutOfCapacity(v)) => {
                v.map_or(Ok(()), Err)
            }
        }
    }
    pub(crate) fn put_back(&mut self, v: T) {
        if let Some(h) = self.head.checked_sub(1) {
            if let Some(slot) = self.slots.get_mut(h) {
                *slot = Some(v);
                self.head = h;
                return;
            }
        }
        let _ = self.slots.insert_within_capacity(0, Some(v));
    }
    pub(crate) fn pop_front(&mut self) -> Option<T> {
        let v = self.slots.get_mut(self.head)?.take();
        self.head += 1;
        v
    }
}

const ABANDON_GRACE_NS: u64 = 2_000_000;
const KEPT_COMPUTE_NS: u64 = 300_000_000;
const REPLAY_STALL_NS: u64 = 10_000_000_000;

/// Tier 3 kicks submit synchronously: an empty backlog pass always ends idle.
const TIER3_EMPTY_BACKLOG_NEXT: Next = Next::Idle;

#[cfg(CONFIG_KUNIT = "y")]
pub(crate) const fn tier3_empty_backlog_terminates() -> bool {
    matches!(TIER3_EMPTY_BACKLOG_NEXT, Next::Idle)
}

pub(crate) enum Next {
    Done,
    Idle,
    Wait(Fence),
    Wait2(Fence, Fence),
    Retry,
    Later,
}

pub(crate) fn requeue_next(blocker: Option<&Fence>, other_pending: bool) -> Next {
    match blocker {
        Some(_) if other_pending => Next::Done,
        Some(f) => Next::Wait(f.clone()),
        None => Next::Retry,
    }
}

fn blocked_next(blocker: Option<&Fence>, reason: KeepReason, reselect: bool) -> Next {
    if blocker.is_none() && reason == KeepReason::Replay { return Next::Done; }
    requeue_next(blocker, reselect)
}

pub(crate) fn finish_backlog_pass<G, P: DoorbellPort>(
    g: G, db: &mut DoorbellBatch<P>, published: bool, arm: impl FnOnce(),
) {
    unlock_then_ring(g, db);
    if published { arm(); }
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

struct Held {
    sksm_comp: Option<KBox<SksmComputeGraph>>,
    sksm_siblings: KVec<ComputeSibling>,
    sksm_rend: Option<KBox<SksmRenderGraph>>,
    rend_sib: Option<RenderSibling>,
    qid_claim: Option<QuotaClaim>,
    rend_claim: Option<QuotaClaim>,
}

struct Released {
    keep_qid: bool,
    quarantined_vm: bool,
    qid_claim: Option<QuotaClaim>,
    rend_claim: Option<QuotaClaim>,
}

#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(crate) enum BacklogArmAction {
    Done,
    RetryNow,
    Kick,
}

pub(crate) const fn backlog_arm_action(
    is_wait: bool, armed: bool, needs_kick: bool, retries_left: u8,
) -> BacklogArmAction {
    if is_wait {
        if armed {
            BacklogArmAction::Done
        } else if retries_left > 0 { BacklogArmAction::RetryNow } else { BacklogArmAction::Kick }
    } else if needs_kick { BacklogArmAction::Kick } else { BacklogArmAction::Done }
}

/// # Safety
///
/// `ctx` is the [`Queue`] passed to `shim::delayed_work_alloc` in `Queue::new`,
/// which cancels and destroys the delayed work in `PinnedDrop::drop` before
/// deallocating the queue.
unsafe extern "C" fn sksm_tvb_idle_work_cb(ctx: *mut core::ffi::c_void) {
    if ctx.is_null() {
        return;
    }
    // SAFETY: `ctx` is the live `Queue` owned until `delayed_work_destroy` finishes in `drop`.
    let q = unsafe { &*ctx.cast::<Queue>() };
    q.run_tvb_idle_shrink();
}

/// # Safety
///
/// `ctx` is the [`Queue`] the worker was made for (`shim::Backlog::new`), which stops the worker
/// before it goes (`close_backlog`).
unsafe extern "C" fn backlog_work(ctx: *mut core::ffi::c_void) {
    // SAFETY: `ctx` is the queue, which stops the worker before it goes (`close_backlog`).
    let q = unsafe { &*ctx.cast::<Queue>() };
    let mut retries_left = 1u8;
    loop {
        let next = q.publish_backlog();
        match next {
            Next::Retry => fsleep(Delta::from_micros(50)),
            Next::Later => fsleep(Delta::from_micros((ABANDON_GRACE_NS / 1000) as i64)),
            _ => {}
        }
        let g = q.inner.lock();
        let Some(w) = g.worker.as_ref() else { return; };
        let (is_wait, armed, needs_kick) = match next {
            Next::Wait(f) => (true, w.arm(0, &f), false),
            Next::Wait2(a, b) => (true, w.arm(0, &a) & w.arm(1, &b), false),
            Next::Retry | Next::Later => (false, false, true),
            Next::Done | Next::Idle => (false, false, false),
        };
        match backlog_arm_action(is_wait, armed, needs_kick, retries_left) {
            BacklogArmAction::Done => return,
            BacklogArmAction::RetryNow => { retries_left -= 1; drop(g); }
            BacklogArmAction::Kick => { w.kick(); return; }
        }
    }
}

struct OutFenceLease<'a> {
    queue: &'a Queue,
    fence: Option<shim::OutFence>,
}

impl<'a> OutFenceLease<'a> {
    fn empty(queue: &'a Queue) -> Self {
        Self { queue, fence: None }
    }
    fn take(queue: &'a Queue) -> Self {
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

// SAFETY: `Queue` synchronizes all mutable submission state with its per-queue `Mutex`,
// and stamp retirement with `StampSlot`'s leaf `SpinLockIrq`.
unsafe impl Send for Queue {}
// SAFETY: All interior state is synchronized.
unsafe impl Sync for Queue {}
pub(crate) fn render_scs_pages(
    spec: &ChipSpec, cores: u32, clusters: u32, layouts: [u64; 2],
) -> Result<[u16; 2]> {
    if layouts == [0; 2] { return Ok([0; 2]); }
    if !ring::render_scs_reserved(spec) { return Err(EOPNOTSUPP); }
    let pages = [
        crate::rt::Gen1Scratch::new(layouts[0])?.pages(),
        crate::rt::Gen1Scratch::new(layouts[1])?.pages(),
    ];
    if spec.is_classic() {
        crate::rt::classic::required_render_seeds(cores, clusters, &pages)?;
        return Ok(pages);
    }
    let pairs = u8::try_from(spec.queue_render_pairs(clusters, cores)).map_err(|_| EINVAL)?;
    let blocks = crate::rt::g17p_render_blocks(cores, clusters, pages, pairs)?;
    g17p_pool_fits(blocks)?;
    Ok(pages)
}


type ClassicRenderGuard<'a> = kernel::sync::lock::Guard<
    'a,
    Option<crate::vm::VmClassicRenderState>,
    kernel::sync::lock::mutex::MutexBackend,
>;

/// # Safety
/// `ring` must cover a 256-entry (`0x800` bytes) Classic work ring at `ring_off`.
#[inline(always)]
unsafe fn push_classic_ring(ring: &FwObj, ring_off: usize, head: &mut u32, val: u64) {
    let idx = (*head & 0xff) as usize;
    *head = (*head + 1) & 0xff;
    let off = ring_off + idx * 8;
    // SAFETY: caller guarantees `ring_off + 256 * 8 <= ring.size`.
    unsafe {
        core::ptr::write_volatile(ring.cpu.add(off).cast::<u64>(), val.to_le());
    }
    ring.clean_range_nodsb(off, 8);
}

/// # Safety
/// `bar_off + 0x40 <= work.size` and `ring` must cover a 256-entry ring at `ring_off`.
#[inline(always)]
#[allow(clippy::too_many_arguments)]
unsafe fn push_classic_barrier(
    work: &FwObj, bar_off: usize, ring: &FwObj, ring_off: usize, head: &mut u32, wait_va: u64,
    wait_val: u32, wait_ev: u32, target_stamp: u32, initbm: bool,
) {
    // SAFETY: caller guarantees `bar_off + 0x40 <= work.size`.
    unsafe {
        let bd = core::slice::from_raw_parts_mut(work.cpu.add(bar_off), 0x40);
        cmd::encode_classic_barrier(bd, wait_va, wait_val, wait_ev, target_stamp, initbm);
    }
    work.clean_range_nodsb(bar_off, 0x40);
    // SAFETY: caller guarantees `ring` covers the 256-entry ring at `ring_off`.
    unsafe { push_classic_ring(ring, ring_off, head, work.gpu_va + bar_off as u64) };
}

#[inline(always)]
fn attach_cmd_timestamps(
    slot: &StampSlot, stamp_val: u64, cmd: &DecodedCmd, has_replay: bool,
    head: &mut Option<KBox<Deferred>>, prepared_ts: &mut KVec<(u32, KBox<TsDropNode>)>,
) {
    if has_replay {
        if let Some(r) = head.as_deref_mut().and_then(|h| {
        let next = h.next;
        h.replay.get_mut(next)
    }) {
            r.parked.timestamps = slot.attach_timestamps(stamp_val, r.parked.timestamps.take());
        }
    } else if cmd.has_timestamps {
        let src = match head.as_mut() { Some(h) => &mut h.ts_writes, None => prepared_ts, };
        if let Some(i) = src.iter().position(|(c, _)| *c == cmd.end_cons) {
            let (_, w) = src.swap_remove(i);
            if let Some(w) = slot.attach_timestamps(stamp_val, Some(w)) {
                let _ = src.push_within_capacity((cmd.end_cons, w));
            }
        }
    }
}

/// The Classic compute pipe a queue submits on, which it may share with others of its VM.
struct ClassicCompute {
    lease: Arc<ClassicComputeLease>,
    owner: Arc<ComputeOwner>,
}

/// A QID and the Classic lease taken with it, given back unless a queue takes them.
struct QidHold {
    fw: Arc<Firmware>,
    vm: Arc<Vm>,
    qid: u32,
    claim: Option<QuotaClaim>,
    lease: Option<Arc<ClassicComputeLease>>,
}

impl QidHold {
    fn keep(mut self) -> Option<QuotaClaim> {
        self.qid = NO_QID;
        self.lease = None;
        self.claim.take()
    }
}

impl Drop for QidHold {
    fn drop(&mut self) {
        let kept = self.lease.take().is_some_and(|lease| {
            Vm::release_classic_compute(&self.vm, &self.fw, &lease, self.qid, &mut self.claim)
        });
        if !kept && self.qid != NO_QID { self.fw.free_qid(self.qid); }
    }
}

fn compute_wait_ms(compute_timeout_ms: u32) -> u32 {
    let base = crate::module_parameters::hang_timeout_ms.value().clamp(500, 60_000);
    if compute_timeout_ms != 0 { compute_timeout_ms.clamp(500, 60_000) } else { base }
}

enum ClassicComputeOutcome {
    Submitted(Fence),
    Blocked(Fence),
}

impl Queue {
    /// The compute QID this queue holds, [`NO_QID`] while it holds none.
    pub(crate) fn qid(&self) -> u32 { self.qid.load(Ordering::Acquire) }
    #[inline]
    fn sksm_target_layout(&self, cmd: &DecodedCmd) -> SksmTargetLayout {
        SksmTargetLayout::new_for(&cmd.render, self.num_clusters, !self.spec.is_sksm_v26b123())
    }
    #[inline]
    fn register_mailbox(&self, qid: u32, kick_gva: u64, dm: u64, prio: u8, error: &str) {
        self.fw.published_or_lost(
            self.fw .sksm_register_ksm_queue_mailbox(qid, kick_gva, dm, prio), error,
        );
    }
    #[inline(always)]
    fn encode_render_configs(
        &self, sr: &SksmRenderGraph, cfg: &mut [u8], install: bool, identity_update: bool,
        seeds: Option<[u64; 2]>,
    ) {
        let hal400 = self.spec.is_hal400();
        let fragment = if sr.is_m5 && !self.spec.is_j813_forms() { sr.pb_slot } else { sr.fs_qid };
        let encode = |dst: &mut [u8], dm, kick, ring, qid, seed| {
            let ta = dm == 0;
            let pb_va = if ta { sr.pb_graph.gpu_va } else { 0 };
            let pb_tok = if ta { sr.pb_token } else { u64::MAX };
            let pb_slot = if ta { sr.pb_slot } else { u32::MAX };
            let frag = if ta { fragment } else { u32::MAX };
            cmd::encode_sksm_queue_config_for(
                dst, kick, ring, qid, install, self.policy.prio, dm, self.policy.policy,
                self.vm.asid(), sr.fl_ctrl.gpu_va, sr.fl_gen, sr.fl_slot,
                sr.ctx.scheduler_va(), sr.ctx.qos_id(), identity_update, sr.owner_pid,
                pb_va, pb_tok, pb_slot, frag, seed, hal400 || identity_update, hal400,
            );
        };
        encode(
            &mut cfg[..0xc0], 0, sr.ta_kick_gva, sr.ta_kick_ring.gpu_va, sr.ta_qid,
            seeds.map(|s| s[0]),
        );
        encode(
            &mut cfg[0x100..], 1, sr.fs_kick_gva, sr.fs_kick_ring.gpu_va, sr.fs_qid,
            seeds.map(|s| s[1]),
        );
    }
    #[inline(never)]
    #[allow(clippy::too_many_arguments)]
    pub(crate) fn new(
        ddev: &AuroraDrmDevice<kernel::drm::Registered>, owner_file: *mut bindings::drm_file,
        quota: Arc<FileQuota>, qid_claim: QuotaClaim, spec: &'static ChipSpec, num_clusters: u32,
        num_cores: u32, compute_policy: Option<M5Policy>, fw: Arc<Firmware>, vm: Arc<Vm>, id: u32,
        usc_exec_base: u64, compute_timeout_ms: u32, render_scs: [u16; 2], priority: u32,
        usage: &Arc<EngineTime>, mem: &Arc<gem::FileMem>, req_ring_bytes: u32,
    ) -> Result<Arc<Self>> {
        let policy = SksmPolicy::of(priority, spec.is_m5_family())?;
        let owner_pid =
            u32::try_from(kernel::current!().group_leader().pid()).map_err(|_| EOVERFLOW)?;
        let sksm_ctx = if spec.is_classic_or_tier3() {
            None
        } else {
            Some(SksmContext::new(ddev, &fw)?)
        };
        let ring_bytes = if req_ring_bytes == 0 { DEFAULT_RING_BYTES } else { req_ring_bytes };
        if !(MIN_RING_BYTES..=MAX_RING_BYTES).contains(&ring_bytes) || !ring_bytes.is_power_of_two()
        {
            return Err(EINVAL);
        }
        let (witnessed, names) = fw.asid_pick_state();
        let attach = QueueAttach::new(vm.clone(), fw.clone(), witnessed, names)?;
        let budget = QueueBudget::new()?;
        let total_ring_bo_size = ring_bytes as usize;
        let mut pkt_buf = KVec::with_capacity(ring::MAX_PKT_BYTES as usize, GFP_KERNEL)?;
        pkt_buf.resize(ring::MAX_PKT_BYTES as usize, 0, GFP_KERNEL)?;
        let cmds_scratch = KVVec::with_capacity(KICK_BATCH, GFP_KERNEL)?;
        let kick_scratch = KickScratch::new_boxed()?;
        let sksm_siblings = KVec::with_capacity(COMPUTE_CHANNELS_MAX, GFP_KERNEL)?;
        let backlog = [Fifo::with_capacity(FIFO_KEEP)?, Fifo::with_capacity(FIFO_KEEP)?];
        let head_box = KBox::<Deferred>::new_uninit(GFP_KERNEL)?;
        let mut retained = [KVVec::new(), KVVec::new()];
        let mut replay_members = KVec::new();
        if !spec.is_classic() && !spec.is_m5_family() {
            for (store, &n) in retained.iter_mut().zip(RETAINED.iter()) {
                store.reserve(n, GFP_KERNEL)?;
                for _ in 0..n { store.push(None, GFP_KERNEL)?; }
            }
            replay_members.reserve(fence::STAMP_RING_SIZE, GFP_KERNEL)?;
        }
        let ledger = ddev.registration_data_with(|reg| reg.ledger.clone());
        let ring_bo = gem::create_internal_bo(ddev, total_ring_bo_size, false, &ledger, mem)?;
        let ring_mmap_offset = ring_bo.create_mmap_offset()?;
        let ring_vmap = ring_bo.owned_vmap::<0>()?;
        let progress_bo = gem::create_internal_bo(ddev, PAGE_SIZE, true, &ledger, mem)?;
        let progress_mmap_offset = progress_bo.create_mmap_offset()?;
        let progress_vmap = progress_bo.owned_vmap::<PAGE_SIZE>()?;
        let ring_ptr = ring_vmap.addr.cast::<u8>();
        let prog_ptr = progress_vmap.addr.cast::<uapi::drm_aurora_queue_progress>();
        // SAFETY: both vmaps are valid pinned mappings of their respective sizes.
        unsafe {
            core::ptr::write_bytes(ring_ptr, 0, total_ring_bo_size);
            core::ptr::write_bytes(prog_ptr.cast::<u8>(), 0, PAGE_SIZE);
        }
        let render_pairs = spec.queue_render_pairs(num_clusters, num_cores);
        let (render_live, render_scratch_fp) = if spec.is_m5_family() || render_pairs > 1 {
            let mut live = KVVec::new();
            live.resize(
                render_pairs * render_depth(spec.is_m5_family(), render_pairs),
                None, GFP_KERNEL,
            )?;
            (Some(live), Some(Footprint::new_scratch()?))
        } else { (None, None) };
        // SAFETY: `prog_ptr` is pinned by `progress_vmap` for the lifetime of `Queue`, and
        // `progress_timeline.detach()` runs in `PinnedDrop::drop` before `progress_vmap` drops.
        let progress_timeline =
            unsafe { shim::ProgressTimeline::new(&raw mut (*prog_ptr).completed_timeline) }
                .ok_or(ENOMEM)?;
        let render_log = RenderLog::new()?;
        let comp_log = ComputeLog::new()?;
        /* A G17P queue opened while every compute QID is taken gets one at its first compute
         * (`Queue::compute_qid`), so the device takes more open queues than QIDs. */
        let tier3_lease = if spec.is_tier3() {
            Some(Tier3QueueLease::acquire(fw.clone())?)
        } else {
            None
        };
        let parkable = fw.is_sksm();
        if parkable && fw.sksm_queue_count() >= crate::fw::SKSM_QUEUE_LIMIT { return Err(ENOSPC); }
        let qid = if spec.is_tier3() {
            NO_QID
        } else {
            match fw.alloc_qid() {
                Ok(qid) => qid,
                Err(e) if e == ENOSPC && parkable => NO_QID,
                Err(e) => return Err(e),
            }
        };
        let mut hold =
            QidHold { fw: fw.clone(), vm: vm.clone(), qid, claim: Some(qid_claim), lease: None };
        let classic_compute = if spec.is_classic() {
            let timeout_ms = compute_wait_ms(compute_timeout_ms);
            let owner = ComputeOwner::new(timeout_ms)?;
            let lease = vm.lease_classic_compute(&fw, qid, usage, timeout_ms)?;
            hold.lease = Some(lease.clone());
            Some(ClassicCompute { lease, owner })
        } else { None };
        let allowance = crate::fw::sksm_allowance_ms(compute_timeout_ms);
        let new_slot = || -> Result<Arc<StampSlot>> {
            let slot = Arc::pin_init(StampSlot::new(qid, vm.status_page_ptr()), GFP_KERNEL)?;
            slot.set_allowance(allowance);
            slot.set_usage(usage.clone());
            Ok(slot)
        };
        let (event_id, stamp_slot) = match classic_compute.as_ref() {
            Some(c) => (c.lease.event_id, c.lease.stamp_slot.clone()),
            None => (qid, new_slot()?),
        };
        let render_stamp_slot = new_slot()?;
        let failed = stamp_slot.ended_fence(EIO)?;
        let q = Arc::pin_init(
            pin_init!(Self {
                id,
                qid: AtomicU32::new(qid),
                event_id,
                usc_exec_base,
                compute_timeout_ms,
                render_scs,
                usage: usage.clone(),
                mem: mem.clone(),
                policy,
                owner_pid,
                sksm_ctx,
                ring_bytes,
                ring_mmap_offset,
                progress_mmap_offset,
                vm,
                spec,
                render_pairs,
                num_clusters: num_clusters.max(1),
                num_cores: num_cores.max(1),
                compute_policy: if spec.is_m5_family() { compute_policy } else { None },
                fw,
                _tier3_lease: tier3_lease,
                dev: ARef::from(&**ddev),
                ring_bo,
                progress_bo,
                owner_file,
                quota,
                _ring_vmap: ring_vmap,
                _progress_vmap: progress_vmap,
                progress_timeline,
                stamp_slot,
                render_stamp_slot,
                classic_compute,
                failed,
                pending_kick <- new_mutex!(KickState {
                    pending: None, pkt_buf, scratch: kick_scratch,
                }),
                budget,
                out_fence: core::sync::atomic::AtomicPtr::new(core::ptr::null_mut()),
                g17p_comp_pool_claimed: AtomicU32::new(0),
                g17p_render_claimed: AtomicU32::new(0),
                tvb_idle_work: AtomicU64::new(0),
                tvb_idle_armed: AtomicBool::new(false),
                tvb_pressure_shrink: AtomicBool::new(false),
                has_sibling_stamps: AtomicBool::new(false),
                inner <- new_mutex!(QueueInner {
                    cons_bytes: 0, own_compute: OwnCompute::default(), sksm_compute: None,
                    sksm_siblings,
                    comp_order: [0; COMPUTE_CHANNELS_MAX],
                    comp_visibility: [ComputeVisibility::default(); COMPUTE_CHANNELS_MAX],
                    comp_seq: 0, sksm_render: None, render_sibling: None, sibling_backoff_until: 0,
                    render_sibling_backoff_until: 0,
                    render_sibling_claimed: false, render_order: [0; RENDER_PAIRS_MAX],
                    render_seq: 0, ring_renders: 0, renders_published: 0, render_log,
                    ring_computes: 0, computes_published: 0, comp_log, qid_claim: None,
                    sksm_render_claim: None, last_use_ns: [0; 2], last_was_compute: true,
                    tier3_comp_fence: None, tier3_comp_qi: None, tier3_render_fence: None,
                    tier3_comp_ts_fence: None, tier3_render_ts_fence: None,
                    last_comp_kick: [None; COMPUTE_CHANNELS_MAX],
                    last_fs_kick: [None; RENDER_PAIRS_MAX], render_live,
                    render_scratch_fp, render_scratch_fp_valid: false, render_live_seq: 0,
                    pending_render_ts: false, pending_comp_ts: false,
                    foreign_ts_writers: ForeignTsWriters::new(), kept_seq: 0,
                    last_sksm_reset_gen: 0, classic_room_since: None, classic_slot_since: None,
                    replay_seen: [0; 2], drain_wait_since: [0; 2],
                    destroyed: false, closed: Closed::Open, cmds_scratch, retained,
                    replay_members, mesh_ticket: [None, None], backlog, lane_seq: [1; LANES],
                    lane_done: [0; LANES], head_box: Some(head_box), worker: None,
                    want_tvb_promote: false,
                    ring_vmap_ptr: ring_ptr, progress_vmap_ptr: prog_ptr,
                }),
            }),
            GFP_KERNEL,
        )?;
        attach.keep();
        q.inner.lock().qid_claim = hold.keep();
        if !q.spec.is_classic_or_tier3() {
            q.fw.note_sksm_queue(true);
            if q.render_pairs > 1 { q.reclaim_render_siblings(crate::fw::SKSM_RENDER_GRAPH_SLOTS); }
        }
        crate::shim::vma_allow(q.ring_bo.as_raw(), owner_file)?;
        crate::shim::vma_allow(q.progress_bo.as_raw(), owner_file)?;
        let worker = shim::Backlog::new_pooled(q.fw.backlog_pool(), backlog_work, Arc::as_ptr(&q).cast_mut().cast(), q.fw.backlog_util_min(),
        ).ok_or(ENOMEM)?;
        if !q.spec.is_classic_or_tier3() {
            let dwork = shim::delayed_work_alloc(
                sksm_tvb_idle_work_cb,
                Arc::as_ptr(&q).cast_mut().cast(),
            );
            if dwork.is_null() {
                return Err(ENOMEM);
            }
            q.tvb_idle_work.store(dwork as usize as u64, Ordering::Release);
            if !q.spec.is_m5_family() {
                q.stamp_slot.set_replay_worker(worker.as_raw());
                q.render_stamp_slot.set_replay_worker(worker.as_raw());
            }
        }
        q.inner.lock().worker = Some(worker);
        if q.fw.is_sksm() {
            /* The park list holds `SKSM_QUEUE_LIMIT` queues: it is the hard limit, as the count
             * checked above may let concurrent opens past it. A queue not on it could never
             * be parked. */
            q.fw.sksm_park_owners().lock()
                .push_within_capacity(SiblingOwner(core::ptr::from_ref(&*q)))
                .map_err(|_| ENOSPC)?;
        }
        Ok(q)
    }
    fn resolve_timestamps(
        &self, cmd: &ring::DecodedCmd, is_compute: bool,
    ) -> Result<Option<KBox<TsDropNode>>> {
        if !cmd.has_timestamps { return Ok(None); }
        let ts = &cmd.timestamps;
        let vas: [u64; 4] = if is_compute { [ts.compute_start_va, ts.compute_end_va, 0, 0] } else {
            [ts.ta_start_va, ts.ta_end_va, ts.frag_start_va, ts.frag_end_va]
        };
        let mut out: KVec<TimestampWrite> = KVec::new();
        for (which, &va) in vas.iter().enumerate() {
            if va == 0 { continue; }
            let (vmap, off) = self.vm.lookup_ts_vmap_at_va(va)?.ok_or(EINVAL)?;
            out.push(TimestampWrite::from_vmap(vmap, off, which)?, GFP_KERNEL)?;
        }
        if out.is_empty() { Ok(None) } else { Ok(Some(TsDropNode::new(out)?)) }
    }
    #[inline]
    fn wait_timeout_ms(&self) -> u32 { compute_wait_ms(self.compute_timeout_ms) }
    /// The newest compute of this queue still pending on its primary slot.
    fn latest_compute(&self, g: &QueueInner) -> Option<Fence> {
        if self.spec.is_classic() {
            g.own_compute.pending(&self.stamp_slot)
        } else { self.stamp_slot.latest_pending() }
    }
    fn plan_fits(&self, cmd: &DecodedCmd) -> Result {
        if cmd.has_resources
            && cmd.pkt_type != uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE as u16 {
            m5_render_pool_fits(&self.m5_render_need(cmd)?)?;
        }
        if self.spec.is_classic() {
            let att = &cmd.attachments;
            self.vm.check_attachments(att.ranges.get(..att.count).ok_or(EINVAL)?)?;
        }
        let need = self.compute_pool_need(cmd)?;
        if !cmd.has_resources && need != 0 { g17p_pool_fits(need)?; }
        if self.spec.is_classic()
            && cmd.pkt_type == uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE as u16 {
            crate::rt::classic::Seeds::compute(self.num_cores, cmd.compute_ray.gen1.pages())?;
        }
        /* Where queues reserve no render scratch, the render's plan above holds it. */
        if ring::render_scs_reserved(self.spec)
            && cmd.render_ray.iter().any(|s| s.scratch.enabled()) {
            let pages = cmd.render_ray.map(|s| s.scratch.pages());
            if self.spec.is_classic() {
                crate::rt::classic::Seeds::render(
                    self.num_cores,
                    self.num_clusters,
                    pages,
                    self.render_scs,
                )?;
            } else if self.g17p_render_blocks(pages)? > self.g17p_render_blocks(self.render_scs)? {
                return Err(EINVAL);
            }
        }
        Ok(())
    }
    fn g17p_render_blocks(&self, pages: [u16; 2]) -> Result<usize> {
        let pairs = u8::try_from(self.render_pairs).map_err(|_| EINVAL)?;
        crate::rt::g17p_render_blocks(self.num_cores, self.num_clusters, pages, pairs)
    }
    fn g17p_render_need(&self) -> Result<usize> {
        if self.spec.is_classic() || self.spec.is_m5_family() {
            return Ok(0);
        }
        if self.render_scs == [0; 2] && !g17p_wide_render_pools(self.spec, self.num_clusters) {
            return Ok(0);
        }
        self.g17p_render_blocks(self.render_scs)
    }
    fn compute_pool_need(&self, cmd: &DecodedCmd) -> Result<usize> {
        if cmd.pkt_type != uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE as u16 { return Ok(0); }
        if cmd.has_resources { return Ok(cmd.compute_plan.geometry.blocks); }
        let scratch = cmd.compute_ray.gen1;
        if self.spec.is_classic() || (!scratch.enabled() && !self.spec.is_sksm_v26b123()) {
            return Ok(0);
        }
        let blocks = crate::rt::g17p_compute_blocks(self.num_cores, scratch.pages())?;
        if self.spec.is_sksm_v26b123() && self.num_clusters >= 4 && self.num_cores >= 40 {
            return Ok(blocks.max(160));
        }
        Ok(blocks)
    }
    fn m5_render_need(&self, cmd: &DecodedCmd) -> Result<PoolGeometry> {
        if self.spec.is_hal400() {
            return PoolGeometry::g18(
                hal400::DEFAULT_RENDER_BLOCKS, self.num_cores, self.fw.g18_dir_lanes(),
            );
        }
        let plan = if cmd.has_resources { cmd.render_plan } else {
            self.compute_policy.as_ref()
                .ok_or(EINVAL)?.plan_render(core::iter::empty(), self.policy.prio, 0)?
        };
        if plan.minimum_bytes == 0 || plan.minimum_bytes > plan.ideal_bytes { return Err(EINVAL); }
        let board = crate::chip::m5_board();
        let blocks =
            usize::try_from(plan.ideal_bytes / board.block_bytes() as u64).map_err(|_| EINVAL)?;
        PoolGeometry::g17s(board, blocks)
    }
    fn await_fw<T>(
        &self, mut take: impl FnMut() -> Result<Option<T>>, since: Option<u64>, from_kick: bool,
        limit_ns: u64, timed_out: impl FnOnce() -> Error, db: &mut KickDoorbells<'_>,
    ) -> (Result<Awaited<T>>, Option<u64>) {
        loop {
            let seen = self.fw.progress_observe();
            match take() {
                Ok(Some(t)) => return (Ok(Awaited::Ready(t)), None),
                Ok(None) => {}
                Err(e) => return (Err(e), since),
            }
            if !self.fw.is_healthy() { return (Err(EIO), since); }
            let now = shim::timer_ns();
            let start = since.unwrap_or(now);
            let waited = now.saturating_sub(start);
            if consume_wait(false, from_kick, waited, limit_ns) == ConsumeWait::TimedOut {
                return (Err(timed_out()), Some(now));
            }
            db.flush();
            match self.fw.progress_wait(seen, install_slice_ns(waited, limit_ns)) {
                Ok(None) => continue,
                Ok(Some(f)) => {
                    self.fw.request_event_pass();
                    return (Ok(Awaited::Pending(Some(f))), Some(start));
                }
                Err(_) => return (Ok(Awaited::Pending(None)), Some(start)),
            }
        }
    }
    #[allow(clippy::too_many_arguments)]
    fn await_consumed(
        &self, consumed: impl Fn() -> bool, since: Option<u64>, from_kick: bool, what: &str,
        qid: u32, in_flight: u32, db: &mut KickDoorbells<'_>,
    ) -> (Result<Awaited<()>>, Option<u64>) {
        self.await_fw(|| Ok(consumed().then_some(())),
            since,
            from_kick,
            SLOT_REUSE_LIMIT_NS,
            || {
                self.fw.log_kick_timeout(
                    what, qid, self.vm.asid(), in_flight, (SLOT_REUSE_LIMIT_NS / 1_000_000) as u32,
                );
                ETIMEDOUT
            },
            db,
        )
    }
    fn await_room(
        &self, ring: SubmitRing, n: u32, since: Option<u64>, from_kick: bool,
        db: &mut KickDoorbells<'_>,
    ) -> (Result<Awaited<RingRoom<'_>>>, Option<u64>) {
        self.await_fw(
            || self.fw.try_reserve_room(ring, n), since, from_kick, RING_ROOM_LIMIT_NS, || EAGAIN,
            db,
        )
    }
    #[allow(clippy::too_many_arguments)]
    fn wait_m5_install<T: Copy + PartialEq>(
        &self, install_end: &mut Option<(T, u64, u64)>, read_done: impl Fn() -> T,
        tag: &'static str, qid: u32, slot: &StampSlot, rgen: u64, wait_ms: u32, from_kick: bool,
        db: &mut KickDoorbells<'_>,
    ) -> Result<Option<Result<Install>>> {
        if install_end.is_some_and(|(_, at, _)| at != rgen) {
            *install_end = None;
        }
        loop {
            let Some((end, _, since)) = *install_end else { return Ok(None) };
            if self.fw.reset_generation() != rgen {
                *install_end = None;
                return Ok(Some(Ok(Install::Recovered)));
            }
            if !self.fw.is_healthy() { return Err(EIO); }
            let seen = self.fw.progress_observe();
            let now = shim::timer_ns();
            let waited = now.saturating_sub(since);
            let limit = u64::from(wait_ms) * 1_000_000;
            match consume_wait(read_done() == end, from_kick, waited, limit) {
                ConsumeWait::Proceed => {
                    *install_end = None;
                    return Ok(Some(Err(EAGAIN)));
                }
                ConsumeWait::TimedOut => {
                    self.fw.log_kick_timeout(
                        tag, qid, self.vm.asid(), slot.in_flight() as u32, wait_ms,
                    );
                    *install_end = Some((end, rgen, now));
                    return Err(ETIMEDOUT);
                }
                ConsumeWait::KeepForWorker | ConsumeWait::RetryLater => {
                    db.flush();
                    match self.fw.progress_wait(seen, install_slice_ns(waited, limit)) {
                        Ok(None) => continue,
                        Ok(Some(f)) => {
                            self.fw.request_event_pass();
                            return Ok(Some(Ok(Install::Pending(Some(f)))));
                        }
                        Err(_) => return Ok(Some(Ok(Install::Pending(None)))),
                    }
                }
            }
        }
    }
    #[inline(never)]
    fn install_m5_compute(
        &self, sc: &mut SksmComputeGraph, slot: &StampSlot, rgen: u64, wait_ms: u32,
        from_kick: bool, db: &mut KickDoorbells<'_>,
    ) -> Result<Install> {
        let (prio, qid) = (self.policy.prio, sc.qid);
        loop {
            let mut end = sc.m5_install_end;
            let waited = self.wait_m5_install(
                &mut end, || sc.read_item_done(), "m5_comp_install", qid, slot, rgen, wait_ms,
                from_kick, db,
            );
            sc.m5_install_end = end;
            match waited? {
                Some(Ok(inst)) => return Ok(inst),
                Some(Err(_)) => {
                    sc.m5_installed = true;
                    drop(sc.ctx.consumed());
                    self.fw.release_killed_sched_page(qid);
                }
                None => {}
            }
            if !sc.is_m5 || self.spec.is_j813_forms() || (sc.m5_installed && !sc.needs_reconfig) {
                return Ok(Install::Ready);
            }
            db.flush();
            let mut room = self.fw.reserve_room(SubmitRing::Sksm(usize::from(prio) * 3 + 2), 1)?;
            let _gate = self.fw.enter_kick_gate()?;
            if self.fw.reset_generation() != rgen { return Ok(Install::Recovered); }
            let (reconfig, cfg_va) = (sc.m5_installed, sc.records.gpu_va);
            // SAFETY: `records.cpu` covers `0xc0` bytes.
            unsafe {
                let cfg = core::slice::from_raw_parts_mut(sc.records.cpu, 0xc0);
                cmd::encode_sksm_queue_config(
                    cfg, sc.kick_gva, sc.kick_ring.gpu_va, qid, !reconfig, prio, 2,
                    self.policy.policy, self.vm.asid(), 0, u64::MAX, u32::MAX,
                    sc.ctx.scheduler_va(), sc.ctx.qos_id(), true, sc.owner_pid, 0, u64::MAX,
                    u32::MAX, u32::MAX, None, true,
                );
            }
            sc.append_item(cfg_va);
            sc.publish_item_prod();
            self.fw.submit_sksm_work_slot(
                &mut room, sc.graph.gpu_va, qid, sc.item_prod as u16, !reconfig,
            );
            if !crate::chip::m5_board().j813_forms {
                let _ = self.fw.sksm_submit_m5_compute(qid, sc.kick_gva, prio, !reconfig, false);
            }
            self.fw.published_or_lost(
                self.fw.ring_sksm_mailbox_doorbell(2, prio), "M5 compute install doorbell refused",
            );
            sc.m5_cfg_published = true;
            sc.needs_reconfig = false;
            sc.m5_install_end = Some((sc.item_prod, rgen, shim::timer_ns()));
        }
    }
    #[inline(never)]
    fn install_m5_render(
        &self, sr: &mut SksmRenderGraph, slot: &StampSlot, rgen: u64, wait_ms: u32, from_kick: bool,
        db: &mut KickDoorbells<'_>,
    ) -> Result<Install> {
        let prio = self.policy.prio;
        loop {
            let mut end = sr.m5_install_end;
            let waited = self.wait_m5_install(
                &mut end, || sr.read_pair_done(), "m5_rend_install", sr.fs_qid, slot, rgen,
                wait_ms, from_kick, db,
            );
            sr.m5_install_end = end;
            match waited? {
                Some(Ok(inst)) => return Ok(inst),
                Some(Err(_)) => {
                    sr.m5_installed = true;
                    drop(sr.ctx.consumed());
                    self.fw.release_killed_sched_page(sr.ta_qid);
                    self.fw.release_killed_sched_page(sr.fs_qid);
                }
                None => {}
            }
            if !sr.is_m5 || self.spec.is_j813_forms() || (sr.m5_installed && !sr.needs_reconfig) {
                return Ok(Install::Ready);
            }
            db.flush();
            let mut room = self.fw.reserve_room(SubmitRing::Sksm(usize::from(prio) * 3 + 2), 2)?;
            let _gate = self.fw.enter_kick_gate()?;
            if self.fw.reset_generation() != rgen { return Ok(Install::Recovered); }
            let (reconfig, ta_cfg_va, fs_cfg_va) =
                (sr.m5_installed, sr.records.gpu_va, sr.records.gpu_va + 0x100);
            let seed_ts = self.fw.qid_last_ts(sr.ta_qid);
            let init_seed = seed_ts | ((seed_ts & 0xff) << 40);
            let ta_seed = if crate::chip::m5_board().g17d_forms { seed_ts } else { init_seed };
            // SAFETY: the two configuration records occupy the first 0x1c0 bytes.
            let cfg = unsafe { core::slice::from_raw_parts_mut(sr.records.cpu, 0x1c0) };
            self.encode_render_configs(sr, cfg, !reconfig, true, Some([ta_seed, init_seed]));
            sr.append_ta_item(ta_cfg_va);
            sr.append_fs_item(fs_cfg_va);
            sr.publish_item_prods();
            let ring = 1u8 << prio;
            self.fw.submit_sksm_work_pair_m5(
                &mut room, sr.fs_qva, sr.fs_qid, sr.fs_item_prod as u16,
                sr.ta_qva, sr.ta_qid, sr.ta_item_prod as u16, sr.started & ring == 0,
            );
            sr.started |= ring;
            self.fw.published_or_lost(
                self.fw.ring_sksm_mailbox_doorbell(2, prio), "M5 render install doorbell refused",
            );
            sr.m5_cfg_published = true;
            sr.needs_reconfig = false;
            sr.m5_install_end = Some(((sr.ta_item_prod, sr.fs_item_prod), rgen, shim::timer_ns()));
        }
    }

    /// Called only with the VM closed to new submissions. A signalled fence
    /// alone cannot distinguish a successful drain from a reset.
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
        let idle = g.sksm_compute.as_ref().is_none_or(|c| c.is_drained() && c.pool_settled())
            && g.sksm_render.as_ref().is_none_or(|r| r.is_drained() && r.pool_settled())
            && g.sksm_siblings.iter().all(|s| {
                s.slot.in_flight() == 0 && s.graph.is_drained() && s.graph.pool_settled()
            })
            && g.render_sibling.as_ref().is_none_or(|s| {
                s.slot.in_flight() == 0 && s.graph.is_drained() && s.graph.pool_settled()
            });
        if idle {
            let reclaimable = g.sksm_compute.as_ref().is_some_and(|c| c.bulk.is_some())
                || g.sksm_siblings.iter().any(|s| s.graph.bulk.is_some())
                || g.sksm_render.as_ref().is_some_and(|r| {
                    r.bulk.is_some() || r.grown_tvb_state_trylock().unwrap_or(false)
                })
                || g.render_sibling.as_ref().is_some_and(|s| {
                    s.graph.bulk.is_some() || s.graph.grown_tvb_state_trylock().unwrap_or(false)
                });
            if reclaimable {
                self.request_tvb_pressure_shrink();
            }
        }
        idle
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
        let _resident = self.vm.enter_gpu(ddev.as_ref().as_ref())?;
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
    fn abandon_kick(&self, mut saved: PendingKick) {
        let mut out = OutFenceLease { queue: self, fence: saved.fence };
        let _ = self.kick_failed(ECANCELED, true, &mut saved.outputs, &mut out);
    }
    #[inline]
    fn sync_has_sibling_stamps(&self, g: &QueueInner) {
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
    fn kick_syncs<'a>(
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
                file, out_syncs, self.spec.is_m5_family(), &self.progress_timeline,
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
    fn prepare_outputs(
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
            Some(shim::TimelineNode::new().ok_or(ENOMEM)?)
        } else { None };
        Ok(KickOutputs {
            stack: stack_out, len: stack_out_len, heap: heap_out,
            anchor: anchor_idx.map(|index| OutputAnchor { index, scope, anchor_out, tl_node }),
            published: false,
        })
    }
    #[inline(never)]
    fn resolve_classic_cross_pins(
        &self, fw_waits: &FwWaits, channel: usize, prep_rgen: u64,
        out: &mut [Option<(crate::fw::ClassicPipePinGuard, FwSource, Fence)>; 2],
    ) -> Option<Fence> {
        let mut srcs: [Option<(FwSource, Fence)>; 2] = [const { None }; 2];
        let n = fw_waits.peek_classic_sources(true, channel, Some(self.event_id), &mut srcs);
        for (i, entry) in srcs[..n].iter_mut().enumerate() {
            let Some((src, f)) = entry.take() else { continue; };
            if src.render {
                return Some(f);
            }
            if shim::fence_is_signaled(f.raw()) {
                if shim::fence_error(f.raw()) < 0 {
                    return Some(f);
                }
                continue;
            }
            if let Some(pin) = self.fw.pin_classic_producer(src.qid, self.vm.id, prep_rgen) {
                out[i] = Some((pin, src, f));
            } else {
                return Some(f);
            }
        }
        None
    }
    #[inline(never)]
    #[allow(clippy::too_many_arguments)]
    fn submit_classic_compute<'a>(
        &'a self, g: &mut QueueInner, compute: &ClassicCompute, pipe: &mut ClassicCompPipe,
        db: &mut KickDoorbells<'a>, head: &mut Option<KBox<Deferred>>,
        prepared_ts: &mut KVec<(u32, KBox<TsDropNode>)>, fw_waits: &mut FwWaits, cmd: &DecodedCmd,
        cmds: &[DecodedCmd], ci: usize, stamp_prep: &mut StampPrep, room: &mut Option<RingRoom<'a>>,
        scs: crate::rt::classic::Seeds, classic_guard: Option<crate::fw::ClassicSubmitGuard<'a>>,
        prior_render_bar: Option<(u64, u32, u32, bool)>, channel: usize, can_fw_wait: bool,
        prep_rgen: u64, is_g15_abi: bool, drained: bool, long: bool, classic_rt: bool,
        has_replay: bool, manager_freed: &mut Option<Arc<crate::vm::ClassicScsFw>>,
    ) -> Result<ClassicComputeOutcome> {
        let mut cross_pins: [Option<(crate::fw::ClassicPipePinGuard, FwSource, Fence)>; 2] =
            [const { None }; 2];
        if self.spec.firmware_cross_waits() && can_fw_wait && fw_waits.has_pending() {
            if let Some(blocker) = self.resolve_classic_cross_pins(
                fw_waits, channel, prep_rgen, &mut cross_pins,
            ) {
                drop(cross_pins);
                return Ok(ClassicComputeOutcome::Blocked(blocker));
            }
        }
        let max_cross = 2usize.saturating_sub(usize::from(prior_render_bar.is_some()));
        if cross_pins.iter().filter(|s| s.is_some()).count() > max_cross {
            return Err(EAGAIN);
        }
        let comp_in_flight_n = self.stamp_slot.in_flight();
        let comp_in_flight = comp_in_flight_n > 0;
        let fw_times = if cmd.compute.sampler_heap != 0 || cmd.compute.sampler_count != 0 {
            FwTimes::None
        } else {
            let cw_off = (pipe.submitted as usize % CL_WORK_SLOTS) * CL_WORK_SLOT_STRIDE;
            // SAFETY: the ticks lie inside the work slot at `cw_off`.
            FwTimes::ClassicCompute(unsafe { pipe.work_obj.cpu.add(cw_off + CL_COMPUTE_TICKS_OFF) })
        };
        stamp_prep.owner = Some(compute.owner.clone());
        let (fence, stamp_val) = self.stamp_slot.push_full(stamp_prep, None, fw_times)?;
        let rollback = StampRollback::new(&self.fw, self.event_id, &self.stamp_slot, stamp_val);
        if room.is_none() { return Err(ENODEV); }
        let cur_rgen = self.fw.reset_generation();
        let (pool, unit, manager) = if scs.needed != 0 {
            let (refs, _seeds, k, page) = self.vm.commit_classic_scs()?;
            (refs, Some(k), page)
        } else {
            let (refs, page) = self.vm.commit_classic_compute_pool(&fence, cur_rgen)?;
            (refs, None, page)
        };
        self.stamp_slot.set_ray(stamp_val, long, false);
        rollback.commit();
        g.own_compute.publish(stamp_val, cmd.has_timestamps);
        attach_cmd_timestamps(&self.stamp_slot, stamp_val, cmd, has_replay, head, prepared_ts);
        if pipe.last_rgen != cur_rgen { pipe.clear_slots(); }
        let cwork = &pipe.work_obj;
        let scratch = &pipe.fw_scratch;
        let cached = &pipe.fw_cached;
        let cslot = (pipe.submitted as usize) % CL_WORK_SLOTS;
        let cw_off = cslot * CL_WORK_SLOT_STRIDE;
        let cs_off = cw_off + 0x2000;
        let cb_off = cw_off + 0x3000;
        let work_fw_va = cwork.gpu_va + cw_off as u64;
        let work_low_va = pipe.work_gva + cw_off as u64;
        let seq_fw_va = cwork.gpu_va + cs_off as u64;
        let stamp_va = scratch.gpu_va + CL_USER_STAMP_OFF as u64;
        let qinfo_va = cached.gpu_va + CL_QINFO_OFF as u64;
        let notifier_va = cached.gpu_va + (CL_NOTIFIER_OFF + 0x400) as u64;
        let fw_stamp_va = cached.gpu_va + CL_FW_STAMP_OFF as u64;
        let target_stamp = (stamp_val as u32).wrapping_mul(0x100);
        let comp_idx = self.fw.classic_next_compute_index();
        let is_first = !pipe.registered;
        pipe.submitted = pipe.submitted.wrapping_add(1);
        pipe.last_target = target_stamp;
        pipe.last_rgen = cur_rgen;
        let p = ComputeEncodeParams {
            desc_low_va: work_low_va, desc_fw_va: work_fw_va, seq_fw_va, qinfo_fw_va: qinfo_va,
            notifier_fw_va: notifier_va, fw_stamp_va,
            stats_fw_va: self.fw.classic_compute_activity_va(),
            descriptor_fw_va: pool.descriptor_fw, counter_fw_va: pool.counter_fw,
            its_fw_va: pool.its_fw, aux_fw_va: pool.aux_fw, aux_gva: pool.aux_gva,
            context_store_gva: pool.context_store_gva, pool_state_gva: pool.pool_state_gva,
            page_list_gva: pool.page_list_gva, cdm_base_va: cmd.compute.cdm_ctrl_stream_base,
            cdm_end_va: cmd.compute.cdm_ctrl_stream_end, sampler_heap_va: cmd.compute.sampler_heap,
            sampler_count: cmd.compute.sampler_count, usc_exec_base: self.usc_exec_base,
            preempt_va: pool.preempt_gva, stamp_va, ts_start_va: 0, ts_end_va: 0,
            context_id: self.vm.asid(), stamp_val: target_stamp, event_slot: self.event_id,
            uma_slot: pool.uma_slot, compute_index: comp_idx,
            binding_generation: self.vm.binding_generation(), is_g15s: is_g15_abi,
            classic: self.spec.classic,
            ray: cmd.compute_ray,
        };
        // SAFETY: `cw_off + 0x3040 <= CL_WORK_TOTAL_BYTES`.
        unsafe {
            let w_dst = core::slice::from_raw_parts_mut(cwork.cpu.add(cw_off), 0x1000);
            let s_dst = core::slice::from_raw_parts_mut(cwork.cpu.add(cs_off), 0x300);
            let _ = pipe.comp_template.encode(
                cslot, w_dst, s_dst, &p,
                |off, len| cwork.clean_range_nodsb(cw_off + off, len),
                |off, len| cwork.clean_range_nodsb(cs_off + off, len),
            );
        }
        self.vm.mark_binding_published();
        let c_head_before = pipe.head;
        let mut c_head = c_head_before;
        if let Some((fs_user_stamp_va, fs_target, fs_ev, fs_had_initbm)) = prior_render_bar {
            let hold = classic_fs_compute_hold(fs_had_initbm, self.fw.classic_initbm_in_flight());
            // SAFETY: `cb_off + 0x40 <= CL_WORK_TOTAL_BYTES` and `CL_RING_OFF` is a 256-entry ring.
            unsafe {
                push_classic_barrier(
                    cwork, cb_off, cached, CL_RING_OFF, &mut c_head,
                    fs_user_stamp_va, fs_target, fs_ev, target_stamp, hold,
                );
            }
        }
        let mut cross_bar_count = 0usize;
        for slot in cross_pins.iter_mut() {
            let Some((pin, src, prod_fence)) = slot.take() else { continue; };
            let bar_off = cb_off + (usize::from(prior_render_bar.is_some()) + cross_bar_count) * 0x40;
            let hold = is_g15_abi || self.fw.classic_initbm_in_flight();
            // SAFETY: `bar_off + 0x40 <= CL_WORK_TOTAL_BYTES` and `CL_RING_OFF` is a 256-entry ring.
            unsafe {
                push_classic_barrier(
                    cwork, bar_off, cached, CL_RING_OFF, &mut c_head,
                    pin.user_stamp_va(), src.ts as u32, pin.event_id(), target_stamp, hold,
                );
            }
            self.stamp_slot.set_producer(stamp_val, &prod_fence);
            self.stamp_slot.set_classic_pin(stamp_val, pin);
            cross_bar_count += 1;
        }
        // The ring orders a wait for another queue's command on it, but its failure must still
        // cancel this one.
        if self.spec.shares_vm_compute_pipe() {
            if let Some(own) = fw_waits.own_fence(self.event_id) {
                self.stamp_slot.set_producer(stamp_val, &own);
            }
        }
        if cross_bar_count != 0 || fw_waits.has_pending() {
            fw_waits.mark_classic_taken(true, 0);
        }
        // Store rgen before vm_id (Release) so consumers loading vm_id (Acquire) see matching rgen.
        pipe.pin.rgen.store(cur_rgen, Ordering::Relaxed);
        pipe.pin.vm_id.store(self.vm.id, Ordering::Release);
        // SAFETY: ring lies inside `fw_cached`, threshold and qstate inside `fw_scratch`.
        unsafe {
            push_classic_ring(cached, CL_RING_OFF, &mut c_head, work_fw_va);
            pipe.head = c_head;
            pipe.slot_head[cslot] = c_head;
            pipe.slot_used |= 1u64 << cslot;
            core::ptr::write_volatile(
                scratch.cpu.add(CL_THRESHOLD_OFF).cast::<u32>(), (stamp_val as u32).to_le(),
            );
            shim::dsb_sy();
            core::ptr::write_volatile(
                scratch.cpu.add(CL_QSTATE_OFF + 0x40).cast::<u32>(), c_head.to_le(),
            );
        }
        let next_head = c_head;
        let entries = c_head.wrapping_sub(c_head_before) & 0xff;
        let defer = may_defer_classic_doorbell(
            comp_in_flight, true, is_first, cmds.get(ci + 1), drained,
        );
        let coalesce_tx = defer && cmds.get(ci + 1).is_some();
        let rec = ClassicComputeSubmit {
            qinfo_va,
            head: next_head as u16,
            event_id: self.event_id as u8,
            new_queue: is_first,
            entries,
            pipe_id: pipe.qid,
            seq: pipe.submitted,
        };
        let ioctl_coalesce = !coalesce_tx
            && cmds.get(ci + 1).is_none()
            && !db.is_pending()
            && crate::fw::classic_ioctl_coalesce_eligible(
                comp_in_flight_n, is_first, false, classic_rt,
                prior_render_bar.is_some(), cross_bar_count != 0 || fw_waits.has_pending(),
                drained, self.fw.classic_waiter_count(),
            );
        if let Some(mut c_room) = room.take() {
            if ioctl_coalesce {
                match self.fw.enqueue_classic_compute_coalesce(
                    &mut c_room, rec.qinfo_va, rec.head, rec.event_id, rec.entries,
                    rec.pipe_id, rec.seq,
                ) {
                    Ok(crate::fw::ClassicTxCoalesceOutcome::Deferred) => {}
                    Ok(crate::fw::ClassicTxCoalesceOutcome::Enqueued(ch)) => {
                        db.publish_classic(ch, false);
                    }
                    Ok(crate::fw::ClassicTxCoalesceOutcome::EnqueuedPair(..)) => {}
                    Err(e) => self.fw.published_or_lost(Err(e), "compute doorbell refused"),
                }
            } else {
                db.publish_classic_compute(rec, c_room, coalesce_tx, defer);
            }
        }
        let comp_event_id = pipe.event_id;
        pipe.registered = true;
        *manager_freed = match unit {
            Some(k) => self.fw.classic_scs_bind(k, &manager, &fence),
            None => self.fw.classic_base_bind(&manager, &fence),
        };
        if let Some(guard) = classic_guard {
            guard.finish_compute(fence.clone(), &self.stamp_slot, &compute.owner);
        }
        g.published_compute(
            cmd,
            ComputeMark { seq: cmd.cseq, kick: stamp_val, stamp: u64::from(target_stamp), ch: 0 },
        );
        if self.spec.firmware_cross_waits() && fw_waits.has_host_ts() {
            g.foreign_ts_writers.record(fw_waits);
        }
        let visible = cmd.compute.compute_flags
            & uapi::drm_aurora_compute_flags_DRM_AURORA_COMPUTE_VISIBLE_COMPLETION != 0;
        let visible_ok = !self.spec.compute_visible_completion() || visible;
        if self.spec.firmware_cross_waits() && visible_ok && cur_rgen == prep_rgen {
            fence::export_source(
                &fence, g.own_compute.source(&self.stamp_slot, comp_event_id, self.vm.id, cur_rgen),
            );
        }
        if cmd.has_timestamps { g.pending_comp_ts = true; }
        g.last_was_compute = true;
        Ok(ClassicComputeOutcome::Submitted(fence))
    }
    #[inline(never)]
    #[allow(clippy::too_many_arguments)]
    fn submit_sksm_compute<'a>(
        &self, g: &mut QueueInner, db: &mut KickDoorbells<'_>, head: &mut Option<KBox<Deferred>>,
        prepared_ts: &mut KVec<(u32, KBox<TsDropNode>)>, fw_waits: &mut FwWaits, cmd: &DecodedCmd,
        cmds: &[DecodedCmd], ci: usize, stamp_prep: &mut StampPrep, room: &mut Option<RingRoom<'_>>,
        comp_slot: &Arc<StampSlot>, comp_ch: usize, comp_qid: u32, wn: Option<WnClaim<'a>>,
        wn_share: Option<WnShare<'a>>, compute_wn: &mut [SharedWn<'a>; COMPUTE_CHANNELS_MAX],
        prep_rgen: u64, drained: bool, long: bool, has_replay: bool,
    ) -> Result<Fence> {
        let fw_times = g.comp_graph(comp_ch).map_or(FwTimes::None, |sc| {
            if sc.is_m5 { FwTimes::M5Compute([0; 2]) } else { FwTimes::G17pCompute([0; 2]) }
        });
        let parent_retired = comp_slot.in_flight() == 0;
        let mut chan_deps = [(0u32, 0u64, 0u64); COMPUTE_CHANNELS_MAX];
        let mut chan_deps_len = 0;
        let back = cmd.compute.prior_compute;
        if back != 0 {
            for (i, sib) in g.sksm_siblings.iter().enumerate() {
                if sib.slot.in_flight() == 0 { continue; }
                let ch = i + 1;
                let through = g.comp_log.compute_prior(cmd.cseq, back, ch);
                if let CompThrough::At(m) = through {
                    if m.stamp <= sib.slot.retired_lockless() { continue; }
                }
                if let Some((q, ts)) = comp_kick_through(g.last_comp_kick[ch], through) {
                    chan_deps[chan_deps_len] = (q, ts, DEP_COMPLETION);
                    chan_deps_len += 1;
                }
            }
        }
        let (fence, stamp_val) = comp_slot.push_full(stamp_prep, None, fw_times)?;
        let rollback = StampRollback::new(&self.fw, comp_qid, comp_slot, stamp_val);
        let mut comp_prior_render = [None; RENDER_PAIRS_MAX];
        let mut through = [Through::Nothing; RENDER_PAIRS_MAX];
        if let Some(target) = ring::render_target(cmd) {
            let retired_pairs = self.render_retired(g);
            for (pair, (dep, at)) in comp_prior_render.iter_mut()
                .zip(through.iter_mut()).enumerate() {
                if self.render_busy(g, pair) {
                    let found = g.render_log.through(target, pair);
                    if let Through::At(m) = found {
                        if m.stamp <= retired_pairs[pair] { continue; }
                    }
                    *at = found;
                    *dep = fs_kick_through(g.last_fs_kick[pair], *at)
                        .map(|(fqid, fts)| (fqid, fts, DEP_COMPLETION));
                }
            }
        }
        let producer = comp_prior_render.first().copied().flatten()
            .filter(|_| !self.spec.is_m5_family()).and_then(|_| match through.first() {
                Some(Through::At(m)) => { self.render_stamp_slot.pending_fence(m.stamp) }
                _ => self.render_stamp_slot.latest_pending(),
            });
        let sibling_producer = if !self.spec.is_m5_family() && comp_prior_render[1].is_some() {
            g.render_sibling.as_ref().and_then(|sib| match through[1] {
                Through::Nothing => None,
                Through::At(m) => sib.slot.pending_fence(m.stamp),
                Through::Newest => sib.slot.latest_pending(),
            })
        } else { None };
        let shared_comp_seq = g.comp_seq;
        let sc: &mut SksmComputeGraph = g.comp_graph(comp_ch)?;
        let wn_turn = match (wn, wn_share) {
            (Some(claim), _) => WnTurn::Own(claim),
            (None, Some(share)) => WnTurn::Shared(share),
            (None, None) => return Err(ENODEV),
        };
        let sk_room = room.as_mut().ok_or(ENODEV)?;
        let is_m5 = sc.is_m5;
        let SksmPolicy { prio, policy, qos_class, qos_share } = self.policy;
        let qos_slot = sc.ctx.qos_id();
        let scheduler_va = sc.ctx.scheduler_va();
        let is_first = sc.submitted == 0;
        let kick_count = compute_kick_count(is_m5, shared_comp_seq, sc.submitted);
        let dslot = (sc.submitted as usize) % sc.desc_slots;
        let rslot = (sc.submitted as usize) % SKSM_COMP_REC_SLOTS;
        rollback.commit();
        attach_cmd_timestamps(comp_slot, stamp_val, cmd, has_replay, head, prepared_ts);
        let (wn_held, wn_kicks) = wn_turn.commit(
            comp_slot, stamp_val, sc.ctx.cpu(), prep_rgen, cmd.has_timestamps, COMPUTE_WN_KICKS,
        );
        let (wn_word, wn_idx) = (wn_held.word, wn_held.idx);
        compute_wn[comp_ch].open = Some(wn_held);
        let cfg_update = !is_m5 && (is_first || sc.needs_reconfig);
        let emit_cfg = cfg_update || (!is_m5 && sc.needs_steady_cfg);
        sc.needs_reconfig = false;
        sc.needs_steady_cfg = cfg_update;
        let (prev_ts, kick_ts) = self.fw.qid_next_ts(comp_qid);
        comp_slot.set_kick(stamp_val, kick_ts);
        comp_slot.set_ray(stamp_val, long, !is_m5 && cmd.compute_ray.gen1.enabled());
        let parent_ts = sc.kick_parent.take(prev_ts);
        let parent_pipelined = parent_ts == 0 || parent_retired;
        sc.submitted = sc.submitted.wrapping_add(1);
        sc.pool_used = true;
        if let Some(p) = sc.grown_pool.as_mut() { p.fl_gen = sc.fl_gen; }
        let pub_now = shim::coarse_now_ns();
        sc.comp_last_pub_ns = pub_now;
        self.arm_tvb_idle_work(TVB_SHRINK_IDLE_MS);
        let wn_off = 0x4000 + wn_idx * 0x100;
        let work_node_va = sc.ctx.va() + wn_off as u64;
        let desc_off = dslot * SKSM_COMP_DESC_STRIDE;
        let desc_fw_va = sc.descriptors.gpu_va + desc_off as u64;
        let desc_low_va = sc.desc_gva + desc_off as u64;
        let rec_off = rslot * SKSM_COMP_REC_STRIDE;
        let (cfg_cpu, cfg_va) = sc.cfg_record(rslot);
        let pred_va = sc.records.gpu_va + (rec_off + SKSM_COMP_PRED_OFF) as u64;
        let ann_va = sc.records.gpu_va + (rec_off + SKSM_COMP_ANN_OFF) as u64;
        let (ticks_cpu, ts_va) = sc.ticks(rslot);
        if !is_m5 { comp_slot.set_ticks(stamp_val, ticks_cpu.cast_const().cast()); }
        let target_stamp = (stamp_val as u32).wrapping_mul(0x100);
        sc.last_target_stamp = Some(target_stamp);
        let support_va = sc.support.gpu_va;
        // SAFETY: `ctx` is 48 KiB WC, `wn_idx < 63`, and `fl_state + 0` is coherent.
        unsafe {
            publish_sksm_work_node_wc(
                sc.ctx.cpu(), sc.ctx.va(), wn_idx, wn_word, COMPUTE_WN_KICKS, wn_kicks,
            );
            let fp = sc.fl_state.cpu.cast::<u64>();
            let fv = u64::from_le(core::ptr::read_volatile(fp)).wrapping_add(1);
            core::ptr::write_volatile(fp, fv.to_le());
        }
        let j813 = is_m5 && self.spec.is_j813_forms();
        let matrix_ops = is_m5 && (cmd.compute.compute_flags
                & uapi::drm_aurora_compute_flags_DRM_AURORA_COMPUTE_USES_MATRIX) != 0;
        let board = is_m5.then(crate::chip::m5_board);
        let cargs = SksmComputeArgs {
            desc_low_va,
            preempt_gva: sc.preempt_gva,
            operand_gva: sc.operand_gva,
            usage_gva: sc.usage_gva,
            usage_fw_va: sc.usage.gpu_va,
            cdm_base_va: cmd.compute.cdm_ctrl_stream_base,
            cdm_end_va: cmd.compute.cdm_ctrl_stream_end - 4,
            sampler_heap_va: cmd.compute.sampler_heap,
            sampler_count: cmd.compute.sampler_count,
            usc_exec_base: self.usc_exec_base,
            work_state_va: work_node_va,
            work_state_word: wn_word,
            free_list_slot: sc.fl_slot,
            free_list_control_va: sc.fl_ctrl.gpu_va,
            stamp_va: support_va + SKSM_SUPPORT_STAMP_OFF as u64,
            aux_stamp_va: support_va + (SKSM_SUPPORT_STAMP_OFF + 8) as u64,
            status_va: [support_va + 0x310, support_va + 0x318],
            ts_start_va: ts_va,
            ts_end_va: ts_va + 8,
            qid: comp_qid,
            channel_index: comp_ch as u32,
            context_id: self.vm.asid(),
            context_generation: self.vm.asid_generation(),
            kick_ts,
            kick_count,
            parent_pipelined,
            stamp_val: target_stamp,
            num_clusters: self.num_clusters,
            matrix_ops,
            resource_control: if cmd.has_resources {
                cmd.compute_plan.resource_control()
            } else if j813 {
                resources::J813_DEFAULT_RESOURCE_CONTROL
            } else {
                resources::DEFAULT_RESOURCE_CONTROL
            },
            resource_policy: if cmd.has_resources {
                cmd.compute_plan.resource_policy()
            } else if board.is_some_and(|b| b.g17p_regs) {
                resources::G17P_DEFAULT_RESOURCE_POLICY
            } else {
                resources::DEFAULT_RESOURCE_POLICY
            },
            g18_resource_word: if sc.is_hal400 && cmd.has_resources {
                cmd.compute_plan.resource_control()
            } else {
                0
            },
            g18_sma_units: if sc.is_hal400 && cmd.has_resources {
                u64::from(cmd.compute_plan.g18.sma_units)
            } else {
                0
            },
            g17d: is_m5 && crate::chip::m5_board().g17d_forms,
            j813,
            g17p_regs: board.is_some_and(|b| b.g17p_regs),
            ray: cmd.compute_ray,
        };
        let is_v26b123 = sc.is_v26b123;
        let is_hal400 = sc.is_hal400;
        // SAFETY: `desc_off + 0x1020 <= descriptors.size` (`SKSM_COMP_DESC_STRIDE = 0x4000`).
        let (mcache_count, g18_ckpt) = unsafe {
            let dst = core::slice::from_raw_parts_mut(
                sc.descriptors.cpu.add(desc_off),
                if is_hal400 { hal400::COMPUTE_CMD_BYTES } else { 0x1000 },
            );
            if is_m5 {
                let ckpt = cmd::encode_sksm_compute_m5_for(
                    dst, &cargs, is_hal400, self.fw.g18_cores_per_cluster(),
                );
                (None, is_hal400.then_some(ckpt))
            } else if is_v26b123 {
                cmd::encode_sksm_compute_v25f84(dst, &cargs);
                (None, None)
            } else {
                cmd::encode_sksm_compute_g17p(dst, &cargs);
                let mc = if cmd.attachments.count != 0 {
                    cmd::write_sksm_compute_mcache_g17p(
                        dst, self.vm.asid(), &cmd.attachments.ranges[..cmd.attachments.count],
                    )
                } else { None };
                (mc, None)
            }
        };
        let mut comp_deps = [(0u32, 0u64, 0u64);
            RENDER_PAIRS_MAX + COMPUTE_CHANNELS_MAX + FW_WAITS];
        let mut comp_deps_len = 0;
        for dep in comp_prior_render.iter().flatten() {
            comp_deps[comp_deps_len] = *dep;
            comp_deps_len += 1;
        }
        comp_deps[comp_deps_len..comp_deps_len + chan_deps_len]
            .copy_from_slice(&chan_deps[..chan_deps_len]);
        comp_deps_len += chan_deps_len;
        let own_qid = (!is_m5).then_some(comp_qid);
        let fw_taken = fw_waits.take_for_qid(
            true, comp_ch, own_qid, &mut comp_deps[comp_deps_len..],
        );
        comp_deps_len += fw_taken;
        let ke_off = kick_entry_off(kick_ts);
        let j813 = is_m5 && crate::chip::m5_board().j813_forms;
        let g17p_regs = is_m5 && crate::chip::m5_board().g17p_regs;
        // SAFETY: `ke_off + 0x200 <= 0x20000`.
        unsafe {
            let ke = core::slice::from_raw_parts_mut(sc.kick_ring.cpu.add(ke_off), 0x200);
            let deps = &comp_deps[..comp_deps_len];
            let queue_va = sc.graph.gpu_va;
            let asid = self.vm.asid();
            let scs = cmd.compute_ray.scratch();
            if let Some(ckpt) = g18_ckpt {
                cmd::encode_sksm_kick_entry_g18(
                    ke, comp_qid, prio, kick_ts, parent_ts, deps, desc_fw_va, desc_low_va, queue_va,
                    qos_slot, asid, matrix_ops, scs, ckpt,
                );
            } else if is_v26b123 {
                cmd::encode_sksm_kick_entry_v25f84(
                    ke, comp_qid, prio, kick_ts, parent_ts, deps, desc_fw_va, desc_low_va, queue_va,
                    qos_slot, asid, scs,
                );
            } else {
                cmd::encode_sksm_kick_entry_for(
                    ke, comp_qid, prio, kick_ts, parent_ts, parent_pipelined, deps, desc_fw_va,
                    desc_low_va, queue_va, qos_slot, asid, is_m5,
                    is_m5 && crate::chip::m5_board().g17d_forms, j813, g17p_regs, matrix_ops, scs,
                );
            }
            if let Some(count) = mcache_count {
                cmd::set_sksm_kick_entry_mcache(
                    ke, desc_low_va + cmd::G17P_MCACHE_OFFSET as u64, count,
                );
            }
        }
        // SAFETY: `rec_off + 0x840 <= records.size`; `ticks_cpu` has 0x10
        // bytes; `cfg_cpu` has `SKSM_QUEUE_CONFIG_BYTES` (`cfg_record`).
        unsafe {
            let rbase = sc.records.cpu.add(rec_off);
            core::ptr::write_bytes(ticks_cpu, 0, 0x10);
            if is_m5 || emit_cfg {
                let cfg = core::slice::from_raw_parts_mut(cfg_cpu, SKSM_QUEUE_CONFIG_BYTES);
                let install = if is_hal400 { is_first } else { (!is_m5 || j813) && is_first };
                let id_upd = if is_hal400 { is_first || cfg_update } else { is_m5 || cfg_update };
                let ctx_upd = is_hal400 || is_m5 || cfg_update;
                cmd::encode_sksm_queue_config_for(
                    cfg, sc.kick_gva, sc.kick_ring.gpu_va, comp_qid, install, prio, 2, policy,
                    self.vm.asid(), sc.fl_ctrl.gpu_va, sc.fl_gen, sc.fl_slot, scheduler_va,
                    qos_slot, id_upd, sc.owner_pid, 0, u64::MAX, u32::MAX, u32::MAX,
                    (is_m5 && is_first).then_some(prev_ts), ctx_upd, is_hal400,
                );
            }
            let ann = core::slice::from_raw_parts_mut(rbase.add(0x800), 0x40);
            if is_m5 && !j813 {
                cmd::encode_sksm_kick_predecessor(ann, comp_qid, kick_ts);
            } else {
                cmd::encode_sksm_kick_announce(ann, comp_qid, prio, 2, kick_ts);
                if !is_m5 && is_first {
                    let pred = core::slice::from_raw_parts_mut(rbase.add(0x400), 0x40);
                    cmd::encode_sksm_kick_predecessor(pred, comp_qid, parent_ts);
                }
            }
        }
        if !is_m5 {
            if is_first { self.fw.activate_sksm_compute(); }
            if let Some(ref ch) = sc.context_high {
                // SAFETY: `ch.cpu` is 128 KiB coherent DMA memory.
                unsafe {
                    if is_first {
                        let ci = core::slice::from_raw_parts_mut(ch.cpu.add(0x200), 0x200);
                        cmd::encode_sksm_queue_context_item(
                            ci, desc_fw_va, sc.graph.gpu_va, comp_qid,
                        );
                        ch.clean_range(0x200, 0x200);
                    } else {
                        core::ptr::write_volatile(
                            ch.cpu.add(0x210).cast::<u64>(), desc_fw_va.to_le(),
                        );
                        ch.clean_range(0x200, 64);
                    }
                }
            }
        }
        self.fw.sksm_qos_publish(
            comp_slot, stamp_val, &[QosOwner { qid: comp_qid as u8, qos: qos_slot as u8, dm: 2 }],
            scheduler_va, qos_class, qos_share,
        );
        let cur_sleep_epoch = self.fw.sleep_epoch();
        let sleep_reconfig = sc.registered_sleep_epoch != cur_sleep_epoch;
        if sleep_reconfig {
            sc.registered = None;
            sc.registered_sleep_epoch = cur_sleep_epoch;
        }
        if j813 {
            /* J813 common26 reads [config, descriptor, KickAnnounce] on the item ring. */
            sc.append_item(cfg_va);
            sc.append_item(desc_fw_va);
        } else {
            if !is_m5 {
                if is_v26b123 && sc.registered != Some(prio) {
                    db.flush();
                    self.register_mailbox(
                        comp_qid, sc.kick_gva, 2, prio, "compute KSM mailbox register refused",
                    );
                    sc.registered = Some(prio);
                }
                sc.append_item(desc_fw_va);
            }
            if is_m5 || emit_cfg { sc.append_item(cfg_va); }
        }
        sc.append_item(ann_va);
        if !is_m5 && is_first { sc.append_item(pred_va); }
        sc.publish_item_prod();
        sc.rec_item_end[rslot] = Some(sc.item_prod);
        sc.desc_item_end[dslot] = Some(sc.item_prod);
        let m5_host = is_m5 && !j813;
        let ring = if m5_host { 0 } else { 1u8 << prio };
        let next = cmds.get(ci + 1);
        let defer = if !m5_host {
            self.fw.submit_sksm_work_slot(
                sk_room, sc.graph.gpu_va, comp_qid, sc.item_prod as u16,
                sc.started & ring == 0,
            );
            sc.started |= ring;
            if !is_m5 && sc.grown_pool.is_some() { sc.grown_pool_last_pub_ns = pub_now; }
            let busy = !parent_retired && next_shares_split_doorbell(true, next);
            may_defer_doorbell(true, busy, next, false)
        } else {
            self.fw.published_or_lost(
                self.fw.submit_sksm_m5_compute_and_work(
                    sk_room, sc.graph.gpu_va, comp_qid, sc.item_prod as u16,
                    sc.kick_gva, prio, is_first || sleep_reconfig,
                ),
                "M5 compute host port refused",
            );
            self.fw.note_m5_submission_history(1);
            may_defer_doorbell(is_m5, !parent_retired, next, drained)
        };
        db.publish(DoorbellKey { compute: true, dm: 2, prio }, defer);
        g.last_comp_kick[comp_ch] = Some((comp_qid, kick_ts));
        g.published_compute(
            cmd, ComputeMark { seq: cmd.cseq, kick: kick_ts, stamp: stamp_val, ch: comp_ch as u8 },
        );
        if !is_m5 {
            let mut retained_producers: [Option<Fence>; 2] = [None, None];
            if let Some(p) = producer {
                self.render_stamp_slot.note_firmware_consumer(&p);
                comp_slot.set_producer(stamp_val, &p);
                retained_producers[0] = Some(p);
            } else if let Some(pf) = fw_waits.first_foreign_fence(Some(comp_qid)) {
                comp_slot.set_producer(stamp_val, &pf);
                retained_producers[0] = Some(pf);
            }
            if let Some(p) = sibling_producer {
                if let Some(sib) = &g.render_sibling {
                    sib.slot.note_firmware_consumer(&p);
                }
                comp_slot.set_producer(stamp_val, &p);
                let index = usize::from(retained_producers[0].is_some());
                retained_producers[index] = Some(p);
            }
            if let Some(own) = fw_waits.own_fence(comp_qid) {
                comp_slot.note_firmware_consumer(&own);
                comp_slot.set_producer(stamp_val, &own);
                retained_producers[1] = Some(own);
            }
            g.retain(RETAINED_COMPUTE, stamp_val, cmd, retained_producers);
        }
        g.comp_seq += 1;
        g.comp_order[comp_ch] = g.comp_seq;
        if self.spec.firmware_cross_waits() && fw_waits.has_host_ts() {
            g.foreign_ts_writers.record(fw_waits);
        }
        let visible = cmd.compute.compute_flags
        & uapi::drm_aurora_compute_flags_DRM_AURORA_COMPUTE_VISIBLE_COMPLETION != 0;
        let visible_ok = !self.spec.compute_visible_completion() || visible;
        g.comp_visibility[comp_ch].publish(stamp_val, visible_ok);
        if self.spec.firmware_cross_waits() && visible_ok {
            fence::export_source(
                &fence,
                FwSource {
                    qid: comp_qid, ts: kick_ts, render: false, vm: self.vm.id, gen: prep_rgen,
                    has_host_ts: comp_slot.host_timestamps_pending(),
                },
            );
        }
        if cmd.has_timestamps { g.pending_comp_ts = true; }
        g.last_was_compute = true;
        Ok(fence)
    }
    #[inline(never)]
    #[allow(clippy::too_many_arguments)]
    fn submit_classic_render<'a>(
        &'a self, g: &mut QueueInner, db: &mut KickDoorbells<'a>, head: &mut Option<KBox<Deferred>>,
        prepared_ts: &mut KVec<(u32, KBox<TsDropNode>)>, fw_waits: &mut FwWaits, cmd: &DecodedCmd,
        cmds: &[DecodedCmd], ci: usize, stamp_prep: &mut StampPrep, room: &mut Option<RingRoom<'a>>,
        room2: &mut Option<RingRoom<'a>>, classic_render: Option<(ClassicRenderGuard<'_>, u64)>,
        classic_guard: Option<crate::fw::ClassicSubmitGuard<'a>>,
        render_scs: crate::rt::classic::Seeds, is_g15_abi: bool, drained: bool, long: bool,
        has_replay: bool, manager_freed: &mut Option<Arc<crate::vm::ClassicScsFw>>,
    ) -> Result<Fence> {
        let comp_in_flight = self.latest_compute(g).is_some();
        let comp_retired = if comp_in_flight { self.stamp_slot.retired_lockless() } else { 0 };
        let comp_pipe_info = self.classic_compute.as_ref().filter(|_| comp_in_flight)
            .map(|c| (c.lease.user_stamp_va, g.own_compute.target(), c.lease.event_id));
        let (mut rp_guard, prepared_rgen) = classic_render.ok_or(ENODEV)?;
        if room.is_none() || room2.is_none() { return Err(ENODEV); }
        let st = (*rp_guard).as_mut().ok_or(ENODEV)?;
        let pending_renders = st.stamp_slot.in_flight();
        let render_in_flight = pending_renders != 0;
        let active_slots =
            st.pipe.pool.as_deref().map_or(CLASSIC_RENDER_SLOTS, |rp| rp.slot_count());
        let rslot = st.pipe.next_slot % active_slots;
        let fw_times = st.pipe.pool.as_deref().map_or(FwTimes::None, |rp| rp.pass_ticks(rslot));
        let (fence, stamp_val) = st.stamp_slot.push_full(stamp_prep, None, fw_times)?;
        let rollback = StampRollback::new(&self.fw, st.pipe.fs_event_id, &st.stamp_slot, stamp_val);
        let want_scs = render_scs.needed != 0;
        let mode_changed = st.pipe.scs_mode != want_scs;
        let mut scs_guard = if want_scs {
            Some(self.vm.lock_classic_scs_render())
        } else {
            None
        };
        let scs_alloc = match scs_guard.as_mut() {
            Some(g) => Some(g.as_deref_mut().ok_or(ENODEV)?),
            None => None,
        };
        let scs_page = scs_alloc.as_deref().map(Vm::classic_scs_render_page);
        let (acq, reset_changed) = Vm::classic_render_acquire(
            st.pipe.pool.as_deref().ok_or(ENODEV)?, self.vm.id, rslot, prepared_rgen, mode_changed,
            pending_renders == 0, scs_alloc,
        );
        drop(scs_guard);
        st.pipe.scs_mode = want_scs;
        st.stamp_slot.set_ray(stamp_val, long, false);
        rollback.commit();
        attach_cmd_timestamps(&st.stamp_slot, stamp_val, cmd, has_replay, head, prepared_ts);
        if cmd.has_timestamps { self.vm.note_classic_render_ts(); }
        st.last_render_had_initbm = acq.init_buffer;
        if acq.init_buffer { st.stamp_slot.note_initbm(stamp_val, self.fw.classic_initbm_live()); }
        let initbm_live = self.fw.classic_initbm_in_flight();
        let geo = ClassicGeometry::new(
            &cmd.render, acq.heap_gva, self.num_clusters, self.spec.gpu_gen,
        );
        let cl_mode = self.spec.classic_vertex_clustering_mode(shim::classic_vertex_clustering());
        let mut cl = if cmd::classic_cluster_eligible(
            &cmd.render, &geo, is_g15_abi, self.num_clusters, cl_mode,
        ) && acq.ct_gva != 0
            && acq.ct_meta_gva != 0
        {
            cmd::ClassicClusterLayout::new_for(
                &geo, acq.ct_gva, acq.ct_meta_gva, self.num_clusters,
                u64::from(acq.pb_init_blocks) * crate::vm::PB_HEAP_BLOCK_BYTES as u64,
            )
            .filter(|c| c.ct_bytes <= acq.ct_bytes && c.meta_bytes <= acq.ct_meta_bytes)
        } else {
            None
        };
        if let Some(ref c) = cl {
            if let Some(rp) = st.pipe.pool.as_deref() {
                let _ = rp.prepare_ct_meta(rslot, c.meta_bytes);
            }
        }
        let pipe: &mut crate::fw::ClassicRenderPipe = &mut st.pipe;
        if reset_changed {
            pipe.slot_target = [None; CLASSIC_RENDER_SLOTS];
            pipe.tilemaps = ClassicTilemaps::new();
            pipe.tiling = TilingWaits::default();
            pipe.render_template.invalidate_all();
        }
        let ct_wait = if acq.ct_gva != 0 {
            let (offset, owner) = pipe.tilemaps.reserve(
                rslot, pending_renders, cl.as_ref().map_or(0, |c| c.ct_bytes),
            );
            if let Some(layout) = cl.as_mut() {
                layout.ct += offset;
            }
            owner.and_then(|slot| pipe.slot_target[slot])
        } else {
            None
        };
        let rg = &pipe.rgraph;
        let rgc = &pipe.rgraph_cached;
        let rw = &pipe.rwork;
        let mark = RenderMark {
            seq: cmd.rseq, pair: 0, kick: stamp_val, stamp: u64::from(pipe.pair_id),
            initbm: acq.init_buffer,
        };
        let target_stamp = mark.classic_target();
        let is_first_r = !pipe.registered;
        let prev_submitted = pipe.submitted;
        let draw_uuid = self.fw.classic_next_draw_uuid();
        pipe.submitted = pipe.submitted.wrapping_add(1);
        pipe.next_slot = (rslot + 1) % active_slots;
        pipe.last_target = target_stamp;
        pipe.last_rgen = prepared_rgen;
        g.published_render(cmd, mark);
        let rw_off = rslot * CL_R_WORK_SLOT_STRIDE;
        let ta_work_off = rw_off;
        let ta_seq_off = rw_off + 0x2000;
        let ta_bar_off = rw_off + 0x3000;
        let fs_work_off = rw_off + 0x4000;
        let fs_seq_off = rw_off + 0x6000;
        let fs_bar_off = rw_off + 0x7000;
        let rbase = rg.gpu_va;
        let rcbase = rgc.gpu_va;
        let ta_qinfo_va = rcbase + CL_R_TA_QINFO_OFF as u64;
        let fs_qinfo_va = rcbase + CL_R_FS_QINFO_OFF as u64;
        let rrefs = ClassicRenderRefs {
            ta_notifier: rbase + CL_R_TA_NOTIFIER_OFF as u64,
            fs_notifier: rcbase + CL_R_FS_NOTIFIER_OFF as u64,
            qinfo: [ta_qinfo_va, fs_qinfo_va],
            user_stamp: [
                rbase + CL_R_TA_USER_STAMP_OFF as u64, rbase + CL_R_FS_USER_STAMP_OFF as u64,
            ],
            fw_stamp: [rbase + CL_R_TA_FW_STAMP_OFF as u64, rcbase + CL_R_FS_FW_STAMP_OFF as u64],
            uma_mgr: acq.uma_mgr_fw,
            uma_aux: acq.uma_aux_fw,
            uma_gpu: acq.uma_gpu,
            pb_mgr: acq.pb_mgr_fw,
            pb_init_blocks: acq.pb_init_blocks,
            parameter_id: acq.parameter_id,
            activity: [self.fw.classic_ta_activity_va(), self.fw.classic_fs_activity_va()],
            counter: [acq.uma_submitted, acq.uma_submitted - 1],
            uma_submitted: acq.uma_submitted,
            uuid: draw_uuid,
            usc_base: self.usc_exec_base,
            event: [pipe.ta_event_id, pipe.fs_event_id],
            binding_generation: self.vm.binding_generation(),
        };
        let prefs = ClassicPassRefs {
            ta_work: rw.gpu_va + ta_work_off as u64,
            ta_work_gva: pipe.rwork_gva + ta_work_off as u64,
            fs_work: rw.gpu_va + fs_work_off as u64,
            fs_work_gva: pipe.rwork_gva + fs_work_off as u64, ta_seq: rw.gpu_va + ta_seq_off as u64,
            fs_seq: rw.gpu_va + fs_seq_off as u64, scene: acq.scene_fw, tpc_gva: acq.tpc_gva,
            tpc_fw: acq.tpc_fw, tilemap_gva: acq.tilemap_gva, heap_gva: acq.heap_gva,
            scene_user_gva: acq.scene_user_gva, scene_list_gva: acq.scene_list_gva,
            scratch_fw: acq.scratch_fw, pre_gva: acq.pre_gva, aux_gva: acq.aux_gva,
        };
        // SAFETY: `acq.scene_cpu` is 16 KiB; `rw_off + 0x8000 <= CL_R_WORK_TOTAL_BYTES`.
        unsafe {
            let sc = core::slice::from_raw_parts_mut(acq.scene_cpu, 0x800);
            let ta_w = core::slice::from_raw_parts_mut(rw.cpu.add(ta_work_off), 0x940);
            let ta_s = core::slice::from_raw_parts_mut(rw.cpu.add(ta_seq_off), 0x300);
            let fs_w = core::slice::from_raw_parts_mut(rw.cpu.add(fs_work_off), 0xca0);
            let fs_s = core::slice::from_raw_parts_mut(rw.cpu.add(fs_seq_off), 0x380);
            let atts = cmd.attachments.ranges.get(..cmd.attachments.count).unwrap_or(&[]);
            let _ = pipe.render_template.encode(
                rslot, sc, ta_w, ta_s, fs_w, fs_s, is_g15_abi, self.spec.classic_fs_uma_ptc(),
                &rrefs, &prefs, &cmd.render, &geo, cl.as_ref(), self.vm.asid(), target_stamp,
                acq.init_buffer, &cmd.render_ray, atts,
                |off, len| rw.clean_range_nodsb(ta_work_off + off, len),
                |off, len| rw.clean_range_nodsb(ta_seq_off + off, len),
                |off, len| rw.clean_range_nodsb(fs_work_off + off, len),
                |off, len| rw.clean_range_nodsb(fs_seq_off + off, len),
            );
        }
        self.vm.mark_binding_published();
        let (ta_comp_t, frag_comp_t) = ring::render_compute_targets(cmd);
        let ta_comp_bar = ta_comp_t.and_then(|seq| {
            resolve_classic_comp_bar(
                &g.comp_log, seq, comp_in_flight, comp_pipe_info, comp_retired,
            )
        });
        let frag_comp_bar = frag_comp_t.and_then(|seq| {
            resolve_classic_comp_bar(
                &g.comp_log, seq, comp_in_flight, comp_pipe_info, comp_retired,
            )
        });
        let ta_head_before = pipe.ta_head;
        let mut ta_head = ta_head_before;
        let fs_wait = if render_in_flight && prev_submitted > 0 {
            classic_ta_fs_wait(
                &g.render_log, cmd, mark, &mut pipe.tiling, st.stamp_slot.retired_lockless(),
                initbm_live,
            )
        } else { None };
        if let Some(target) = fs_wait {
            // SAFETY: `ta_bar_off + 0x40 <= CL_R_WORK_TOTAL_BYTES`; TA ring has 256 entries.
            unsafe {
                push_classic_barrier(
                    rw, ta_bar_off, rgc, CL_R_TA_RING_OFF, &mut ta_head,
                    rrefs.fw_stamp[1], target, pipe.fs_event_id, target_stamp, initbm_live,
                );
            }
        }
        let mut ta_waited_kick = 0u64;
        if acq.init_buffer && (ta_comp_bar.is_some() || is_g15_abi) {
            let init_bar = if is_g15_abi {
                comp_pipe_info.map(|(va, target, ev)| (va, target, ev, u64::MAX))
            } else {
                ta_comp_bar
            };
            if let Some((va, target, ev, kick)) = init_bar {
                // SAFETY: `ta_bar_off + 0x80 <= CL_R_WORK_TOTAL_BYTES`; TA ring has 256 entries.
                unsafe {
                    push_classic_barrier(
                        rw, ta_bar_off + 0x40, rgc, CL_R_TA_RING_OFF, &mut ta_head,
                        va, target, ev, target_stamp, true,
                    );
                }
                ta_waited_kick = kick;
            }
        }
        if acq.init_buffer {
            // SAFETY: `CL_R_TA_RING_OFF` is a 256-entry ring inside `rgc`.
            unsafe {
                push_classic_ring(rgc, CL_R_TA_RING_OFF, &mut ta_head, acq.scene_fw + 0x300);
            }
        }
        // InitBM orders all prior TAs and a wait for an FS those up to its render.
        // Otherwise only scratch reuse introduces a TA dependency.
        if let Some(target) = classic_ct_wait(ct_wait, fs_wait).filter(|_| !acq.init_buffer) {
            // SAFETY: `ta_bar_off + 0xc0 <= CL_R_WORK_TOTAL_BYTES`; TA ring has 256 entries.
            unsafe {
                push_classic_barrier(
                    rw, ta_bar_off + 0x80, rgc, CL_R_TA_RING_OFF, &mut ta_head,
                    rrefs.fw_stamp[0], target, pipe.ta_event_id, target_stamp,
                    initbm_live,
                );
            }
        }
        if let Some((va, target, ev, kick)) = ta_comp_bar {
            if kick > ta_waited_kick {
                // SAFETY: `ta_bar_off + 0x80 <= CL_R_WORK_TOTAL_BYTES`; TA ring has 256 entries.
                unsafe {
                    push_classic_barrier(
                        rw, ta_bar_off + 0x40, rgc, CL_R_TA_RING_OFF, &mut ta_head,
                        va, target, ev, target_stamp, acq.init_buffer || initbm_live,
                    );
                }
                ta_waited_kick = kick;
            }
        }
        // SAFETY: `CL_R_TA_RING_OFF` lies in `rgc`; threshold & qstate lie inside `rg`.
        unsafe {
            push_classic_ring(rgc, CL_R_TA_RING_OFF, &mut ta_head, prefs.ta_work);
            pipe.ta_head = ta_head;
            core::ptr::write_volatile(
                rg.cpu.add(CL_R_THRESHOLD_OFF).cast::<u32>(), (stamp_val as u32).to_le(),
            );
            core::ptr::write_volatile(
                rg.cpu.add(CL_R_THRESHOLD_OFF + 8).cast::<u32>(), (stamp_val as u32).to_le(),
            );
            shim::dsb_sy();
            core::ptr::write_volatile(
                rg.cpu.add(CL_R_TA_QSTATE_OFF + 0x40).cast::<u32>(), ta_head.to_le(),
            );
        }
        let fs_head_before = pipe.fs_head;
        let mut fs_head = fs_head_before;
        if let Some((va, target, ev, kick)) = frag_comp_bar {
            if kick > ta_waited_kick {
                // SAFETY: `fs_bar_off + 0x40 <= CL_R_WORK_TOTAL_BYTES`; FS ring has 256 entries.
                unsafe {
                    push_classic_barrier(
                        rw, fs_bar_off, rgc, CL_R_FS_RING_OFF, &mut fs_head,
                        va, target, ev, target_stamp, acq.init_buffer || initbm_live,
                    );
                }
            }
        }
        let fs_prior_bar = if render_in_flight && prev_submitted > 0 {
            classic_fs_prior_wait(
                &g.render_log, cmd, mark, fs_wait, st.stamp_slot.retired_lockless(), initbm_live,
            )
        } else { None };
        if let Some(target) = fs_prior_bar {
            // SAFETY: `fs_bar_off + 0x80 <= CL_R_WORK_TOTAL_BYTES`; FS ring has 256 entries.
            unsafe {
                push_classic_barrier(
                    rw, fs_bar_off + 0x40, rgc, CL_R_FS_RING_OFF, &mut fs_head,
                    rrefs.fw_stamp[1], target, pipe.fs_event_id, target_stamp,
                    acq.init_buffer || initbm_live,
                );
            }
        }
        // SAFETY: `CL_R_FS_RING_OFF` lies in `rgc`; `CL_R_FS_QSTATE_OFF` lies in `rg`.
        unsafe {
            push_classic_ring(rgc, CL_R_FS_RING_OFF, &mut fs_head, acq.scene_fw + 0x340);
            push_classic_ring(rgc, CL_R_FS_RING_OFF, &mut fs_head, prefs.fs_work);
            pipe.fs_head = fs_head;
            shim::dsb_sy();
            core::ptr::write_volatile(
                rg.cpu.add(CL_R_FS_QSTATE_OFF + 0x40).cast::<u32>(), fs_head.to_le(),
            );
        }
        let ta_entries = ta_head.wrapping_sub(ta_head_before) & 0xff;
        let fs_entries = fs_head.wrapping_sub(fs_head_before) & 0xff;
        // Coalesce consecutive busy same-pipe Classic render passes inside a kick batch into one
        // FS + TA SubmitRecord, while enqueueing single kicks and batch tails inside `rp_guard`
        // so concurrent queues sharing one VM render pipe never emit TX heads out of order.
        let defer_doorbell = may_defer_classic_doorbell(
            render_in_flight, false, is_first_r, cmds.get(ci + 1), drained,
        );
        let coalesce_tx = defer_doorbell && cmds.get(ci + 1).is_some();
        let rec = ClassicRenderSubmit {
            fs_qinfo_va,
            ta_qinfo_va,
            fs_head: fs_head as u16,
            ta_head: ta_head as u16,
            fs_event_id: pipe.fs_event_id as u8,
            ta_event_id: pipe.ta_event_id as u8,
            new_queue: is_first_r,
            ta_entries,
            fs_entries,
            pair_id: pipe.pair_id,
            seq: pipe.submitted,
        };
        let ioctl_coalesce = !coalesce_tx
            && cmds.get(ci + 1).is_none()
            && !db.is_pending()
            && crate::fw::classic_ioctl_coalesce_eligible(
                pending_renders, is_first_r, acq.init_buffer, false,
                ct_wait.is_some()
                    || ta_comp_bar.is_some()
                    || frag_comp_bar.is_some()
                    || fs_prior_bar.is_some(),
                fw_waits.has_pending(), drained,
                self.fw.classic_waiter_count(),
            );
        if let (Some(mut fs_room), Some(mut ta_room)) = (room.take(), room2.take()) {
            if ioctl_coalesce {
                match self.fw.enqueue_classic_render_coalesce(
                    &mut fs_room, &mut ta_room,
                    rec.fs_qinfo_va, rec.fs_head, rec.fs_event_id,
                    rec.ta_qinfo_va, rec.ta_head, rec.ta_event_id,
                    rec.pair_id, rec.seq, rec.ta_entries, rec.fs_entries,
                ) {
                    Ok(crate::fw::ClassicTxCoalesceOutcome::Deferred) => {}
                    Ok(crate::fw::ClassicTxCoalesceOutcome::EnqueuedPair(fs_ch, ta_ch)) => {
                        db.publish_classic(fs_ch, false);
                        db.publish_classic(ta_ch, false);
                    }
                    Ok(crate::fw::ClassicTxCoalesceOutcome::Enqueued(ch)) => {
                        db.publish_classic(ch, false);
                    }
                    Err(e) => self.fw.published_or_lost(Err(e), "render doorbell refused"),
                }
            } else {
                db.publish_classic_render(
                    rec, fs_room, ta_room, coalesce_tx, defer_doorbell, acq.init_buffer,
                );
            }
        }
        pipe.slot_target[rslot] = Some(target_stamp);
        pipe.slot_ta_head[rslot] = ta_head;
        pipe.slot_fs_head[rslot] = fs_head;
        pipe.registered = true;
        if let Some(page) = scs_page.as_ref() {
            *manager_freed = pipe.scs_bound.bind(page, &fence);
        }
        if !self.fw.is_healthy() { st.stamp_slot.abort_all(EIO); }
        drop(rp_guard);
        if let Some(guard) = classic_guard {
            guard.finish_render(fence.clone(), acq.init_buffer);
        }
        if cmd.has_timestamps { g.pending_render_ts = true; }
        g.last_was_compute = false;
        Ok(fence)
    }
    #[inline(never)]
    #[allow(clippy::too_many_arguments)]
    fn submit_sksm_render<'a>(
        &self, g: &mut QueueInner, db: &mut KickDoorbells<'_>, head: &mut Option<KBox<Deferred>>,
        prepared_ts: &mut KVec<(u32, KBox<TsDropNode>)>, fw_waits: &mut FwWaits,
        cmd: &DecodedCmd, cmds: &[DecodedCmd], ci: usize,
        stamp_prep: &mut StampPrep, room: &mut Option<RingRoom<'_>>,
        room2: &mut Option<RingRoom<'_>>, rend_slot: &Arc<StampSlot>, rend_pair: usize,
        wn: Option<WnClaim<'a>>, wn_share: Option<WnShare<'a>>,
        render_wn: &mut [SharedWn<'a>; RENDER_PAIRS_MAX],
        render_power: &mut Option<crate::fw::RenderPowerHold<'_>>,
        render_layout: Option<SksmTargetLayout>, mesh_storage: u64, prep_rgen: u64, drained: bool,
        long: bool, has_replay: bool,
    ) -> Result<Fence> {
        let (fs_qid, fw_times) = g.render_graph(rend_pair).map_or((u32::MAX, FwTimes::None), |sr| {
            let rslot = (sr.submitted as usize) % SKSM_RENDER_REC_SLOTS;
            let at = rslot * SKSM_RENDER_REC_STRIDE + SKSM_REC_TS_OFF;
            // SAFETY: `at + 0x20 <= records.size`.
            let p = unsafe { sr.records.cpu.add(at) }.cast::<u64>();
            (sr.fs_qid, if sr.is_m5 { FwTimes::M5Render(p) } else { FwTimes::G17pRender(p) })
        });
        let rend_in_flight = rend_slot.in_flight();
        let rend_busy = rend_in_flight > 0;
        let batch_renders = cmds.iter().filter(|c| {
                c.pkt_type == uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER as u16
            }).count().min(u16::MAX as usize) as u16;
        let render_backlog = g.backlog[LANE_RENDER].len();
        let (fence, stamp_val) = rend_slot.push_full(stamp_prep, None, fw_times)?;
        let rollback = StampRollback::new(&self.fw, fs_qid, rend_slot, stamp_val);
        #[inline(never)]
        #[allow(clippy::too_many_arguments)]
        fn collect_sksm_render_comp_deps(
            q: &Queue, g: &QueueInner, cmd: &DecodedCmd, is_m5_pre: bool, other_busy: bool,
            ta_comp_deps: &mut [(u32, u64, u64); COMPUTE_CHANNELS_MAX],
            fs_comp_deps: &mut [(u32, u64, u64); COMPUTE_CHANNELS_MAX],
        ) -> (Option<Fence>, usize, usize) {
            let mut prior_comp_kicks = [None; COMPUTE_CHANNELS_MAX];
            if q.stamp_slot.in_flight() > 0 { prior_comp_kicks[0] = g.last_comp_kick[0]; }
            for (ch, sib) in g.sksm_siblings.iter().enumerate() {
                if sib.slot.in_flight() > 0 { prior_comp_kicks[ch + 1] = g.last_comp_kick[ch + 1]; }
            }
            let (ta_comp_target, frag_comp_target) = ring::render_compute_targets(cmd);
            let producer = (!is_m5_pre).then(|| ta_comp_target.max(frag_comp_target))
                .flatten().filter(|_| prior_comp_kicks[0].is_some())
                .and_then(|t| match g.comp_log.through(t, 0) {
                    CompThrough::Nothing => None,
                    CompThrough::At(m) => q.stamp_slot.pending_fence(m.stamp),
                    CompThrough::Newest => q.stamp_slot.latest_pending(),
                });
            let comp_dep_class = render_wait_on_compute_class(is_m5_pre);
            let (ta_comp_n, fs_comp_n) = resolve_render_compute_deps(
                &g.comp_log, &prior_comp_kicks, ta_comp_target, frag_comp_target,
                promote_frag_compute_to_ta(is_m5_pre, q.render_pairs, other_busy),
                comp_dep_class, ta_comp_deps, fs_comp_deps,
            );
            (producer, ta_comp_n, fs_comp_n)
        }
        let other_pair = 1 - rend_pair;
        let other_busy = self.render_busy(g, other_pair);
        let is_m5_pre = self.spec.is_m5_family();
        let mut ta_comp_deps = [(0u32, 0u64, 0u64); COMPUTE_CHANNELS_MAX];
        let mut fs_comp_deps = [(0u32, 0u64, 0u64); COMPUTE_CHANNELS_MAX];
        let (producer, ta_comp_n, fs_comp_n) = collect_sksm_render_comp_deps(
            self, g, cmd, is_m5_pre, other_busy, &mut ta_comp_deps, &mut fs_comp_deps,
        );
        let mut other_fs_kick = if other_busy { g.last_fs_kick[other_pair] } else { None };
        let paired_hal200 = !self.spec.is_m5_family() && g.render_live.is_some();
        #[inline(never)]
        #[allow(clippy::too_many_arguments)]
        fn resolve_render_hazards(
            q: &Queue, g: &mut QueueInner, cmd: &DecodedCmd, rend_pair: usize, other_pair: usize,
            other_busy: bool, paired_hal200: bool, retired: u64, stamp_val: u64,
            other_fs_kick: &mut Option<(u32, u64)>, other_stamp: &mut Option<u64>,
        ) -> [Option<(u32, u64)>; RENDER_PAIRS_MAX] {
            let mut hazards = [None; RENDER_PAIRS_MAX];
            if g.render_live.is_none() {
                g.render_scratch_fp_valid = false;
                return hazards;
            }
            let Some(mut fp) = g.render_scratch_fp.take() else {
                return hazards;
            };
            let has_fp = if g.render_scratch_fp_valid {
                true
            } else if cmd.attachments.count != 0 {
                fp.fill_in_vm(cmd, &q.vm);
                true
            } else if paired_hal200 {
                fp.fill_empty(cmd.attachments);
                true
            } else {
                false
            };
            g.render_scratch_fp_valid = has_fp;
            if has_fp {
                if let Some(live) = g.render_live.as_ref() {
                    if paired_hal200 {
                        let prefix = render_prefix_target(cmd);
                        let retired_pairs = q.render_retired(g);
                        let depth = render_depth(false, q.render_pairs);
                        for (p, pair) in live.chunks_exact(depth).enumerate() {
                            if let Some((kick, stamp)) =
                                hal200_fragment_wait(pair, retired_pairs[p], prefix, &fp)
                            {
                                hazards[p] = Some(kick);
                                if p == other_pair { *other_stamp = Some(stamp); }
                            }
                        }
                    } else if !render_covered(cmd) {
                        let depth = render_depth(true, q.render_pairs);
                        let start = rend_pair * depth;
                        hazards[rend_pair] = prior_fragment(
                            &live[start..start + depth], &fp, retired, stamp_val,
                            q.render_pairs == 1,
                        );
                        if other_busy {
                            hazards[other_pair] = q.render_overlap(g, &fp, Some(other_pair), 0)
                                .map(|(_, kick, _)| kick);
                        }
                    } else if let Some(target) = cross_pair_prior(cmd, true) {
                        if q.spec.is_m5_family() {
                            hazards[rend_pair] = q.render_overlap(g, &fp, Some(rend_pair), target)
                                .map(|(_, kick, _)| kick);
                        }
                        if other_busy {
                            let overlap = q.render_overlap(g, &fp, Some(other_pair), target)
                                .map(|(_, kick, _)| kick);
                            *other_fs_kick = g.render_log.render_wait(
                                target, other_pair, *other_fs_kick, overlap,
                            );
                        }
                    }
                }
            }
            g.render_scratch_fp = Some(fp);
            hazards
        }
        let mut other_stamp = None;
        let hazards = resolve_render_hazards(
            self, g, cmd, rend_pair, other_pair, other_busy, paired_hal200,
            rend_slot.retired_lockless(), stamp_val, &mut other_fs_kick, &mut other_stamp,
        );
        let (ta_log_through, frag_log_through) = if is_m5_pre {
            (
                same_pair_log_through(
                    &g.render_log, cmd.rseq, cmd.render.ta_prior_render, rend_pair,
                ),
                same_pair_log_through(
                    &g.render_log, cmd.rseq, cmd.render.frag_prior_render, rend_pair,
                ),
            )
        } else if paired_hal200 {
            // `hazards` holds the waits of both stages.
            (Through::Nothing, Through::Newest)
        } else {
            let retired = rend_slot.retired_lockless();
            (hal200_ta_through(&g.render_log, cmd, rend_pair, retired), Through::Newest)
        };
        let sr: &mut SksmRenderGraph = g.render_graph(rend_pair)?;
        let wn_turn = match (wn, wn_share) {
            (Some(claim), _) => WnTurn::Own(claim),
            (None, Some(share)) => WnTurn::Shared(share),
            (None, None) => return Err(ENODEV),
        };
        let (ta_ids, fs_ids) = cmd::render_object_ids(sr.obj_pred).ok_or(EOVERFLOW)?;
        let sk_room = room.as_mut().ok_or(ENODEV)?;
        let is_m5 = sr.is_m5;
        let is_v26b123 = sr.is_v26b123;
        let is_hal400 = sr.is_hal400;
        let g17d = is_m5 && crate::chip::m5_board().g17d_forms;
        let j813 = is_m5 && self.spec.is_j813_forms();
        let m5_host = is_m5 && !j813;
        let SksmPolicy { prio, qos_class: row_qos_class, qos_share, .. } = self.policy;
        let qos_slot = sr.ctx.qos_id();
        let scheduler_va = sr.ctx.scheduler_va();
        let pb_va = sr.pb_graph.gpu_va;
        let bulk = sr.bulk.as_ref().ok_or(ENODEV)?;
        let layout = render_layout.ok_or(EINVAL)?;
        let ta_room = if sksm_render_uses_shared_work_ring(is_m5) {
            None
        } else {
            Some(room2.as_mut().ok_or(ENODEV)?)
        };
        let (state_cpu, state_gva) = (bulk.state_obj.cpu, bulk.state_obj.gpu_va);
        let ordinal = sr.submitted;
        let is_first = ordinal == 0;
        let rslot = (ordinal as usize) % sksm_render_slots(is_m5);
        let (rec_gva, rec_cpu, bytes) = sr.records_in_use(bulk);
        let clear = layout.clear_range(is_m5, rslot, sr.targets.stride() as usize, bytes)
            .ok_or(ERANGE)?;
        let render_meta = sr.targets.render_meta(rslot)?;
        let render_w = cmd.render.width_px.max(1);
        let render_h = cmd.render.height_px.max(1);
        if is_hal400 && !hal400::deflake_dims_valid(render_w, render_h) {
            return Err(EINVAL);
        }
        let rec_slot = (ordinal as usize) % SKSM_RENDER_REC_SLOTS;
        if render_power.is_some() { self.fw.sksm_render_powered()?; }
        rollback.commit();
        if crate::fw::sksm_idle_render_freelist_release(self.spec)
            && self.fw.claim_idle_fl_slot(sr.slot_id).is_some()
        {
            sr.fl_gen = next_freelist_gen(sr.fl_gen);
        }
        if !sr.tvb_published { sr.publish_tvb(&self.vm); sr.tvb_published = true; }
        let pub_now = shim::coarse_now_ns();
        sr.tvb_last_pub_ns = pub_now;
        self.arm_tvb_idle_work(TVB_SHRINK_IDLE_MS);
        attach_cmd_timestamps(rend_slot, stamp_val, cmd, has_replay, head, prepared_ts);
        let (wn_held, wn_kicks) = wn_turn.commit(
            rend_slot, stamp_val, sr.ctx.cpu(), prep_rgen, cmd.has_timestamps, RENDER_WN_KICKS,
        );
        let (wn_word, wn_idx) = (wn_held.word, wn_held.idx);
        render_wn[rend_pair].open = Some(wn_held);
        let cfg_update = sksm_render_cfg_identity_update(is_first, sr.needs_reconfig);
        let emit_cfg = j813 || (!is_m5 && cfg_update);
        sr.needs_reconfig = false;
        let (prev_ts, kick_ts) = self.fw.qid_next_ts(sr.ta_qid);
        let _ = self.fw.qid_next_ts(sr.fs_qid);
        rend_slot.set_kick(stamp_val, kick_ts);
        rend_slot.set_ray(stamp_val, long, false);
        let ancestor = (ordinal > 0).then(|| prev_ts.wrapping_sub(1) & ((1u64 << 40) - 1));
        let pass_seq = (kick_ts & 0xff) as u8;
        sr.submitted = sr.submitted.wrapping_add(1);
        sr.plan_pool_used = true;
        if let Some(p) = sr.plan_pool.as_mut() { p.fl_gen = sr.fl_gen; }
        sr.plan_pool_last_pub_ns = pub_now;
        let wn_off = 0x4000 + wn_idx * 0x100;
        let kick_record_va = sr.ctx.va() + wn_off as u64;
        let desc_off = rslot * SKSM_RENDER_DESC_STRIDE;
        let ta_desc_fw_va = sr.descriptors.gpu_va + desc_off as u64;
        let ta_desc_low_va = sr.desc_gva + desc_off as u64;
        let fs_desc_fw_va = ta_desc_fw_va + 0x4000;
        let fs_desc_low_va = ta_desc_low_va + 0x4000;
        let rec_off = rec_slot * SKSM_RENDER_REC_STRIDE;
        let ta_cfg_va = sr.records.gpu_va + rec_off as u64;
        let fs_cfg_va = sr.records.gpu_va + (rec_off + 0x100) as u64;
        let ta_ann_va = sr.records.gpu_va + (rec_off + 0x200) as u64;
        let fs_ann_va = sr.records.gpu_va + (rec_off + 0x300) as u64;
        let ts_va = sr.records.gpu_va + (rec_off + SKSM_REC_TS_OFF) as u64;
        let pb_counter_off: usize = if is_m5 { 0x200 } else { 0x28000 };
        let target_stamp = (stamp_val as u32).wrapping_mul(0x100);
        sr.last_target_stamp = Some(target_stamp);
        let prev_target = target_stamp.wrapping_sub(0x100);
        let busy = |support: &FwObj| {
            // SAFETY: the graph pins both support pages through publication.
            let raw = unsafe {
                core::ptr::read_volatile(support.cpu.add(SKSM_SUPPORT_STAMP_OFF).cast::<u32>())
            };
            !crate::target::stamp_passed(u32::from_le(raw), prev_target, is_m5)
        };
        let fragment_busy = ordinal > 0 && busy(&sr.fs_support);
        let m5_order = if is_m5 {
            m5_same_pair_order(
                ordinal, prev_ts, fragment_busy, cmd.render.ta_prior_render,
                cmd.render.frag_prior_render, hazards[rend_pair].is_some(), ta_log_through,
                frag_log_through, rend_slot.retired_lockless(),
            )
        } else {
            M5SamePairOrder {
                ta_wait_ts: if paired_hal200 || ordinal == 0 { None } else {
                    hal200_ta_fs_wait(
                        cmd, ta_log_through, &mut sr.tiling,
                        (prev_ts, stamp_val.saturating_sub(1)), rend_slot.retired_lockless(),
                    )
                },
                skip_same_pair_hazard_ta: false, fs_parent_class: 3, fs_aux_control: 3,
            }
        };
        let m5_pair_busy = is_m5 && fragment_busy && busy(&sr.ta_support);
        #[inline(never)]
        #[allow(clippy::too_many_arguments)]
        fn encode_render_descriptors(
            q: &Queue, sr: &mut SksmRenderGraph, cmd: &DecodedCmd, rend_pair: usize,
            ta_desc_low_va: u64, fs_desc_low_va: u64, target_stamp: u32, ordinal: u64,
            kick_ts: u64, pass_seq: u8, pb_va: u64, kick_record_va: u64, ts_va: u64,
            state_cpu: *mut u8, state_gva: u64, rec_gva: u64, rec_cpu: *mut u8,
            layout: &SksmTargetLayout, clear: core::ops::Range<usize>,
            render_meta: Option<(u64, *mut u8)>, render_w: u32, render_h: u32,
            fragment_busy: bool, fs_aux_control: u64, rend_in_flight: usize,
            batch_renders: u16, render_backlog: usize, wn_word: u32, ta_ids: u64,
            fs_ids: u64, g17d: bool, j813: bool, mesh_storage: u64, desc_off: usize,
            rslot: usize,
        ) -> (cmd::KickSlots, cmd::KickSlots) {
            let is_m5 = sr.is_m5;
            let is_hal400 = sr.is_hal400;
            let is_v26b123 = sr.is_v26b123;
            let num_clusters: u32 = q.num_clusters;
            let state_off = rslot * sksm_state_slot_stride(is_hal400);
            let (ta_page, fs_page, aux_page) =
                sksm_state_pages_for(is_m5, is_hal400, num_clusters);
            let deflake_va = sr.state_gva + state_off as u64;
            let ta_status_va = deflake_va + ta_page as u64;
            let [ta_usage_fw_va, fs_usage_fw_va] = if is_m5 {
                let (off, usage) = m5_render_usage(sr.ta_support.gpu_va, rslot);
                // SAFETY: rslot owns this pair within the support page until
                // retirement. The ring publish orders these WC stores.
                unsafe { core::ptr::write_bytes(sr.ta_support.cpu.add(off), 0, 2 * M5_USAGE_BYTES); }
                usage
            } else { [0; 2] };
            let fs_status_va = deflake_va + fs_page as u64;
            let fs_status_fw_va = state_gva + (state_off + fs_page) as u64;
            let aux_fb_va = deflake_va + aux_page as u64;
            // SAFETY: offsets lie inside `sksm_state_slot_stride(is_hal400)` of `state_obj`.
            unsafe {
                core::ptr::write_bytes(state_cpu.add(state_off + ta_page), 0, 64);
                core::ptr::write_bytes(state_cpu.add(state_off + fs_page), 0, 64);
                let zero_deflake = sr.aux_fb_dirty[rslot];
                if zero_deflake {
                    let aux_bytes = if is_hal400 { hal400::AUX_FB_BYTES } else { 0x8000 };
                    core::ptr::write_bytes(state_cpu.add(state_off + aux_page), 0, aux_bytes);
                    sr.aux_fb_dirty[rslot] = false;
                }
                if is_hal400 {
                    let deflake = core::slice::from_raw_parts_mut(
                        state_cpu.add(state_off), hal400::DEFLAKE_BYTES,
                    );
                    let _ = hal400::write_deflake_viewport(deflake, render_w, render_h, zero_deflake);
                } else if !is_m5 && !is_v26b123 {
                    let vp = core::slice::from_raw_parts_mut(
                        state_cpu.add(state_off + 0x900), 0x28,
                    );
                    cmd::encode_sksm_viewport(vp, render_w, render_h, 0x0c00);
                } else if num_clusters <= 4 {
                    let vp_off = if num_clusters == 4 { 0x1000 } else { 0x9c0 };
                    let vp = core::slice::from_raw_parts_mut(
                        state_cpu.add(state_off + vp_off), 0x28,
                    );
                    cmd::encode_sksm_viewport(vp, render_w, render_h, 0x3000);
                }
            }
            let scene_idx = if is_m5 {
                SKSM_PB_FIRST_SCENE + ((ordinal as usize) % (SKSM_PB_SCENES - SKSM_PB_FIRST_SCENE))
            } else { SKSM_PB_FIRST_SCENE + rslot };
            let scene_table_off: usize = if is_m5 { 0x400 } else { 0x38000 };
            let scene_off = scene_table_off + scene_idx * cmd::SKSM_PB_SCENE_BYTES;
            // SAFETY: `scene_off + SKSM_PB_SCENE_BYTES` and `0x0c` lie inside `pb_graph`,
            // and `scene_idx` is retired and exclusively owned until ring publication.
            unsafe {
                let scene = &mut *sr
                    .pb_graph
                    .cpu
                    .add(scene_off)
                    .cast::<[u8; cmd::SKSM_PB_SCENE_BYTES]>();
                cmd::reset_sksm_pb_scene(scene, 1);
                core::ptr::write_volatile(sr.pb_graph.cpu.add(0x0c).cast::<u32>(), sr.pb_slot.to_le());
            }
            let scene_va = pb_va + (scene_off as u64);
            let scene_end_va = pb_va + (scene_table_off as u64) + (SKSM_PB_SCENES as u64) * 0x80;
            let (scratch_slots, scratch_stride, metric_stride) = if is_m5 {
                (SKSM_PB_SCENES, 64usize, 64usize)
            } else { (0x24usize, 0x20usize, 4usize) };
            let (pm_scratch, pm_metric) = cmd::sksm_scene_registers(
                is_m5, scene_idx, sr.pb_scratch_gva, sr.metrics_client_gva, scratch_slots,
                scratch_stride, metric_stride,
            );
            let (tilemap_va, layermeta_va, heapmeta_va) = {
                let base_va = rec_gva + clear.start as u64;
                // SAFETY: clear_range checked the slot and backing before commit.
                // Publication orders the WC stores with the commands.
                unsafe { core::ptr::write_bytes(rec_cpu.add(clear.start), 0, clear.len()) };
                (base_va, base_va + layout.layer_off, base_va + layout.heap_off)
            };
            let tpc_size = layout.tpc;
            let tpc_va = sr.tpc_in_use();
            // Clustered tiling expects zeroed clustering metadata: give this render its slot's copy,
            // zeroed as its record is, never one an earlier or still-running render of the target
            // wrote. The render window (`render_depth`, the 32 slots) has retired the slot's
            // previous render before this one is submitted.
            if let Some((_, cpu)) = render_meta {
                // SAFETY: `render_meta` checked the slot lies in the copies' kernel mapping.
                // Publication orders the WC stores with the commands.
                unsafe { core::ptr::write_bytes(cpu, 0, crate::target::META_SLOT_BYTES as usize) };
            }
            let gtp_va = sr.targets.geometry()
                .gtp_va_with_meta(tpc_va, sr.has_gtp, render_meta.map(|(gva, _)| gva));
            let (sgx_2104, sgx_210c) = q.fw.sgx_render_hw_ids();
            let rargs = SksmRenderArgs {
                pkt: &cmd.render,
                usc_exec_base: q.usc_exec_base,
                context_id: q.vm.asid(),
                context_generation: q.vm.asid_generation(),
                ta_qid: sr.ta_qid,
                render_channel: rend_pair as u32,
                fs_qid: sr.fs_qid,
                ta_desc_low_va,
                fs_desc_low_va,
                ta_stamp_va: sr.ta_support.gpu_va + SKSM_SUPPORT_STAMP_OFF as u64,
                ta_aux_stamp_va: sr.ta_support.gpu_va + (SKSM_SUPPORT_STAMP_OFF + 8) as u64,
                fs_stamp_va: sr.fs_support.gpu_va + SKSM_SUPPORT_STAMP_OFF as u64,
                fs_aux_stamp_va: sr.fs_support.gpu_va + (SKSM_SUPPORT_STAMP_OFF + 8) as u64,
                stamp_val: target_stamp,
                ordinal,
                ta_kick_ts: kick_ts,
                fs_kick_ts: kick_ts,
                pass_seq,
                pb_slot: sr.pb_slot,
                cluster_affinity: sr.cluster_affinity,
                pb_va,
                scene_va,
                scene_end_va,
                pm_scratch,
                pm_metric,
                fl_slot: sr.fl_slot,
                fl_ctrl_va: sr.fl_ctrl.gpu_va,
                kick_record_va,
                tilemap_va,
                heapmeta_va,
                layermeta_va,
                tpc_va,
                tpc_size,
                gtp_va,
                deflake_va,
                ta_status_va,
                ta_usage_fw_va,
                fs_status_va,
                fs_status_fw_va,
                fs_usage_fw_va,
                aux_fb_va,
                timestamp_va: ts_va,
                sgx_2104,
                sgx_210c,
                num_clusters,
                fragment_busy,
                fs_aux_control,
                ta_notify: if is_m5 { true } else {
                    cmd::ta_notify_for_depth(
                        ordinal, rend_in_flight, batch_renders, render_backlog,
                        sksm_render_slots(false),
                    )
                },
                work_state_word: wn_word,
                ta_ids,
                fs_ids,
                stages: if cmd.has_resources { cmd.render_plan.stages } else {
                    resources::RENDER_DEFAULT_STAGES
                },
                g17d,
                j813,
                g17p_regs: is_m5 && crate::chip::m5_board().g17p_regs,
                g18_has_resources: is_hal400 && cmd.has_resources,
                mesh_class: if cmd.has_resources { cmd.render_plan.mesh_class } else {
                    resources::MESH_CLASS_NONE
                },
                mesh_storage,
                ray: cmd.render_ray,
            };
            // SAFETY: the slot is host-owned until publication. TA occupies at most
            // 0x1000 bytes, FS at most 0x3000 at +0x4000, within the 0x8000-byte slot.
            unsafe {
                let ta = sr.descriptors.cpu.add(desc_off);
                let fs = ta.add(template::FRAGMENT_OFFSET);
                if let Some(tpl) = sr.template.as_deref_mut() {
                    let fs = &mut *fs.cast::<[u8; template::FRAGMENT_BYTES]>();
                    if is_m5 {
                        let ta = &mut *ta.cast::<[u8; template::TA_BYTES]>();
                        template::encode(ta, fs, rslot, &rargs, tpl).0
                    } else {
                        let ta = &mut *ta.cast::<[u8; template::G17P_TA_BYTES]>();
                        template::encode_g17p(ta, fs, rslot, &rargs, tpl).0
                    }
                } else {
                    let ta = core::slice::from_raw_parts_mut(ta, 0x1000);
                    let fs = core::slice::from_raw_parts_mut(fs, 0x3000);
                    if is_hal400 {
                        cmd::encode_sksm_render_m5_for(ta, fs, &rargs, true)
                    } else if is_v26b123 {
                        let ta_mode_1 = q.num_clusters >= 4 && q.num_cores > 32;
                        cmd::encode_sksm_render_v25g83_with(ta, fs, &rargs, ta_mode_1)
                    } else { cmd::encode_sksm_render_g17p(ta, fs, &rargs) }
                }
            }
        }
        let (ta_rce, fs_rce) = encode_render_descriptors(
            self, sr, cmd, rend_pair, ta_desc_low_va, fs_desc_low_va, target_stamp, ordinal,
            kick_ts, pass_seq, pb_va, kick_record_va, ts_va, state_cpu, state_gva, rec_gva,
            rec_cpu, &layout, clear, render_meta, render_w, render_h, fragment_busy,
            if j813 { 0 } else { m5_order.fs_aux_control }, rend_in_flight, batch_renders,
            render_backlog, wn_word, ta_ids, fs_ids, g17d, j813, mesh_storage, desc_off, rslot,
        );
        let init_bm_va = sr.records.gpu_va + (rec_off + 0x400) as u64;
        let emit_init_bm = is_v26b123 && !sr.pb_initialized;
        let prev_seed = prev_ts | (u64::from(pass_seq.wrapping_sub(1)) << 40);
        #[inline(never)]
        #[allow(clippy::too_many_arguments)]
        fn encode_sksm_render_records(
            q: &Queue, sr: &SksmRenderGraph, rec_off: usize, pb_va: u64, target_stamp: u32,
            emit_init_bm: bool, emit_cfg: bool, is_first: bool, cfg_update: bool,
            prev_seed: u64, m5_host: bool, prio: u8, kick_ts: u64,
        ) {
            // SAFETY: `rec_off + SKSM_REC_TS_OFF + 0x20 <= records.size`.
            unsafe {
                let rbase = sr.records.cpu.add(rec_off);
                core::ptr::write_bytes(rbase.add(SKSM_REC_TS_OFF), 0, 0x20);
                if emit_init_bm {
                    let init_bm = core::slice::from_raw_parts_mut(rbase.add(0x400), 0x18);
                    cmd::encode_sksm_init_buffer_manager(
                        init_bm, q.vm.asid(), sr.pb_slot, pb_va, target_stamp,
                    );
                }
                if emit_cfg {
                    let cfg = core::slice::from_raw_parts_mut(rbase, 0x1c0);
                    q.encode_render_configs(
                        sr, cfg, is_first, cfg_update, cfg_update.then_some([prev_seed; 2]),
                    );
                }
                let ta = core::slice::from_raw_parts_mut(rbase.add(0x200), 0x40);
                let fs = core::slice::from_raw_parts_mut(rbase.add(0x300), 0x40);
                if m5_host {
                    cmd::encode_sksm_kick_predecessor(ta, sr.ta_qid, kick_ts);
                    cmd::encode_sksm_kick_predecessor(fs, sr.fs_qid, kick_ts);
                } else {
                    cmd::encode_sksm_kick_announce(ta, sr.ta_qid, prio, 0, kick_ts);
                    cmd::encode_sksm_kick_announce(fs, sr.fs_qid, prio, 1, kick_ts);
                }
            }
        }
        encode_sksm_render_records(
            self, sr, rec_off, pb_va, target_stamp, emit_init_bm, emit_cfg, is_first,
            cfg_update, prev_seed, m5_host, prio, kick_ts,
        );
        let ke_off = kick_entry_off(kick_ts);
        // The paired HAL200 plan already contains both explicit and implicit waits.
        let prior_render = if is_m5 { render_covered(cmd) } else {
            !paired_hal200 && cmd.render.ta_prior_render != 0
        };
        #[inline(never)]
        #[allow(clippy::too_many_arguments)]
        fn encode_sksm_render_ta_kick(
            sr: &SksmRenderGraph, fw_waits: &mut FwWaits, rend_pair: usize,
            m5_order: &M5SamePairOrder, prior_render: bool, other_fs_kick: Option<(u32, u64)>,
            hazards: &[Option<(u32, u64)>; RENDER_PAIRS_MAX], ta_comp_deps: &[(u32, u64, u64)],
            j813: bool, g17d: bool, prio: u8, kick_ts: u64, prev_ts: u64,
            ke_off: usize, ta_desc_fw_va: u64, ta_desc_low_va: u64, qos_slot: u32,
            ta_rce: cmd::KickSlots, ray_scratch: bool, last: u64,
        ) {
            let is_m5 = sr.is_m5;
            let mut ta_deps = [(0u32, 0u64, 0u64);
                1 + RENDER_PAIRS_MAX + COMPUTE_CHANNELS_MAX + FW_WAITS];
            let mut ta_deps_len = 0usize;
            if let Some(wait_ts) = m5_order.ta_wait_ts {
                ta_deps[ta_deps_len] = (sr.fs_qid, wait_ts, 2u64);
                ta_deps_len += 1;
            }
            if let (true, Some((oqid, ots))) = (prior_render, other_fs_kick) {
                ta_deps[ta_deps_len] = (oqid, ots, 2u64);
                ta_deps_len += 1;
            }
            for (pair_i, &hazard) in hazards.iter().enumerate() {
                if let Some((hqid, hts)) = hazard {
                    if !(m5_order.skip_same_pair_hazard_ta && pair_i == rend_pair) {
                        ta_deps[ta_deps_len] = (hqid, hts, 2u64);
                        ta_deps_len += 1;
                    }
                }
            }
            for dep in ta_comp_deps {
                ta_deps[ta_deps_len] = *dep;
                ta_deps_len += 1;
            }
            let fw_taken = fw_waits.take(false, rend_pair, &mut ta_deps[ta_deps_len..]);
            ta_deps_len += fw_taken;
            if j813 {
                /*
                 * J813 common26: every TA/3D wait takes class 1, except
                 * cross-pair TA wait (class 2).
                 */
                for dep in &mut ta_deps[..ta_deps_len] {
                    dep.2 = 1;
                }
                if last != 0 {
                    let lqid = (last >> 40) as u32;
                    let lts = last & ((1u64 << 40) - 1);
                    if lqid != sr.fs_qid && lqid != sr.ta_qid {
                        if let Some(slot) = (0..ta_deps_len).find(|&i| ta_deps[i].0 == lqid) {
                            if lts.wrapping_sub(ta_deps[slot].1) < (1u64 << 39) {
                                ta_deps[slot].1 = lts;
                            }
                            ta_deps[slot].2 = 2;
                        } else if ta_deps_len < ta_deps.len() {
                            ta_deps[ta_deps_len] = (lqid, lts, 2);
                            ta_deps_len += 1;
                        }
                    }
                }
            }
            // SAFETY: each kick ring has 256 slots of 0x200 bytes.
            let ta = unsafe {
                core::slice::from_raw_parts_mut(sr.ta_kick_ring.cpu.add(ke_off), 0x200)
            };
            cmd::encode_sksm_render_kick_entry(
                ta, is_m5, false, sr.ta_qid, prio, kick_ts, prev_ts, &ta_deps[..ta_deps_len],
                ta_desc_fw_va, ta_desc_low_va, sr.ta_qva, qos_slot, ta_rce, g17d, None,
                ray_scratch,
            );
        }
        #[inline(never)]
        #[allow(clippy::too_many_arguments)]
        fn encode_sksm_render_fs_kick(
            sr: &SksmRenderGraph, fs_comp_deps: &[(u32, u64, u64)], is_m5: bool, j813: bool,
            g17d: bool, prio: u8, kick_ts: u64, prev_ts: u64, fs_parent_class: u64,
            ke_off: usize, fs_desc_fw_va: u64, fs_desc_low_va: u64, qos_slot: u32,
            fs_rce: cmd::KickSlots, ancestor: Option<u64>, ray_scratch: bool,
        ) {
            let mut fs_deps = [(0u32, 0u64, 0u64); 1 + COMPUTE_CHANNELS_MAX];
            fs_deps[0] = (sr.ta_qid, kick_ts, 1u64);
            for (i, dep) in fs_comp_deps.iter().enumerate() { fs_deps[1 + i] = *dep; }
            let fs_deps_len = 1 + fs_comp_deps.len();
            let fs_parent_class = if j813 {
                for dep in &mut fs_deps[..fs_deps_len] {
                    dep.2 = 1;
                }
                1
            } else { fs_parent_class };
            // SAFETY: each kick ring has 256 slots of 0x200 bytes.
            let fs = unsafe {
                core::slice::from_raw_parts_mut(sr.fs_kick_ring.cpu.add(ke_off), 0x200)
            };
            cmd::encode_sksm_render_kick_entry_with_parent_class(
                fs, is_m5, true, sr.fs_qid, prio, kick_ts, prev_ts, fs_parent_class,
                &fs_deps[..fs_deps_len], fs_desc_fw_va, fs_desc_low_va, sr.fs_qva, qos_slot,
                fs_rce, g17d, if is_m5 { ancestor } else { None }, ray_scratch,
            );
        }
        let publish_qos = |sr: &SksmRenderGraph| {
            self.fw.sksm_qos_publish(
                rend_slot,
                stamp_val,
                &[
                    QosOwner { qid: sr.fs_qid as u8, qos: qos_slot as u8, dm: 1 },
                    QosOwner { qid: sr.ta_qid as u8, qos: qos_slot as u8, dm: 0 },
                ],
                scheduler_va,
                row_qos_class,
                qos_share,
            );
        };
        // The next render's tiling waits for this one's fragment kick, whoever submits it. Held from
        // reading the last kick until this one is published, so that two queues cannot both wait
        // for the same older kick and then overlap each other.
        let mut last_fragment = j813.then(|| self.fw.j813_last_fragment.lock());
        let last = last_fragment.as_ref().map_or(0, |last| **last);
        if is_m5 {
            encode_sksm_render_ta_kick(
                sr, fw_waits, rend_pair, &m5_order, prior_render, other_fs_kick, &hazards,
                &ta_comp_deps[..ta_comp_n], j813, g17d, prio, kick_ts, prev_ts, ke_off,
                ta_desc_fw_va, ta_desc_low_va, qos_slot, ta_rce,
                cmd.render_ray[0].scratch.enabled(), last,
            );
            encode_sksm_render_fs_kick(
                sr, &fs_comp_deps[..fs_comp_n], is_m5, j813, g17d, prio, kick_ts, prev_ts,
                m5_order.fs_parent_class, ke_off, fs_desc_fw_va, fs_desc_low_va, qos_slot, fs_rce,
                ancestor, cmd.render_ray[1].scratch.enabled(),
            );
        } else {
            encode_sksm_render_fs_kick(
                sr, &fs_comp_deps[..fs_comp_n], is_m5, j813, g17d, prio, kick_ts, prev_ts,
                m5_order.fs_parent_class, ke_off, fs_desc_fw_va, fs_desc_low_va, qos_slot, fs_rce,
                ancestor, cmd.render_ray[1].scratch.enabled(),
            );
            encode_sksm_render_ta_kick(
                sr, fw_waits, rend_pair, &m5_order, prior_render, other_fs_kick, &hazards,
                &ta_comp_deps[..ta_comp_n], j813, g17d, prio, kick_ts, prev_ts, ke_off,
                ta_desc_fw_va, ta_desc_low_va, qos_slot, ta_rce,
                cmd.render_ray[0].scratch.enabled(), last,
            );
            publish_qos(sr);
            if sr.registered != Some(prio) {
                db.flush();
                if is_v26b123 {
                    self.register_mailbox(
                        sr.fs_qid, sr.fs_kick_gva, 1, prio, "FS KSM mailbox register refused",
                    );
                    self.register_mailbox(
                        sr.ta_qid, sr.ta_kick_gva, 0, prio, "TA KSM mailbox register refused",
                    );
                } else {
                    self.fw.sksm_register_render_pair_g17p(
                        sr.fs_qid, sr.fs_kick_gva, sr.ta_qid, sr.ta_kick_gva, prio,
                    );
                }
                sr.registered = Some(prio);
            }
        }
        // SAFETY: the context covers 48 KiB, wn_idx < 63, and the free-list
        // and PB counter offsets lie inside the graph's live DMA allocations.
        unsafe {
            publish_sksm_work_node_wc(
                sr.ctx.cpu(), sr.ctx.va(), wn_idx, wn_word, RENDER_WN_KICKS, wn_kicks,
            );
            let fp = sr.fl_state.cpu.cast::<u64>();
            let fv = u64::from_le(core::ptr::read_volatile(fp)).wrapping_add(2);
            core::ptr::write_volatile(fp, fv.to_le());
            let pb_cnt = sr.pb_graph.cpu.add(pb_counter_off).cast::<u32>();
            let pnv = u32::from_le(core::ptr::read_volatile(pb_cnt)).wrapping_add(1);
            core::ptr::write_volatile(pb_cnt, pnv.to_le());
        }
        if !is_m5 {
            sr.append_fs_item(fs_desc_fw_va);
            if emit_cfg { sr.append_fs_item(fs_cfg_va); }
            sr.append_fs_item(fs_ann_va);
            if emit_init_bm { sr.append_ta_item(init_bm_va); sr.pb_initialized = true; }
            sr.append_ta_item(ta_desc_fw_va);
            if emit_cfg { sr.append_ta_item(ta_cfg_va); }
            sr.append_ta_item(ta_ann_va);
            sr.publish_item_prods();
            sr.ta_rec_item_end[rec_slot] = Some(sr.ta_item_prod);
            sr.fs_rec_item_end[rec_slot] = Some(sr.fs_item_prod);
            drop(render_power.take());
            if let Some(ta_room) = ta_room {
                let ring = 1u8 << prio;
                self.fw.submit_sksm_work_pair_g17p(
                    sk_room, ta_room, sr.fs_qva, sr.fs_qid, sr.fs_item_prod as u16, sr.ta_qva,
                    sr.ta_qid, sr.ta_item_prod as u16, sr.started & ring == 0,
                );
                sr.started |= ring;
            } else {
                shim::dsb_st();
            }
            let next = cmds.get(ci + 1);
            db.publish(
                DoorbellKey { compute: false, dm: sksm_render_doorbell_dm(false, false), prio },
                may_defer_doorbell(
                    true, rend_busy && next_shares_split_doorbell(false, next), next, false,
                ),
            );
        } else if j813 {
            shim::dsb_st();
            publish_qos(sr);
            if emit_cfg {
                sr.append_fs_item(fs_cfg_va);
                sr.append_ta_item(ta_cfg_va);
            }
            sr.append_fs_item(fs_desc_fw_va);
            sr.append_fs_item(fs_ann_va);
            sr.append_ta_item(ta_desc_fw_va);
            sr.append_ta_item(ta_ann_va);
            sr.publish_item_prods();
            sr.ta_rec_item_end[rec_slot] = Some(sr.ta_item_prod);
            sr.fs_rec_item_end[rec_slot] = Some(sr.fs_item_prod);
            if crate::fw::sksm_idle_render_freelist_release(self.spec) {
                self.fw.arm_idle_fl_slot(
                    sr.slot_id,
                    IdleFlEntry {
                        ta_qid: sr.ta_qid,
                        fs_qid: sr.fs_qid,
                        fl_gen: sr.fl_gen,
                        fl_slot: sr.fl_slot,
                        ta_prod: sr.ta_item_prod,
                        fs_prod: sr.fs_item_prod,
                    },
                );
            }
            let ring = 1u8 << prio;
            self.fw.submit_sksm_work_pair_m5(
                sk_room, sr.fs_qva, sr.fs_qid, sr.fs_item_prod as u16, sr.ta_qva, sr.ta_qid,
                sr.ta_item_prod as u16, sr.started & ring == 0,
            );
            sr.started |= ring;
            db.publish(
                DoorbellKey { compute: false, dm: sksm_render_doorbell_dm(true, !is_hal400), prio },
                may_defer_doorbell(true, rend_busy, cmds.get(ci + 1), false),
            );
            if let Some(mut last) = last_fragment.take() {
                *last = (u64::from(sr.fs_qid) << 40) | (kick_ts & ((1u64 << 40) - 1));
            }
        } else {
            shim::dsb_st();
            publish_qos(sr);
            let configure = sr.registered != Some(prio);
            if m5_pair_busy && !configure && !g17d {
                db.flush();
                // SAFETY: `fs_support` & `ta_support` cover `SKSM_SUPPORT_STAMP_OFF`.
                let (fs_sp, ta_sp) = unsafe {
                    (
                        sr.fs_support.cpu.add(SKSM_SUPPORT_STAMP_OFF),
                        sr.ta_support.cpu.add(SKSM_SUPPORT_STAMP_OFF),
                    )
                };
                if self.fw.sksm_try_advance_m5_render_pair(
                    sr.fs_qid, sr.ta_qid, fs_sp, ta_sp, prev_target,
                ) {
                    self.fw.note_m5_submission_history(2);
                } else {
                    sr.append_ta_item(ta_ann_va);
                    sr.append_fs_item(fs_ann_va);
                    sr.publish_item_prods();
                    sr.ta_rec_item_end[rec_slot] = Some(sr.ta_item_prod);
                    sr.fs_rec_item_end[rec_slot] = Some(sr.fs_item_prod);
                    self.fw.submit_sksm_work_pair_m5(
                        sk_room, sr.fs_qva, sr.fs_qid, sr.fs_item_prod as u16, sr.ta_qva,
                        sr.ta_qid, sr.ta_item_prod as u16, false,
                    );
                    self.fw.note_m5_submission_history(2);
                    db.publish(
                        DoorbellKey {
                            compute: false, dm: sksm_render_doorbell_dm(true, false), prio,
                        },
                        may_defer_doorbell(
                            is_m5, rend_busy && m5_pair_busy, cmds.get(ci + 1), drained,
                        ),
                    );
                }
            } else {
                sr.append_ta_item(ta_ann_va);
                sr.append_fs_item(fs_ann_va);
                sr.publish_item_prods();
                sr.ta_rec_item_end[rec_slot] = Some(sr.ta_item_prod);
                sr.fs_rec_item_end[rec_slot] = Some(sr.fs_item_prod);
                self.fw.submit_sksm_m5_render_pair_and_work(
                    sk_room, sr.fs_qva, sr.fs_qid, sr.fs_item_prod as u16, sr.fs_kick_gva,
                    sr.ta_qva, sr.ta_qid, sr.ta_item_prod as u16, sr.ta_kick_gva, prio, configure,
                );
                sr.registered = Some(prio);
                self.fw.note_m5_submission_history(2);
                db.publish(
                    DoorbellKey { compute: false, dm: sksm_render_doorbell_dm(true, false), prio },
                    may_defer_doorbell(is_m5, rend_busy && m5_pair_busy, cmds.get(ci + 1), drained),
                );
            }
        }
        let fs_qid_rec = sr.fs_qid;
        g.last_fs_kick[rend_pair] = Some((fs_qid_rec, kick_ts));
        g.published_render(
            cmd,
            RenderMark {
                seq: cmd.rseq, pair: rend_pair as u8, kick: kick_ts, stamp: stamp_val,
                initbm: false,
            },
        );
        #[inline(never)]
        #[allow(clippy::too_many_arguments)]
        fn retain_non_m5_render_fences(
            q: &Queue, g: &mut QueueInner, fw_waits: &FwWaits, cmd: &DecodedCmd,
            rend_slot: &Arc<StampSlot>, rend_pair: usize, other_pair: usize,
            paired_hal200: bool, stamp_val: u64, producer: Option<Fence>,
            other_stamp: Option<u64>,
        ) {
            let other = paired_hal200.then(|| {
                if other_pair == 0 { Some(&*q.render_stamp_slot) } else {
                    g.render_sibling.as_ref().map(|s| &*s.slot)
                }
            }).flatten();
            let saved = collect_non_m5_render_producers(
                &q.stamp_slot, other, fw_waits, rend_slot, paired_hal200, stamp_val, producer,
                other_stamp,
            );
            g.retain(render_engine(rend_pair), stamp_val, cmd, saved);
        }
        if !is_m5 {
            retain_non_m5_render_fences(
                self, g, fw_waits, cmd, rend_slot, rend_pair, other_pair,
                paired_hal200, stamp_val, producer, other_stamp,
            );
        }
        #[inline(never)]
        #[allow(clippy::too_many_arguments)]
        fn record_sksm_render_live(
            spec: &ChipSpec, render_pairs: usize, g: &mut QueueInner, cmd: &DecodedCmd,
            rend_pair: usize, stamp_val: u64, fs_qid_rec: u32, kick_ts: u64,
        ) {
            g.render_live_seq = g.render_live_seq.wrapping_add(1);
            let seq = g.render_live_seq;
            let has_fp = core::mem::take(&mut g.render_scratch_fp_valid);
            if let Some(live) = g.render_live.as_mut() {
                let per_pair = render_depth(spec.is_m5_family(), render_pairs);
                let slot = &mut live[rend_pair * per_pair + (stamp_val as usize) % per_pair];
                if has_fp {
                    if let Some(fp) = g.render_scratch_fp.as_ref() {
                        *slot = Some(LiveRender {
                            stamp: stamp_val,
                            seq,
                            ord: cmd.rseq,
                            fs_kick: (fs_qid_rec, kick_ts),
                            footprint: **fp,
                        });
                        return;
                    }
                }
                *slot = None;
            }
        }
        record_sksm_render_live(
            self.spec, self.render_pairs, g, cmd, rend_pair, stamp_val, fs_qid_rec, kick_ts,
        );
        if self.spec.firmware_render_cross_waits() && fw_waits.has_host_ts() {
            g.foreign_ts_writers.record(fw_waits);
        }
        if self.spec.firmware_render_cross_waits() {
            fence::export_source(
                &fence,
                FwSource {
                    qid: fs_qid_rec, ts: kick_ts, render: true, vm: self.vm.id, gen: prep_rgen,
                    has_host_ts: rend_slot.host_timestamps_pending(),
                },
            );
        }
        if cmd.has_timestamps { g.pending_render_ts = true; }
        g.last_was_compute = false;
        Ok(fence)
    }
    #[inline(never)]
    fn pop_backlog_head(
        &self, g: &mut QueueInner, replay_from: Option<u64>, published: u64, fw_waits: &mut FwWaits,
    ) -> Result<core::result::Result<KBox<Deferred>, (Next, Option<(KBox<Deferred>, Error)>)>> {
        let waits_for_replay = |cmd: &DecodedCmd| {
            replay_from.is_some() && render_compute_hold(cmd, published, replay_from)
                    == Some(KeepReason::Replay)
        };
        let done = g.lane_done;
        let empty: [bool; LANES] =
            core::array::from_fn(|l| g.backlog.get(l).is_none_or(Fifo::is_empty));
        let mut waiting: [Option<Fence>; LANES] = [const { None }; LANES];
        let mut chosen = None;
        let rend0_busy = self.render_stamp_slot.in_flight() > 0;
        let rend1_busy = g.render_sibling.as_ref().is_some_and(|s| s.slot.in_flight() > 0);
        let g17p_own_qid = (!self.spec.is_m5_family() && !self.spec.is_classic())
            .then(|| g.sksm_compute.as_ref().map(|sc| sc.qid)).flatten();
        for (lane, (backlog, wait)) in g.backlog.iter_mut().zip(waiting.iter_mut()).enumerate() {
            let Some(first) = backlog.first_mut() else { continue; };
            if replay_from.is_some() && lane == LANE_RENDER
                && first.cmds.get(first.next).is_some_and(waits_for_replay) {
                continue;
            }
            if let Some((o, seq)) = first.after {
                let ended = done.get(o).is_some_and(|d| *d >= seq);
                if !ended && !empty.get(o).copied().unwrap_or(true) { continue; }
            }
            if let Some(f) = first.pending_wait() {
                *wait = Some(f);
                continue;
            }
            let is_first_compute = first.next < first.cmds.len()
                && first.cmds[first.next].pkt_type
                    == uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE as u16;
            let max_waits = if first.next >= first.cmds.len() {
                0
            } else {
                let local_render_busy = is_first_compute
                    && ring::render_target(&first.cmds[first.next]).is_some()
                    && (rend0_busy || rend1_busy);
                backlog_max_fw_waits(
                    self.spec.is_m5_family(), self.spec.firmware_render_cross_waits(),
                    is_first_compute, local_render_busy,
                )
            };
            let own_qid = if is_first_compute { g17p_own_qid } else { None };
            let no_query_access =
                deferred_no_query_access(first.no_query_access, &first.cmds[first.next..]);
            if let Some(f) = first.take_shared_inputs() {
                *wait = Some(f);
                continue;
            }
            settle_inputs_max(
                &mut first.inputs, &mut first.waits, &mut first.failed, max_waits, own_qid,
                no_query_access, fw_waits, self.vm.id, self.fw.reset_generation(),
            );
            if let Some(f) = first.pending_wait() {
                *wait = Some(f);
                continue;
            }
            chosen = Some(lane);
            break;
        }
        let Some(lane) = chosen else {
            if empty.iter().all(|e| *e) {
                for b in g.backlog.iter_mut() { b.trim(); }
                if self.spec.is_classic() { self.fw.classic_forget_waiter(self.id); }
                return Ok(Err((Next::Idle, None)));
            }
            let [a, b] = waiting;
            let next = match (a, b) {
                (Some(a), Some(b)) => Next::Wait2(a, b),
                (Some(f), None) | (None, Some(f)) => Next::Wait(f),
                (None, None) => Next::Retry,
            };
            return Ok(Err((next, None)));
        };
        let backlog = g.backlog.get_mut(lane).ok_or(EINVAL)?;
        if backlog.is_empty() { return Err(EINVAL); }
        let slot = g.head_box.take().ok_or(EINVAL)?;
        let first = slot.write(backlog.pop_front().ok_or(EINVAL)?);
        if first.failed {
            g.part_ended(&first);
            return Ok(Err((Next::Done, Some((first, ECANCELED)))));
        }
        if !first.replay.is_empty() {
            let stalled = fence::now_ns().saturating_sub(first.parked_at) >= REPLAY_STALL_NS;
            let error = if g.destroyed || g.worker.is_none() {
                Some(ECANCELED)
            } else if stalled { Some(ENODATA) } else { None };
            if let Some(e) = error {
                g.part_ended(&first);
                return Ok(Err((Next::Done, Some((first, e)))));
            }
        }
        Ok(Ok(first))
    }
    #[inline(never)]
    fn resolve_boxed_deferred(
        &self, d: KBox<Deferred>, comp: [Option<Fence>; COMPUTE_CHANNELS_MAX],
        rend: [Option<Fence>; RENDER_PAIRS_MAX], foreign: [Option<Fence>; FOREIGN_TS_MAX],
        err: Option<Error>,
    ) {
        let (d, slot) = unbox(d);
        self.inner.lock().head_box = Some(slot);
        self.resolve_deferred(d, comp, rend, foreign, err);
    }
    #[inline(never)]
    fn requeue_boxed(g: &mut QueueInner, h: KBox<Deferred>) {
        let (h, slot) = unbox(h);
        g.head_box = Some(slot);
        Self::requeue(g, h);
    }
    #[inline(never)]
    fn finish_deferred_boxed(&self, h: KBox<Deferred>, err: Option<Error>) {
        let (h, slot) = unbox(h);
        self.inner.lock().head_box = Some(slot);
        self.finish_deferred(h, err);
    }
    #[inline(never)]
    fn find_sksm_render_join(&self, g: &mut QueueInner, cmd: &DecodedCmd) -> Option<usize> {
        if g.render_live.is_none() || cmd.attachments.count == 0 {
            return None;
        }
        let after = cross_pair_prior(cmd, true)?;
        let mut fp = g.render_scratch_fp.take()?;
        fp.fill_in_vm(cmd, &self.vm);
        let pair = self.render_overlap(g, &fp, None, after).map(|(pair, _, _)| pair);
        g.render_scratch_fp = Some(fp);
        g.render_scratch_fp_valid = true;
        pair
    }
    #[inline(never)]
    #[allow(clippy::too_many_arguments)]
    fn choose_sksm_render_pair(
        &self,
        g: &mut QueueInner,
        cmd: &DecodedCmd,
        layout: &SksmTargetLayout,
        cmds: &[DecodedCmd],
        ci: usize,
        from_ring: bool,
        unclaim_sibling: &mut bool,
    ) -> Result<usize> {
        if self.render_pairs <= 1 {
            return Ok(0);
        }
        let need_mesh = self.spec.is_m5_family()
            && cmd.has_resources
            && cmd.render_plan.mesh_class == resources::MESH_CLASS_TASK;
        let m5_need = if self.spec.is_m5_family() {
            Some(self.m5_render_need(cmd)?)
        } else {
            None
        };
        let g17p_need = if self.spec.is_m5_family() {
            0
        } else {
            self.g17p_render_need()?
        };
        let sibling_ready = g.render_sibling.as_ref().is_some_and(|sib| {
            sib.graph.ready_for_render(layout, need_mesh, m5_need.as_ref(), g17p_need)
        });
        let join = self.find_sksm_render_join(g, cmd);
        let burst = independent_render_burst(cmds, ci);
        Ok(self
            .pick_render_pair(g, join, burst, sibling_ready, from_ring, unclaim_sibling)
            .unwrap_or(0))
    }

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

    fn tier3_collect_out_fences(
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

    fn resolve_tier3_deferred_many(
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

    fn tier3_compute_waits_prior_render(cmd: &DecodedCmd) -> bool {
        u32::from(cmd.pkt_type) == uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE
            && cmd.compute.prior_render != 0
    }

    fn tier3_render_waits_prior_compute(cmd: &DecodedCmd) -> bool {
        u32::from(cmd.pkt_type) == uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER
            && (cmd.render.ta_prior_compute != 0 || cmd.render.frag_prior_compute != 0)
    }

    fn tier3_render_waits_prior_render(cmd: &DecodedCmd) -> bool {
        u32::from(cmd.pkt_type) == uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER
            && cmd.render.ta_prior_render != 0
    }

    fn tier3_has_gpu_cmd(cmds: &[DecodedCmd]) -> bool {
        cmds.iter().any(|c| {
            let pkt = u32::from(c.pkt_type);
            pkt == uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE
                || pkt == uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER
        })
    }

    fn tier3_has_render_cmd(cmds: &[DecodedCmd]) -> bool {
        cmds.iter()
            .any(|c| u32::from(c.pkt_type) == uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER)
    }

    fn try_adopt_tier3_waits(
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
    fn submit_tier3_cmd(
        &self,
        g: &mut QueueInner,
        cmd: &DecodedCmd,
        ts_list: &mut KVec<(u32, KBox<TsDropNode>)>,
        pending_db: &mut u8,
        ext_waits: &crate::v27_2_rt::Tier3HwWaits,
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
    fn kick_tier3_deferred(&self) -> Result<Next> {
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
    fn defer_tier3_kick(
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
    fn kick_tier3(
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
    #[inline(never)]
    fn check_classic_render_target(&self, render: &uapi::drm_aurora_pkt_render) -> Result {
        let probe_geo = ClassicGeometry::new(render, 0, self.num_clusters, self.spec.gpu_gen);
        check_classic_target(&probe_geo, |bytes| {
            self.fw.warn_render_target(E2BIG, render, bytes);
        })
    }
    #[inline(never)]
    #[allow(clippy::too_many_arguments)]
    fn decode_kick_batch(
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
    fn kick_core(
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
                let fence = 'retry: loop {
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
                            if scs.needed != 0 {
                                let have = self.vm.classic_scs_seeds();
                                if have == 0 { return Err(ENOMEM); }
                                if have < scs.needed { return Err(E2BIG); }
                            } else if !self.vm.classic_compute_ready() { return Err(ENOMEM); }
                        } else {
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
                            local_render
                        } else {
                            local_render && self.render_busy(&g, 0)
                        };
                        let sibling = local_render && paired && self.render_busy(&g, 1);
                        let representable = if self.spec.is_m5_family() { true } else {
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
                                    primary.then(|| self.render_stamp_slot.latest_pending())
                                        .flatten()
                                        .or_else(|| {
                                            sibling.then(|| {
                                                g.render_sibling.as_ref()
                                                    .and_then(|s| s.slot.latest_pending())
                                            }).flatten()
                                        })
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
                                sc.kick_parent.clear();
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
                            if let Some(next) = acquire_sksm_wn(
                                &mut compute_wn[comp_ch], &self.fw, &self.vm, sc.ctx.wn_words(),
                                &mut sc.wn_since, prep_rgen, query_access, ring_prod.is_some(),
                                wait_ms, &mut db, &mut wn, &mut wn_share,
                            )? {
                                blocked = Some((ci, tmp_cons, next, KeepReason::Room));
                                continue 'cmds;
                            }
                            let (r, since) = self.await_room(
                                SubmitRing::Sksm(usize::from(self.policy.prio) * 3 + 2), 1,
                                sc.room_since, ring_prod.is_some(), &mut db,
                            );
                            sc.room_since = since;
                            match r? {
                                Awaited::Ready(r) => room = Some(r),
                                Awaited::Pending(next_pass) => {
                                    blocked = Some((ci, tmp_cons, next_pass, KeepReason::Room));
                                    continue 'cmds;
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
                            let (consumed, since) = self.await_consumed(
                                || sr.rec_consumed(rec_slot), sr.consume_since, ring_prod.is_some(),
                                "rend_slot_reuse", sr.fs_qid, rend_slot.in_flight() as u32, &mut db,
                            );
                            sr.consume_since = since;
                            if let Awaited::Pending(next_pass) = consumed? {
                                blocked = Some((ci, tmp_cons, next_pass, KeepReason::Room));
                                continue 'cmds;
                            }
                            if let Some(next) = acquire_sksm_wn(
                                &mut render_wn[rend_pair], &self.fw, &self.vm, sr.ctx.wn_words(),
                                &mut sr.wn_since, prep_rgen, false, ring_prod.is_some(), wait_ms,
                                &mut db, &mut wn, &mut wn_share,
                            )? {
                                blocked = Some((ci, tmp_cons, next, KeepReason::Room));
                                continue 'cmds;
                            }
                            let ring = usize::from(self.policy.prio) * 3;
                            let shared_ring = sksm_render_uses_shared_work_ring(sr.is_m5);
                            let (r, since) = self.await_fw(|| {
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
                                },
                                sr.room_since,
                                ring_prod.is_some(),
                                RING_ROOM_LIMIT_NS,
                                || EAGAIN,
                                &mut db,
                            );
                            sr.room_since = since;
                            match r? {
                                Awaited::Ready((r, r2)) => { room = Some(r); room2 = r2; }
                                Awaited::Pending(next_pass) => {
                                    blocked = Some((ci, tmp_cons, next_pass, KeepReason::Room));
                                    continue 'cmds;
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
                                    db.flush();
                                    render_power = Some(self.fw.hold_render_power()?);
                                } else if waits {
                                    db.flush();
                                    self.fw.retry_render_power_release();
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
                                db.flush();
                                return Err(e);
                            }
                        }
                    };
                    stamp_prep.barriers = ring::barrier_bits(cmd);
                    let classic_rt = is_compute && (scs.needed != 0
                            || cmd.compute_ray.traces() || cmd.compute.compute_flags
                                & uapi::drm_aurora_compute_flags_DRM_AURORA_COMPUTE_AS_BUILD != 0);
                    let mut _manager_freed: Option<Arc<crate::vm::ClassicScsFw>> = None;
                    let mut classic_guard = if self.spec.is_classic() {
                        let turn = crate::fw::ClassicTurn {
                            queue: self.id,
                            prio: self.policy.prio,
                        };
                        let claim = if is_compute {
                            let pipe = shim::fence_context_seqno(self.failed.raw()).0;
                            match self.fw.classic_begin_compute(
                                self.vm.id, pipe, turn, classic_rt,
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
                    let exclusive = cmd.traces_rays() || (!is_compute && cmd.render.render_flags
                                & uapi::drm_aurora_render_flags_DRM_AURORA_RENDER_MESH_OUTPUT != 0);
                    if (exclusive || is_compute) && self.spec.sched_tier
                            == uapi::drm_aurora_sched_tier_DRM_AURORA_TIER_SKSM_HAL200 {
                        let lane = self.lane(cmd);
                        let mut ticket = g.mesh_ticket.get_mut(lane).and_then(Option::take)
                            .and_then(|(end, t)| (end == cmd.end_cons).then_some(t));
                        let admitted = self.fw.admit_mesh(
                            self.vm.id, exclusive, &mut ticket, wait_ms, ring_prod.is_some(),
                            || db.flush(),
                        );
                        if let Some(slot) = g.mesh_ticket.get_mut(lane) {
                            *slot = ticket.map(|t| (cmd.end_cons, t));
                        }
                        match admitted {
                            Ok(MeshAdmission::Behind(f)) => {
                                blocked = Some((ci, tmp_cons, f, KeepReason::Room));
                                continue 'cmds;
                            }
                            Ok(MeshAdmission::Admitted) => {}
                            Err(e) => {
                                if e == ENOMEM && head.is_some() { stamp_nowait_oom = true; }
                                return Err(e);
                            }
                        }
                    }
                    let Some(_kick_guard) = db.kick_gate(ring_prod.is_some())? else {
                        blocked = Some((ci, tmp_cons, None, KeepReason::FwSettle));
                        continue 'cmds;
                    };
                    if !self.fw.is_healthy() { return Err(EIO); }
                    if self.vm.is_faulted() { return Err(EIO); }
                    /*
                     * A restart after a system sleep advances only the sleep epoch. A submission
                     * that waited at the gate through one has to register its queue again.
                     */
                    if self.fw.reset_generation() != prep_rgen
                        || self.fw.sleep_epoch() != prep_sleep_epoch
                    {
                        db.flush();
                        clpc_poked = false;
                        continue 'retry;
                    }
                    if !clpc_poked {
                        self.fw.poke_clpc();
                        clpc_poked = true;
                    }
                    let has_replay = replay.is_some();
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
                        self.submit_classic_render(
                            &mut g, &mut db, &mut head, prepared_ts, fw_waits, cmd, &cmds, ci,
                            &mut stamp_prep, &mut room, &mut room2, classic_render.take(),
                            classic_guard.take(), render_scs, is_g15_abi,
                            drained, long, has_replay, &mut _manager_freed,
                        )?
                    } else {
                        self.submit_sksm_render(
                            &mut g, &mut db, &mut head, prepared_ts, fw_waits, cmd,
                            &cmds, ci, &mut stamp_prep, &mut room, &mut room2, &rend_slot,
                            rend_pair, wn, wn_share, &mut render_wn, &mut render_power,
                            render_layout, mesh_storage, prep_rgen, drained, long, has_replay,
                        )?
                    };
                    if !self.fw.is_healthy() && (is_compute || !self.spec.is_classic()) {
                        if is_compute {
                            comp_slot.abort_all(EIO);
                        } else { rend_slot.abort_all(EIO); }
                    }
                    break 'retry fence;
                };
                let lane = self.lane(cmd);
                if let Some(slot) = g.mesh_ticket.get_mut(lane) {
                    if slot.as_ref().is_some_and(|(end, _)| *end == cmd.end_cons) {
                        if let Some((_, ticket)) = slot.take() { ticket.commit(&fence); }
                    }
                }
                last_fence = Some(fence);
                clpc_submitted = clpc_submitted.saturating_add(1);
                if let Some(h) = head.as_mut() { h.next += 1; continue; }
                kick_index += 1;
                g.took(cmd);
                g.advance_cons(cmd.end_cons);
            }
            if !drained { db.flush(); }
            if let Some(b) = blocked.take() {
                if head.is_some() { blocked = Some(b); return Err(EAGAIN); }
                db.flush();
                self.plan_blocked(plan, &mut g, &cmds, b, &mut kick_index)?;
            }
            g.advance_cons(tmp_cons);
            if drained { return Ok(()); }
        })();
        if clpc_submitted > 1 {
            self.fw.note_clpc_submissions(clpc_submitted - 1);
        }
        if res.is_err() || !plan.is_empty() { db.flush(); }
        drop(render_wn);
        drop(compute_wn);
        let mut kept: Option<Result<Fence>> = None;
        let mut requeued: Option<Next> = None;
        let res = match res {
            Err(e)
                if head.is_none() && !plan.is_empty()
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
        let deferring = blocked.is_some() || head.is_some() || fw_waits.adopted || !plan.is_empty();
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
            } else if head.is_none() && res.is_ok() && (!plan.is_empty() || fw_waits.untaken()) {
                if plan.is_empty() { db.flush(); }
                kept = Some(self.keep_suffix(
                    &mut g, plan, kick_index, prepared_ts, fw_waits, kick_no_query_access, out,
                ));
            }
        }
        if head.is_none() && last_fence.is_none()
            && (res.is_err() || kept.as_ref().is_some_and(Result::is_err)) {
            g.ring_renders = kick_start_renders;
            g.ring_computes = kick_start_computes;
            g.advance_cons(kick_start_cons);
        }
        if !use_predecoded {
            cmds_buf.clear();
            g.cmds_scratch = cmds_buf;
        }
        if let Err(e) = res.as_ref() {
            if ![EAGAIN, EINTR, ERESTARTSYS, ETIMEDOUT].contains(e) {
                g.mesh_ticket = [None, None];
            } else if let Some(h) = head.take() {
                Self::requeue_boxed(&mut g, h);
                requeued = Some(Next::Retry);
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
            if let Some(next) = requeued { finish(g, &mut db); return Ok(next); }
            if let Some(mut h) = head.take() {
                if matches!(res, Err(ENOMEM)) && stamp_nowait_oom && h.nowait_retries < 4 {
                    h.nowait_retries += 1;
                    Self::requeue_boxed(&mut g, h);
                    finish(g, &mut db);
                    if self.spec.is_classic() {
                        self.fw.classic_forget_waiter(self.id);
                    }
                    return Ok(Next::Later);
                }
                g.part_ended(&h);
                finish(g, &mut db);
                if self.spec.is_classic() && res.is_err() {
                    self.fw.classic_forget_waiter(self.id);
                }
                self.finish_deferred_boxed(h, res.err());
                return Ok(Next::Done);
            }
        }
        if kept.is_none() && res.is_ok() {
            if let Some(sc) = scratch.as_deref_mut() {
                self.capture_pending(&mut g, &mut sc.pending_fences);
            }
        }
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
    fn kick_outputs(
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
    #[allow(clippy::too_many_arguments)]
    fn trace_keep(
        &self, cmd: Option<&DecodedCmd>, why: (KeepReason, usize), awaited: Option<&Fence>,
    ) {
        let compute = cmd
            .is_some_and(|c| c.pkt_type == uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE as u16);
        let depth = if compute { self.stamp_slot.in_flight() } else {
            self.render_stamp_slot.in_flight()
        };
        shim::trace_keep(
            self.id, self.classic_compute.as_ref().map_or(self.qid(), |c| c.lease.qid),
            u8::from(compute), why.1 as u32, why.0 as u8, awaited,
            depth as u32,
        );
    }
    fn lane(&self, cmd: &DecodedCmd) -> usize {
        if !self.spec.is_classic()
            && cmd.pkt_type == uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE as u16 {
            LANE_COMPUTE
        } else { LANE_RENDER }
    }
    fn cross_hold(
        &self, g: &QueueInner, cmd: &DecodedCmd, lane: usize, replay_from: Option<u64>,
    ) -> Option<KeepReason> {
        if self.spec.is_classic() { return None; }
        if lane == LANE_COMPUTE {
            return ring::render_target(cmd).filter(|&t| t > g.renders_published)
                .map(|_| KeepReason::Barrier);
        }
        render_compute_hold(cmd, g.computes_published, replay_from)
    }
    fn plan_cmd(
        &self, plan: &mut KeepPlan, g: &QueueInner, cmd: &mut DecodedCmd,
        seq: (&mut u64, &mut u64), why: (KeepReason, &mut usize),
    ) -> Result {
        let (renders, computes) = seq;
        let (reason, index) = why;
        ring::number(cmd, renders, computes);
        let lane = self.lane(cmd);
        let o = LANES - 1 - lane;
        let after = if plan.held.get(o).copied().unwrap_or(false)
            && self.cross_hold(g, cmd, lane, None).is_some()
        {
            plan.after_other(lane, g.newest_seq(o))
        } else { None };
        let r = if after.is_some() { KeepReason::Barrier } else { reason };
        plan.keep(lane, cmd, None, (r, *index), after)?;
        *index += 1;
        Ok(())
    }
    #[inline(never)]
    fn plan_decoded(
        &self, plan: &mut KeepPlan, g: &mut QueueInner, cmds: &mut [DecodedCmd], prod: u32,
        why: (KeepReason, &mut usize),
    ) -> Result {
        let (reason, index) = why;
        let mut renders = g.ring_renders;
        let mut computes = g.ring_computes;
        for cmd in cmds.iter_mut() {
            self.plan_cmd(plan, g, cmd, (&mut renders, &mut computes), (reason, index))?;
        }
        plan.ensure_part((reason, *index))?;
        g.ring_renders = renders;
        g.ring_computes = computes;
        g.advance_cons(prod);
        Ok(())
    }
    #[inline(never)]
    #[allow(clippy::too_many_arguments)]
    fn plan_ring(
        &self, plan: &mut KeepPlan, g: &mut QueueInner, span: (u32, u32),
        why: (KeepReason, &mut usize), ring_view: ring::RingView, ring_mask: u32,
        render_limits: &ring::RenderLimits, compute_resources: Option<&ring::PlanResources<'_>>,
        pkt_buf: &mut [u8], cmd: &mut DecodedCmd,
    ) -> Result {
        let (mut cons, prod) = span;
        let (reason, index) = why;
        let mut renders = g.ring_renders;
        let mut computes = g.ring_computes;
        while let Some(is_nop) = ring::read_next_into(
            ring_view, ring_mask, &mut cons, prod, pkt_buf, render_limits, compute_resources, cmd,
        )? {
            self.plan_fits(cmd)?;
            if is_nop { continue; }
            self.plan_cmd(plan, g, cmd, (&mut renders, &mut computes), (reason, index))?;
        }
        plan.ensure_part((reason, *index))?;
        g.ring_renders = renders;
        g.ring_computes = computes;
        g.advance_cons(prod);
        Ok(())
    }
    #[inline(never)]
    fn plan_blocked(
        &self, plan: &mut KeepPlan, g: &mut QueueInner, cmds: &[DecodedCmd],
        b: (usize, u32, Option<Fence>, KeepReason), index: &mut usize,
    ) -> Result {
        let (ci, _, gate, reason) = b;
        let cmd = cmds.get(ci).ok_or(EINVAL)?;
        plan.keep(self.lane(cmd), cmd, gate, (reason, *index), None)?;
        g.took(cmd);
        g.advance_cons(cmd.end_cons);
        *index += 1;
        Ok(())
    }
    // A wait left over after submission needs a part even without any remaining commands.
    #[inline(never)]
    #[allow(clippy::too_many_arguments)]
    fn keep_suffix(
        &self, g: &mut QueueInner, plan: &mut KeepPlan, index: usize,
        prepared_ts: &mut KVec<(u32, KBox<TsDropNode>)>, fw_waits: &mut FwWaits,
        no_query_access: bool, out: &mut OutFenceLease<'_>,
    ) -> Result<Fence> {
        plan.ensure_part((KeepReason::Waits, index))?;
        self.keep_parts(
            g, plan, KVec::new(), KVec::new(), prepared_ts, fw_waits, no_query_access, out,
        )
    }
    #[inline(never)]
    #[allow(clippy::too_many_arguments)]
    fn keep_parts(
        &self, g: &mut QueueInner, plan: &mut KeepPlan, mut waits: KVec<Fence>,
        mut inputs: KVec<Fence>,
        prepared_ts: &mut KVec<(u32, KBox<TsDropNode>)>, fw_waits: &mut FwWaits,
        no_query_access: bool, out: &mut OutFenceLease<'_>,
    ) -> Result<Fence> {
        if out.fence.is_none() { return Err(ENOMEM); }
        fw_waits.drain_into(&mut inputs)?;
        let mut per_lane = [0usize; LANES];
        for p in plan.parts.iter() {
            if let Some(n) = per_lane.get_mut(p.lane) {
                *n += 1;
            }
        }
        for (b, n) in g.backlog.iter_mut().zip(per_lane) {
            if n > 0 { b.reserve_for(n)?; }
        }
        let n = plan.parts.len();
        let mut shared_wait = None;
        let shared = if n > 1 {
            shared_wait = waits.last().or(inputs.last()).cloned();
            let (w, i) = (core::mem::take(&mut waits), core::mem::take(&mut inputs));
            Some(KickParts::new(n, w, i, &self.budget)?)
        } else { None };
        // One part has no intra-kick edges and can take the timestamp vector directly.
        let split = if n > 1 { n } else { 0 };
        let mut seqs = KVVec::with_capacity(split, GFP_KERNEL)?;
        let mut ts_vecs = KVVec::with_capacity(split, GFP_KERNEL)?;
        for p in plan.parts.iter().take(split) {
            let want_ts = if prepared_ts.is_empty() {
                0
            } else { p.cmds.iter().filter(|c| c.has_timestamps).count() };
            let v = if want_ts > 0 { KVec::with_capacity(want_ts, GFP_KERNEL)? } else {
                KVec::new()
            };
            let _ = ts_vecs.push_within_capacity(v);
        }
        let fence = out.fence.take().ok_or(ENOMEM)?.defer();
        if self.spec.firmware_cross_waits() {
            g.kept_seq += 1;
            shim::out_keep(
                &fence,
                self.vm.id,
                if n == 1 { u64::from(self.id) * 2 + plan.parts[0].lane as u64 } else { 0 },
                g.kept_seq,
            );
        }
        let was_idle: [bool; LANES] =
            core::array::from_fn(|l| g.backlog.get(l).is_none_or(Fifo::is_empty));
        let mut ts_vecs = ts_vecs.into_iter();
        for p in plan.parts.drain_all() {
            // Empty if the parts share them.
            let (w, i) = (core::mem::take(&mut waits), core::mem::take(&mut inputs));
            let mut ts_writes = ts_vecs.next().unwrap_or_else(|| core::mem::take(prepared_ts));
            let seq = g.lane_seq.get(p.lane).copied().ok_or(EINVAL)?;
            if let Some(s) = g.lane_seq.get_mut(p.lane) {
                *s += 1;
            }
            let after = p.after.and_then(|a| match a {
                After::Part(j) => seqs.get(j).copied(),
                After::Seq(s) => Some((LANES - 1 - p.lane, s)),
            });
            if n > 1 { let _ = seqs.push_within_capacity((p.lane, seq)); }
            let wait = p.gate.as_ref().or(w.last()).or(i.last()).or(shared_wait.as_ref());
            self.trace_keep(p.cmds.first(), p.why, wait);
            if !prepared_ts.is_empty() {
                for cmd in p.cmds.iter() {
                    if cmd.has_timestamps {
                        if let Some(pos) = prepared_ts.iter().position(|(c, _)| *c == cmd.end_cons)
                        {
                            let entry = prepared_ts.swap_remove(pos);
                            let _ = ts_writes.push_within_capacity(entry);
                        }
                    }
                }
            }
            // A blocked suffix can retain the entire Classic reservation.
            let retained = if plan.classic_cmds.is_some() {
                p.cmds.capacity()
            } else { p.cmds.len() };
            let units = deferred_budget_units(retained, w.len(), i.len());
            let d = Deferred {
                waits: w, inputs: i, gate_fails: p.gate.is_some() && p.why.0 == KeepReason::Replay,
                gate: p.gate, failed: false, no_query_access, cmds: p.cmds,
                next: 0, out: Some(fence.clone()), replay: KVec::new(), parked_at: 0, lane: p.lane,
                seq, after, nowait_retries: 0, ts_writes, parts: shared.clone(),
                shared_waits: shared.is_some(),
                _charge: self.budget.charge(units),
            };
            if let Some(backlog) = g.backlog.get_mut(p.lane) { let _ = backlog.push_back(d); }
        }
        if was_idle.iter().zip(per_lane).any(|(idle, n)| *idle && n > 0) {
            if let Some(w) = g.worker.as_ref() { w.kick(); }
        }
        Ok(fence)
    }
    #[inline(never)]
    fn kept_outputs(
        &self, kept: Result<Fence>, published: bool, outputs: &mut KickOutputs,
        out: &mut OutFenceLease<'_>,
    ) -> Result<Next> {
        match kept {
            Ok(fence) => {
                outputs.published = false;
                if published { self.fw.arm_progress_watchdog(); }
                outputs.attach(
                    fence, Some(&self.progress_timeline), self.spec.is_m5_family(), false, None,
                )?;
                Ok(Next::Done)
            }
            Err(e) => self.kick_failed(e, published, outputs, out).map(|()| Next::Done),
        }
    }
    fn requeue(g: &mut QueueInner, h: Deferred) {
        let lane = h.lane.min(LANES - 1);
        if let Some(b) = g.backlog.get_mut(lane) { b.put_back(h); }
    }
    fn finish_deferred(&self, d: Deferred, error: Option<Error>) {
        let (comp, rend, foreign) = self.pending();
        self.resolve_deferred(d, comp, rend, foreign, error);
    }
    #[inline(never)]
    fn resolve_deferred(
        &self, mut d: Deferred, comp: [Option<Fence>; COMPUTE_CHANNELS_MAX],
        rend: [Option<Fence>; RENDER_PAIRS_MAX], foreign: [Option<Fence>; FOREIGN_TS_MAX],
        error: Option<Error>,
    ) {
        let ts_writes = core::mem::take(&mut d.ts_writes);
        let next = d.next;
        for mut r in d.replay.into_iter().skip(next) {
            if let Some(ts) = r.parked.timestamps.take() { self.stamp_slot.defer_timestamps(ts); }
            r.parked.fence.set_error(error.unwrap_or(ECANCELED));
            r.parked.fence.signal();
        }
        for (_, ts) in ts_writes { self.stamp_slot.defer_timestamps(ts); }
        let Some(out) = d.out else { return; };
        let mut error = error;
        if let Some(p) = d.parts.as_ref() {
            if let Some(e) = error {
                let _ = p.error
                        .compare_exchange(0, e.to_errno(), Ordering::AcqRel, Ordering::Acquire);
            }
            if p.left.fetch_sub(1, Ordering::AcqRel) > 1 { return; }
            let e = p.error.load(Ordering::Acquire);
            error = (e != 0).then(|| Error::from_errno(e));
        }
        let mut leaves = [core::ptr::null_mut(); OUT_LEAVES];
        for (leaf, f) in leaves.iter_mut().zip(core::iter::Iterator::chain(
            core::iter::Iterator::chain(comp.iter(), rend.iter()), foreign.iter(),
        )) {
            *leaf = f.as_ref().map_or(core::ptr::null_mut(), |f| f.raw());
        }
        if error.is_some() {
            // SAFETY: the VM pins the status page. Other queues can clear this aligned
            // word concurrently. Publish the failure before signaling any output.
            unsafe {
                core::sync::atomic::AtomicU32::from_ptr(
                    &raw mut (*self.vm.status_page_ptr()).deferred_ok,
                ).store(0, Ordering::Release);
            }
        }
        shim::out_resolve(&out, &leaves, error);
    }
    fn publish_backlog(&self) -> Next {
        let Some(reg) = self.dev.registration_guard() else {
            self.cancel_backlog(ENODEV);
            return Next::Idle;
        };
        if let Some(next) = self.close_for_open_client() { return next; }
        let _resident = match self.vm.enter_gpu(reg.as_ref().as_ref()) {
            Ok(lease) => lease,
            Err(e) => {
                // Repopulating shmem can fail under sustained pressure.
                // Resolve deferred fences and leave the VM closed for the
                // next explicit submission instead of spinning the worker.
                self.cancel_backlog(e);
                return Next::Idle;
            }
        };
        if let Some(next) = self.settle_restart() { return next; }
        let _pool_claim = self.claim_g17p_submit();
        loop {
            let mut outputs = KickOutputs::default();
            let mut out = OutFenceLease::empty(self);
            let mut no_ts = KVec::new();
            match self.kick_core(
                &mut KeepPlan::new([false; LANES]), None, &mut [], None, false, &mut FwWaits::new(),
                KVec::new(), KVec::new(), &mut no_ts, &mut outputs, &mut out, false,
            ) {
                Ok(Next::Done) => continue,
                Ok(next) => return next,
                Err(_) => return Next::Retry,
            }
        }
    }
    fn settle_restart(&self) -> Option<Next> {
        if self.spec.is_classic_or_tier3() || self.spec.is_m5_family() { return None; }
        let mut next = None;
        for (engine, slot) in [
            (RETAINED_COMPUTE, &self.stamp_slot), (RETAINED_RENDER, &self.render_stamp_slot),
        ] {
            if let Some(n) = self.settle_engine(engine, slot) { next = Some(n); }
        }
        if self.render_pairs > 1 {
            let sibling = self.inner.lock().render_sibling.as_ref().map(|s| s.slot.clone());
            if let Some(slot) = sibling {
                if let Some(n) = self.settle_engine(RETAINED_SIBLING, &slot) { next = Some(n); }
            }
        }
        next
    }
    #[inline(never)]
    fn settle_engine(&self, engine: usize, slot: &Arc<StampSlot>) -> Option<Next> {
        let lane = if engine == RETAINED_COMPUTE { LANE_COMPUTE } else { LANE_RENDER };
        let Some(kept_at) = slot.kept_since() else {
            slot.watch_restart(false);
            return None;
        };
        if self.fw.is_classic_recovering() { return Some(Next::Later); }
        let now = fence::now_ns();
        let mut g = self.inner.lock();
        if engine == RETAINED_SIBLING && !g.render_sibling.as_ref()
            .is_some_and(|s| core::ptr::eq(&*s.slot, &**slot)) {
            return None;
        }
        let (ring_drained, cursors, ring_count) = match engine {
            RETAINED_COMPUTE => match g.sksm_compute.as_ref() {
                Some(c) => {
                    let cur = c.item_cursors();
                    (cur.0 == cur.2 && cur.1 == cur.2, [cur, (0, 0, 0)], 1)
                }
                None => (false, [(0, 0, 0); 2], 0),
            },
            RETAINED_RENDER => match g.sksm_render.as_ref() {
                Some(r) => {
                    let cur = r.item_cursors();
                    (
                        cur[0].0 == cur[0].2 && cur[0].1 == cur[0].2
                            && cur[1].0 == cur[1].2 && cur[1].1 == cur[1].2,
                        cur,
                        2,
                    )
                }
                None => (false, [(0, 0, 0); 2], 0),
            },
            RETAINED_SIBLING => match g.render_sibling.as_ref() {
                Some(s) => {
                    let cur = s.graph.item_cursors();
                    (
                        cur[0].0 == cur[0].2 && cur[0].1 == cur[0].2
                            && cur[1].0 == cur[1].2 && cur[1].1 == cur[1].2,
                        cur,
                        2,
                    )
                }
                None => (false, [(0, 0, 0); 2], 0),
            },
            _ => (false, [(0, 0, 0); 2], 0),
        };
        let what = if engine == RETAINED_COMPUTE { "compute" } else { "render" };
        let mut members = core::mem::take(&mut g.replay_members);
        members.clear();
        slot.restart_set(&mut members, ring_drained);
        let set = || members.iter().filter(|m| !m.released);
        if let Some(ran) = set().take_while(|m| m.group.innocent && m.group.ran).last() {
            let through = ran.published;
            if engine == RETAINED_SIBLING {
                if let Some(s) = g.render_sibling.as_mut() { s.drain_wait_since = 0; }
            } else if let Some(d) = g.drain_wait_since.get_mut(engine) {
                *d = 0;
            }
            g.replay_members = members;
            drop(g);
            slot.release_kept(through, ring_drained);
            return Some(Next::Later);
        }
        let timers = if engine == RETAINED_SIBLING {
            g.render_sibling.as_mut().map(|s| (&mut s.replay_seen, &mut s.drain_wait_since))
        } else {
            let QueueInner { replay_seen, drain_wait_since, .. } = &mut *g;
            replay_seen.get_mut(engine).zip(drain_wait_since.get_mut(engine))
        };
        let Some((seen, drain_since)) = timers else {
            g.replay_members = members;
            return None;
        };
        let decision = fence::decide_replay(set().map(|m| m.group));
        let words = set().find_map(|m| m.words);
        match decision {
            ReplayDecision::Wait => {
                *seen = 0;
                let waiting_drain = set().any(|m| m.waiting_ring_drain);
                let live_uncovered = set().any(|m| m.live_uncovered);
                let kept_compute = set().any(|m| m.kept_compute);
                match g17p_wait_action(
                    waiting_drain, live_uncovered, kept_compute, now, kept_at, drain_since,
                ) {
                    G17pWaitAction::Watch => {
                        g.replay_members = members;
                        slot.watch_restart(true);
                        return None;
                    }
                    G17pWaitAction::PollLater => {
                        g.replay_members = members;
                        return Some(Next::Later);
                    }
                    G17pWaitAction::FailKeptCompute => {
                        g.replay_members = members;
                        drop(g);
                        if waiting_drain {
                            self.fw.note_recovery_drain(
                                self.qid(), self.vm.asid(), what,
                                "timed out waiting for ring drain", cursors, ring_count,
                            );
                        }
                        slot.fail_kept_compute(ECANCELED);
                        self.fw.maybe_clear_pmp_gpu_busy();
                        return Some(Next::Later);
                    }
                    G17pWaitAction::FailCancelledDrain => {
                        g.replay_members = members;
                        drop(g);
                        self.fw.note_recovery_drain(
                            self.qid(), self.vm.asid(), what,
                            "timed out waiting for ring drain", cursors, ring_count,
                        );
                        slot.fail_kept_recovery_cancelled(ECANCELED);
                        self.fw.maybe_clear_pmp_gpu_busy();
                        return Some(Next::Later);
                    }
                }
            }
            ReplayDecision::Refuse => {
                *seen = 0;
                *drain_since = 0;
                g.replay_members = members;
                drop(g);
                slot.release_kept(u64::MAX, ring_drained);
                return None;
            }
            ReplayDecision::Replay | ReplayDecision::Fail => {
                *drain_since = 0;
            }
        }
        if *seen == 0 || now.saturating_sub(*seen) < ABANDON_GRACE_NS {
            if *seen == 0 {
                *seen = now;
            }
            g.replay_members = members;
            return Some(Next::Later);
        }
        if members.iter().any(|m| m.released) {
            g.replay_members = members;
            return Some(Next::Later);
        }
        *seen = 0;
        let had_recov_cancelled = slot.has_recovery_cancelled();
        let mut cmds: KVVec<DecodedCmd> = KVVec::new();
        let mut replay: KVec<Replayed> = KVec::new();
        let mut parked: KVec<Parked> = KVec::new();
        let exhausted = set().next().is_some_and(|m| m.group.exhausted);
        let ready = decision == ReplayDecision::Replay && !exhausted
            && set().all(|m| g.retained(engine, m.stamp).is_some())
            && cmds.reserve(members.len(), GFP_KERNEL).is_ok()
            && replay.reserve(members.len(), GFP_KERNEL).is_ok()
            && parked.reserve(fence::STAMP_RING_SIZE, GFP_KERNEL).is_ok() && g.backlog
                .get_mut(lane).is_some_and(|b| b.reserve().is_ok());
        if !ready {
            let mut list = RestartList::new();
            for m in members.iter() { list.push(m, g.retained(engine, m.stamp).is_some()); }
            let count = members.len();
            g.replay_members = members;
            drop(g);
            if had_recov_cancelled {
                self.fw.note_recovery_drain(
                    self.qid(), self.vm.asid(), what, "settled to fail", cursors, ring_count,
                );
            }
            slot.abort_all(ENODATA);
            self.fw.maybe_clear_pmp_gpu_busy();
            let how = if exhausted { "were published again too often and fail" } else {
                "cannot all run again in order and fail"
            };
            self.fw.note_restart_replay(
                self.qid(), self.vm.asid(), count, what, how, list.as_str(), words,
            );
            return None;
        }
        g.replay_members = members;
        slot.take_set(&mut parked);
        for p in parked {
            let Some(r) = g.retained(engine, p.stamp) else {
                p.fence.set_error(ENODATA);
                p.fence.signal();
                continue;
            };
            let producers = r.producers.clone();
            if DecodedCmd::push_into_capacity(&mut cmds, &r.cmd).is_err() {
                p.fence.set_error(ENODATA);
                p.fence.signal();
                continue;
            }
            if let Err(back) = replay.push_within_capacity(Replayed {
                sibling: (engine == RETAINED_SIBLING).then(|| slot.clone()),
                parked: p,
                producers,
            }) {
                cmds.pop();
                back.0.parked.fence.set_error(ENODATA);
                back.0.parked.fence.signal();
            }
        }
        let n = cmds.len();
        let seq = g.lane_done.get(lane).copied().unwrap_or(0);
        let d = Deferred {
            waits: KVec::new(), inputs: KVec::new(), gate: None, gate_fails: false, failed: false,
            no_query_access: false, cmds, next: 0, out: None, replay, parked_at: now, lane, seq,
            after: None, nowait_retries: 0, ts_writes: KVec::new(), parts: None,
            shared_waits: false,
            _charge: self.budget.charge(n.saturating_mul(BUDGET_COMMAND_UNITS)),
        };
        let pushed = match g.backlog.get_mut(lane) { Some(b) => b.push_front(d), None => Err(d), };
        if let Err(d) = pushed {
            let comp = self.compute_pending_of(&g);
            let rend = self.render_pending_of(&g);
            let foreign = g.foreign_ts_writers.snapshot_pending();
            drop(g);
            self.resolve_deferred(d, comp, rend, foreign, Some(ENODATA));
            self.fw.note_restart_replay(
                self.qid(), self.vm.asid(), n, what, "are published again", "", words,
            );
            return None;
        }
        if lane == LANE_RENDER && self.render_pairs > 1 {
            order_render_replays(&mut g.backlog[lane]);
        }
        drop(g);
        if had_recov_cancelled {
            self.fw.note_recovery_drain(
                self.qid(), self.vm.asid(), what, "drained for replay", cursors, ring_count,
            );
        }
        self.fw.note_restart_replay(
            self.qid(), self.vm.asid(), n, what, "are published again", "", words,
        );
        None
    }
    fn cancel_backlog(&self, error: Error) {
        loop {
            let (d, comp, rend, foreign) = {
                let mut g = self.inner.lock();
                let next = g.backlog[0].pop_front().or_else(|| g.backlog[1].pop_front());
                let Some(d) = next else {
                    drop(g);
                    if self.spec.is_classic() { self.fw.classic_forget_waiter(self.id); }
                    return;
                };
                (
                    d, self.compute_pending_of(&g), self.render_pending_of(&g),
                    g.foreign_ts_writers.snapshot_pending(),
                )
            };
            self.resolve_deferred(d, comp, rend, foreign, Some(error));
        }
    }
    fn close_backlog(&self) {
        for slot in [&self.stamp_slot, &self.render_stamp_slot] {
            slot.set_replay_worker(core::ptr::null_mut());
            slot.release_kept(u64::MAX, false);
        }
        let (worker, sibling) = {
            let mut g = self.inner.lock();
            let sibling = g.render_sibling.as_ref().filter(|s| !s.retained.is_empty())
                .map(|s| s.slot.clone());
            (g.worker.take(), sibling)
        };
        if let Some(slot) = sibling {
            slot.set_replay_worker(core::ptr::null_mut());
            slot.release_kept(u64::MAX, false);
        }
        drop(worker);
        // Replay slots are released and the worker is joined. An empty
        // queue has no work that could justify restoring an idle VM.
        if !self.inner.lock().kept_any() {
            if self.spec.is_classic() { self.fw.classic_forget_waiter(self.id); }
            return;
        }
        let deadline = crate::fence::now_ns().saturating_add(1_000_000_000);
        loop {
            let left_ms = deadline.saturating_sub(crate::fence::now_ns()) / 1_000_000;
            match self.publish_backlog() {
                Next::Idle => return,
                _ if left_ms == 0 => break,
                Next::Wait(f) | Next::Wait2(f, _) => {
                    if shim::fence_wait(f.raw(), left_ms as u32).is_err() { break; }
                }
                Next::Retry | Next::Later | Next::Done => fsleep(Delta::from_micros(50)),
            }
        }
        self.cancel_backlog(ECANCELED);
        if self.spec.is_classic() { self.fw.classic_forget_waiter(self.id); }
    }
    #[inline(never)]
    fn kick_failed(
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
    fn failed_fence(&self, published: bool, out: &mut OutFenceLease<'_>) -> Fence {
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
    fn compute_pending_of(&self, g: &QueueInner) -> [Option<Fence>; COMPUTE_CHANNELS_MAX] {
        let mut pending = [const { None }; COMPUTE_CHANNELS_MAX];
        pending[0] = self.latest_compute(g);
        for (p, sib) in pending[1..].iter_mut().zip(g.sksm_siblings.iter()) {
            *p = sib.slot.latest_pending();
        }
        pending
    }
    fn compute_ts_writers_of(&self, g: &QueueInner) -> [Option<Fence>; COMPUTE_CHANNELS_MAX] {
        let mut writers = [const { None }; COMPUTE_CHANNELS_MAX];
        writers[0] = if self.spec.is_classic() {
            g.own_compute.timestamps_writer(&self.stamp_slot)
        } else { self.stamp_slot.host_timestamps_writer() };
        for (w, sib) in writers[1..].iter_mut().zip(g.sksm_siblings.iter()) {
            *w = sib.slot.host_timestamps_writer();
        }
        writers
    }
    fn render_ts_writers_of(&self, g: &QueueInner) -> [Option<Fence>; RENDER_PAIRS_MAX] {
        [
            if self.spec.is_classic() {
                self.vm.classic_render_ts_writer()
            } else {
                self.render_stamp_slot.host_timestamps_writer()
            },
            g.render_sibling
                .as_ref()
                .and_then(|sib| sib.slot.host_timestamps_writer()),
        ]
    }
    fn render_pending_of(&self, g: &QueueInner) -> [Option<Fence>; RENDER_PAIRS_MAX] {
        let mut pending = [const { None }; RENDER_PAIRS_MAX];
        pending[0] = if self.spec.is_classic() {
            self.vm.latest_classic_render_fence()
        } else { self.render_stamp_slot.latest_pending() };
        pending[1] = g.render_sibling.as_ref().and_then(|sib| sib.slot.latest_pending());
        pending
    }
    fn render_overlap(
        &self, g: &QueueInner, footprint: &Footprint, pair: Option<usize>, after: u64,
    ) -> Option<(usize, (u32, u64), u64)> {
        let live = g.render_live.as_ref()?;
        find_live_render_overlap(
            live, self.render_pairs, self.render_retired(g), footprint, pair, after,
        )
    }
    fn render_retired(&self, g: &QueueInner) -> [u64; RENDER_PAIRS_MAX] {
        [
            self.render_stamp_slot.retired_lockless(),
            g.render_sibling.as_ref().map_or(u64::MAX, |sib| sib.slot.retired_lockless()),
        ]
    }
    #[inline(never)]
    fn g17p_missing_kick_wait(
        &self, g: &QueueInner, cmd: &DecodedCmd, is_compute: bool, rend_pair: usize,
    ) -> Option<Fence> {
        if is_compute {
            let target = ring::render_target(cmd)?;
            for pair in 0..self.render_pairs {
                let slot = match pair {
                    0 => &self.render_stamp_slot,
                    _ => match g.render_sibling.as_ref() {
                        Some(sib) => &sib.slot,
                        None => continue,
                    },
                };
                if g.last_fs_kick[pair].is_some() && !slot.has_recovery_cancelled() {
                    continue;
                }
                if !self.render_busy(g, pair) {
                    continue;
                }
                let through = g.render_log.through(target, pair);
                if let Some(f) = g17p_uncovered_render_fence(slot, g.last_fs_kick[pair], through) {
                    return Some(f);
                }
            }
            return None;
        }
        let (ta, frag) = ring::render_compute_targets(cmd);
        if let Some(target) = ta.max(frag) {
            if (g.last_comp_kick[0].is_none() || self.stamp_slot.has_recovery_cancelled())
                && self.stamp_slot.in_flight() > 0
            {
                let through = g.comp_log.through(target, 0);
                if let Some(f) =
                    g17p_uncovered_compute_fence(&self.stamp_slot, g.last_comp_kick[0], through)
                {
                    return Some(f);
                }
            }
        }
        if self.render_pairs > 1 {
            let other_pair = 1 - rend_pair;
            let prefix = render_prefix_target(cmd);
            if prefix != 0 {
                let slot = match other_pair {
                    0 => Some(&self.render_stamp_slot),
                    _ => g.render_sibling.as_ref().map(|sib| &sib.slot),
                };
                if let Some(slot) = slot {
                    if (g.last_fs_kick[other_pair].is_none() || slot.has_recovery_cancelled())
                        && self.render_busy(g, other_pair)
                    {
                        let through = g.render_log.through(prefix, other_pair);
                        if let Some(f) =
                            g17p_uncovered_render_fence(slot, g.last_fs_kick[other_pair], through)
                        {
                            return Some(f);
                        }
                    }
                }
            }
        }
        None
    }
    fn keep_surviving_kicks(&self, g: &mut QueueInner) {
        let QueueInner { last_comp_kick, last_fs_kick, sksm_siblings, render_sibling, .. } = g;
        for (ch, last) in last_comp_kick.iter_mut().enumerate() {
            let slot = match ch {
                0 => Some(&*self.stamp_slot),
                _ => sksm_siblings.get(ch - 1).map(|sib| &*sib.slot),
            };
            *last = surviving_kick(*last, slot.and_then(StampSlot::surviving_kick));
        }
        for (pair, last) in last_fs_kick.iter_mut().enumerate() {
            let slot = match pair {
                0 => Some(&*self.render_stamp_slot),
                _ => render_sibling.as_ref().map(|sib| &*sib.slot),
            };
            *last = surviving_kick(*last, slot.and_then(StampSlot::surviving_kick));
        }
    }
    fn render_busy(&self, g: &QueueInner, pair: usize) -> bool {
        match pair {
            0 => self.render_stamp_slot.in_flight() > 0,
            _ => g.render_sibling.as_ref().is_some_and(|sib| sib.slot.in_flight() > 0),
        }
    }
    #[allow(clippy::type_complexity)]
    fn pending(&self) -> (
        [Option<Fence>; COMPUTE_CHANNELS_MAX], [Option<Fence>; RENDER_PAIRS_MAX],
        [Option<Fence>; FOREIGN_TS_MAX],
    ) {
        let mut g = self.inner.lock();
        (
            self.compute_pending_of(&g), self.render_pending_of(&g),
            g.foreign_ts_writers.snapshot_pending(),
        )
    }
    fn pick_render_pair(
        &self,
        g: &mut QueueInner,
        join: Option<usize>,
        burst: bool,
        sibling_ready: bool,
        from_kick: bool,
        unclaim_sibling: &mut bool,
    ) -> Option<usize> {
        let mut pairs = [(0usize, 0u64, false); RENDER_PAIRS_MAX];
        let own = &self.render_stamp_slot;
        pairs[0] = (own.in_flight(), g.render_order[0], own.sustained());
        if let Some(sib) = g.render_sibling.as_ref() {
            pairs[1] = (sib.slot.in_flight(), g.render_order[1], sib.slot.sustained());
        } else if !from_kick {
            if g.render_sibling_claimed {
                *unclaim_sibling = true;
                g.render_sibling_claimed = false;
            }
        } else if !g.render_sibling_claimed
            && shim::timer_ns() >= g.render_sibling_backoff_until
            && render_sibling_demand(pairs[0].0, !g.backlog[LANE_RENDER].is_empty(), burst)
        {
            g.render_sibling_claimed = self.try_claim_render_sibling();
        }
        let held = usable_render_pairs(
            g.render_sibling_claimed,
            self.fw.first_graph_waits().load(Ordering::Acquire) != 0,
            sibling_ready,
        );
        let spread = burst && held > 1;
        let pair =
            render_pair(&pairs[..held], render_depth(true, RENDER_PAIRS_MAX), join, spread);
        g.render_seq = g.render_seq.wrapping_add(1);
        g.render_order[pair] = g.render_seq;
        Some(pair)
    }
    fn try_claim_render_sibling(&self) -> bool {
        let Some(mut owners) = self.fw.render_sibling_owners().try_lock() else { return false; };
        let me = core::ptr::from_ref(self);
        if owners.iter().any(|o| core::ptr::eq(o.0, me)) { return true; }
        if self.fw.render_pair_demand(owners.len()) + 1 > crate::fw::SKSM_RENDER_GRAPH_SLOTS {
            return false;
        }
        owners.push_within_capacity(SiblingOwner(me)).is_ok()
    }
    fn unclaim_render_sibling(&self) {
        let me = core::ptr::from_ref(self);
        self.fw.render_sibling_owners().lock().retain(|o| !core::ptr::eq(o.0, me));
    }
    fn unclaim_render_sibling_if_unclaimed(&self) {
        let me = core::ptr::from_ref(self);
        let mut owners = self.fw.render_sibling_owners().lock();
        if !self.inner.lock().render_sibling_claimed { owners.retain(|o| !core::ptr::eq(o.0, me)); }
    }
    #[inline(never)]
    fn alloc_render_retained(depth: usize) -> Result<KVVec<Option<Retained>>> {
        let mut retained = KVVec::new();
        retained.resize(depth, None, GFP_KERNEL)?;
        Ok(retained)
    }

    fn build_render_sibling(
        &self, ddev: &AuroraDrmDevice<kernel::drm::Registered>, claim: QuotaClaim,
    ) -> Result<RenderSibling> {
        let retained = if !self.spec.is_m5_family() {
            Self::alloc_render_retained(render_depth(false, self.render_pairs))?
        } else {
            KVVec::new()
        };
        let slot =
            Arc::pin_init(StampSlot::new(self.qid(), self.vm.status_page_ptr()), GFP_KERNEL)?;
        slot.set_usage(self.usage.clone());
        slot.set_allowance(self.render_stamp_slot.allowance_ms());
        let graph = SksmRenderGraph::checkout_or_create(
            ddev, self.fw.clone(), &self.vm, self.spec, &self.policy, self.owner_pid,
            self.sksm_ctx()?, &slot, 1,
        )?;
        Ok(RenderSibling {
            graph, slot, claim: Some(claim), retained, replay_seen: 0, drain_wait_since: 0,
        })
    }
    #[inline(never)]
    #[allow(clippy::too_many_arguments)]
    fn prepare_kick_unlocked(
        &self, ddev: &AuroraDrmDevice<kernel::drm::Registered>, prod_bytes: u32,
        scratch: &mut KickScratch,
        pool_claim: &mut [Option<G17pCompPoolClaim<'_>>; 2],
        pkt_buf: &mut [u8], plan: &mut KeepPlan, publishes: bool,
    ) -> Result<KVec<(u32, KBox<TsDropNode>)>> {
        let (cons_start, ring_vmap_ptr) = {
            let g = self.inner.lock();
            if g.destroyed || g.closed != Closed::Open
                || self.vm.is_faulted() || prod_bytes.wrapping_sub(g.cons_bytes) > self.ring_bytes {
                return Ok(KVec::new());
            }
            (g.cons_bytes, g.ring_vmap_ptr)
        };
        // SAFETY: the ring BO's vmap covers `self.ring_bytes` bytes of the pinned shmem BO and
        // `self.pending_kick` serializes all `KICK` ioctls (only `KICK` advances `cons_bytes`).
        let ring_view =
            unsafe { ring::RingView::from_raw(ring_vmap_ptr, self.ring_bytes as usize) };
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
        let classic = self.spec.is_classic();
        let is_m5 = self.spec.is_m5_family();
        let compute_pkt = uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE as u16;
        let mut cons = cons_start;
        let KickScratch { cmd, decoded, render_targets, prepared_ts, .. } = scratch;
        let mut prepared_ts = core::mem::take(prepared_ts);
        prepared_ts.clear();
        decoded.begin(cons_start, prod_bytes);
        let mut cmd_count = 0usize;
        if self.spec.is_tier3() {
            /* Tier 3 plans nothing ahead: resolve timestamps and retain the decoded batch so
             * `kick_tier3` does not re-read the ring for kicks up to `KICK_BATCH` commands. */
            while let Some(is_nop) = ring::read_next_into(
                ring_view, ring_mask, &mut cons, prod_bytes, pkt_buf, &render_limits, None,
                cmd,
            )? {
                if is_nop { continue; }
                if let Some(writes) = self.resolve_timestamps(cmd, cmd.pkt_type == compute_pkt)? {
                    prepared_ts.push((cmd.end_cons, writes), GFP_KERNEL)?;
                }
                decoded.push(cmd);
                cmd_count += 1;
            }
            if cmd_count > BUDGET_COMMANDS { return Err(ENOSPC); }
            decoded.finish(cons);
            return Ok(prepared_ts);
        }
        let mut computes = false;
        let mut channels = self.spec.compute_channels();
        let mut computes_non_scs = false;
        let mut renders = false;
        let mut render_count = 0usize;
        let mut scs = crate::rt::classic::Seeds::default();
        let mut render_scs = crate::rt::classic::Seeds::default();
        let mut max_m5_comp: Option<PoolGeometry> = None;
        let mut max_g18_comp: Option<hal400::ComputePoolHwm> = None;
        let mut max_g17p_comp = 0usize;
        let mut max_m5_rend: Option<PoolGeometry> = None;
        let mut render_targets = ScratchVec::new(render_targets, RENDER_TARGETS_SCRATCH_CAP);
        let mut need_g17p_mesh = false;
        let mut need_m5_mesh = false;
        let mut large_m5_render = false;
        #[inline(never)]
        fn push_render_target(
            dst: &mut KVec<(SksmTargetLayout, uapi::drm_aurora_pkt_render)>,
            layout: SksmTargetLayout,
            pkt: &uapi::drm_aurora_pkt_render,
        ) -> Result {
            dst.push((layout, *pkt), GFP_KERNEL).map_err(Into::into)
        }
        while let Some(is_nop) = ring::read_next_into(
            ring_view, ring_mask, &mut cons, prod_bytes, pkt_buf, &render_limits,
            compute_resources.as_ref(), cmd,
        )? {
            self.plan_fits(cmd)?;
            if is_nop { continue; }
            decoded.push(cmd);
            cmd_count += 1;
            let is_compute = cmd.pkt_type == compute_pkt;
            if cmd.has_timestamps {
                if let Some(writes) = self.resolve_timestamps(cmd, is_compute)? {
                    prepared_ts.push((cmd.end_cons, writes), GFP_KERNEL)?;
                }
            }
            if is_compute {
                computes = true;
                let cost = cmd.compute.compute_flags & ring::COST_MASK;
                if cost != 0 && cmd.compute.prior_compute == 0 && cmd.compute.compute_flags
                        & uapi::drm_aurora_compute_flags_DRM_AURORA_COMPUTE_VISIBLE_COMPLETION != 0
                    && compute_spread(cost, self.stamp_slot.sustained()) {
                    channels = COMPUTE_CHANNELS_MAX;
                }
                if classic {
                    let s = crate::rt::classic::Seeds::compute(
                        self.num_cores, cmd.compute_ray.gen1.pages(),
                    )?;
                    if s.needed == 0 { computes_non_scs = true; }
                    scs = scs.fold(s);
                } else if self.spec.is_hal400() {
                    if cmd.has_resources {
                        let req = cmd.compute_plan.g18_hwm();
                        max_g18_comp = Some(match max_g18_comp {
                            Some(cur) => cur.union(req, self.num_cores)?,
                            None => req,
                        });
                    }
                } else if is_m5 {
                    let need = self.compute_pool_need(cmd)?;
                    if need > 0
                        && max_m5_comp.is_none_or(|g| cmd.compute_plan.geometry.blocks > g.blocks) {
                        max_m5_comp = Some(cmd.compute_plan.geometry);
                    }
                } else { max_g17p_comp = max_g17p_comp.max(self.compute_pool_need(cmd)?); }
            } else {
                renders = true;
                render_count += 1;
                if classic {
                    let s = crate::rt::classic::Seeds::render(
                        self.num_cores, self.num_clusters,
                        cmd.render_ray.map(|r| r.scratch.pages()), self.render_scs,
                    )?;
                    render_scs = render_scs.fold(s);
                } else {
                    let layout = self.sksm_target_layout(cmd);
                    let covered = render_targets.iter().any(|(l, _)| {
                        l.tpc >= layout.tpc && l.record >= layout.record
                            && l.tilemap >= layout.tilemap && l.segment >= layout.segment
                    });
                    if !covered { push_render_target(&mut render_targets, layout, &cmd.render)?; }
                    if is_m5 {
                        if !large_m5_render
                            && m5_tvb_should_latch(0, cmd.render.width_px, cmd.render.height_px) {
                            large_m5_render = true;
                        }
                        let need = self.m5_render_need(cmd)?;
                        if max_m5_rend.is_none_or(|g| need.blocks > g.blocks) {
                            max_m5_rend = Some(need);
                        }
                        if cmd.has_resources
                            && cmd.render_plan.mesh_class == resources::MESH_CLASS_TASK {
                            need_m5_mesh = true;
                        }
                    } else if cmd.render.render_flags
                        & uapi::drm_aurora_render_flags_DRM_AURORA_RENDER_MESH_OUTPUT != 0 {
                        need_g17p_mesh = true;
                    }
                }
            }
        }
        // Such a kick could fill the whole backlog budget on its own.
        if cmd_count > BUDGET_COMMANDS { return Err(ENOSPC); }
        decoded.finish(cons);
        /* Claim only the engines this submit uses: an engine it leaves alone may give back its
         * idle graph, pool or QID meanwhile (`park_idle_queue`). */
        if !computes { pool_claim[0] = None; }
        if !renders { pool_claim[1] = None; }
        if classic { plan.reserve_classic(cmd_count)?; }
        if publishes { plan.reserve_fences(cmd_count)?; }
        let min_room = cmd_count.max(1);
        if classic {
            let (grow_caps, mut backlog_renders) = {
                let g = self.inner.lock();
                let caps = [
                    g.backlog[0].needs_grow(min_room),
                    g.backlog[1].needs_grow(min_room),
                ];
                let br = if renders && caps.iter().all(Option::is_none) {
                    Some(
                        g.backlog
                            .iter()
                            .flat_map(Fifo::iter)
                            .flat_map(|d| d.cmds.iter().skip(d.next))
                            .filter(|c| c.pkt_type != compute_pkt)
                            .count(),
                    )
                } else {
                    None
                };
                (caps, br)
            };
            for (l, cap) in grow_caps.into_iter().enumerate() {
                if let Some(cap) = cap {
                    let new_slots = KVVec::with_capacity(cap, GFP_KERNEL)?;
                    let old = {
                        let mut g = self.inner.lock();
                        if g.backlog[l].needs_grow(min_room).is_some() {
                            Some(g.backlog[l].grow_into(new_slots))
                        } else { Some(new_slots) }
                    };
                    drop(old);
                }
            }
            if scs.needed != 0 && self.vm.classic_scs_seeds() == 0 {
                self.vm.ensure_classic_scs(ddev, &self.fw, scs.pool)?;
            }
            if computes_non_scs && !self.vm.classic_compute_ready() {
                self.vm.ensure_classic_compute_mapped(ddev, &self.fw)?;
            }
            if renders {
                let backlog_renders = backlog_renders.take().unwrap_or_else(|| {
                    let g = self.inner.lock();
                    g.backlog
                        .iter()
                        .flat_map(Fifo::iter)
                        .flat_map(|d| d.cmds.iter().skip(d.next))
                        .filter(|c| c.pkt_type != compute_pkt)
                        .count()
                });
                let min_slots = render_count.saturating_add(backlog_renders);
                self.vm.claim_classic_render_at_kick()?;
                self.vm.ensure_classic_render_ready(
                    ddev, &self.fw, &self.usage, false, min_slots,
                )?;
                if render_scs.needed != 0 {
                    if self.vm.classic_scs_render_seeds() == 0 {
                        self.vm.ensure_classic_scs_render(ddev, &self.fw, render_scs.pool)?;
                    }
                    if let Some(pair_id) = self.vm.classic_render_mapped_pair_id() {
                        if !self.vm.classic_scs_render_ready(render_scs.needed, pair_id)? {
                            self.vm.prepare_classic_scs_render(pair_id)?;
                        }
                    }
                }
            }
            return Ok(prepared_ts);
        }
        let g17p_rend_blocks = if renders { self.g17p_render_need()? } else { 0 };
        let has_render_burst = || {
            render_count >= 2
                && decoded.complete
                && (0..decoded.cmds.len()).any(|ci| independent_render_burst(&decoded.cmds, ci))
        };
        if self.prepare_sksm_fast_check(
            min_room, computes, renders, channels, is_m5, max_g18_comp, max_m5_comp,
            max_g17p_comp, &render_targets, need_m5_mesh, need_g17p_mesh, large_m5_render,
            max_m5_rend, g17p_rend_blocks, &has_render_burst,
        ) {
            return Ok(prepared_ts);
        }
        for l in 0..LANES {
            let grow_cap = self.inner.lock().backlog[l].needs_grow(min_room);
            if let Some(cap) = grow_cap {
                let new_slots = KVVec::with_capacity(cap, GFP_KERNEL)?;
                let old = {
                    let mut g = self.inner.lock();
                    if g.backlog[l].needs_grow(min_room).is_some() {
                        Some(g.backlog[l].grow_into(new_slots))
                    } else { Some(new_slots) }
                };
                drop(old);
            }
        }
        #[inline(never)]
        fn update_bl_target(
            slot: &mut Option<KBox<(SksmTargetLayout, uapi::drm_aurora_pkt_render)>>,
            layout: SksmTargetLayout,
            pkt: &uapi::drm_aurora_pkt_render,
        ) {
            if let Some(b) = slot.as_deref_mut() {
                b.0 = layout;
                b.1 = *pkt;
            } else if let Ok(b) = KBox::new((layout, *pkt), GFP_KERNEL) {
                *slot = Some(b);
            }
        }
        let (bl_tpc, bl_rec, bl_seg) = {
            let g = self.inner.lock();
            let mut bl_tpc: Option<KBox<(SksmTargetLayout, uapi::drm_aurora_pkt_render)>> = None;
            let mut bl_rec: Option<KBox<(SksmTargetLayout, uapi::drm_aurora_pkt_render)>> = None;
            let mut bl_seg: Option<KBox<(SksmTargetLayout, uapi::drm_aurora_pkt_render)>> = None;
            for d in g.backlog.iter().flat_map(Fifo::iter) {
                for cmd in d.cmds.iter().skip(d.next) {
                    if cmd.pkt_type == compute_pkt {
                        if self.spec.is_hal400() {
                            if cmd.has_resources {
                                let req = cmd.compute_plan.g18_hwm();
                                if let Ok(next) = match max_g18_comp {
                                    Some(cur) => cur.union(req, self.num_cores),
                                    None => Ok(req),
                                } {
                                    max_g18_comp = Some(next);
                                }
                            }
                        } else if is_m5 {
                            if let Ok(need) = self.compute_pool_need(cmd) {
                                if need > 0 && max_m5_comp
                                        .is_none_or(|m| cmd.compute_plan.geometry.blocks > m.blocks)
                                {
                                    max_m5_comp = Some(cmd.compute_plan.geometry);
                                }
                            }
                        } else if let Ok(need) = self.compute_pool_need(cmd) {
                            max_g17p_comp = max_g17p_comp.max(need);
                        }
                    } else {
                        let layout = self.sksm_target_layout(cmd);
                        if bl_tpc.as_deref()
                            .is_none_or(|(l, _)| layout.tpc > l.tpc || layout.tilemap > l.tilemap) {
                            update_bl_target(&mut bl_tpc, layout, &cmd.render);
                        }
                        if bl_rec.as_deref().is_none_or(|(l, _)| layout.record > l.record) {
                            update_bl_target(&mut bl_rec, layout, &cmd.render);
                        }
                        if bl_seg.as_deref().is_none_or(|(l, _)| layout.segment > l.segment) {
                            update_bl_target(&mut bl_seg, layout, &cmd.render);
                        }
                        if is_m5 {
                            if let Ok(need) = self.m5_render_need(cmd) {
                                if max_m5_rend.is_none_or(|m| need.blocks > m.blocks) {
                                    max_m5_rend = Some(need);
                                }
                            }
                            if cmd.has_resources
                                && cmd.render_plan.mesh_class == resources::MESH_CLASS_TASK {
                                need_m5_mesh = true;
                            }
                        } else if cmd.render.render_flags
                            & uapi::drm_aurora_render_flags_DRM_AURORA_RENDER_MESH_OUTPUT != 0 {
                            need_g17p_mesh = true;
                        }
                    }
                }
            }
            (bl_tpc, bl_rec, bl_seg)
        };
        for item in [bl_tpc, bl_rec, bl_seg].into_iter().flatten() {
            let covered = render_targets.iter().any(|(l, _)| {
                l.tpc >= item.0.tpc && l.record >= item.0.record
                    && l.tilemap >= item.0.tilemap && l.segment >= item.0.segment
            });
            if !covered { push_render_target(&mut render_targets, item.0, &item.1)?; }
        }
        if computes {
            let built = build_unlocked(
                &self.inner,
                |g| {
                    g.last_use_ns[0] = fence::now_ns();
                    (g.closed == Closed::Open && !self.vm.is_faulted() && g.sksm_compute.is_none())
                        .then_some(())
                },
                |()| {
                    let qid = self.compute_qid()?;
                    SksmComputeGraph::checkout_or_create(
                        ddev, &self.fw, &self.vm, self.spec, qid, &self.policy, self.owner_pid,
                        self.sksm_ctx()?, &self.stamp_slot,
                    )
                },
                |g, sc| {
                    if g.closed == Closed::Open && !self.vm.is_faulted() && g.sksm_compute.is_none()
                    {
                        g.sksm_compute = Some(sc);
                        None
                    } else { Some(sc) }
                },
            )?;
            if let Built::Returned(sc) = built {
                let qid = sc.qid;
                if self.release_sksm_compute(sc, &self.stamp_slot, &mut None, false) {
                    let _ = self.qid.compare_exchange(
                        qid, NO_QID, Ordering::AcqRel, Ordering::Acquire,
                    );
                    self.vm.note_quarantine();
                }
            }
        }
        if renders {
            let need_claim = {
                let mut g = self.inner.lock();
                g.last_use_ns[1] = fence::now_ns();
                g.closed == Closed::Open && !self.vm.is_faulted()
                    && g.sksm_render.is_none() && g.sksm_render_claim.is_none()
            };
            if need_claim {
                let claim = self.quota.claim(QuotaKind::SksmRenderGraph)?;
                let leftover = {
                    let mut g = self.inner.lock();
                    if g.sksm_render.is_none() && g.sksm_render_claim.is_none() {
                        g.sksm_render_claim = Some(claim);
                        None
                    } else { Some(claim) }
                };
                drop(leftover);
            }
            let built = build_unlocked(
                &self.inner,
                |g| {
                    (g.closed == Closed::Open && !self.vm.is_faulted()
                        && g.sksm_render.is_none() && g.sksm_render_claim.is_some()).then_some(())
                },
                |()| {
                    self.park_retry(Park::Render, || self.fw.sksm_render_slots_full(), || {
                        SksmRenderGraph::checkout_or_create(
                            ddev, self.fw.clone(), &self.vm, self.spec, &self.policy,
                            self.owner_pid, self.sksm_ctx()?, &self.render_stamp_slot, 0,
                        )
                    })
                },
                |g, sr| {
                    if g.closed == Closed::Open && !self.vm.is_faulted() && g.sksm_render.is_none() {
                        g.sksm_render = Some(sr);
                        None
                    } else { Some(sr) }
                },
            )?;
            if let Built::Returned(sr) = built {
                if self.release_sksm_render(sr, &self.render_stamp_slot, &mut None, false) {
                    self.vm.note_quarantine();
                }
            }
        }
        if computes && channels > 1 {
            let want_sib = {
                let g = self.inner.lock();
                g.closed == Closed::Open && !self.vm.is_faulted()
                    && g.sksm_compute.is_some() && shim::timer_ns() >= g.sibling_backoff_until
                    && 1 + g.sksm_siblings.len() < channels
                    && (self.stamp_slot.in_flight() > 0 || !g.backlog[LANE_COMPUTE].is_empty())
            };
            if want_sib {
                let sibling = self.quota.claim(QuotaKind::Queue)
                    .and_then(|claim| self.build_compute_sibling(ddev, claim));
                if let Ok(mut sib) = sibling {
                    let sized = if self.spec.is_hal400() {
                        if let Some(hwm) = max_g18_comp {
                            self.presize_new_g18_compute_sibling(ddev, &mut sib.graph, hwm)
                        } else { Ok(()) }
                    } else if is_m5 {
                        if let Some(geom) = max_m5_comp {
                            self.presize_new_compute_sibling(ddev, &mut sib.graph, geom)
                        } else { Ok(()) }
                    } else { Ok(()) };
                    let rejected = if sized.is_ok() {
                        let mut g = self.inner.lock();
                        if g.closed == Closed::Open && !self.vm.is_faulted()
                            && 1 + g.sksm_siblings.len() < channels {
                            let err = g.sksm_siblings.push_within_capacity(sib).err().map(|e| e.0);
                            if err.is_none() {
                                self.sync_has_sibling_stamps(&g);
                            }
                            err
                        } else { Some(sib) }
                    } else {
                        self.inner.lock().sibling_backoff_until =
                            shim::timer_ns().saturating_add(SIBLING_HEADROOM_BACKOFF_NS);
                        Some(sib)
                    };
                    if let Some(sib) = rejected { self.unbuild_compute_sibling(sib); }
                } else {
                    self.inner.lock().sibling_backoff_until =
                        shim::timer_ns().saturating_add(SIBLING_HEADROOM_BACKOFF_NS);
                }
            }
        }
        if computes {
            let n_ch = 1 + self.inner.lock().sksm_siblings.len();
            for ch in 0..n_ch {
                self.ensure_sksm_compute_bulk_unlocked(ddev, ch)?;
            }
            if self.spec.is_hal400() {
                if let Some(hwm) = max_g18_comp {
                    for ch in 0..n_ch {
                        self.prepare_g18_compute_pool_unlocked(ddev, ch, hwm)?;
                    }
                }
            } else if is_m5 {
                if let Some(geom) = max_m5_comp {
                    for ch in 0..n_ch {
                        self.prepare_sksm_pool_unlocked(ddev, false, ch, Some(geom), geom.blocks)?;
                    }
                }
            } else if max_g17p_comp > 0 {
                self.prepare_sksm_pool_unlocked(ddev, false, 0, None, max_g17p_comp)?;
            }
        }
        if renders {
            // Prepare mandatory primary pair 0 FIRST so primary progress never depends on
            // optional sibling pair 1.
            if large_m5_render {
                self.inner.lock().want_tvb_promote = true;
            }
            self.ensure_sksm_render_bulk_unlocked(ddev, 0)?;
            self.prepare_render_pair_unlocked(
                ddev, 0, &render_targets, need_m5_mesh, need_g17p_mesh, max_m5_rend,
                g17p_rend_blocks,
            )?;
            // Optional sibling pair 1: demand-allocated when parallel render demand exists
            // (including independent render bursts), prepared best-effort without evicting
            // other clients' pools or failing KICK.
            if self.render_pairs > 1 {
                let now = shim::timer_ns();
                let (need_build, has_sib, backoff_ok) = {
                    let mut g = self.inner.lock();
                    let ok = g.closed == Closed::Open
                        && !self.vm.is_faulted()
                        && g.sksm_render.is_some();
                    let backoff_ok = ok && now >= g.render_sibling_backoff_until;
                    let has_sib = ok && g.render_sibling.is_some();
                    let need_build = backoff_ok
                        && !has_sib
                        && (g.render_sibling_claimed
                            || render_sibling_demand(
                                self.render_stamp_slot.in_flight(),
                                !g.backlog[LANE_RENDER].is_empty(),
                                has_render_burst(),
                            ));
                    if need_build && !g.render_sibling_claimed {
                        g.render_sibling_claimed = self.try_claim_render_sibling();
                    }
                    (need_build && g.render_sibling_claimed, has_sib, backoff_ok)
                };
                if need_build {
                    let built = self.quota.claim(QuotaKind::SksmSecondGraph)
                        .and_then(|claim| self.build_render_sibling(ddev, claim));
                    match built {
                        Ok(mut sib) => {
                            let sized = self.presize_new_render_sibling(
                                ddev, &mut sib.graph, &render_targets, need_m5_mesh, max_m5_rend,
                            );
                            let (rejected, failed) = if sized.is_ok() {
                                let mut g = self.inner.lock();
                                if g.closed == Closed::Open && !self.vm.is_faulted()
                                    && g.render_sibling.is_none() && g.render_sibling_claimed {
                                    if !sib.retained.is_empty() {
                                        if let Some(worker) = g.worker.as_ref() {
                                            sib.slot.set_replay_worker(worker.as_raw());
                                        }
                                    }
                                    g.render_sibling = Some(sib);
                                    self.sync_has_sibling_stamps(&g);
                                    (None, false)
                                } else { (Some(sib), false) }
                            } else {
                                let mut g = self.inner.lock();
                                g.render_sibling_backoff_until =
                                    shim::timer_ns().saturating_add(SIBLING_HEADROOM_BACKOFF_NS);
                                g.render_sibling_claimed = false;
                                (Some(sib), true)
                            };
                            if let Some(mut sib) = rejected {
                                self.release_sksm_render(sib.graph, &sib.slot, &mut sib.claim, false);
                            }
                            if failed {
                                self.unclaim_render_sibling_if_unclaimed();
                            }
                        }
                        Err(_) => {
                            let mut g = self.inner.lock();
                            g.render_sibling_backoff_until =
                                shim::timer_ns().saturating_add(SIBLING_HEADROOM_BACKOFF_NS);
                            g.render_sibling_claimed = false;
                            drop(g);
                            self.unclaim_render_sibling_if_unclaimed();
                        }
                    }
                }
                let prepare_sib = (has_sib && backoff_ok)
                    || (need_build && self.inner.lock().render_sibling.is_some());
                if prepare_sib {
                    let sib_res = self.ensure_sksm_render_bulk_unlocked(ddev, 1).and_then(|()| {
                        self.prepare_render_pair_unlocked(
                            ddev, 1, &render_targets, need_m5_mesh, need_g17p_mesh, max_m5_rend,
                            g17p_rend_blocks,
                        )
                    });
                    if sib_res.is_err() {
                        self.inner.lock().render_sibling_backoff_until =
                            shim::timer_ns().saturating_add(SIBLING_HEADROOM_BACKOFF_NS);
                    }
                }
            }
        }
        Ok(prepared_ts)
    }
    /// Steady-state SKSM preparation fast path: verify backlog, graph, sibling, bulk, target,
    /// mesh, TVB, and pool readiness under a single `Queue::inner` lock. Returns `false` if any
    /// resource requires allocation, growth, target retirement sweep, or backlog scanning so the
    /// caller runs the unlocked slow path.
    #[inline(never)]
    #[allow(clippy::too_many_arguments)]
    fn prepare_sksm_fast_check(
        &self,
        min_room: usize,
        computes: bool,
        renders: bool,
        channels: usize,
        is_m5: bool,
        max_g18_comp: Option<hal400::ComputePoolHwm>,
        max_m5_comp: Option<PoolGeometry>,
        max_g17p_comp: usize,
        render_targets: &[(SksmTargetLayout, uapi::drm_aurora_pkt_render)],
        need_m5_mesh: bool,
        need_g17p_mesh: bool,
        large_m5_render: bool,
        max_m5_rend: Option<PoolGeometry>,
        g17p_rend_blocks: usize,
        has_render_burst: &impl Fn() -> bool,
    ) -> bool {
        let mut g = self.inner.lock();
        for l in 0..LANES {
            if g.backlog[l].needs_grow(min_room).is_some() || !g.backlog[l].is_empty() {
                return false;
            }
        }
        if computes || renders {
            let now = fence::now_ns();
            if computes { g.last_use_ns[0] = now; }
            if renders { g.last_use_ns[1] = now; }
        }
        if g.closed != Closed::Open || self.vm.is_faulted() {
            return true;
        }
        if computes {
            if g.sksm_compute.is_none() {
                return false;
            }
            if channels > 1
                && 1 + g.sksm_siblings.len() < channels
                && self.stamp_slot.in_flight() > 0
                && shim::timer_ns() >= g.sibling_backoff_until
            {
                return false;
            }
            let n_ch = 1 + g.sksm_siblings.len();
            for ch in 0..n_ch {
                let sc = if ch == 0 {
                    g.sksm_compute.as_deref_mut()
                } else {
                    g.sksm_siblings.get_mut(ch - 1).map(|s| &mut *s.graph)
                };
                let Some(sc) = sc else { return false; };
                if sc.bulk.is_none() {
                    return false;
                }
                if self.spec.is_hal400() {
                    if let Some(hwm) = max_g18_comp {
                        if let Some(p) = sc.grown_pool.as_mut() { p.note_need(hwm.blocks); }
                        if !sc.g18_hwm.is_some_and(|cur| {
                            cur.covers(&hwm) && sc.pool_blocks() >= cur.blocks
                        }) {
                            return false;
                        }
                    }
                } else if is_m5 {
                    if let Some(geom) = max_m5_comp {
                        if let Some(p) = sc.grown_pool.as_mut() { p.note_need(geom.blocks); }
                        if sc.pool_blocks() < geom.blocks {
                            return false;
                        }
                    }
                } else if max_g17p_comp > 0 && ch == 0 {
                    if let Some(p) = sc.grown_pool.as_mut() { p.note_need(max_g17p_comp); }
                    if sc.pool_blocks() < max_g17p_comp {
                        return false;
                    }
                }
            }
        }
        if renders {
            if g.sksm_render.is_none() {
                return false;
            }
            let sib_backoff_ok = shim::timer_ns() >= g.render_sibling_backoff_until;
            if self.render_pairs > 1
                && g.render_sibling.is_none()
                && sib_backoff_ok
                && (g.render_sibling_claimed
                    || render_sibling_demand(
                        self.render_stamp_slot.in_flight(),
                        false,
                        has_render_burst(),
                    ))
            {
                return false;
            }
            let want_tvb = g.want_tvb_promote || large_m5_render;
            let n_pairs = if g.render_sibling.is_some() && sib_backoff_ok { 2 } else { 1 };
            for pair in 0..n_pairs {
                let in_flight = match pair {
                    0 => self.render_stamp_slot.in_flight(),
                    _ => g.render_sibling.as_ref().map_or(0, |s| s.slot.in_flight()),
                };
                let Ok(sr) = g.render_graph(pair) else { return false; };
                if sr.bulk.is_none() || sr.targets.has_retired() {
                    return false;
                }
                for (layout, _) in render_targets.iter() {
                    if !sr.targets.holds(layout) {
                        return false;
                    }
                }
                if need_m5_mesh && sr.mesh_storage.is_none() {
                    return false;
                }
                if is_m5 {
                    if sr.submitted != 0 && in_flight == 0 {
                        if sr.idle_heap_target().is_some() {
                            return false;
                        }
                        let promo_target = 77usize.min(sr.pb_layout.slots / 3);
                        let cur_grown = sr
                            .tvb_growth
                            .try_lock()
                            .map_or(promo_target, |tg| tg.grown);
                        let promoted = sr.tvb_blocks + cur_grown >= promo_target;
                        if m5_tvb_should_promote(
                            want_tvb,
                            promoted,
                            sr.submitted,
                            in_flight,
                            || {
                                sr.tvb_deferred.is_some_and(|t| {
                                    Instant::<Monotonic>::now() - t < TVB_GROWTH_RETRY
                                })
                            },
                            || sr.is_drained(),
                        ) {
                            return false;
                        }
                    }
                } else if need_g17p_mesh {
                    if sr.tvb_blocks + sr.tvb_growth.lock().grown < G17P_MESH_TVB_BLOCKS {
                        return false;
                    }
                } else if sr.g17p_auto_tvb_target().is_some() {
                    return false;
                }
                if is_m5 {
                    if let Some(geom) = max_m5_rend {
                        if let Some(p) = sr.plan_pool.as_mut() { p.note_need(geom.blocks); }
                        if !sr.plan_pool_holds(&geom) {
                            return false;
                        }
                    }
                } else if g17p_rend_blocks > 0 {
                    if let Some(p) = sr.plan_pool.as_mut() { p.note_need(g17p_rend_blocks); }
                    if g17p_rend_blocks > sr.g17p_pool_blocks() {
                        return false;
                    }
                }
            }
            if large_m5_render {
                g.want_tvb_promote = true;
            }
        }
        true
    }
    fn ensure_sksm_compute_bulk_unlocked(
        &self, ddev: &AuroraDrmDevice<kernel::drm::Registered>, ch: usize,
    ) -> Result {
        let lay = {
            let g = self.inner.lock();
            if g.closed != Closed::Open || self.vm.is_faulted() { return Ok(()); }
            let sc = if ch == 0 { g.sksm_compute.as_deref() } else {
                g.sksm_siblings.get(ch - 1).map(|s| &*s.graph)
            };
            match sc {
                Some(sc) if sc.bulk.is_none() => sc.layout(),
                _ => return Ok(()),
            }
        };
        let mut pending_bulk = Some(SksmComputeBulk::new(ddev, &lay)?);
        if let Some(ref b) = pending_bulk {
            map_compute_bulk_client(&self.vm, &self.fw, &lay, b)?;
        }
        let res = {
            let mut g = self.inner.lock();
            let sc = if g.closed != Closed::Open || self.vm.is_faulted() {
                None
            } else if ch == 0 {
                g.sksm_compute.as_deref_mut()
            } else {
                g.sksm_siblings.get_mut(ch - 1).map(|s| &mut *s.graph)
            };
            let r = match sc {
                Some(sc) if sc.bulk.is_none() => sc.install_open_bulk(&mut pending_bulk),
                _ => Ok(()),
            };
            if pending_bulk.is_none() && r.is_ok() {
                self.arm_tvb_idle_work(TVB_SHRINK_IDLE_MS);
            }
            r
        };
        if let Some(unused) = pending_bulk {
            self.vm.unmap_internal_ranges(&lay.bulk_client_ranges());
            drop(unused);
            return res;
        }
        res
    }
    fn ensure_sksm_render_bulk_unlocked(
        &self, ddev: &AuroraDrmDevice<kernel::drm::Registered>, pair: usize,
    ) -> Result {
        let lay = {
            let g = self.inner.lock();
            if g.closed != Closed::Open || self.vm.is_faulted() { return Ok(()); }
            let sr = if pair == 0 { g.sksm_render.as_deref() } else {
                g.render_sibling.as_ref().map(|s| &*s.graph)
            };
            match sr {
                Some(sr) if sr.bulk.is_none() => sr.layout(),
                _ => return Ok(()),
            }
        };
        let mut pending_bulk = Some(SksmRenderBulk::new(ddev, &self.fw, &lay)?);
        if let Some(ref b) = pending_bulk {
            map_render_bulk_client(&self.vm, &self.fw, &lay, b)?;
        }
        let res = {
            let mut g = self.inner.lock();
            let sr = if g.closed != Closed::Open || self.vm.is_faulted() {
                None
            } else if pair == 0 {
                g.sksm_render.as_deref_mut()
            } else {
                g.render_sibling.as_mut().map(|s| &mut *s.graph)
            };
            let r = match sr {
                Some(sr) if sr.bulk.is_none() => sr.install_open_bulk(&mut pending_bulk),
                _ => Ok(()),
            };
            if pending_bulk.is_none() && r.is_ok() {
                self.arm_tvb_idle_work(TVB_SHRINK_IDLE_MS);
            }
            r
        };
        if let Some(unused) = pending_bulk {
            self.vm.unmap_internal_ranges(&lay.bulk_client_ranges());
            drop(unused);
            return res;
        }
        res
    }
    #[inline(never)]
    fn presize_new_g18_compute_sibling(
        &self, ddev: &AuroraDrmDevice<kernel::drm::Registered>, sc: &mut SksmComputeGraph,
        hwm: hal400::ComputePoolHwm,
    ) -> Result {
        let mut pending = if sc.pool_blocks() < hwm.blocks {
            let dir_lanes = self.fw.g18_dir_lanes();
            let geom = PoolGeometry::g18(hwm.blocks, self.num_cores, dir_lanes)?;
            let bytes = geom.backing_bytes()? as u64;
            let pool0 = SksmPoolLayout::g18_with_blocks(
                false, 0, hwm.blocks, self.num_cores, dir_lanes,
            )?;
            if pool0.total as u64 != bytes {
                return Err(EINVAL);
            }
            let obj = self.alloc_sksm_pool_obj(
                ddev, false, 1, bytes, hwm.blocks, pool0.table_bytes, 0, false,
            )?;
            let pool = match SksmPoolLayout::g18_with_blocks(
                false, obj.gva, hwm.blocks, self.num_cores, dir_lanes,
            ) {
                Ok(p) => p,
                Err(e) => {
                    self.vm.unmap_internal_ranges(&[(obj.gva, obj.bytes)]);
                    return Err(e);
                }
            };
            if let Err(e) = pool.seed_tables(obj.mem()) {
                self.vm.unmap_internal_ranges(&[(obj.gva, obj.bytes)]);
                return Err(e);
            }
            Some((obj, pool.with_g18_compute_plan(hwm.chunk_demand)))
        } else {
            None
        };
        let (mut pending_obj, pool) = match pending.take() {
            Some((obj, pool)) => (Some(obj), pool),
            None => (
                None,
                SksmPoolLayout::g18_with_blocks(
                    false, sc.current_pool_gva(), sc.pool_blocks(), self.num_cores,
                    self.fw.g18_dir_lanes(),
                )?
                .with_g18_compute_plan(hwm.chunk_demand),
            ),
        };
        let res = sc.install_g18_pool_unlocked(
            self.vm.id, self.vm.asid(), &mut pending_obj, hwm, pool,
        );
        if let Some(unused) = pending_obj {
            self.vm.unmap_internal_ranges(&[(unused.gva, unused.bytes)]);
        }
        match res {
            Ok(Some(old)) => {
                self.vm.unmap_internal_ranges(&[(old.obj.gva, old.obj.bytes)]);
                Ok(())
            }
            Ok(None) => Ok(()),
            Err(e) => Err(e),
        }
    }
    #[inline(never)]
    fn prepare_g18_compute_pool_unlocked(
        &self, ddev: &AuroraDrmDevice<kernel::drm::Registered>, ch: usize,
        hwm: hal400::ComputePoolHwm,
    ) -> Result {
        let target = {
            let mut g = self.inner.lock();
            if g.closed != Closed::Open || self.vm.is_faulted() { return Ok(()); }
            let sc = if ch == 0 { g.sksm_compute.as_deref_mut() } else {
                g.sksm_siblings.get_mut(ch - 1).map(|s| &mut *s.graph)
            };
            let Some(sc) = sc else { return Ok(()); };
            let old_bytes = sc.grown_pool.as_ref().map_or(0, |p| p.obj.bytes);
            if let Some(p) = sc.grown_pool.as_mut() { p.note_need(hwm.blocks); }
            match sc.g18_hwm {
                Some(cur) if cur.covers(&hwm) && sc.pool_blocks() >= cur.blocks => return Ok(()),
                Some(cur) => {
                    let next = cur.union(hwm, self.num_cores)?;
                    (
                        next, next.blocks > sc.pool_blocks(), sc.current_pool_gva(),
                        sc.pool_blocks(), old_bytes,
                    )
                }
                None => (
                    hwm, hwm.blocks > sc.pool_blocks(), sc.current_pool_gva(),
                    sc.pool_blocks(), old_bytes,
                ),
            }
        };
        let (target_hwm, need_alloc, cur_gva, cur_blocks, old_bytes) = target;
        let dir_lanes = self.fw.g18_dir_lanes();
        let (mut pending_obj, pool) = if need_alloc {
            let geom = PoolGeometry::g18(target_hwm.blocks, self.num_cores, dir_lanes)?;
            let bytes = geom.backing_bytes()? as u64;
            let pool0 = SksmPoolLayout::g18_with_blocks(
                false, 0, target_hwm.blocks, self.num_cores, dir_lanes,
            )?;
            if pool0.total as u64 != bytes {
                return Err(EINVAL);
            }
            let obj = self.alloc_sksm_pool_obj(
                ddev, false, ch, bytes, target_hwm.blocks, pool0.table_bytes, old_bytes, ch == 0,
            )?;
            let pool = match SksmPoolLayout::g18_with_blocks(
                false, obj.gva, target_hwm.blocks, self.num_cores, dir_lanes,
            ) {
                Ok(p) => p.with_g18_compute_plan(target_hwm.chunk_demand),
                Err(e) => {
                    self.vm.unmap_internal_ranges(&[(obj.gva, obj.bytes)]);
                    return Err(e);
                }
            };
            if let Err(e) = pool.seed_tables(obj.mem()) {
                self.vm.unmap_internal_ranges(&[(obj.gva, obj.bytes)]);
                return Err(e);
            }
            (Some(obj), pool)
        } else {
            let pool = SksmPoolLayout::g18_with_blocks(
                false, cur_gva, cur_blocks, self.num_cores, dir_lanes,
            )?
            .with_g18_compute_plan(target_hwm.chunk_demand);
            (None, pool)
        };
        let deadline =
            fence::now_ns().saturating_add(u64::from(self.wait_timeout_ms()) * 1_000_000);
        let res: Result<Option<GrownPool>> = loop {
            let (step, wait_fence) = {
                let mut g = self.inner.lock();
                if g.closed != Closed::Open || self.vm.is_faulted() { break Ok(None); }
                let slot = if ch == 0 { Some(self.stamp_slot.clone()) } else {
                    g.sksm_siblings.get(ch - 1).map(|s| s.slot.clone())
                };
                let sc = if ch == 0 { g.sksm_compute.as_deref_mut() } else {
                    g.sksm_siblings.get_mut(ch - 1).map(|s| &mut *s.graph)
                };
                match sc {
                    Some(sc) => {
                        let effective_pool = if pending_obj.is_some() {
                            pool
                        } else {
                            match SksmPoolLayout::g18_with_blocks(
                                false, sc.current_pool_gva(), sc.pool_blocks(), self.num_cores,
                                dir_lanes,
                            ) {
                                Ok(p) => p.with_g18_compute_plan(target_hwm.chunk_demand),
                                Err(e) => break Err(e),
                            }
                        };
                        (
                            sc.install_g18_pool_unlocked(
                                self.vm.id, self.vm.asid(), &mut pending_obj, target_hwm,
                                effective_pool,
                            ),
                            slot.and_then(|s| s.latest_pending()),
                        )
                    }
                    None => break Ok(None),
                }
            };
            match step {
                Ok(old) => break Ok(old),
                Err(e) if e == EAGAIN => {
                    let left_ms = deadline.saturating_sub(fence::now_ns()) / 1_000_000;
                    if left_ms == 0 || !self.fw.is_healthy() { break Err(EAGAIN); }
                    if let Some(f) = wait_fence {
                        if let Err(we) = shim::fence_wait(f.raw(), left_ms.min(50) as u32) {
                            if we == EINTR || we == ERESTARTSYS { break Err(we); }
                        }
                    } else { fsleep(Delta::from_micros(50)); }
                }
                Err(e) => break Err(e),
            }
        };
        let installed = need_alloc && pending_obj.is_none();
        if let Some(unused) = pending_obj {
            self.vm.unmap_internal_ranges(&[(unused.gva, unused.bytes)]);
        }
        if let Some(old) = res? {
            self.vm.unmap_internal_ranges(&[(old.obj.gva, old.obj.bytes)]);
        }
        if installed {
            self.fw.arm_sksm_idle_shrink(Delta::from_nanos(COMPUTE_OPEN_IDLE_NS as i64));
        }
        Ok(())
    }
    fn presize_new_compute_sibling(
        &self, ddev: &AuroraDrmDevice<kernel::drm::Registered>, sc: &mut SksmComputeGraph,
        geom: PoolGeometry,
    ) -> Result {
        if sc.pool_blocks() >= geom.blocks { return Ok(()); }
        let bytes = geom.backing_bytes()?;
        let dir_lanes = self.fw.g18_dir_lanes();
        let pool0 = SksmPoolLayout::for_spec(
            self.spec, false, 0, geom.blocks, self.num_cores, dir_lanes,
        )?;
        if pool0.total != bytes {
            return Err(EINVAL);
        }
        let obj = self.alloc_sksm_pool_obj(
            ddev, false, 1, bytes as u64, geom.blocks, pool0.table_bytes, 0, false,
        )?;
        let pool = match SksmPoolLayout::for_spec(
            self.spec, false, obj.gva, geom.blocks, self.num_cores, dir_lanes,
        ) {
            Ok(p) => p,
            Err(e) => {
                self.vm.unmap_internal_ranges(&[(obj.gva, obj.bytes)]);
                return Err(e);
            }
        };
        if let Err(e) = pool.seed_tables(obj.mem()) {
            self.vm.unmap_internal_ranges(&[(obj.gva, obj.bytes)]);
            return Err(e);
        }
        let mut pending = Some(obj);
        let res = sc.install_pool_unlocked(
            self.vm.id, self.vm.asid(), &mut pending, geom.blocks, pool,
        );
        if let Some(unused) = pending {
            self.vm.unmap_internal_ranges(&[(unused.gva, unused.bytes)]);
        }
        match res {
            Ok(Some(old)) => {
                self.vm.unmap_internal_ranges(&[(old.obj.gva, old.obj.bytes)]);
                Ok(())
            }
            Ok(None) => Ok(()),
            Err(e) => Err(e),
        }
    }
    fn presize_new_render_sibling(
        &self, ddev: &AuroraDrmDevice<kernel::drm::Registered>, sr: &mut SksmRenderGraph,
        render_targets: &[(SksmTargetLayout, uapi::drm_aurora_pkt_render)], need_m5_mesh: bool,
        max_m5_rend: Option<PoolGeometry>,
    ) -> Result {
        for (layout, _) in render_targets.iter() {
            let plan = sr.targets
                .plan_growth_unlocked(&self.fw, &self.vm, layout).map_err(|r| r.err)?;
            if let Some(plan) = plan {
                // First: a grown object that is dropped, not discarded, stays mapped in the VM.
                let mut discard_out = KVec::with_capacity(3, GFP_KERNEL)?;
                let alloc = plan.allocate(ddev, &self.fw, &self.vm).map_err(|r| r.err)?;
                sr.targets.install_growth(alloc, None, &mut discard_out);
                for obj in discard_out { obj.discard(&self.vm); }
            }
        }
        if need_m5_mesh && sr.mesh_storage.is_none() {
            let bytes = crate::target::MESH_STORAGE_CHUNKS * crate::target::MESH_STORAGE_CHUNK;
            sr.mesh_storage = Some(GrownObj::new_mesh_storage(ddev, &self.fw, &self.vm, bytes)?);
        }
        if let Some(geom) = max_m5_rend {
            if !sr.plan_pool_holds(&geom) {
                m5_render_pool_fits(&geom)?;
                let bytes = geom.backing_bytes()? as u64;
                let dir_lanes = self.fw.g18_dir_lanes();
                let pool0 = SksmPoolLayout::for_spec(
                    self.spec, true, 0, geom.blocks, self.num_cores, dir_lanes,
                )?;
                if pool0.total as u64 != bytes {
                    return Err(EINVAL);
                }
                let obj = self.alloc_sksm_pool_obj(
                    ddev, true, 1, bytes, geom.blocks, pool0.table_bytes, 0, false,
                )?;
                let pool = match SksmPoolLayout::for_spec(
                    self.spec, true, obj.gva, geom.blocks, self.num_cores, dir_lanes,
                ) {
                    Ok(p) => p,
                    Err(e) => {
                        self.vm.unmap_internal_ranges(&[(obj.gva, obj.bytes)]);
                        return Err(e);
                    }
                };
                let seeded = if pool.total as u64 != bytes { Err(EINVAL) } else {
                    pool.seed_tables(obj.mem())
                };
                if let Err(e) = seeded {
                    self.vm.unmap_internal_ranges(&[(obj.gva, obj.bytes)]);
                    return Err(e);
                }
                let mut pending = Some(obj);
                let res = sr.install_render_pool_unlocked(
                    self.vm.id, self.vm.asid(), &mut pending, geom.blocks, pool,
                );
                if let Some(unused) = pending {
                    self.vm.unmap_internal_ranges(&[(unused.gva, unused.bytes)]);
                }
                match res {
                    Ok(Some(old)) => {
                        self.vm.unmap_internal_ranges(&[(old.obj.gva, old.obj.bytes)]);
                    }
                    Ok(None) => {}
                    Err(e) => return Err(e),
                }
            }
        }
        Ok(())
    }
    /// Vacates this queue's own drained dynamic pool on primary graph `idx == 0` to break
    /// hold-and-wait deadlocks when growing an existing pool under VA contention.
    fn self_vacate_own_pool(&self, render: bool) -> Option<(GrownPool, Arc<Vm>, bool)> {
        if !self.fw.is_healthy()
            || self.fw.is_classic_recovering()
            || self.fw.is_sleep_paused_or_parked()
        {
            return None;
        }
        let has_old = {
            let g = self.inner.lock();
            if g.closed != Closed::Open || g.destroyed || self.vm.is_faulted() {
                return None;
            }
            if render {
                g.sksm_render.as_deref().is_some_and(|sr| {
                    sr.holds_dynamic_plan_pool()
                        && sr.bulk.is_some()
                        && self.render_stamp_slot.in_flight() == 0
                        && sr.is_drained()
                        && sr.pool_settled()
                        && sr.m5_install_end.is_none()
                        && !sr.ctx.killed()
                        && !self.fw.channel_ack_pending(&sr.qids(), true)
                        && self.render_stamp_slot.kept_since().is_none()
                        && !(!sr.is_m5 && self.render_stamp_slot.traversal_running())
                })
            } else {
                g.sksm_compute.as_deref().is_some_and(|sc| {
                    sc.grown_pool.is_some()
                        && sc.bulk.is_some()
                        && self.stamp_slot.in_flight() == 0
                        && sc.is_drained()
                        && sc.pool_settled()
                        && sc.m5_install_end.is_none()
                        && !sc.ctx.killed()
                        && !self.fw.channel_ack_pending(&[sc.qid], true)
                        && self.stamp_slot.kept_since().is_none()
                        && !(!sc.is_m5 && self.stamp_slot.traversal_running())
                })
            }
        };
        if !has_old {
            return None;
        }
        let _gate = self.fw.try_enter_kick_gate()?;
        if self.fw.is_sleep_paused_or_parked() {
            return None;
        }
        let mut g = self.inner.lock();
        if g.closed != Closed::Open || g.destroyed || self.vm.is_faulted() {
            return None;
        }
        let old = if render {
            let sr = g.sksm_render.as_deref_mut()?;
            if self.render_stamp_slot.in_flight() != 0
                || sr.ctx.killed()
                || self.fw.channel_ack_pending(&sr.qids(), true)
                || self.render_stamp_slot.kept_since().is_some()
                || (!sr.is_m5 && self.render_stamp_slot.traversal_running())
            {
                return None;
            }
            sr.vacate_plan_pool(false)?
        } else {
            let sc = g.sksm_compute.as_deref_mut()?;
            if self.stamp_slot.in_flight() != 0
                || sc.ctx.killed()
                || self.fw.channel_ack_pending(&[sc.qid], true)
                || self.stamp_slot.kept_since().is_some()
                || (!sc.is_m5 && self.stamp_slot.traversal_running())
            {
                return None;
            }
            sc.vacate_grown_pool()?
        };
        Some((old, self.vm.clone(), render))
    }

    /// Reserves GPU VA and allocates a dynamic SKSM pool (`GrownObj`) with unified pressure
    /// reclaim across all SKSM chips (M5/M6 and G17P).
    ///
    /// Reserves VA before charging memory or allocating/zeroing pages. On VA contention
    /// (`ENOSPC`) for primary pools (`allow_vacate == true`), reclaims in strict order:
    /// 1. Drained idle sibling pools (render or compute).
    /// 2. Caller's own drained old pool (avoiding hold-and-wait deadlock during growth).
    /// 3. Oldest drained idle primary pool (render or compute) from another open client.
    /// 4. Bounded interruptible wait before failing cleanly.
    ///
    /// Never holds `sksm_pool_arenas` or `sksm_park_turn` across firmware release waits, page
    /// allocation/zeroing, or sleeps.
    #[inline(never)]
    #[allow(clippy::too_many_arguments)]
    fn alloc_sksm_pool_obj(
        &self,
        ddev: &AuroraDrmDevice<kernel::drm::Registered>,
        render: bool,
        idx: usize,
        bytes: u64,
        blocks: usize,
        table_bytes: usize,
        old_bytes: u64,
        allow_vacate: bool,
    ) -> Result<GrownObj> {
        let trace_err = |e: Error| {
            self.fw.trace_pool_refused(bytes, blocks, old_bytes, render, idx != 0, e);
            e
        };
        let top_down = !render;
        let align = crate::target::sksm_pool_align(&self.fw);
        let va = match crate::target::PoolVaGuard::reserve(&self.fw, bytes, align, top_down) {
            Ok(va) => va,
            Err(e) if e == ENOSPC && allow_vacate => {
                let me = core::ptr::from_ref(self);
                let wait_ns = (u64::from(self.wait_timeout_ms()) * 1_000_000)
                    .max(G17P_PRESSURE_WAIT_NS);
                let deadline = fence::now_ns().saturating_add(wait_ns);
                let try_drop_and_reserve = |old: GrownPool,
                                            vm: Arc<Vm>,
                                            was_render: bool|
                 -> Result<Option<crate::target::PoolVaGuard>> {
                    let _turn = self.fw.sksm_park_turn().lock();
                    vm.unmap_internal_ranges(&[(old.obj.gva, old.obj.bytes)]);
                    drop(old);
                    if was_render {
                        self.fw.note_render_pools_vacated(1, false);
                    }
                    match crate::target::PoolVaGuard::reserve(&self.fw, bytes, align, top_down) {
                        Ok(va) => Ok(Some(va)),
                        Err(err) if err == ENOSPC => Ok(None),
                        Err(err) => Err(err),
                    }
                };
                let mut reserved: Option<crate::target::PoolVaGuard> = None;
                let mut wait_err = ENOSPC;
                loop {
                    if !self.fw.is_healthy() || self.vm.is_faulted() {
                        break;
                    }
                    let seen = self.fw.progress_observe();
                    // 1. Reclaim drained idle sibling pools first.
                    if let Some((old, vm, was_render)) =
                        vacate_one_sksm_pool(&self.fw, me, render, true)
                    {
                        match try_drop_and_reserve(old, vm, was_render) {
                            Ok(Some(va)) => { reserved = Some(va); break; }
                            Ok(None) => continue,
                            Err(err) => { wait_err = err; break; }
                        }
                    }
                    // 2. Self-vacate caller's own drained old pool before evicting primaries.
                    if idx == 0 {
                        if let Some((old, vm, was_render)) = self.self_vacate_own_pool(render) {
                            match try_drop_and_reserve(old, vm, was_render) {
                                Ok(Some(va)) => { reserved = Some(va); break; }
                                Ok(None) => continue,
                                Err(err) => { wait_err = err; break; }
                            }
                        }
                    }
                    // 3. Reclaim oldest drained idle primary pool from another open client.
                    if let Some((old, vm, was_render)) =
                        vacate_one_sksm_pool(&self.fw, me, render, false)
                    {
                        match try_drop_and_reserve(old, vm, was_render) {
                            Ok(Some(va)) => { reserved = Some(va); break; }
                            Ok(None) => continue,
                            Err(err) => { wait_err = err; break; }
                        }
                    }
                    // Retry once in case another queue released VA concurrently.
                    match crate::target::PoolVaGuard::reserve(&self.fw, bytes, align, top_down) {
                        Ok(va) => { reserved = Some(va); break; }
                        Err(err) if err == ENOSPC => {}
                        Err(err) => { wait_err = err; break; }
                    }
                    // 4. Bounded interruptible wait.
                    let now = fence::now_ns();
                    if now >= deadline {
                        if render { self.fw.note_render_pool_pressure_timeout(); }
                        break;
                    }
                    if shim::cond_resched_or_fatal() {
                        wait_err = EINTR;
                        break;
                    }
                    let slice_ns = deadline.saturating_sub(now).min(2_000_000);
                    match self.fw.progress_wait(seen, slice_ns) {
                        Ok(None) => {}
                        Ok(Some(f)) => {
                            let ms = slice_ns.div_ceil(1_000_000).clamp(1, 2) as u32;
                            if let Err(we) = shim::fence_wait(f.raw(), ms) {
                                if we == EINTR || we == ERESTARTSYS {
                                    wait_err = we;
                                    break;
                                }
                            }
                        }
                        Err(_) => fsleep(Delta::from_micros(500)),
                    }
                }
                match reserved {
                    Some(va) => va,
                    None => return Err(trace_err(wait_err)),
                }
            }
            Err(e) => return Err(trace_err(e)),
        };
        GrownObj::new_sksm_pool_with_va(ddev, &self.fw, &self.vm, va, bytes, table_bytes, render)
            .map_err(trace_err)
    }

    #[inline(never)]
    fn prepare_sksm_pool_unlocked(
        &self, ddev: &AuroraDrmDevice<kernel::drm::Registered>, render: bool, idx: usize,
        m5_geom: Option<PoolGeometry>, blocks: usize,
    ) -> Result {
        let (need, old_bytes) = {
            let mut g = self.inner.lock();
            if g.closed != Closed::Open || self.vm.is_faulted() { return Ok(()); }
            if render {
                let sr = if idx == 0 { g.sksm_render.as_deref_mut() } else {
                    g.render_sibling.as_mut().map(|s| &mut *s.graph)
                };
                match sr {
                    Some(sr) => {
                        let old = sr.plan_pool.as_ref().map_or(0, |p| p.obj.bytes);
                        if let Some(p) = sr.plan_pool.as_mut() { p.note_need(blocks); }
                        (
                            m5_geom
                                .map_or(blocks > sr.g17p_pool_blocks(), |gm| !sr.plan_pool_holds(&gm)),
                            old,
                        )
                    }
                    None => (false, 0),
                }
            } else {
                let sc = if idx == 0 { g.sksm_compute.as_deref_mut() } else {
                    g.sksm_siblings.get_mut(idx - 1).map(|s| &mut *s.graph)
                };
                match sc {
                    Some(sc) => {
                        let old = sc.grown_pool.as_ref().map_or(0, |p| p.obj.bytes);
                        if let Some(p) = sc.grown_pool.as_mut() { p.note_need(blocks); }
                        (sc.pool_blocks() < blocks, old)
                    }
                    None => (false, 0),
                }
            }
        };
        if !need { return Ok(()); }
        let allow_vacate = idx == 0;
        let (obj, pool) = if let Some(geom) = m5_geom {
            let req_bytes = geom.backing_bytes().unwrap_or(0) as u64;
            let trace_err = |e: Error| {
                self.fw.trace_pool_refused(req_bytes, blocks, old_bytes, render, idx != 0, e);
                e
            };
            if render { m5_render_pool_fits(&geom).map_err(trace_err)?; }
            let bytes = geom.backing_bytes().map_err(trace_err)? as u64;
            let dir_lanes = self.fw.g18_dir_lanes();
            let pool0 = SksmPoolLayout::for_spec(
                self.spec, render, 0, geom.blocks, self.num_cores, dir_lanes,
            ).map_err(trace_err)?;
            if pool0.total as u64 != bytes {
                return Err(trace_err(EINVAL));
            }
            let obj = self.alloc_sksm_pool_obj(
                ddev, render, idx, bytes, geom.blocks, pool0.table_bytes, old_bytes, allow_vacate,
            )?;
            let pool = match SksmPoolLayout::for_spec(
                self.spec, render, obj.gva, geom.blocks, self.num_cores, dir_lanes,
            ) {
                Ok(p) => p,
                Err(e) => {
                    self.vm.unmap_internal_ranges(&[(obj.gva, obj.bytes)]);
                    return Err(e);
                }
            };
            if let Err(e) = pool.seed_tables(obj.mem()) {
                self.vm.unmap_internal_ranges(&[(obj.gva, obj.bytes)]);
                return Err(e);
            }
            (obj, pool)
        } else {
            if blocks > crate::rt::G17P_MAX_BLOCKS { return Err(EINVAL); }
            let pool0 = SksmPoolLayout::g17p_with_blocks(render, 0, blocks);
            let bytes = pool0.total as u64;
            let table_bytes = pool0.table_bytes;
            let obj = self.alloc_sksm_pool_obj(
                ddev, render, idx, bytes, blocks, table_bytes, old_bytes, allow_vacate,
            )?;
            let pool = SksmPoolLayout::g17p_with_blocks(render, obj.gva, blocks);
            if let Err(e) = pool.seed_tables(obj.mem()) {
                self.vm.unmap_internal_ranges(&[(obj.gva, obj.bytes)]);
                return Err(e);
            }
            (obj, pool)
        };
        let mut pending_obj = Some(obj);
        let deadline =
            fence::now_ns().saturating_add(u64::from(self.wait_timeout_ms()) * 1_000_000);
        let res: Result<Option<GrownPool>> = loop {
            let (step, wait_fence) = {
                let mut g = self.inner.lock();
                if g.closed != Closed::Open || self.vm.is_faulted() { break Ok(None); }
                if render {
                    let slot = if idx == 0 { Some(self.render_stamp_slot.clone()) } else {
                        g.render_sibling.as_ref().map(|s| s.slot.clone())
                    };
                    let sr = if idx == 0 { g.sksm_render.as_deref_mut() } else {
                        g.render_sibling.as_mut().map(|s| &mut *s.graph)
                    };
                    match sr {
                        Some(sr) => (
                            sr.install_render_pool_unlocked(
                                self.vm.id, self.vm.asid(), &mut pending_obj, blocks, pool,
                            ),
                            slot.and_then(|s| s.latest_pending()),
                        ),
                        None => break Ok(None),
                    }
                } else {
                    let slot = if idx == 0 { Some(self.stamp_slot.clone()) } else {
                        g.sksm_siblings.get(idx - 1).map(|s| s.slot.clone())
                    };
                    let sc = if idx == 0 { g.sksm_compute.as_deref_mut() } else {
                        g.sksm_siblings.get_mut(idx - 1).map(|s| &mut *s.graph)
                    };
                    match sc {
                        Some(sc) => (
                            sc.install_pool_unlocked(
                                self.vm.id, self.vm.asid(), &mut pending_obj, blocks, pool,
                            ),
                            slot.and_then(|s| s.latest_pending()),
                        ),
                        None => break Ok(None),
                    }
                }
            };
            match step {
                Ok(old) => break Ok(old),
                Err(e) if e == EAGAIN => {
                    let left_ms = deadline.saturating_sub(fence::now_ns()) / 1_000_000;
                    if left_ms == 0 || !self.fw.is_healthy() { break Err(EAGAIN); }
                    if let Some(f) = wait_fence {
                        if let Err(we) = shim::fence_wait(f.raw(), left_ms.min(50) as u32) {
                            if we == EINTR || we == ERESTARTSYS { break Err(we); }
                        }
                    } else { fsleep(Delta::from_micros(50)); }
                }
                Err(e) => break Err(e),
            }
        };
        let installed = pending_obj.is_none();
        if let Some(unused) = pending_obj {
            self.vm.unmap_internal_ranges(&[(unused.gva, unused.bytes)]);
        }
        if let Some(old) = res? { self.vm.unmap_internal_ranges(&[(old.obj.gva, old.obj.bytes)]); }
        if installed {
            if render && idx == 0 {
                self.fw.note_render_pool_installed();
            }
            self.fw.arm_sksm_idle_shrink(Delta::from_nanos(COMPUTE_OPEN_IDLE_NS as i64));
        }
        Ok(())
    }
    /// Claims both engines for a submit (`[compute, render]`);
    /// [`Queue::prepare_kick_unlocked`] gives back the one it does not use. The idle shrink holds
    /// both while it unmaps what it took ([`Queue::run_tvb_idle_shrink`]).
    fn claim_g17p_submit(&self) -> [Option<G17pCompPoolClaim<'_>>; 2] {
        [&self.g17p_comp_pool_claimed, &self.g17p_render_claimed].map(|c| {
            c.fetch_add(1, Ordering::AcqRel);
            Some(G17pCompPoolClaim(c))
        })
    }
    /// A submit claims the render (`render`) or compute engine of this queue.
    fn g17p_claimed(&self, render: bool) -> bool {
        let c = if render { &self.g17p_render_claimed } else { &self.g17p_comp_pool_claimed };
        c.load(Ordering::Acquire) != 0
    }
    /// The compute QID this queue holds, or (SKSM) one taken now: a free one, or one an idle
    /// client parks for it. Called under the queue's submit claim, which keeps
    /// [`park_idle_queue`] away from it until the QID's graph is installed and kicked.
    ///
    /// The QID is published only under the queue lock and only on an open queue whose VM has not
    /// faulted: [`Queue::close_for_open_client`] closes the queue under that lock and waits for
    /// the submit claim, so it either sees the QID and frees it, or this sees the queue closed
    /// and frees it here.
    fn compute_qid(&self) -> Result<u32> {
        let held = self.qid();
        if held != NO_QID { return Ok(held); }
        let qid = self.park_retry(Park::Qid, || true, || self.fw.alloc_qid())?;
        let published = {
            let g = self.inner.lock();
            if g.closed != Closed::Open || self.vm.is_faulted() {
                Err(if self.vm.is_faulted() { EIO } else { ENODEV })
            } else {
                Ok(self.qid.compare_exchange(NO_QID, qid, Ordering::AcqRel, Ordering::Acquire))
            }
        };
        match published {
            Ok(Ok(_)) => Ok(qid),
            Ok(Err(held)) => {
                self.fw.free_qid(qid);
                Ok(held)
            }
            Err(e) => {
                self.fw.free_qid(qid);
                Err(e)
            }
        }
    }
    /// Runs `take` (a compute QID or render graph checkout); while it fails with `ENOSPC`
    /// because every one is taken (`full`), parks the least recently used idle one of another
    /// client and tries again, holding the park turn so that no other waiting client takes what
    /// it freed first. While none is idle (each mid-render or not retired yet), waits for one,
    /// as long as a submit may wait for the GPU (`wait_timeout_ms`, at least
    /// `G17P_PRESSURE_WAIT_NS`): with more clients rendering at once than slots, they take
    /// turns instead of failing.
    ///
    /// Where queues hold a second render graph, an idle one of any queue goes back first.
    fn park_retry<T>(
        &self, park: Park, full: impl Fn() -> bool, mut take: impl FnMut() -> Result<T>,
    ) -> Result<T> {
        let wait_ns = (u64::from(self.wait_timeout_ms()) * 1_000_000).max(G17P_PRESSURE_WAIT_NS);
        let deadline = fence::now_ns().saturating_add(wait_ns);
        let siblings = second_graph_serves(park, self.render_pairs);
        let mut awaited = None;
        let mut turn = None;
        let mut not_full = 0u32;
        loop {
            let e = match take() {
                Err(e) if e == ENOSPC && (siblings || self.fw.is_sksm()) => e,
                res => return res,
            };
            if !self.fw.is_healthy() || self.vm.is_faulted() { return Err(e); }
            if siblings && awaited.is_none() {
                let waits = self.fw.first_graph_waits();
                waits.fetch_add(1, Ordering::AcqRel);
                awaited = Some(G17pCompPoolClaim(waits));
            }
            if turn.is_none() { turn = self.fw.sksm_park_turn().try_lock(); }
            let parked = match park_retry_step(full(), turn.is_some(), &mut not_full) {
                ParkStep::Retry => continue,
                ParkStep::Fail => return Err(e),
                ParkStep::Wait => false,
                ParkStep::Park => {
                    /* Parking releases a graph: a firmware request, never while it sleeps. */
                    let Some(_gate) = self.fw.try_enter_kick_gate() else { return Err(e); };
                    /* One second graph at a time: a GPU restart waits for the gate. */
                    if siblings { self.reclaim_render_siblings(1); }
                    (siblings && !full())
                        || park_idle_queue(&self.fw, core::ptr::from_ref(self), park)
                }
            };
            if !parked {
                if fence::now_ns() >= deadline {
                    self.fw.note_queue_park_timeout();
                    return Err(e);
                }
                if shim::cond_resched_or_fatal() { return Err(EINTR); }
                /* Not holding the turn while it sleeps lets a client with a candidate park. */
                drop(turn.take());
                fsleep(Delta::from_micros(500));
            }
        }
    }
    /// Leaves the SKSM park/pool owner list before the queue frees anything it reaches.
    fn unclaim_g17p_pools(&self) {
        let me = core::ptr::from_ref(self);
        self.fw.sksm_park_owners().lock().retain(|o| !core::ptr::eq(o.0, me));
    }
    #[inline(never)]
    fn sweep_retired_targets(&self, pair: usize) -> Result {
        let has_retired = {
            let g = self.inner.lock();
            if g.closed != Closed::Open || self.vm.is_faulted() { return Ok(()); }
            let sr = match pair {
                0 => g.sksm_render.as_deref(),
                _ => g.render_sibling.as_ref().map(|s| &*s.graph),
            };
            sr.is_some_and(|sr| sr.targets.has_retired())
        };
        if has_retired {
            let mut swept = KVec::with_capacity(8, GFP_KERNEL)?;
            {
                let mut g = self.inner.lock();
                let sr = match pair {
                    0 => g.sksm_render.as_deref_mut(),
                    _ => g.render_sibling.as_mut().map(|s| &mut *s.graph),
                };
                if let Some(sr) = sr {
                    if sr.targets.has_retired() {
                        let (ta, fs) = sr.support_stamps();
                        sr.targets.take_retired(ta, fs, &mut swept);
                    }
                }
            }
            for obj in swept { obj.discard(&self.vm); }
        }
        Ok(())
    }
    #[inline(never)]
    fn prepare_render_target_unlocked(
        &self, ddev: &AuroraDrmDevice<kernel::drm::Registered>, pair: usize,
        layout: &SksmTargetLayout, cmd_render: &uapi::drm_aurora_pkt_render,
    ) -> Result<bool> {
        let plan = {
            let g = self.inner.lock();
            if g.closed != Closed::Open || self.vm.is_faulted() { return Ok(false); }
            let sr = match pair {
                0 => g.sksm_render.as_deref(),
                _ => g.render_sibling.as_ref().map(|s| &*s.graph),
            };
            match sr {
                Some(sr) => sr.targets.plan_growth_unlocked(&self.fw, &self.vm, layout),
                None => return Ok(false),
            }
        };
        let plan = match plan {
            Ok(Some(p)) => p,
            Ok(None) => return Ok(true),
            Err(r) => {
                self.fw.warn_render_target(
                    r.err,
                    cmd_render,
                    &shim::RenderTargetBytes {
                        tilemap: layout.tilemap, record: layout.record, tpc: layout.tpc,
                        need: r.need, avail: r.avail,
                    },
                );
                return Err(r.err);
            }
        };
        // First: a grown object that is dropped, not discarded, stays mapped in the VM.
        let mut discard_out = KVec::with_capacity(3, GFP_KERNEL)?;
        let alloc = match plan.allocate(ddev, &self.fw, &self.vm) {
            Ok(a) => a,
            Err(r) => {
                self.fw.warn_render_target(
                    r.err,
                    cmd_render,
                    &shim::RenderTargetBytes {
                        tilemap: layout.tilemap, record: layout.record, tpc: layout.tpc,
                        need: r.need, avail: r.avail,
                    },
                );
                return Err(r.err);
            }
        };
        let leftover = {
            let mut g = self.inner.lock();
            let sr = match pair {
                0 => g.sksm_render.as_deref_mut(),
                _ => g.render_sibling.as_mut().map(|s| &mut *s.graph),
            };
            if let Some(sr) = sr {
                let busy = if sr.is_drained() { None } else { sr.last_target_stamp };
                sr.targets.install_growth(alloc, busy, &mut discard_out);
                None
            } else { Some(alloc) }
        };
        if let Some(alloc) = leftover { alloc.discard(&self.vm); }
        for obj in discard_out { obj.discard(&self.vm); }
        Ok(true)
    }
    #[inline(never)]
    fn ensure_m5_mesh_storage(
        &self, ddev: &AuroraDrmDevice<kernel::drm::Registered>, pair: usize,
    ) -> Result {
        let need_alloc = {
            let g = self.inner.lock();
            let sr = match pair {
                0 => g.sksm_render.as_deref(),
                _ => g.render_sibling.as_ref().map(|s| &*s.graph),
            };
            sr.is_some_and(|sr| sr.mesh_storage.is_none())
        };
        if need_alloc {
            let bytes = crate::target::MESH_STORAGE_CHUNKS * crate::target::MESH_STORAGE_CHUNK;
            let storage = GrownObj::new_mesh_storage(ddev, &self.fw, &self.vm, bytes)?;
            let leftover = {
                let mut g = self.inner.lock();
                let sr = match pair {
                    0 => g.sksm_render.as_deref_mut(),
                    _ => g.render_sibling.as_mut().map(|s| &mut *s.graph),
                };
                match sr {
                    Some(sr) if sr.mesh_storage.is_none() => {
                        sr.mesh_storage = Some(storage);
                        None
                    }
                    _ => Some(storage),
                }
            };
            if let Some(storage) = leftover { storage.discard(&self.vm); }
        }
        Ok(())
    }
    #[inline(never)]
    #[allow(clippy::too_many_arguments)]
    fn prepare_render_pair_unlocked(
        &self, ddev: &AuroraDrmDevice<kernel::drm::Registered>, pair: usize,
        render_targets: &[(SksmTargetLayout, uapi::drm_aurora_pkt_render)], need_m5_mesh: bool,
        need_g17p_mesh: bool, max_m5_rend: Option<PoolGeometry>, g17p_rend_blocks: usize,
    ) -> Result {
        let is_m5 = self.spec.is_m5_family();
        self.sweep_retired_targets(pair)?;
        for (layout, cmd_render) in render_targets.iter() {
            if !self.prepare_render_target_unlocked(ddev, pair, layout, cmd_render)? {
                return Ok(());
            }
        }
        if need_m5_mesh {
            self.ensure_m5_mesh_storage(ddev, pair)?;
        }
        self.prepare_tvb_unlocked(ddev, pair, need_g17p_mesh)?;
        if is_m5 {
            if let Some(geom) = max_m5_rend {
                self.prepare_sksm_pool_unlocked(ddev, true, pair, Some(geom), geom.blocks)?;
            }
        } else if g17p_rend_blocks > 0 {
            self.prepare_sksm_pool_unlocked(ddev, true, pair, None, g17p_rend_blocks)?;
        }
        Ok(())
    }
    #[inline(never)]
    fn prepare_tvb_unlocked(
        &self, ddev: &AuroraDrmDevice<kernel::drm::Registered>, pair: usize, mesh: bool,
    ) -> Result {
        let is_m5 = self.spec.is_m5_family();
        let generation = self.fw.reset_generation();
        let (growth, token, blocks, want, blk_bytes, stride, before, strict) = {
            let mut g = self.inner.lock();
            let in_flight = match pair {
                0 => self.render_stamp_slot.in_flight(),
                _ => g.render_sibling.as_ref().map_or(0, |s| s.slot.in_flight()),
            };
            let want_tvb = g.want_tvb_promote;
            let Ok(sr) = g.render_graph(pair) else { return Ok(()); };
            let (target, idle) = if is_m5 {
                if sr.submitted == 0 || in_flight != 0 { return Ok(()); }
                let target = if let Some(target) = sr.idle_heap_target() {
                    target
                } else {
                    let promo_target = 77usize.min(sr.pb_layout.slots / 3);
                    let cur_grown = sr.tvb_growth.try_lock().map_or(promo_target, |tg| tg.grown);
                    let promoted = sr.tvb_blocks + cur_grown >= promo_target;
                    if m5_tvb_should_promote(
                        want_tvb,
                        promoted,
                        sr.submitted,
                        in_flight,
                        || {
                            sr.tvb_deferred.is_some_and(|t| {
                                Instant::<Monotonic>::now() - t < TVB_GROWTH_RETRY
                            })
                        },
                        || sr.is_drained(),
                    ) {
                        promo_target
                    } else { return Ok(()); }
                };
                (target, true)
            } else {
                let target = if mesh { G17P_MESH_TVB_BLOCKS } else if let Some(target) =
                    sr.g17p_auto_tvb_target() {
                    // Automatic growth never takes the device-wide grown-target arena (every
                    // client's heap extensions and grown targets) below its reserve.
                    let blocks = sr.tvb_blocks + sr.tvb_growth.lock().grown;
                    let room = g17p_tvb_host_room(
                        target, blocks, self.fw.target_arena_bytes(),
                        self.fw.target_arena_free(), sr.tvb_stride,
                    );
                    if room <= blocks {
                        sr.tvb_deferred = Some(Instant::<Monotonic>::now());
                        return Ok(());
                    }
                    room
                } else { return Ok(()); };
                let TvbStep::Grow { idle } = sr.tvb_growth(ddev, target, mesh) else {
                    return Ok(());
                };
                (target, idle)
            };
            let guard = sr.tvb_growth.lock();
            let blocks = sr.tvb_blocks + guard.grown;
            if blocks >= target { return Ok(()); }
            let before = if is_m5 {
                let inventory = sr.m5_inventory();
                if target > sr.pb_layout.slots / 3
                    || !sr.pb_layout.m5_idle_inventory(inventory, blocks) {
                    return Ok(());
                }
                let listed = sr.pb_layout.m5_listed_blocks(inventory[0], inventory[2]);
                if listed < blocks && self.fw.allow_fw_event_log() {
                    if let Some(dev) = self.fw.dev() {
                        dev_warn!(dev,
                            "tiler heap {} of asid {} lists only {} of its {} blocks: {:?}\n",
                            sr.slot_id, sr.mapped_asid, listed, blocks, inventory,
                        );
                    }
                }
                Some(inventory)
            } else { None };
            (
                sr.tvb_growth.clone(), sr.pb_token, blocks, target - blocks, sr.tvb_blk_bytes,
                sr.tvb_stride, before, mesh && idle && !is_m5,
            )
        };
        let since = shim::timer_ns();
        let mut made = PendingExtensions { vm: &self.vm, exts: KVec::new() };
        let mut added = KVec::new();
        let admitted = |bytes| {
            ddev.registration_data_with(|reg| reg.ledger.growth_fits(bytes))
        };
        let prepared = (|| -> Result {
            let count = want.div_ceil(TVB_EXTENSION_BLOCKS);
            growth.lock().exts.reserve(count, GFP_KERNEL)?;
            made.exts.reserve(count, GFP_KERNEL)?;
            added.reserve(want, GFP_KERNEL)?;
            tvb_chunks(want, !strict, |n| {
                let allocate = if is_m5 {
                    let bytes = (n * blk_bytes) as u64;
                    if !admitted(bytes) { return Err(ENOMEM); }
                    GrownObj::new_m5_blocks
                } else { GrownObj::new_blocks };
                let ext = allocate(ddev, &self.fw, &self.vm, n, blk_bytes, stride)?;
                let gva = ext.gva;
                if let Err(PushError(ext)) = made.exts.push_within_capacity(ext) {
                    ext.discard(&self.vm);
                    return Err(EIO);
                }
                for i in 0..n as u64 {
                    added.push_within_capacity(gva + i * stride).map_err(|_| EIO)?;
                }
                Ok(())
            })
        })();
        let mut g = self.inner.lock();
        if g.closed != Closed::Open || self.vm.is_faulted() { return Ok(()); }
        let Ok(sr) = g.render_graph(pair) else { return Ok(()); };
        if sr.pb_token != token || !Arc::ptr_eq(&growth, &sr.tvb_growth) { return Ok(()); }
        let mut guard = growth.lock();
        let idle = sr.is_drained();
        let installed = prepared.and_then(|()| {
            let _gate = self.fw.kick_gate(true)?.ok_or(EAGAIN)?;
            if !self.fw.is_healthy() || self.fw.reset_generation() != generation
                || sr.tvb_blocks + guard.grown != blocks {
                return Err(EAGAIN);
            }
            if !idle && !admitted(0) { return Err(ENOMEM); }
            if let Some(inventory) = before {
                if !idle || sr.m5_inventory() != inventory { return Err(EAGAIN); }
                sr.install_idle_heap(blocks, added.iter().copied(), inventory[2] as usize);
                // SAFETY: aligned control word of the drained graph under the kick gate.
                unsafe {
                    let reset = sr.pb_graph.cpu.add(SksmRenderGraph::M5_PB_RESET);
                    core::ptr::write_volatile(reset.cast(), 1u32.to_le());
                }
                shim::dsb_sy();
            } else { sr.install_tvb_growth(blocks, &added, idle)?; }
            made.commit(&mut guard, added.len());
            sr.tvb_last_pub_ns = shim::coarse_now_ns();
            Ok(())
        });
        let grew = installed.is_ok();
        sr.note_heap(
            tvb::HeapEventKind::IdleGrow, since, blocks, added.len(), grew, sr.heap_words(),
        );
        if should_defer_tvb(&installed, added.len(), want) {
            sr.tvb_deferred = Some(Instant::<Monotonic>::now());
        }
        drop(guard);
        if grew {
            self.arm_tvb_idle_work(TVB_SHRINK_IDLE_MS);
        }
        drop(g);
        if strict && idle { installed?; }
        Ok(())
    }
    /// Arm the idle shrink delayed work if not already armed.
    ///
    /// External callers must hold `self.inner` across both updating reclaimable state /
    /// `*_last_pub_ns` and calling this helper; `run_tvb_idle_shrink` clears `tvb_idle_armed`
    /// before trying `self.pending_kick` and `self.inner`, so the `self.inner` happens-before
    /// edge guarantees no idle shrink can be missed.
    fn arm_tvb_idle_work(&self, delay_ms: u32) {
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
    fn request_tvb_pressure_shrink(&self) {
        self.tvb_pressure_shrink.store(true, Ordering::Release);
        let dwork =
            self.tvb_idle_work.load(Ordering::Acquire) as usize as *mut shim::DelayedWorkCtx;
        if !dwork.is_null() {
            shim::delayed_work_mod(dwork, 0);
        }
    }
    fn ledger_pressed(&self) -> bool {
        self.dev
            .registration_guard()
            .is_some_and(|ddev| ddev.registration_data_with(|reg| reg.ledger.pressed()))
    }
    #[inline(never)]
    fn run_tvb_idle_shrink(&self) {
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
    fn reclaim_render_siblings(&self, max: usize) {
        type Reclaimed = (RenderSibling, Arc<Vm>, Arc<Firmware>);
        let mut reclaimed: KVec<Reclaimed> =
            KVec::with_capacity(crate::fw::SKSM_RENDER_GRAPH_SLOTS, GFP_KERNEL).unwrap_or_default();
        let mut overflow: Option<Reclaimed> = None;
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
                            if g.render_sibling.is_some() == bound && !q.render_busy(&g, 1)
                                && !g.render_sibling.as_ref().is_some_and(|sib| {
                                    render_sibling_pinned(
                                        sib.graph.bulk.is_some(), q.g17p_claimed(true),
                                    )
                                })
                                && (q.spec.is_m5_family() || !g.kept_any()) => {
                            // The firmware may still have to read an install item or settle
                            // stamps / free-list counters on a sibling graph.
                            if g.render_sibling.as_ref().is_some_and(|s| {
                                !render_sibling_vacatable(
                                    s.graph.items_consumed(),
                                    s.graph.is_drained(),
                                    s.graph.pool_settled(),
                                )
                            }) {
                                i += 1;
                                continue;
                            }
                            // Kept stamps stay in flight until take_set. It queues
                            // the replay under this same lock before releasing it.
                            g.render_sibling_claimed = false;
                            g.last_fs_kick[1] = None;
                            g.render_order[1] = 0;
                            g.forget_live(1, q.render_pairs);
                            g.render_log.clear_pair(1);
                            let sib = g.take_render_sibling();
                            q.sync_has_sibling_stamps(&g);
                            Some((sib, q.vm.clone(), q.fw.clone()))
                        }
                        _ => None,
                    };
                    let Some((sib, vm, fw)) = taken else {
                        i += 1;
                        continue;
                    };
                    owners.swap_remove(i);
                    if let Some(sib) = sib {
                        if let Err(err) = reclaimed.push_within_capacity((sib, vm, fw)) {
                            overflow = Some(err.0);
                            break 'outer;
                        }
                    }
                }
            }
        }
        if let Some((mut sib, vm, fw)) = overflow {
            if Self::release_sksm_render_of(&fw, &vm, sib.graph, &sib.slot, &mut sib.claim, false) {
                vm.note_quarantine();
            }
            sib.slot.drain_retired_timestamps();
        }
        for (mut sib, vm, fw) in reclaimed {
            if Self::release_sksm_render_of(&fw, &vm, sib.graph, &sib.slot, &mut sib.claim, false) {
                vm.note_quarantine();
            }
            sib.slot.drain_retired_timestamps();
        }
    }
    fn build_compute_sibling(
        &self, ddev: &AuroraDrmDevice<kernel::drm::Registered>, claim: QuotaClaim,
    ) -> Result<ComputeSibling> {
        let qid = self.fw.alloc_qid()?;
        let slot = match Arc::pin_init(StampSlot::new(qid, self.vm.status_page_ptr()), GFP_KERNEL) {
            Ok(slot) => slot,
            Err(e) => { self.fw.free_qid(qid); return Err(e); }
        };
        slot.set_usage(self.usage.clone());
        slot.set_allowance(self.stamp_slot.allowance_ms());
        let graph = match SksmComputeGraph::checkout_or_create(
            ddev, &self.fw, &self.vm, self.spec, qid, &self.policy, self.owner_pid,
            self.sksm_ctx()?, &slot,
        ) {
            Ok(graph) => graph,
            Err(e) => {
                self.fw.finish_slot(qid);
                self.fw.free_qid(qid);
                return Err(e);
            }
        };
        Ok(ComputeSibling { graph, slot, claim: Some(claim) })
    }
    fn unbuild_compute_sibling(&self, mut sib: ComputeSibling) {
        let qid = sib.graph.qid;
        if !self.release_sksm_compute(sib.graph, &sib.slot, &mut sib.claim, false) {
            self.fw.free_qid(qid);
        }
    }
    fn sksm_ctx(&self) -> Result<&Arc<SksmContext>> { self.sksm_ctx.as_ref().ok_or(ENODEV) }
    fn release_context(
        &self, used: bool, failed: bool, drained: impl Fn() -> bool,
        acks_pending: impl Fn(&Firmware) -> bool,
    ) {
        let Some(ctx) = self.sksm_ctx.as_ref() else { return; };
        if used { ctx.note_published(); }
        if !ctx.published.load(Ordering::Relaxed) || ctx.killed() || failed { return; }
        let mut done = false;
        for _ in 0..10000 {
            if !self.fw.is_healthy() { return; }
            if drained() { done = true; break; }
            fsleep(Delta::from_micros(50));
        }
        self.fw.post_channel_error_acks();
        if !done || acks_pending(&self.fw) { return; }
        ctx.release_scheduler_state((u64::from(self.qid()) + 1) | (1u64 << 62));
    }
    fn wait_graph_drained(fw: &Firmware, mut is_drained: impl FnMut() -> bool) -> bool {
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
    fn release_sksm_compute(
        &self, mut sc: KBox<SksmComputeGraph>, slot: &StampSlot, claim: &mut Option<QuotaClaim>,
        failed: bool,
    ) -> bool {
        let qid = sc.qid;
        let drained = Self::wait_graph_drained(&self.fw, || sc.is_drained() && sc.pool_settled());
        self.vm.release_sksm_wns_of(slot);
        sc.stamp_base = slot.current_stamp();
        self.fw.post_channel_error_acks();
        let route = graph_release(
            self.fw.is_healthy(), self.fw.stopped(), drained,
            self.fw.channel_ack_pending(&[qid], true), sc.ctx.killed(), failed,
            !sc.is_m5 && slot.traversal_running(),
        );
        let quarantine = match route {
            GraphRelease::Release if !sc.owner_published() => {
                self.fw.finish_slot(qid);
                sc.restore_default_pool();
                sc.unbind_vm(&self.vm);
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
                    self.fw.return_sksm_comp_graph(sc);
                    self.fw.release_killed_sched_page(qid);
                    return false;
                }
                (true, true)
            }
            GraphRelease::Quarantine { kill } => (kill, drained),
            GraphRelease::Free => {
                self.fw.finish_slot(qid);
                sc.unbind_vm(&self.vm);
                drop(sc);
                return false;
            }
        };
        let (kill, log_drained) = quarantine;
        sc.quarantined_undrained = !log_drained
            || (sc.is_v26b123 && !sc.v26_counters_settled())
            || matches!(route, GraphRelease::Release);
        sc.kill_cookie = sc.ctx.kill(sc.kill_cookie_seed(), kill, failed);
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
        true
    }
    fn release_sksm_render(
        &self, sr: KBox<SksmRenderGraph>, slot: &StampSlot, claim: &mut Option<QuotaClaim>,
        failed: bool,
    ) -> bool { Self::release_sksm_render_of(&self.fw, &self.vm, sr, slot, claim, failed) }
    fn release_sksm_render_of(
        fw: &Arc<Firmware>, vm: &Arc<Vm>, mut sr: KBox<SksmRenderGraph>, slot: &StampSlot,
        claim: &mut Option<QuotaClaim>, failed: bool,
    ) -> bool {
        let drained = Self::wait_graph_drained(fw, || sr.is_drained() && sr.pool_settled());
        sr.unpublish_tvb();
        vm.release_sksm_wns_of(slot);
        sr.stamp_base = slot.current_stamp();
        let slot_id = sr.slot_id;
        fw.post_channel_error_acks();
        let route = graph_release(
            fw.is_healthy(), fw.stopped(), drained, fw.channel_ack_pending(&sr.qids(), true),
            sr.ctx.killed(), failed, false,
        );
        let quarantine = match route {
            GraphRelease::Release if !sr.owner_published() => {
                fw.clear_idle_fl_slot(slot_id);
                fw.finish_slot(sr.fs_qid);
                sr.unbind_vm(vm);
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
                    fw.return_sksm_render_graph(slot_id, Some(sr));
                    for qid in qids { fw.release_killed_sched_page(qid); }
                    return false;
                }
                (true, true)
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
                drop(sr);
                fw.return_sksm_render_graph(slot_id, None);
                return false;
            }
        };
        let (kill, log_drained) = quarantine;
        sr.quarantined_undrained = !log_drained
            || (sr.is_v26b123 && !sr.v26_counters_settled())
            || matches!(route, GraphRelease::Release);
        sr.kill_cookie = sr.ctx.kill(sr.kill_cookie_seed(), kill, failed);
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
        true
    }
    pub(crate) fn destroy(&self) {
        self.inner.lock().destroyed = true;
        self.budget.close();
    }
    fn release_held(&self, held: Held) -> Released {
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
            let failed = sksm_siblings.iter()
                .any(|s| s.graph.fault_pending(s.slot.compute_fault())) || sksm_comp
                    .as_deref().is_some_and(|g| g.fault_pending(self.stamp_slot.compute_fault()));
            {
                let comps = || {
                    Iterator::chain(sksm_siblings.iter().map(|s| &*s.graph), sksm_comp.as_deref())
                };
                let rends =
                    || Iterator::chain(rend_sib.iter().map(|s| &*s.graph), sksm_rend.as_deref());
                self.release_context(
                    comps().any(|g| g.owner_published()) || rends().any(|g| g.owner_published()),
                    failed,
                    || comps().all(|g| g.is_drained() && g.pool_settled())
                        && rends().all(|g| g.is_drained() && g.pool_settled()),
                    |fw| {
                        comps().any(|g| fw.channel_ack_pending(&[g.qid], true))
                            || rends().any(|g| fw.channel_ack_pending(&g.qids(), true))
                    },
                );
            }
            for mut sib in sksm_siblings {
                let qid = sib.graph.qid;
                let kept = self.release_sksm_compute(sib.graph, &sib.slot, &mut sib.claim, failed);
                sib.slot.drain_retired_timestamps();
                if !kept { self.fw.free_qid(qid); }
                quarantined_vm |= kept;
            }
            if let Some(sc) = sksm_comp {
                keep_qid_quarantined =
                    self.release_sksm_compute(sc, &self.stamp_slot, &mut qid_claim, failed);
                quarantined_vm |= keep_qid_quarantined;
            }
            if let Some(mut sib) = rend_sib {
                quarantined_vm |=
                    self.release_sksm_render(sib.graph, &sib.slot, &mut sib.claim, failed);
                sib.slot.drain_retired_timestamps();
            }
            if let Some(sr) = sksm_rend {
                quarantined_vm |=
                    self.release_sksm_render(sr, &self.render_stamp_slot, &mut rend_claim, failed);
            }
        }
        Released { keep_qid: keep_qid_quarantined, quarantined_vm, qid_claim, rend_claim }
    }
    fn finish_held(&self, released: Released) {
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
    fn close_for_open_client(&self) -> Option<Next> {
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
            g.mesh_ticket = [None, None];
            let held = g.take_held();
            self.sync_has_sibling_stamps(&g);
            held
        };
        self.budget.close();
        self.cancel_backlog(EIO);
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

#[pinned_drop]
impl PinnedDrop for Queue {
    fn drop(self: Pin<&mut Self>) {
        let saved = self.pending_kick.lock().pending.take();
        if let Some(saved) = saved { self.abandon_kick(saved); }
        self.budget.close();
        self.close_backlog();
        let dwork =
            self.tvb_idle_work.swap(0, Ordering::AcqRel) as usize as *mut shim::DelayedWorkCtx;
        if !dwork.is_null() {
            shim::delayed_work_destroy(dwork);
        }
        self.unclaim_render_sibling();
        self.unclaim_g17p_pools();
        let of = self.out_fence.swap(core::ptr::null_mut(), Ordering::AcqRel);
        // SAFETY: `out_fence` holds only `OutFence::into_raw` pointers, owned by the slot.
        drop(unsafe { shim::OutFence::from_raw(of) });
        let (held, stray) = {
            let mut g = self.inner.lock();
            if g.closed.close(false) {
                let held = g.take_held();
                self.sync_has_sibling_stamps(&g);
                (Some(held), None)
            } else {
                /* Closed earlier for an open client: a render graph installed since (none
                 * should be, as the install checks the queue is open) still goes back through
                 * the release path, which returns its slot and unmaps it; dropping it would
                 * not. */
                (None, g.sksm_render.take())
            }
        };
        let released = held.map(|held| self.release_held(held));
        let stray_quarantined = stray.is_some_and(|sr| {
            self.release_sksm_render(sr, &self.render_stamp_slot, &mut None, false)
        });
        self.progress_timeline.detach();
        self.stamp_slot.drain_retired_timestamps();
        self.render_stamp_slot.drain_retired_timestamps();
        if self.spec.is_classic() { self.vm.drain_classic_render_timestamps(); }
        {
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
        crate::shim::vma_revoke(self.progress_bo.as_raw(), self.owner_file);
        crate::shim::vma_revoke(self.ring_bo.as_raw(), self.owner_file);
        self.vm.note_asid_fence(self.fw.control_fence());
        let quarantined =
            stray_quarantined || released.as_ref().is_some_and(|r| r.quarantined_vm);
        Vm::note_queue_detached(&self.vm, &self.fw, quarantined);
        if let Some(released) = released { self.finish_held(released); }
    }
}

#[kernel::macros::kunit_tests(aurora_render_overlap)]
mod render_overlap_tests {
    use super::*;
    #[test]
    fn test_hal200_replay_order() {
        let mut cmds = [2, 4, 5];
        let mut saved = [12, 14, 15];
        let mut tail = [0, 1, 3, 6];
        let mut pending = [10, 11, 13, 16];
        merge_render_replays(&mut cmds, &mut saved, &mut tail[1..], &mut pending[1..], |c| *c);
        assert_eq!(cmds, [1, 2, 3]);
        assert_eq!(saved, [11, 12, 13]);
        assert_eq!(tail, [0, 4, 5, 6]);
        assert_eq!(pending, [10, 14, 15, 16]);
        assert!(render_engine(0) != render_engine(1));
        assert!(paired_waits_fit(2, 0, false));
        assert!(!paired_waits_fit(2, 0, true));
        assert!(paired_waits_fit(1, 1, false));
        assert!(!paired_waits_fit(1, 1, true));
        assert_eq!(render_engine(1), RETAINED_SIBLING);
    }
    #[test]
    fn test_hal200_review_fixes() {
        // 1. render_prefix_target keeps full wait when prior >= rseq, and takes max of stages.
        let mut a = DecodedCmd::zeroed();
        a.pkt_type = uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER as u16;
        a.rseq = 1;
        a.attachments.count = 1;
        a.attachments.ranges[0] = (0x1000, 0x2000);
        let mut b = DecodedCmd::zeroed();
        b.pkt_type = a.pkt_type;
        b.rseq = 2;
        b.attachments.count = 1;
        b.attachments.ranges[0] = (0x4000, 0x5000);
        assert_eq!(render_prefix_target(&b), 0);
        b.render.ta_prior_render = 2;
        assert_eq!(render_prefix_target(&b), 1);
        assert!(!renders_independent(&[a.clone(), b.clone()], 0, 1));
        b.render.ta_prior_render = 5;
        assert_eq!(render_prefix_target(&b), 1);
        assert!(!renders_independent(&[a.clone(), b.clone()], 0, 1));
        let mut c = b.clone();
        c.rseq = 3;
        c.render.ta_prior_render = 5;
        c.render.frag_prior_render = 2;
        assert_eq!(render_prefix_target(&c), 2);
        c.render.ta_prior_render = 0;
        assert_eq!(render_prefix_target(&c), 1);
        let mut first = a.clone();
        first.render.ta_prior_render = 1;
        assert_eq!(render_prefix_target(&first), 0);

        // 2. RenderLog::clear_pair drops reclaimed sibling entries and through() orders by seq.
        let mut log = RenderLog::new().unwrap();
        log.note(RenderMark { seq: 1, kick: 500, stamp: 1, pair: 1, initbm: false });
        log.note(RenderMark { seq: 2, kick: 100, stamp: 2, pair: 0, initbm: false });
        log.clear_pair(1);
        assert_eq!(log.through(2, 1), Through::Nothing);
        assert_eq!(
            log.through(2, 0),
            Through::At(RenderMark { seq: 2, kick: 100, stamp: 2, pair: 0, initbm: false }),
        );
        log.note(RenderMark { seq: 3, kick: 900, stamp: 3, pair: 1, initbm: false });
        log.note(RenderMark { seq: 4, kick: 10, stamp: 1, pair: 1, initbm: false });
        assert_eq!(
            log.through(4, 1),
            Through::At(RenderMark { seq: 4, kick: 10, stamp: 1, pair: 1, initbm: false }),
        );

        // 3. Non-M5 backlog caps firmware waits at 1 and rejects compute with busy local render.
        assert_eq!(backlog_max_fw_waits(true, true, false, false), FW_WAITS);
        assert_eq!(backlog_max_fw_waits(false, true, false, false), 1);
        assert_eq!(backlog_max_fw_waits(false, true, true, false), 1);
        assert_eq!(backlog_max_fw_waits(false, true, true, true), 0);
    }
    #[test]
    fn test_hal200_fragment_wait() {
        let mut live = KVVec::new();
        let depth = render_depth(false, 2);
        assert!(live.resize(2 * depth, None, GFP_KERNEL).is_ok());
        let mut ranges = ring::Attachments { ranges: [(0, 0); ring::MAX_ATTACHMENTS], count: 1 };
        ranges.ranges[0] = (100, 200);
        let mut objects = crate::vm::ObjectSpans::empty();
        objects.push(17, 0, 100);
        let mut f = Footprint { ranges, whole: true, objects };
        let at = |stamp, ord, q, footprint| Some(LiveRender {
            stamp, seq: ord, ord, fs_kick: (q, stamp), footprint,
        });
        live[1] = at(1, 1, 7, f);
        f.ranges.ranges[0] = (200, 300);
        f.objects.spans[0].object = 18;
        live[depth + 1] = at(1, 2, 9, f);
        live[depth + 2] = at(2, 3, 9, f);
        let wait = |p: usize, retired, prefix, f: &Footprint| {
            hal200_fragment_wait(&live[p * depth..(p + 1) * depth], retired, prefix, f)
                .map(|(kick, _)| kick)
        };
        assert_eq!(wait(0, 0, 0, &f), None);
        assert_eq!(wait(1, 0, 2, &f), Some((9, 2)));
        f.ranges.ranges[0] = (300, 400);
        f.objects.spans[0].object = 17;
        assert_eq!(wait(0, 0, 0, &f), Some((7, 1)));
        assert_eq!(wait(1, 0, 0, &f), None);
        assert_eq!(wait(1, 0, 2, &f), Some((9, 1)));
        assert_eq!(wait(1, 1, 2, &f), None);
        f.ranges.count = 0;
        assert_eq!(wait(1, 1, 0, &f), Some((9, 2)));
        assert_eq!(wait(0, 1, 0, &f), None);
        live[depth + 2] = at(2, 3, 9, f);
        f.ranges.count = 1;
        assert_eq!(hal200_fragment_wait(&live[depth..], 0, 0, &f), Some(((9, 2), 2)));
        clear_live_render_pair(&mut live, 1, 2);
        assert_eq!(hal200_fragment_wait(&live[depth..], 0, 0, &f), None);

        // Reset clears old identities. Pair zero's replay publishes a new
        // stamp and kick before the next pair's TA resolves its waits.
        clear_live_render_pair(&mut live, 0, 2);
        assert_eq!(hal200_fragment_wait(&live[..depth], 0, 1, &f), None);
        let new_stamp = depth as u64 + 1;
        live[1] = Some(LiveRender {
            stamp: new_stamp, seq: 4, ord: 1, fs_kick: (13, 900), footprint: f,
        });
        for prefix in [0, 1] {
            assert_eq!(
                hal200_fragment_wait(&live[..depth], new_stamp - 1, prefix, &f),
                Some(((13, 900), new_stamp)),
            );
        }
        assert_eq!(hal200_fragment_wait(&live[..depth], new_stamp, 1, &f), None);
    }
    #[test]
    fn test_upper_half_render_hazard() {
        let mut live = KVVec::new();
        assert!(live.resize(64, None, GFP_KERNEL).is_ok());
        let mut ranges = ring::Attachments { ranges: [(0, 0); ring::MAX_ATTACHMENTS], count: 1 };
        ranges.ranges[0] = (0x1000, 0x2000);
        let footprint = Footprint { ranges, whole: false, objects: crate::vm::ObjectSpans::empty() };
        let kick = (7, 105);
        live[33] = Some(LiveRender { stamp: 33, seq: 33, ord: 33, fs_kick: kick, footprint });
        let lookup = |pairs, retired, pair, after| {
            find_live_render_overlap(&live, pairs, retired, &footprint, pair, after)
        };
        let pending = [32, u64::MAX];
        assert_eq!(lookup(1, pending, Some(0), 32), Some((0, kick, 33)));
        assert_eq!(lookup(1, pending, None, 32), Some((0, kick, 33)));
        assert_eq!(lookup(1, pending, Some(0), 33), None);
        assert_eq!(lookup(1, [33, u64::MAX], Some(0), 32), None);
        assert_eq!(lookup(2, [0, 32], Some(0), 32), None);
        assert_eq!(lookup(2, [0, 32], Some(1), 32), Some((1, kick, 33)));
    }
    #[test]
    fn test_park_retry_step() {
        let mut n = 0;
        /* Slots full: park under the turn, wait without it. */
        assert_eq!(park_retry_step(true, true, &mut n), ParkStep::Park);
        assert_eq!(park_retry_step(true, false, &mut n), ParkStep::Wait);
        /* Transient frees seen without the turn never fail, however many. */
        for _ in 0..16 { assert_eq!(park_retry_step(false, false, &mut n), ParkStep::Wait); }
        assert_eq!(n, 0);
        /* Under the turn: three retries, then not slot exhaustion. */
        for _ in 0..3 { assert_eq!(park_retry_step(false, true, &mut n), ParkStep::Retry); }
        assert_eq!(park_retry_step(false, true, &mut n), ParkStep::Fail);
        /* A full pool in between starts the count again. */
        n = 0;
        for _ in 0..3 { assert_eq!(park_retry_step(false, true, &mut n), ParkStep::Retry); }
        assert_eq!(park_retry_step(true, true, &mut n), ParkStep::Park);
        for _ in 0..3 { assert_eq!(park_retry_step(false, true, &mut n), ParkStep::Retry); }
    }
    #[test]
    fn test_g17p_parking_gate() {
        let mut tier3 = 0usize;
        let mut classic = 0usize;
        let mut g17p_hal200 = 0usize;
        let mut m5_family = 0usize;
        for spec in crate::chip::CHIPS.iter() {
            let is_g17p = crate::fw::Firmware::spec_is_g17p(spec);
            if spec.is_tier3() {
                assert!(!is_g17p);
                tier3 += 1;
            } else if spec.is_classic() {
                assert!(!is_g17p);
                classic += 1;
            } else if spec.is_m5_family() {
                assert!(!is_g17p);
                m5_family += 1;
            } else {
                assert!(is_g17p);
                g17p_hal200 += 1;
            }
        }
        assert!(tier3 >= 8);
        assert!(classic >= 6);
        assert!(g17p_hal200 >= 3);
        assert!(m5_family >= 7);
        assert!(crate::chip::CHIPS.iter().any(|s| {
            s.is_g17p_silicon() && !crate::fw::Firmware::spec_is_g17p(s)
        }));
        assert!(crate::fw::Firmware::spec_is_g17p(crate::chip::lookup_by_id(0x6040).unwrap()));
        assert!(crate::fw::Firmware::spec_is_g17p(crate::chip::lookup_by_id(0x6041).unwrap()));
        assert!(crate::fw::Firmware::spec_is_g17p(crate::chip::lookup_by_id(0x8140).unwrap()));
        assert!(!crate::fw::Firmware::spec_is_g17p(crate::chip::lookup_by_id(0x8103).unwrap()));
        assert!(!crate::fw::Firmware::spec_is_g17p(crate::chip::lookup_by_id(0x6021).unwrap()));
        assert!(!crate::fw::Firmware::spec_is_g17p(crate::chip::lookup_by_id(0x8132).unwrap()));
        assert!(!crate::fw::Firmware::spec_is_g17p(crate::chip::lookup_by_id(0x6050).unwrap()));
        assert!(!crate::fw::Firmware::spec_is_g17p(crate::chip::lookup_by_id(0x8142).unwrap()));
    }
    #[test]
    fn test_first_graph_outranks_second_ones() {
        /* The M5 Max waits for a second graph to come back, the M5 Pro has none. */
        let serves = |cores_id, core_id| {
            let pairs = crate::chip::select_t6050(cores_id, core_id).unwrap().render_pairs();
            [Park::Render, Park::Qid].map(|park| second_graph_serves(park, pairs))
        };
        assert_eq!(serves(0x0b04_1100, 0x0011_040a), [true, false]);
        assert_eq!(serves(0x0b03_1100, 0x0011_020a), [false, false]);
        /* While a queue waits, a busy client starts nothing on its second graph, so it runs dry.
         * It fills its first one as a queue does that never had a second. */
        let depth = render_depth(true, 2);
        let busy = [(depth, 5, true), (1, 6, true)];
        assert_eq!(render_pair(&busy[..usable_render_pairs(true, false, true)], depth, None, true), 1);
        assert_eq!(render_pair(&busy[..usable_render_pairs(true, true, true)], depth, None, true), 0);
        assert_eq!(render_pair(&busy[..usable_render_pairs(true, true, true)], depth, Some(1), true), 0);
        assert_eq!(render_pair(&busy[..usable_render_pairs(true, false, false)], depth, None, true), 0);
        assert_eq!(render_pair(&busy[..usable_render_pairs(true, false, false)], depth, Some(1), true), 0);
        assert_eq!(
            [
                usable_render_pairs(false, false, true),
                usable_render_pairs(false, true, true),
                usable_render_pairs(true, false, false),
            ],
            [1, 1, 1],
        );
        /* The idle shrink took a second graph's bulk memory, or a submit brings it back: the
         * graph stays for now. With nothing being mapped it goes back, also from a queue that
         * submits. */
        assert_eq!(
            [(false, true), (false, false), (true, true), (true, false)]
                .map(|(has_bulk, claimed)| render_sibling_pinned(has_bulk, claimed)),
            [true, false, false, false],
        );
    }
    #[test]
    fn test_tvb_defer_ignores_eagain_race() {
        assert!(!should_defer_tvb(&Ok(()), 20, 20));
        assert!(!should_defer_tvb(&Err(EAGAIN), 20, 20));
        assert!(should_defer_tvb(&Ok(()), 10, 20));
        assert!(should_defer_tvb(&Err(ENOMEM), 20, 20));
        assert!(should_defer_tvb(&Err(ENOSPC), 20, 20));
    }
    #[test]
    fn test_non_m5_render_retains_foreign_fence() {
        let mk_slot = |qid| {
            Arc::pin_init(StampSlot::new(qid, core::ptr::null_mut()), GFP_KERNEL).unwrap()
        };
        let export = |f: &Fence, qid: u32, ts: u64, render: bool| {
            fence::export_source(
                f,
                FwSource { qid, ts, render, vm: 7, gen: 1, has_host_ts: false },
            );
        };

        /*
         * Single-pair HAL200 (paired_hal200 == false, e.g. T6041 with one render pair):
         * both a local compute producer and a foreign cross-queue FwWaits producer must be
         * stored in Retained.producers and attached to rend_slot.set_producer().
         */
        let comp_slot = mk_slot(32);
        let foreign_slot = mk_slot(33);
        let rend_slot = mk_slot(1);
        let (local_comp, s_comp) = comp_slot.push(true).unwrap();
        let (foreign, _s_for) = foreign_slot.push(true).unwrap();
        export(&foreign, 33, 5, false);
        let mut fw_waits = FwWaits::new();
        assert!(fw_waits.adopt(&foreign, 7, false));
        assert!(g17p_fw_wait_representable(fw_waits.live_foreign_count(None), false));

        let (rend_f, s_rend) = rend_slot.push(false).unwrap();
        let saved = collect_non_m5_render_producers(
            &comp_slot, None, &fw_waits, &rend_slot, false, s_rend,
            Some(local_comp.clone()), None,
        );
        let retained = Retained { stamp: s_rend, cmd: DecodedCmd::zeroed(), producers: saved };
        assert_eq!(retained.producers[0].as_ref().map(|f| f.raw()), Some(local_comp.raw()));
        assert_eq!(retained.producers[1].as_ref().map(|f| f.raw()), Some(foreign.raw()));

        /* Fault on the foreign producer must cancel the render even when local compute passes. */
        assert_eq!(comp_slot.retire_hardirq(s_comp, 1), 1);
        foreign_slot.abort_all(EIO);
        assert_eq!(rend_slot.retire_hardirq(s_rend, 2), 1);
        assert_eq!(shim::fence_error(rend_f.raw()), ECANCELED.to_errno());

        /* Single-pair with no local compute producer stores the foreign fence in slot 0. */
        let foreign_slot2 = mk_slot(34);
        let (foreign2, _) = foreign_slot2.push(true).unwrap();
        export(&foreign2, 34, 6, false);
        let mut fw_waits2 = FwWaits::new();
        assert!(fw_waits2.adopt(&foreign2, 7, false));
        let (rend_f2, s_rend2) = rend_slot.push(false).unwrap();
        let saved2 = collect_non_m5_render_producers(
            &comp_slot, None, &fw_waits2, &rend_slot, false, s_rend2, None, None,
        );
        assert_eq!(saved2[0].as_ref().map(|f| f.raw()), Some(foreign2.raw()));
        assert!(saved2[1].is_none());
        foreign_slot2.abort_all(EIO);
        assert_eq!(rend_slot.retire_hardirq(s_rend2, 3), 1);
        assert_eq!(shim::fence_error(rend_f2.raw()), ECANCELED.to_errno());

        /*
         * Paired HAL200 (paired_hal200 == true) with sibling render producer in saved[1]
         * and no local compute producer places the foreign fence in saved[0], and when both
         * slots are already occupied it neither overflows nor clobbers saved[1].
         */
        let other_slot = mk_slot(3);
        let foreign_slot3 = mk_slot(35);
        let (other_f, s_other) = other_slot.push(false).unwrap();
        let (foreign3, _) = foreign_slot3.push(true).unwrap();
        export(&foreign3, 35, 7, false);
        let mut fw_waits3 = FwWaits::new();
        assert!(fw_waits3.adopt(&foreign3, 7, false));
        let (rend_f3, s_rend3) = rend_slot.push(false).unwrap();
        let saved3 = collect_non_m5_render_producers(
            &comp_slot, Some(&other_slot), &fw_waits3, &rend_slot, true, s_rend3,
            None, Some(s_other),
        );
        assert_eq!(saved3[0].as_ref().map(|f| f.raw()), Some(foreign3.raw()));
        assert_eq!(saved3[1].as_ref().map(|f| f.raw()), Some(other_f.raw()));

        let (local_comp2, _) = comp_slot.push(true).unwrap();
        let (rend_f4, s_rend4) = rend_slot.push(false).unwrap();
        let saved4 = collect_non_m5_render_producers(
            &comp_slot, Some(&other_slot), &fw_waits3, &rend_slot, true, s_rend4,
            Some(local_comp2.clone()), Some(s_other),
        );
        assert_eq!(saved4[0].as_ref().map(|f| f.raw()), Some(local_comp2.raw()));
        assert_eq!(saved4[1].as_ref().map(|f| f.raw()), Some(other_f.raw()));

        foreign_slot3.abort_all(EIO);
        assert_eq!(rend_slot.retire_hardirq(s_rend3, 4), 1);
        assert_eq!(shim::fence_error(rend_f3.raw()), ECANCELED.to_errno());
        assert_eq!(rend_slot.retire_hardirq(s_rend4, 5), 1);
        assert_eq!(shim::fence_error(rend_f4.raw()), 0);
        other_slot.abort_all(ECANCELED);
        comp_slot.abort_all(ECANCELED);
    }
}

#[kernel::macros::kunit_tests(aurora_kick_inputs)]
mod kick_input_tests {
    use super::*;

    const BINARY: u32 = uapi::drm_aurora_sync_type_DRM_AURORA_SYNC_SYNCOBJ;
    const TIMELINE: u32 = uapi::drm_aurora_sync_type_DRM_AURORA_SYNC_TIMELINE_SYNCOBJ;
    const CUMULATIVE: u32 = uapi::drm_aurora_sync_type_DRM_AURORA_SYNC_TIMELINE_CUMULATIVE;

    /// Whether the KICK waits for a fence, or the error that refuses it.
    fn waits(obj: &SyncObj, sync_type: u32, timeline_value: u64) -> Result<bool> {
        let sync = uapi::drm_aurora_sync { sync_type, timeline_value, ..Default::default() };
        in_sync_fence(obj, &sync).map(|f| f.is_some())
    }

    #[test]
    fn test_in_sync_without_a_fence_is_refused() {
        let obj = SyncObj::new_kunit().unwrap();
        assert_eq!(waits(&obj, BINARY, 0), Err(EINVAL));
        assert_eq!(waits(&obj, TIMELINE, 1), Err(EINVAL));
        /* A timeline starts at 0, so that point has always been reached. */
        assert_eq!(waits(&obj, TIMELINE, 0), Ok(false));

        /* The same syncobj is accepted once it has a fence, and refused again after a reset. */
        obj.replace_fence(Some(&shim::fence_stub()));
        assert_eq!(waits(&obj, BINARY, 0), Ok(true));
        obj.replace_fence(None);
        assert_eq!(waits(&obj, BINARY, 0), Err(EINVAL));
    }

    #[test]
    fn test_in_sync_points_and_types() {
        let slot = Arc::pin_init(
            StampSlot::new_with_base(0, 0, core::ptr::null_mut()), GFP_KERNEL,
        ).unwrap();
        let (fence, stamp) = slot.push(true).unwrap();
        let obj = SyncObj::new_kunit().unwrap();
        obj.add_point(FenceChain::new().unwrap(), &fence, 5);
        /* A pending point covers the ones before it; one never submitted has nothing to wait
         * for. */
        assert_eq!(waits(&obj, TIMELINE, 5), Ok(true));
        assert_eq!(waits(&obj, TIMELINE, 3), Ok(true));
        assert_eq!(waits(&obj, TIMELINE, 6), Err(EINVAL));
        assert_eq!(waits(&obj, BINARY, 5), Err(EINVAL));
        assert_eq!(waits(&obj, CUMULATIVE, 5), Err(EINVAL));
        slot.retire_hardirq(stamp, 1);
    }
}

#[kernel::macros::kunit_tests(aurora_kick_outputs)]
mod kick_output_tests {
    use super::*;
    #[test]
    fn m5_usage_records_are_private() {
        let support = 0x1_0000;
        let state = support + PAGE_SIZE as u64;
        let mut end = support + SKSM_SUPPORT_STAMP_OFF as u64 + 64;
        for slot in 0..SKSM_RENDER_SLOTS_MAX {
            let (off, [ta, fs]) = m5_render_usage(support, slot);
            assert_eq!(ta, support + off as u64);
            assert!(ta >= end);
            assert_eq!(fs, ta + 64);
            end = fs + 64;
            assert!(end <= state);
            for clusters in [2, 4, 8] {
                let (t, f, _) = sksm_state_pages(true, clusters);
                let base = state + (slot * SKSM_STATE_SLOT_STRIDE) as u64;
                assert!(end <= base + t as u64 && end <= base + f as u64);
            }
        }
    }
    #[test]
    fn test_m5_render_overlap() {
        let mut cmd = DecodedCmd::zeroed();
        cmd.attachments.count = 1;
        cmd.attachments.ranges[0] = (0x4000, 0x8000);
        cmd.render.render_flags = uapi::drm_aurora_render_flags_DRM_AURORA_RENDER_WHOLE_ATTACHMENTS;
        let fp = Footprint::of(&cmd);
        assert!(fp.is_some());
        let Some(whole) = fp else { return };
        let split = Footprint { whole: false, ..whole };
        let entry = |stamp, footprint| {
            Some(LiveRender { stamp, seq: stamp, ord: stamp, fs_kick: (7, stamp), footprint })
        };
        let live = [entry(2, whole), entry(1, split)];
        assert!(!render_covered(&cmd));
        assert_eq!(prior_fragment(&live, &whole, 1, 3, true), None);
        assert_eq!(prior_fragment(&live, &whole, 0, 3, true), Some((7, 1)));
        assert_eq!(prior_fragment(&live, &split, 0, 3, true), Some((7, 2)));
        assert_eq!(prior_fragment(&live, &whole, 1, 3, false), Some((7, 2)));
        cmd.render.frag_prior_render = 1;
        assert!(render_covered(&cmd));
        cmd.render.frag_prior_render = 0;
        cmd.render.ta_prior_render = 1;
        assert!(render_covered(&cmd));
        assert!(!promote_frag_compute_to_ta(false, 2, true));
        assert!(!promote_frag_compute_to_ta(true, 1, false));
        assert!(!promote_frag_compute_to_ta(true, 1, true));
        assert!(!promote_frag_compute_to_ta(true, 2, false));
        assert!(promote_frag_compute_to_ta(true, 2, true));
    }
    fn retry_timeline() -> Result<bool> {
        let timeline = SyncObj::new_kunit()?;
        let slot = Arc::pin_init(
            StampSlot::new_with_base(0, 0, core::ptr::null_mut()), GFP_KERNEL,
        )?;
        let (published, stamp) = slot.push(true)?;
        let mut outputs = KickOutputs::default();
        outputs.stack[0] = Some((
            timeline.clone(), uapi::drm_aurora_sync_type_DRM_AURORA_SYNC_TIMELINE_SYNCOBJ, 1,
            Some(FenceChain::new()?),
        ));
        outputs.len = 1;
        outputs.published = true;
        let request = uapi::drm_aurora_kick {
            prod_bytes: 32, out_sync_count: 1, ..Default::default()
        };
        let mut saved = PendingKick {
            caller: ARef::from(&**kernel::current!()), request, outputs,
            fence: Some(shim::OutFence::new().ok_or(ENOMEM)?),
        };
        if !saved.matches(&request) || timeline.fence_get().is_some() { return Ok(false); }
        let another = uapi::drm_aurora_kick { prod_bytes: 64, ..request };
        if saved.matches(&another) { return Ok(false); }
        let failed = saved.fence.take().ok_or(EINVAL)?.arm(&[published.raw()], Some(EIO));
        saved.outputs.attach(failed.clone(), None, false, false, None)?;
        let point = timeline.fence_get().ok_or(EINVAL)?.chain_find_seqno(1)?.ok_or(EINVAL)?;
        if shim::fence_is_signaled(point.raw()) { return Ok(false); }
        slot.retire_hardirq(stamp, 1);
        Ok(shim::fence_is_signaled(point.raw())
            && shim::fence_error(failed.raw()) == EIO.to_errno())
    }
    #[test]
    fn test_g17p_partial_replay_reselects_before_sleep() {
        let gate = shim::fence_stub();
        assert!(matches!(blocked_next(Some(&gate), KeepReason::Replay, true), Next::Done));
        assert!(matches!(blocked_next(Some(&gate), KeepReason::Replay, false), Next::Wait(_)));
        assert!(matches!(blocked_next(None, KeepReason::Replay, false), Next::Done));
        assert!(matches!(blocked_next(None, KeepReason::Room, false), Next::Retry));
    }
    #[test]
    fn test_partial_kick_timeline_waits_for_published_prefix_on_error() {
        assert!(matches!(retry_timeline(), Ok(true)));
    }
    #[test]
    fn test_tier3_render_waits_prior_render_only_on_ta_prior() {
        let mut cmd = DecodedCmd::zeroed();
        cmd.pkt_type = uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER as u16;
        cmd.render.frag_prior_render = 1;
        assert!(!Queue::tier3_render_waits_prior_render(&cmd));
        cmd.render.ta_prior_render = 1;
        assert!(Queue::tier3_render_waits_prior_render(&cmd));
        cmd.render.ta_prior_render = 2;
        assert!(Queue::tier3_render_waits_prior_render(&cmd));
        cmd.pkt_type = uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE as u16;
        assert!(!Queue::tier3_render_waits_prior_render(&cmd));
    }
    #[test]
    fn test_classic_compute_skips_sksm_pool_retire() {
        // Classic queues have no SKSM compute graph (`comp_graph()` returns `Err(ENODEV)`),
        // so back-to-back dispatches must pipeline to depth >= 2 without `KeepReason::Pool`.
        for chip_id in [0x6030u32, 0x8132] {
            let spec = crate::chip::lookup_by_id(chip_id).unwrap();
            assert!(spec.is_classic());
            let slot = Arc::pin_init(
                StampSlot::new_with_base(6, 0, core::ptr::null_mut()),
                GFP_KERNEL,
            )
            .unwrap();
            for from_kick in [true, true, false] {
                let retire = compute_pool_retire(
                    spec,
                    || Ok(0),
                    |_| Err(ENODEV),
                    || slot.latest_pending(),
                )
                .unwrap();
                assert!(pool_keep(from_kick, retire).is_none());
                assert!(slot.push(false).is_ok());
            }
            assert!(slot.in_flight() >= 2);
            slot.abort_all(ECANCELED);
        }

        // SKSM compute queues still gate on `KeepReason::Pool` whenever `pool_covers_compute`
        // is false, and pipeline cleanly once covered.
        let sksm_spec = crate::chip::lookup_by_id(0x6040).unwrap();
        assert!(!sksm_spec.is_classic());
        let sksm_slot = Arc::pin_init(
            StampSlot::new_with_base(7, 0, core::ptr::null_mut()),
            GFP_KERNEL,
        )
        .unwrap();
        let mut cmd = DecodedCmd::zeroed();
        cmd.pkt_type = uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE as u16;

        // Covered pool pipelines back-to-back dispatches to depth 2.
        let mut last_fence = None;
        let mut last_stamp = 0u64;
        for _ in 0..2 {
            let retire = compute_pool_retire(
                sksm_spec,
                || Ok(64),
                |need| Ok(compute_pool_covers(false, 64, None, &cmd, need)),
                || sksm_slot.latest_pending(),
            )
            .unwrap();
            assert!(pool_keep(true, retire).is_none());
            let (f, s) = sksm_slot.push(false).unwrap();
            last_fence = Some(f);
            last_stamp = s;
        }
        assert_eq!(sksm_slot.in_flight(), 2);
        let latest = last_fence.unwrap();

        // Uncovered pool blocks kick for worker and blocks worker on the latest pending fence.
        let retire_kick = compute_pool_retire(
            sksm_spec,
            || Ok(64),
            |need| Ok(compute_pool_covers(false, 16, None, &cmd, need)),
            || sksm_slot.latest_pending(),
        )
        .unwrap();
        assert!(matches!(pool_keep(true, retire_kick), Some((None, KeepReason::Pool))));

        let retire_worker = compute_pool_retire(
            sksm_spec,
            || Ok(64),
            |need| Ok(compute_pool_covers(false, 16, None, &cmd, need)),
            || sksm_slot.latest_pending(),
        )
        .unwrap();
        assert!(matches!(
            pool_keep(false, retire_worker),
            Some((Some(f), KeepReason::Pool)) if f.raw() == latest.raw()
        ));

        // Once drained, worker proceeds to grow (`PoolWait::Grow` -> `None`).
        assert_eq!(sksm_slot.retire_hardirq(last_stamp, 0), 2);
        let retire_drained = compute_pool_retire(
            sksm_spec,
            || Ok(64),
            |need| Ok(compute_pool_covers(false, 16, None, &cmd, need)),
            || sksm_slot.latest_pending(),
        )
        .unwrap();
        assert!(pool_keep(false, retire_drained).is_none());

        // HAL400 compute resources require an installed covering HWM before pipelining.
        let hal400_spec = crate::chip::lookup_by_id(0x8152).unwrap();
        assert!(!hal400_spec.is_classic() && hal400_spec.is_hal400());
        let raw_res = uapi::drm_aurora_g18_compute_resources {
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
        let mut res_cmd = DecodedCmd::zeroed();
        res_cmd.pkt_type = uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE as u16;
        res_cmd.has_resources = true;
        res_cmd.compute_plan = hal400::plan_compute_uapi(&raw_res, 12, 22).unwrap();
        let hwm = res_cmd.compute_plan.g18_hwm();
        let (f_g18, _) = sksm_slot.push(false).unwrap();

        let g18_uncovered = compute_pool_retire(
            hal400_spec,
            || Ok(hwm.blocks),
            |need| Ok(compute_pool_covers(true, hwm.blocks, None, &res_cmd, need)),
            || sksm_slot.latest_pending(),
        )
        .unwrap();
        assert!(matches!(
            pool_keep(false, g18_uncovered),
            Some((Some(f), KeepReason::Pool)) if f.raw() == f_g18.raw()
        ));

        let g18_covered = compute_pool_retire(
            hal400_spec,
            || Ok(hwm.blocks),
            |need| Ok(compute_pool_covers(true, hwm.blocks, Some(hwm), &res_cmd, need)),
            || sksm_slot.latest_pending(),
        )
        .unwrap();
        assert!(pool_keep(true, g18_covered).is_none());
        sksm_slot.abort_all(ECANCELED);
    }
    #[test]
    fn test_tier3_cross_engine_prior_gating() {
        let mut comp = DecodedCmd::zeroed();
        comp.pkt_type = uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE as u16;
        assert!(!Queue::tier3_compute_waits_prior_render(&comp));
        assert!(!Queue::tier3_render_waits_prior_compute(&comp));
        comp.compute.prior_render = 1;
        assert!(Queue::tier3_compute_waits_prior_render(&comp));
        comp.compute.prior_render = 3;
        assert!(Queue::tier3_compute_waits_prior_render(&comp));

        let mut rend = DecodedCmd::zeroed();
        rend.pkt_type = uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER as u16;
        assert!(!Queue::tier3_render_waits_prior_compute(&rend));
        assert!(!Queue::tier3_compute_waits_prior_render(&rend));
        rend.render.ta_prior_compute = 1;
        assert!(Queue::tier3_render_waits_prior_compute(&rend));
        rend.render.ta_prior_compute = 0;
        rend.render.frag_prior_compute = 2;
        assert!(Queue::tier3_render_waits_prior_compute(&rend));
        rend.render.ta_prior_compute = 1;
        assert!(Queue::tier3_render_waits_prior_compute(&rend));
    }
}

#[kernel::macros::kunit_tests(aurora_sksm_tvb_shrink)]
mod sksm_tvb_shrink_tests {
    use super::*;

    struct DropTrack<'a>(&'a AtomicU32);

    impl Drop for DropTrack<'_> {
        fn drop(&mut self) {
            self.0.fetch_add(1, Ordering::Relaxed);
        }
    }

    fn rd32(buf: &[u8], off: usize) -> u32 {
        u32::from_le_bytes([buf[off], buf[off + 1], buf[off + 2], buf[off + 3]])
    }

    fn alloc_pb(bytes: usize) -> KVVec<u8> {
        let mut buf = KVVec::new();
        assert!(buf.resize(bytes, 0, GFP_KERNEL).is_ok());
        buf
    }

    fn make_base_blocks(is_m5: bool) -> [u64; 48] {
        let stride = if is_m5 { 0x88000u64 } else { 0x28000u64 };
        let base = if is_m5 { 0x10_03c0_0000u64 } else { 0x10_02e0_0000u64 };
        core::array::from_fn(|i| base + (i as u64) * stride)
    }

    fn init_pb(buf: &mut [u8], lay: cmd::PbLayout, base_blocks: &[u64]) {
        cmd::encode_sksm_pb_graph(
            buf,
            lay,
            0xffff_fe00_0010_0000,
            0x10_0200_0000,
            0x10_0202_0000,
            0xffff_fe00_0020_0000,
            base_blocks,
            0x10_0204_0000,
            0x10_0206_0000,
            2,
        );
    }

    #[test]
    fn test_sksm_pb_shrink_hal200_and_hal300() {
        for is_m5 in [false, true] {
            let lay = cmd::PbLayout::new(is_m5, 24 << 30);
            let n = if is_m5 { cmd::M5_TVB_BLOCKS } else { cmd::G17P_TVB_BLOCKS };
            let base = make_base_blocks(is_m5);
            let base_slice = &base[..n];
            let pages_per_blk = lay.block_pages();
            let expected_pages = (n * pages_per_blk) as u32;
            let control_off = lay.control_off();
            let blocks_off = lay.blocks_off();
            let counter_off = if is_m5 { 0x200 } else { 0x28000 };
            let scene_off = if is_m5 { 0x400 } else { 0x38000 };

            let mut fresh = alloc_pb(lay.bytes());
            init_pb(&mut fresh, lay, base_slice);
            let mut pb = alloc_pb(lay.bytes());
            pb.copy_from_slice(&fresh);

            // Simulate active renders mutating counters, scene state, peak stats, and grown TVB.
            put_u32(&mut pb, counter_off, 0x1234_5678);
            put_u32(&mut pb, scene_off + 0x48, 0xdead_beef);
            if is_m5 {
                let added = (0..64usize).map(|i| 0x10_8200_0000u64 + (i as u64) * 0x88000);
                let (h, list) = pb.split_at_mut(lay.pages_off);
                let (tot, grown_pages) =
                    lay.m5_idle_heap(h, n, added, 5, |i, p| put_u32(list, i * 4, p));
                put_u32(h, control_off, tot);
                put_u32(h, control_off + 4, tot);
                put_u32(h, control_off + 8, 5);
                put_u32(h, control_off + 0x40, grown_pages);
                put_u32(h, control_off + 0x60, 0);
            } else {
                let mut ext = [0u64; 64];
                for (i, slot) in ext.iter_mut().enumerate() {
                    *slot = 0x10_4200_8000u64 + (i as u64) * 0x28000;
                }
                put_u32(&mut pb, control_off + 8, 7);
                let r = cmd::encode_sksm_pb_growth(&mut pb, n, &ext, true);
                assert!(r.is_ok());
                if let Ok(r) = r {
                    put_u32(&mut pb, control_off, r.total);
                    put_u32(&mut pb, control_off + 4, r.total);
                }
                put_u32(&mut pb, cmd::G17P_PB_MAX_PAGES_OFF, 448);
                put_u32(&mut pb, control_off + 0x60, 0);
            }

            // Invalid inputs must return EINVAL without modifying `pb`.
            let mut snap = alloc_pb(lay.bytes());
            snap.copy_from_slice(&pb);
            assert_eq!(cmd::encode_sksm_pb_shrink(&mut pb, lay, &[]), Err(EINVAL));
            assert_eq!(cmd::encode_sksm_pb_shrink(&mut pb, lay, &[0x1000]), Err(EINVAL));
            assert_eq!(cmd::encode_sksm_pb_shrink(&mut pb, lay, &[0x10_02e0_4000]), Err(EINVAL));
            assert_eq!(&pb[..], &snap[..]);

            // Shrink back to base inventory.
            assert_eq!(
                cmd::encode_sksm_pb_shrink(&mut pb, lay, base_slice),
                Ok(expected_pages),
            );
            assert_eq!(rd32(&pb, 0x34), expected_pages);
            assert_eq!(rd32(&pb, 0x3c), n as u32);
            assert_eq!(rd32(&pb, 0x40), 0);
            assert_eq!(rd32(&pb, 0x54), expected_pages - 1);
            assert_eq!(rd32(&pb, control_off), n as u32);
            assert_eq!(rd32(&pb, control_off + 4), n as u32);
            assert_eq!(rd32(&pb, control_off + 8), 0);
            assert_eq!(rd32(&pb, control_off + 0x40), 0);
            assert_eq!(rd32(&pb, control_off + 0x60), 1);

            // Base block table and page list match fresh encoding; all grown tail slots are zero.
            assert_eq!(
                &pb[blocks_off..blocks_off + lay.slots * 8],
                &fresh[blocks_off..blocks_off + lay.slots * 8],
            );
            assert_eq!(
                &pb[lay.pages_off..lay.pages_off + lay.page_bytes],
                &fresh[lay.pages_off..lay.pages_off + lay.page_bytes],
            );
            // Live counters and scenes on the open queue are preserved.
            assert_eq!(rd32(&pb, counter_off), 0x1234_5678);
            assert_eq!(rd32(&pb, scene_off + 0x48), 0xdead_beef);

            // Re-growth after shrink succeeds cleanly on both HAL200 and HAL300.
            if is_m5 {
                let added = (0..16usize).map(|i| 0x10_8200_0000u64 + (i as u64) * 0x88000);
                let (h, list) = pb.split_at_mut(lay.pages_off);
                let (tot, pages) =
                    lay.m5_idle_heap(h, n, added, 0, |i, p| put_u32(list, i * 4, p));
                assert_eq!(tot, (n + 16) as u32);
                assert_eq!(pages, ((n + 16) * pages_per_blk) as u32);
            } else {
                let ext: [u64; 16] =
                    core::array::from_fn(|i| 0x10_4200_8000u64 + (i as u64) * 0x28000);
                assert_eq!(
                    cmd::encode_sksm_pb_growth(&mut pb, n, &ext, true),
                    Ok(cmd::SksmPbGrowth {
                        total: (n + 16) as u32,
                        pages: Some(((n + 16) * pages_per_blk) as u32),
                    }),
                );
            }
        }
    }

    #[test]
    fn test_m5_heap_rebind_after_reclaim() {
        let lay = cmd::PbLayout::new(true, 24 << 30);
        let n = cmd::M5_TVB_BLOCKS;
        let base = make_base_blocks(true);
        let mut fresh = alloc_pb(lay.bytes());
        init_pb(&mut fresh, lay, &base[..n]);
        let mut pb = alloc_pb(lay.bytes());
        pb.copy_from_slice(&fresh);

        // A large render grows the idle heap by 61 blocks.
        let added = (0..61usize).map(|i| 0x10_8200_0000u64 + (i as u64) * 0x88000);
        let (h, list) = pb.split_at_mut(lay.pages_off);
        let (total, pages) = lay.m5_idle_heap(h, n, added, 0, |i, p| put_u32(list, i * 4, p));
        assert_eq!((total, pages), (77, 77 * 16));

        // The idle reclaim takes the extensions, then the close resets only the control words.
        let control = lay.control_off();
        pb[control..control + 0x80].fill(0);
        put_u32(&mut pb, control, n as u32);
        put_u32(&mut pb, control + 4, n as u32);
        put_u32(&mut pb, control + 0x60, 1);

        // The next VM must get the base heap in the header, block table, page list and control.
        assert!(rebind_m5_heap(&mut pb, lay, &base[..n]).is_ok());
        assert_eq!(rd32(&pb, 0x34), (n * 16) as u32);
        assert_eq!(rd32(&pb, 0x54), (n * 16 - 1) as u32);
        assert!(pb[..] == fresh[..]);
    }

    #[test]
    fn test_sksm_tvb_shrink_state_and_guards() {
        for is_m5 in [false, true] {
            let lay = cmd::PbLayout::new(is_m5, 24 << 30);
            let n = if is_m5 { cmd::M5_TVB_BLOCKS } else { cmd::G17P_TVB_BLOCKS };
            let base = make_base_blocks(is_m5);
            let base_slice = &base[..n];
            let expected_pages = (n * lay.block_pages()) as u32;
            let mut pb = alloc_pb(lay.bytes());
            init_pb(&mut pb, lay, base_slice);
            put_u32(&mut pb, lay.control_off(), (n + 128) as u32);
            put_u32(&mut pb, lay.control_off() + 4, (n + 128) as u32);
            put_u32(&mut pb, lay.control_off() + 0x60, 0);

            let dropped = AtomicU32::new(0);
            let mut exts = KVec::new();
            assert!(exts.push(DropTrack(&dropped), GFP_KERNEL).is_ok());
            assert!(exts.push(DropTrack(&dropped), GFP_KERNEL).is_ok());
            let mut grown = 128usize;
            let mut meta = TvbShrinkMeta {
                pb_layout: lay,
                tvb_published: true,
                pb_initialized: true,
                needs_reconfig: false,
                pb_token: 41,
            };

            // Active/undrained render graph must refuse to shrink and keep all extensions live.
            let mut before = alloc_pb(lay.bytes());
            before.copy_from_slice(&pb);
            let active = apply_tvb_shrink(
                &mut pb, &mut meta, base_slice, false, &mut exts, &mut grown, || 42,
            );
            assert!(active.is_none());
            assert_eq!(exts.len(), 2);
            assert_eq!(grown, 128);
            assert_eq!(dropped.load(Ordering::Relaxed), 0);
            assert!(meta.tvb_published);
            assert!(meta.pb_initialized);
            assert!(!meta.needs_reconfig);
            assert_eq!(meta.pb_token, 41);
            assert_eq!(&pb[..], &before[..]);

            // Once drained, shrink resets PB to base blocks, frees all exts, and marks reconfig.
            let res = apply_tvb_shrink(
                &mut pb, &mut meta, base_slice, true, &mut exts, &mut grown, || 42,
            );
            assert!(res.is_some());
            if let Some((pages, freed_blocks, freed_exts)) = res {
                assert_eq!(pages, expected_pages);
                assert_eq!(freed_blocks, 128);
                assert_eq!(freed_exts.len(), 2);
                drop(freed_exts);
            }
            assert!(exts.is_empty());
            assert_eq!(grown, 0);
            assert_eq!(dropped.load(Ordering::Relaxed), 2);
            assert!(!meta.tvb_published);
            assert!(!meta.pb_initialized);
            assert!(meta.needs_reconfig);
            assert_eq!(meta.pb_token, 42);
            assert_eq!(rd32(&pb, lay.control_off()), n as u32);
            assert_eq!(rd32(&pb, lay.control_off() + 4), n as u32);
            assert_eq!(rd32(&pb, lay.control_off() + 0x60), 1);

            // Second call with no grown extensions is a no-op.
            meta.pb_initialized = true;
            meta.needs_reconfig = false;
            assert!(
                apply_tvb_shrink(
                    &mut pb, &mut meta, base_slice, true, &mut exts, &mut grown, || 43,
                )
                .is_none()
            );
            assert!(meta.pb_initialized);
            assert!(!meta.needs_reconfig);
            assert_eq!(meta.pb_token, 42);
        }
    }

    #[test]
    fn test_sksm_tvb_shrink_idle_and_pressure_policy() {
        let idle = TvbShrinkState {
            has_grown_tvb: true,
            open: true,
            claimed: false,
            has_render_backlog: false,
            in_flight: false,
            drained: true,
            healthy: true,
            killed: false,
            channel_ack_pending: false,
            restart_pending: false,
            m5_install_pending: false,
        };
        let t0 = 100_000_000_000u64;

        // Pressure shrinks immediately regardless of elapsed idle time.
        assert_eq!(sksm_tvb_shrink_due(idle, t0, t0, true), TvbShrinkDecision::ShrinkNow);
        assert_eq!(sksm_tvb_shrink_due(idle, t0 + 1, t0, true), TvbShrinkDecision::ShrinkNow);

        // Normal idle waits until TVB_SHRINK_IDLE_NS (5 s) has elapsed.
        assert_eq!(
            sksm_tvb_shrink_due(idle, t0 + 1_000_000_000, t0, false),
            TvbShrinkDecision::Wait(TVB_SHRINK_IDLE_NS - 1_000_000_000),
        );
        assert_eq!(
            sksm_tvb_shrink_due(idle, t0 + TVB_SHRINK_IDLE_NS, t0, false),
            TvbShrinkDecision::ShrinkNow,
        );

        // Every safety guard blocks both idle expiry and immediate pressure shrink.
        let guards: [&dyn Fn(&mut TvbShrinkState); 11] = [
            &|s| s.has_grown_tvb = false,
            &|s| s.open = false,
            &|s| s.claimed = true,
            &|s| s.has_render_backlog = true,
            &|s| s.in_flight = true,
            &|s| s.drained = false,
            &|s| s.healthy = false,
            &|s| s.killed = true,
            &|s| s.channel_ack_pending = true,
            &|s| s.restart_pending = true,
            &|s| s.m5_install_pending = true,
        ];
        for g in guards {
            let mut st = idle;
            g(&mut st);
            assert_eq!(
                sksm_tvb_shrink_due(st, t0 + TVB_SHRINK_IDLE_NS * 2, t0, true),
                TvbShrinkDecision::Skip,
            );
            assert_eq!(
                sksm_tvb_shrink_due(st, t0 + TVB_SHRINK_IDLE_NS * 2, t0, false),
                TvbShrinkDecision::Skip,
            );
        }
    }
}

#[kernel::macros::kunit_tests(aurora_sksm_base_mem)]
mod sksm_base_mem_tests {
    use super::*;

    fn render_pkt(w: u32, h: u32, layers: u16, utile: u8) -> uapi::drm_aurora_pkt_render {
        uapi::drm_aurora_pkt_render {
            width_px: w,
            height_px: h,
            layers,
            samples: 1,
            utile_width_px: utile,
            utile_height_px: utile,
            sample_size_bytes: 16,
            ..Default::default()
        }
    }

    #[test]
    fn test_sksm_trimmed_base_footprint_hal200_and_hal300() {
        // HAL200 (J700 MacBook Neo): 32 base TVB blocks (4 MiB), 64 KiB target records (2 MiB),
        // 512 KiB default TPC.
        let g17p_pb = cmd::PbLayout::new(false, 8 << 30);
        let g17p_r = SksmRenderLayout::new(g17p_pb, 0);
        assert_eq!(g17p_r.tvb_geometry(), (32, 0x20000, 0x28000));
        assert_eq!(g17p_r.tvb_bytes(), 4 << 20);
        assert_eq!(g17p_r.target_bytes(), 512 << 10);
        assert_eq!(g17p_r.range(RendObj::TargetRec).1, 32 * 0x1_0000);
        assert_eq!(g17p_r.pinned_bytes(), 56_992 * 1024);

        // HAL300 (M5 / M5 Pro / M5 Max / J700 27.2): 16 base TVB blocks (8 MiB), 64 KiB target
        // records (4 MiB), 4.75 MiB default TPC+GTP (512 KiB TPC + 64 * 64 KiB segs + 256 KiB),
        // plus 6 MiB state slots and 4 MiB target records.
        let m5_pb = cmd::PbLayout::new(true, 16 << 30);
        let m5_r = SksmRenderLayout::new(m5_pb, 0);
        assert_eq!(m5_r.tvb_geometry(), (16, 0x80000, 0x88000));
        assert_eq!(m5_r.tvb_bytes(), 8 << 20);
        assert_eq!(m5_r.target_bytes(), 0x4c_0000);
        assert_eq!(m5_r.range(RendObj::TargetRec).1, 64 * 0x1_0000);
        assert_eq!(m5_r.pinned_bytes(), 23_392 * 1024);

        // Bulk client ranges cover ONLY bulk objects and never touch retained control objects.
        for is_m5 in [false, true] {
            let clay = SksmComputeLayout::new(is_m5, 32);
            let c_all = clay.client_ranges();
            let c_bulk = clay.bulk_client_ranges();
            for ((all, bulk), map) in c_all.iter().zip(c_bulk.iter()).zip(SKSM_COMPUTE_MAPS.iter())
            {
                if map.bulk {
                    assert_eq!(bulk, all);
                    assert_ne!(bulk.1, 0);
                } else {
                    assert_eq!(*bulk, (0, 0));
                }
            }
            let rlay = SksmRenderLayout::new(cmd::PbLayout::new(is_m5, 16 << 30), 0);
            let r_all = rlay.client_ranges();
            let r_bulk = rlay.bulk_client_ranges();
            for ((all, bulk), map) in r_all.iter().zip(r_bulk.iter()).zip(SKSM_RENDER_MAPS.iter())
            {
                if map.bulk {
                    assert_eq!(bulk, all);
                } else {
                    assert_eq!(*bulk, (0, 0));
                }
            }
        }
    }

    #[test]
    fn test_sksm_default_targets_cover_desktop_and_grow_cleanly() {
        // Common desktop passes up to 4K 32x32 and 1080p 16x16 MSAA fit without growth.
        for (is_m5, has_gtp, clusters) in [(false, false, 1u32), (true, true, 2), (true, true, 4)] {
            let targets = SksmTargets::new(is_m5, has_gtp, false);
            for (w, h, utile) in [
                (256u32, 256u32, 32u8),
                (1920, 1080, 32),
                (1920, 1080, 16),
                (2560, 1600, 32),
                (3840, 2160, 32),
            ] {
                let lay = SksmTargetLayout::new(&render_pkt(w, h, 1, utile), clusters);
                assert!(targets.holds(&lay));
            }
            // Oversized 4K 16x16 or 4-layer passes exceed defaults and trigger target growth.
            let uhd_msaa = SksmTargetLayout::new(&render_pkt(3840, 2160, 1, 16), clusters);
            assert!(!targets.holds(&uhd_msaa));
            let layered = SksmTargetLayout::new(&render_pkt(4096, 4096, 4, 32), clusters);
            assert!(!targets.holds(&layered));
        }

        // `SksmTargets::take_all()` resets stride and geometry back to trimmed defaults.
        let mut t = SksmTargets::new(true, true, false);
        let _ = t.take_all();
        assert_eq!(t.stride(), DEFAULT_RECORD_STRIDE);
        assert_eq!(t.geometry(), TpcGeometry::default_for(true));
    }

    #[test]
    fn test_sksm_bulk_reclaim_idle_pressure_and_guards() {
        let idle = BulkReclaimState {
            has_bulk: true,
            open: true,
            claimed: false,
            has_lane_backlog: false,
            in_flight: false,
            drained: true,
            pool_settled: true,
            healthy: true,
            killed: false,
            channel_ack_pending: false,
            traversal_running: false,
            restart_pending: false,
            m5_install_pending: false,
        };
        let t0 = 50_000_000_000u64;

        // Pressure reclaims immediately on a drained open graph.
        assert_eq!(
            sksm_bulk_reclaim_due(idle, t0, t0, true),
            BulkReclaimDecision::ReclaimNow,
        );
        // Normal idle waits for SKSM_BULK_RECLAIM_IDLE_NS (5 s).
        assert_eq!(
            sksm_bulk_reclaim_due(idle, t0 + 2_000_000_000, t0, false),
            BulkReclaimDecision::Wait(SKSM_BULK_RECLAIM_IDLE_NS - 2_000_000_000),
        );
        assert_eq!(
            sksm_bulk_reclaim_due(idle, t0 + SKSM_BULK_RECLAIM_IDLE_NS, t0, false),
            BulkReclaimDecision::ReclaimNow,
        );

        // Compute-idle engine on an actively rendering client reclaims independently while
        // the active render engine (in_flight = true) is untouched.
        let mut active_render = idle;
        active_render.in_flight = true;
        assert_eq!(
            sksm_bulk_reclaim_due(idle, t0 + SKSM_BULK_RECLAIM_IDLE_NS, t0, false),
            BulkReclaimDecision::ReclaimNow,
        );
        assert_eq!(
            sksm_bulk_reclaim_due(active_render, t0 + SKSM_BULK_RECLAIM_IDLE_NS, t0, true),
            BulkReclaimDecision::Skip,
        );

        // A graph that no job picks stays while another graph of its engine works, because the
        // next kick would restore it. It goes once the whole engine is idle.
        let busy = t0 + SKSM_BULK_RECLAIM_IDLE_NS;
        let last = engine_last_pub_ns(Some(busy), [t0].into_iter());
        assert_eq!(
            sksm_bulk_reclaim_due(idle, busy, last, false),
            BulkReclaimDecision::Wait(SKSM_BULK_RECLAIM_IDLE_NS),
        );
        assert_eq!(
            sksm_bulk_reclaim_due(idle, busy + SKSM_BULK_RECLAIM_IDLE_NS, last, false),
            BulkReclaimDecision::ReclaimNow,
        );
        assert_eq!(engine_last_pub_ns(Some(t0), [0, busy].into_iter()), busy);
        assert_eq!(engine_last_pub_ns(None, core::iter::empty()), 0);

        // The same graph, now with a pool that grew for a large job at `t0`. Small jobs need less
        // than half of it, so it goes back although the engine works, whichever graph they use.
        let needed = pool_needed_ns(t0, 74, 14, busy);
        assert_eq!(needed, t0);
        assert_eq!(
            sksm_bulk_reclaim_due(idle, busy, graph_last_use_ns(last, Some(needed)), false),
            BulkReclaimDecision::ReclaimNow,
        );
        // Jobs that need about this size keep it: the next one would grow it again.
        for blocks in [7, 13, 14, 20] {
            assert_eq!(pool_needed_ns(t0, 14, blocks, busy), busy);
        }
        assert_eq!(pool_needed_ns(t0, 14, 6, busy), t0);
        assert_eq!(
            sksm_bulk_reclaim_due(idle, busy, graph_last_use_ns(last, Some(busy)), false),
            BulkReclaimDecision::Wait(SKSM_BULK_RECLAIM_IDLE_NS),
        );
        // Without a grown pool only the engine's time counts.
        assert_eq!(graph_last_use_ns(last, None), last);

        // Every safety guard blocks both idle expiry and pressure reclaim.
        let guards: [&dyn Fn(&mut BulkReclaimState); 13] = [
            &|s| s.has_bulk = false,
            &|s| s.open = false,
            &|s| s.claimed = true,
            &|s| s.has_lane_backlog = true,
            &|s| s.in_flight = true,
            &|s| s.drained = false,
            &|s| s.pool_settled = false,
            &|s| s.healthy = false,
            &|s| s.killed = true,
            &|s| s.channel_ack_pending = true,
            &|s| s.traversal_running = true,
            &|s| s.restart_pending = true,
            &|s| s.m5_install_pending = true,
        ];
        for g in guards {
            let mut st = idle;
            g(&mut st);
            assert_eq!(
                sksm_bulk_reclaim_due(st, t0 + SKSM_BULK_RECLAIM_IDLE_NS * 2, t0, true),
                BulkReclaimDecision::Skip,
            );
            assert_eq!(
                sksm_bulk_reclaim_due(st, t0 + SKSM_BULK_RECLAIM_IDLE_NS * 2, t0, false),
                BulkReclaimDecision::Skip,
            );
        }
        assert!(!sksm_idle_shrink_deferred(false, false));
        assert!(sksm_idle_shrink_deferred(true, false));
        assert!(sksm_idle_shrink_deferred(false, true));
        assert!(sksm_idle_shrink_deferred(true, true));
    }
}

#[kernel::macros::kunit_tests(aurora_kick_scratch)]
mod kick_scratch_tests {
    use super::*;

    const RING_BYTES: usize = 4096;
    const RING_MASK: u32 = (RING_BYTES - 1) as u32;
    const COMPUTE_PKT_BYTES: u32 = (core::mem::size_of::<uapi::drm_aurora_pkt_hdr>()
        + core::mem::size_of::<uapi::drm_aurora_pkt_compute>()) as u32;

    fn write_ring(ring: &mut [u8], pos: &mut u32, pkt: &[u8]) {
        for (i, &b) in pkt.iter().enumerate() {
            ring[(*pos as usize + i) & (RING_BYTES - 1)] = b;
        }
        *pos = pos.wrapping_add(pkt.len() as u32);
    }

    fn push_nop(ring: &mut [u8], pos: &mut u32) {
        let mut pkt = [0u8; 8];
        put_u32(&mut pkt, 0, uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_NOP);
        put_u32(&mut pkt, 4, 8);
        write_ring(ring, pos, &pkt);
    }

    fn push_compute(ring: &mut [u8], pos: &mut u32, base: u64) {
        let mut pkt = [0u8; 64];
        assert_eq!(COMPUTE_PKT_BYTES as usize, pkt.len());
        put_u32(&mut pkt, 0, uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE);
        put_u32(&mut pkt, 4, COMPUTE_PKT_BYTES);
        put_u64(&mut pkt, 8 + 16, base);
        put_u64(&mut pkt, 8 + 24, base + 0x1000);
        write_ring(ring, pos, &pkt);
    }

    #[test]
    fn test_decoded_ring_single_pass_reuse_and_batch_cap() {
        let mut ring = KVVec::new();
        assert!(ring.resize(RING_BYTES, 0u8, GFP_KERNEL).is_ok());
        let mut pkt_buf = KVec::new();
        assert!(pkt_buf.resize(256, 0u8, GFP_KERNEL).is_ok());
        let Ok(mut scratch_box) = KickScratch::new_boxed() else {
            panic!("KickScratch::new_boxed failed");
        };
        let scratch = &mut *scratch_box;

        // Kick 1: interspersed NOPs + 3 compute commands wrapping across u32::MAX.
        let cons_start = u32::MAX.wrapping_sub(63);
        let mut prod = cons_start;
        push_nop(&mut ring, &mut prod);
        push_compute(&mut ring, &mut prod, 0x10_0001_0000);
        push_nop(&mut ring, &mut prod);
        push_compute(&mut ring, &mut prod, 0x10_0002_0000);
        push_compute(&mut ring, &mut prod, 0x10_0003_0000);
        push_nop(&mut ring, &mut prod);

        let view = ring::RingView::from_slice(&ring);
        let mut cons = cons_start;
        scratch.decoded.begin(cons_start, prod);
        while let Ok(Some(is_nop)) = ring::read_next_into(
            view, RING_MASK, &mut cons, prod, &mut pkt_buf, &ring::RenderLimits::KUNIT, None,
            &mut scratch.cmd,
        ) {
            if !is_nop {
                scratch.decoded.push(&scratch.cmd);
            }
        }
        scratch.decoded.finish(cons);

        assert!(scratch.decoded.matches(cons_start, prod));
        assert!(!scratch.decoded.matches(cons_start.wrapping_add(8), prod));
        assert!(!scratch.decoded.matches(cons_start, prod.wrapping_add(8)));
        assert_eq!(scratch.decoded.cmds.len(), 3);
        let cap_after_first = scratch.decoded.cmds.capacity();
        assert!(cap_after_first >= 3 && cap_after_first <= KICK_BATCH);

        // Single-pass decoded commands must match a fresh reference decode and numbering.
        let (mut r_pre, mut c_pre) = (10u64, 20u64);
        for cmd in scratch.decoded.cmds.iter_mut() {
            ring::number(cmd, &mut r_pre, &mut c_pre);
        }
        let mut ref_cons = cons_start;
        let (mut r_ref, mut c_ref) = (10u64, 20u64);
        let mut idx = 0usize;
        while let Ok(Some(is_nop)) = ring::read_next_into(
            view, RING_MASK, &mut ref_cons, prod, &mut pkt_buf, &ring::RenderLimits::KUNIT, None,
            &mut scratch.cmd,
        ) {
            if is_nop { continue; }
            ring::number(&mut scratch.cmd, &mut r_ref, &mut c_ref);
            let pre = &scratch.decoded.cmds[idx];
            assert_eq!(pre.pkt_type, scratch.cmd.pkt_type);
            assert_eq!(pre.end_cons, scratch.cmd.end_cons);
            assert_eq!(pre.compute.cdm_ctrl_stream_base, scratch.cmd.compute.cdm_ctrl_stream_base);
            assert_eq!(pre.rseq, scratch.cmd.rseq);
            assert_eq!(pre.cseq, scratch.cmd.cseq);
            idx += 1;
        }
        assert_eq!(idx, 3);
        assert_eq!((r_pre, c_pre), (r_ref, c_ref));

        // Kick 2: empty kick (prod == cons) and NOP-only kick reuse capacity without stale cmds.
        scratch.clear_and_trim();
        assert!(!scratch.decoded.matches(cons_start, prod));
        assert!(scratch.decoded.cmds.is_empty());
        assert_eq!(scratch.decoded.cmds.capacity(), cap_after_first);

        let cons2 = prod;
        scratch.decoded.begin(cons2, cons2);
        scratch.decoded.finish(cons2);
        assert!(scratch.decoded.matches(cons2, cons2));
        assert!(scratch.decoded.cmds.is_empty());

        let mut prod2 = cons2;
        push_nop(&mut ring, &mut prod2);
        let mut cons_nop = cons2;
        scratch.decoded.begin(cons2, prod2);
        while let Ok(Some(is_nop)) = ring::read_next_into(
            view, RING_MASK, &mut cons_nop, prod2, &mut pkt_buf, &ring::RenderLimits::KUNIT, None,
            &mut scratch.cmd,
        ) {
            if !is_nop {
                scratch.decoded.push(&scratch.cmd);
            }
        }
        scratch.decoded.finish(cons_nop);
        assert!(scratch.decoded.matches(cons2, prod2));
        assert!(scratch.decoded.cmds.is_empty());

        // Oversized kick (> KICK_BATCH commands) invalidates cache and never exceeds KICK_BATCH.
        let cons3 = prod2;
        let mut prod3 = cons3;
        for i in 0..=KICK_BATCH {
            push_compute(&mut ring, &mut prod3, 0x20_0000_0000 + (i as u64) * 0x1000);
        }
        let mut cons_big = cons3;
        scratch.decoded.begin(cons3, prod3);
        let mut seen = 0usize;
        while let Ok(Some(is_nop)) = ring::read_next_into(
            view, RING_MASK, &mut cons_big, prod3, &mut pkt_buf, &ring::RenderLimits::KUNIT, None,
            &mut scratch.cmd,
        ) {
            if !is_nop {
                seen += 1;
                scratch.decoded.push(&scratch.cmd);
            }
        }
        scratch.decoded.finish(cons_big);
        assert_eq!(seen, KICK_BATCH + 1);
        assert!(!scratch.decoded.matches(cons3, prod3));
        assert!(scratch.decoded.cmds.is_empty());
        assert!(scratch.decoded.cmds.capacity() <= KICK_BATCH);

        // Incomplete scan (early error before reaching prod) invalidates decoded cache.
        scratch.decoded.begin(cons3, prod3);
        scratch.decoded.push(&scratch.cmd);
        scratch.decoded.finish(cons3.wrapping_add(COMPUTE_PKT_BYTES));
        assert!(!scratch.decoded.matches(cons3, prod3));
        assert!(scratch.decoded.cmds.is_empty());
    }

    #[test]
    fn test_kick_scratch_reset_cleanup_and_capacity_bounds() {
        let Ok(mut scratch) = KickScratch::new_boxed() else {
            panic!("KickScratch::new_boxed failed");
        };
        let pkt = uapi::drm_aurora_pkt_render {
            width_px: 1920,
            height_px: 1080,
            layers: 1,
            samples: 1,
            utile_width_px: 32,
            utile_height_px: 32,
            sample_size_bytes: 16,
            ..Default::default()
        };
        let lay = SksmTargetLayout::new(&pkt, 1);

        // Simulated error path: KickScratchReset clears all entries and retains bounded capacity.
        {
            let guard = KickScratchReset(&mut *scratch);
            guard.0.decoded.begin(0, 64);
            guard.0.decoded.push(&guard.0.cmd);
            guard.0.decoded.finish(64);
            assert!(guard.0.render_targets.push((lay, pkt), GFP_KERNEL).is_ok());
            assert!(guard.0.in_fences.push(shim::fence_stub(), GFP_KERNEL).is_ok());
            assert!(guard.0.in_fences.push(shim::fence_stub(), GFP_KERNEL).is_ok());
        }
        assert!(!scratch.decoded.complete);
        assert!(scratch.decoded.cmds.is_empty());
        assert!(scratch.render_targets.is_empty());
        assert!(scratch.render_targets.capacity() > 0);
        assert!(scratch.render_targets.capacity() <= RENDER_TARGETS_SCRATCH_CAP);
        assert!(scratch.in_fences.is_empty());
        assert!(scratch.in_fences.capacity() > 0);
        assert!(scratch.in_fences.capacity() <= IN_FENCES_SCRATCH_CAP);

        // ScratchVec clears on drop and retains capacity when <= cap, trims when > cap.
        {
            let mut rt = ScratchVec::new(&mut scratch.render_targets, RENDER_TARGETS_SCRATCH_CAP);
            assert!(rt.push((lay, pkt), GFP_KERNEL).is_ok());
            assert_eq!(rt.len(), 1);
        }
        assert!(scratch.render_targets.is_empty());
        assert!(scratch.render_targets.capacity() > 0);

        {
            let mut rt = ScratchVec::new(&mut scratch.render_targets, RENDER_TARGETS_SCRATCH_CAP);
            for _ in 0..=RENDER_TARGETS_SCRATCH_CAP {
                assert!(rt.push((lay, pkt), GFP_KERNEL).is_ok());
            }
        }
        assert!(scratch.render_targets.is_empty());
        assert_eq!(scratch.render_targets.capacity(), 0);

        // Over-cap in_fences and prepared_ts are trimmed to zero capacity on reset/recycle.
        {
            let guard = KickScratchReset(&mut *scratch);
            for _ in 0..=IN_FENCES_SCRATCH_CAP {
                assert!(guard.0.in_fences.push(shim::fence_stub(), GFP_KERNEL).is_ok());
            }
        }
        assert!(scratch.in_fences.is_empty());
        assert_eq!(scratch.in_fences.capacity(), 0);

        let small_ts = KVec::with_capacity(4, GFP_KERNEL).unwrap_or_default();
        scratch.recycle_prepared_ts(small_ts);
        assert!(scratch.prepared_ts.is_empty());
        assert!(scratch.prepared_ts.capacity() >= 4);
        assert!(scratch.prepared_ts.capacity() <= PREPARED_TS_SCRATCH_CAP);

        let huge_ts = KVec::with_capacity(PREPARED_TS_SCRATCH_CAP + 4, GFP_KERNEL)
            .unwrap_or_default();
        scratch.recycle_prepared_ts(huge_ts);
        assert!(scratch.prepared_ts.is_empty());
        assert_eq!(scratch.prepared_ts.capacity(), 0);
    }
}
