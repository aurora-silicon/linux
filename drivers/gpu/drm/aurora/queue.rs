// SPDX-License-Identifier: GPL-2.0-only

//! Per-queue submission runtime with zero cross-queue locking, transactional
//! pre-commit refusal, shared-memory ring ingestion, syncobj wait/signal
//! management, and direct Classic 27.2 / SKSM hardware dispatch.

use core::sync::atomic::{AtomicBool, AtomicU64, Ordering};
use kernel::alloc::kvec::{InsertError, PushError};
use kernel::bindings;
use kernel::device::{Bound, Device};
use kernel::dma_fence::{Fence, FenceChain, RawDmaFence};
use kernel::drm::gem::{BaseObject, IntoGEMObject};
use kernel::drm::syncobj::SyncObj;
use kernel::prelude::*;
use kernel::sync::aref::ARef;
use kernel::sync::{new_mutex, Arc, Mutex};
use kernel::time::{delay::fsleep, Delta, Instant, Monotonic};
use kernel::uapi;

use crate::abi::{put_u32, put_u64};
use crate::admission::Ticket;
use crate::chip::{ChipSpec, DEFAULT_RING_BYTES, MAX_RING_BYTES, MIN_RING_BYTES, PAGE_SIZE};
use crate::cmd::{
    self, ClassicGeometry, ClassicPassRefs, ClassicRenderRefs, ComputeEncodeParams,
    SksmComputeArgs, SksmPolicy, SksmRenderArgs, SKSM_G17P_COMPUTE_BLOCKS, SKSM_G17P_RENDER_BLOCKS,
    SKSM_ITEM_RING_ENTRIES, SKSM_PB_FIRST_SCENE, SKSM_PB_SCENES,
};
use crate::driver::AuroraDrmDevice;
use crate::fence::{
    self, EngineTime, FwSource, FwTimes, Parked, ReplayDecision, SetMember, StampPrep, StampSlot,
    TimestampWrite, TsDropNode,
};
use crate::file::{AuroraFile, FileQuota, QuotaClaim, QuotaKind};
use crate::fw::{
    ClassicClaim, ClassicCompPipe, Firmware, FwObj, KickGateGuard, MeshAdmission, PooledGraph,
    RingRoom, SubmitRing, CL_FW_STAMP_OFF, CL_NOTIFIER_OFF, CL_QINFO_OFF, CL_QSTATE_OFF,
    CL_RING_OFF, CL_R_FS_FW_STAMP_OFF, CL_R_FS_NOTIFIER_OFF, CL_R_FS_QINFO_OFF, CL_R_FS_QSTATE_OFF,
    CL_R_FS_RING_OFF, CL_R_FS_USER_STAMP_OFF, CL_R_TA_FW_STAMP_OFF, CL_R_TA_NOTIFIER_OFF,
    CL_R_TA_QINFO_OFF, CL_R_TA_QSTATE_OFF, CL_R_TA_RING_OFF, CL_R_TA_USER_STAMP_OFF,
    CL_R_THRESHOLD_OFF, CL_R_WORK_SLOT_STRIDE, CL_THRESHOLD_OFF, CL_USER_STAMP_OFF, CL_WORK_SLOTS,
    CL_WORK_SLOT_STRIDE, SKSM_GRAPH_IDLE_SHRINK,
};
use crate::gem::{self, AuroraBo};
use crate::qos::QosOwner;
use crate::resources::{self, M5Policy, PoolGeometry, DEFAULT_POOL_BLOCKS};
use crate::ring::{self, DecodedCmd};
use crate::shim::{self, PinnedPages};
use crate::target::{
    target_arena_end, target_arena_start, tvb, GrownObj, SksmTargetLayout, SksmTargets,
    TpcGeometry, DEFAULT_RECORD_STRIDE,
};
use crate::template;
use crate::vm::{
    ClassicRenderLock, QueueAttach, Vm, WnLease, CLASSIC_RENDER_SLOTS, CLASSIC_TILEMAP_BYTES,
    CLASSIC_TPC_BYTES, M5_CANONICAL_RESV_END,
};

const MAX_IN_SYNCS: usize = 2048;
const MAX_OUT_SYNCS: usize = 2048;
/// Packets a kick decodes and checks before committing any of them; it takes every pending
/// packet, a batch at a time.
const KICK_BATCH: usize = 32;
/// Other queues' kicks a KICK waits for in firmware at most (`FwWaits`), one per firmware QID;
/// an in-fence beyond them is waited for on the host. Stock bounds a submission's firmware
/// waits to 8 too (g16 `fw_waits`, g17 `sync_input` inline leaves).
pub(crate) const FW_WAITS: usize = 8;

/// The completion class of an M5 KickEntry dependency, which holds the kick until the kick it
/// names has completed: the class stock gives a compute kick's explicit waits, and a render's
/// waits on compute, on J714 and J716C (`compute::explicit_dependency`,
/// g17/fw/m5/compute.rs:28-46; g17/queue/render.rs:1035-1039, 1378-1386).
const DEP_COMPLETION: u64 = 1;
/// The class stock gives a render's tiling wait on another queue's fragment kick on J714 and
/// J716C, the tiling encoder's full channel barrier (g17/queue/render.rs:1040-1061).
const DEP_TILING_BARRIER: u64 = 2;

/// Merge `src` into `have`, the firmware waits of a KICK by QID: the later kick of its QID stays
/// (a QID completes its kicks in order). `Some((slot, taken))`, `taken` when `src` is now the
/// slot's, or `None` when `src` needs a slot and none is free.
pub(crate) fn fw_wait_merge(have: &mut [Option<FwSource>], src: FwSource) -> Option<(usize, bool)> {
    if let Some(i) = have
        .iter()
        .position(|h| h.is_some_and(|h| h.qid == src.qid))
    {
        let later = have[i].is_some_and(|h| src.ts > h.ts);
        if later {
            have[i] = Some(src);
        }
        return Some((i, later));
    }
    let i = have.iter().position(Option::is_none)?;
    have[i] = Some(src);
    Some((i, true))
}

/// How the progress watchdog watches an SKSM compute queue's slot: as stock G17's scheduler
/// watchdog does (`Firmware::check_sksm_head`), with the scheduler page of its context, which
/// the ContextKill of an M5 command that timed out names (stock kills only M5 compute queues
/// while their owner keeps them open, g17/queue/compute/exit.rs:162-197).
fn sksm_compute_watch(
    qid: u32,
    is_m5: bool,
    ctx: &Arc<SksmContext>,
) -> crate::fw::ProgressWatch {
    crate::fw::ProgressWatch {
        timeout_ms: 0,
        tiling_stamp_cpu: 0,
        unit: qid,
        sksm: Some(crate::fw::SksmWatch {
            render: false,
            kill_ctx: is_m5.then(|| ctx.clone()),
        }),
    }
}

/// As `sksm_compute_watch`, for a render pair, which stock kills only once its owner closed it
/// (g17/runtime/compute_exit.rs:640-690).
fn sksm_render_watch(graph: &SksmRenderGraph) -> crate::fw::ProgressWatch {
    crate::fw::ProgressWatch {
        timeout_ms: 0,
        tiling_stamp_cpu: if graph.is_m5 {
            graph.ta_support.cpu as usize + SKSM_SUPPORT_STAMP_OFF
        } else {
            0
        },
        unit: graph.fs_qid,
        sksm: Some(crate::fw::SksmWatch {
            render: true,
            kill_ctx: None,
        }),
    }
}

/// The in-fences of one M5 KICK call that are kicks other queues of the VM committed, waited for
/// in firmware. The first kick on each physical compute channel or render pair takes
/// the waits. Its successors inherit them through that channel's parent dependency.
/// A sibling's parent belongs to a different chain.
pub(crate) struct FwWaits {
    srcs: [Option<FwSource>; FW_WAITS],
    fences: [Option<Fence>; FW_WAITS],
    /// One bit per compute channel or render pair, valid only within this reset generation.
    taken: [u8; 2],
    generation: u64,
    /// Whether it holds any wait: a KICK without one, the common case, leaves every method
    /// below at its first test.
    adopted: bool,
    /// Whether any adopted wait was exported while its producer slot had pending host-written
    /// timestamps (`FwSource::has_host_ts`).
    has_host_ts: bool,
}

impl FwWaits {
    pub(crate) fn new() -> Self {
        Self {
            srcs: [None; FW_WAITS],
            fences: [const { None }; FW_WAITS],
            taken: [0; 2],
            generation: 0,
            adopted: false,
            has_host_ts: false,
        }
    }

    pub(crate) fn has_host_ts(&self) -> bool {
        self.has_host_ts
    }

    /// First still-unsignalled `has_host_ts` producer fence held by this set.
    pub(crate) fn first_host_ts_fence(&self) -> Option<Fence> {
        for (src, fence) in self.srcs.iter().zip(self.fences.iter()) {
            if let (Some(s), Some(f)) = (*src, fence.as_ref()) {
                if s.has_host_ts && !shim::fence_is_signaled(f.raw()) {
                    return Some(f.clone());
                }
            }
        }
        None
    }

    /// Wait for `f` in firmware when every fence under it that has not signalled is a kick
    /// another queue of VM `vm` exported (`fence::export_source`) and they fit; otherwise
    /// change nothing and return false, for a host wait. Sources exported with pending
    /// host-written timestamps (`FwSource::has_host_ts`) are adopted only when
    /// `no_query_access` holds for the consumer.
    pub(crate) fn adopt(&mut self, f: &Fence, vm: u32, no_query_access: bool) -> bool {
        let mut leaves: [Option<Fence>; FW_WAITS] = [const { None }; FW_WAITS];
        let Some(n) = shim::fence_leaves(f, &mut leaves) else {
            return false;
        };
        let mut srcs = [None; FW_WAITS];
        for (src, leaf) in srcs.iter_mut().zip(leaves[..n].iter().flatten()) {
            // SAFETY: `leaf` holds a reference.
            match unsafe { fence::fw_source(leaf.raw()) } {
                Some(s) if s.vm == vm && (!s.has_host_ts || no_query_access) => *src = Some(s),
                _ => return false,
            }
        }
        let mut have = self.srcs;
        if srcs[..n]
            .iter()
            .flatten()
            .any(|&s| fw_wait_merge(&mut have, s).is_none())
        {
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

    /// Before a compute (`compute`) or render kick enters the kick gate: drop the waits that
    /// signalled; false if one is of a kick a recovery since (`rgen`) may have killed, which the
    /// host is to wait for (`fw_settle`): the KICK then keeps the rest of itself, these waits
    /// among its inputs (`drain_into`), for the backlog worker, which waits for them as stock's
    /// publication waits for a submission's sources (g17/runtime.rs:4875-4890).
    pub(crate) fn settled(&mut self, compute: bool, channel: usize, rgen: u64) -> bool {
        if !self.adopted {
            return true;
        }
        if self.generation != rgen {
            self.generation = rgen;
            self.taken = [0; 2];
        }
        if self.taken[usize::from(!compute)] & (1 << channel) != 0 {
            if self.has_host_ts {
                let mut any_host_ts = false;
                for (src, f) in self.srcs.iter_mut().zip(self.fences.iter_mut()) {
                    let (Some(s), Some(fence)) = (*src, f.as_ref()) else {
                        continue;
                    };
                    if shim::fence_is_signaled(fence.raw()) {
                        if shim::fence_error(fence.raw()) < 0 {
                            any_host_ts |= s.has_host_ts;
                        } else {
                            *src = None;
                            *f = None;
                        }
                    } else {
                        any_host_ts |= s.has_host_ts;
                    }
                }
                self.has_host_ts = any_host_ts;
            }
            return true;
        }
        let mut settled = true;
        let mut any_host_ts = false;
        for (src, f) in self.srcs.iter_mut().zip(self.fences.iter_mut()) {
            let (Some(s), Some(fence)) = (*src, f.as_ref()) else {
                continue;
            };
            let signalled = shim::fence_is_signaled(fence.raw());
            /* A producer that failed between adopt() and settled() must never be dropped:
             * fall back to host waits so the consumer fails with ECANCELED. */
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
                FwSettle::Firmware => {
                    any_host_ts |= s.has_host_ts;
                }
                FwSettle::Host => {
                    any_host_ts |= s.has_host_ts;
                    settled = false;
                }
            }
        }
        self.has_host_ts = any_host_ts;
        settled
    }

    /// Append the waits validated by `settled` once per physical parent chain.
    pub(crate) fn take(
        &mut self,
        compute: bool,
        channel: usize,
        deps: &mut [(u32, u64, u64)],
    ) -> usize {
        self.take_for_qid(compute, channel, None, deps)
    }

    /// Like `take`, omitting a redundant same-physical-queue compute wait (`own_qid`: same VM,
    /// current generation, and non-errored already verified by `adopt`/`settled`) because the
    /// implicit `parent_ts` on `own_qid` already orders the queue in firmware (stock
    /// `g17/runtime.rs:3771`).
    pub(crate) fn take_for_qid(
        &mut self,
        compute: bool,
        channel: usize,
        own_qid: Option<u32>,
        deps: &mut [(u32, u64, u64)],
    ) -> usize {
        if !self.adopted {
            return 0;
        }
        let taken = &mut self.taken[usize::from(!compute)];
        let bit = 1 << channel;
        if *taken & bit != 0 {
            return 0;
        }
        *taken |= bit;
        let mut n = 0;
        for s in self.srcs.iter().flatten() {
            if compute && own_qid.is_some_and(|q| !s.render && s.qid == q) {
                continue;
            }
            let Some(dep) = deps.get_mut(n) else {
                break;
            };
            let class = if !compute && s.render {
                DEP_TILING_BARRIER
            } else {
                DEP_COMPLETION
            };
            *dep = (s.qid, s.ts, class);
            n += 1;
        }
        n
    }

    /// Whether any firmware wait is still held.
    pub(crate) fn has_pending(&self) -> bool {
        self.adopted && self.srcs.iter().any(Option::is_some)
    }

    /// Number of live foreign firmware waits held, excluding an already-settled same-physical-QID
    /// compute wait (`own_qid`) when supplied.
    pub(crate) fn live_foreign_count(&self, own_qid: Option<u32>) -> usize {
        if !self.adopted {
            return 0;
        }
        self.srcs
            .iter()
            .flatten()
            .filter(|s| own_qid.is_none_or(|q| s.render || s.qid != q))
            .count()
    }

    /// Number of live firmware waits currently held.
    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn live_count(&self) -> usize {
        self.live_foreign_count(None)
    }

    /// First live foreign producer fence carried by these firmware waits, for G17P error propagation.
    pub(crate) fn first_foreign_fence(&self, own_qid: Option<u32>) -> Option<Fence> {
        if !self.adopted {
            return None;
        }
        self.srcs
            .iter()
            .zip(self.fences.iter())
            .find_map(|(src, f)| {
                let s = (*src)?;
                if own_qid.is_none_or(|q| s.render || s.qid != q) {
                    f.clone()
                } else {
                    None
                }
            })
    }

    /// Same-physical-QID compute producer fence carried by these firmware waits, if any, so G17P
    /// retirement and replay still propagate an independent error on that earlier kick.
    pub(crate) fn own_fence(&self, own_qid: u32) -> Option<Fence> {
        if !self.adopted {
            return None;
        }
        self.srcs
            .iter()
            .zip(self.fences.iter())
            .find_map(|(src, f)| {
                let s = (*src)?;
                (!s.render && s.qid == own_qid).then(|| f.clone()).flatten()
            })
    }

    /// Whether no kick of the call took the waits it holds.
    pub(crate) fn untaken(&self) -> bool {
        self.adopted && self.taken == [0; 2] && self.fences.iter().any(Option::is_some)
    }

    /// Keep the first compute kick with live inputs on the primary channel.
    fn primary_pending(&self, rgen: u64) -> bool {
        self.adopted
            && (self.generation != rgen || self.taken[0] & 1 == 0)
            && self.srcs.iter().any(Option::is_some)
    }

    /// Hand the waits to a deferred kick (`Deferred::waits`), which waits for them instead.
    /// Pre-reserves `waits` before taking any fence so `GFP_NOWAIT` `ENOMEM` never drops fences.
    fn drain_into(&mut self, waits: &mut KVec<Fence>) -> Result {
        if !self.adopted {
            return Ok(());
        }
        let count = self.fences.iter().flatten().count();
        waits.reserve(count, GFP_NOWAIT)?;
        for f in self.fences.iter_mut() {
            if let Some(f) = f.take() {
                let _ = waits.push_within_capacity(f);
            }
        }
        self.srcs = [None; FW_WAITS];
        self.taken = [0; 2];
        self.adopted = false;
        self.has_host_ts = false;
        Ok(())
    }
}

/// Maximum distinct foreign host-timestamp writer contexts retained inline per queue so
/// `COMPUTE_CHANNELS_MAX (3) + RENDER_PAIRS_MAX (2) + FOREIGN_TS_MAX (3) == 8 == AURORA_OUT_CHILDREN`
/// and `ForeignTsWriters` never allocates under `Queue::inner`.
pub(crate) const FOREIGN_TS_MAX: usize = 3;

/// Foreign producer fences adopted in firmware with `FwSource::has_host_ts` on this queue.
///
/// Retaining them lets a later query-accessing compute on this queue wait on the host before
/// reading query memory written by the foreign producer's `write_hardirq()`, and including
/// still-unsignalled foreign writers in this queue's visible output fences (`OutFence`) guarantees
/// that neither a third queue nor a CPU waiter can observe this queue's completion before every
/// adopted foreign producer's host timestamps have been written (even if this queue's slot retires
/// ahead of the producer's slot in the IRQ slot walk).
pub(crate) struct ForeignTsWriters {
    fences: [Option<Fence>; FOREIGN_TS_MAX],
}

impl ForeignTsWriters {
    pub(crate) const fn new() -> Self {
        Self {
            fences: [const { None }; FOREIGN_TS_MAX],
        }
    }

    fn prune(&mut self) {
        for slot in self.fences.iter_mut() {
            if slot
                .as_ref()
                .is_some_and(|f| shim::fence_is_signaled(f.raw()))
            {
                *slot = None;
            }
        }
    }

    /// Whether every still-unsignalled `has_host_ts` leaf fence in `fw_waits` fits into the
    /// fixed inline capacity (pruning signalled writers first). Never allocates.
    pub(crate) fn can_record(&mut self, fw_waits: &FwWaits) -> bool {
        self.prune();
        if !fw_waits.has_host_ts() {
            return true;
        }
        let mut ctxs = [0u64; FOREIGN_TS_MAX];
        let mut n = 0usize;
        for f in self.fences.iter().flatten() {
            let (ctx, _) = shim::fence_context_seqno(f.raw());
            ctxs[n] = ctx;
            n += 1;
        }
        for (src, fence) in fw_waits.srcs.iter().zip(fw_waits.fences.iter()) {
            let (Some(s), Some(f)) = (*src, fence.as_ref()) else {
                continue;
            };
            if !s.has_host_ts || shim::fence_is_signaled(f.raw()) {
                continue;
            }
            let (ctx, _) = shim::fence_context_seqno(f.raw());
            if ctxs[..n].contains(&ctx) {
                continue;
            }
            if n >= FOREIGN_TS_MAX {
                return false;
            }
            ctxs[n] = ctx;
            n += 1;
        }
        true
    }

    fn insert(&mut self, f: &Fence) {
        if shim::fence_is_signaled(f.raw()) {
            return;
        }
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
        if let Some(idx) = empty {
            self.fences[idx] = Some(f.clone());
        }
    }

    /// Record every still-unsignalled `has_host_ts` leaf fence held by `fw_waits` into the
    /// inline array (capacity checked beforehand via [`Self::can_record`]).
    pub(crate) fn record(&mut self, fw_waits: &FwWaits) {
        if !fw_waits.has_host_ts() {
            return;
        }
        self.prune();
        for (src, fence) in fw_waits.srcs.iter().zip(fw_waits.fences.iter()) {
            if let (Some(s), Some(f)) = (*src, fence.as_ref()) {
                if s.has_host_ts {
                    self.insert(f);
                }
            }
        }
    }

    /// First still-pending foreign timestamp writer fence (pruning signalled ones lazily).
    pub(crate) fn first_pending(&mut self) -> Option<Fence> {
        self.prune();
        self.fences.iter().flatten().next().cloned()
    }

    /// Snapshot every still-pending foreign timestamp writer fence (pruning signalled ones first)
    /// so queue output fences cannot signal before adopted foreign host timestamps are written.
    pub(crate) fn snapshot_pending(&mut self) -> [Option<Fence>; FOREIGN_TS_MAX] {
        self.prune();
        core::array::from_fn(|i| self.fences[i].clone())
    }

    /// Whether any foreign timestamp writer fence is still pending (pruning signalled ones lazily).
    #[cfg(CONFIG_KUNIT)]
    pub(crate) fn has_pending(&mut self) -> bool {
        self.prune();
        self.fences.iter().any(Option::is_some)
    }
}

/// Whether a deferred kick's remaining commands allow adopting `has_host_ts` cross-queue firmware
/// waits on the backlog worker: requires the originating KICK to have carried
/// `DRM_AURORA_KICK_NO_QUERY_ACCESS` and every remaining compute command to carry
/// `DRM_AURORA_COMPUTE_NO_QUERY_ACCESS`.
pub(crate) fn deferred_no_query_access(kick_no_query_access: bool, cmds: &[DecodedCmd]) -> bool {
    kick_no_query_access
        && cmds.iter().all(|c| {
            u32::from(c.pkt_type) != uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE
                || (c.compute.compute_flags
                    & uapi::drm_aurora_compute_flags_DRM_AURORA_COMPUTE_NO_QUERY_ACCESS)
                    != 0
        })
}

/// Whether every leaf of `f` that firmware cannot take yet is a kick another queue of VM `vm` keeps
/// in its backlog, not published yet (`shim::out_published`): `f` is then a firmware wait once
/// those are, whose published fences go to `out`, as stock's publication waits for its sources'
/// ready fences, holding nothing, then waits for them in firmware ("the existing scheduler
/// fence(s) become ready after actual publication, not GPU completion", `ready_fences`,
/// `publication_waits`, g17/runtime/backend.rs:395-410). False, `out` as it was, for a host wait.
pub(crate) fn publication_waits(
    f: &Fence,
    vm: u32,
    no_query_access: bool,
    out: &mut KVec<Fence>,
) -> Result<bool> {
    let mut leaves: [Option<Fence>; FW_WAITS] = [const { None }; FW_WAITS];
    let Some(n) = shim::fence_leaves(f, &mut leaves) else {
        return Ok(false);
    };
    let mut published: [Option<Fence>; FW_WAITS] = [const { None }; FW_WAITS];
    for (p, leaf) in published.iter_mut().zip(leaves[..n].iter().flatten()) {
        // SAFETY: `leaf` holds a reference.
        if unsafe { fence::fw_source(leaf.raw()) }
            .is_some_and(|s| s.vm == vm && (!s.has_host_ts || no_query_access))
        {
            continue;
        }
        match shim::out_published(leaf, vm) {
            Some(r) => *p = Some(r),
            None => return Ok(false),
        }
    }
    if published.iter().all(Option::is_none) {
        return Ok(false);
    }
    let count = published.iter().flatten().count();
    out.reserve(count, GFP_NOWAIT)?;
    for p in published.into_iter().flatten() {
        let _ = out.push_within_capacity(p);
    }
    Ok(true)
}

/// Before a kept kick's next command publishes, on the worker: what becomes of `inputs`, its
/// in-fences of other queues of VM `vm` that firmware is to wait for (`Deferred::inputs`). Those
/// that signalled go, an error noted in `failed`. One whose producer another queue still keeps
/// puts its published fences among `waits` (`publication_waits`) and stays. Once none does,
/// each is taken as a firmware wait (`fw_waits`, by the kick's first compute and render
/// command, `carries`), the inputs staying until the kick has published; an input firmware
/// cannot take, or whose kick a recovery since (`rgen`) may have killed, or a kick with no
/// command left to carry it, becomes a host wait among `waits`.
#[cfg(CONFIG_KUNIT = "y")]
#[allow(clippy::too_many_arguments)]
pub(crate) fn settle_inputs(
    inputs: &mut KVec<Fence>,
    waits: &mut KVec<Fence>,
    failed: &mut bool,
    carries: bool,
    no_query_access: bool,
    fw_waits: &mut FwWaits,
    vm: u32,
    rgen: u64,
) -> Result {
    settle_inputs_max(
        inputs,
        waits,
        failed,
        if carries { FW_WAITS } else { 0 },
        None,
        no_query_access,
        fw_waits,
        vm,
        rgen,
    )
}

/// Like `settle_inputs`, bounding the number of live foreign firmware waits a command may carry
/// (`max_waits`: `FW_WAITS` on M5, `1` on G17P compute without a local render producer, `0`
/// otherwise; `own_qid` excludes an already-settled same-physical-queue compute wait on G17P).
/// An aggregate input that unwraps to more than `max_waits` live foreign producers after
/// `publication_waits` falls back directly to host `waits` without requeuing.
#[allow(clippy::too_many_arguments)]
pub(crate) fn settle_inputs_max(
    inputs: &mut KVec<Fence>,
    waits: &mut KVec<Fence>,
    failed: &mut bool,
    max_waits: usize,
    own_qid: Option<u32>,
    no_query_access: bool,
    fw_waits: &mut FwWaits,
    vm: u32,
    rgen: u64,
) -> Result {
    inputs.retain(|f| {
        let signalled = shim::fence_is_signaled(f.raw());
        *failed |= signalled && shim::fence_error(f.raw()) < 0;
        !signalled
    });
    if inputs.is_empty() {
        return Ok(());
    }
    if max_waits > 0 {
        let before = waits.len();
        for f in inputs.iter() {
            publication_waits(f, vm, no_query_access, waits)?;
        }
        if waits.len() > before {
            return Ok(());
        }
        let mut taken = true;
        for f in inputs.iter() {
            taken &= fw_waits.adopt(f, vm, no_query_access);
        }
        if taken
            && fw_waits.settled(true, 0, rgen)
            && fw_waits.live_foreign_count(own_qid) <= max_waits
        {
            return Ok(());
        }
        let mut back = KVec::new();
        fw_waits.drain_into(&mut back)?;
    }
    /* Pre-reserve before draining `inputs` so `GFP_NOWAIT` `ENOMEM` never drops unsignaled
     * input fences. */
    waits.reserve(inputs.len(), GFP_NOWAIT)?;
    for f in inputs.drain_all() {
        let _ = waits.push_within_capacity(f);
    }
    Ok(())
}

/// G17P: `StampEntry` tracks one firmware-waited producer fence for restart/fault error
/// propagation (`ENODATA`/`EIO` -> `ECANCELED`). A single foreign compute wait with no local
/// render producer stays on the firmware fast path; multiple foreign waits or a mixed local
/// render + foreign wait defer to host waits before publication so no producer error is lost.
pub(crate) const fn g17p_fw_wait_representable(
    live_foreign: usize,
    has_local_render_producer: bool,
) -> bool {
    live_foreign == 0 || (live_foreign == 1 && !has_local_render_producer)
}

/// Whether a command needs something allocated first that a KICK leaves to the backlog worker
/// (`ready`: it is there already): the command, and the rest of the KICK, are kept for the
/// worker, which allocates and publishes, as stock allocates at publication, off its submit.
pub(crate) const fn prepare_on_worker(ready: bool, from_kick: bool) -> bool {
    !ready && from_kick
}

/// G17P: whether a render on a pair registered at `registered` (none yet) waits for firmware
/// to change the cores' power first: the pair's first render at its class `prio` registers it
/// under a core power hold (`Firmware::hold_render_power`), and a release that did not retire is
/// given back again before the next render (`Firmware::retry_render_power_release`). Both post to
/// firmware and wait for it, so a KICK leaves such a render to the backlog worker, as stock takes
/// and gives back the power at publication (g17/runtime/render.rs:938-950, 1004-1040).
pub(crate) fn g17p_render_power_waits(
    registered: Option<u8>,
    prio: u8,
    release_pending: bool,
) -> bool {
    registered != Some(prio) || release_pending
}

/// The first of `fences` that has not signalled: what a command waits behind (`kick_core`'s
/// timestamp barrier).
pub(crate) fn first_unsignalled(fences: &[Option<Fence>]) -> Option<Fence> {
    fences
        .iter()
        .flatten()
        .find(|f| !shim::fence_is_signaled(f.raw()))
        .cloned()
}

/// What becomes of a wait firmware was to take for another queue's kick of reset generation
/// `src_gen` (`FwWaits::settled`), in reset generation `rgen`: signalled, it is dropped; of the
/// same generation, firmware still waits for it; else a recovery may have killed that kick, and
/// the host waits for its fence instead, off the KICK.
#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(crate) enum FwSettle {
    Drop,
    Firmware,
    Host,
}

pub(crate) const fn fw_settle(signalled: bool, src_gen: u64, rgen: u64) -> FwSettle {
    if signalled {
        FwSettle::Drop
    } else if src_gen == rgen {
        FwSettle::Firmware
    } else {
        FwSettle::Host
    }
}

/// Compute commands of one queue in flight before KICK waits for the oldest: stock's
/// `COMPUTE_DEPTH` (hw/t8140.rs:448-450), on M5 and G17P alike. Each holds a descriptor and a
/// record slot until it retires.
const SKSM_COMP_WINDOW: usize = 64;
const SKSM_COMP_DESC_SLOTS: usize = SKSM_COMP_WINDOW;
const SKSM_COMP_REC_SLOTS: usize = 64;
const SKSM_COMP_DESC_STRIDE: usize = 0x4000;
const SKSM_COMP_REC_STRIDE: usize = 0x2000;
/// Offset in a compute record slot of its G17P predecessor.
pub(crate) const SKSM_COMP_PRED_OFF: usize = 0x400;
/// Offset in a compute record slot of its M5 notification or G17P announcement.
pub(crate) const SKSM_COMP_ANN_OFF: usize = 0x800;
/// Bytes of a QueueConfig record.
pub(crate) const SKSM_QUEUE_CONFIG_BYTES: usize = 0xc0;
/// M5: stride of the record slots' QueueConfigs in the configuration object firmware reads
/// through a cached mapping (`SksmComputeGraph::cfg_records`), 4 KiB per slot.
pub(crate) const SKSM_COMP_CFG_STRIDE: usize = 0x1000;
/// M5: size of `SksmComputeGraph::cfg_records`, whole pages.
pub(crate) const SKSM_COMP_CFG_BYTES: usize = SKSM_COMP_REC_SLOTS * SKSM_COMP_CFG_STRIDE;
const _: () = assert!(
    SKSM_QUEUE_CONFIG_BYTES <= SKSM_COMP_CFG_STRIDE
        && SKSM_QUEUE_CONFIG_BYTES <= SKSM_COMP_PRED_OFF
        && SKSM_COMP_CFG_BYTES % crate::chip::PAGE_SIZE == 0
);

/// Where a compute record slot's per-kick QueueConfig is (`SksmComputeGraph::cfg_record`).
#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(crate) enum CompCfgAt {
    /// M5: at this offset in the firmware-cached `cfg_records`.
    Cached(usize),
    /// G17P: at this offset, the start of the slot, in the uncached `records`.
    Records(usize),
}

/// Where record slot `rslot`'s per-kick QueueConfig is. Firmware alone reads it, and the host
/// rewrites it only once firmware's item ring consumed the last publication naming the slot
/// (`SksmComputeGraph::slot_consumed`): on M5 firmware reads it through a cached mapping, as
/// stock's (`cached_records`, g17/queue/compute.rs:363-370, `record_ref` 3186-3212). The slot's
/// notification and every word firmware writes (G17P ticks; M5 ticks are in `m5_ticks`) stay in
/// the uncached `records`.
pub(crate) const fn sksm_comp_cfg_at(is_m5: bool, rslot: usize) -> CompCfgAt {
    if is_m5 {
        CompCfgAt::Cached(rslot * SKSM_COMP_CFG_STRIDE)
    } else {
        CompCfgAt::Records(rslot * SKSM_COMP_REC_STRIDE)
    }
}

/// Compute channels one queue holds at most: the most firmware compute queues a board spreads a
/// queue over (stock `COMPUTE_CHANNELS_MAX`, g17/pairs.rs:31-37).
const COMPUTE_CHANNELS_MAX: usize = 3;
/// Render pairs one queue holds at most (stock `RENDER_PAIRS_MAX`, hw/t8140.rs:445).
const RENDER_PAIRS_MAX: usize = 2;
/// The fences a kick's out-syncs cover: the newest command of each compute channel and of each
/// render pair, plus any still-pending adopted foreign host-timestamp writers
/// (`AURORA_OUT_CHILDREN` in shim.c).
const OUT_LEAVES: usize = COMPUTE_CHANNELS_MAX + RENDER_PAIRS_MAX + FOREIGN_TS_MAX;
const _: () = assert!(OUT_LEAVES == 8);
/// Compute kicks of a queue in flight on its channels before a new kick may run beside them on
/// another channel (stock `SIBLING_MIN_IN_FLIGHT`, g17/pairs.rs:115-125).
const SIBLING_MIN_IN_FLIGHT: usize = 2;
/// How long a queue keeps to its bound compute channels after a headroom miss (stock
/// `SIBLING_HEADROOM_BACKOFF_NS`, g17/pairs.rs:127-129).
const SIBLING_HEADROOM_BACKOFF_NS: u64 = 10_000_000;

/// M5 sibling channels share firmware command identities. Descriptor and
/// record slots still advance independently on each channel.
pub(crate) fn compute_kick_count(is_m5: bool, shared: u64, local: u64) -> u32 {
    (if is_m5 { shared } else { local }) as u32
}

/// Visibility controls export to other queues. Independent commands of
/// this owner can use siblings without exporting a completion source.
/// Only the submitting task can claim a new QID. By publication time the
/// worker has already bound what it could in prebuild, so pick among the
/// bound channels without reporting a headroom miss.
pub(crate) fn pick_compute_channel(
    cmd: &DecodedCmd,
    primary_pending: bool,
    sustained: bool,
    chans: &[(usize, u64)],
    from_kick: bool,
    can_add: bool,
) -> Option<usize> {
    let cost = cmd.compute.compute_flags & ring::COST_MASK;
    let fans_out = cmd.compute.prior_compute == 0
        && !primary_pending
        && compute_spread(cost, sustained);
    compute_channel(fans_out, chans, from_kick && can_add)
}

/// A cost estimate can replace the history test, never a dependency,
/// visibility, queue depth or capacity check.
pub(crate) fn compute_spread(cost: u32, sustained: bool) -> bool {
    match cost {
        ring::COST_LIGHT => false,
        ring::COST_HEAVY => true,
        _ => sustained,
    }
}

/// The compute channel of a queue a kick runs on, as stock picks it (`compute_direct`,
/// g17/runtime.rs:4040-4090), from each channel's commands in flight and the order it last took
/// a kick in (`chans`, the primary first). A kick stays on the primary unless it fans out
/// (`fans_out`: no barrier on the queue's earlier compute, no waits on other queues, and a primary
/// running sustained heavy work) and the primary is busy, and while fewer than
/// `SIBLING_MIN_IN_FLIGHT` kicks are in flight. Then it takes the least loaded channel, the one
/// that took a kick longest ago first, or a new sibling (`None`) when every channel is busy and one
/// may be added (`can_add`, `wants_compute_sibling`, :508-543).
pub(crate) fn compute_channel(
    fans_out: bool,
    chans: &[(usize, u64)],
    can_add: bool,
) -> Option<usize> {
    if !fans_out || chans.first().is_none_or(|c| c.0 == 0) {
        return Some(0);
    }
    if chans.iter().map(|c| c.0).sum::<usize>() < SIBLING_MIN_IN_FLIGHT {
        return Some(0);
    }
    if can_add && chans.iter().all(|c| c.0 > 0) {
        return None;
    }
    chans
        .iter()
        .enumerate()
        .min_by_key(|&(i, c)| (c.0, c.1, i))
        .map(|(i, _)| i)
}

/// Whether a compute or render command that a KICK (`from_kick`, not the backlog worker) brings
/// is kept for the backlog worker because its SKSM queue has no graph for that engine yet.
/// Building one is publication work: for compute on G17P a 23 MiB USC pool with its tables, a
/// dozen firmware objects, their mappings and a firmware TLBI, about 5 ms; for render the
/// pair's pool, records and firmware objects. Stock builds a queue's compute state and render
/// pair on its publication worker (`compute_packet` -> `ensure_compute` -> `build_compute`,
/// g17/runtime.rs:4838-4896, 2214-2240; `render_packet` -> `ensure_render` ->
/// `build_render_pair`, g17/runtime/backend.rs:767, g17/runtime/render/submit.rs:611,
/// prepare.rs:921-922), and its submit ioctl never publishes: inline drains stop before
/// `publish` (g17/job.rs:1060-1077, g17/rt_events.c:174-200). Classic has no per-queue graph.
#[cfg(CONFIG_KUNIT)]
pub(crate) const fn sksm_graph_from_worker(
    classic: bool,
    has_graph: bool,
    from_kick: bool,
) -> bool {
    !classic && !has_graph && from_kick
}

/// Whether a KICK that keeps a render command for the backlog worker takes its SKSM queue's
/// render-graph claim (`QuotaKind::SksmRenderGraph`) first: when the queue holds neither the
/// graph nor the claim. The claim counts against the calling process (`FileQuota::claim` keys on
/// the current task), so the KICK takes it, and a refusal fails it, as stock's SUBMIT claims a
/// context's render pool before any command is queued, even one without a pool yet
/// (`provision_render_pool`, g17/runtime/render/prepare.rs:209-224; g17/queue/mod.rs:829-835).
/// The worker then builds the graph under it.
#[cfg(CONFIG_KUNIT)]
pub(crate) const fn sksm_render_claim_at_kick(
    classic: bool,
    has_graph: bool,
    has_claim: bool,
) -> bool {
    !classic && !has_graph && !has_claim
}

/// The cluster an owner's render pair `pair` names in its parameter buffer state on an M5 board of
/// `clusters` clusters: the pair's index modulo the clusters, as stock sets it when it builds the
/// pair (`cluster_affinity`, g17/pairs.rs:48-50; g17/runtime/render/prepare.rs:270-275).
pub(crate) fn render_cluster_affinity(pair: usize, clusters: u32) -> u32 {
    (pair as u32) % clusters.max(1)
}

/// Renders of one render pair in flight before KICK waits for the oldest: `sksm_render_slots` on a
/// queue of one pair, and stock's `RENDER_DEPTH`, 32, on each pair of a queue that may hold two
/// (`render_depth_for`, g17/pairs.rs:52-67; hw/t8140.rs:445-447).
pub(crate) const fn render_depth(is_m5: bool, pairs: usize) -> usize {
    if pairs > 1 {
        32
    } else {
        sksm_render_slots(is_m5)
    }
}

/// The render to wait through on the other pair, by ring sequence. Zero
/// means no barrier and None means the previous render. Take the union of
/// the two stages: the smaller nonzero distance names the later producer.
pub(crate) fn cross_pair_prior(cmd: &DecodedCmd, exact: bool) -> Option<u64> {
    let r = &cmd.render;
    let back = match (r.ta_prior_render, r.frag_prior_render) {
        (0, 0) => return Some(0),
        (a, 0) | (0, a) => a,
        (a, b) => a.min(b),
    };
    (exact && back > 1 && back < cmd.rseq).then(|| cmd.rseq - back)
}

/// Same-pair M5 render ordering decision for a render on `rend_pair`.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) struct M5SamePairOrder {
    /// Optional class-2 wait on `sr.fs_qid` for TA(B): `None` when TA(B) has no
    /// same-pair render dependency, or `Some(ts)` (`prev_ts` or an older kick from `RenderLog`).
    pub(crate) ta_wait_ts: Option<u64>,
    /// Whether `hazards[rend_pair]` is ordered via the 3D self-parent instead of `ta_deps`.
    pub(crate) skip_same_pair_hazard_ta: bool,
    /// 3D self-parent dependency class (`1` = full completion, `3` = pipelined).
    pub(crate) fs_parent_class: u64,
    /// 3D control register `0x0a741` value (`0` paired with class `1`, `3` paired with class `3`).
    pub(crate) fs_aux_control: u64,
}

/// Look up an exact same-pair prior render (`prior > 1`) in `RenderLog`.
/// A count at or past the start of the queue (`prior >= rseq`) returns `Through::Newest`
/// so the caller keeps the full wait on `prev_ts`.
pub(crate) fn same_pair_log_through(
    log: &RenderLog,
    rseq: u64,
    prior: u64,
    pair: usize,
) -> Through {
    if prior > 1 && prior < rseq {
        log.through(rseq - prior, pair)
    } else {
        Through::Newest
    }
}

/// Resolve M5 same-pair TA wait and 3D self-parent class/`0x0a741` pairing.
///
/// Honors `ta_prior_render` on `rend_pair` (`0` = no same-pair TA wait, `1` = `prev_ts`,
/// `> 1` = older kick from `RenderLog::through`), allowing TA(B) to overlap 3D(A) on the
/// same pair whenever TA(B) does not depend on `prev_ts`. Whenever 3D(B) depends on `prev_ts`
/// or an unretired render on `rend_pair` (via `frag_prior_render` or an overlapping attachment
/// footprint), pairs 3D self-parent class `1` with `0x0a741 = 0` so 3D(B) starts strictly after
/// 3D(A) completes; independent renders keep pipelined class `3` + `0x0a741 = 3`.
#[allow(clippy::too_many_arguments)]
pub(crate) fn m5_same_pair_order(
    ordinal: u64,
    prev_ts: u64,
    prev_in_flight: bool,
    ta_prior_render: u64,
    frag_prior_render: u64,
    same_pair_hazard: bool,
    ta_log_through: Through,
    frag_log_through: Through,
) -> M5SamePairOrder {
    if ordinal == 0 || prev_ts == 0 {
        return M5SamePairOrder {
            ta_wait_ts: None,
            skip_same_pair_hazard_ta: false,
            fs_parent_class: 3,
            fs_aux_control: 3,
        };
    }

    let ta_wait_ts = match ta_prior_render {
        0 => None,
        1 => Some(prev_ts),
        _ => match ta_log_through {
            Through::Nothing => None,
            Through::At(m) => Some(prev_ts.min(m.kick)),
            Through::Newest => Some(prev_ts),
        },
    };

    let frag_dep = same_pair_hazard
        || ta_wait_ts == Some(prev_ts)
        || match frag_prior_render {
            0 => false,
            1 => true,
            _ => match frag_log_through {
                Through::Nothing => false,
                Through::Newest => true,
                Through::At(m) => m.kick >= prev_ts || prev_in_flight,
            },
        };

    let (fs_parent_class, fs_aux_control) = if frag_dep { (1, 0) } else { (3, 3) };
    M5SamePairOrder {
        ta_wait_ts,
        skip_same_pair_hazard_ta: true,
        fs_parent_class,
        fs_aux_control,
    }
}

fn uncovered(ord: u64, after: u64) -> bool {
    ord == 0 || ord > after
}

/// Whether render `cmd` has a barrier on every earlier render of its queue, which covers any
/// overlap with them (stock `Order::contains` of its prefix, g17/hazard.rs:185).
fn render_covered(cmd: &ring::DecodedCmd) -> bool {
    cmd.render.ta_prior_render != 0 || cmd.render.frag_prior_render != 0
}

/// The newest earlier render sequence `cmd` depends on (0 for none).
fn render_prefix_target(cmd: &DecodedCmd) -> u64 {
    let r = &cmd.render;
    let back = match (r.ta_prior_render, r.frag_prior_render) {
        (0, 0) => return 0,
        (a, 0) | (0, a) => a,
        (a, b) => a.min(b),
    };
    cmd.rseq.saturating_sub(back)
}

/// Whether two renders `cmds[i]` and `cmds[j]` (`i < j`) in one admitted batch have no
/// inter-member dependency (direct or compute-mediated) and disjoint attachments.
fn renders_independent(cmds: &[DecodedCmd], i: usize, j: usize) -> bool {
    let (a, b) = (&cmds[i], &cmds[j]);
    if render_prefix_target(b) >= a.rseq {
        return false;
    }
    let fa = Footprint::of(a);
    let fb = Footprint::of(b);
    if render_covered(b) {
        match (fa.as_ref(), fb.as_ref()) {
            (Some(fa), Some(fb)) if !fa.overlaps(fb) => {}
            _ => return false,
        }
    } else if let (Some(fa), Some(fb)) = (fa.as_ref(), fb.as_ref()) {
        if fa.overlaps(fb) {
            return false;
        }
    }
    let (ta_c, frag_c) = ring::render_compute_targets(b);
    if let Some(comp_t) = ta_c.max(frag_c) {
        let compute_dep = cmds[i + 1..j].iter().any(|c| {
            c.cseq <= comp_t && ring::render_target(c).is_some_and(|t| t >= a.rseq)
        });
        if compute_dep {
            return false;
        }
    }
    true
}

/// Whether render `cmds[ci]` belongs to an independent multi-render burst in `cmds` (sharing a
/// common prior render or carrying no inter-member dependency, with disjoint attachments),
/// eligible to spread across an already-bound sibling render pair even when `sustained()` is
/// false.
pub(crate) fn independent_render_burst(cmds: &[DecodedCmd], ci: usize) -> bool {
    let render_ty = uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER as u16;
    if cmds.get(ci).is_none_or(|c| c.pkt_type != render_ty) {
        return false;
    }
    for (other, c) in cmds.iter().enumerate() {
        if other == ci || c.pkt_type != render_ty {
            continue;
        }
        let (i, j) = if other < ci { (other, ci) } else { (ci, other) };
        if renders_independent(cmds, i, j) {
            return true;
        }
    }
    false
}

/// A fragment-only compute wait can indirectly order a render on a
/// sibling pair only while that pair has work in flight (g17/queue/render.rs).
fn promote_frag_compute_to_ta(is_m5: bool, pairs: usize, other_busy: bool) -> bool {
    is_m5 && pairs > 1 && other_busy
}

/// Renders a busy pair of a queue running sustained heavy renders holds before its next render goes
/// to the queue's idle pair (stock `SIBLING_BACKLOG`, g17/pairs.rs:180-183).
const RENDER_SIBLING_BACKLOG: usize = 1;

/// The render pair of a queue a render runs on, as stock picks one for an owner (`acquire_for`,
/// g17/queue/admission.rs:357-470). `pairs` holds, for each pair of the queue (its own first), its
/// renders in flight, the order it last took a render in (0: never) and whether it runs sustained
/// heavy renders; a second pair claimed but not bound yet is idle with order 0.
/// - With `spread` (an independent render burst on an already-bound sibling pair, and no
///   overlapping `join`), pick the least loaded pair (oldest order on ties) so independent
///   bursts run in parallel across both pairs even when `sustained()` was cleared by short renders.
/// - With two pairs, a busy pair below `depth` takes the render: the most loaded, or, once a pair
///   runs sustained heavy renders, the least loaded while it holds at most
///   `RENDER_SIBLING_BACKLOG`.
/// - Otherwise the idle pair that took a render last, the queue's own on a tie.
/// - Otherwise the least loaded pair, which the render waits on.
///
/// A render that overlaps renders in flight (`join`, `render_join`) goes to that pair while it is
/// below `depth`, else to the least loaded other pair below it, which then waits for the overlap
/// in firmware (`pick_for`, `Plan::Join`, :1016-1039), else to that pair still.
pub(crate) fn render_pair(
    pairs: &[(usize, u64, bool)],
    depth: usize,
    join: Option<usize>,
    spread: bool,
) -> usize {
    if let Some(p) = join.filter(|&p| p < pairs.len()) {
        if pairs[p].0 < depth {
            return p;
        }
        return pairs
            .iter()
            .enumerate()
            .filter(|&(i, q)| i != p && q.0 < depth)
            .min_by_key(|&(i, q)| (q.0, u64::MAX - q.1, i))
            .map_or(p, |(i, _)| i);
    }
    if spread && pairs.len() > 1 {
        return pairs
            .iter()
            .enumerate()
            .min_by_key(|&(i, p)| (p.0, p.1, i))
            .map_or(0, |(i, _)| i);
    }
    let busy = || {
        pairs
            .iter()
            .enumerate()
            .filter(|(_, p)| p.0 != 0 && p.0 < depth)
    };
    if pairs.len() > 1 {
        if pairs.iter().any(|p| p.2) {
            if let Some((i, p)) = busy().min_by_key(|&(i, p)| (p.0, u64::MAX - p.1, i)) {
                if p.0 <= RENDER_SIBLING_BACKLOG {
                    return i;
                }
            }
        } else if let Some((i, _)) = busy().max_by_key(|&(i, p)| (p.0, p.1, i)) {
            return i;
        }
    }
    if let Some((i, _)) = pairs
        .iter()
        .enumerate()
        .filter(|(_, p)| p.0 == 0)
        .max_by_key(|&(i, p)| (p.1, usize::MAX - i))
    {
        return i;
    }
    pairs
        .iter()
        .enumerate()
        .min_by_key(|&(i, p)| (p.0, u64::MAX - p.1, i))
        .map_or(0, |(i, _)| i)
}

/// The ranges a render's tile stores may write in its queue's VM.
#[derive(Clone, Copy)]
pub(crate) struct Footprint {
    ranges: ring::Attachments,
    whole: bool,
}

impl Footprint {
    /// The footprint of render `cmd`; `None` without attachments, as stock has none then.
    pub(crate) fn of(cmd: &ring::DecodedCmd) -> Option<Self> {
        (cmd.attachments.count != 0).then_some(Self {
            ranges: cmd.attachments,
            whole: cmd.render.render_flags
                & uapi::drm_aurora_render_flags_DRM_AURORA_RENDER_WHOLE_ATTACHMENTS
                != 0,
        })
    }

    /// Whole coverage does not rule out reuse of the same bytes by a later render.
    pub(crate) fn overlaps(&self, other: &Self) -> bool {
        let mine = &self.ranges.ranges[..self.ranges.count];
        let theirs = &other.ranges.ranges[..other.ranges.count];
        mine.iter()
            .any(|a| theirs.iter().any(|b| a.0 < b.1 && b.0 < a.1))
    }
}

/// An M5 render in flight, which later renders are ordered against by
/// their footprints (stock `InFlight`, g17/queue/admission.rs:42-60): its stamp on its pair's
/// slot, its place among the queue's renders, its queue ordinal (`ring::number_cmd`), its fragment
/// kick and its footprint.
#[derive(Clone, Copy)]
pub(crate) struct LiveRender {
    pub(crate) stamp: u64,
    pub(crate) seq: u64,
    pub(crate) ord: u64,
    pub(crate) fs_kick: (u32, u64),
    pub(crate) footprint: Footprint,
}

/// An API pass split into streams can have no barrier between them. Look back only
/// through unretired stamps, newest first. One class 2 wait covers all older fragments
/// on this pair. Stamps are consecutive and the current render has reserved `stamp`.
fn prior_fragment(
    live: &[Option<LiveRender>],
    footprint: &Footprint,
    retired: u64,
    stamp: u64,
    single_pair: bool,
) -> Option<(u32, u64)> {
    for prev in (retired.saturating_add(1)..stamp).rev().take(live.len()) {
        if let Some(entry) = &live[prev as usize % live.len()] {
            // Without a barrier, two whole passes have no partial tile
            // hazard (stock g17/hazard.rs). Keep looking for older split
            // passes. Multiple pairs retain their existing range ordering.
            if single_pair && footprint.whole && entry.footprint.whole {
                continue;
            }
            if entry.stamp == prev && footprint.overlaps(&entry.footprint) {
                return Some(entry.fs_kick);
            }
        }
    }
    None
}

/// The pair a render of a queue of two goes to by its footprint, as stock plans an owner's
/// renders (`hazard::plan`, g17/hazard.rs:143-208): the pair holding the newest render in flight
/// it overlaps, so the pair's own order covers it (`Plan::Join`), or any pair (`None`). `live` is
/// each pair's renders in flight that the render's barriers do not already cover, as `(pair,
/// place, footprint)`.
pub(crate) fn render_join<'a>(
    footprint: &Footprint,
    live: impl IntoIterator<Item = (usize, u64, &'a Footprint)>,
) -> Option<usize> {
    let mut newest: [Option<u64>; RENDER_PAIRS_MAX] = [None; RENDER_PAIRS_MAX];
    for (pair, seq, other) in live {
        if footprint.overlaps(other) {
            newest[pair] = Some(newest[pair].map_or(seq, |s| s.max(seq)));
        }
    }
    newest
        .iter()
        .enumerate()
        .filter_map(|(pair, seq)| seq.map(|s| (s, pair)))
        .max()
        .map(|(_, pair)| pair)
}

/// Clear all live renders recorded for `pair` in a `pairs`-pair M5 live window
/// (`pairs * render_depth(true, pairs)` entries).
pub(crate) fn clear_live_render_pair(
    live: &mut [Option<LiveRender>],
    pair: usize,
    pairs: usize,
) {
    let per_pair = render_depth(true, pairs);
    if pair < pairs {
        if let Some(slot) = live.get_mut(pair * per_pair..(pair + 1) * per_pair) {
            slot.fill(None);
        }
    }
}

/// Find the newest unretired render in `live` (indexed as `pairs` contiguous
/// `render_depth(true, pairs)` slices) past ordinal `after` overlapping `footprint`.
pub(crate) fn find_live_render_overlap(
    live: &[Option<LiveRender>],
    pairs: usize,
    retired: [u64; RENDER_PAIRS_MAX],
    footprint: &Footprint,
    pair: Option<usize>,
    after: u64,
) -> Option<(usize, (u32, u64), u64)> {
    let per_pair = render_depth(true, pairs);
    let entries = live.iter().enumerate().filter_map(|(i, e)| {
        let p = i / per_pair;
        if p >= pairs || p >= RENDER_PAIRS_MAX {
            return None;
        }
        e.as_ref()
            .filter(|e| {
                pair.is_none_or(|want| want == p)
                    && e.stamp > retired[p]
                    && uncovered(e.ord, after)
            })
            .map(|e| (p, e))
    });
    let join = render_join(
        footprint,
        entries.clone().map(|(p, e)| (p, e.seq, &e.footprint)),
    )?;
    entries
        .filter(|(p, e)| *p == join && footprint.overlaps(&e.footprint))
        .max_by_key(|(_, e)| e.seq)
        .map(|(p, e)| (p, e.fs_kick, e.ord))
}

/// Whether a KICK that keeps compute commands for the backlog worker takes a QID claim for a
/// sibling channel the worker may bind (`build_compute_sibling`): when the chip has more compute
/// channels than the queue has bound (`bound`, the primary included) and the queue holds no such
/// claim yet. The claim counts against the calling process, which the worker is not. Binding a
/// sibling is optional: a refused claim keeps the KICK, whose commands then stay on the bound
/// channels, as a sibling stock cannot bind leaves its owner on them (g17/runtime.rs:2370-2372).
#[cfg(CONFIG_KUNIT)]
pub(crate) const fn sibling_claim_at_kick(
    computes: bool,
    channels: usize,
    bound: usize,
    has_claim: bool,
) -> bool {
    computes && bound < channels && !has_claim
}

/// Whether a KICK that keeps a render for the backlog worker takes its Classic VM's render-pair
/// claim (`Vm::claim_classic_render_at_kick`): when the VM has neither its pair nor such a claim.
/// The worker leases the pair under it (`Vm::ensure_classic_render_ready`).
pub(crate) const fn classic_render_claim_at_kick(has_pair: bool, has_claim: bool) -> bool {
    !has_pair && !has_claim
}

/// What a command does that a sibling not bound yet would run: an M5 compute channel at fan-out
/// (`build_compute_sibling`), or an M5 Max queue's second render pair (`build_render_sibling`).
/// Binding one builds a graph, which stock does on its publication worker, never in its submit
/// ioctl (`try_add_compute_sibling` in `compute_packet`, g17/runtime.rs:4838, 4995;
/// `build_render_pair` of a sibling in `ensure_render`, g17/runtime/render/prepare.rs:921-950).
#[cfg(CONFIG_KUNIT)]
#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(crate) enum SiblingBind {
    /// A KICK (`from_kick`): take the sibling's claim, which counts against the calling process,
    /// and keep the command, and the rest of the KICK, for the backlog worker. A refused claim
    /// binds no sibling: the command runs on what is bound, as a sibling stock cannot bind
    /// leaves its owner (g17/runtime.rs:2370-2372).
    ClaimAndKeep,
    /// The backlog worker, under the claim a KICK took (`has_claim`): bind the sibling.
    Bind,
    /// The backlog worker without one, which never claims for a process: bind no sibling.
    NoSibling,
}

#[cfg(CONFIG_KUNIT)]
pub(crate) const fn sibling_bind(from_kick: bool, has_claim: bool) -> SiblingBind {
    if from_kick {
        SiblingBind::ClaimAndKeep
    } else if has_claim {
        SiblingBind::Bind
    } else {
        SiblingBind::NoSibling
    }
}

/// What `build_unlocked` did.
#[derive(Debug, PartialEq, Eq)]
pub(crate) enum Built<T> {
    /// Nothing was wanted.
    Nothing,
    /// Built and put in place.
    Installed,
    /// Built, but not wanted any more once built: the caller gives it back.
    Returned(T),
}

/// Build something the state behind `lock` lacks without holding `lock` while it builds: `want`
/// says, under the lock, what to build (taking what the build consumes, such as a claim);
/// `build` runs unlocked; `install`, under the lock again, puts it in place or hands it back.
/// The backlog worker builds a queue's graphs so, as stock's publication worker builds while
/// its submit ioctl only queues (`compute_packet`, g17/runtime.rs:4838-4896; `ensure_render`,
/// g17/runtime/render/prepare.rs:921-950): a KICK, which takes the queue's lock, never waits
/// for a build.
pub(crate) fn build_unlocked<S, W, T>(
    lock: &Mutex<S>,
    want: impl FnOnce(&mut S) -> Option<W>,
    build: impl FnOnce(W) -> Result<T>,
    install: impl FnOnce(&mut S, T) -> Option<T>,
) -> Result<Built<T>> {
    let Some(w) = want(&mut lock.lock()) else {
        return Ok(Built::Nothing);
    };
    let t = build(w)?;
    Ok(match install(&mut lock.lock(), t) {
        None => Built::Installed,
        Some(t) => Built::Returned(t),
    })
}

/// The mailbox doorbell an M5 command rings once its work is published: the message's
/// `(dm, prio)` (`Firmware::ring_sksm_mailbox_doorbell`), and the engine whose work it wakes, for
/// the log of a refused one. The message names no engine, channel or pair: every compute channel
/// and render pair of a queue rings the same `0x83 << 48 | dm | prio << 2`, so one rung after
/// several commands' work is published wakes firmware for all of them.
#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(crate) struct DoorbellKey {
    pub(crate) compute: bool,
    pub(crate) dm: u32,
    pub(crate) prio: u8,
}

impl DoorbellKey {
    /// Whether `self` and `other` send the same mailbox message: all that is rung.
    pub(crate) const fn same_message(&self, other: &DoorbellKey) -> bool {
        self.dm == other.dm && self.prio == other.prio
    }
}

/// One doorbell held back across a KICK batch's run of commands ringing the same message, as
/// stock's `InlineDoorbell` coalesces a submit's direct publications by message
/// (g17/runtime.rs). A doorbell only
/// wakes firmware: each command's work, its host port advance and its submission history are
/// published, with their barriers, as before; only the mailbox message waits. `H` is held while
/// one is pending, and dropped only after it rang: the kick gate (`Firmware::kick_gate`), so a
/// recovery's drain waits until the doorbell went, as for a doorbell rung inside the kick.
pub(crate) struct DeferredDoorbell<H> {
    pending: Option<(DoorbellKey, H)>,
}

impl<H> DeferredDoorbell<H> {
    pub(crate) const fn new() -> Self {
        Self { pending: None }
    }

    pub(crate) fn is_pending(&self) -> bool {
        self.pending.is_some()
    }

    /// A command's doorbell, `key`, once its work is published. With `hold` it is held back
    /// (the caller defers only onto a busy target, with the next command of the batch already
    /// decoded); without, it rings now. A pending doorbell with another message rings first, so
    /// older work is never woken behind newer work; a pending one with the same message
    /// (`DoorbellKey::same_message`), whatever its engine or target, is the one this rings, or
    /// keeps holding. Nothing is held once an error returns.
    pub(crate) fn publish(
        &mut self,
        key: DoorbellKey,
        hold: Option<H>,
        mut ring: impl FnMut(DoorbellKey) -> Result,
    ) -> Result {
        let matched = self
            .pending
            .as_ref()
            .is_some_and(|(k, _)| k.same_message(&key));
        if !matched {
            self.flush(&mut ring)?;
        }
        match hold {
            Some(hold) => {
                /* The new hold is taken before the old one goes: the gate stays held. */
                self.pending = Some((key, hold));
                Ok(())
            }
            None => {
                let rung = ring(key);
                /* A matching pending doorbell is this one: its hold goes after the ring. */
                drop(self.pending.take());
                rung
            }
        }
    }

    /// Ring the pending doorbell, if any, then drop its hold: before anything that waits, before
    /// a command that rings no doorbell of its own, and on every way out of the batch.
    pub(crate) fn flush(&mut self, mut ring: impl FnMut(DoorbellKey) -> Result) -> Result {
        let Some((key, hold)) = self.pending.take() else {
            return Ok(());
        };
        let rung = ring(key);
        drop(hold);
        rung
    }
}

/// Whether command `ci` of a KICK batch may hold back its doorbell (`DeferredDoorbell`), on M5:
/// - followed in `cmds` by another command, when its target (compute channel or render pair)
///   was already busy before it was pushed, so firmware is running there and its first kick is
///   never delayed. Every M5 command, compute or render, rings the same message for its queue
///   (dm 2, the queue's priority), or flushes the held one first where it rings none or waits:
///   the next one's doorbell rings for it, whatever its engine;
/// - the last command of a kick that published all it read (`ends_run`), busy target or idle:
///   its doorbell rings as soon as the queue's lock is dropped (`unlock_then_ring`), with
///   nothing that waits, allocates or takes a lock between, so submitters of the queue never
///   wait behind the mailbox for it.
pub(crate) fn may_defer_doorbell(
    m5: bool,
    target_busy: bool,
    next: Option<&DecodedCmd>,
    ends_run: bool,
) -> bool {
    m5 && match next {
        // Resolving the next command's timestamp destinations can block on the VM.
        Some(cmd) => target_busy && !cmd.has_timestamps,
        None => ends_run,
    }
}

/// Drop the queue's lock `g`, then ring the doorbell a kick's last command held back for this
/// (`may_defer_doorbell` with `ends_run`), if any. The held doorbell keeps its kick gate until
/// it rang, so a recovery's drain still waits for it; and nothing between takes a lock or
/// waits, so it never holds that gate while waiting for a lock a submitter in the gate's wait
/// (`Firmware::kick_gate`) may hold.
pub(crate) fn unlock_then_ring<G, P: DoorbellPort>(g: G, db: &mut DoorbellBatch<P>) {
    drop(g);
    db.flush();
}

/// Where a `DoorbellBatch` rings: the firmware mailbox (`Firmware`), or a test's fake.
pub(crate) trait DoorbellPort {
    /// What a pending doorbell holds until it rang.
    type Hold;
    /// A hold taken without waiting, or `None` when none can be: the doorbell rings at once.
    fn hold(&self) -> Option<Self::Hold>;
    /// Send doorbell `key`.
    fn ring(&self, key: DoorbellKey) -> Result;
    /// `ring` failed for `key` after its work was published.
    fn refused(&self, key: DoorbellKey, error: Error);
}

/// A KICK batch's `DeferredDoorbell` (RAII). Every way out rings a pending doorbell: `flush`
/// before each wait for firmware, at the end of each batch and on its early exits, and `Drop`
/// on any other. A refused doorbell goes to `DoorbellPort::refused`, as one rung at once did.
pub(crate) struct DoorbellBatch<P: DoorbellPort> {
    port: P,
    state: DeferredDoorbell<P::Hold>,
}

impl<P: DoorbellPort> DoorbellBatch<P> {
    pub(crate) fn new(port: P) -> Self {
        Self {
            port,
            state: DeferredDoorbell::new(),
        }
    }

    pub(crate) fn is_pending(&self) -> bool {
        self.state.is_pending()
    }

    /// A deferred notification pins the recovery gate. Keep the fast path
    /// nonblocking and drop the hold before retrying under memory pressure.
    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn prepare_fence<T>(
        &mut self,
        mut allocate: impl FnMut(kernel::alloc::Flags) -> Result<T>,
    ) -> Result<T> {
        if self.is_pending() {
            match allocate(GFP_NOWAIT) {
                Err(ENOMEM) => self.flush(),
                result => return result,
            }
        }
        allocate(GFP_KERNEL)
    }

    /// Ring the pending doorbell now, if any.
    pub(crate) fn flush(&mut self) {
        let port = &self.port;
        let mut rang = None;
        let rung = self.state.flush(|key| {
            rang = Some(key);
            port.ring(key)
        });
        if let (Err(error), Some(key)) = (rung, rang) {
            port.refused(key, error);
        }
    }

    /// A command's doorbell `key`, once its work is published: held back when `defer`
    /// (`may_defer_doorbell`) and a hold can be taken without waiting, else rung now, after any
    /// pending one for another key.
    pub(crate) fn publish(&mut self, key: DoorbellKey, defer: bool) {
        let port = &self.port;
        let hold = if defer { port.hold() } else { None };
        let mut rang = key;
        let rung = self.state.publish(key, hold, |k| {
            rang = k;
            port.ring(k)
        });
        if let Err(error) = rung {
            port.refused(rang, error);
        }
    }
}

impl<P: DoorbellPort> Drop for DoorbellBatch<P> {
    fn drop(&mut self) {
        self.flush();
    }
}

/// The M5 mailbox. A pending doorbell holds the kick gate (`Firmware::kick_gate`), taken inside
/// the command's own gate: no recovery passes its drain between the work's publication and its
/// doorbell, as when the doorbell rang inside the kick.
impl<'a> DoorbellPort for &'a Firmware {
    type Hold = KickGateGuard<'a>;

    fn hold(&self) -> Option<KickGateGuard<'a>> {
        /* `None` while a recovery waits for the gate to drain: the doorbell rings now. */
        let fw: &'a Firmware = self;
        fw.kick_gate(true).ok().flatten()
    }

    fn ring(&self, key: DoorbellKey) -> Result {
        self.ring_sksm_mailbox_doorbell(key.dm, key.prio)
    }

    fn refused(&self, key: DoorbellKey, error: Error) {
        let what = if key.compute {
            "compute doorbell refused"
        } else {
            "render doorbell refused"
        };
        self.published_or_lost(Err(error), what);
    }
}

/// `kick_core`'s doorbells.
type KickDoorbells<'a> = DoorbellBatch<&'a Firmware>;

impl<'a> DoorbellBatch<&'a Firmware> {
    /// The kick gate for a command (`Firmware::kick_gate`). A held doorbell keeps a recovery
    /// from passing its drain, so a gate that could wait for one is never waited for with a
    /// doorbell pending: tried without waiting first, and waited for only once the doorbell rang.
    fn kick_gate(&mut self, from_kick: bool) -> Result<Option<KickGateGuard<'a>>> {
        let fw: &'a Firmware = self.port;
        if self.is_pending() {
            if let Some(gate) = fw.kick_gate(true)? {
                return Ok(Some(gate));
            }
            self.flush();
        }
        fw.kick_gate(from_kick)
    }
}

/// What a command does about something it waits for firmware to consume: its graph's M5 install
/// (`Queue::install_m5_compute`, `install_m5_render`), or an item slot it reuses
/// (`Queue::await_consumed`). Stock's publication returns EAGAIN until firmware has consumed it
/// (`install_m5`, g17/queue/compute.rs:3819-3830, 3871-3872; `item_capacity`, 3261-3270), queues
/// an event pass (`queue_events`), then waits, holding nothing, for the next event pass or one
/// admission slice, and tries again (g17/runtime.rs:5038-5063, `wait_release` 5427-5449),
/// instead of sleeping on it.
#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(crate) enum ConsumeWait {
    /// Consumed: the command goes on.
    Proceed,
    /// A KICK (`from_kick`): the command, and the rest of the KICK, go to the backlog worker; a
    /// KICK never waits for firmware.
    KeepForWorker,
    /// The backlog worker: try again at the next firmware event pass, one it asks for
    /// (`Firmware::request_event_pass`), or one admission slice later (`install_slice_ns`), with
    /// the queue's lock released meanwhile.
    RetryLater,
    /// The worker has waited its bound since the wait began.
    TimedOut,
}

pub(crate) const fn consume_wait(
    consumed: bool,
    from_kick: bool,
    waited_ns: u64,
    limit_ns: u64,
) -> ConsumeWait {
    if consumed {
        ConsumeWait::Proceed
    } else if from_kick {
        ConsumeWait::KeepForWorker
    } else if waited_ns >= limit_ns {
        ConsumeWait::TimedOut
    } else {
        ConsumeWait::RetryLater
    }
}

/// How long a command waits for firmware to consume the item slot it reuses, as the poll that
/// waited for it in the KICK did (`Queue::await_consumed`): about half a second.
pub(crate) const SLOT_REUSE_LIMIT_NS: u64 = 500_000_000;

/// How long a command waits for room on a full submit ring, as the poll that waited for it in
/// the KICK did (40 tries 250 us apart, `Firmware::reserve_room`): EAGAIN then.
pub(crate) const RING_ROOM_LIMIT_NS: u64 = 10_000_000;

/// The Classic submit channels a command takes one record of room on, in the order it takes
/// them: a compute's channel, or a render's FS then TA channels (`SubmitRing::Classic`).
pub(crate) const fn classic_room_rings(is_compute: bool) -> (SubmitRing, Option<SubmitRing>) {
    if is_compute {
        (SubmitRing::Classic(2), None)
    } else {
        (SubmitRing::Classic(1), Some(SubmitRing::Classic(0)))
    }
}

/// Stock's admission slice: the longest a publication waits for an event pass before it checks
/// again (`Admission::slice_ms`, g17/preparation.rs:110-115).
pub(crate) const ADMISSION_SLICE_NS: u64 = 10_000_000;

/// How long a pending install waits for the next event pass at most: an admission slice, or what
/// is left of the install's bound (`waited_ns` of `limit_ns`) when less, as stock's slice is the
/// least of 10 ms and what is left of its admission budget (g17/preparation.rs:110-115).
pub(crate) const fn install_slice_ns(waited_ns: u64, limit_ns: u64) -> u64 {
    let left = limit_ns.saturating_sub(waited_ns);
    if left < ADMISSION_SLICE_NS {
        left
    } else {
        ADMISSION_SLICE_NS
    }
}

/// What a command whose M5 pool must grow, or be made, does (`pool_wait`).
#[derive(Debug, PartialEq, Eq)]
pub(crate) enum PoolWait<F> {
    /// The backlog worker, with nothing to wait for: grow now.
    Grow,
    /// A KICK: the command, and the rest of the KICK, go to the backlog worker, which grows.
    KeepForWorker,
    /// The worker: wait for this, the newest kick of the channel or pair, to retire first.
    Retire(F),
}

/// What a command whose pool must grow does: a KICK keeps it for the backlog worker, which waits
/// for `retire`, the newest kick still using the pool, if any, then grows it, as stock grows its
/// pools on its publication worker (g17/runtime.rs:2262-2268).
pub(crate) fn pool_wait<F>(from_kick: bool, retire: Option<F>) -> PoolWait<F> {
    match (from_kick, retire) {
        (true, _) => PoolWait::KeepForWorker,
        (false, Some(f)) => PoolWait::Retire(f),
        (false, None) => PoolWait::Grow,
    }
}

/// A G17P pool growth's result as `Queue::await_fw` takes it: the pool window had no room for
/// it (ENOSPC, nothing changed) is something to wait for (`POOL_VA_LIMIT_NS`).
#[cfg(CONFIG_KUNIT)]
pub(crate) fn pool_va_room(grown: Result) -> Result<Option<()>> {
    match grown {
        Ok(()) => Ok(Some(())),
        Err(e) if e == ENOSPC => Ok(None),
        Err(e) => Err(e),
    }
}

/// Refuse a G17P pool of `blocks` blocks that no gap of the pool window could ever hold (E2BIG,
/// as stock refuses one its page list cannot, `rt::G17P_MAX_BLOCKS`): it would wait for room
/// forever.
pub(crate) fn g17p_pool_fits(blocks: usize) -> Result {
    let total = u64::try_from(SksmPoolLayout::g17p_with_blocks(false, 0, blocks).total)
        .map_err(|_| E2BIG)?;
    if total > crate::target::G17P_POOL_MAX_BYTES {
        return Err(E2BIG);
    }
    Ok(())
}

/// How long the backlog worker waits for firmware to drain a graph whose M5 pool it replaces,
/// as the poll that waited for it did (10 000 tries 50 us apart): ETIMEDOUT then.
#[cfg(CONFIG_KUNIT)]
pub(crate) const POOL_DRAIN_LIMIT_NS: u64 = 500_000_000;

/// How long the backlog worker waits for room in the G17P pool window (`GrownObj::new_g17p_pool`,
/// ENOSPC) for a pool it grows or makes: stock's publication waits for room in its shared lower
/// window (`wait_channels`, g17/runtime.rs:2259-2262) within the packet's admission budget
/// (`QUEUE_WAIT_NS`, g17/preparation.rs:60), and fails it with EBUSY once that runs out
/// (`Admission::check`, g17/preparation.rs:103-107). Every pool freed from the window asks for
/// an event pass (`Firmware::free_g17p_pool_va`), which wakes the wait.
#[cfg(CONFIG_KUNIT)]
pub(crate) const POOL_VA_LIMIT_NS: u64 = 30_000_000_000;

/// What a wait for firmware to free something left (`Queue::await_fw`).
enum Awaited<T> {
    /// Taken: the command goes on.
    Ready(T),
    /// Not yet: kept for the backlog worker, or requeued by it, behind the next event pass's
    /// fence; without one (no memory for it), shortly.
    Pending(Option<Fence>),
}

/// What an install step left (`Queue::install_m5_compute`, `install_m5_render`).
enum Install {
    /// Installed: the command goes on.
    Ready,
    /// A GPU recovery ran meanwhile: the command prepares again.
    Recovered,
    /// Published, not consumed yet: kept for the backlog worker, or tried again by it
    /// (`consume_wait`), once the fence, the next event pass or a slice, signals; without one
    /// (no memory for it), shortly.
    Pending(Option<Fence>),
}

/// Whether a KICK that keeps renders for the backlog worker takes the render-graph claim of its
/// queue's second render pair (M5 Max, `pairs` > 1): when the queue has claimed that pair but
/// not bound it (`claimed`, `bound`), so the worker may bind it (`build_render_sibling`),
/// and holds no such claim yet. A refused claim keeps the KICK: its renders then run on the first
/// pair.
#[cfg(CONFIG_KUNIT)]
pub(crate) const fn render_sibling_claim_at_kick(
    renders: bool,
    pairs: usize,
    claimed: bool,
    bound: bool,
    has_claim: bool,
) -> bool {
    renders && pairs > 1 && claimed && !bound && !has_claim
}

/// Renders of one queue in flight before KICK waits for the oldest, each in its own descriptor,
/// state and target-record slot: stock's depth for a queue on one render pair
/// (`render_depth_for`, g17/pairs.rs:55-87), 64 on M5, whose scene table has 0x50 entries
/// (g17/fw/m5/pool.rs:56), and 32 on G17P, whose scratch table has 0x24 (g17/fw/buffer.rs:12).
pub(crate) const fn sksm_render_slots(is_m5: bool) -> usize {
    if is_m5 {
        64
    } else {
        32
    }
}
pub(crate) const SKSM_RENDER_SLOTS_MAX: usize = sksm_render_slots(true);
const SKSM_RENDER_REC_SLOTS: usize = 64;
const SKSM_RENDER_DESC_STRIDE: usize = 0x8000;
const SKSM_RENDER_REC_STRIDE: usize = 0x4000;
/// Offset in a compute or render record of the ticks firmware writes for its command
/// (`FwTimes`): compute and G17P `[start, end]`, M5 render tiling then fragment pairs.
const SKSM_REC_TS_OFF: usize = 0x1000;
/* A record (and the ticks firmware writes into it) is reused only after its command retired:
 * a queue's commands in flight stay below its record slots (stock guards reuse with
 * `owns(ordinal)`, g17/queue/render/memory.rs:785-829). */
/* With at most a window of commands in flight, the slot a new one takes was last used by a
 * command that retired, and the stamp ring holds the window. A command adds at most four items
 * to an item ring. */
const _: () = assert!(SKSM_RENDER_SLOTS_MAX <= SKSM_RENDER_REC_SLOTS);
/* G17P names a render's scene by its slot: its 32 slots take 32 scenes with different scratch
 * slots (`scene % 0x24`). */
const _: () = assert!(
    sksm_render_slots(false) <= 0x24
        && SKSM_PB_FIRST_SCENE + sksm_render_slots(false) <= SKSM_PB_SCENES
);
const _: () = assert!(SKSM_COMP_WINDOW <= SKSM_COMP_REC_SLOTS);
const _: () = assert!(SKSM_RENDER_SLOTS_MAX <= crate::fence::STAMP_RING_SIZE);
const _: () = assert!(SKSM_COMP_WINDOW <= crate::fence::STAMP_RING_SIZE);
const _: () = assert!(
    (4 * SKSM_COMP_WINDOW) as u32 <= SKSM_ITEM_RING_ENTRIES
        && (4 * SKSM_RENDER_SLOTS_MAX) as u32 <= SKSM_ITEM_RING_ENTRIES
);
const SKSM_STATE_SLOT_STRIDE: usize = 0x18000;
/// Offset in a Classic compute work slot of the `[start, end]` ticks firmware writes for its
/// command (stock 26B123 `work_ticks`, g16/fw/work/compute.rs:112, 126).
const CL_COMPUTE_TICKS_OFF: usize = 0x7ec;

/// Offsets in a render state slot of the tiling and fragment status pages and the 32 KiB
/// auxiliary framebuffer. An M5 slot starts with the tiler's context store, `0x20 + 0x40 x N`
/// bytes of control words, the auxiliary block and state stream of `N + 1` clusters' `0x2e0`, then
/// `N x 0x680 + 0x800` of stream storage, with N the clusters on the M5 Max and the G17D and two
/// elsewhere (stock g17/fw/m5/render_registers.rs:7-37 `ContextStore`); the pages follow at the
/// next page past it (generation.rs:36-50 `m5_for`): 0x4000 up to four clusters, 0x8000 for the
/// eight-cluster store, whose 0x5840 bytes the M5 Ultra fills.
const fn sksm_state_pages(is_m5: bool, clusters: u32) -> (usize, usize, usize) {
    let n = if is_m5 && clusters >= 4 {
        clusters as usize
    } else {
        2
    };
    let aux = (0x20 + 0x40 * n + 63) & !63;
    let stream = aux + ((0x2e0 * (n + 1) + 63) & !63);
    let extent = stream + 0x680 * n + 0x800;
    let status = (extent + PAGE_SIZE - 1) & !(PAGE_SIZE - 1);
    (status, status + PAGE_SIZE, status + 2 * PAGE_SIZE)
}

const _: () = {
    /* stock render_registers.rs:39-46 and generation.rs:94-102 */
    assert!(matches!(
        sksm_state_pages(true, 2),
        (0x4000, 0x8000, 0xc000)
    ));
    assert!(matches!(
        sksm_state_pages(true, 4),
        (0x4000, 0x8000, 0xc000)
    ));
    assert!(matches!(
        sksm_state_pages(true, 8),
        (0x8000, 0xc000, 0x10000)
    ));
    assert!(matches!(
        sksm_state_pages(false, 1),
        (0x4000, 0x8000, 0xc000)
    ));
    assert!(sksm_state_pages(true, 8).2 + 0x8000 <= SKSM_STATE_SLOT_STRIDE);
};
/// SKSM render PB scratch (64 KiB) and discard (32 KiB) BO.
const SKSM_PB_AUX_BYTES: usize = 0x18000;
/// Offset of the cluster affinity in a parameter buffer graph's state (stock
/// `State::cluster_affinity`, g17/fw/buffer.rs:122).
const SKSM_PB_CLUSTER_AFFINITY_OFF: usize = 0x10;
const SKSM_GRAPH_CURSORS_OFF: usize = 0x8000;
const SKSM_GRAPH_ITEMS_OFF: usize = 0x4000;
const SKSM_SUPPORT_STAMP_OFF: usize = 0x300;

/// M5 firmware owns two usage records per descriptor until both stages retire.
/// Reserve the upper half of the graph's uncached, firmware-only TA support
/// page. The GPU status pages live in the separately mapped render state.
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

/// End of the M5 render graphs' control rings in the canonical range (`SksmRenderLayout`).
const M5_RENDER_CTRL_END: u64 = 0x81_0000_0000 + 32 * 0x0800_0000;

/// M5 render pools take their GPU VA from this part of the canonical arena, as stock places a
/// render pool's backing in its lower dynamic range (`Allocator::lower_user_charged`,
/// g17/object.rs:529-543; `CANONICAL_RANGE`, mmu/layout.rs:9): anywhere free, as large as its
/// plan. It lies between the render control rings (`SksmRenderLayout`, from 0x81_0000_0000, 32 x
/// 128 MiB) and the compute pools' slots, and the whole canonical range is kept from user binds
/// (`vm.rs`).
pub(crate) const M5_RENDER_POOL_ARENA: core::ops::Range<u64> = 0x82_0000_0000..0x84_0000_0000;
const _: () = {
    assert!(M5_RENDER_POOL_ARENA.start >= 0x81_0000_0000 + 32 * 0x0800_0000);
    assert!(M5_RENDER_POOL_ARENA.end <= crate::target::M5_DEFAULT_POOLS);
};

/// Refuse an M5 render plan whose pool the render-pool arena could never hold. Stock refuses
/// backing it cannot place or admit with ENOMEM as well.
pub(crate) fn m5_render_pool_fits(geometry: &PoolGeometry) -> Result {
    if geometry.backing_bytes()? as u64 > M5_RENDER_POOL_ARENA.end - M5_RENDER_POOL_ARENA.start {
        return Err(ENOMEM);
    }
    Ok(())
}

/* Grown M5 compute pools take VA in the stock canonical range (`mmu/layout.rs`
 * `CANONICAL_RANGE`, kept from user binds in every M5 VM by `vm.rs`), above the compute and
 * render control rings. */
const _: () = {
    assert!(crate::target::M5_DEFAULT_POOLS >= M5_RENDER_CTRL_END);
    assert!(crate::target::M5_POOL_ARENA_START < M5_CANONICAL_RESV_END);
    /* A default pool, stock's eight blocks and the directory, fits its slot on every board. */
    let max = SksmPoolLayout::m5_with_blocks(&crate::chip::M5_J716C, false, 0, DEFAULT_POOL_BLOCKS);
    let pro = SksmPoolLayout::m5_with_blocks(&crate::chip::M5_J714, false, 0, DEFAULT_POOL_BLOCKS);
    let ultra =
        SksmPoolLayout::m5_with_blocks(&crate::chip::M5_J775D, false, 0, DEFAULT_POOL_BLOCKS);
    assert!(max.total as u64 <= crate::target::M5_DEFAULT_POOL_SLOT);
    assert!(pro.total as u64 <= crate::target::M5_DEFAULT_POOL_SLOT);
    assert!(ultra.total as u64 <= crate::target::M5_DEFAULT_POOL_SLOT);
};

/// The class of a kick's explicit wait on another engine's kick: the completion class (1) on M5,
/// where explicit waits take it, the pipelined class (2) on G17P and with the G17D forms (stock
/// g17/fw/m5/compute.rs:40-48 `explicit_dependency`, g17/queue/render.rs:1385).
fn m5_dependency_class(is_m5: bool) -> u64 {
    if is_m5 && !crate::chip::m5_board().g17d_forms {
        1
    } else {
        2
    }
}

/// An M5 compute queue's pool grown past its graph's default pool for a larger plan: a
/// backing of `blocks` blocks (directory, block list and blocks in one BO) at VA from the
/// device's compute-pool arena, charged to the device memory budget.
struct GrownPool {
    obj: GrownObj,
    blocks: usize,
}

/// Rolls back a pushed completion stamp if the submission fails before its work is published
/// to firmware, so the entry never retires as a success for work that did not run.
/// One KICK out-sync: the syncobj, its type, the timeline point and a preallocated chain node.
type OutSync = (SyncObj, u32, u64, Option<FenceChain>);

struct OutputAnchor {
    index: usize,
    /// Previous anchor point and a non-chain fence shared by the other outputs.
    scope: Option<(Fence, shim::OutFence)>,
    /// Preallocated completion tracker node for `drm_aurora_queue_progress.completed_timeline`.
    tl_node: Option<shim::TimelineNode>,
}

#[derive(Default)]
struct KickOutputs {
    stack: [Option<OutSync>; 4],
    len: usize,
    heap: KVec<OutSync>,
    anchor: Option<OutputAnchor>,
    published: bool,
    burst: bool,
}

struct PendingKick {
    /// libdrm retries the same ioctl from the same thread. Hold a task reference so a later
    /// thread cannot match this one through PID reuse.
    caller: ARef<kernel::task::Task>,
    request: uapi::drm_aurora_kick,
    outputs: KickOutputs,
    fence: Option<shim::OutFence>,
}

impl PendingKick {
    fn matches(&self, args: &uapi::drm_aurora_kick) -> bool {
        let old = &self.request;
        self.caller.as_ptr() == kernel::task::Task::current_raw()
            && old.flags == args.flags
            && old.prod_bytes == args.prod_bytes
            && old.in_sync_count == args.in_sync_count
            && old.out_sync_count == args.out_sync_count
            && old.syncs_ptr == args.syncs_ptr
    }
}

fn retry_kick(e: Error) -> bool {
    matches!(e, EAGAIN | EINTR | ERESTARTSYS)
}

struct StampRollback<'a> {
    fw: &'a Firmware,
    slot: &'a StampSlot,
    stamp: u64,
    armed: bool,
}

impl<'a> StampRollback<'a> {
    fn new(fw: &'a Firmware, slot: &'a StampSlot, stamp: u64) -> Self {
        Self {
            fw,
            slot,
            stamp,
            armed: true,
        }
    }

    /// The work is about to be published: from here on the stamp belongs to firmware.
    /// Report the GPU busy edge once the stamp is irrevocably in flight so any concurrent
    /// drain re-check sees it, and before the work becomes visible to firmware so its
    /// retirement cannot overtake this busy edge.
    fn commit(mut self) {
        self.armed = false;
        self.fw.note_pmp_gpu_busy();
    }
}

impl Drop for StampRollback<'_> {
    fn drop(&mut self) {
        if self.armed {
            self.slot.rollback(self.stamp, ECANCELED);
            self.fw.maybe_clear_pmp_gpu_busy();
        }
    }
}

#[inline]
fn pages_span(pages: &[u64]) -> u64 {
    (pages.len() as u64) * (PAGE_SIZE as u64)
}

/// Client-VM permission of one graph mapping.
#[derive(Copy, Clone, PartialEq, Eq, Debug)]
pub(crate) enum ClientPerm {
    /// Not mapped into the client VM.
    None,
    /// GPU read-write.
    Rw,
    /// GPU read-only.
    Ro,
    /// Firmware and GPU read-write.
    FwRw,
}

/// One range a pooled graph maps. It goes into the client VM with the permission for the chip
/// family and, when `lower` is set, into the firmware lower table at creation. Objects allocated
/// with their own lower-table alias remove it themselves and have `lower == false`.
///
/// `bulk` objects are what the idle shrink frees of a pooled graph and the next checkout
/// re-creates at the same addresses; the others belong to the graph's retained set, which stays
/// for its QID or render pair for the device's lifetime (`SksmComputeGraph`, `SksmRenderGraph`).
#[derive(Copy, Clone)]
pub(crate) struct GraphMap<O> {
    pub(crate) obj: O,
    m5: ClientPerm,
    g17p: ClientPerm,
    pub(crate) lower: bool,
    pub(crate) bulk: bool,
}

impl<O: Copy> GraphMap<O> {
    /// An object of the graph's retained set.
    const fn retained(obj: O, m5: ClientPerm, g17p: ClientPerm, lower: bool) -> Self {
        Self {
            obj,
            m5,
            g17p,
            lower,
            bulk: false,
        }
    }

    /// An object of the graph's bulk.
    const fn bulk(obj: O, m5: ClientPerm, g17p: ClientPerm, lower: bool) -> Self {
        Self {
            obj,
            m5,
            g17p,
            lower,
            bulk: true,
        }
    }

    #[inline]
    pub(crate) const fn perm(&self, is_m5: bool) -> ClientPerm {
        if is_m5 {
            self.m5
        } else {
            self.g17p
        }
    }
}

/// The `(gva, bytes)` ranges of `maps` that go into the client VM (`lower == false`) or into the
/// firmware lower table (`lower == true`); entries that do not are `(0, 0)`. Fixed size, so
/// teardown never allocates.
fn table_ranges<O: Copy, const N: usize>(
    maps: &[GraphMap<O>; N],
    is_m5: bool,
    lower: bool,
    range: impl Fn(O) -> (u64, u64),
) -> [(u64, u64); N] {
    let mut out = [(0u64, 0u64); N];
    for (r, m) in out.iter_mut().zip(maps.iter()) {
        let used = if lower {
            m.lower
        } else {
            m.perm(is_m5) != ClientPerm::None
        };
        if used {
            *r = range(m.obj);
        }
    }
    out
}

/// `ranges` of `maps` (from `table_ranges`) with the entries of the retained set made `(0, 0)`.
fn bulk_only<O: Copy, const N: usize>(
    maps: &[GraphMap<O>; N],
    mut ranges: [(u64, u64); N],
) -> [(u64, u64); N] {
    for (r, m) in ranges.iter_mut().zip(maps.iter()) {
        if !m.bulk {
            *r = (0, 0);
        }
    }
    ranges
}

/// Where the pages of one graph mapping come from.
enum MapPages<'a> {
    /// Nothing: an object the graph does not have.
    None,
    /// Pages of a firmware object.
    Pages(&'a [u64]),
    /// `n` blocks of `blk` bytes from the start of `pages`, one every `stride` bytes of GPU VA.
    Blocks {
        pages: &'a [u64],
        n: usize,
        blk: usize,
        stride: u64,
    },
}

/// Map `pages` at `gva` into `vm` with `perm` and, if `lower`, into the firmware lower table.
fn map_pages_at(
    vm: &Vm,
    fw: &Firmware,
    gva: u64,
    pages: &[u64],
    perm: ClientPerm,
    lower: bool,
) -> Result {
    match perm {
        ClientPerm::None => {}
        ClientPerm::Rw => vm.map_internal_pages(gva, pages)?,
        ClientPerm::Ro => vm.map_internal_ro_pages(gva, pages)?,
        ClientPerm::FwRw => vm.map_internal_fw_pages(gva, pages)?,
    }
    if lower {
        fw.map_lower_pages(gva, pages)?;
    }
    Ok(())
}

/// Map one table entry. Its pages must lie inside `(gva, bytes)`, the range teardown unmaps,
/// or nothing is mapped and `EINVAL` is returned.
fn map_graph_range(
    vm: &Vm,
    fw: &Firmware,
    (gva, bytes): (u64, u64),
    perm: ClientPerm,
    lower: bool,
    src: MapPages<'_>,
) -> Result {
    if perm == ClientPerm::None && !lower {
        return Ok(());
    }
    match src {
        MapPages::None => Ok(()),
        MapPages::Pages(pages) => {
            if pages.is_empty() || pages_span(pages) > bytes {
                return Err(EINVAL);
            }
            map_pages_at(vm, fw, gva, pages, perm, lower)
        }
        MapPages::Blocks {
            pages,
            n,
            blk,
            stride,
        } => {
            let span = (n as u64)
                .checked_sub(1)
                .and_then(|k| k.checked_mul(stride))
                .and_then(|s| s.checked_add(blk as u64))
                .ok_or(EINVAL)?;
            if span > bytes || blk == 0 || blk % PAGE_SIZE != 0 || (blk as u64) > stride {
                return Err(EINVAL);
            }
            let per_blk = blk / PAGE_SIZE;
            let pages = pages
                .get(..n.checked_mul(per_blk).ok_or(EINVAL)?)
                .ok_or(EINVAL)?;
            for (i, blk_pages) in pages.chunks(per_blk).enumerate() {
                map_pages_at(vm, fw, gva + (i as u64) * stride, blk_pages, perm, lower)?;
            }
            Ok(())
        }
    }
}

/// Objects an SKSM compute graph maps.
#[derive(Copy, Clone, PartialEq, Eq, Debug)]
pub(crate) enum CompObj {
    KickRing,
    Descriptors,
    Preempt,
    Usage,
    Operand,
    Pool,
}

/// Every range an SKSM compute graph maps. Creation, `bind_vm`, `client_ranges`, `lower_ranges`
/// and the idle shrink all walk this one table, so what is mapped and what is unmapped cannot
/// drift. The USC pool is the bulk; the kick ring, descriptors and queue state pages stay with the
/// QID (`SksmComputeGraph`).
pub(crate) const SKSM_COMPUTE_MAPS: [GraphMap<CompObj>; 6] = [
    GraphMap::retained(CompObj::KickRing, ClientPerm::None, ClientPerm::Ro, false),
    GraphMap::retained(
        CompObj::Descriptors,
        ClientPerm::None,
        ClientPerm::Ro,
        false,
    ),
    GraphMap::retained(CompObj::Preempt, ClientPerm::Rw, ClientPerm::FwRw, false),
    GraphMap::retained(CompObj::Usage, ClientPerm::Rw, ClientPerm::FwRw, false),
    GraphMap::retained(CompObj::Operand, ClientPerm::Rw, ClientPerm::FwRw, false),
    GraphMap::bulk(CompObj::Pool, ClientPerm::Rw, ClientPerm::Rw, true),
];

/// GPU VA layout of the SKSM compute graph of one QID: where each object of
/// `SKSM_COMPUTE_MAPS` sits and how large it is.
#[derive(Copy, Clone)]
pub(crate) struct SksmComputeLayout {
    is_m5: bool,
    is_v26b123: bool,
    ctrl_base: u64,
    user_base: u64,
    pool_base: u64,
}

impl SksmComputeLayout {
    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn new(is_m5: bool, qid: u32) -> Self {
        Self::new_for(is_m5, false, qid)
    }

    pub(crate) fn new_for(is_m5: bool, is_v26b123: bool, qid: u32) -> Self {
        let slot = u64::from(qid) & 31;
        let (ctrl_base, user_base, pool_base) = if is_m5 {
            /* M5: control rings in canonical arena [0x80_0400_0000..0x80_8400_0000) above Mesa's
             * [0x60..0x80] RO shadow; GPU-visible runtime in [0x11_0400_0000..0x11_8400_0000);
             * the USC pool in the QID's default-pool slot of the canonical range. */
            (
                0x80_0400_0000 + slot * 0x0400_0000,
                0x11_0400_0000 + slot * 0x0400_0000,
                crate::target::M5_DEFAULT_POOLS + slot * crate::target::M5_DEFAULT_POOL_SLOT,
            )
        } else {
            /* G17P / T6040: 32 x 32 MiB inside Mesa's [0x70_0000_0000..0x71_0000_0000) hole:
             * the kick ring and descriptors in its first MiB and a quarter, the queue state from
             * its second MiB and the USC pool from its third, the MiB after the operand object. */
            let b = 0x70_0400_0000 + slot * 0x0200_0000;
            (b, b + 0x0010_0000, b + 0x0020_0000)
        };
        Self {
            is_m5,
            is_v26b123,
            ctrl_base,
            user_base,
            pool_base,
        }
    }

    #[inline]
    fn desc_slots(&self) -> usize {
        SKSM_COMP_DESC_SLOTS
    }

    /// Bytes of the operand-state object: the board's on M5 (`M5Board::operand`), `0x44000`
    /// (`TWO_BY_TEN`) on 2-cluster T6040 `v26b123`, `0x14000` on G17P.
    #[inline]
    fn operand_bytes(&self) -> u64 {
        if self.is_m5 {
            crate::chip::m5_board().operand.size
        } else if self.is_v26b123 {
            0x44000
        } else {
            0x14000
        }
    }

    #[inline]
    fn pool(&self) -> SksmPoolLayout {
        SksmPoolLayout::new(self.is_m5, false, self.pool_base)
    }

    /// `(gva, bytes)` of `obj`.
    pub(crate) fn range(&self, obj: CompObj) -> (u64, u64) {
        match obj {
            CompObj::KickRing => (self.ctrl_base, 0x20000),
            CompObj::Descriptors => (
                self.ctrl_base + 0x0004_0000,
                (self.desc_slots() * SKSM_COMP_DESC_STRIDE) as u64,
            ),
            CompObj::Preempt => (self.user_base + 0x0008_0000, 0x4000),
            CompObj::Usage => (self.user_base + 0x0009_0000, PAGE_SIZE as u64),
            CompObj::Operand => (self.user_base + 0x000a_0000, self.operand_bytes()),
            CompObj::Pool => {
                let p = self.pool();
                (p.gva, p.total as u64)
            }
        }
    }

    pub(crate) fn client_ranges(&self) -> [(u64, u64); SKSM_COMPUTE_MAPS.len()] {
        table_ranges(&SKSM_COMPUTE_MAPS, self.is_m5, false, |o| self.range(o))
    }

    /// Pinned bytes a compute graph allocates (its USC pool; everything else is firmware
    /// memory), all of it in the graph's bulk. The bulk holds this charge against the device
    /// memory budget, like user BOs, and gives it back when the idle shrink frees it.
    pub(crate) fn pinned_bytes(&self) -> usize {
        self.pool().total
    }

    pub(crate) fn lower_ranges(&self) -> [(u64, u64); SKSM_COMPUTE_MAPS.len()] {
        table_ranges(&SKSM_COMPUTE_MAPS, self.is_m5, true, |o| self.range(o))
    }

    /// The lower-table ranges of the bulk, which the idle shrink unmaps before freeing it.
    pub(crate) fn bulk_lower_ranges(&self) -> [(u64, u64); SKSM_COMPUTE_MAPS.len()] {
        bulk_only(&SKSM_COMPUTE_MAPS, self.lower_ranges())
    }
}

/// Objects an SKSM render graph maps.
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

/// Every range an SKSM render graph maps. Creation, `bind_vm`, `client_ranges`, `lower_ranges`
/// and the idle shrink all walk this one table, so what is mapped and what is unmapped cannot
/// drift. The per-render state, PB scratch and discard pages, TVB, target records, TPC and USC
/// pool are the bulk; the kick rings, descriptors and the PB graph's page list and metrics stay
/// with the pair (`SksmRenderGraph`).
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
    GraphMap::bulk(RendObj::Pool, ClientPerm::Rw, ClientPerm::Rw, true),
];

/// The render graphs' compact-window slices: 32 of them from here, 64 MiB each on M5, whose
/// window of 64 renders needs 0x3578000 bytes (its TVB ends there), and 32 MiB on G17P.
/// Grown target objects take VA
/// from the arena that starts where the last slice ends (`target.rs`).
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
/* One layout slot per render graph (`SksmRenderLayout::new` takes the pair index modulo 32). */
const _: () = assert!(crate::fw::SKSM_RENDER_GRAPH_SLOTS == 32);
/* The M5 TVB, from 28 MiB into its slice (`SksmRenderLayout::range`), ends inside the slice, and
 * its block addresses fit the 48-entry lists `create` and `scrub_retained` build. */
const _: () = assert!(
    0x01c0_0000 + (cmd::M5_TVB_BLOCKS as u64 - 1) * 0x88000 + 0x80000 == 0x0357_8000
        && 0x0357_8000 <= sksm_render_compact_slice(true, false)
        && 0x0357_8000 <= sksm_render_compact_slice(true, true)
        && cmd::M5_TVB_BLOCKS <= 48
);

/// A18 Pro: the blocks the tiler heap of a render with mesh shading holds before it runs, the
/// firmware's normal maximum (stock `Manager::mesh_floor`, `g17/buffer.rs:1024-1031`, the size
/// automatic growth reaches). A mesh workgroup whose output is in flight when the heap runs out
/// loses part of it, and the tile-count estimate does not see mesh output.
const G17P_MESH_TVB_BLOCKS: usize = cmd::G17P_PB_NORMAL_BLOCKS;
/// Blocks of one tiler heap extension at most (stock `EXTENSION_BLOCKS`, `g17/buffer.rs:441`).
const TVB_EXTENSION_BLOCKS: usize = 64;
/// How long a refused or short busy growth waits before the next (stock `SHRINK_PERIOD_NS`).
const TVB_GROWTH_RETRY: Delta = Delta::from_secs(1);

/// What a render with mesh shading does about a G17P tiler heap of `blocks` blocks that should
/// hold `required` before it runs (`SksmRenderGraph::grow_tvb`), with the pair `idle` or busy, a
/// busy growth `deferred` within the last `TVB_GROWTH_RETRY`, and the device's memory `admitted`
/// for a busy growth. Only `Grow` allocates: a KICK leaves it to the backlog worker.
#[derive(Copy, Clone, PartialEq, Eq, Debug)]
pub(crate) enum TvbStep {
    /// The heap holds it, or a busy growth is not tried again yet: nothing to do.
    Hold,
    /// A busy growth the device's memory does not admit: not tried again for a while.
    Defer,
    /// Grow the heap, on an idle pair to `required` or failing, on a busy one as far as it goes.
    Grow { idle: bool },
}

pub(crate) const fn tvb_step(
    blocks: usize,
    required: usize,
    idle: bool,
    deferred: bool,
    admitted: bool,
) -> TvbStep {
    if blocks >= required || (!idle && deferred) {
        TvbStep::Hold
    } else if !idle && !admitted {
        TvbStep::Defer
    } else {
        TvbStep::Grow { idle }
    }
}

/// G17P: automatic tiler heap target from firmware's high-water page count
/// (`Control.max_pages`), matching stock `automatic_target_for` (`g17/buffer.rs:337-354`):
/// once twice the observed peak no longer fits, reserve three times it up to the normal max.
pub(crate) const fn g17p_tvb_auto_target(used_pages: usize, current: usize) -> Option<usize> {
    const MAX: usize = cmd::G17P_PB_NORMAL_BLOCKS;
    const PAGES: usize = cmd::G17P_PB_BLOCK_PAGES;
    if current >= MAX {
        return None;
    }
    let need = used_pages.saturating_mul(2).div_ceil(PAGES);
    let need = if need > MAX { MAX } else { need };
    if need <= current {
        return None;
    }
    let target = used_pages.saturating_mul(3).div_ceil(PAGES);
    Some(if target > MAX { MAX } else { target })
}

/// Optional G17P automatic growth decision: unlike mandatory mesh growth, an automatic
/// growth also respects deferral and device memory headroom when the pair is idle, so it
/// never starves mandatory allocations or fails a render on OOM/ENOSPC.
pub(crate) const fn tvb_auto_step(
    blocks: usize,
    target: usize,
    idle: bool,
    deferred: bool,
    admitted: bool,
) -> TvbStep {
    if blocks >= target || deferred {
        TvbStep::Hold
    } else if !admitted {
        TvbStep::Defer
    } else {
        TvbStep::Grow { idle }
    }
}

/// Defer host auto-growth only on allocation/admission/capacity failures or a
/// partial chunk fill, not on transient `EAGAIN` races (e.g. concurrent FW grow).
fn should_defer_tvb(installed: &Result, added: usize, want: usize) -> bool {
    matches!(installed, Err(e) if *e != EAGAIN) || added < want
}

/// Only whole extensions count. Speculative growth may stop short on
/// memory or VA pressure. A failed first chunk still reports the error.
pub(crate) fn tvb_chunks(
    want: usize,
    partial: bool,
    mut allocate: impl FnMut(usize) -> Result,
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

/// Tiler heap extensions mapped in `vm` and not yet in their graph: each leaves `vm` before it
/// is freed.
struct PendingExtensions<'a> {
    vm: &'a Vm,
    exts: KVec<GrownObj>,
}

impl PendingExtensions<'_> {
    fn commit(&mut self, growth: &mut tvb::Growth, added: usize) {
        while let Some(ext) = self.exts.pop() {
            if let Err(PushError(ext)) = growth.exts.push_within_capacity(ext) {
                // Unreachable after reserve and the backing count recheck.
                // A published block must stay pinned.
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

/* T6040 (2-cluster non-M5 with GTP slices): TargetRec [8..12 MiB), TPC+GTP [12..22.25 MiB),
 * TVB [24..31.47 MiB) all fit inside the 32 MiB compact slice with zero overlap. */
const _: () = {
    let tpc_gtp_end = 0x0080_0000
        + (sksm_render_slots(false) as u64) * DEFAULT_RECORD_STRIDE
        + TpcGeometry::default_for(true).bytes(true);
    let tvb_start = 0x0180_0000u64;
    let tvb_end = tvb_start + (48u64 - 1) * 0x28000 + 0x20000;
    assert!(tpc_gtp_end <= tvb_start);
    assert!(tvb_end <= sksm_render_compact_slice(false, false));
};
/// GPU VA layout of the SKSM render graph of one `(TA, FS)` QID pair: where each object of
/// `SKSM_RENDER_MAPS` sits and how large it is.
#[derive(Copy, Clone)]
pub(crate) struct SksmRenderLayout {
    is_m5: bool,
    g17p_compact: bool,
    pb: cmd::PbLayout,
    has_gtp: bool,
    cbase: u64,
    ctrl_base: u64,
    pool_gva: u64,
}

impl SksmRenderLayout {
    pub(crate) fn new(pb: cmd::PbLayout, pair_idx: u32) -> Self {
        Self::new_for(pb, pb.m5, pair_idx)
    }

    pub(crate) fn new_for(pb: cmd::PbLayout, has_gtp: bool, pair_idx: u32) -> Self {
        Self::new_for_compact(pb, false, has_gtp, pair_idx)
    }

    pub(crate) fn new_for_compact(
        pb: cmd::PbLayout,
        g17p_compact: bool,
        has_gtp: bool,
        pair_idx: u32,
    ) -> Self {
        let is_m5 = pb.m5;
        let slot = u64::from(pair_idx) & 31;
        /* Compact-window layout inside [0x10_0200_0000 .. 0x10_8000_0000) on G17P HAL200
         * (32 x 32 MiB on 26.6.2, 32 x 48 MiB on 27.2 common26) and [0x10_0200_0000 ..
         * 0x11_0000_0000) on M5 HAL300 (32 x 64 MiB). */
        let cbase =
            SKSM_RENDER_COMPACT_BASE + slot * sksm_render_compact_slice(is_m5, g17p_compact);
        /* Private 42-bit arena:
         *  - M5: control rings & descriptors in canonical arena [0x81_0000_0000..0x82_0000_0000)
         *        (above Mesa's [0x60..0x80] RO shadow, aliased RO into client VMs); no USC pool
         *        of its own (`M5_RENDER_POOL_ARENA`).
         *  - G17P / T6040: 32 x 64 MiB inside Mesa's [0x70_0000_0000..0x71_0000_0000) hole at
         *        [0x70_6000_0000..0x70_e000_0000), disjoint from Compute [0x70_0400_0000..0x70_4400_0000). */
        let (ctrl_base, pool_gva) = if is_m5 {
            (0x81_0000_0000u64 + slot * 0x0800_0000, 0)
        } else {
            /* The kick rings and the 32 descriptors in the first 2 MiB, then the pool. */
            let rb = 0x70_6000_0000u64 + slot * 0x0400_0000;
            (rb, rb + 0x0020_0000)
        };
        Self {
            is_m5,
            g17p_compact,
            pb,
            has_gtp,
            cbase,
            ctrl_base,
            pool_gva,
        }
    }

    /// Bytes of the PB page list aliased into the client VM.
    #[inline]
    pub(crate) fn pb_page_bytes(&self) -> u64 {
        self.pb.page_bytes as u64
    }

    /// Render slots: descriptors, state and target records (`sksm_render_slots`).
    #[inline]
    pub(crate) fn slots(&self) -> usize {
        sksm_render_slots(self.is_m5)
    }

    /// TVB `(blocks, block bytes, GPU VA stride)`: blocks sit at `stride` intervals with unmapped
    /// guard pages between them.
    #[inline]
    pub(crate) fn tvb_geometry(&self) -> (usize, usize, u64) {
        if self.is_m5 {
            (cmd::M5_TVB_BLOCKS, 0x80000, 0x88000)
        } else {
            (48, 0x20000, 0x28000)
        }
    }

    /// Bytes of the TPC (and, when `has_gtp`, GTP slices) BO.
    #[inline]
    pub(crate) fn target_bytes(&self) -> usize {
        TpcGeometry::default_for(self.has_gtp).bytes(self.has_gtp) as usize
    }

    /// The graph's own USC pool, on G17P. An M5 render graph has none: each owner's renders get
    /// one built to their plans (`SksmRenderGraph::ensure_m5_render_pool`), as stock builds a
    /// render pool to its plan (`Context::render_pool`, g17/context.rs:1007-1050).
    #[inline]
    fn pool(&self) -> Option<SksmPoolLayout> {
        (!self.is_m5).then(|| SksmPoolLayout::new(false, true, self.pool_gva))
    }

    /// `(gva, bytes)` of `obj`. The slice holds the PB pages from its start, the per-slot state
    /// from 512 KiB, the per-slot target records from 8 MiB with the TPC object after them, and
    /// the TVB from 28 MiB on M5 (24 MiB on non-M5 GTP platforms, 16 MiB on G17P).
    pub(crate) fn range(&self, obj: RendObj) -> (u64, u64) {
        let slots = self.slots() as u64;
        let target_gva = self.cbase + 0x0080_0000;
        match obj {
            RendObj::TaKickRing => (self.ctrl_base, 0x20000),
            RendObj::FsKickRing => (self.ctrl_base + 0x0004_0000, 0x20000),
            RendObj::Descriptors => (
                self.ctrl_base + 0x0008_0000,
                slots * SKSM_RENDER_DESC_STRIDE as u64,
            ),
            RendObj::State => (
                self.cbase + 0x0008_0000,
                slots * SKSM_STATE_SLOT_STRIDE as u64,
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
                let at = if self.is_m5 {
                    0x01c0_0000
                } else if self.has_gtp {
                    0x0180_0000
                } else {
                    0x0100_0000
                };
                (self.cbase + at, ((n - 1) as u64) * stride + blk as u64)
            }
            RendObj::TargetRec => (target_gva, slots * DEFAULT_RECORD_STRIDE),
            RendObj::Tpc => (
                target_gva + slots * DEFAULT_RECORD_STRIDE,
                self.target_bytes() as u64,
            ),
            RendObj::Pool => self.pool().map_or((0, 0), |p| (p.gva, p.total as u64)),
        }
    }

    pub(crate) fn client_ranges(&self) -> [(u64, u64); SKSM_RENDER_MAPS.len()] {
        table_ranges(&SKSM_RENDER_MAPS, self.is_m5, false, |o| self.range(o))
    }

    /// Bytes of the TVB BO: its blocks back to back (the guard pages are only in the VA).
    #[inline]
    pub(crate) fn tvb_bytes(&self) -> usize {
        let (n, blk, _) = self.tvb_geometry();
        n * blk
    }

    /// Pinned bytes a render graph allocates: PB scratch and discard, TVB, TPC (and GTP
    /// slices) and, on G17P, its USC pool, all of it in the graph's bulk. The bulk holds this
    /// charge against the device memory budget, like user BOs, and gives it back when the idle
    /// shrink frees it.
    pub(crate) fn pinned_bytes(&self) -> usize {
        SKSM_PB_AUX_BYTES
            + self.tvb_bytes()
            + self.target_bytes()
            + self.pool().map_or(0, |p| p.total)
    }

    pub(crate) fn lower_ranges(&self) -> [(u64, u64); SKSM_RENDER_MAPS.len()] {
        let mut ranges = table_ranges(&SKSM_RENDER_MAPS, self.is_m5, true, |o| self.range(o));
        if self.is_m5 && self.g17p_compact {
            /* Common 26B123 / J813 firmware touches a render's metrics in context 0 (the kernel
             * lower VM) at the client's compact-window address (`InitData::bind_m5_metrics`). */
            for (slot, m) in ranges.iter_mut().zip(SKSM_RENDER_MAPS.iter()) {
                if matches!(m.obj, RendObj::Metrics) {
                    *slot = self.range(m.obj);
                }
            }
        }
        ranges
    }

    /// The lower-table ranges of the bulk, which the idle shrink unmaps before freeing it.
    pub(crate) fn bulk_lower_ranges(&self) -> [(u64, u64); SKSM_RENDER_MAPS.len()] {
        bulk_only(&SKSM_RENDER_MAPS, self.lower_ranges())
    }
}

/// Layout of an SKSM USC private-memory pool BO: driver-seeded page tables in
/// `[0, table_bytes)`, then `blocks` blocks of `blk_bytes` that the tables describe.
#[derive(Copy, Clone)]
pub(crate) struct SksmPoolLayout {
    is_m5: bool,
    is_render: bool,
    j813_forms: bool,
    g17p_regs: bool,
    gva: u64,
    /// M5: directory entries (4 KiB pages) of the board's inventory.
    dir_entries: u32,
    pub(crate) blocks: usize,
    pub(crate) blk_bytes: usize,
    pub(crate) table_bytes: usize,
    pub(crate) total: usize,
}

/* G17P pool tables: 4 KiB page list then the per-block run list. */
const G17P_POOL_PAGE_LIST_BYTES: usize = 0x20_0000;
const G17P_POOL_RUN_LIST_BYTES: usize = 0x1_0000;
const G17P_POOL_BLOCK_BYTES: usize = 0x10_0000;

impl SksmPoolLayout {
    pub(crate) fn new(is_m5: bool, is_render: bool, gva: u64) -> Self {
        if is_m5 {
            /* G17S pools use g17s_render_blocks geometry in the board's blocks; a compute pool
             * starts with the stock default of 32 MiB (eight M5 Pro blocks) and grows to its
             * queue's plans (`grow_m5_pool`). An M5 render graph has no pool of its own
             * (`SksmRenderGraph::ensure_m5_render_pool`). */
            let board = crate::chip::m5_board();
            Self::m5_with_blocks(board, is_render, gva, DEFAULT_POOL_BLOCKS)
        } else {
            let blocks = if is_render {
                SKSM_G17P_RENDER_BLOCKS
            } else {
                SKSM_G17P_COMPUTE_BLOCKS
            };
            Self::g17p_with_blocks(is_render, gva, blocks)
        }
    }

    /// A G17P pool of `blocks` 1 MiB blocks at `gva`: the page list and run list, then the
    /// blocks (stock `Pages::new`, g17/freelist.rs).
    pub(crate) const fn g17p_with_blocks(is_render: bool, gva: u64, blocks: usize) -> Self {
        let table_bytes = G17P_POOL_PAGE_LIST_BYTES + G17P_POOL_RUN_LIST_BYTES;
        Self {
            is_m5: false,
            is_render,
            j813_forms: false,
            g17p_regs: false,
            gva,
            dir_entries: 0,
            blocks,
            blk_bytes: G17P_POOL_BLOCK_BYTES,
            table_bytes,
            total: table_bytes + blocks * G17P_POOL_BLOCK_BYTES,
        }
    }

    /// An M5 (G17S) or Common 26B123 pool of `blocks` of `board`'s blocks at `gva`: the directory
    /// over the board's whole address inventory, page-aligned block/run list, then the blocks
    /// (stock `PoolGeometry::g17s`).
    pub(crate) const fn m5_with_blocks(
        board: &crate::chip::M5Board,
        is_render: bool,
        gva: u64,
        blocks: usize,
    ) -> Self {
        let dir_entries = board.dir_entries();
        let blk_bytes = board.block_bytes();
        let stride = if board.j813_forms { 0x40 } else { 8 };
        let fl_raw = blocks * stride;
        let freelist_bytes = if fl_raw == 0 {
            PAGE_SIZE
        } else {
            (fl_raw + PAGE_SIZE - 1) & !(PAGE_SIZE - 1)
        };
        let table_bytes = (dir_entries as usize) * 8 + freelist_bytes;
        Self {
            is_m5: true,
            is_render,
            j813_forms: board.j813_forms,
            g17p_regs: board.g17p_regs,
            gva,
            dir_entries,
            blocks,
            blk_bytes,
            table_bytes,
            total: table_bytes + blocks * blk_bytes,
        }
    }

    #[inline]
    const fn m5_dir_bytes(&self) -> usize {
        (self.dir_entries as usize) * 8
    }

    /// Write the pool's page tables into `mem`, fresh from the page allocator and so zero, as a
    /// fresh pool has them (`encode_tables`): only the spans that hold anything
    /// (`table_spans`), encoded in place a few KiB at a time, as stock initializes a pool's
    /// tables in its mapped backing (`Pages::from_backing`, g17/freelist.rs:391-409). It used to
    /// encode all of `[0, table_bytes)` (2 MiB and more) into a temporary: its kvmalloc tried a
    /// high-order allocation, which wakes kswapd and kcompactd when it fails, then vmalloc'd
    /// and vfree'd it, and the copy rewrote zeroes over zeroes.
    fn seed_tables(&self, mem: &PinnedPages) -> Result {
        if mem.size() < self.total {
            return Err(EINVAL);
        }
        const CHUNK: usize = 0x1000;
        let mut chunk: KVec<u8> = KVec::with_capacity(CHUNK, GFP_KERNEL)?;
        chunk.resize(CHUNK, 0, GFP_KERNEL)?;
        for (off, len) in self.table_spans() {
            let mut at = off;
            while at < off + len {
                let n = (off + len - at).min(CHUNK);
                for i in 0..n / 8 {
                    put_u64(&mut chunk, i * 8, self.table_qword(at / 8 + i));
                }
                mem.write(at, &chunk[..n])?;
                at += n;
            }
        }
        Ok(())
    }

    /// `seed_tables` for a pool another owner used, which may have written anywhere in its
    /// tables: zeroed first, page by page.
    fn reseed_tables(&self, mem: &PinnedPages) -> Result {
        if mem.size() < self.total {
            return Err(EINVAL);
        }
        mem.zero(0, self.table_bytes)?;
        self.seed_tables(mem)
    }

    /// The byte ranges `(offset, length)` of the tables that hold anything in a fresh pool; the
    /// rest is zero. G17P: the page list's entries for `blocks` blocks, and their run list rows;
    /// M5: the directory's entries for the blocks, and the freelist page's.
    pub(crate) fn table_spans(&self) -> [(usize, usize); 2] {
        if self.blocks == 0 {
            return [(0, 0); 2];
        }
        if self.is_m5 {
            let pages_per_blk = self.blk_bytes / 0x1000;
            let fl_span = if self.j813_forms {
                (self.blocks - 1) * 0x40 + 8
            } else {
                self.blocks * 8
            };
            [
                (0, self.blocks * pages_per_blk * 8),
                (self.m5_dir_bytes(), fl_span),
            ]
        } else {
            let run_stride = if self.is_render { 0x40 } else { 8 };
            [
                (0, self.blocks * 0x100 * 8),
                (
                    G17P_POOL_PAGE_LIST_BYTES,
                    (self.blocks - 1) * run_stride + 8,
                ),
            ]
        }
    }

    /// Qword `q` of the pool's tables as a fresh pool has them (`encode_tables`).
    pub(crate) fn table_qword(&self, q: usize) -> u64 {
        let blocks_gva = self.gva + self.table_bytes as u64;
        let bva = |blk: usize| blocks_gva + (blk as u64) * (self.blk_bytes as u64);
        if self.is_m5 {
            let pages_per_blk = self.blk_bytes / 0x1000;
            let dir_q = self.m5_dir_bytes() / 8;
            if pages_per_blk != 0 && q < self.blocks * pages_per_blk {
                return bva(q / pages_per_blk) + ((q % pages_per_blk) as u64) * 0x1000;
            }
            if self.j813_forms {
                if q >= dir_q && (q - dir_q) % 8 == 0 && (q - dir_q) / 8 < self.blocks {
                    let run_pages = (self.blk_bytes as u64) >> 12;
                    return bva((q - dir_q) / 8) | (run_pages << 52);
                }
            } else if q >= dir_q && q < dir_q + self.blocks {
                return bva(q - dir_q);
            }
            0
        } else {
            if q < self.blocks * 0x100 {
                return bva(q / 0x100) + ((q % 0x100) as u64) * 0x1000;
            }
            let run_q = G17P_POOL_PAGE_LIST_BYTES / 8;
            let stride_q = if self.is_render { 0x40 / 8 } else { 1 };
            if q >= run_q && (q - run_q) % stride_q == 0 && (q - run_q) / stride_q < self.blocks {
                let b = bva((q - run_q) / stride_q);
                return (b & 0x0000_ffff_ffff_f000) | (0x100u64 << 52);
            }
            0
        }
    }

    /// Encode the pool's page tables into `buf` (`table_bytes` long): the reference
    /// `table_qword` and `table_spans` are checked against.
    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn encode_tables(&self, buf: &mut [u8]) {
        let buf = &mut buf[..self.table_bytes];
        buf.fill(0);
        let blocks_gva = self.gva + self.table_bytes as u64;
        if self.is_m5 {
            /* Per-page directory, then the freelist page: packed 8-byte raw block VAs on G17S,
             * or 0x40-byte run-list slots with `(blk_bytes >> 12) << 52` on `j813_forms`. */
            let dir_bytes = self.m5_dir_bytes();
            let pages_per_blk = self.blk_bytes / 0x1000;
            let run_pages = (self.blk_bytes as u64) >> 12;
            for blk in 0..self.blocks {
                let bva = blocks_gva + (blk as u64) * (self.blk_bytes as u64);
                if self.j813_forms {
                    put_u64(buf, dir_bytes + blk * 0x40, bva | (run_pages << 52));
                } else {
                    put_u64(buf, dir_bytes + blk * 8, bva);
                }
                for pg in 0..pages_per_blk {
                    put_u64(
                        buf,
                        (blk * pages_per_blk + pg) * 8,
                        bva + (pg as u64) * 0x1000,
                    );
                }
            }
        } else {
            /* Render RunLayout::Render uses a 0x40-byte (8-qword) run stride, compute 8 bytes. */
            let run_stride = if self.is_render { 0x40 } else { 8 };
            for blk in 0..self.blocks {
                let bva = blocks_gva + (blk as u64) * (self.blk_bytes as u64);
                let run = (bva & 0x0000_ffff_ffff_f000) | (0x100u64 << 52);
                put_u64(buf, G17P_POOL_PAGE_LIST_BYTES + blk * run_stride, run);
                for pg in 0..0x100usize {
                    put_u64(buf, (blk * 0x100 + pg) * 8, bva + (pg as u64) * 0x1000);
                }
            }
        }
    }

    /// M5: encode the free-list control header (0x100 B) of this pool in firmware slot
    /// `fl_slot`, with its firmware-completed counter (`pool::COMPLETED`, +0x74) set to
    /// `completed` (little endian), and its page-pool row, both as a fresh pool over the tables
    /// `encode_tables` writes has them (stock `g17/fw/m5/pool.rs` `encode_g17s_render_state`,
    /// `encode_g17s_compute_state`, `initial_uma_descriptor`). Firmware's allocation cursors
    /// and counts in either start over.
    pub(crate) fn encode_m5_freelist(
        &self,
        fl_slot: u32,
        state_va: u64,
        completed: [u8; 8],
        ctrl: &mut [u8],
        row: &mut [u8; 0x40],
    ) {
        let freelist_gva = self.gva + self.m5_dir_bytes() as u64;
        if self.j813_forms {
            cmd::encode_sksm_freelist_j813(
                ctrl,
                fl_slot,
                self.gva,
                freelist_gva,
                state_va,
                self.blocks as u32,
                self.dir_entries,
                self.blk_bytes,
                self.is_render,
            );
            ctrl[0x54..0x5c].copy_from_slice(&completed);
        } else {
            cmd::encode_sksm_freelist_m5(
                ctrl,
                fl_slot,
                self.gva,
                freelist_gva,
                state_va,
                self.blocks as u32,
                self.dir_entries,
                self.blk_bytes,
                PAGE_SIZE,
                self.is_render,
            );
            ctrl[0x74..0x7c].copy_from_slice(&completed);
        }
        if self.g17p_regs {
            cmd::encode_sksm_page_pool_g17p_m5(
                row,
                self.gva,
                self.blocks,
                self.dir_entries,
                self.blk_bytes,
            );
        } else {
            cmd::encode_sksm_page_pool_m5(
                row,
                self.gva,
                freelist_gva,
                self.blocks,
                self.dir_entries,
                self.blk_bytes,
            );
        }
    }

    /// Encode the pool's FreeList control/state and install it in firmware slot `fl_slot`.
    fn install(&self, fw: &Firmware, fl_slot: u32, fl_ctrl: &FwObj, fl_state: &FwObj) {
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
                    cs,
                    ss,
                    fl_slot,
                    self.gva,
                    self.gva + G17P_POOL_PAGE_LIST_BYTES as u64,
                    fl_state.gpu_va,
                    self.blocks as u32,
                    self.is_render,
                );
            }
            fl_ctrl.clean_range(0, 0x80);
            fl_state.clean_range(0, 0x40);
            fw.sksm_install_page_pool_g17p(fl_slot, self.gva, self.blocks);
        }
    }

    /// M5: point a free-list control already in use at this pool and install the pool in the
    /// same page-pool row (stock `ComputePool::initialize_control` and `install_compute_pool`),
    /// keeping the control's firmware-completed counter (`pool::COMPLETED`, +0x74) and the
    /// free-list state, as stock `write_pages` does when a compute pool's backing changes.
    fn reinstall_m5(&self, fw: &Firmware, fl_slot: u32, fl_ctrl: &FwObj, fl_state: &FwObj) {
        let mut completed = [0u8; 8];
        let comp_off = if self.j813_forms { 0x54 } else { 0x74 };
        fl_ctrl.sync_for_cpu(0x40, 64);
        // SAFETY: `fl_ctrl` is a 16 KiB coherent DMA page; `comp_off + 8` is inside its first 0x100.
        unsafe {
            core::ptr::copy_nonoverlapping(fl_ctrl.cpu.add(comp_off), completed.as_mut_ptr(), 8);
        }
        self.reinstall_m5_completed(fw, fl_slot, fl_ctrl, fl_state, completed);
    }

    /// As `reinstall_m5`, with the control's firmware-completed counter set to `completed`
    /// (little endian) and the free-list state kept.
    fn reinstall_m5_completed(
        &self,
        fw: &Firmware,
        fl_slot: u32,
        fl_ctrl: &FwObj,
        fl_state: &FwObj,
        completed: [u8; 8],
    ) {
        let mut row = [0u8; 0x40];
        // SAFETY: `fl_ctrl` is a 16 KiB coherent DMA page; only its first 0x100 bytes are used.
        unsafe {
            let cs = core::slice::from_raw_parts_mut(fl_ctrl.cpu, 0x100);
            self.encode_m5_freelist(fl_slot, fl_state.gpu_va, completed, cs, &mut row);
        }
        fl_ctrl.clean_range(0, 0x100);
        fw.sksm_install_page_pool_m5(fl_slot, &row);
    }

    /// G17P: point a free-list control already in use at this pool and install the pool in the
    /// same page-pool row, keeping the control's firmware-completed counter (+0x54) and the
    /// free-list state, as stock `write_pages` does when a compute pool's backing changes
    /// (`ComputePool::initialize_control`, g17/freelist.rs:1190-1220, 1279-1285).
    fn reinstall_g17p(&self, fw: &Firmware, fl_slot: u32, fl_ctrl: &FwObj, fl_state: &FwObj) {
        let mut completed = [0u8; 8];
        fl_ctrl.sync_for_cpu(0x40, 64);
        // SAFETY: `fl_ctrl` is a 16 KiB coherent DMA page; `0x54 + 8` is inside its first 0x80.
        unsafe {
            core::ptr::copy_nonoverlapping(fl_ctrl.cpu.add(0x54), completed.as_mut_ptr(), 8);
        }
        self.reinstall_g17p_completed(fw, fl_slot, fl_ctrl, fl_state, completed);
    }

    /// As `reinstall_g17p`, with the control's firmware-completed counter (+0x54) set to
    /// `completed` (little endian) and the free-list state kept.
    fn reinstall_g17p_completed(
        &self,
        fw: &Firmware,
        fl_slot: u32,
        fl_ctrl: &FwObj,
        fl_state: &FwObj,
        completed: [u8; 8],
    ) {
        let mut state = [0u8; 0x40];
        // SAFETY: `fl_ctrl` is a 16 KiB coherent DMA page; `0x54 + 8` is inside its first 0x80.
        unsafe {
            let cs = core::slice::from_raw_parts_mut(fl_ctrl.cpu, 0x80);
            cmd::encode_sksm_freelist_g17p(
                cs,
                &mut state,
                fl_slot,
                self.gva,
                self.gva + G17P_POOL_PAGE_LIST_BYTES as u64,
                fl_state.gpu_va,
                self.blocks as u32,
                self.is_render,
            );
            cs[0x54..0x5c].copy_from_slice(&completed);
        }
        fl_ctrl.clean_range(0, 0x80);
        fw.sksm_install_page_pool_g17p(fl_slot, self.gva, self.blocks);
    }
}

/// The SKSM compute graph of one compute QID: its retained set and its bulk.
///
/// The retained set is every object firmware's install of the QID names, directly or through the
/// queue record, and the queue state pages its descriptors name: the kick ring and descriptors,
/// `graph` (QueueRecord, PointerBlocks, JobList, item ring), the support (stamp) page, the
/// configuration and announcement records, the preemption, usage and operand pages, the G17P
/// queue context, and the free-list control and state; the record also names the queue's context
/// (`SksmContext`), which the graph holds while the record names it. It stays allocated, at the same addresses and
/// with its content, for the device's lifetime once created: stock keeps an installed compute
/// queue's graph, kick ring and state pages (`g17/queue/compute.rs` `Queue`, `clear_client_state`;
/// `g17/kick.rs` `Queue`, "An installed queue's permanent ring"), the scheduler page and work
/// storage its record names after its owner exits (`retained_owner`; `g17/context.rs`
/// `retain_firmware_pages`), and the free-list control and state its record names until
/// processor stop (`g17/freelist.rs` `ComputePool`).
///
/// The bulk is the USC pool (`SksmComputeBulk`). The idle shrink frees it once the queue's free
/// list was released, as stock gives an idle queue's pool pages back (`ComputePool::take_pages`),
/// and the next checkout re-creates it (`restore_bulk`).
pub(crate) struct SksmComputeGraph {
    fw: Arc<Firmware>,
    /// The retained firmware objects' charge against the device memory budget
    /// (`charge_retained`), held while the graph is pooled or quarantined too.
    _retained_charge: gem::MemReservation,
    pub(crate) qid: u32,
    is_m5: bool,
    is_v26b123: bool,
    registered: Option<u8>,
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
    /// M5: the record slots' QueueConfigs (`sksm_comp_cfg_at`), mapped firmware-cached; None on
    /// G17P, whose configurations stay in `records`.
    cfg_records: Option<FwObj>,
    /// M5: each record slot's `[start, end]` ticks, 16 bytes a slot, mapped writable by the GPU
    /// as well as firmware (stock `m5_timestamps`, g17/queue/compute.rs:324-327). Ticks in the
    /// firmware-only records stay zero on M5.
    m5_ticks: Option<FwObj>,
    /// The context the queue record names: its scheduler page and work storage (`set_context`),
    /// and the one firmware may still have the queue bound to.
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
    /// The USC pool, `None` once the idle shrink freed it.
    bulk: Option<SksmComputeBulk>,
    /// Whether the pool may go to the next VM as it is (`BulkScrub::usable`).
    bulk_scrub: BulkScrub,
    pool_gva: u64,
    pool_bytes: usize,
    /// M5: the pool a plan grew the queue to, in place of the default pool above.
    grown_pool: Option<GrownPool>,
    fl_slot: u32,
    fl_gen: u64,
    /// A compute kick ran since the pool in use was installed, so firmware has seen its free list.
    pool_used: bool,
    item_prod: u32,
    desc_slots: usize,
    rec_item_end: [Option<u32>; SKSM_COMP_REC_SLOTS],
    desc_item_end: [Option<u32>; SKSM_COMP_DESC_SLOTS],
    last_target_stamp: Option<u32>,
    submitted: u64,
    /// Since when (ns) a command has waited for a WorkNode (`claim_sksm_wn`).
    wn_since: Option<u64>,
    /// Since when (ns) a command has waited for room on a full work ring (`Queue::await_fw`).
    room_since: Option<u64>,
    m5_installed: bool,
    /// The item producer an M5 install was published up to, the reset generation it was
    /// published in and when (ns, `shim::timer_ns`), until firmware consumed it
    /// (`Queue::install_m5_compute`).
    m5_install_end: Option<(u32, u64, u64)>,
    /// Since when (ns) a command has waited for a slot it reuses (`slot_consumed`), for the
    /// wait's bound (`Queue::await_consumed`).
    consume_since: Option<u64>,
    /// The profile the queue record holds (`set_policy`).
    policy: SksmPolicy,
    /// The process the queue record and QueueConfigs name (`set_owner`).
    owner_pid: u32,
    /// G17P: the outer work rings (one bit per priority class) the queue was published on; its
    /// first work slot on a ring is marked first (stock g17/queue/compute/activation.rs).
    started: u8,
    /// Whether the next kick names this QID's previous kick as its parent.
    kick_parent: KickParent,
    kill_cookie: u64,
    quarantine_rgen: u64,
    pinned_vm: Option<Arc<Vm>>,
    /// While quarantined: the claim of the file whose queue left the graph there.
    quarantine_claim: Option<QuotaClaim>,
    /// Firmware did not take the quarantined graph's FreeListRelease: it stays in the quarantine
    /// until firmware stops (`leave_quarantine`).
    pub(crate) held_until_stop: bool,
}

/// The bulk of an SKSM compute graph: its USC pool at the QID's fixed GPU VA, with the device
/// memory charge for it. The scrub worker's job holds the pool too while it zeroes it.
struct SksmComputeBulk {
    pool: Arc<PinnedPages>,
    /// `SksmComputeLayout::pinned_bytes` held against the device memory budget.
    _charge: gem::MemReservation,
}

/// Count a graph's retained firmware objects in the device's ledger, once their sizes are known:
/// kernel objects, counted towards the device's limit and never refused (`gem::Ledger`).
fn charge_retained(
    ddev: &AuroraDrmDevice<kernel::drm::Registered>,
    objs: &[&FwObj],
    extras: &[Option<&FwObj>],
) -> gem::MemReservation {
    let bytes = retained_bytes(
        objs.iter().map(|o| o.size),
        extras.iter().map(|o| o.map(|o| o.size)),
    );
    ddev.registration_data_with(|reg| gem::MemReservation::kernel(&reg.ledger, bytes))
}

/// Bytes `charge_retained` charges: every object's, and each extra object a graph has.
pub(crate) fn retained_bytes(
    objs: impl Iterator<Item = usize>,
    extras: impl Iterator<Item = Option<usize>>,
) -> u64 {
    objs.chain(extras.flatten()).map(|size| size as u64).sum()
}

/// The words a context gives the WorkNodes of its work storage (`Vm::claim_sksm_wn`): one
/// sequence, `0x40, 0x41, ...` (generation 1 on, where stock and macOS start), for every graph of
/// the queue, as stock's context allocates its work states (`WorkStates::next`,
/// g17/context/identity.rs:30-81). A queue's compute and render graphs share the storage
/// (`SksmContext`): a sequence of each graph's own gives a node a word it already had, or an older
/// one, whenever one graph's sequence trails the other's. Claims of one context come under its
/// queue's lock.
pub(crate) struct WnWords {
    next: core::sync::atomic::AtomicU32,
}

impl WnWords {
    pub(crate) const fn new() -> Self {
        Self {
            next: core::sync::atomic::AtomicU32::new(0x40),
        }
    }

    /// Claim a WorkNode with `claim` from the context's next word on, advancing it past the words
    /// `claim` looked at (`WnTable::claim`).
    pub(crate) fn claim_with(
        &self,
        claim: impl FnOnce(&mut u32) -> Option<(usize, u32)>,
    ) -> Option<(usize, u32)> {
        let mut next = self.next.load(Ordering::Relaxed);
        let claimed = claim(&mut next);
        self.next.store(next, Ordering::Relaxed);
        claimed
    }
}

/// The context a graph's queue records name, and the one firmware may still have the queue bound
/// to. A pooled graph a new owner checks out names the new context at once (`set_context`), but
/// firmware moves the queue only when it consumes a configuration naming it: an M5 install, or the
/// new owner's first kick, which binds the page on G17P (`consumed`). Firmware reads the scheduler
/// page of the context it had while it moves the queue, so that context stays allocated and mapped
/// until then, as stock keeps a reused queue's previous context (`previous`, `retained_owner`,
/// g17/queue/compute.rs:2290-2330, 2355-2370).
pub(crate) struct ContextBinding<T> {
    current: T,
    bound: Option<T>,
}

impl<T> ContextBinding<T> {
    pub(crate) fn new(current: T) -> Self {
        Self {
            current,
            bound: None,
        }
    }

    /// Name `ctx`. Returns a context that can go now: one firmware never had the queue bound to.
    pub(crate) fn rebind(&mut self, ctx: T) -> Option<T> {
        let old = core::mem::replace(&mut self.current, ctx);
        if self.bound.is_none() {
            self.bound = Some(old);
            None
        } else {
            Some(old)
        }
    }

    /// Firmware consumed a configuration naming the current context: the one it had can go.
    pub(crate) fn consumed(&mut self) -> Option<T> {
        self.bound.take()
    }

    pub(crate) fn current(&self) -> &T {
        &self.current
    }
}

impl<T> core::ops::Deref for ContextBinding<T> {
    type Target = T;

    fn deref(&self) -> &T {
        &self.current
    }
}

impl ContextBinding<Arc<SksmContext>> {
    // Until firmware consumes a rebind it can still name the previous context.
    pub(crate) fn note_retained(&self) {
        self.current.mark.note_retained();
        if let Some(ctx) = &self.bound {
            ctx.mark.note_retained();
        }
    }

    pub(crate) fn poison(&self) {
        self.current.poison();
        if let Some(ctx) = &self.bound {
            ctx.poison();
        }
    }

    fn release_freelist(&self, generation: u64, slot: u32) -> bool {
        let released = self.current.fw.sksm_release_freelist(generation, slot);
        if !released {
            self.poison();
        }
        released
    }
}

/// A scheduler release only covers records that end with their owner. A pooled
/// record can name this page longer, so it always needs a new fence at last drop.
pub(crate) struct CtxReturnMark(AtomicU64);

impl CtxReturnMark {
    const UNSEEN: u64 = 0;
    const STRICT: u64 = u64::MAX - 1;
    const RETAINED: u64 = u64::MAX;

    pub(crate) fn new() -> Self {
        Self(AtomicU64::new(Self::UNSEEN))
    }

    pub(crate) fn expose(&self) {
        let _ = self.0.compare_exchange(
            Self::UNSEEN,
            Self::STRICT,
            Ordering::AcqRel,
            Ordering::Acquire,
        );
    }

    pub(crate) fn note_retained(&self) {
        self.0.store(Self::RETAINED, Ordering::Release);
    }

    pub(crate) fn note_released(&self, witnessed: u64) {
        let _ = self.0.compare_exchange(
            Self::STRICT,
            witnessed.clamp(1, Self::STRICT - 1),
            Ordering::AcqRel,
            Ordering::Acquire,
        );
    }

    pub(crate) fn fence(&self, strict: impl FnOnce() -> u64) -> u64 {
        match self.0.load(Ordering::Acquire) {
            Self::STRICT | Self::RETAINED => strict(),
            witnessed => witnessed,
        }
    }
}

/// The firmware context of an SKSM queue: one scheduler page and work storage that every graph
/// of the queue names, as stock's `Context` holds them for all its queues (g17/context.rs:
/// 329-550). A graph holds the context its queue records name: checked out, pooled after its
/// queue went, or quarantined (stock's retained records keep their context's pages, `FirmwarePages`,
/// g17/context.rs:256-275).
///
/// The object is laid out as each graph's was:
///  +0x0000: Scheduler (16 KiB)
///  +0x4000 + wn_idx*0x100: dynamically leased WorkNode (0xc8 B, indices 0..63)
///  +0x8100: WorkHead
///  +0x8200 + wn_idx*0x40: per-node submitted u32 counter (own 64 B cell)
#[pin_data(PinnedDrop)]
pub(crate) struct SksmContext {
    fw: Arc<Firmware>,
    page: FwObj,
    mark: CtxReturnMark,
    poisoned: AtomicBool,
    _charge: gem::MemReservation,
    /// The QIDs whose queue records named the page (`KilledSchedPages`).
    qids: [core::sync::atomic::AtomicU64; 2],
    /// The QoS ID every graph's QueueConfigs, kicks and QoS rows name (`SksmQos::acquire_id`),
    /// held while the context lives, as stock's context and retained records hold its lease
    /// (`QosLease`, g17/context.rs:104-155).
    qos_id: u8,
    /// Serializes watchdog and teardown ContextKill / scheduler-state release against
    /// `kill_cookie` and `released` so teardown never observes an uncommitted watchdog cookie,
    /// `sksm_release_scheduler_state()` never races `watchdog_kill()`, and a context is killed
    /// at most once.
    #[pin]
    kill_lock: Mutex<()>,
    /// The cookie of the context's `ContextKill`, 0 before: a context is killed at most once.
    kill_cookie: core::sync::atomic::AtomicU64,
    /// Firmware scheduler state was cleanly released (`release_scheduler_state`): watchdog must
    /// not post `ContextKill` afterwards.
    released: AtomicBool,
    /// A graph published work naming the context: firmware has scheduling state of it, which
    /// the queue releases at its end (`Queue::release_context`).
    published: core::sync::atomic::AtomicBool,
    /// The words of the WorkNodes in the work storage, for every graph of the queue.
    wn_words: WnWords,
}

impl SksmContext {
    /// A fresh context, its scheduler page and WorkHead seeded, counted in the device's ledger.
    fn new(
        ddev: &AuroraDrmDevice<kernel::drm::Registered>,
        fw: &Arc<Firmware>,
    ) -> Result<Arc<Self>> {
        let mut page = fw.alloc_sksm_context_page_nosync()?;
        /* Never the page of a killed context firmware still has for one of its QIDs: their
         * commands would retire unexecuted (`KilledSchedPages`, which keeps that page allocated). */
        if fw.is_killed_sched_page(page.gpu_va) {
            page.set_cached_return(0, true);
            return Err(EBUSY);
        }
        /* A kernel object: counted, never refused (`gem::Ledger`). */
        let charge = ddev.registration_data_with(|reg| {
            gem::MemReservation::kernel(&reg.ledger, page.size as u64)
        });
        let qos_id = fw.sksm_qos_acquire_id().ok_or(EBUSY)?;
        // SAFETY: `page` is 48 KiB of zeroed WriteCombined DMA memory.
        unsafe { seed_sksm_ctx_state_wc(page.cpu, page.gpu_va) };
        /* Firmware reaches the page through a graph checked out without a build, which does not
         * sync the tables: sync them here, once. */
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
                    core::sync::atomic::AtomicU64::new(0),
                    core::sync::atomic::AtomicU64::new(0),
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

    /// The scheduler page queue records, configurations and kicks name.
    pub(crate) fn scheduler_va(&self) -> u64 {
        self.page.gpu_va
    }

    /// The object's GPU address: its scheduler page, then the work storage at fixed offsets.
    fn va(&self) -> u64 {
        self.page.gpu_va
    }

    /// The work list head queue records name.
    fn work_head_va(&self) -> u64 {
        self.page.gpu_va + 0x8100
    }

    /// The words of the WorkNodes in the work storage (`claim_sksm_wn`).
    fn wn_words(&self) -> &WnWords {
        &self.wn_words
    }

    /// The context's QoS ID.
    fn qos_id(&self) -> u32 {
        u32::from(self.qos_id)
    }

    /// The object's CPU address (WriteCombined, 0xc000 bytes).
    fn cpu(&self) -> *mut u8 {
        self.page.cpu
    }

    /// Queue `qid`'s record names the page.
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

    /// Kill the context, once, with `cookie` (`ContextKill`, naming its scheduler page, as stock's
    /// does, g17/runtime/compute_exit.rs:414): every queue of it stops. Returns the cookie the
    /// context was killed with, an earlier one if it was killed already, or 0 when it was not and
    /// `post` is false. The kill is published now or held while other contexts' work runs
    /// (`Firmware::kill_or_hold`; `failed`: the context's compute failed). A kill firmware may
    /// not have taken yet still counts, so the page is kept.
    fn kill(self: &Arc<Self>, cookie: u64, post: bool, failed: bool) -> u64 {
        let _guard = self.kill_lock.lock();
        if self.released.load(Ordering::Acquire) {
            return 0;
        }
        self.poison();
        let held = self.kill_cookie.load(Ordering::Acquire);
        if held != 0 || !post {
            return held;
        }
        self.kill_cookie.store(cookie, Ordering::Release);
        self.fw.kill_or_hold(self, cookie, failed);
        cookie
    }

    /// Post a watchdog `ContextKill` for this context if it has not already been killed or
    /// released. Publishes `kill_cookie` only after `sksm_context_kill()` is accepted so
    /// concurrent `Queue::drop` never adopts an unposted cookie. Returns `None` if already
    /// killed or released.
    pub(crate) fn watchdog_kill(&self, cookie: u64) -> Option<bool> {
        let _guard = self.kill_lock.lock();
        if self.kill_cookie.load(Ordering::Acquire) != 0 || self.released.load(Ordering::Acquire) {
            return None;
        }
        let killed = self.fw.sksm_context_kill(self.scheduler_va(), cookie);
        if killed {
            self.poison();
            self.kill_cookie.store(cookie, Ordering::Release);
        }
        Some(killed)
    }

    /// Release firmware scheduler state for this drained context under `kill_lock`, serialized
    /// against `watchdog_kill()`. Falls back to `kill_or_hold()` under the same lock if firmware
    /// refuses the release.
    fn release_scheduler_state(self: &Arc<Self>, fallback_cookie: u64) {
        let _guard = self.kill_lock.lock();
        if self.kill_cookie.load(Ordering::Acquire) != 0 || self.released.load(Ordering::Acquire) {
            return;
        }
        if self
            .fw
            .sksm_release_scheduler_state(self.cpu(), self.scheduler_va())
        {
            self.released.store(true, Ordering::Release);
            self.mark.note_released(self.fw.sksm_control_witnessed());
        } else {
            self.poison();
            self.kill_cookie.store(fallback_cookie, Ordering::Release);
            self.fw.kill_or_hold(self, fallback_cookie, false);
        }
    }

    fn note_published(&self) {
        self.mark.expose();
        self.published.store(true, Ordering::Relaxed);
    }

    pub(crate) fn poison(&self) {
        self.poisoned.store(true, Ordering::Release);
    }

    fn poisoned(&self) -> bool {
        self.poisoned.load(Ordering::Acquire)
    }

    fn killed(&self) -> bool {
        self.kill_cookie.load(Ordering::Acquire) != 0
    }
}

#[pinned_drop]
impl PinnedDrop for SksmContext {
    /// A killed context's page stays allocated, under the QIDs that named it, until each is bound
    /// elsewhere (`KilledSchedPages`).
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
    /// Charge, allocate and seed the bulk of the graph laid out at `lay`, for `create` and
    /// `restore_bulk` alike.
    fn new(
        ddev: &AuroraDrmDevice<kernel::drm::Registered>,
        lay: &SksmComputeLayout,
    ) -> Result<Self> {
        /* A kernel object: counted towards the device's limit, never refused (`gem::Ledger`). */
        let charge = ddev.registration_data_with(|reg| {
            gem::MemReservation::kernel(&reg.ledger, lay.pinned_bytes() as u64)
        });
        /* USC private-memory pool (pinned pages) with seeded page tables */
        let bound_dev: &Device<Bound> = ddev.as_ref().as_ref();
        let pool = lay.pool();
        let mem = Arc::new(
            PinnedPages::new(bound_dev.as_raw(), pool.total)?,
            GFP_KERNEL,
        )?;
        pool.seed_tables(&mem)?;
        Ok(Self {
            pool: mem,
            _charge: charge,
        })
    }
}

/// Whether an SKSM compute queue's next kick names the QID's previous kick as its parent, as
/// drm/asahi's G17 `KickQueue::previous` decides: a compute queue without a previous kick it
/// may depend on names timestamp 0.
#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(crate) struct KickParent {
    previous: bool,
}

impl KickParent {
    /// A freshly created graph: the QID's previous kick, if any, belonged to an earlier graph
    /// whose context may have been killed, and its entry is not in this graph's kick ring.
    pub(crate) const fn none() -> Self {
        Self { previous: false }
    }

    /// Parent of the next kick, given the QID's previous kick timestamp `prev_ts`. Every later
    /// kick names its predecessor until `clear`.
    pub(crate) fn take(&mut self, prev_ts: u64) -> u64 {
        let parent = if self.previous { prev_ts } else { 0 };
        self.previous = true;
        parent
    }

    /// Forget the previous kick (stock `clear_parent_after_recovery`): after a GPU recovery it
    /// was killed and never completes; after a G17P owner change its kick ring entry and
    /// descriptor were zeroed.
    pub(crate) fn clear(&mut self) {
        self.previous = false;
    }
}

/// What a pooled SKSM graph's bulk may hold, for the scrub that keeps one VM's data from the
/// next (`bind_vm`): a compute pool's blocks hold its work's stack and scratch memory, and its
/// tables are client-writable. The default, a bulk a VM may have written, is scrubbed.
///
/// A bulk given back is scrubbed by the scrub worker (`Firmware::run_sksm_scrub`), off any KICK
/// and off the give-back. A checkout maps a bulk as it is only when no VM wrote it since it was
/// allocated or scrubbed (`usable`); it replaces any other with a fresh one rather than wait for
/// the worker, so a dirty bulk never reaches another VM.
#[derive(Copy, Clone, Default)]
pub(crate) struct BulkScrub {
    state: BulkState,
    /// Counts the bulks the graph has had, so that a scrub which ends after its bulk was freed
    /// or replaced changes nothing (`finish`).
    gen: u32,
}

#[derive(Copy, Clone, Default)]
enum BulkState {
    /// A VM mapped it, so its work may have written it.
    #[default]
    Dirty,
    /// The scrub worker is zeroing it (`BulkScrubJob`).
    Scrubbing,
    /// The scrub worker zeroed it, and no VM mapped it since.
    Scrubbed,
    /// The scrub worker could not zero it. It does not try again: a checkout replaces it.
    Failed,
    /// Fresh from its allocation (`restore_bulk`): zero pages, seeded pool tables, and no VM
    /// mapped it since.
    Fresh,
}

impl BulkScrub {
    /// A new bulk, fresh from its allocation (`restore_bulk`).
    pub(crate) fn fresh(&mut self) {
        self.gen = self.gen.wrapping_add(1);
        self.state = BulkState::Fresh;
    }

    /// The bulk was freed (`free_bulk`): a scrub still running on it changes nothing.
    pub(crate) fn dropped(&mut self) {
        self.gen = self.gen.wrapping_add(1);
        self.state = BulkState::Dirty;
    }

    /// A VM maps the bulk (`create`, `bind_vm`): its work can write it from then on.
    pub(crate) fn mapped(&mut self) {
        self.state = BulkState::Dirty;
    }

    /// Whether the scrub worker has a scrub to start.
    pub(crate) const fn pending(&self) -> bool {
        matches!(self.state, BulkState::Dirty)
    }

    /// The scrub worker starts zeroing a dirty bulk: the bulk's generation, for `finish`.
    pub(crate) fn begin(&mut self) -> Option<u32> {
        if !self.pending() {
            return None;
        }
        self.state = BulkState::Scrubbing;
        Some(self.gen)
    }

    /// The scrub of generation `gen` ended, having zeroed everything (`ok`) or not. One whose
    /// bulk was freed or replaced, or mapped again, meanwhile changes nothing.
    pub(crate) fn finish(&mut self, gen: u32, ok: bool) {
        if matches!(self.state, BulkState::Scrubbing) && self.gen == gen {
            self.state = if ok {
                BulkState::Scrubbed
            } else {
                BulkState::Failed
            };
        }
    }

    /// Whether the next VM may map the bulk as it is, with no scrub first.
    pub(crate) const fn usable(&self) -> bool {
        matches!(self.state, BulkState::Scrubbed | BulkState::Fresh)
    }
}

/// The scrub of a pooled compute graph's pool that the scrub worker runs outside the pool lock,
/// through its own reference to the pool's pages (`Firmware::run_sksm_scrub`). A checkout that
/// takes the graph meanwhile replaces the pool rather than wait (`BulkScrub`); the job's
/// reference keeps the old pages until it ends, and its end then changes nothing.
pub(crate) struct BulkScrubJob {
    gen: u32,
    mem: Arc<PinnedPages>,
    pool: SksmPoolLayout,
    /// Bytes of the pool, tables included.
    pool_bytes: usize,
}

impl BulkScrubJob {
    /// The generation of the bulk this job scrubs (`BulkScrub::finish`).
    pub(crate) fn gen(&self) -> u32 {
        self.gen
    }

    /// Zero the pool's blocks, then its tables, and seed them again as `create` leaves them.
    pub(crate) fn run(&self) -> Result {
        let data = self.pool_bytes.saturating_sub(self.pool.table_bytes);
        self.mem.zero(self.pool.table_bytes, data)?;
        self.pool.reseed_tables(&self.mem)?;
        shim::dsb_sy();
        Ok(())
    }
}

/// Free a graph's `bulk` after `unmap` removed its pages from the firmware lower table, with the
/// TLBI (the graph is unbound from every client VM already), as stock frees a pool's backing only
/// once nothing maps it (`ComputePool::take_pages`, g17/freelist.rs:1254-1257). Its pinned pages
/// go back then, or once a scrub job that still holds them ends (`BulkScrubJob`).
pub(crate) fn release_after_unmap<B>(unmap: impl FnOnce(), bulk: B) {
    unmap();
    drop(bulk);
}

/// Zero a whole firmware object and write it back to memory.
fn zero_fw_obj(obj: &FwObj) {
    zero_fw_obj_except(obj, 0, 0);
}

/// Zero a firmware object except `[keep_off, keep_off + keep_len)` and write it back.
fn zero_fw_obj_except(obj: &FwObj, keep_off: usize, keep_len: usize) {
    if obj.cpu.is_null() || obj.size == 0 {
        return;
    }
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
        } else {
            cmd::encode_sksm_pointer_block(block);
        }
    }
}

enum RenderProducers {
    Fragment,
    Tiling,
    Both,
}

/// Byte offset of the KickEntry for kick timestamp `ts` in a 256-entry kick ring.
#[inline]
fn kick_entry_off(ts: u64) -> usize {
    ((ts & 0xff) as usize) * 0x200
}

/// Wrap-safe check whether firmware's item-ring `done` cursor has passed `end`
/// given the host's current `prod` cursor modulo `SKSM_ITEM_RING_ENTRIES`.
#[inline]
pub(crate) fn sksm_item_consumed(prod: u32, done: u32, end: u32) -> bool {
    let count = SKSM_ITEM_RING_ENTRIES;
    let p = prod % count;
    let c = done % count;
    let unconsumed = (p + count - c) % count;
    let following = (p + count - (end % count)) % count;
    unconsumed <= following
}

/// A `WorkNode` index claimed in its VM for one kick (`claim_sksm_wn`), before the kick gate. It
/// goes back on drop unless the kick, having committed its stamp, records it in its graph (`keep`).
struct WnClaim<'a> {
    vm: &'a Vm,
    idx: usize,
    word: u32,
}

impl WnClaim<'_> {
    /// Keep the WorkNode for the committed command of `slot` with `stamp`, until that stamp
    /// retired and firmware counted `min_comp` completions in the WorkNode, which lives in
    /// `ctx_cpu` (any queue of the VM then takes it back: `Vm::claim_sksm_wn`), and its KICK
    /// closed it, as later commands of the KICK may share it ([`SharedWn`]).
    fn keep(self, slot: &StampSlot, stamp: u64, ctx_cpu: *mut u8, min_comp: u32) -> (u32, usize) {
        let wn_off = 0x4000 + self.idx * 0x100;
        // SAFETY: the context object is 48 KiB; `wn_off + 0x0c < 0x8000`.
        let comp = unsafe { ctx_cpu.add(wn_off + 0x0c) }.cast::<u32>();
        self.vm.lease_sksm_wn(
            self.idx,
            WnLease {
                slot: core::ptr::from_ref(slot),
                stamp,
                comp,
                min_comp,
                open: true,
            },
        );
        let claimed = (self.word, self.idx);
        core::mem::forget(self);
        claimed
    }
}

impl Drop for WnClaim<'_> {
    fn drop(&mut self) {
        self.vm.release_sksm_wn(self.idx);
    }
}

/// Whether a submission's next command takes a WorkNode of its own instead of sharing the one
/// `len` commands share (stock `work_state_split_before`, g17/queue/mod.rs:41-48): once `limit`
/// share it, after a command whose timestamps the host writes (`prev_outputs`), and for a compute
/// command that may access queries (`query_access`).
pub(crate) const fn wn_split_before(
    len: usize,
    limit: usize,
    prev_outputs: bool,
    query_access: bool,
) -> bool {
    len > 0 && (len >= limit || prev_outputs || query_access)
}

/// Commands that share one WorkNode at most: an eighth of the render depth, and no fewer than
/// stock's T8140 `RENDER_DEPTH` of 32 gives (stock `WORK_STATE_BATCH_LIMIT`,
/// `work_state_batch_limit`, g17/queue/mod.rs:32-39): 8 on M5, 4 on G17P.
pub(crate) const fn wn_batch_limit(is_m5: bool) -> usize {
    let limit = sksm_render_slots(is_m5) / 8;
    if limit > 4 {
        limit
    } else {
        4
    }
}

/// The WorkNode a KICK's commands of one engine share. Stock shares one work state among
/// consecutive commands of a submission ioctl, both engines' (g17/queue/mod.rs:855-893),
/// counting each command's kicks on it as it is published (`WorkStateLease::add_submitted_kicks`).
/// drm/aurora shares one per engine: renders by stock's rule, computes too, splitting before one
/// that may access queries (all but `DRM_AURORA_COMPUTE_NO_QUERY_ACCESS` ones), as stock does.
struct SharedWn<'a> {
    open: Option<WnShare<'a>>,
    limit: usize,
}

/// The open WorkNode of [`SharedWn`]: index and word, the reset generation it was taken in, the
/// commands sharing it, their kicks, and whether the last of them writes host timestamps. No
/// command joins it once it is dropped, and it goes back when its commands completed.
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
    fn drop(&mut self) {
        self.vm.close_sksm_wn(self.idx);
    }
}

/// The WorkNode a command takes: its own, claimed before the kick gate, or the open one.
enum WnTurn<'a> {
    Own(WnClaim<'a>),
    Shared(WnShare<'a>),
}

/// Kicks a render counts on its WorkNode: tiling and fragment.
const RENDER_WN_KICKS: u32 = 2;
/// Kicks a compute command counts on its WorkNode.
const COMPUTE_WN_KICKS: u32 = 1;

impl<'a> SharedWn<'a> {
    fn new(is_m5: bool) -> Self {
        Self {
            open: None,
            limit: wn_batch_limit(is_m5),
        }
    }

    /// The open WorkNode, for the next command, prepared in reset generation `rgen`, to share;
    /// `None`, closing it, where stock splits (`query_access`: a compute command that may access
    /// queries). One taken before a recovery is never shared.
    fn take_share(&mut self, rgen: u64, query_access: bool) -> Option<WnShare<'a>> {
        let share = self.open.take()?;
        (share.rgen == rgen && !wn_split_before(share.len, self.limit, share.outputs, query_access))
            .then_some(share)
    }
}

impl<'a> WnTurn<'a> {
    /// The committed command, with `stamp` on `slot` and `kicks` kicks, keeps its WorkNode in
    /// `ctx_cpu` open for the commands after it (in reset generation `rgen`; `outputs`: it writes
    /// host timestamps). Returns it, and for a shared one the kicks now counted on it.
    #[allow(clippy::too_many_arguments)]
    fn commit(
        self,
        slot: &StampSlot,
        stamp: u64,
        ctx_cpu: *mut u8,
        rgen: u64,
        outputs: bool,
        kicks: u32,
    ) -> (WnShare<'a>, Option<u32>) {
        match self {
            Self::Own(claim) => {
                let vm = claim.vm;
                let (word, idx) = claim.keep(slot, stamp, ctx_cpu, kicks);
                let share = WnShare {
                    vm,
                    idx,
                    word,
                    rgen,
                    len: 1,
                    kicks,
                    outputs,
                };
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

/// What a command waits on for a WorkNode when none is free (`claim_sksm_wn`): the fence of the
/// holder nearest done, while it is pending; else the next firmware event pass, while the nodes
/// are held by kicks still preparing, or firmware's count of a finished one is due.
#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(crate) enum WnWaitOn {
    Holder,
    NextPass,
}

pub(crate) const fn wn_wait_on(holder_signalled: Option<bool>) -> WnWaitOn {
    match holder_signalled {
        Some(false) => WnWaitOn::Holder,
        _ => WnWaitOn::NextPass,
    }
}

/// What a compute command that may access queries does about one engine's host-timestamp
/// writers of its queue (`ts_barrier`).
pub(crate) enum TsBarrier {
    /// None is pending: the queue's flag for that engine goes.
    Clear,
    /// One is pending, but the command has no barrier on that engine: it goes on.
    Pass,
    /// It waits on the host for this writer, the first pending one.
    Wait(Fence),
}

/// The host-timestamp barrier of a compute command that may access queries, on one engine of
/// its queue: `writers`, each of the engine's channels' or pairs' newest command whose
/// timestamps the host has not written; `prior`, the command has a barrier on that engine's
/// earlier work. Only such a command reads what they write (stock `same_engine_wait_completed`,
/// `cross_engine_wait_completed`, g17/queue/mod.rs:989-1021).
pub(crate) fn ts_barrier(prior: bool, writers: &[Option<Fence>]) -> TsBarrier {
    match first_unsignalled(writers) {
        None => TsBarrier::Clear,
        Some(_) if !prior => TsBarrier::Pass,
        Some(f) => TsBarrier::Wait(f),
    }
}

/// What a WorkNode claim left (`claim_sksm_wn`).
enum WnClaimed<'a> {
    Claimed(WnClaim<'a>),
    /// None free: the command waits for this (`wn_wait_on`); without one (no memory), shortly.
    Busy(Option<Fence>),
}

/// Claim the next SKSM `WorkNode` word no queue of `vm`'s address space holds
/// (`Vm::claim_sksm_wn`). Every WorkNode held means as many commands of the VM in flight: the
/// command waits, holding nothing, as stock's publication waits for a free work state on its
/// availability domain (`acquire_detailed`, g17/runtime.rs:4280-4292). A KICK (`from_kick`)
/// never waits: it keeps the command, and the rest of the KICK, for the backlog worker on what
/// to wait for (`wn_wait_on`); the worker requeues it on that. The bound stays `wait_ms` from
/// the first try (`since`), EAGAIN then, retried, as the wait in the KICK returned.
fn claim_sksm_wn<'a>(
    fw: &Firmware,
    vm: &'a Vm,
    words: &WnWords,
    since: &mut Option<u64>,
    from_kick: bool,
    wait_ms: u32,
    db: &mut KickDoorbells<'_>,
) -> Result<WnClaimed<'a>> {
    loop {
        /* Sampled before the claim: a pass after it wakes the wait below. */
        let seen = fw.progress_observe();
        if let Some((idx, word)) = words.claim_with(|next| vm.claim_sksm_wn(next)) {
            *since = None;
            return Ok(WnClaimed::Claimed(WnClaim { vm, idx, word }));
        }
        if !fw.is_healthy() {
            return Err(EIO);
        }
        let now = shim::timer_ns();
        let start = *since.get_or_insert(now);
        let waited = now.saturating_sub(start);
        let limit = u64::from(wait_ms) * 1_000_000;
        if consume_wait(false, from_kick, waited, limit) == ConsumeWait::TimedOut {
            /* The next try counts from here. */
            *since = Some(now);
            return Err(EAGAIN);
        }
        let holder = vm.sksm_wn_holder_fence();
        if let (WnWaitOn::Holder, Some(f)) = (
            wn_wait_on(holder.as_ref().map(|f| shim::fence_is_signaled(f.raw()))),
            holder.as_ref(),
        ) {
            return Ok(WnClaimed::Busy(Some(f.clone())));
        }
        /* No doorbell held back while waiting for firmware. */
        db.flush();
        match fw.progress_wait(seen, install_slice_ns(waited, limit)) {
            /* A pass ran since the claim: try again now. */
            Ok(None) => continue,
            Ok(Some(f)) => {
                fw.request_event_pass();
                return Ok(WnClaimed::Busy(Some(f)));
            }
            Err(_) => return Ok(WnClaimed::Busy(None)),
        }
    }
}

/// Initialize a retired SKSM `WorkNode` (`0xc8` bytes only — leaving the firmware-owned
/// `[0xc8..0x100)` stride tail completely untouched) inside the WriteCombined context object
/// and publish its submitted counter (`1` compute, `2` render).
///
/// # Safety
/// `ctx_cpu` must point to the 48 KiB WriteCombined context object (`SksmContext`) and
/// `wn_idx < 63`.
unsafe fn init_sksm_work_node_wc(
    ctx_cpu: *mut u8,
    ctx_gpu_va: u64,
    wn_idx: usize,
    wn_word: u32,
    kicks: u32,
) {
    let wn_off = 0x4000 + wn_idx * 0x100;
    let wn_cnt_off = 0x8200 + wn_idx * 0x40;
    // SAFETY: Caller guarantees `ctx_cpu` covers `0xc000` bytes and `wn_idx < 63`.
    unsafe {
        let wn_ptr = ctx_cpu.add(wn_off);
        shim::zero_region(wn_ptr, 0xc8, false);
        core::ptr::write_volatile(
            wn_ptr.cast::<u64>(),
            (ctx_gpu_va + wn_cnt_off as u64).to_le(),
        );
        core::ptr::write_volatile(wn_ptr.add(0x08).cast::<u32>(), wn_word.to_le());
        core::ptr::write_volatile(wn_ptr.add(0x0c).cast::<u32>(), 0u32);
        core::ptr::write_volatile(wn_ptr.add(0x10).cast::<u32>(), 0x50u32.to_le());
        let wn_cnt = ctx_cpu.add(wn_cnt_off).cast::<u32>();
        core::ptr::write_volatile(wn_cnt, 0u32);
        shim::dsb_sy();
        core::ptr::write_volatile(wn_cnt, kicks.to_le());
        shim::dsb_sy();
    }
}

/// Publish a render's kicks on its WorkNode: initialize a fresh one with its `kicks`, or set the
/// count of a shared one to `shared`, every kick counted on it now (stock
/// `WorkStorage::change_count`, g17/context.rs:207-225).
///
/// # Safety
/// As [`init_sksm_work_node_wc`].
unsafe fn publish_sksm_work_node_wc(
    ctx_cpu: *mut u8,
    ctx_gpu_va: u64,
    wn_idx: usize,
    wn_word: u32,
    kicks: u32,
    shared: Option<u32>,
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
    shim::dsb_sy();
}

/// Seed a zeroed `SksmContext` object with the `Scheduler` header (`+0x0000`) and the
/// `WorkHead` (`+0x8100`), as stock seeds a context's (`Scheduler::init`, g17/fw/context.rs;
/// g17/context.rs:440-455).
///
/// # Safety
/// `ctx_cpu` must point to 48 KiB zeroed by `fw_alloc_wc` or `take_cached_ctx`.
unsafe fn seed_sksm_ctx_state_wc(ctx_cpu: *mut u8, ctx_gpu_va: u64) {
    let work_head_va = ctx_gpu_va + 0x8100;
    // SAFETY: Caller guarantees `ctx_cpu` covers `0xc000` bytes.
    unsafe {
        core::ptr::write_volatile(ctx_cpu.cast::<u64>(), 0x0000_0100_0000_ffffu64.to_le());
        core::ptr::write_volatile(
            ctx_cpu.add(0x0020).cast::<u64>(),
            0x0002_0000_0000_0000u64.to_le(),
        );
        core::ptr::write_volatile(
            ctx_cpu.add(0x0030).cast::<u64>(),
            0x0000_0000_ff00_0000u64.to_le(),
        );
        core::ptr::write_volatile(ctx_cpu.add(0x8108).cast::<u64>(), work_head_va.to_le());
        shim::dsb_sy();
    }
}

impl SksmComputeGraph {
    #[inline]
    fn layout(&self) -> SksmComputeLayout {
        SksmComputeLayout::new_for(self.is_m5, self.is_v26b123, self.qid)
    }

    /// Every client-VM range this graph maps (from `SKSM_COMPUTE_MAPS`).
    fn client_ranges(&self) -> [(u64, u64); SKSM_COMPUTE_MAPS.len()] {
        self.layout().client_ranges()
    }

    /// Where the pages of `obj` come from. `EINVAL` for the pool of a shrunk graph.
    fn pages_of(&self, obj: CompObj) -> Result<MapPages<'_>> {
        Ok(match obj {
            CompObj::KickRing => MapPages::Pages(&self.kick_ring.pages),
            CompObj::Descriptors => MapPages::Pages(&self.descriptors.pages),
            CompObj::Preempt => MapPages::Pages(&self.preempt.pages),
            CompObj::Usage => MapPages::Pages(&self.usage.pages),
            CompObj::Operand => MapPages::Pages(&self.operand.pages),
            CompObj::Pool => MapPages::Pages(
                self.bulk
                    .as_ref()
                    .ok_or(EINVAL)?
                    .pool
                    .range(0, self.pool_bytes)?,
            ),
        })
    }

    /// Map every entry of `SKSM_COMPUTE_MAPS` into `vm` and, at creation (`with_lower`), into
    /// the firmware lower table. On error the caller unmaps with `unbind_vm` (and, at creation,
    /// by dropping the graph).
    fn map_ranges(&self, vm: &Vm, with_lower: bool) -> Result {
        let lay = self.layout();
        for m in SKSM_COMPUTE_MAPS.iter() {
            map_graph_range(
                vm,
                &self.fw,
                lay.range(m.obj),
                m.perm(self.is_m5),
                with_lower && m.lower,
                self.pages_of(m.obj)?,
            )?;
        }
        Ok(())
    }

    /// Map the bulk's entries of `SKSM_COMPUTE_MAPS` into the firmware lower table, as creation
    /// does (`bind_vm` maps them into the client VM). On error the caller frees the bulk.
    fn map_bulk_lower(&self, vm: &Vm) -> Result {
        let lay = self.layout();
        for m in SKSM_COMPUTE_MAPS.iter().filter(|m| m.bulk && m.lower) {
            map_graph_range(
                vm,
                &self.fw,
                lay.range(m.obj),
                ClientPerm::None,
                true,
                self.pages_of(m.obj)?,
            )?;
        }
        Ok(())
    }

    /// Free the bulk of a pooled graph firmware has finished with (the idle shrink): its
    /// lower-table aliases go, with a TLBI, before its pages, then its charge goes back. A pooled
    /// graph is unbound from every client VM, and the retained set is untouched.
    fn free_bulk(&mut self) {
        if let Some(bulk) = self.bulk.take() {
            let ranges = self.layout().bulk_lower_ranges();
            release_after_unmap(|| self.fw.unmap_lower_ranges(&ranges), bulk);
            self.bulk_scrub.dropped();
        }
    }

    /// The scrub of a pool a VM may have written, for the scrub worker
    /// (`PooledGraph::begin_scrub`): its blocks, then its tables, as `create` leaves them.
    fn begin_bulk_scrub(&mut self) -> Option<BulkScrubJob> {
        let mem = self.bulk.as_ref()?.pool.clone();
        let gen = self.bulk_scrub.begin()?;
        Some(BulkScrubJob {
            gen,
            mem,
            pool: SksmPoolLayout::new(self.is_m5, false, self.pool_gva),
            pool_bytes: self.pool_bytes,
        })
    }

    /// Re-create the bulk of a graph the idle shrink left with its retained set, as `create`
    /// creates it (`SksmComputeBulk::new`), and map its lower-table alias. The new pool goes into
    /// the QID's free list in `bind_vm`, which every checkout runs next and which installs it for
    /// each new owner. On failure the graph is left as it was, shrunk.
    fn restore_bulk(&mut self, ddev: &AuroraDrmDevice<kernel::drm::Registered>, vm: &Vm) -> Result {
        if self.bulk.is_some() {
            return Ok(());
        }
        self.bulk = Some(SksmComputeBulk::new(ddev, &self.layout())?);
        if let Err(e) = self.map_bulk_lower(vm) {
            self.free_bulk();
            return Err(e);
        }
        /* Fresh from the page allocator and seeded: `bind_vm` maps it without a scrub. */
        self.bulk_scrub.fresh();
        self.fw.sync_and_tlbi_fw();
        Ok(())
    }

    /// Remove every mapping of this graph from `vm` (one TLBI), and free a grown pool, which
    /// only `vm` maps: the graph leaves `vm` only once no kick may use it. Never allocates.
    pub(crate) fn unbind_vm(&mut self, vm: &Vm) {
        vm.unmap_internal_ranges(&self.client_ranges());
        if let Some(p) = self.grown_pool.take() {
            vm.unmap_internal_ranges(&[(p.obj.gva, p.obj.bytes)]);
        }
        if self.mapped_vm_id == vm.id {
            self.mapped_vm_id = 0;
            /* A cancelled command's wait budget ends with this owner. */
            self.wn_since = None;
            self.room_since = None;
            self.consume_since = None;
        }
    }

    /// Unmap the graph from the VM the quarantine held, which may go now: firmware may have seen
    /// its ASID up to here (`Vm::note_asid_fence`).
    pub(crate) fn unbind_pinned_vm(&mut self) {
        if let Some(vm) = self.pinned_vm.take() {
            vm.note_asid_fence(self.fw.control_fence());
            self.unbind_vm(&vm);
        }
    }

    /// Whether the quarantine can let this graph go (`quarantine_settled`).
    pub(crate) fn can_reclaim(
        &self,
        cur_rgen: u64,
        stopped: bool,
        was_killed: impl Fn(u64) -> bool,
    ) -> bool {
        if self.held_until_stop {
            return stopped;
        }
        let killed = self.kill_cookie != 0;
        let restarted = cur_rgen > self.quarantine_rgen;
        quarantine_settled(
            killed,
            killed && was_killed(self.kill_cookie),
            || self.is_drained() && self.pool_settled(),
            restarted,
            stopped,
        ) && compute_quarantine_pool_settled(
            self.is_m5,
            self.pool_used,
            || self.is_drained() && self.freelist_counters_settled(),
            restarted,
            stopped,
        )
    }

    /// Return every other page this graph maps into a client VM to its freshly created state.
    fn scrub_client_state(&self) {
        zero_fw_obj(&self.preempt);
        zero_fw_obj(&self.usage);
        zero_fw_obj(&self.operand);
        if !self.is_m5 {
            /* G17P maps the kick ring and descriptors into the client VM read-write. Both are
             * left as `create` leaves them, all zero: the next kick does not name the previous
             * owner's last kick as its parent (`kick_parent`, cleared in `bind_vm`), so nothing
             * reads them. */
            zero_fw_obj(&self.kick_ring);
            zero_fw_obj(&self.descriptors);
        }
    }

    fn bind_vm(&mut self, vm: &Vm) -> Result {
        if self.mapped_vm_id == vm.id {
            return Ok(());
        }
        /* Nothing the previous owner could read or write may reach the next one. The pool is one
         * no VM wrote since it was allocated or scrubbed: the checkout replaced any other
         * (`BulkScrub`), and a dirty pool is never mapped. The client state is cleared here. */
        if !self.bulk_scrub.usable() {
            return Err(EINVAL);
        }
        self.scrub_client_state();
        self.bulk_scrub.mapped();
        if !self.is_m5 {
            self.kick_parent.clear();
        }
        self.map_ranges(vm, false)?;
        /* Then, in `create`'s order, the freelist over the re-seeded pool tables (the previous
         * owner's was handed back with FreeListRelease when the graph was returned, or never
         * ran anything). M5 carries over the firmware-completed counter and host submitted state,
         * while G17P reconciles `fl_ctrl + 0x54` (completed) to `fl_state + 0` (submitted) — a
         * no-op after a settled return, and prevents a graph recycled from quarantine after a GPU
         * restart (`restarted == true`) from carrying an unsettled counter mismatch into every
         * subsequent owner (`ensure_m5_render_pool` uses the same reconciliation). */
        let pool = self.layout().pool();
        if self.is_m5 {
            pool.reinstall_m5(&self.fw, self.fl_slot, &self.fl_ctrl, &self.fl_state);
        } else {
            let mut submitted = [0u8; 8];
            self.fl_state.sync_for_cpu(0, 64);
            // SAFETY: `fl_state` is a 16 KiB coherent DMA page; the host submitted counter is
            // its first u64, little endian.
            unsafe {
                core::ptr::copy_nonoverlapping(self.fl_state.cpu, submitted.as_mut_ptr(), 8);
            }
            pool.reinstall_g17p_completed(
                &self.fw,
                self.fl_slot,
                &self.fl_ctrl,
                &self.fl_state,
                submitted,
            );
        }
        self.fw.sync_and_tlbi_fw();
        /* The record's work slot word goes with each owner change (`set_context`), whether or
         * not the new owner's ASID is the last one's. */
        if self.mapped_asid != vm.asid() {
            self.needs_reconfig = true;
            self.mapped_asid = vm.asid();
        }
        self.mapped_vm_id = vm.id;
        Ok(())
    }

    #[allow(clippy::too_many_arguments)]
    fn checkout_or_create(
        ddev: &AuroraDrmDevice<kernel::drm::Registered>,
        fw: &Arc<Firmware>,
        vm: &Vm,
        spec: &ChipSpec,
        qid: u32,
        policy: &SksmPolicy,
        owner_pid: u32,
        ctx: &Arc<SksmContext>,
        stamp_slot: &Arc<StampSlot>,
    ) -> Result<KBox<Self>> {
        if let Some(mut sc) = fw.take_sksm_comp_graph(qid) {
            /* A pool the scrub worker has not finished (or could not scrub) goes, and a fresh
             * one replaces it, rather than wait for the worker: the worker's job keeps its pages
             * until it ends (`BulkScrub`). */
            if !sc.bulk_scrub.usable() {
                sc.free_bulk();
            }
            /* A graph the idle shrink left with its retained set gets its bulk back first. */
            if let Err(e) = sc.restore_bulk(ddev, vm) {
                /* Back to the pool as it was: its retained set stays with the QID. */
                fw.return_sksm_comp_graph(sc);
                return Err(e);
            }
            if let Err(e) = sc.bind_vm(vm) {
                /* Firmware's install of the QID still names this graph: never free it. Unbound,
                 * it keeps no owner (`mapped_vm_id` stays clear), so the next checkout scrubs
                 * and maps it again from the start. */
                sc.unbind_vm(vm);
                fw.return_sksm_comp_graph(sc);
                return Err(e);
            }
            sc.set_policy(policy);
            sc.set_owner(owner_pid);
            sc.set_context(ctx);
            stamp_slot.set_base(sc.stamp_base);
            fw.register_slot(
                qid,
                stamp_slot.clone(),
                (sc.support.cpu as usize) + SKSM_SUPPORT_STAMP_OFF,
                vm.asid(),
                u32::MAX,
                Some(sksm_compute_watch(qid, sc.is_m5, ctx)),
            );
            return Ok(sc);
        }
        Self::create(
            ddev,
            fw.clone(),
            vm,
            spec,
            qid,
            policy,
            owner_pid,
            ctx,
            stamp_slot,
        )
    }

    /// Give the idle retained queue `policy`, as stock does on reuse (g17/fw/queue.rs:352-378,
    /// g17/fw/m5/queue.rs:73-96): the record's profile words, then a QueueConfig at the new
    /// class on G17P, and on M5 an installation at it, which replaces firmware's scheduling
    /// state of the queue (g17/queue/compute.rs:3940-3946).
    fn set_policy(&mut self, policy: &SksmPolicy) {
        if self.policy == *policy {
            return;
        }
        // SAFETY: `graph.cpu` is 48 KiB coherent DMA memory, the record its first 0xc0 bytes.
        let rec = unsafe { core::slice::from_raw_parts_mut(self.graph.cpu, 0xc0) };
        cmd::put_sksm_queue_record_policy(rec, self.is_m5, policy);
        self.graph.clean_range(0, 0xc0);
        self.policy = *policy;
        if self.is_m5 {
            self.m5_installed = false;
        } else {
            self.needs_reconfig = true;
        }
    }

    /// Name `owner_pid`'s process in the idle retained queue's record, as stock replaces the
    /// owner on reuse (g17/fw/m5/queue.rs:74-96 `set_compute_owner`, g17/fw/queue.rs:356-366),
    /// and configure the queue again, so its QueueConfig names it too.
    fn set_owner(&mut self, owner_pid: u32) {
        if self.owner_pid == owner_pid {
            return;
        }
        // SAFETY: `graph.cpu` is 48 KiB coherent DMA memory, the record its first 0xc0 bytes.
        let rec = unsafe { core::slice::from_raw_parts_mut(self.graph.cpu, 0xc0) };
        cmd::put_sksm_queue_record_owner(rec, self.is_m5, owner_pid);
        self.graph.clean_range(0, 0xc0);
        self.owner_pid = owner_pid;
        self.needs_reconfig = true;
    }

    /// Name `ctx`'s scheduler page and work list in the idle retained queue's record, and clear
    /// its G17P work slot word, as stock gives a reused queue its new owner's on every owner
    /// change (`set_compute_owner`, g17/fw/queue.rs:351-366, g17/fw/m5/queue.rs:74-96;
    /// `cmd::put_sksm_queue_record_new_owner`), and configure the queue again, so its
    /// QueueConfig names it too. The previous context goes with this graph's hold on it.
    fn set_context(&mut self, ctx: &Arc<SksmContext>) {
        ctx.note_qid(self.qid);
        if Arc::ptr_eq(self.ctx.current(), ctx) {
            return;
        }
        // SAFETY: `graph.cpu` is 48 KiB coherent DMA memory, the record its first 0xc0 bytes.
        let rec = unsafe { core::slice::from_raw_parts_mut(self.graph.cpu, 0xc0) };
        cmd::put_sksm_queue_record_new_owner(
            rec,
            self.is_m5,
            ctx.work_head_va(),
            ctx.scheduler_va(),
        );
        self.graph.clean_range(0, 0xc0);
        drop(self.ctx.rebind(ctx.clone()));
        self.needs_reconfig = true;
    }

    #[allow(clippy::too_many_arguments)]
    fn create(
        ddev: &AuroraDrmDevice<kernel::drm::Registered>,
        fw: Arc<Firmware>,
        vm: &Vm,
        spec: &ChipSpec,
        qid: u32,
        policy: &SksmPolicy,
        owner_pid: u32,
        ctx: &Arc<SksmContext>,
        stamp_slot: &Arc<StampSlot>,
    ) -> Result<KBox<Self>> {
        let is_m5 = spec.is_m5_family();
        let is_v26b123 = spec.is_sksm_v26b123();
        /* Every address and size below comes from the layout `SKSM_COMPUTE_MAPS` is walked with. */
        let lay = SksmComputeLayout::new_for(is_m5, is_v26b123, qid);
        let (kick_gva, kick_bytes) = lay.range(CompObj::KickRing);
        let (desc_gva, desc_bytes) = lay.range(CompObj::Descriptors);
        let (preempt_gva, preempt_bytes) = lay.range(CompObj::Preempt);
        let (usage_gva, usage_bytes) = lay.range(CompObj::Usage);
        let (operand_gva, operand_bytes) = lay.range(CompObj::Operand);
        let pool = lay.pool();
        let pool_gva = pool.gva;

        /* Phase 1: allocate and seed every backing object, the bulk (charged first) then the
         * retained set. Objects allocated with a lower-table alias remove that alias themselves
         * when dropped. Nothing is in the client VM yet. */
        let bulk = SksmComputeBulk::new(ddev, &lay)?;
        /* Kick entries are write-combined, as stock maps them (g17/kick.rs:682-693). */
        let kick_ring = fw.alloc_fw_obj_with_lower_wc_nosync(kick_bytes as usize, kick_gva)?;
        let desc_slots = lay.desc_slots();
        /* Descriptors are write-combined on both tiers, with G17P's upper firmware alias mapped
         * firmware-cached and its lower GPU alias uncached (stock g17/queue/compute.rs:189-215). */
        let descriptors =
            fw.alloc_fw_obj_with_lower_wc_fw_cached_nosync(desc_bytes as usize, desc_gva, !is_m5)?;
        let graph = fw.alloc_fw_obj_wc_nosync(0xc000, false)?;
        /* Support (stamp) page and free-list control and state: write-combined, as stock maps
         * them (g17/queue/compute.rs:272-277; g17/freelist.rs:745-771). */
        let support = fw.alloc_fw_obj_wc_nosync(if is_m5 { PAGE_SIZE } else { 0xc000 }, false)?;
        /* The queue records (configuration, predecessor, announcement) and the ticks firmware
         * writes are write-combined, as stock maps them (g17/queue/compute.rs:323-335). On M5 they
         * hold the install's configuration and the notifications; its kicks' configurations are
         * in `cfg_records` below. */
        let records =
            fw.alloc_fw_obj_wc_nosync(SKSM_COMP_REC_SLOTS * SKSM_COMP_REC_STRIDE, false)?;
        let m5_ticks = if is_m5 {
            Some(fw.alloc_fw_obj_wc_nosync(SKSM_COMP_REC_SLOTS * 16, true)?)
        } else {
            None
        };
        /* M5: the per-kick QueueConfigs, which only firmware reads, mapped firmware-cached and
         * write-combined for the CPU, as stock maps them (`cached_records`,
         * g17/queue/compute.rs:363-370): the item publish's `dsb sy` orders the stores before the
         * producer. Retained with the graph, which is freed only once firmware stopped
         * (`graph_release`, `quarantine_exit`). */
        let cfg_records = if is_m5 {
            Some(fw.alloc_fw_obj_wc_fw_cached_nosync(SKSM_COMP_CFG_BYTES)?)
        } else {
            None
        };
        let preempt = fw.alloc_fw_obj_with_lower_wc_nosync(preempt_bytes as usize, preempt_gva)?;
        let usage = fw.alloc_fw_obj_with_lower_wc_nosync(usage_bytes as usize, usage_gva)?;
        let operand = fw.alloc_fw_obj_with_lower_wc_nosync(operand_bytes as usize, operand_gva)?;
        let context_high = if is_m5 {
            None
        } else {
            Some(fw.alloc_fw_obj_nosync(0x20000, false)?)
        };
        let fl_ctrl = fw.alloc_fw_obj_wc_nosync(PAGE_SIZE, true)?;
        let fl_state = fw.alloc_fw_obj_wc_nosync(PAGE_SIZE, true)?;
        let retained_charge = charge_retained(
            ddev,
            &[
                &kick_ring,
                &descriptors,
                &graph,
                &support,
                &records,
                &preempt,
                &usage,
                &operand,
                &fl_ctrl,
                &fl_state,
            ],
            &[context_high.as_ref(), cfg_records.as_ref()],
        );
        /* Compute free-list slots occupy 1..=128 as `qid + 1`; render pools occupy 129..=255. */
        let fl_slot = qid + 1;

        /* The queue record names the queue's context (`SksmContext`). */
        let scheduler_va = ctx.scheduler_va();
        let work_head_va = ctx.work_head_va();
        ctx.note_qid(qid);

        /* Initialize G17P support header (stamp at +0x300). `support` and `graph` are fresh from
         * `fw_alloc`, which zeroes every page it allocates (`alloc_page(__GFP_ZERO)`) and never
         * reuses memory: only the words below are written (`graph` is write-combined, where a
         * clear of all 48 KiB was the bulk of the build's memset). */
        // SAFETY: `support` is 16 KiB (M5) or 48 KiB (G17P).
        unsafe {
            let ss = core::slice::from_raw_parts_mut(support.cpu, support.size);
            if !is_m5 {
                let sva = support.gpu_va;
                put_u64(ss, 0x000, sva + PAGE_SIZE as u64);
                put_u64(ss, 0x100, sva + PAGE_SIZE as u64 + 4);
                put_u32(ss, 0x110, 0x50);
                put_u32(ss, PAGE_SIZE + 4, 1);
            }
        }
        support.clean_all();

        /* Initialize graph: QueueRecord (+0x0000), PointerBlock (+0x0100 & +0x8000), JobList (+0x0200) */
        let gva = graph.gpu_va;
        // SAFETY: `graph` is 48 KiB coherent DMA memory.
        unsafe {
            let gs = core::slice::from_raw_parts_mut(graph.cpu, 0xc000);
            seed_pointer_blocks(gs, [0x0100, SKSM_GRAPH_CURSORS_OFF], is_v26b123);
            put_u64(gs, 0x0208, gva + 0x0200);
            cmd::encode_sksm_queue_record(
                &mut gs[0x0000..0x00c0],
                is_m5,
                gva + SKSM_GRAPH_CURSORS_OFF as u64,
                gva + SKSM_GRAPH_ITEMS_OFF as u64,
                work_head_va,
                scheduler_va,
                policy,
                owner_pid,
            );
        }
        graph.clean_all();

        /* The graph owns every backing object before anything is mapped: if mapping fails,
         * `unbind_vm` and its `Drop` remove all of its mappings before any page is freed. */
        let mut g = KBox::<Self>::new_uninit(GFP_KERNEL)?.write(Self {
            fw,
            _retained_charge: retained_charge,
            qid,
            is_m5,
            is_v26b123,
            registered: None,
            mapped_vm_id: 0,
            mapped_asid: vm.asid(),
            stamp_base: 0,
            last_reset_gen: 0,
            needs_reconfig: false,
            needs_steady_cfg: false,
            kick_ring,
            kick_gva,
            descriptors,
            desc_gva,
            graph,
            support,
            records,
            cfg_records,
            m5_ticks,
            ctx: ContextBinding::new(ctx.clone()),
            preempt,
            preempt_gva,
            usage,
            usage_gva,
            operand,
            operand_gva,
            context_high,
            fl_ctrl,
            fl_state,
            bulk: Some(bulk),
            /* Mapped into `vm` below. */
            bulk_scrub: BulkScrub::default(),
            pool_gva,
            pool_bytes: pool.total,
            grown_pool: None,
            fl_slot,
            fl_gen: 1,
            pool_used: false,
            item_prod: 0,
            desc_slots,
            rec_item_end: [None; SKSM_COMP_REC_SLOTS],
            desc_item_end: [None; SKSM_COMP_DESC_SLOTS],
            last_target_stamp: None,
            submitted: 0,
            wn_since: None,
            room_since: None,
            m5_installed: false,
            m5_install_end: None,
            consume_since: None,
            policy: *policy,
            owner_pid,
            started: 0,
            kick_parent: KickParent::none(),
            kill_cookie: 0,
            quarantine_rgen: 0,
            pinned_vm: None,
            quarantine_claim: None,
            held_until_stop: false,
        });

        /* Phase 2: map into the client VM and the lower table. */
        if let Err(e) = g.map_ranges(vm, true) {
            g.unbind_vm(vm);
            return Err(e);
        }
        g.mapped_vm_id = vm.id;

        /* Phase 3: nothing below can fail. */
        pool.install(&g.fw, fl_slot, &g.fl_ctrl, &g.fl_state);
        g.fw.sync_and_tlbi_fw();

        /* Bind hard-IRQ completion stamp pointer & recovery PointerBlock */
        g.fw.register_slot(
            qid,
            stamp_slot.clone(),
            (g.support.cpu as usize) + SKSM_SUPPORT_STAMP_OFF,
            vm.asid(),
            u32::MAX,
            Some(sksm_compute_watch(qid, g.is_m5, &g.ctx)),
        );
        g.fw.register_sksm_queue(
            qid,
            g.graph.gpu_va,
            (g.graph.cpu as usize) + SKSM_GRAPH_CURSORS_OFF,
        );
        g.last_reset_gen = g.fw.reset_generation();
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

    fn publish_item_prod(&self) {
        shim::dsb_sy();
        let prod_off = SKSM_GRAPH_CURSORS_OFF + cmd::sksm_pointer_prod_off(self.is_v26b123);
        // SAFETY: `prod_off + 4 <= 0xc000` inside `graph`.
        unsafe {
            core::ptr::write_volatile(
                self.graph.cpu.add(prod_off).cast::<u32>(),
                self.item_prod.to_le(),
            );
        }
        shim::dsb_sy();
    }

    fn read_item_done(&self) -> u32 {
        // SAFETY: `SKSM_GRAPH_CURSORS_OFF` is inside `graph`.
        unsafe {
            u32::from_le(core::ptr::read_volatile(
                self.graph.cpu.add(SKSM_GRAPH_CURSORS_OFF).cast::<u32>(),
            ))
        }
    }

    /// Whether firmware's item-ring `done` cursor has retired any previous publication
    /// referencing `records[rslot]` or `descriptors[dslot]`, which may be overwritten then
    /// (`Queue::await_consumed` waits for it).
    fn slot_consumed(&self, dslot: usize, rslot: usize) -> bool {
        let done = self.read_item_done();
        let ok = |need: Option<u32>| {
            need.is_none_or(|end| sksm_item_consumed(self.item_prod, done, end))
        };
        ok(self.desc_item_end[dslot]) && ok(self.rec_item_end[rslot])
    }

    /// Where record slot `rslot`'s `[start, end]` ticks are: its CPU pointer and the address
    /// its descriptor names.
    fn ticks(&self, rslot: usize) -> (*mut u8, u64) {
        match &self.m5_ticks {
            // SAFETY: `rslot < SKSM_COMP_REC_SLOTS`, so `rslot * 16 + 16 <= m5_ticks.size`.
            Some(t) => (
                unsafe { t.cpu.add(rslot * 16) },
                t.gpu_va + (rslot * 16) as u64,
            ),
            None => {
                let at = rslot * SKSM_COMP_REC_STRIDE + SKSM_REC_TS_OFF;
                // SAFETY: `rslot < SKSM_COMP_REC_SLOTS`, so `at + 0x10 <= records.size`.
                (
                    unsafe { self.records.cpu.add(at) },
                    self.records.gpu_va + at as u64,
                )
            }
        }
    }

    /// Where record slot `rslot`'s QueueConfig is (`sksm_comp_cfg_at`): its CPU pointer, with
    /// `SKSM_QUEUE_CONFIG_BYTES` bytes, and the address its item names.
    fn cfg_record(&self, rslot: usize) -> (*mut u8, u64) {
        let (obj, off) = match (sksm_comp_cfg_at(self.is_m5, rslot), &self.cfg_records) {
            (CompCfgAt::Cached(off), Some(cfg)) => (cfg, off),
            (CompCfgAt::Records(off), _) => (&self.records, off),
            /* Not reached: an M5 graph has its configuration object (`create`). */
            (CompCfgAt::Cached(_), None) => (&self.records, rslot * SKSM_COMP_REC_STRIDE),
        };
        // SAFETY: `rslot < SKSM_COMP_REC_SLOTS`, so `off + SKSM_QUEUE_CONFIG_BYTES <= obj.size`.
        (unsafe { obj.cpu.add(off) }, obj.gpu_va + off as u64)
    }

    /// Blocks of the pool in use: the grown pool's, or the default pool's.
    fn pool_blocks(&self) -> usize {
        self.grown_pool
            .as_ref()
            .map_or(self.layout().pool().blocks, |p| p.blocks)
    }

    /// Install a compute pool allocated and seeded outside `Queue::inner` without allocating.
    /// Consumes `obj` only when installed; returns any replaced pool so the caller unmaps and
    /// drops it outside `Queue::inner`.
    fn install_pool_unlocked(
        &mut self,
        vm_id: u32,
        asid: u32,
        obj: &mut Option<GrownObj>,
        blocks: usize,
        pool: SksmPoolLayout,
    ) -> Result<Option<GrownPool>> {
        if self.mapped_vm_id != vm_id {
            return Err(EINVAL);
        }
        if self.pool_blocks() >= blocks {
            return Ok(None);
        }
        if !self.is_drained() || !self.pool_settled() {
            return Err(EAGAIN);
        }
        if self.pool_used {
            if !self.ctx.release_freelist(self.fl_gen, self.fl_slot) {
                return Err(EIO);
            }
            self.fl_gen = next_freelist_gen(self.fl_gen);
            self.needs_reconfig |= !self.is_m5;
            self.pool_used = false;
        }
        let obj = obj.take().ok_or(EINVAL)?;
        if self.is_m5 {
            pool.reinstall_m5(&self.fw, self.fl_slot, &self.fl_ctrl, &self.fl_state);
            self.fw.sync_and_tlbi_fw();
            self.fw
                .log_m5_compute_pool_grown(self.qid, asid, blocks, obj.gva);
        } else {
            pool.reinstall_g17p(&self.fw, self.fl_slot, &self.fl_ctrl, &self.fl_state);
            self.fw.sync_and_tlbi_fw();
        }
        Ok(self.grown_pool.replace(GrownPool { obj, blocks }))
    }

    /// Put the default pool back in the page-pool row and the free-list control, as growth
    /// installs a larger one, so a graph checked back into the pool uses its default pool again.
    /// At check-in only: after the queue's free list was released, or when the queue never
    /// kicked. `unbind_vm` then frees the grown pool.
    fn restore_default_pool(&mut self) {
        if self.grown_pool.is_none() {
            return;
        }
        let pool = self.layout().pool();
        if self.is_m5 {
            pool.reinstall_m5(&self.fw, self.fl_slot, &self.fl_ctrl, &self.fl_state);
        } else {
            pool.reinstall_g17p(&self.fw, self.fl_slot, &self.fl_ctrl, &self.fl_state);
        }
        self.fw.sync_and_tlbi_fw();
    }

    /// Ready the graph for its next owner once firmware consumed its FreeListRelease: advance
    /// `fl_gen`, forget the records' item ends, configure the queue again, and give an M5 graph
    /// its default pool back.
    fn reset_for_pool(&mut self) {
        self.fl_gen = next_freelist_gen(self.fl_gen);
        self.pool_used = false;
        self.rec_item_end = [None; SKSM_COMP_REC_SLOTS];
        self.desc_item_end = [None; SKSM_COMP_DESC_SLOTS];
        self.needs_reconfig = true;
        self.restore_default_pool();
    }

    /// The quarantine lets graph `g` go (`can_reclaim`): back to its pool, as a released graph
    /// goes, while firmware runs; freed, with its QID, only once firmware stopped
    /// (`quarantine_exit`). Its QID's firmware binding names it, its queue record, rings and
    /// support pages, until another owner rebinds the QID, so it is never freed while firmware
    /// runs: stock keeps a killed queue installed and returns it to service in place once the
    /// kill is acknowledged and its commands settled (`recycle_killed`,
    /// `recycle_quarantined_idle`, g17/queue/compute.rs:2497-2550, from
    /// `service_compute_pools`, g17/runtime.rs:5268-5269; "Keep the killed graph until
    /// processor stop", g17/runtime/compute_exit.rs:419-422), and releases its pool only after
    /// the kill (`vacate_candidate`, compute.rs:2455-2466). Kept in the quarantine while firmware
    /// still holds an item of it, and until firmware stops if it does not take the graph's
    /// FreeListRelease.
    pub(crate) fn leave_quarantine(mut g: KBox<Self>, fw: &Firmware, stopped: bool) {
        let qid = g.qid;
        match quarantine_exit(stopped, || g.items_consumed()) {
            QuarantineExit::Free => {
                fw.finish_slot(qid);
                g.unbind_pinned_vm();
                /* A killed context's scheduler page stays out of the allocator when its last
                 * holder goes (`SksmContext`, `KilledSchedPages`). */
                drop(g);
                fw.free_qid(qid);
            }
            QuarantineExit::Keep => fw.quarantine_sksm_comp_graph(g),
            QuarantineExit::Recycle => {
                if g.pool_used && !g.ctx.release_freelist(g.fl_gen, g.fl_slot) {
                    g.held_until_stop = true;
                    fw.quarantine_sksm_comp_graph(g);
                    return;
                }
                fw.finish_slot(qid);
                g.reset_for_pool();
                g.unbind_pinned_vm();
                /* Firmware runs nothing of its work any more. */
                g.last_target_stamp = None;
                g.kill_cookie = 0;
                drop(g.quarantine_claim.take());
                /* Its kicks ran: firmware bound the queue to the quarantined owner's context,
                 * which the pooled graph keeps until its next owner's binding is consumed. */
                drop(g.ctx.consumed());
                fw.return_sksm_comp_graph(g);
                fw.release_killed_sched_page(qid);
                fw.free_qid(qid);
            }
        }
    }

    fn is_drained(&self) -> bool {
        if self.submitted == 0 {
            return true;
        }
        if !self.items_consumed() {
            return false;
        }
        let Some(target) = self.last_target_stamp else {
            return true;
        };
        target_stamp_drained(self.stored_stamp(), Some(target), self.is_m5)
    }

    /// Whether firmware's completed counter (`fl_ctrl + 0x54` on G17P, `+ 0x74` on M5) matches
    /// the host's submitted counter (`fl_state + 0`), read twice with acquire fences so a torn
    /// unaligned 8-byte carry cannot pass (stock `ComputePool::counters_settled`,
    /// g17/freelist.rs:1264-1280).
    fn freelist_counters_settled(&self) -> bool {
        let completed_off = if self.is_m5 { 0x74 } else { 0x54 };
        let read_completed = || -> [u8; 8] {
            let mut bytes = [0u8; 8];
            self.fl_ctrl.sync_for_cpu(0x40, 64);
            // SAFETY: `fl_ctrl` is a 16 KiB coherent DMA page; `completed_off + 8 <= 0x80`.
            unsafe {
                let ptr = self.fl_ctrl.cpu.add(completed_off);
                for (i, b) in bytes.iter_mut().enumerate() {
                    *b = core::ptr::read_volatile(ptr.add(i));
                }
            }
            bytes
        };
        self.fl_state.sync_for_cpu(0, 64);
        // SAFETY: `fl_state` is a 16 KiB coherent DMA page; offset 0 holds the u64 submitted count.
        let submitted = unsafe {
            u64::from_le(core::ptr::read_volatile(self.fl_state.cpu.cast::<u64>()))
        };
        core::sync::atomic::fence(Ordering::Acquire);
        let first = read_completed();
        core::sync::atomic::fence(Ordering::Acquire);
        let second = read_completed();
        core::sync::atomic::fence(Ordering::Acquire);
        u64::from_le_bytes(first) == submitted && second == first
    }

    /// Whether this graph's free-list pool is safe for immediate `FreeListRelease` on G17P.
    fn pool_settled(&self) -> bool {
        self.is_m5 || !self.pool_used || self.freelist_counters_settled()
    }

    /// Firmware consumed every item published on the queue (its done and read cursors).
    fn items_consumed(&self) -> bool {
        self.graph.sync_for_cpu(SKSM_GRAPH_CURSORS_OFF, 0x80);
        // SAFETY: `SKSM_GRAPH_CURSORS_OFF + 0x80 <= 0xc000`.
        unsafe {
            let done = u32::from_le(core::ptr::read_volatile(
                self.graph.cpu.add(SKSM_GRAPH_CURSORS_OFF).cast::<u32>(),
            ));
            let read = u32::from_le(core::ptr::read_volatile(
                self.graph
                    .cpu
                    .add(SKSM_GRAPH_CURSORS_OFF + 0x30)
                    .cast::<u32>(),
            ));
            done == self.item_prod && read == self.item_prod
        }
    }

    /// The raw completion stamp firmware stored last for the queue.
    fn stored_stamp(&self) -> u32 {
        self.support.sync_for_cpu(SKSM_SUPPORT_STAMP_OFF, 64);
        // SAFETY: `SKSM_SUPPORT_STAMP_OFF + 4 <= PAGE_SIZE`.
        unsafe {
            u32::from_le(core::ptr::read_volatile(
                self.support.cpu.add(SKSM_SUPPORT_STAMP_OFF).cast::<u32>(),
            ))
        }
    }

    /// Whether the firmware failed a command of this queue (`fault`, the newest reported one's
    /// stamp, `StampSlot::compute_fault`) and still holds commands of it that never run
    /// (`compute_fault_pending`).
    fn fault_pending(&self, fault: Option<u32>) -> bool {
        let Some(target) = self.last_target_stamp else {
            return false;
        };
        fault.is_some()
            && self.submitted != 0
            && compute_fault_pending(fault, self.items_consumed(), self.stored_stamp(), target)
    }
}

/// Whether a graph with optional last target stamp has drained past it.
pub(crate) fn target_stamp_drained(cur: u32, target: Option<u32>, is_m5: bool) -> bool {
    target.is_none_or(|t| crate::target::stamp_passed(cur, t, is_m5))
}

/// Whether a compute queue's commands still wait on a failure the firmware reported: stock's
/// `Queue::fault_pending` (g17/queue/compute.rs:1018-1028), which `compute_failed` asks of
/// every compute queue of a closed context (g17/runtime/compute_exit.rs:742-747). `fault` is the
/// newest failed command's raw stamp (`StampSlot::note_compute_fault`), which only a firmware
/// compute fault sets, as only `Event::ComputeFault` and a compute `Event::ChannelError` set
/// stock's (`Queue::note_fault`, g17/event.rs:82-97, g17/runtime/events.rs:108-116); a restart
/// that finds a VM guilty does not. The fault stays pending until the queue's commands are
/// witnessed retired: firmware consumed all of its items (`consumed`) and the stored stamp
/// (`stored`), or the fault's own when newer, covers the newest command's (`target`, 0 for
/// none), as stock's witness (`witness_stamp`, `quarantined_retired`,
/// g17/queue/compute.rs:1030-1037, g17/queue/compute/retirement.rs:206-226).
pub(crate) const fn compute_fault_pending(
    fault: Option<u32>,
    consumed: bool,
    stored: u32,
    target: u32,
) -> bool {
    let Some(fault) = fault else {
        return false;
    };
    let witness = if crate::fence::stamp_newer(fault, stored) {
        fault
    } else {
        stored
    };
    !(consumed && (target == 0 || witness.wrapping_sub(target) < 0x8000_0000))
}

impl PooledGraph for SksmComputeGraph {
    fn warm(&self) -> bool {
        self.bulk.is_some()
    }
    fn named_asid(&self) -> u32 {
        self.mapped_asid
    }
    fn firmware_done(&self) -> bool {
        self.is_drained()
    }
    fn shrink(&mut self) {
        self.free_bulk();
    }
    fn scrub_pending(&self) -> bool {
        self.bulk.is_some() && self.bulk_scrub.pending()
    }
    fn begin_scrub(&mut self) -> Option<BulkScrubJob> {
        self.begin_bulk_scrub()
    }
    fn finish_scrub(&mut self, gen: u32, ok: bool) {
        self.bulk_scrub.finish(gen, ok);
    }
}

impl Drop for SksmComputeGraph {
    fn drop(&mut self) {
        /* Before the pinned VM (whose status page the slot writes) and the stamp cell go. */
        self.fw.finish_slot(self.qid);
        self.unbind_pinned_vm();
        self.fw.unregister_sksm_queue(self.qid);
        self.fw.unmap_lower_ranges(&self.layout().lower_ranges());
    }
}

/// The SKSM render graph of one `(TA, FS)` render pair: its retained set and its bulk.
///
/// The retained set is every object firmware's install of the pair names, directly or through
/// its queue records: both kick rings, the descriptors, `queues` (both QueueRecords, the
/// PointerBlocks, the JobList and both item rings), both support (stamp) pages, the
/// configuration and announcement records, the PB graph (the pair's PB descriptor names its page
/// list), the metrics page the PB graph names, and the free-list control and state; both records
/// also name the queue's context (`SksmContext`), which the graph holds while they name it.
/// On G17P the records move with the binding: the old object stays pinned until the new
/// configuration is consumed, then waits for a later scheduler release in the cache pool.
/// The rest of the retained set and the pair's QIDs stay allocated for the device's lifetime.
/// Stock keeps a render ring's storage for the device's lifetime once an entry was written
/// (`g17/kick.rs` `RenderRings`: "Written rings stay retired"), keeps a parked pair's installed
/// addresses and last scheduler page
/// (`g17/queue/render/parked.rs` `ParkedPair`), and keeps a render pool's control and state
/// objects when it gives its backing back (`g17/freelist.rs` `RenderPool::vacate`).
///
/// The bulk is the per-render state, the PB scratch and discard pages, the TVB, the target
/// records and TPC, and the USC pool (`SksmRenderBulk`). The idle shrink frees it once the pair's
/// free list was released, as stock gives a vacated render pool's backing back
/// (`RenderPool::vacate`) and drops a parked pair's per-binding memory (`ParkedPair`,
/// `RetiredBinding`), and the next checkout re-creates it (`restore_bulk`).
pub(crate) struct SksmRenderGraph {
    fw: Arc<Firmware>,
    /// The retained firmware objects' charge against the device memory budget
    /// (`charge_retained`), held while the graph is pooled or quarantined too.
    _retained_charge: gem::MemReservation,
    pub(crate) slot_id: u32,
    is_m5: bool,
    g17p_compact: bool,
    is_v26b123: bool,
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
    ta_kick_ring: FwObj,
    ta_kick_gva: u64,
    fs_kick_ring: FwObj,
    fs_kick_gva: u64,
    /// The TA and FS commands of each ring slot, write-combined and never cleaned (stock
    /// g17/queue/render/memory.rs:157-170); on M5 `template` writes them.
    descriptors: FwObj,
    /// M5: the pair's command templates (`template::encode`).
    template: Option<KVBox<template::TemplateSlot>>,
    desc_gva: u64,
    queues: FwObj,
    /// The object firmware last ran, until it consumes a kick using the replacement.
    previous_queues: Option<FwObj>,
    /// The pair's submission count at the last queue-object change. The count itself
    /// stays with the physical pair so a rebind never repeats QueueConfig.install.
    binding_start: u64,
    ta_qva: u64,
    fs_qva: u64,
    ta_support: FwObj,
    fs_support: FwObj,
    records: FwObj,
    /// The context the TA and FS records name and the one still bound by firmware.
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
    /// Shared with the SKSM event worker from first render publication until release.
    tvb_growth: Arc<Mutex<tvb::Growth>>,
    tvb_published: bool,
    /// Last failed M5 promotion or G17P busy growth. The next attempt waits
    /// `TVB_GROWTH_RETRY` from then.
    tvb_deferred: Option<Instant<Monotonic>>,
    /// M5: the TA mesh rendering buffer, allocated in the bound VM's window at the graph's first
    /// task-stage render (`mesh_storage_register`) and kept until the graph leaves that VM.
    mesh_storage: Option<GrownObj>,
    state_gva: u64,
    target_rec_gva: u64,
    target_bytes: usize,
    tpc_gva: u64,
    /// The records and TPC object renders use: the bulk's default objects, or grown ones.
    targets: SksmTargets,
    fl_ctrl: FwObj,
    fl_state: FwObj,
    /// `None` once the idle shrink freed it.
    bulk: Option<SksmRenderBulk>,
    /// Whether the bulk may go to the next VM as it is (`BulkScrub::usable`).
    bulk_scrub: BulkScrub,
    /// G17P: bytes of the graph's USC pool.
    rpool_bytes: usize,
    /// M5: the pool this owner's renders run with, built to their plans
    /// (`ensure_m5_render_pool`); G17P: the one built for its queue's ray-query reservation
    /// (`ensure_g17p_render_pool`). `None` before the owner's first render (G17P: while its
    /// renders run on the default pool) and once the graph leaves its VM.
    plan_pool: Option<GrownPool>,
    /// A render ran since the pool in use was installed, so firmware has used its free list.
    plan_pool_used: bool,
    ta_item_prod: u32,
    fs_item_prod: u32,
    ta_rec_item_end: [Option<u32>; SKSM_RENDER_REC_SLOTS],
    fs_rec_item_end: [Option<u32>; SKSM_RENDER_REC_SLOTS],
    last_target_stamp: Option<u32>,
    submitted: u64,
    /// Since when (ns) a command has waited for a WorkNode (`claim_sksm_wn`).
    wn_since: Option<u64>,
    /// Since when (ns) a command has waited for room on a full work ring (`Queue::await_fw`).
    room_since: Option<u64>,
    /// The graph's firmware object ID, the predecessor of each of its renders' IDs
    /// (`cmd::render_object_ids`).
    obj_pred: u32,
    m5_installed: bool,
    /// The TA and FS item producers an M5 install was published up to, the reset generation it
    /// was published in and when (ns), until firmware consumed it (`Queue::install_m5_render`).
    m5_install_end: Option<((u32, u32), u64, u64)>,
    /// Since when (ns) a command has waited for a record slot it reuses (`rec_consumed`).
    consume_since: Option<u64>,
    /// The profile the TA and FS queue records hold.
    policy: SksmPolicy,
    /// The process the TA and FS queue records and QueueConfigs name.
    owner_pid: u32,
    /// The outer work rings (one bit per priority class) the pair was published on; its first
    /// work slots on a ring are marked first (stock g17/queue/render.rs:1598-1610, 1802). On M5
    /// an installation or configuration is the first publication on a ring.
    started: u8,
    /// The class the pair was registered at (G17P) or its host port configured for (M5); a
    /// class change registers it again (stock g17/queue/render.rs:391-392, 1686-1689).
    registered: Option<u8>,
    /// Warm-restart sleep epoch for which `registered` was established; advancing
    /// `Firmware::sleep_epoch` clears `registered` so the pair re-registers after deep sleep.
    registered_sleep_epoch: u64,
    /// The cluster the parameter buffer state names (`set_cluster_affinity`).
    cluster_affinity: u32,
    aux_fb_dirty: [bool; SKSM_RENDER_SLOTS_MAX],
    kill_cookie: u64,
    quarantine_rgen: u64,
    pinned_vm: Option<Arc<Vm>>,
    /// While quarantined: the claim of the file whose queue left the graph there.
    quarantine_claim: Option<QuotaClaim>,
    /// As for compute (`SksmComputeGraph::held_until_stop`).
    pub(crate) held_until_stop: bool,
    /// `ta_qid` and `fs_qid`. Last, so they go back only after every other field is dropped.
    _qids: RenderQids,
}

/// The bulk of an SKSM render graph, at the pair's fixed GPU VAs, with the device memory charge
/// for it.
struct SksmRenderBulk {
    /// Per-slot deflake, TA and FS status and aux_fb (`sksm_render_slots` x 0x18000).
    state_obj: FwObj,
    /// PB scratch, then PB discard pages.
    pb_aux: PinnedPages,
    tvb: PinnedPages,
    /// Per-slot target records (`sksm_render_slots` x `DEFAULT_RECORD_STRIDE`).
    target_rec: FwObj,
    /// TPC (and, on M5, GTP slices).
    target: PinnedPages,
    /// G17P: the graph's USC pool (an M5 render graph has none).
    rpool: Option<PinnedPages>,
    /// `SksmRenderLayout::pinned_bytes` held against the device memory budget.
    _charge: gem::MemReservation,
}

impl SksmRenderBulk {
    /// Charge, allocate and seed the bulk of the graph laid out at `lay`, for `create` and
    /// `restore_bulk` alike. The state and target records objects come with their lower-table
    /// aliases, which they remove when dropped.
    fn new(
        ddev: &AuroraDrmDevice<kernel::drm::Registered>,
        fw: &Firmware,
        lay: &SksmRenderLayout,
    ) -> Result<Self> {
        /* A kernel object: counted towards the device's limit, never refused (`gem::Ledger`). */
        let charge = ddev.registration_data_with(|reg| {
            gem::MemReservation::kernel(&reg.ledger, lay.pinned_bytes() as u64)
        });
        let dev = {
            let bound_dev: &Device<Bound> = ddev.as_ref().as_ref();
            bound_dev.as_raw()
        };
        let (state_gva, state_bytes) = lay.range(RendObj::State);
        /* Per-slot status, auxiliary and viewport state: write-combined, as stock maps it
         * (g17/queue/render/generation.rs:117-123). */
        let state_obj = fw.alloc_fw_obj_with_lower_wc_nosync(state_bytes as usize, state_gva)?;
        let pb_aux = PinnedPages::new(dev, SKSM_PB_AUX_BYTES)?;
        /* TVB parameter blocks, mapped with 32 KiB guard pages in the compact window */
        let tvb = PinnedPages::new(dev, lay.tvb_bytes())?;
        /* Target records for tilemap/layermeta/heapmeta, followed by TPC (+ M5 GTP slices)
         * cleanly past them (below the TVB). The records are write-combined, as stock maps them
         * (g17/buffer/target.rs:272-276): each render clears its own with plain stores. */
        let (target_gva, target_rec_bytes) = lay.range(RendObj::TargetRec);
        let target_rec =
            fw.alloc_fw_obj_with_lower_wc_nosync(target_rec_bytes as usize, target_gva)?;
        let target = PinnedPages::new(dev, lay.target_bytes())?;
        /* G17P: the render USC pool with seeded page tables. */
        let rpool = match lay.pool() {
            Some(pool) => {
                let mem = PinnedPages::new(dev, pool.total)?;
                pool.seed_tables(&mem)?;
                Some(mem)
            }
            None => None,
        };
        Ok(Self {
            state_obj,
            pb_aux,
            tvb,
            target_rec,
            target,
            rpool,
            _charge: charge,
        })
    }
}

/// An SKSM render graph's `(TA, FS)` QIDs, given back to the allocator when dropped.
///
/// The QIDs pick the pair, and the pair picks the lower-table VAs of the graph's objects
/// (`SksmRenderLayout`). Objects allocated with a lower alias remove it when they are dropped,
/// after `Drop for SksmRenderGraph` has run. Held as the graph's last field, the QIDs are free
/// only once all of those aliases are gone: a graph created on the same pair meanwhile cannot
/// have its own aliases removed by this one's objects.
struct RenderQids {
    fw: Arc<Firmware>,
    ta: u32,
    fs: u32,
}

impl Drop for RenderQids {
    fn drop(&mut self) {
        self.fw.free_qid(self.ta);
        self.fw.free_qid(self.fs);
    }
}

impl SksmRenderGraph {
    #[inline]
    fn layout(&self) -> SksmRenderLayout {
        SksmRenderLayout::new_for_compact(
            self.pb_layout,
            self.g17p_compact,
            self.has_gtp,
            crate::fw::sksm_render_pair_of(self.ta_qid),
        )
    }

    /// Every client-VM range this graph maps (from `SKSM_RENDER_MAPS`).
    fn client_ranges(&self) -> [(u64, u64); SKSM_RENDER_MAPS.len()] {
        self.layout().client_ranges()
    }

    /// Lower-table aliases `create` maps directly (from `SKSM_RENDER_MAPS`; objects allocated
    /// with their own lower alias remove it when dropped).
    fn lower_ranges(&self) -> [(u64, u64); SKSM_RENDER_MAPS.len()] {
        self.layout().lower_ranges()
    }

    /// Where the pages of `obj` come from. `EINVAL` for a bulk object of a shrunk graph.
    fn pages_of(&self, obj: RendObj) -> Result<MapPages<'_>> {
        let bulk = || self.bulk.as_ref().ok_or(EINVAL);
        Ok(match obj {
            RendObj::TaKickRing => MapPages::Pages(&self.ta_kick_ring.pages),
            RendObj::FsKickRing => MapPages::Pages(&self.fs_kick_ring.pages),
            RendObj::Descriptors => MapPages::Pages(&self.descriptors.pages),
            RendObj::State => MapPages::Pages(&bulk()?.state_obj.pages),
            RendObj::PbPageList => MapPages::Pages(
                self.pb_graph
                    .pages_slice(self.pb_layout.pages_off, self.pb_layout.page_bytes),
            ),
            RendObj::Metrics => MapPages::Pages(&self.metrics.pages),
            RendObj::PbScratch => MapPages::Pages(bulk()?.pb_aux.range(0, 4 * PAGE_SIZE)?),
            RendObj::PbDiscard => {
                MapPages::Pages(bulk()?.pb_aux.range(4 * PAGE_SIZE, 2 * PAGE_SIZE)?)
            }
            RendObj::Tvb => MapPages::Blocks {
                pages: bulk()?.tvb.pages(),
                n: self.tvb_blocks,
                blk: self.tvb_blk_bytes,
                stride: self.tvb_stride,
            },
            RendObj::TargetRec => MapPages::Pages(&bulk()?.target_rec.pages),
            RendObj::Tpc => MapPages::Pages(bulk()?.target.range(0, self.target_bytes)?),
            RendObj::Pool => match &bulk()?.rpool {
                Some(mem) => MapPages::Pages(mem.range(0, self.rpool_bytes)?),
                None => MapPages::None,
            },
        })
    }

    /// Map every entry of `SKSM_RENDER_MAPS` into `vm` and, at creation (`with_lower`), into
    /// the firmware lower table. On error the caller unmaps with `unbind_vm` (and, at creation,
    /// by dropping the graph).
    fn map_ranges(&self, vm: &Vm, with_lower: bool) -> Result {
        let lay = self.layout();
        for m in SKSM_RENDER_MAPS.iter() {
            let need_lower =
                m.lower || (self.is_m5 && self.g17p_compact && matches!(m.obj, RendObj::Metrics));
            map_graph_range(
                vm,
                &self.fw,
                lay.range(m.obj),
                m.perm(self.is_m5),
                with_lower && need_lower,
                self.pages_of(m.obj)?,
            )?;
        }
        Ok(())
    }

    /// Map the bulk's entries of `SKSM_RENDER_MAPS` into the firmware lower table, as creation
    /// does (`bind_vm` maps them into the client VM). On error the caller frees the bulk.
    fn map_bulk_lower(&self, vm: &Vm) -> Result {
        let lay = self.layout();
        for m in SKSM_RENDER_MAPS.iter().filter(|m| m.bulk && m.lower) {
            map_graph_range(
                vm,
                &self.fw,
                lay.range(m.obj),
                ClientPerm::None,
                true,
                self.pages_of(m.obj)?,
            )?;
        }
        Ok(())
    }

    /// Free the bulk of a pooled graph firmware has finished with (the idle shrink): its
    /// lower-table aliases go, with a TLBI, before its pages (the state and target records
    /// objects remove their own as they drop), then its charge goes back. A pooled graph is
    /// unbound from every client VM, its grown target objects already freed, and the retained
    /// set is untouched.
    fn free_bulk(&mut self) {
        if let Some(bulk) = self.bulk.take() {
            let ranges = self.layout().bulk_lower_ranges();
            release_after_unmap(|| self.fw.unmap_lower_ranges(&ranges), bulk);
            self.bulk_scrub.dropped();
        }
    }

    /// Zero the bulk of a graph given back with one a VM may have written, for the scrub worker,
    /// which holds the graph out of its pool slot meanwhile (`Firmware::run_sksm_scrub`). A bulk
    /// it fails to zero is not tried again: the next checkout that takes the graph makes its bulk
    /// anew.
    pub(crate) fn scrub_given_back(&mut self) {
        if self.bulk.is_none() {
            return;
        }
        let Some(gen) = self.bulk_scrub.begin() else {
            return;
        };
        let ok = self.scrub_bulk().is_ok();
        self.bulk_scrub.finish(gen, ok);
    }

    /// Re-create the bulk of a graph the idle shrink left with its retained set, as `create`
    /// creates it (`SksmRenderBulk::new`), and map its lower-table aliases. On M5 the PB
    /// descriptor is then installed as `create` installs it, over the PB page list the pair
    /// kept, and each owner's first render installs its pool (`ensure_m5_render_pool`); on G17P
    /// `bind_vm`, which every checkout runs next, installs the PB descriptor and the free list
    /// over the new pool for every owner, as `create` does. On failure the
    /// graph is left as it was, shrunk.
    fn restore_bulk(&mut self, ddev: &AuroraDrmDevice<kernel::drm::Registered>, vm: &Vm) -> Result {
        if self.bulk.is_some() {
            return Ok(());
        }
        let lay = self.layout();
        self.bulk = Some(SksmRenderBulk::new(ddev, &self.fw, &lay)?);
        if let Err(e) = self.map_bulk_lower(vm) {
            self.free_bulk();
            return Err(e);
        }
        /* Fresh from the page allocator and `fw_alloc`, pool seeded: `bind_vm` maps it without
         * a scrub. */
        self.bulk_scrub.fresh();
        if self.is_m5 {
            let (tvb_blocks, tvb_blk_bytes, _) = lay.tvb_geometry();
            self.fw.sksm_install_pb_desc(
                self.pb_slot,
                self.pb_page_list_client,
                (tvb_blocks * (tvb_blk_bytes / 0x8000)) as u32,
            );
        }
        self.fw.sync_and_tlbi_fw();
        Ok(())
    }

    /// G17P: blocks of the pool this owner's renders run on: the one built for its reservation,
    /// else the graph's default pool.
    fn g17p_pool_blocks(&self) -> usize {
        self.plan_pool
            .as_ref()
            .map_or(SKSM_G17P_RENDER_BLOCKS, |p| p.blocks)
    }

    /// Install a render plan pool allocated and seeded outside `Queue::inner` without allocating.
    /// Consumes `obj` only when installed; returns any replaced pool so the caller unmaps and
    /// drops it outside `Queue::inner`.
    fn install_render_pool_unlocked(
        &mut self,
        vm_id: u32,
        asid: u32,
        obj: &mut Option<GrownObj>,
        blocks: usize,
        pool: SksmPoolLayout,
    ) -> Result<Option<GrownPool>> {
        if self.mapped_vm_id != vm_id {
            return Err(EINVAL);
        }
        let already = if self.is_m5 {
            self.plan_pool.as_ref().is_some_and(|p| p.blocks >= blocks)
        } else {
            self.g17p_pool_blocks() >= blocks
        };
        if already {
            return Ok(None);
        }
        if self.plan_pool_used && !self.is_drained() {
            return Err(EAGAIN);
        }
        if self.plan_pool_used {
            if !self.ctx.release_freelist(self.fl_gen, self.fl_slot) {
                return Err(EIO);
            }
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
                    &self.fw,
                    self.fl_slot,
                    &self.fl_ctrl,
                    &self.fl_state,
                    submitted,
                );
            }
            self.fw.sync_and_tlbi_fw();
            self.fw
                .log_m5_render_pool_grown(self.fs_qid, asid, blocks, gva);
        } else {
            pool.reinstall_g17p(&self.fw, self.fl_slot, &self.fl_ctrl, &self.fl_state);
            self.fw.sync_and_tlbi_fw();
        }
        let old = self.plan_pool.replace(GrownPool { obj, blocks });
        self.plan_pool_used = false;
        Ok(old)
    }

    /// M5: whether this owner's pool holds `geometry` (stock `RenderPool::fits`,
    /// g17/freelist.rs:980-987).
    fn plan_pool_holds(&self, geometry: &PoolGeometry) -> bool {
        self.plan_pool
            .as_ref()
            .is_some_and(|p| p.blocks >= geometry.blocks)
    }

    /// Publish once per binding, before firmware can see a render. Recovery may
    /// replay a published pair, so the request's halt count follows the device.
    fn publish_tvb(&self, vm: &Arc<Vm>) {
        self.fw.register_tvb(
            self.pb_slot,
            tvb::Owner {
                token: self.pb_token,
                asid: self.mapped_asid,
                generation: vm.asid_generation(),
                vm: vm.clone(),
                pb: self.pb_graph.clone(),
                pb_layout: self.pb_layout,
                growth: self.tvb_growth.clone(),
            },
        );
    }

    /// Exclude the worker's cursor snapshot and commit before resetting or recycling
    /// the PB. A worker still mapping an extension owns only private, pinned state.
    fn unpublish_tvb(&mut self) {
        if self.tvb_published {
            let _growth = self.tvb_growth.lock();
            self.fw.unregister_tvb(self.pb_slot, self.pb_token);
            self.tvb_published = false;
        }
    }

    /// Remove every mapping of this graph from `vm`, and free its grown target objects, tiler
    /// heap extensions and M5 render pool, which only `vm` maps: the graph leaves `vm` only once
    /// no render may use them. The next `bind_vm` re-encodes the PB graph for the bulk's blocks
    /// alone. Never allocates.
    pub(crate) fn unbind_vm(&mut self, vm: &Vm) {
        self.unpublish_tvb();
        vm.unmap_internal_ranges(&self.client_ranges());
        self.targets.release(vm);
        let growth = core::mem::take(&mut *self.tvb_growth.lock());
        for ext in growth.exts {
            ext.discard(vm);
        }
        if let Some(pool) = self.plan_pool.take() {
            vm.unmap_internal_ranges(&[(pool.obj.gva, pool.obj.bytes)]);
        }
        self.plan_pool_used = false;
        if let Some(storage) = self.mesh_storage.take() {
            storage.discard(vm);
        }
        if self.mapped_vm_id == vm.id {
            self.mapped_vm_id = 0;
            /* A cancelled command's wait budget ends with this owner. */
            self.wn_since = None;
            self.room_since = None;
            self.consume_since = None;
        }
    }

    /// The target stamps firmware last wrote for this graph's TA and fragment queues.
    fn support_stamps(&self) -> (u32, u32) {
        self.ta_support.sync_for_cpu(SKSM_SUPPORT_STAMP_OFF, 64);
        self.fs_support.sync_for_cpu(SKSM_SUPPORT_STAMP_OFF, 64);
        // SAFETY: `ta_support` & `fs_support` are PAGE_SIZE coherent DMA pages and
        // `SKSM_SUPPORT_STAMP_OFF + 64 <= PAGE_SIZE`.
        unsafe {
            (
                u32::from_le(core::ptr::read_volatile(
                    self.ta_support
                        .cpu
                        .add(SKSM_SUPPORT_STAMP_OFF)
                        .cast::<u32>(),
                )),
                u32::from_le(core::ptr::read_volatile(
                    self.fs_support
                        .cpu
                        .add(SKSM_SUPPORT_STAMP_OFF)
                        .cast::<u32>(),
                )),
            )
        }
    }

    /// Return the already-installed M5 TA mesh rendering buffer register value without allocating.
    fn mesh_storage_register_noalloc(&self) -> Result<u64> {
        let storage = self.mesh_storage.as_ref().ok_or(ENOMEM)?;
        Ok((storage.gva & 0xffff_ffff_ffff) | (crate::target::MESH_STORAGE_CHUNKS << 48))
    }

    const M5_PB_PEAK_PAGES: usize = 0x340;
    const M5_PB_RESET: usize = 0x360;

    fn m5_pb_word(&self, off: usize) -> u32 {
        // SAFETY: aligned words of the M5 PB control, kept by this graph.
        unsafe {
            u32::from_le(core::ptr::read_volatile(
                self.pb_graph.cpu.add(off).cast::<u32>(),
            ))
        }
    }

    fn m5_inventory(&self) -> [u32; 4] {
        [0x300, 0x304, 0x308, Self::M5_PB_RESET].map(|o| self.m5_pb_word(o))
    }

    /// M5 busy growth belongs to firmware. Sample only on the next
    /// submission after exact retirement, keeping the peak across handoff.
    fn idle_heap_target(&self) -> Option<usize> {
        if !self.is_drained() {
            return None;
        }
        let peak = self.m5_pb_word(Self::M5_PB_PEAK_PAGES);
        self.pb_layout.m5_idle_target(peak, self.tvb_blocks)?;
        let blocks = self.tvb_blocks + self.tvb_growth.try_lock()?.grown;
        let target = self.pb_layout.m5_idle_target(peak, blocks)?;
        if self
            .tvb_deferred
            .is_some_and(|t| Instant::<Monotonic>::now() - t < TVB_GROWTH_RETRY)
        {
            return None;
        }
        Some(target)
    }

    /// Queue lock, no stamps pending and both item rings drained, or after
    /// release acknowledgment. No engine can take a block during this update.
    fn install_idle_heap(
        &self,
        blocks: usize,
        added: impl ExactSizeIterator<Item = u64>,
        read: usize,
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
        self.fw
            .sksm_install_pb_desc(self.pb_slot, self.pb_page_list_client, pages);
    }

    /// G17P: read firmware's high-water page count (`Control.max_pages`) and return the automatic
    /// tiler heap target when twice the peak no longer fits. Checks every render during early
    /// binding warm-up and every eighth render thereafter while below `G17P_PB_NORMAL_BLOCKS`.
    fn g17p_auto_tvb_target(&self) -> Option<usize> {
        let blocks = self.tvb_blocks + self.tvb_growth.lock().grown;
        if blocks >= cmd::G17P_PB_NORMAL_BLOCKS {
            return None;
        }
        let since_bind = self.submitted.wrapping_sub(self.binding_start);
        if since_bind == 0 || (since_bind >= 8 && since_bind % 8 != 0) {
            return None;
        }
        if self
            .tvb_deferred
            .is_some_and(|t| Instant::<Monotonic>::now() - t < TVB_GROWTH_RETRY)
        {
            return None;
        }
        self.pb_graph.sync_for_cpu(cmd::G17P_PB_MAX_PAGES_OFF, 64);
        // SAFETY: `pb_graph` covers `G17P_PB_CONTROL + 0x80`; firmware writes `max_pages` at +0x40.
        let used_pages = unsafe {
            u32::from_le(core::ptr::read_volatile(
                self.pb_graph
                    .cpu
                    .add(cmd::G17P_PB_MAX_PAGES_OFF)
                    .cast::<u32>(),
            ))
        };
        g17p_tvb_auto_target(used_pages as usize, blocks)
    }

    /// G17P: what a render does about the tiler heap before it runs, as stock plans
    /// `host_growth_target` (`tvb_step` / `tvb_auto_step`). Never allocates; a growth the device's
    /// memory does not admit is noted (`tvb_deferred`) and not tried again for `TVB_GROWTH_RETRY`.
    fn tvb_growth(
        &mut self,
        ddev: &AuroraDrmDevice<kernel::drm::Registered>,
        required: usize,
        mandatory: bool,
    ) -> TvbStep {
        let blocks = self.tvb_blocks + self.tvb_growth.lock().grown;
        if blocks >= required {
            return TvbStep::Hold;
        }
        let idle = self.is_drained();
        let now = Instant::<Monotonic>::now();
        let deferred = self
            .tvb_deferred
            .is_some_and(|t| now - t < TVB_GROWTH_RETRY);
        let bytes = ((required - blocks) * self.tvb_blk_bytes) as u64;
        let admitted = (idle && mandatory)
            || ddev.registration_data_with(|reg| {
                let limit = reg.ledger.device_limit();
                reg.ledger.device_used().saturating_add(bytes) <= limit - limit / 8
            });
        let step = if mandatory {
            tvb_step(blocks, required, idle, deferred, admitted)
        } else {
            tvb_auto_step(blocks, required, idle, deferred, admitted)
        };
        if step == TvbStep::Defer {
            self.tvb_deferred = Some(now);
        }
        step
    }

    /// Publish a prepared extension while the queue, growth lock and kick gate
    /// exclude other publishers. The caller retains the backing through unbind.
    fn install_tvb_growth(&self, blocks: usize, added: &[u64], idle: bool) -> Result {
        let size = self.pb_graph.size;
        self.pb_graph.sync_for_cpu(cmd::G17P_PB_CONTROL, 64);
        self.pb_graph
            .sync_for_cpu(cmd::G17P_PB_BLOCK_TABLE, cmd::G17P_PB_BLOCK_SLOTS * 8);
        // SAFETY: `pb_graph` is the G17P PB graph `create` encoded, `size` bytes; this queue holds
        // the pair. The block table and control are read as firmware last wrote them.
        let pb = unsafe { core::slice::from_raw_parts_mut(self.pb_graph.cpu, size) };
        let grown = cmd::encode_sksm_pb_growth(pb, blocks, added, idle)?;
        self.pb_graph
            .clean_range(cmd::G17P_PB_BLOCK_TABLE, cmd::G17P_PB_BLOCK_SLOTS * 8);
        if grown.pages.is_some() {
            self.pb_graph.clean_range(0, 0xc0);
            self.pb_graph
                .clean_range(cmd::G17P_PB_PAGE_LIST, self.pb_layout.page_bytes);
        }
        /* The blocks are in the table before the inventory names them: `total`, then
         * `committed`. */
        shim::dsb_sy();
        put_u32(pb, cmd::G17P_PB_CONTROL, grown.total);
        self.pb_graph.clean_range(cmd::G17P_PB_CONTROL, 64);
        shim::dsb_sy();
        put_u32(pb, cmd::G17P_PB_CONTROL + 4, grown.total);
        self.pb_graph.clean_range(cmd::G17P_PB_CONTROL, 64);
        shim::dsb_sy();
        if let Some(pages) = grown.pages {
            self.fw
                .sksm_install_pb_desc(self.pb_slot, self.pb_page_list_client, pages);
        }
        Ok(())
    }

    /// GPU VA and kernel address of the records object renders use: a grown one, or `bulk`'s.
    #[inline]
    fn records_in_use(&self, bulk: &SksmRenderBulk) -> (u64, *mut u8, usize) {
        self.targets.records().unwrap_or((
            self.target_rec_gva,
            bulk.target_rec.cpu,
            bulk.target_rec.size,
        ))
    }

    /// GPU VA of the TPC object renders use.
    #[inline]
    fn tpc_in_use(&self) -> u64 {
        self.targets.tpc_va().unwrap_or(self.tpc_gva)
    }

    /// Unmap the graph from the VM the quarantine held, which may go now: firmware may have seen
    /// its ASID up to here (`Vm::note_asid_fence`).
    pub(crate) fn unbind_pinned_vm(&mut self) {
        if let Some(vm) = self.pinned_vm.take() {
            vm.note_asid_fence(self.fw.control_fence());
            self.unbind_vm(&vm);
        }
    }

    /// Whether the quarantine can let this graph go (`quarantine_settled`).
    pub(crate) fn can_reclaim(
        &self,
        cur_rgen: u64,
        stopped: bool,
        was_killed: impl Fn(u64) -> bool,
    ) -> bool {
        if self.held_until_stop {
            return stopped;
        }
        let killed = self.kill_cookie != 0;
        quarantine_settled(
            killed,
            killed && was_killed(self.kill_cookie),
            || self.is_drained(),
            cur_rgen > self.quarantine_rgen,
            stopped,
        )
    }

    /// The pair's QIDs: tiling, fragment.
    pub(crate) fn qids(&self) -> [u32; 2] {
        [self.ta_qid, self.fs_qid]
    }

    /// Return the bulk to its freshly created state: zero its data pages, state and target
    /// records, and rewrite the render pool page tables, which the previous owner could write
    /// (they hold its renders' parameter, tiling and scratch memory).
    fn scrub_bulk(&self) -> Result {
        let bulk = self.bulk.as_ref().ok_or(EINVAL)?;
        bulk.pb_aux.zero(0, SKSM_PB_AUX_BYTES)?;
        bulk.tvb.zero(0, self.tvb_blocks * self.tvb_blk_bytes)?;
        bulk.target.zero(0, self.target_bytes)?;
        if let (Some(pool), Some(mem)) = (self.layout().pool(), &bulk.rpool) {
            mem.zero(
                pool.table_bytes,
                self.rpool_bytes.saturating_sub(pool.table_bytes),
            )?;
            pool.reseed_tables(mem)?;
        }
        zero_fw_obj(&bulk.state_obj);
        zero_fw_obj(&bulk.target_rec);
        Ok(())
    }

    /// Return every other page this graph maps into a client VM to its freshly created state:
    /// zero the kick rings, descriptors and metrics, and rewrite the PB graph, which the
    /// previous owner could write.
    fn scrub_retained(&mut self) {
        if self.is_m5 {
            /* Read-only to the client on M5: the KickEntry the next kick names as its parent
             * (TA and FS entries are both indexed by the TA queue's kick timestamp) stays as
             * firmware last saw it. */
            let parent = kick_entry_off(self.fw.qid_last_ts(self.ta_qid));
            zero_fw_obj_except(&self.ta_kick_ring, parent, 0x200);
            zero_fw_obj_except(&self.fs_kick_ring, parent, 0x200);
        } else {
            /* Read-write to the client on G17P: all zero, as `create` leaves them. A render kick
             * always names `ts - 1`, the entry of a fresh ring too (drm/asahi's G17 synthetic
             * parent), so the next owner's first kick needs nothing of the previous owner's. */
            zero_fw_obj(&self.ta_kick_ring);
            zero_fw_obj(&self.fs_kick_ring);
        }
        zero_fw_obj(&self.descriptors);
        if let Some(t) = self.template.as_deref_mut() {
            t.forget_slots();
        }
        zero_fw_obj(&self.metrics);

        let mut block_gvas = [0u64; 48];
        let n = self.tvb_blocks.min(block_gvas.len());
        for (i, bva) in block_gvas.iter_mut().take(n).enumerate() {
            *bva = self.tvb_gva + (i as u64) * self.tvb_stride;
        }
        // SAFETY: `pb_graph.cpu` covers `pb_graph.size` bytes, the PB graph `create` encoded.
        let pb = unsafe { core::slice::from_raw_parts_mut(self.pb_graph.cpu, self.pb_graph.size) };
        if self.is_m5 {
            /* M5: the client-writable page list only; firmware's PB state is reset through the
             * control block the return path re-armed. */
            cmd::encode_sksm_pb_page_list(pb, self.pb_layout, &block_gvas[..n]);
            self.pb_graph
                .clean_range(self.pb_layout.pages_off, self.pb_layout.page_bytes);
        } else {
            /* G17P: the whole PB graph as `create` encodes it (page list, control, counter and
             * scene state), installed again by `bind_vm`. */
            cmd::encode_sksm_pb_graph(
                pb,
                self.pb_layout,
                self.pb_graph.gpu_va,
                self.pb_page_list_client,
                self.metrics_client_gva,
                self.metrics.gpu_va,
                &block_gvas[..n],
                self.pb_scratch_gva,
                self.pb_discard_gva,
                self.pb_slot,
            );
            self.pb_graph.clean_all();
        }
    }

    fn bind_vm(&mut self, vm: &Vm) -> Result {
        if self.mapped_vm_id == vm.id {
            return Ok(());
        }
        /* Nothing the previous owner could read or write may reach the next one. The bulk holds
         * nothing a VM wrote since it was allocated or scrubbed: the checkout replaced any other
         * (`BulkScrub`), and a dirty one is never mapped. The retained set is cleared here. */
        if !self.bulk_scrub.usable() {
            return Err(EINVAL);
        }
        self.scrub_retained();
        self.bulk_scrub.mapped();
        self.map_ranges(vm, false)?;
        if self.is_m5 {
            /* M5: the new owner's pool comes with its first render (`ensure_m5_render_pool`).
             * The PB keeps its descriptor and is reset through the control block the return path
             * re-armed. */
        } else {
            /* G17P: then, in `create`'s order, the PB descriptor and the freelist over the
             * re-encoded PB graph and pool tables are installed again, as for a fresh graph. */
            let (tvb_blocks, tvb_blk_bytes, _) = self.layout().tvb_geometry();
            self.fw.sksm_install_pb_desc(
                self.pb_slot,
                self.pb_page_list_client,
                (tvb_blocks * (tvb_blk_bytes / 0x8000)) as u32,
            );
            if let Some(pool) = self.layout().pool() {
                pool.install(&self.fw, self.fl_slot, &self.fl_ctrl, &self.fl_state);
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
        Ok(())
    }

    /// Name `affinity` as the pair's cluster in its parameter buffer state. Stock builds a pair
    /// whose affinity changes anew (g17/queue/render.rs:4210-4216); a graph changes owner only
    /// while idle, so its state is written in place before its first render for the new owner.
    fn set_cluster_affinity(&mut self, affinity: u32) {
        if self.cluster_affinity == affinity {
            return;
        }
        // SAFETY: `pb_graph` covers the parameter buffer state, its first 0xc0 bytes.
        unsafe {
            core::ptr::write_volatile(
                self.pb_graph
                    .cpu
                    .add(SKSM_PB_CLUSTER_AFFINITY_OFF)
                    .cast::<u32>(),
                affinity.to_le(),
            );
        }
        self.pb_graph.clean_range(0, 64);
        self.cluster_affinity = affinity;
    }

    /// A render graph for `pair`, the owner-local index of the queue's render pair: a pooled one
    /// where the pool has one, else a new one.
    #[allow(clippy::too_many_arguments)]
    fn checkout_or_create(
        ddev: &AuroraDrmDevice<kernel::drm::Registered>,
        fw: Arc<Firmware>,
        vm: &Vm,
        spec: &ChipSpec,
        policy: &SksmPolicy,
        owner_pid: u32,
        ctx: &Arc<SksmContext>,
        render_stamp_slot: &Arc<StampSlot>,
        pair: usize,
    ) -> Result<KBox<Self>> {
        let affinity = if spec.is_m5_family() {
            render_cluster_affinity(pair, crate::chip::m5_board().clusters)
        } else {
            0
        };
        let (slot_id, existing) = fw.checkout_sksm_render_slot()?;
        if let Some(mut sr) = existing {
            /* A bulk the scrub worker has not zeroed (or could not) goes, and a fresh one replaces
             * it (`BulkScrub`). The checkout takes such a graph only when no free slot holds one
             * whose bulk is ready (`render_checkout_slot`), and never one the worker holds: its
             * slot is in use until the worker gives it back. */
            if !sr.bulk_scrub.usable() {
                sr.free_bulk();
            }
            /* A graph the idle shrink left with its retained set gets its bulk back first. */
            if let Err(e) = sr.restore_bulk(ddev, vm) {
                /* Back to its slot as it was: its retained set stays with the pair. */
                fw.return_sksm_render_graph(slot_id, Some(sr));
                return Err(e);
            }
            if let Err(e) = sr.bind_vm(vm) {
                /* Firmware's install of the pair still names this graph: never free it. Unbound,
                 * it keeps no owner, so the next checkout scrubs and maps it again. */
                sr.unbind_vm(vm);
                fw.return_sksm_render_graph(slot_id, Some(sr));
                return Err(e);
            }
            if sr.is_m5 || sr.is_v26b123 {
                sr.set_policy(policy);
                sr.set_owner(owner_pid);
                sr.set_context(ctx);
            } else if let Err(e) = sr.rebind_g17p_queues(spec, policy, owner_pid, ctx) {
                sr.unbind_vm(vm);
                fw.return_sksm_render_graph(slot_id, Some(sr));
                return Err(e);
            }
            sr.set_cluster_affinity(affinity);
            render_stamp_slot.set_base(sr.stamp_base);
            fw.register_slot(
                sr.fs_qid,
                render_stamp_slot.clone(),
                (sr.fs_support.cpu as usize) + SKSM_SUPPORT_STAMP_OFF,
                vm.asid(),
                sr.ta_qid,
                Some(sksm_render_watch(&sr)),
            );
            return Ok(sr);
        }
        match Self::create(
            ddev,
            fw.clone(),
            slot_id,
            vm,
            spec,
            policy,
            owner_pid,
            ctx,
            render_stamp_slot,
        ) {
            Ok(mut sr) => {
                sr.set_cluster_affinity(affinity);
                Ok(sr)
            }
            Err(e) => {
                fw.return_sksm_render_graph(slot_id, None);
                Err(e)
            }
        }
    }

    fn queues_published(&self) -> bool {
        self.submitted != self.binding_start
    }

    /// A G17P queue record is immutable from the moment it is registered, including
    /// across idle checkouts and recovery. Firmware can retain dirty lines even on
    /// a drained pair. Affinity belongs to the PB graph, never to these records.
    fn rebind_g17p_queues(
        &mut self,
        spec: &ChipSpec,
        policy: &SksmPolicy,
        owner_pid: u32,
        ctx: &Arc<SksmContext>,
    ) -> Result {
        let context_changed = !Arc::ptr_eq(self.ctx.current(), ctx);
        if self.policy == *policy && self.owner_pid == owner_pid && !context_changed {
            return Ok(());
        }
        let queues = self.fw.alloc_render_queues_nosync()?;
        let [ta, fs] = Self::seed_queues(&queues, spec, self.qids(), policy, owner_pid, ctx);
        self.fw.sync_and_tlbi_fw();

        // Recovery walks the registered pointer blocks without taking the queue lock.
        // Switch both registrations before retiring either old address.
        let gate = self.fw.enter_kick_gate()?;
        let mut old = core::mem::replace(&mut self.queues, queues);
        self.ta_qva = ta;
        self.fs_qva = fs;
        self.register_queues();
        drop(gate);

        if self.ctx.poisoned() {
            old.set_cached_return(0, true);
        }
        if self.queues_published() {
            // A checkout can be abandoned without a kick. Keep the last actual
            // binding through any number of such checkouts, like ContextBinding.
            self.previous_queues = Some(old);
        } else {
            self.retire_queues(old);
        }
        self.ta_item_prod = 0;
        self.fs_item_prod = 0;
        self.ta_rec_item_end.fill(None);
        self.fs_rec_item_end.fill(None);
        self.binding_start = self.submitted;
        self.last_target_stamp = None;
        // The outer rings and KSM registration name the physical QIDs and kick
        // rings, which did not move. Keep their history, as in stock Pair::bind_owner.
        ctx.note_qid(self.ta_qid);
        ctx.note_qid(self.fs_qid);
        if context_changed {
            drop(self.ctx.rebind(ctx.clone()));
        }
        self.policy = *policy;
        self.owner_pid = owner_pid;
        self.needs_reconfig = true;
        Ok(())
    }

    /// Patch an idle HAL300 or single-ASC pair's uncached records and reconfigure its port.
    fn set_policy(&mut self, policy: &SksmPolicy) {
        if self.policy == *policy {
            return;
        }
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

    /// Name `owner_pid`'s process in the idle retained pair's TA and FS records, as stock
    /// replaces a reused queue's owner (g17/fw/m5/queue.rs:74-96, g17/fw/queue.rs:356-366), and
    /// configure the pair again, so its QueueConfigs name it too.
    fn set_owner(&mut self, owner_pid: u32) {
        if self.owner_pid == owner_pid {
            return;
        }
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

    /// Name `ctx`'s scheduler page and work list in the idle retained pair's TA and FS records,
    /// as stock gives a reused queue its new owner's (g17/fw/m5/queue.rs:74-96), and configure
    /// the pair again, so its QueueConfigs name it too. The previous context goes with this
    /// graph's hold on it.
    fn set_context(&mut self, ctx: &Arc<SksmContext>) {
        ctx.note_qid(self.ta_qid);
        ctx.note_qid(self.fs_qid);
        if Arc::ptr_eq(self.ctx.current(), ctx) {
            return;
        }
        let stride = if self.is_m5 { 0x80 } else { 0xc0 };
        for qid in [self.ta_qid, self.fs_qid] {
            let off = qid as usize * stride;
            // SAFETY: `queues` is 0x1c000 bytes and every QID's record ends below 0x9000.
            let rec = unsafe { core::slice::from_raw_parts_mut(self.queues.cpu.add(off), stride) };
            cmd::put_sksm_queue_record_context(
                rec,
                self.is_m5,
                ctx.work_head_va(),
                ctx.scheduler_va(),
            );
            self.queues.clean_range(off, stride);
        }
        drop(self.ctx.rebind(ctx.clone()));
        self.needs_reconfig = true;
    }

    /// Seed only a fresh or exclusively reclaimed object. All queue-relative
    /// addresses are derived here, before either QID can name this mapping.
    fn seed_queues(
        queues: &FwObj,
        spec: &ChipSpec,
        qids: [u32; 2],
        policy: &SksmPolicy,
        owner_pid: u32,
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
                &mut qs[off..off + stride],
                is_m5,
                base + pointers as u64,
                base + items as u64,
                ctx.work_head_va(),
                ctx.scheduler_va(),
                policy,
                owner_pid,
            );
            vas[stage] = base + off as u64;
        }
        queues.clean_all();
        vas
    }

    fn register_queues(&self) {
        let cpu = self.queues.cpu as usize;
        self.fw
            .register_sksm_queue(self.ta_qid, self.ta_qva, cpu + 0x9000);
        self.fw
            .register_sksm_queue(self.fs_qid, self.fs_qva, cpu + 0x9080);
    }

    fn retire_queues(&self, mut queues: FwObj) {
        if queues.cached_qrec() {
            let poisoned =
                self.ctx.poisoned() || self.ctx.bound.as_ref().is_some_and(|c| c.poisoned());
            queues.set_cached_return(self.fw.control_fence(), poisoned);
        }
    }

    #[allow(clippy::too_many_arguments)]
    fn create(
        ddev: &AuroraDrmDevice<kernel::drm::Registered>,
        fw: Arc<Firmware>,
        slot_id: u32,
        vm: &Vm,
        spec: &ChipSpec,
        policy: &SksmPolicy,
        owner_pid: u32,
        ctx: &Arc<SksmContext>,
        render_stamp_slot: &Arc<StampSlot>,
    ) -> Result<KBox<Self>> {
        let is_m5 = spec.is_m5_family();
        let g17p_compact = spec.is_g17p_silicon();
        let is_v26b123 = spec.is_sksm_v26b123();
        let has_gtp = spec.has_sksm_gtp_slices();

        let (ta_qid, fs_qid) = fw.alloc_render_qid_pair()?;
        let pair_idx = crate::fw::sksm_render_pair_of(ta_qid); /* 0..SKSM_RENDER_GRAPH_SLOTS */
        let pb_slot = 2 + pair_idx;
        let fl_slot = 129 + pair_idx; /* [129..161), dedicated render pool range matching firmware */

        let res = (|| -> Result<KBox<Self>> {
            /* Every address and size below comes from the layout `SKSM_RENDER_MAPS` is walked with. */
            let ram = ddev.registration_data_with(|reg| reg.topo.total_system_ram);
            let pb_layout = cmd::PbLayout::new(is_m5, ram);
            let lay = SksmRenderLayout::new_for_compact(pb_layout, g17p_compact, has_gtp, pair_idx);
            let (pb_page_list_client, _) = lay.range(RendObj::PbPageList);
            let (metrics_client_gva, metrics_bytes) = lay.range(RendObj::Metrics);
            let (pb_scratch_gva, _) = lay.range(RendObj::PbScratch);
            let (pb_discard_gva, _) = lay.range(RendObj::PbDiscard);
            let (state_gva, _) = lay.range(RendObj::State);
            let (target_gva, _) = lay.range(RendObj::TargetRec);
            let (tvb_gva, _) = lay.range(RendObj::Tvb);
            let (ta_kick_gva, ta_kick_bytes) = lay.range(RendObj::TaKickRing);
            let (fs_kick_gva, fs_kick_bytes) = lay.range(RendObj::FsKickRing);
            let (desc_gva, desc_bytes) = lay.range(RendObj::Descriptors);
            let (_, rpool_bytes) = lay.range(RendObj::Pool);

            /* Phase 1: allocate and seed every backing object, the bulk (charged first) then the
             * retained set. Objects allocated with a lower alias remove it themselves when
             * dropped. Nothing is in the client VM yet. */
            let bulk = SksmRenderBulk::new(ddev, &fw, &lay)?;
            /* Kick entries are write-combined, as stock maps them (g17/kick.rs:751-756). */
            let ta_kick_ring =
                fw.alloc_fw_obj_with_lower_wc_nosync(ta_kick_bytes as usize, ta_kick_gva)?;
            let fs_kick_ring =
                fw.alloc_fw_obj_with_lower_wc_nosync(fs_kick_bytes as usize, fs_kick_gva)?;
            let descriptors = fw.alloc_fw_obj_with_lower_wc_fw_cached_nosync(
                desc_bytes as usize,
                desc_gva,
                !is_m5,
            )?;
            let template = if is_v26b123 {
                None
            } else {
                Some(template::TemplateSlot::new_for(is_m5)?)
            };
            let queues = fw.alloc_render_queues_nosync()?;
            /* Support (stamp) pages, PB graph and free-list control and state: write-combined,
             * as stock maps them (g17/queue/render/memory.rs:205-210; g17/buffer.rs:931-936;
             * g17/freelist.rs:745-771). */
            let ta_support = fw.alloc_fw_obj_wc_nosync(PAGE_SIZE, false)?;
            let fs_support = fw.alloc_fw_obj_wc_nosync(PAGE_SIZE, false)?;
            /* The queue configurations, announcements and the ticks firmware writes are
             * write-combined, with no cache maintenance, as stock writes them
             * (g17/queue/render/memory.rs:197-204, 660-665). */
            let records =
                fw.alloc_fw_obj_wc_nosync(SKSM_RENDER_REC_SLOTS * SKSM_RENDER_REC_STRIDE, false)?;

            /* Parameter Buffer Graph + compact aliases for page_list, metrics, scratch, discard */
            let pb_bytes = pb_layout.bytes();
            let pb_graph = fw.alloc_fw_obj_wc_nosync(pb_bytes, true)?;
            let metrics =
                fw.alloc_fw_obj_with_lower_nosync(metrics_bytes as usize, metrics_client_gva)?;

            /* TVB parameter blocks mapped with 32 KiB guard pages in compact window */
            let (tvb_blocks, tvb_blk_bytes, tvb_stride) = lay.tvb_geometry();
            let mut block_gvas = [0u64; 48];
            for (i, bva) in block_gvas.iter_mut().take(tvb_blocks).enumerate() {
                *bva = tvb_gva + (i as u64) * tvb_stride;
            }

            // SAFETY: `pb_graph.cpu` covers `pb_bytes`.
            unsafe {
                let pb_slice = core::slice::from_raw_parts_mut(pb_graph.cpu, pb_bytes);
                cmd::encode_sksm_pb_graph(
                    pb_slice,
                    pb_layout,
                    pb_graph.gpu_va,
                    pb_page_list_client,
                    metrics_client_gva,
                    metrics.gpu_va,
                    &block_gvas[..tvb_blocks],
                    pb_scratch_gva,
                    pb_discard_gva,
                    pb_slot,
                );
            }
            pb_graph.clean_all();

            let target_rec_gva = target_gva;
            let (tpc_gva, _) = lay.range(RendObj::Tpc);
            let target_bytes = lay.target_bytes();

            /* Render FreeList (slots 129..=255) in 42-bit private window */
            let fl_ctrl = fw.alloc_fw_obj_wc_nosync(PAGE_SIZE, false)?;
            let fl_state = fw.alloc_fw_obj_wc_nosync(PAGE_SIZE, false)?;
            let retained_charge = charge_retained(
                ddev,
                &[
                    &ta_kick_ring,
                    &fs_kick_ring,
                    &descriptors,
                    &queues,
                    &ta_support,
                    &fs_support,
                    &records,
                    &pb_graph,
                    &metrics,
                    &fl_ctrl,
                    &fl_state,
                ],
                &[],
            );

            ctx.note_qid(ta_qid);
            ctx.note_qid(fs_qid);
            ta_support.clean_all();
            fs_support.clean_all();
            let [ta_qva, fs_qva] =
                Self::seed_queues(&queues, spec, [ta_qid, fs_qid], policy, owner_pid, ctx);

            let obj_pred = cmd::render_graph_object().ok_or(EOVERFLOW)?;
            /* The graph owns every backing object, and from here on both QIDs, before anything
             * is mapped: if mapping fails, `unbind_vm` and its `Drop` remove all of its mappings
             * before any page is freed. */
            Ok(KBox::<Self>::new_uninit(GFP_KERNEL)?.write(Self {
                fw: fw.clone(),
                _retained_charge: retained_charge,
                slot_id,
                is_m5,
                g17p_compact,
                is_v26b123,
                has_gtp,
                pb_initialized: false,
                mapped_vm_id: 0,
                mapped_asid: vm.asid(),
                stamp_base: 0,
                last_reset_gen: 0,
                needs_reconfig: false,
                ta_qid,
                fs_qid,
                pb_slot,
                pb_token: fw.next_pb_token(),
                fl_slot,
                fl_gen: 1,
                ta_kick_ring,
                ta_kick_gva,
                fs_kick_ring,
                fs_kick_gva,
                descriptors,
                template,
                desc_gva,
                queues,
                previous_queues: None,
                binding_start: 0,
                ta_qva,
                fs_qva,
                ta_support,
                fs_support,
                records,
                ctx: ContextBinding::new(ctx.clone()),
                pb_graph: Arc::new(pb_graph, GFP_KERNEL)?,
                pb_page_list_client,
                pb_layout,
                metrics,
                metrics_client_gva,
                pb_scratch_gva,
                pb_discard_gva,
                tvb_gva,
                tvb_blocks,
                tvb_blk_bytes,
                tvb_stride,
                tvb_growth: Arc::pin_init(new_mutex!(tvb::Growth::default()), GFP_KERNEL)?,
                tvb_published: false,
                mesh_storage: None,
                tvb_deferred: None,
                state_gva,
                target_rec_gva,
                target_bytes,
                tpc_gva,
                targets: SksmTargets::new(is_m5, has_gtp),
                fl_ctrl,
                fl_state,
                bulk: Some(bulk),
                /* Mapped into `vm` below. */
                bulk_scrub: BulkScrub::default(),
                rpool_bytes: rpool_bytes as usize,
                plan_pool: None,
                plan_pool_used: false,
                ta_item_prod: 0,
                fs_item_prod: 0,
                ta_rec_item_end: [None; SKSM_RENDER_REC_SLOTS],
                fs_rec_item_end: [None; SKSM_RENDER_REC_SLOTS],
                last_target_stamp: None,
                submitted: 0,
                wn_since: None,
                room_since: None,
                obj_pred,
                cluster_affinity: 0,
                m5_installed: false,
                m5_install_end: None,
                consume_since: None,
                policy: *policy,
                owner_pid,
                started: 0,
                registered: None,
                registered_sleep_epoch: fw.sleep_epoch(),
                aux_fb_dirty: [true; SKSM_RENDER_SLOTS_MAX],
                kill_cookie: 0,
                quarantine_rgen: 0,
                pinned_vm: None,
                quarantine_claim: None,
                held_until_stop: false,
                _qids: RenderQids {
                    fw: fw.clone(),
                    ta: ta_qid,
                    fs: fs_qid,
                },
            }))
        })();
        let mut g = match res {
            Ok(g) => g,
            Err(e) => {
                fw.free_qid(ta_qid);
                fw.free_qid(fs_qid);
                return Err(e);
            }
        };

        /* Phase 2: map into the client VM and the lower table. */
        if let Err(e) = g.map_ranges(vm, true) {
            g.unbind_vm(vm);
            return Err(e);
        }
        g.mapped_vm_id = vm.id;

        /* Phase 3: nothing below can fail. */
        let (tvb_blocks, tvb_blk_bytes, _) = g.layout().tvb_geometry();
        let tvb_pages_32k = (tvb_blocks * (tvb_blk_bytes / 0x8000)) as u32;
        fw.sksm_install_pb_desc(pb_slot, g.pb_page_list_client, tvb_pages_32k);
        if let Some(pool) = g.layout().pool() {
            pool.install(&fw, fl_slot, &g.fl_ctrl, &g.fl_state);
        }
        fw.sync_and_tlbi_fw();

        /* Register both completion cells on M5 for the lifetime of the pair. */
        fw.register_slot(
            fs_qid,
            render_stamp_slot.clone(),
            (g.fs_support.cpu as usize) + SKSM_SUPPORT_STAMP_OFF,
            vm.asid(),
            ta_qid,
            Some(sksm_render_watch(&g)),
        );
        g.register_queues();
        g.last_reset_gen = fw.reset_generation();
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

    /// M5 publishes both producers under one pair of barriers, fragment first.
    #[inline(always)]
    fn publish_item_prods(&self, stages: RenderProducers) {
        shim::dsb_sy();
        let rel = cmd::sksm_pointer_prod_off(self.is_v26b123);
        // SAFETY: both pointer blocks lie within queues[0x9000..0x9100].
        unsafe {
            if !matches!(stages, RenderProducers::Tiling) {
                let fs = self.queues.cpu.add(0x9080 + rel).cast::<u32>();
                core::ptr::write_volatile(fs, self.fs_item_prod.to_le());
            }
            if !matches!(stages, RenderProducers::Fragment) {
                let ta = self.queues.cpu.add(0x9000 + rel).cast::<u32>();
                core::ptr::write_volatile(ta, self.ta_item_prod.to_le());
            }
        }
        shim::dsb_sy();
    }

    fn read_pair_done(&self) -> (u32, u32) {
        // SAFETY: `0x9000` and `0x9080` lie inside `queues`.
        unsafe {
            (
                u32::from_le(core::ptr::read_volatile(
                    self.queues.cpu.add(0x9000).cast::<u32>(),
                )),
                u32::from_le(core::ptr::read_volatile(
                    self.queues.cpu.add(0x9080).cast::<u32>(),
                )),
            )
        }
    }

    /// Whether firmware's TA and FS item-ring `done` cursors have retired any previous
    /// publication referencing `records[rec_slot]`, which may be overwritten then
    /// (`Queue::await_consumed` waits for it).
    fn rec_consumed(&self, rec_slot: usize) -> bool {
        let (d_ta, d_fs) = self.read_pair_done();
        self.ta_rec_item_end[rec_slot]
            .is_none_or(|end| sksm_item_consumed(self.ta_item_prod, d_ta, end))
            && self.fs_rec_item_end[rec_slot]
                .is_none_or(|end| sksm_item_consumed(self.fs_item_prod, d_fs, end))
    }

    /// Ready the pair for its next owner once firmware consumed its FreeListRelease: arm PB
    /// Control.reset=1, renew `pb_token` and `fl_gen` so the next VM cleanly rebinds it, forget
    /// the records' item ends and configure it again.
    fn reset_for_pool(&mut self, fw: &Firmware) {
        self.unpublish_tvb();
        if self.queues_published() {
            if let Some(old) = self.previous_queues.take() {
                self.retire_queues(old);
            }
        }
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
            put_u32(ctrl, 0x60, 1); /* reset = 1 */
            self.pb_graph.clean_range(control_off, 0x80);
        }
        self.pb_token = fw.next_pb_token();
        self.fl_gen = next_freelist_gen(self.fl_gen);
        self.ta_rec_item_end = [None; SKSM_RENDER_REC_SLOTS];
        self.fs_rec_item_end = [None; SKSM_RENDER_REC_SLOTS];
        self.pb_initialized = false;
        self.needs_reconfig = true;
    }

    /// The quarantine lets pair `g` go (`can_reclaim`): back to its pool slot while firmware
    /// runs, as a released pair goes, and freed only once firmware stopped, as for compute
    /// (`SksmComputeGraph::leave_quarantine`): the tiling and fragment QIDs' firmware bindings
    /// name its queue records, rings and support pages until another owner rebinds them.
    pub(crate) fn leave_quarantine(mut g: KBox<Self>, fw: &Firmware, stopped: bool) {
        let slot_id = g.slot_id;
        match quarantine_exit(stopped, || g.items_consumed()) {
            QuarantineExit::Free => {
                fw.finish_slot(g.fs_qid);
                g.unbind_pinned_vm();
                /* As for compute: a killed context's page stays allocated. */
                drop(g);
                fw.return_sksm_render_graph(slot_id, None);
            }
            QuarantineExit::Keep => fw.quarantine_sksm_render_graph(slot_id, g),
            QuarantineExit::Recycle => {
                if g.queues_published()
                    && g.plan_pool_used
                    && !g.ctx.release_freelist(g.fl_gen, g.fl_slot)
                {
                    g.held_until_stop = true;
                    fw.quarantine_sksm_render_graph(slot_id, g);
                    return;
                }
                fw.finish_slot(g.fs_qid);
                g.reset_for_pool(fw);
                g.unbind_pinned_vm();
                /* As for compute: firmware runs nothing of its work any more. */
                g.last_target_stamp = None;
                g.kill_cookie = 0;
                drop(g.quarantine_claim.take());
                // A canceled G17P checkout may still have the previous binding installed.
                let rebound = g.previous_queues.is_none();
                if rebound {
                    drop(g.ctx.consumed());
                }
                let qids = g.qids();
                fw.return_sksm_render_graph(slot_id, Some(g));
                if rebound {
                    for qid in qids {
                        fw.release_killed_sched_page(qid);
                    }
                }
            }
        }
    }

    /// Firmware consumed every item published on both queues of the pair (their done and read
    /// cursors).
    fn items_consumed(&self) -> bool {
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
            d_ta == self.ta_item_prod
                && r_ta == self.ta_item_prod
                && d_fs == self.fs_item_prod
                && r_fs == self.fs_item_prod
        }
    }

    fn is_drained(&self) -> bool {
        if !self.queues_published() {
            return true;
        }
        if !self.items_consumed() {
            return false;
        }
        let Some(target) = self.last_target_stamp else {
            return true;
        };
        self.ta_support.sync_for_cpu(SKSM_SUPPORT_STAMP_OFF, 64);
        // SAFETY: `SKSM_SUPPORT_STAMP_OFF + 4 <= PAGE_SIZE`.
        unsafe {
            let ta_cur = u32::from_le(core::ptr::read_volatile(
                self.ta_support
                    .cpu
                    .add(SKSM_SUPPORT_STAMP_OFF)
                    .cast::<u32>(),
            ));
            if !target_stamp_drained(ta_cur, Some(target), self.is_m5) {
                return false;
            }
            self.fs_support.sync_for_cpu(SKSM_SUPPORT_STAMP_OFF, 64);
            let fs_cur = u32::from_le(core::ptr::read_volatile(
                self.fs_support
                    .cpu
                    .add(SKSM_SUPPORT_STAMP_OFF)
                    .cast::<u32>(),
            ));
            target_stamp_drained(fs_cur, Some(target), self.is_m5)
        }
    }
}

impl PooledGraph for SksmRenderGraph {
    fn warm(&self) -> bool {
        self.bulk.is_some()
    }
    fn named_asid(&self) -> u32 {
        self.mapped_asid
    }
    fn firmware_done(&self) -> bool {
        self.is_drained()
    }
    fn shrink(&mut self) {
        self.free_bulk();
    }
    fn ready(&self) -> bool {
        self.bulk.is_some() && self.bulk_scrub.usable()
    }
    fn scrub_pending(&self) -> bool {
        self.bulk.is_some() && self.bulk_scrub.pending()
    }
}

impl Drop for SksmRenderGraph {
    fn drop(&mut self) {
        self.unpublish_tvb();
        /* Before the pinned VM (whose status page the slot writes) and the stamp cell go. */
        self.fw.finish_slot(self.fs_qid);
        self.unbind_pinned_vm();
        self.fw.unregister_sksm_queue(self.ta_qid);
        self.fw.unregister_sksm_queue(self.fs_qid);
        if self.queues.cached_qrec() {
            self.queues
                .set_cached_return(self.fw.control_fence(), self.ctx.poisoned());
        }
        if let Some(old) = self.previous_queues.take() {
            self.retire_queues(old);
        }
        self.fw.unmap_lower_ranges(&self.lower_ranges());
        /* The objects then remove their own lower aliases, and `_qids` frees the QIDs last. */
    }
}

/// Peak PB page threshold (75% of the initial `cmd::M5_TVB_BLOCKS` heap) that latches sticky
/// promotion to 77 blocks for both render pairs on the queue.
pub(crate) const M5_TVB_PROMOTE_THRESHOLD_PAGES: u32 =
    ((cmd::M5_TVB_BLOCKS * cmd::M5_PB_BLOCK_PAGES) * 3 / 4) as u32;
/// First large render pixel count (>= 1920x1080) that proactively latches M5 TVB promotion
/// so both render pairs promote cleanly at their next drained window before partial renders hit.
pub(crate) const M5_TVB_LARGE_RENDER_PIXELS: u64 = 1920 * 1080;

/// Whether a render or its pair's peak PB page counter should latch the queue's sticky
/// `want_tvb_promote` flag on M5.
pub(crate) const fn m5_tvb_should_latch(peak_pages: u32, width_px: u32, height_px: u32) -> bool {
    peak_pages >= M5_TVB_PROMOTE_THRESHOLD_PAGES
        || (width_px as u64) * (height_px as u64) >= M5_TVB_LARGE_RENDER_PIXELS
}

/// Whether an M5 render pair should promote its TVB from `cmd::M5_TVB_BLOCKS` to 77 blocks right
/// now: short-circuits cheap CPU guards (including `submitted != 0` so a fresh graph whose
/// initial `[32, 32, 0, 1]` reset bit has not yet cleared never enters the retry backoff) before
/// evaluating `deferred` or touching firmware cache lines via `drained`.
pub(crate) fn m5_tvb_should_promote(
    want: bool,
    promoted: bool,
    submitted: u64,
    in_flight: usize,
    deferred: impl FnOnce() -> bool,
    drained: impl FnOnce() -> bool,
) -> bool {
    want && !promoted && submitted != 0 && in_flight == 0 && !deferred() && drained()
}

impl KickOutputs {
    fn attach(&mut self, fence: Fence, timeline: Option<&shim::ProgressTimeline>) -> Result {
        attach_out_syncs(
            &mut self.stack,
            self.len,
            core::mem::take(&mut self.heap),
            self.anchor.take(),
            fence,
            timeline,
        )
    }
}

/// Install the submission in the queue anchor and export its completion scope to every output.
/// Only the anchor itself accumulates earlier submissions through its own chain.
fn attach_out_syncs(
    stack_out: &mut [Option<OutSync>; 4],
    stack_out_len: usize,
    mut heap_out: KVec<OutSync>,
    anchor: Option<OutputAnchor>,
    final_fence: Fence,
    timeline: Option<&shim::ProgressTimeline>,
) -> Result {
    let anchor_idx = anchor.as_ref().map(|a| a.index);
    let (scope, tl_node) = match anchor {
        Some(a) => (a.scope, a.tl_node),
        None => (None, None),
    };
    if let Some(aidx) = anchor_idx {
        let slot_ref = if aidx < stack_out_len {
            stack_out[aidx].as_mut().ok_or(EINVAL)?
        } else {
            &mut heap_out[aidx - stack_out_len]
        };
        let (ref obj, _, point, ref mut chain_opt) = *slot_ref;
        if let Some(chain) = chain_opt.take() {
            obj.add_point(chain, &final_fence, point);
        }
        if let (Some(tl), Some(node)) = (timeline, tl_node) {
            tl.arm_syncobj(node, obj, &final_fence, point);
        }
    }

    // The anchor chain orders points but does not carry the payload's error. A binary
    // consumer reads its fence's own status. Give it the same ordinary fence as the
    // timeline payloads so that cancellation of this KICK remains observable.
    let exported_fence = match scope {
        Some((previous, scope)) => scope.arm(&[previous.raw(), final_fence.raw()], None),
        None => final_fence,
    };
    for (i, slot) in stack_out[..stack_out_len].iter_mut().enumerate() {
        if Some(i) == anchor_idx {
            continue;
        }
        if let Some((obj, stype, point, chain_opt)) = slot.take() {
            if stype == uapi::drm_aurora_sync_type_DRM_AURORA_SYNC_TIMELINE_SYNCOBJ {
                if let Some(chain) = chain_opt {
                    obj.add_point(chain, &exported_fence, point);
                }
            } else {
                obj.replace_fence(Some(&exported_fence));
            }
        }
    }
    for (j, (obj, stype, point, chain_opt)) in heap_out.into_iter().enumerate() {
        let i = stack_out_len + j;
        if Some(i) == anchor_idx {
            continue;
        }
        if stype == uapi::drm_aurora_sync_type_DRM_AURORA_SYNC_TIMELINE_SYNCOBJ {
            if let Some(chain) = chain_opt {
                obj.add_point(chain, &exported_fence, point);
            }
        } else {
            obj.replace_fence(Some(&exported_fence));
        }
    }
    Ok(())
}

/// An M5 sibling compute channel of a queue: a compute graph on a QID of its own with its own
/// stamp slot and pool, counted against the file's share of queues, as stock binds a channel
/// (`try_add_compute_sibling`, g17/runtime.rs:2268-2360). Stock's siblings share the primary's
/// context page; here each is a whole graph, as a queue's render and compute graphs already are.
struct ComputeSibling {
    graph: KBox<SksmComputeGraph>,
    slot: Arc<StampSlot>,
    claim: Option<QuotaClaim>,
}

/// An M5 Max queue's second render pair: a render graph on a QID pair of its own with its own stamp
/// slot, counted against the file's share of render graphs, as stock builds an owner's claimed
/// sibling pair (`claim_sibling`, g17/queue/admission.rs:653-703).
struct RenderSibling {
    graph: KBox<SksmRenderGraph>,
    slot: Arc<StampSlot>,
    claim: Option<QuotaClaim>,
}

/// A queue holding a second render pair, claimed or bound, in
/// `Firmware::render_sibling_owners`, where another queue may take it back while it is idle
/// (`Queue::reclaim_render_siblings`).
#[derive(Clone, Copy)]
pub(crate) struct SiblingOwner(*const Queue);

// SAFETY: dereferenced only under the list's lock; a queue's drop leaves the list under that lock
// before it frees anything.
unsafe impl Send for SiblingOwner {}

/// A published G17P SKSM command, kept until it retires, so that a firmware restart that
/// drops it unexecuted can publish it again under its fence, as stock keeps each published
/// command's packet until it retires (each render pair's and compute queue's `Active`,
/// g17/queue/render.rs:228, g17/queue/compute.rs:627; `Packet`, g17/job.rs:126).
#[derive(Clone)]
struct Retained {
    /// Its stamp on its engine's slot. The store holds it while the slot has it pending; a later
    /// command takes its place once it retired (`RETAINED`).
    stamp: u64,
    cmd: DecodedCmd,
    /// Firmware-waited producer fences retained for replay: local render or foreign compute
    /// producer plus optional same-QID compute producer (stock `check_replay_dependencies`
    /// and `check_firmware_producers`, g17/job.rs:243-250, 289-296).
    producers: [Option<Fence>; 2],
}

/// Commands a G17P queue keeps (`Retained`), per engine: as many as its slot has in flight at
/// most, its compute channel's `SKSM_COMP_WINDOW` and its render pair's depth. Each is kept at
/// its stamp modulo that, and the commands a slot has pending have consecutive stamps.
const RETAINED: [usize; 2] = [SKSM_COMP_WINDOW, render_depth(false, 1)];
const RETAINED_COMPUTE: usize = 0;
const RETAINED_RENDER: usize = 1;

/// A channel retires in order. Its newest kick without a visibility flush
/// covers every older such kick, even across intervening visible kicks.
#[derive(Clone, Copy, Default)]
pub(crate) struct ComputeVisibility {
    last_unflushed: Option<u64>,
}

impl ComputeVisibility {
    pub(crate) fn publish(&mut self, stamp: u64, visible: bool) {
        if !visible {
            self.last_unflushed = Some(stamp);
        }
    }

    pub(crate) fn pending(&self, slot: &StampSlot) -> Option<Fence> {
        let stamp = self.last_unflushed?;
        if stamp <= slot.retired_lockless() {
            return None;
        }
        slot.pending_fence(stamp)
    }
}

struct QueueInner {
    cons_bytes: u32,
    classic_comp: Option<KBox<ClassicCompPipe>>,
    /// The compute graph on the queue's own QID: compute channel 0, the primary.
    sksm_compute: Option<KBox<SksmComputeGraph>>,
    /// M5: compute channels 1.., bound as the queue's compute fans out.
    sksm_siblings: KVec<ComputeSibling>,
    sibling_backoff_until: u64,
    /// Per compute channel, the order it last took a kick in (`compute_channel`).
    comp_order: [u64; COMPUTE_CHANNELS_MAX],
    comp_visibility: [ComputeVisibility; COMPUTE_CHANNELS_MAX],
    comp_seq: u64,
    sksm_render: Option<KBox<SksmRenderGraph>>,
    /// M5 Max: render pair 1, bound when a render first takes it (`render_pair`).
    render_sibling: Option<RenderSibling>,
    /// A second render pair is claimed for the queue (`Queue::claim_render_sibling`): it is
    /// bound, or may be.
    render_sibling_claimed: bool,
    /// Per render pair, the order it last took a render in (`render_pair`).
    render_order: [u64; RENDER_PAIRS_MAX],
    render_seq: u64,
    /// The renders taken from the ring, published or kept: the number of the newest
    /// (`DecodedCmd::rseq`).
    ring_renders: u64,
    /// The number of the newest render published; every render before it is published too, each
    /// lane publishing in ring order.
    renders_published: u64,
    /// Where the queue's newest published renders landed, by number, for the compute commands
    /// that wait for one of them (`ring::render_target`).
    render_log: RenderLog,
    /// The compute commands taken from the ring, published or kept: the number of the newest
    /// (`DecodedCmd::cseq`).
    ring_computes: u64,
    /// The number of the newest compute published; every compute before it is published too.
    computes_published: u64,
    /// Where the queue's newest published compute commands landed, by number, for renders that
    /// wait on exact compute prefixes (`DRM_AURORA_FEAT_EXACT_COMPUTE_PRIOR`).
    comp_log: ComputeLog,
    /// The compute QID counts against the owning file's share of queues.
    qid_claim: Option<QuotaClaim>,
    /// The render graph counts against the owning file's share of SKSM render graphs.
    sksm_render_claim: Option<QuotaClaim>,
    last_was_compute: bool,
    wait_burst: WaitBurst,
    /// Per compute channel, the QID and kick timestamp of its last kick (after a GPU recovery,
    /// of its newest kick the recovery left running, `keep_surviving_kicks`).
    last_comp_kick: [Option<(u32, u64)>; COMPUTE_CHANNELS_MAX],
    /// Per render pair, the FS QID and kick timestamp of its last render (after a GPU recovery,
    /// of its newest render the recovery left running).
    last_fs_kick: [Option<(u32, u64)>; RENDER_PAIRS_MAX],
    /// M5: each pair's renders in flight with a footprint, `render_depth` per
    /// pair, indexed by stamp (`LiveRender`).
    render_live: Option<KVVec<Option<LiveRender>>>,
    render_live_seq: u64,
    pending_render_ts: bool,
    pending_comp_ts: bool,
    /// Foreign `has_host_ts` producer fences adopted in firmware on this queue (`ForeignTsWriters`).
    foreign_ts_writers: ForeignTsWriters,
    /// The KICKs `keep` kept: the last one's place in the backlog (`shim::out_keep`).
    kept_seq: u64,
    last_sksm_reset_gen: u64,
    /// Classic: when the command now waiting for room on a full submit channel first found it
    /// full (`await_fw`).
    classic_room_since: Option<u64>,
    /// When the work a G17P restart kept on each engine (`RETAINED_COMPUTE`, `RETAINED_RENDER`)
    /// was first seen to replay or fail (`Queue::settle_engine`), for the second look
    /// `ABANDON_GRACE_NS` later; 0 for none.
    replay_seen: [u64; 2],
    destroyed: bool,
    /// Which close took the queue's firmware state (`Closed`).
    closed: Closed,
    cmds_scratch: KVec<DecodedCmd>,
    /// The private copy each packet is decoded from (`ring::read_next`), `MAX_PKT_BYTES` long.
    pkt_buf: KVec<u8>,
    /// G17P: the published commands of the compute channel and the render pair (`Retained`),
    /// each store made at its engine's first publication.
    retained: [KVVec<Option<Retained>>; 2],
    /// G17P: pre-allocated scratch buffer for `settle_engine()` (`STAMP_RING_SIZE` entries) so
    /// restart settlement never allocates under `Queue::inner`.
    replay_members: KVec<SetMember>,
    /// A18 Pro: the admission place (`Firmware::admit_mesh`) of the packet ending at `.0`, kept
    /// while its kick is retried, in each lane.
    mesh_ticket: [Option<(u32, Ticket)>; LANES],
    /// Kicks kept until they can publish, oldest first (`Deferred`), in each lane.
    backlog: [Fifo<Deferred>; LANES],
    /// Each lane's next part's place, and the place of its last part to end (`Deferred::seq`).
    lane_seq: [u64; LANES],
    lane_done: [u64; LANES],
    /// Publishes them (`backlog_work`); set once the queue exists, taken when it goes.
    worker: Option<shim::Backlog>,
    /// Sticky queue-wide latch for M5 TVB promotion (`cmd::M5_TVB_BLOCKS` -> 77 blocks) once peak
    /// PB pages reaches 75% of the initial heap or a large render is seen, so both render pairs
    /// promote at their next drained window without waiting for a `% 8 == 0` coincidence.
    want_tvb_promote: bool,
    ring_vmap_ptr: *mut u8,
    progress_vmap_ptr: *mut uapi::drm_aurora_queue_progress,
}

// SAFETY: pointers refer to pinned GEM shmem vmaps owned by `Queue` for its lifetime.
unsafe impl Send for QueueInner {}

// Match the burst window of drm/asahi's wait_hint.rs. Count only this
// queue's inline submissions under its existing lock, so independent
// paced clients cannot combine into a burst.
#[derive(Default)]
struct WaitBurst {
    last_ns: u64,
    gaps: u8,
}

impl WaitBurst {
    fn note(&mut self, now: u64) -> bool {
        const MAX_GAP_NS: u64 = 4_000_000;
        const BURST_GAPS: u8 = 8;
        self.gaps = if self.last_ns != 0 && now.wrapping_sub(self.last_ns) <= MAX_GAP_NS {
            self.gaps.saturating_add(1)
        } else {
            0
        };
        self.last_ns = now;
        self.gaps >= BURST_GAPS
    }
}

impl QueueInner {
    /// Whether any lane holds kept work.
    fn kept_any(&self) -> bool {
        self.backlog.iter().any(|b| !b.is_empty())
    }

    /// The place of `lane`'s newest kept part, if it holds one.
    fn newest_seq(&self, lane: usize) -> Option<u64> {
        let held = self.backlog.get(lane).is_some_and(|b| !b.is_empty());
        held.then(|| self.lane_seq.get(lane).map_or(0, |s| s.saturating_sub(1)))
    }

    /// Kept part `d` has ended: a part after it in the other lane may publish.
    fn part_ended(&mut self, d: &Deferred) {
        if let Some(done) = self.lane_done.get_mut(d.lane) {
            *done = (*done).max(d.seq);
        }
    }

    /// `cmd`, taken from the ring, is committed, published or kept: its render or compute
    /// sequence number is taken (`ring::number`).
    fn took(&mut self, cmd: &DecodedCmd) {
        if cmd.pkt_type == uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER as u16 {
            self.ring_renders = cmd.rseq;
        } else if cmd.pkt_type == uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE as u16 {
            self.ring_computes = cmd.cseq;
        }
    }

    /// Render `cmd` is published, landing at `mark` (`RenderLog`).
    fn published_render(&mut self, cmd: &DecodedCmd, mark: RenderMark) {
        self.render_log.note(mark);
        self.renders_published = self.renders_published.max(cmd.rseq);
    }

    /// Compute `cmd` is published, landing at `mark` (`ComputeLog`).
    fn published_compute(&mut self, cmd: &DecodedCmd, mark: ComputeMark) {
        self.comp_log.note(mark);
        self.computes_published = self.computes_published.max(cmd.cseq);
    }

    /// The ring consumed through `to`.
    fn advance_cons(&mut self, to: u32) {
        self.cons_bytes = to;
        if !self.progress_vmap_ptr.is_null() {
            core::sync::atomic::fence(Ordering::Release);
            // SAFETY: `progress_vmap_ptr` is pinned for the lifetime of `Queue`.
            unsafe { core::ptr::write_volatile(&raw mut (*self.progress_vmap_ptr).ring_cons, to) };
        }
    }

    /// Take out what a close gives back (`Held`). Only the close that `closed` let first takes
    /// it (`Closed::close`).
    fn take_held(&mut self) -> Held {
        Held {
            comp_pipe: self.classic_comp.take(),
            sksm_comp: self.sksm_compute.take(),
            sksm_siblings: core::mem::take(&mut self.sksm_siblings),
            sksm_rend: self.sksm_render.take(),
            rend_sib: self.render_sibling.take(),
            qid_claim: self.qid_claim.take(),
            rend_claim: self.sksm_render_claim.take(),
        }
    }

    /// Keep `cmd`, published on `engine` (`RETAINED_COMPUTE` or `RETAINED_RENDER`) with
    /// `stamp`, until it retires (`Retained`).
    fn retain(
        &mut self,
        engine: usize,
        stamp: u64,
        cmd: &DecodedCmd,
        producers: [Option<Fence>; 2],
    ) {
        let Some(n) = RETAINED.get(engine) else {
            return;
        };
        if let Some(r) = self
            .retained
            .get_mut(engine)
            .and_then(|store| store.get_mut(stamp as usize % n))
        {
            *r = Some(Retained {
                stamp,
                cmd: cmd.clone(),
                producers,
            });
        }
    }

    /// The command `engine` published with `stamp`, while its slot has it pending.
    fn retained(&self, engine: usize, stamp: u64) -> Option<&Retained> {
        let n = RETAINED.get(engine)?;
        self.retained
            .get(engine)?
            .get(stamp as usize % n)?
            .as_ref()
            .filter(|r| r.stamp == stamp)
    }

    /// The graph of compute channel `ch`: the queue's own for 0, else a sibling's.
    fn comp_graph(&mut self, ch: usize) -> Result<&mut SksmComputeGraph> {
        match ch {
            0 => self.sksm_compute.as_deref_mut().ok_or(ENODEV),
            _ => self
                .sksm_siblings
                .get_mut(ch - 1)
                .map(|sib| &mut *sib.graph)
                .ok_or(ENODEV),
        }
    }

    /// Forget the renders in flight recorded for `pair`: a recovery killed them, or the pair's
    /// graph went.
    fn forget_live(&mut self, pair: usize, pairs: usize) {
        if let Some(live) = self.render_live.as_mut() {
            clear_live_render_pair(live, pair, pairs);
        }
    }

    /// The graph of render pair `pair`: the queue's own for 0, else its second pair's.
    fn render_graph(&mut self, pair: usize) -> Result<&mut SksmRenderGraph> {
        match pair {
            0 => self.sksm_render.as_deref_mut().ok_or(ENODEV),
            _ => self
                .render_sibling
                .as_mut()
                .map(|sib| &mut *sib.graph)
                .ok_or(ENODEV),
        }
    }
}

#[pin_data(PinnedDrop)]
pub(crate) struct Queue {
    pub(crate) id: u32,
    pub(crate) qid: u32,
    event_id: u32,
    pub(crate) usc_exec_base: u64,
    pub(crate) compute_timeout_ms: u32,
    /// Per-core scratch pages the queue's vertex and fragment stages reserved at creation
    /// (`render_scs_layout`, [`render_scs_pages`]); zero for a stage without ray queries.
    render_scs: [u16; 2],
    /// The owning file's busy time.
    usage: Arc<EngineTime>,
    /// The owning file's memory, and the memory cgroup what the backlog worker allocates for
    /// its kicks is charged to (`publish_backlog`).
    mem: Arc<gem::FileMem>,
    /// SKSM: the firmware profile of the queue's priority.
    policy: SksmPolicy,
    /// SKSM: the TGID of the process that created the queue, which its graphs' queue records
    /// and QueueConfigs name (stock g17/runtime.rs:1701-1702).
    owner_pid: u32,
    /// SKSM: the queue's firmware context, which every graph of the queue names (`SksmContext`).
    sksm_ctx: Option<Arc<SksmContext>>,
    pub(crate) ring_bytes: u32,
    pub(crate) ring_mmap_offset: u64,
    pub(crate) progress_mmap_offset: u64,
    pub(crate) vm: Arc<Vm>,
    spec: &'static ChipSpec,
    num_clusters: u32,
    /// Enabled GPU cores, which ray-query scratch is sized for (stock `active_cores`).
    num_cores: u32,
    /// Compute private-memory planner (`DRM_AURORA_FEAT_COMPUTE_RESOURCES`).
    compute_policy: Option<M5Policy>,
    fw: Arc<Firmware>,
    /// For the backlog worker, which publishes outside an ioctl (`registration_guard`).
    dev: ARef<AuroraDrmDevice>,
    ring_bo: ARef<AuroraBo>,
    progress_bo: ARef<AuroraBo>,
    owner_file: *mut bindings::drm_file,
    quota: Arc<FileQuota>,
    _ring_vmap: kernel::drm::gem::shmem::VMapOwned<gem::AuroraGemData, 0>,
    _progress_vmap: kernel::drm::gem::shmem::VMapOwned<gem::AuroraGemData, PAGE_SIZE>,
    /// Cumulative `completed_timeline` publisher into `_progress_vmap`; detached in `PinnedDrop`
    /// before `_progress_vmap` is unmapped.
    progress_timeline: shim::ProgressTimeline,
    pub(crate) stamp_slot: Arc<StampSlot>,
    pub(crate) render_stamp_slot: Arc<StampSlot>,
    /// Ended with EIO: the failure a failed kick's out-syncs carry (`failed_fence`), allocated
    /// up front so that installing it cannot fail.
    failed: Fence,
    /// Serializes ioctl submissions and owns the validated outputs of a partial KICK.
    #[pin]
    pending_kick: Mutex<Option<PendingKick>>,
    /// A `shim::OutFence` (`into_raw`) kept for the next kick, or null: the fence its out-syncs
    /// get once it published, allocated before it commits (`OutFenceLease`).
    out_fence: core::sync::atomic::AtomicPtr<core::ffi::c_void>,
    #[pin]
    inner: Mutex<QueueInner>,
}

/// Why a KICK kept a command for the backlog worker, or the worker put its oldest back
/// (`aurora_keep`): the keep points of `kick_core`, each where stock's publication waits.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
#[repr(u8)]
pub(crate) enum KeepReason {
    /// An in-fence firmware cannot take: a host wait.
    Waits = 0,
    /// An in-fence whose kick another queue keeps: a wait for its publication.
    Inputs = 1,
    /// Kept work of its engine ahead of it.
    BehindEngine = 2,
    /// Its engine's window full: a wait for the oldest command in flight.
    Window = 3,
    /// A pool or heap to grow or drain first.
    Pool = 4,
    /// Host-written timestamps of the queue's earlier work it reads.
    TsBarrier = 5,
    /// A graph, sibling, install or backing the worker builds first.
    Build = 6,
    /// A recovery: an adopted wait to settle, or the kick gate.
    FwSettle = 7,
    /// A barrier on kept work of the other engine.
    Barrier = 8,
    /// Ring, record, WorkNode or admission room, at the next event pass.
    Room = 9,
    /// Another VM's Classic work holding the slot.
    ClassicSlot = 10,
    /// A replay waiting for its producer, or a render waiting for compute republication.
    Replay = 11,
}

/// The backlog's lanes (`QueueInner::backlog`): on SKSM one per engine, as stock's G17 has a
/// scheduler per engine of a queue (g17/queue/mod.rs:569-577), so kept work of one engine never
/// holds the other's; on Classic one for both, as stock's G16 schedules each submission whole on
/// one scheduler per queue (g16/job.rs:3-9).
pub(crate) const LANES: usize = 2;
pub(crate) const LANE_RENDER: usize = 0;
pub(crate) const LANE_COMPUTE: usize = 1;

/// What a kept part of one lane publishes after in the other (`Deferred::after`): a part of the
/// same KICK (its index in `KeepPlan::parts`), or the newest part that lane already holds.
#[derive(Clone, Copy, Debug)]
pub(crate) enum After {
    Part(usize),
    Seq(u64),
}

/// A KICK kept as parts in more than one lane: its outputs resolve once every part has ended,
/// with the first error a part ended with (`Queue::resolve_deferred`).
pub(crate) struct KickParts {
    left: core::sync::atomic::AtomicU32,
    error: core::sync::atomic::AtomicI32,
}

/// One part of a KICK `kick_core` keeps: commands of one lane, oldest first.
pub(crate) struct PlannedPart {
    pub(crate) lane: usize,
    pub(crate) cmds: KVec<DecodedCmd>,
    /// What its first command was kept behind (`Deferred::gate`).
    gate: Option<Fence>,
    pub(crate) after: Option<After>,
    /// Why its first command was kept, and its index in the KICK (`aurora_keep`).
    why: (KeepReason, usize),
}

/// The commands a KICK keeps, as parts of the backlog's lanes (`Queue::keep_parts`). A lane
/// holds every later command of its engine once it has kept work, in the backlog or in this
/// KICK; the other lane's commands publish at once unless one has a barrier on the held lane's
/// kept work, which it then publishes after, as stock orders a command behind the other
/// engine's latest unpublished one through that one's publication (`ordering_firmware_sched_wait`,
/// g17/queue/mod.rs:511-514).
pub(crate) struct KeepPlan {
    pub(crate) parts: KVec<PlannedPart>,
    /// Each lane's part still taking its later commands.
    open: [Option<usize>; LANES],
    /// Each lane's newest part of this KICK.
    newest: [Option<usize>; LANES],
    /// Each lane holds its later commands.
    pub(crate) held: [bool; LANES],
}

impl KeepPlan {
    pub(crate) fn new(held: [bool; LANES]) -> Self {
        Self {
            parts: KVec::new(),
            open: [None; LANES],
            newest: [None; LANES],
            held,
        }
    }

    fn is_empty(&self) -> bool {
        self.parts.is_empty()
    }

    /// A kept KICK needs a part to own its output even when its ring was empty or all
    /// padding. With no command to carry the inputs, the worker waits for them on the host.
    pub(crate) fn ensure_part(&mut self, why: (KeepReason, usize)) -> Result {
        if self.is_empty() {
            self.parts.push(
                PlannedPart {
                    lane: LANE_RENDER,
                    cmds: KVec::new(),
                    gate: None,
                    after: None,
                    why,
                },
                GFP_NOWAIT,
            )?;
        }
        Ok(())
    }

    /// Keep `cmd` in `lane`, from now on held: in the lane's open part, or in a new part behind
    /// `gate` (then its first command) when none is open or `cmd` publishes `after` the other
    /// lane.
    pub(crate) fn keep(
        &mut self,
        lane: usize,
        cmd: &DecodedCmd,
        gate: Option<Fence>,
        why: (KeepReason, usize),
        after: Option<After>,
    ) -> Result {
        let open = self
            .open
            .get(lane)
            .copied()
            .flatten()
            .filter(|_| after.is_none());
        let i = match open {
            Some(i) => i,
            None => {
                self.parts.push(
                    PlannedPart {
                        lane,
                        cmds: KVec::new(),
                        gate,
                        after,
                        why,
                    },
                    GFP_NOWAIT,
                )?;
                let i = self.parts.len() - 1;
                if let (Some(o), Some(n)) = (self.open.get_mut(lane), self.newest.get_mut(lane)) {
                    *o = Some(i);
                    *n = Some(i);
                }
                i
            }
        };
        self.parts
            .get_mut(i)
            .ok_or(EINVAL)?
            .cmds
            .push(cmd.clone(), GFP_NOWAIT)?;
        if let Some(h) = self.held.get_mut(lane) {
            *h = true;
        }
        Ok(())
    }

    /// What a command of `lane` with a barrier on the other lane's held work publishes after:
    /// this KICK's newest part of that lane, whose later commands then go to a new part after
    /// it; else that lane's newest part in the backlog (`backlog_seq`).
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

/// A kick that could not publish when it was made, kept in its queue's backlog until it can.
/// Stock queues such a job for its scheduler, which publishes it once its dependencies have
/// signalled; its ioctl never waits for them (`RtInner::drain`, g17/job.rs:939-1100;
/// g16/job.rs:1-25). Its commands are decoded at its KICK, which moves the ring past them, as
/// stock copies a submission's commands at the ioctl. It holds commands of one lane
/// (`KeepPlan`): while a lane holds kept work, every later command of it is kept behind, so each
/// lane publishes in submission order, as stock publishes from the ioctl only behind no backlog
/// of the command's engine (g17/queue/mod.rs:544-547).
struct Deferred {
    /// Its inputs: in-fences firmware cannot take.
    waits: KVec<Fence>,
    /// Its inputs firmware takes: in-fences of kicks of other queues of the VM, taken as firmware
    /// waits at its publication once their kicks are published (`settle_inputs`), as stock's
    /// publication converts its sources (g17/runtime/backend.rs:213-418).
    inputs: KVec<Fence>,
    /// What its next command was kept behind, waited for first: another VM's Classic work holding
    /// the shared slot (`Firmware::classic_begin_compute`), or the next firmware event pass. Not
    /// one of its inputs: its error is not the command's (`next_wait`). None for one kept only so
    /// that the worker builds or prepares what it needs (`sksm_graph_from_worker`).
    gate: Option<Fence>,
    /// An input ended with an error: its commands are cancelled (ECANCELED), as stock cancels a
    /// job whose input failed (g16/queue.rs:33-35).
    failed: bool,
    /// Whether the originating KICK carried `DRM_AURORA_KICK_NO_QUERY_ACCESS`, so the backlog
    /// worker's `settle_inputs` matches the ioctl path consistently.
    no_query_access: bool,
    cmds: KVec<DecodedCmd>,
    /// Its first command not published yet.
    next: usize,
    /// The fence its out-syncs got at its KICK, resolved once it has published; none for a
    /// replay.
    out: Option<Fence>,
    /// A replay (`Queue::settle_restart`): for each command, what a G17P restart dropped
    /// unexecuted, published again under its own fence. Empty for a kept KICK.
    replay: KVec<Replayed>,
    /// When the replay's commands left their slots (`fence::now_ns`), for its bound
    /// (`REPLAY_STALL_NS`); 0 for a kept KICK.
    parked_at: u64,
    /// Its lane (`LANES`), and its place in it, counted from 1 (`QueueInner::lane_seq`).
    lane: usize,
    seq: u64,
    /// The other lane's part it publishes after, by lane and place (`KeepPlan::after_other`).
    after: Option<(usize, u64)>,
    /// Bounded count of transient `GFP_NOWAIT` `StampSlot` fence retries in `publish_backlog()`.
    nowait_retries: u8,
    /// Pre-resolved host timestamp writes (mapped outside `Queue::inner` at KICK), keyed by
    /// `DecodedCmd::end_cons`, so `publish_backlog()` never locks `vm.inner` or `gem_vmap`.
    ts_writes: KVec<(u32, KBox<TsDropNode>)>,
    /// Its KICK's other parts, when it was kept in more than one (`KickParts`).
    parts: Option<Arc<KickParts>>,
}

/// A command of a replay (`Deferred::replay`): what its slot gave back (`StampSlot::take_set`),
/// and the command it waits for in firmware, from its first publication (`Retained`).
struct Replayed {
    parked: Parked,
    producers: [Option<Fence>; 2],
}

/// The members of a G17P engine's restart set for its log line (`Queue::settle_engine`), each
/// as its stamp and what it is: `R` ran, `D` dropped and replayable, `L` lost (started, not kept,
/// or with a consumer), `W` not retired yet, `F` failed, `x` released, `*` exhausted, `?` not
/// retained. Truncated with `...` past its room.
pub(crate) struct RestartList {
    buf: [u8; 384],
    len: usize,
}

impl RestartList {
    pub(crate) const fn new() -> Self {
        Self {
            buf: [0; 384],
            len: 0,
        }
    }

    /// Add `m`, which the queue still keeps to publish again if `retained`.
    pub(crate) fn push(&mut self, m: &SetMember, retained: bool) {
        let g = m.group;
        let what = if m.released {
            'x'
        } else if !g.innocent {
            'F'
        } else if g.ran {
            'R'
        } else if g.lost {
            'L'
        } else if g.abandoned {
            'D'
        } else {
            'W'
        };
        let star = if g.exhausted { "*" } else { "" };
        let q = if retained { "" } else { "?" };
        let _ =
            core::fmt::Write::write_fmt(self, format_args!(" {}:{}{}{}", m.stamp, what, star, q));
    }

    pub(crate) fn as_str(&self) -> &str {
        self.buf
            .get(..self.len)
            .and_then(|b| core::str::from_utf8(b).ok())
            .unwrap_or("")
    }
}

impl core::fmt::Write for RestartList {
    fn write_str(&mut self, s: &str) -> core::fmt::Result {
        const MORE: &[u8] = b" ...";
        let room = self.buf.len() - MORE.len();
        if self.len > room {
            return Err(core::fmt::Error);
        }
        let take = s.len().min(room - self.len);
        let (Some(dst), Some(src)) = (
            self.buf.get_mut(self.len..self.len + take),
            s.as_bytes().get(..take),
        ) else {
            return Err(core::fmt::Error);
        };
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
    /// What it waits for next, if anything (`next_wait`).
    fn pending_wait(&mut self) -> Option<Fence> {
        next_wait(&mut self.gate, &mut self.waits, &mut self.failed)
    }
}

/// The newest published renders of a queue a `RenderLog` holds.
pub(crate) const RENDER_LOG: usize = 128;

/// Where a published render landed (`RenderLog`).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) struct RenderMark {
    /// Its number in the queue's ring order (`DecodedCmd::rseq`), from 1.
    pub(crate) seq: u64,
    /// SKSM: its FS kick timestamp. Classic: the full FS sequence before wire encoding.
    pub(crate) kick: u64,
    /// SKSM: its stamp in its pair's slot, which names its fence. Classic: its pair's id.
    pub(crate) stamp: u64,
    /// The render pair it ran on.
    pub(crate) pair: u8,
    /// Classic: it ran InitBM.
    pub(crate) initbm: bool,
}

impl RenderMark {
    /// The Classic wire stamp wraps every 2^24 submissions. Keep the full
    /// slot sequence for ordering until the barrier target is selected.
    pub(crate) const fn classic_target(self) -> u32 {
        (self.kick as u32).wrapping_mul(0x100)
    }

    const EMPTY: Self = Self {
        seq: 0,
        kick: 0,
        stamp: 0,
        pair: 0,
        initbm: false,
    };
}

/// What a compute command waiting for a render and every render before it waits for on one
/// render pair (`RenderLog::through`).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum Through {
    /// No such render ran on the pair.
    Nothing,
    /// The newest landing of those renders on the pair.
    At(RenderMark),
    /// Some may be older than the log holds: the pair's newest render stands in, ending after
    /// them.
    Newest,
}

/// The newest `RENDER_LOG` published renders of a queue by number, each where it landed, so that
/// a compute command waits in firmware for the render its `prior_render` names
/// (`ring::render_target`) and the renders before it, not for the newest render in flight, as
/// stock waits through the named prefix of the queue's renders (`Order::new`, g17/job.rs:56-107,
/// `EnqueueOrdering::build`, g17/queue/mod.rs:344-352; `cross_engine_wait`, g16/engine.rs:
/// 2059-2212). Made with the queue: nothing is allocated after.
pub(crate) struct RenderLog {
    /// By number modulo `RENDER_LOG`; number 0 is an empty entry.
    marks: KVec<RenderMark>,
    /// The newest number noted.
    newest: u64,
}

impl RenderLog {
    pub(crate) fn new() -> Result<Self> {
        let mut marks = KVec::with_capacity(RENDER_LOG, GFP_KERNEL)?;
        for _ in 0..RENDER_LOG {
            marks
                .push_within_capacity(RenderMark::EMPTY)
                .map_err(|_| ENOMEM)?;
        }
        Ok(Self { marks, newest: 0 })
    }

    /// The render numbered `m.seq` landed at `m`; a replay lands again. An entry never goes back
    /// to an older number.
    pub(crate) fn note(&mut self, m: RenderMark) {
        if m.seq == 0 {
            return;
        }
        let i = (m.seq % RENDER_LOG as u64) as usize;
        if let Some(e) = self.marks.get_mut(i).filter(|e| e.seq <= m.seq) {
            *e = m;
        }
        self.newest = self.newest.max(m.seq);
    }

    /// Both kicks belong to this pair's fragment QID. A replay can put a
    /// prefix kick after the overlapping render. Avoid scanning the log
    /// when the overlap already requires the newest kick.
    pub(crate) fn render_wait(
        &self,
        target: u64,
        pair: usize,
        last: Option<(u32, u64)>,
        overlap: Option<(u32, u64)>,
    ) -> Option<(u32, u64)> {
        if overlap.is_some() && overlap == last {
            return last;
        }
        overlap.max(fs_kick_through(last, self.through(target, pair)))
    }

    /// What a compute command waiting for render `target` and every render before it waits for on
    /// render pair `pair`: the greatest kick there of the renders numbered up to `target` (a
    /// replay's comes after the renders before it), nothing when none ran there, or the pair's
    /// newest once the log has let renders go. Stale slots whose `seq + RENDER_LOG <= newest`
    /// (left behind by a skipped/cancelled sequence hole) are ignored so eviction falls back to
    /// `Through::Newest`.
    pub(crate) fn through(&self, target: u64, pair: usize) -> Through {
        let floor = self.newest.saturating_sub(RENDER_LOG as u64);
        let at = self
            .marks
            .iter()
            .filter(|m| m.seq > floor && m.seq <= target && usize::from(m.pair) == pair)
            .max_by_key(|m| m.kick);
        match at {
            Some(m) => Through::At(*m),
            None if self.newest > RENDER_LOG as u64 => Through::Newest,
            None => Through::Nothing,
        }
    }
}

/// The FS kick a compute command waits for on a render pair whose newest is `last`, for
/// `through` (`RenderLog::through`): never a later one than `last`, which a GPU recovery leaves
/// as the newest kick still running (`keep_surviving_kicks`), and none once the pair has none.
pub(crate) fn fs_kick_through(last: Option<(u32, u64)>, through: Through) -> Option<(u32, u64)> {
    match through {
        Through::Nothing => None,
        Through::At(m) => last.map(|(qid, ts)| (qid, ts.min(m.kick))),
        Through::Newest => last,
    }
}

/// Why a render must stay on the host for its compute prefix.
pub(crate) fn render_compute_hold(
    cmd: &DecodedCmd,
    published: u64,
    replay_from: Option<u64>,
) -> Option<KeepReason> {
    let (ta, frag) = ring::render_compute_targets(cmd);
    let target = ta.max(frag)?;
    if target > published {
        // Keep the normal lane dependency even if a replay is ahead of it.
        Some(KeepReason::Barrier)
    } else if replay_from.is_some_and(|first| target >= first) {
        Some(KeepReason::Replay)
    } else {
        None
    }
}

/// The newest published compute commands of a queue a `ComputeLog` holds.
pub(crate) const COMPUTE_LOG: usize = 128;

/// Where a published compute command landed (`ComputeLog`).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) struct ComputeMark {
    /// Its number in the queue's ring order (`DecodedCmd::cseq`), from 1.
    pub(crate) seq: u64,
    /// SKSM: its compute kick timestamp.
    pub(crate) kick: u64,
    /// SKSM: its stamp in its channel's slot, which names its fence.
    pub(crate) stamp: u64,
    /// The compute channel it ran on.
    pub(crate) ch: u8,
}

impl ComputeMark {
    const EMPTY: Self = Self {
        seq: 0,
        kick: 0,
        stamp: 0,
        ch: 0,
    };
}

/// What a render stage waiting for a compute command and every compute before it waits for on one
/// compute channel (`ComputeLog::through`).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum CompThrough {
    /// No such compute ran on the channel.
    Nothing,
    /// The newest landing of those computes on the channel.
    At(ComputeMark),
    /// Some may be older than the log holds: the channel's newest compute stands in.
    Newest,
}

/// The newest `COMPUTE_LOG` published compute commands of a queue by number, each where it landed,
/// so that a render's TA and fragment stages wait in firmware only through the exact compute
/// prefixes named by `ta_prior_compute` and `frag_prior_compute`. Allocated once with the queue.
pub(crate) struct ComputeLog {
    /// By number modulo `COMPUTE_LOG`; number 0 is an empty entry.
    marks: KVec<ComputeMark>,
    /// The newest number noted.
    newest: u64,
}

impl ComputeLog {
    pub(crate) fn new() -> Result<Self> {
        let mut marks = KVec::with_capacity(COMPUTE_LOG, GFP_KERNEL)?;
        for _ in 0..COMPUTE_LOG {
            marks
                .push_within_capacity(ComputeMark::EMPTY)
                .map_err(|_| ENOMEM)?;
        }
        Ok(Self { marks, newest: 0 })
    }

    /// The compute numbered `m.seq` landed at `m`; a replay lands again. An entry never goes back
    /// to an older number.
    pub(crate) fn note(&mut self, m: ComputeMark) {
        if m.seq == 0 {
            return;
        }
        let i = (m.seq % COMPUTE_LOG as u64) as usize;
        if let Some(e) = self.marks.get_mut(i).filter(|e| e.seq <= m.seq) {
            *e = m;
        }
        self.newest = self.newest.max(m.seq);
    }

    /// A compute packet already owns its sequence number. Unlike a render
    /// it counts back from the preceding sequence. A full join needs no scan.
    pub(crate) fn compute_prior(&self, seq: u64, back: u64, ch: usize) -> CompThrough {
        if back == 1 {
            return CompThrough::Newest;
        }
        match ring::compute_target(back, seq.saturating_sub(1)) {
            Some(target) => self.through(target, ch),
            None => CompThrough::Nothing,
        }
    }

    /// What a render waiting through compute `target` waits for on compute channel `ch`: the
    /// greatest kick there of computes numbered up to `target`, nothing when none ran there, or
    /// the channel's newest once older computes have been evicted. Stale slots whose
    /// `seq + COMPUTE_LOG <= newest` (left behind by a skipped/cancelled sequence hole) are
    /// ignored so eviction falls back to `CompThrough::Newest`.
    pub(crate) fn through(&self, target: u64, ch: usize) -> CompThrough {
        let floor = self.newest.saturating_sub(COMPUTE_LOG as u64);
        let at = self
            .marks
            .iter()
            .filter(|m| m.seq > floor && m.seq <= target && usize::from(m.ch) == ch)
            .max_by_key(|m| m.kick);
        match at {
            Some(m) => CompThrough::At(*m),
            None if self.newest > COMPUTE_LOG as u64 => CompThrough::Newest,
            None => CompThrough::Nothing,
        }
    }
}

/// The compute kick a render stage waits for on a compute channel whose newest is `last`, for
/// `through` (`ComputeLog::through`): never a later kick than `last`, which a GPU recovery leaves
/// as the newest kick still running.
pub(crate) fn comp_kick_through(
    last: Option<(u32, u64)>,
    through: CompThrough,
) -> Option<(u32, u64)> {
    match through {
        CompThrough::Nothing => None,
        CompThrough::At(m) => last.map(|(qid, ts)| (qid, ts.min(m.kick))),
        CompThrough::Newest => last,
    }
}

/// Resolve a render's exact per-stage compute dependencies into `ta_out` and `fs_out`.
///
/// When `promote_frag_to_ta` is true (unconditionally on M5), `frag_target` is always promoted
/// onto `ta_out` (`ta_target.max(frag_target)`) so a partial render triggered during tiling
/// cannot start a fragment pass before its fragment-stage compute dependency completes (R1/R8),
/// while still narrowing each channel's wait to the exact compute prefix instead of the newest
/// compute kick on that channel. On G17P (`promote_frag_to_ta == false`), `ta_out` takes
/// `comp_log.through(ta_target, ch)` and (when `frag_target > ta_target`) `fs_out` takes only
/// the channels where `comp_log.through(frag_target, ch)` advances past what `ta_out` already
/// waits for.
#[allow(clippy::too_many_arguments)]
pub(crate) fn resolve_render_compute_deps(
    comp_log: &ComputeLog,
    prior_comp_kicks: &[Option<(u32, u64)>; COMPUTE_CHANNELS_MAX],
    ta_target: Option<u64>,
    frag_target: Option<u64>,
    promote_frag_to_ta: bool,
    dep_class: u64,
    ta_out: &mut [(u32, u64, u64)],
    fs_out: &mut [(u32, u64, u64)],
) -> (usize, usize) {
    let eff_ta = if promote_frag_to_ta {
        ta_target.max(frag_target)
    } else {
        ta_target
    };
    let mut ta_n = 0usize;
    let mut fs_n = 0usize;
    for (ch, &last) in prior_comp_kicks.iter().enumerate() {
        let Some((qid, latest_ts)) = last else {
            continue;
        };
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
                .and_then(|t| comp_kick_through(Some((qid, latest_ts)), comp_log.through(t, ch)))
            {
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

/// The newest kick `last` (a QID and its kick timestamp) of a compute channel or render pair that a
/// later kick waits for in firmware, after a GPU recovery whose survivor on that QID is `kept`
/// (`StampSlot::surviving_kick`): the survivor's kick on the same QID, or none when nothing of it
/// survived (`Queue::keep_surviving_kicks`).
pub(crate) fn surviving_kick(last: Option<(u32, u64)>, kept: Option<u64>) -> Option<(u32, u64)> {
    last.zip(kept).map(|((qid, _), ts)| (qid, ts))
}

/// What a kept command waits for next (`Deferred::pending_wait`): first what it was kept behind
/// (`gate`), whose error is not its own, as stock's G16 engine keeps a command behind another
/// VM's work pending without failing it (g16/engine.rs:3-13); then its inputs (`waits`), the
/// first that has not signalled, dropping those that have and noting in `failed` an input that
/// ended with an error, as stock cancels a job whose input failed (g16/queue.rs:33-35).
pub(crate) fn next_wait(
    gate: &mut Option<Fence>,
    waits: &mut KVec<Fence>,
    failed: &mut bool,
) -> Option<Fence> {
    if let Some(f) = gate.as_ref() {
        if !shim::fence_is_signaled(f.raw()) {
            return Some(f.clone());
        }
        *gate = None;
    }
    while let Some(f) = waits.last() {
        if !shim::fence_is_signaled(f.raw()) {
            return Some(f.clone());
        }
        *failed |= shim::fence_error(f.raw()) < 0;
        waits.pop();
    }
    None
}

/// A queue's kept kicks, oldest first, as many as its KICKs keep: stock's scheduler takes every
/// job a submit brings, and only its publication waits, for a credit, through a fence callback
/// (`RtInner::drain`, g17/job.rs:940-990), so a KICK never waits for room. The oldest is taken and
/// put back in the slot it left (`put_back`), without moving the rest and without room, so a
/// publication never loses the kick it took, as stock's scheduler keeps a job it cannot publish
/// yet at its head. The room the taken ones leave goes once it is half the store (`reserve`), and
/// a drained store past `FIFO_KEEP` is freed only by an idle queue, which took nothing (`trim`).
/// It grows without contiguous pages (`KVVec`), as stock's frontiers do (g17/queue/mod.rs:132-143).
pub(crate) struct Fifo<T> {
    slots: KVVec<Option<T>>,
    /// The oldest's slot; every slot from it on is full, every one before it empty.
    head: usize,
}

/// Kept kicks a drained queue keeps room for.
const FIFO_KEEP: usize = 64;

impl<T> Fifo<T> {
    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) const fn new() -> Self {
        Self {
            slots: KVVec::new(),
            head: 0,
        }
    }

    pub(crate) fn with_capacity(cap: usize) -> Result<Self> {
        Ok(Self {
            slots: KVVec::with_capacity(cap, GFP_KERNEL)?,
            head: 0,
        })
    }

    pub(crate) fn is_empty(&self) -> bool {
        self.head == self.slots.len()
    }

    pub(crate) fn len(&self) -> usize {
        self.slots.len().saturating_sub(self.head)
    }

    pub(crate) fn first(&self) -> Option<&T> {
        self.slots.get(self.head).and_then(Option::as_ref)
    }

    pub(crate) fn first_mut(&mut self) -> Option<&mut T> {
        self.slots.get_mut(self.head).and_then(Option::as_mut)
    }

    pub(crate) fn iter(&self) -> impl Iterator<Item = &T> {
        self.slots[self.head..].iter().flatten()
    }

    /// Room for one more at either end using `GFP_NOWAIT` (safe under `Queue::inner` and inside
    /// the `dma_fence` signaling path).
    pub(crate) fn reserve_nowait(&mut self) -> Result {
        self.reserve_for_flags(1, GFP_NOWAIT)
    }

    /// Room for `n` more using `GFP_NOWAIT`.
    pub(crate) fn reserve_for_nowait(&mut self, n: usize) -> Result {
        self.reserve_for_flags(n, GFP_NOWAIT)
    }

    /// Room for one more, as `reserve` (used in KUnit tests).
    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn reserve(&mut self) -> Result {
        self.reserve_for_flags(1, GFP_KERNEL)
    }

    fn reserve_for_flags(&mut self, n: usize, flags: kernel::alloc::Flags) -> Result {
        if self.is_empty() {
            /* Drained: start again at the front, keeping the store. */
            self.slots.clear();
            self.head = 0;
        } else if self.head > FIFO_KEEP && 2 * self.head >= self.slots.len() {
            /* The empty slots are the taken ones, all before `head`. */
            self.slots.retain(|s| s.is_some());
            self.head = 0;
        }
        Ok(self.slots.reserve(n, flags)?)
    }

    /// If `self` cannot accept `n` more pushes without allocating, return the total capacity to
    /// pre-allocate outside `Queue::inner`.
    pub(crate) fn needs_grow(&self, n: usize) -> Option<usize> {
        let live = self.len();
        let need = live.saturating_add(n);
        if self.slots.capacity().saturating_sub(self.slots.len()) >= n {
            return None;
        }
        Some(need.max(self.slots.capacity().saturating_mul(2)).max(FIFO_KEEP))
    }

    /// Move all live entries into a larger buffer allocated outside `Queue::inner` (zero alloc).
    /// Returns the old backing store so the caller drops it outside `Queue::inner`.
    pub(crate) fn grow_into(&mut self, mut new_slots: KVVec<Option<T>>) -> KVVec<Option<T>> {
        if new_slots.capacity() < self.len() {
            return new_slots;
        }
        let mut old = core::mem::take(&mut self.slots);
        let head = core::mem::replace(&mut self.head, 0);
        for v in old.drain_all().skip(head).flatten() {
            let _ = new_slots.push_within_capacity(Some(v));
        }
        self.slots = new_slots;
        old
    }

    /// Free a drained store past `FIFO_KEEP`. Only from a publication that found the queue idle
    /// and took nothing: a `put_back` needs the slot its take left.
    pub(crate) fn trim(&mut self) {
        if self.is_empty() && self.slots.capacity() > FIFO_KEEP {
            self.slots = KVVec::new();
            self.head = 0;
        }
    }

    /// Add `v` as the newest, with the room `reserve` made; `v` back without it.
    pub(crate) fn push_back(&mut self, v: T) -> Result<(), T> {
        match self.slots.push_within_capacity(Some(v)) {
            Ok(()) => Ok(()),
            Err(PushError(v)) => v.map_or(Ok(()), Err),
        }
    }

    /// Add `v` as the oldest: into the slot the last `pop_front` left, else with the room
    /// `reserve` made; `v` back without it.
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

    /// Put `v`, the oldest the last `pop_front` took, back in the slot that take left: it needs no
    /// room, so it never fails. Nothing reuses or frees that slot before the put-back
    /// (`reserve`, `trim` and `take_all` never run between them); were it gone, the room the
    /// caller's `reserve` made before the take holds `v`.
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

    /// Take the oldest. Its slot stays, empty, for `put_back`, until the next `reserve`, `trim`
    /// or `take_all`.
    pub(crate) fn pop_front(&mut self) -> Option<T> {
        let v = self.slots.get_mut(self.head)?.take();
        self.head += 1;
        v
    }

    /// Take them all, oldest first.
    #[cfg(CONFIG_KUNIT)]
    pub(crate) fn take_all(&mut self) -> impl Iterator<Item = T> {
        self.head = 0;
        core::mem::take(&mut self.slots).into_iter().flatten()
    }
}

/// A G17P queue decides to publish again, or fail, the work a restart dropped only when two
/// looks this far apart agree (stock `ABANDON_GRACE_NS`, g17/queue/render.rs:331-333).
const ABANDON_GRACE_NS: u64 = 2_000_000;

/// How long after a G17P restart a compute command it kept (`StampSlot::mark_g17p_restart`) may
/// wait for firmware to retire it: past that it fails with ECANCELED, as before compute was kept,
/// long before the watchdog's first look (`SKSM_POLL_MS`). Stock waits as long for the proof a
/// compute replay needs (`CONSUMER_WAIT_NS`, g17/runtime/compute_replay.rs:9-10).
const KEPT_COMPUTE_NS: u64 = 300_000_000;

/// How long a replay may take to publish: past that its commands not yet published fail with
/// ENODATA, which stays out of the VM status (stock `background_stalled` and
/// `fail_stalled_replay`, g17/timeout.rs:31-35, g17/queue/render.rs:3343-3358).
const REPLAY_STALL_NS: u64 = 10_000_000_000;

/// What a pass over the backlog left (`Queue::kick_core`).
pub(crate) enum Next {
    /// The kick published, or the worker must select a lane again before sleeping.
    Done,
    /// The backlog is empty.
    Idle,
    /// The oldest kick waits for this.
    Wait(Fence),
    /// The oldest kept parts of both lanes wait, each for one of these.
    Wait2(Fence, Fence),
    /// The oldest kick waits for another VM's Classic claim that is still publishing, or for the
    /// queue's own work: try again soon.
    Retry,
    /// The work a G17P restart kept waits for its queue's decision (`Queue::settle_restart`),
    /// or a queue to close for its open client waits for the firmware's recovery to end
    /// (`Queue::close_for_open_client`): look again `ABANDON_GRACE_NS` later.
    Later,
}

/// A gate blocks only its lane. Reselect to run a ready peer or arm
/// both waits, retaining the original gate on the requeued part.
pub(crate) fn requeue_next(blocker: Option<&Fence>, other_pending: bool) -> Next {
    match blocker {
        Some(_) if other_pending => Next::Done,
        Some(f) => Next::Wait(f.clone()),
        None => Next::Retry,
    }
}

/// What the worker should do after putting a blocked part back with its gate.
fn blocked_next(blocker: Option<&Fence>, reason: KeepReason, reselect: bool) -> Next {
    if blocker.is_none() && reason == KeepReason::Replay {
        return Next::Done;
    }
    requeue_next(blocker, reselect)
}

/// A committed prefix may be the only work in flight. Ring it and arm
/// its watchdog before the worker can sleep on the rest of the kick.
pub(crate) fn finish_backlog_pass<G, P: DoorbellPort>(
    g: G,
    db: &mut DoorbellBatch<P>,
    published: bool,
    arm: impl FnOnce(),
) {
    unlock_then_ring(g, db);
    if published {
        arm();
    }
}

/// Which close took a queue's firmware state (`QueueInner::take_held`). Only the first does, as
/// only a context's first close counts in stock (`Context::note_closed` and `is_closed`,
/// g17/context.rs:938-950; `release_queue`, g17/runtime/backend.rs:127-162). The kernel's close
/// for an open client (`Queue::close_for_open_client`) takes it while the client still holds
/// the queue; the client's own close, the queue's drop, then finds it taken and releases
/// nothing twice: no second SchedulerStateRelease, ContextKill or FreeListRelease, and no QID
/// freed again.
#[derive(Copy, Clone, Debug, Default, PartialEq, Eq)]
pub(crate) enum Closed {
    #[default]
    Open,
    /// The kernel closed it for its client, which still holds it: its VM failed as its own.
    ForOpenClient,
    /// Its client closed it.
    ByClient,
}

impl Closed {
    /// Close it, for its open client (`for_open_client`) or by its client. True only for the
    /// first close, which takes the queue's firmware state.
    pub(crate) fn close(&mut self, for_open_client: bool) -> bool {
        if *self != Self::Open {
            return false;
        }
        *self = if for_open_client {
            Self::ForOpenClient
        } else {
            Self::ByClient
        };
        true
    }
}

/// What a queue's backlog worker does about its queue's VM (`failed_open_owner`).
#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(crate) enum OpenOwner {
    /// Nothing.
    Keep,
    /// Look again once the firmware's recovery has ended.
    Later,
    /// Close the queue for its open client (`Queue::close_for_open_client`).
    Close,
}

/// Whether a queue is closed for its open client (stock `failed_open_owner`,
/// g17/runtime/render/exit.rs:45-53 and g17/queue/compute/exit.rs:89-98, which
/// `close_failed_owners` closes, g17/runtime/compute_exit.rs:502-522): a G17P queue (`g17p`;
/// not Classic, and not M5, which stock leaves out) whose VM failed as its own (`vm_failed`: a
/// GPU recovery found it guilty, a compute fault failed its command, or the watchdog did), that
/// its client has not closed (`open`), and that holds firmware state (`holds`, an SKSM graph),
/// as stock finds such an owner only through a pair or a quarantined compute queue. Only on a
/// healthy firmware (`healthy`), once its recovery has ended (`recovering`): stock closes them
/// on an event pass with no recovery pending (`service_compute_exit`,
/// g17/runtime/compute_exit.rs:234-253).
pub(crate) const fn failed_open_owner(
    g17p: bool,
    vm_failed: bool,
    open: bool,
    holds: bool,
    healthy: bool,
    recovering: bool,
) -> OpenOwner {
    if !(g17p && vm_failed && open && holds && healthy) {
        OpenOwner::Keep
    } else if recovering {
        OpenOwner::Later
    } else {
        OpenOwner::Close
    }
}

/// Whether the quarantine can let a graph go. A graph whose context was killed (`killed`) goes
/// once firmware acknowledged that kill (`kill_acked`), or has stopped: the kill names the
/// context and its queues until then, even once their commands retired, so the QID and the
/// graph get no successor before that, as a stock queue whose context's kill is unfinished is not
/// reusable and a recovery does not finish it (`Queue::reusable`, `kill_unfinished`,
/// g17/queue/compute.rs:2196-2228; `Kill::unfinished`, g17/context.rs:279-310; a restart
/// between a kill's publication and its acknowledgment does not count, `restarted_since`,
/// g17/context.rs:1466-1481). One with no kill goes once its work drained (`drained`), or once a
/// recovery ran since its quarantine (`restarted`).
/// Next non-zero free-list generation after firmware consumed `FreeListRelease`, matching stock
/// `begin_growth` (g17/queue/compute.rs:2950) and `reset_for_pool`.
pub(crate) const fn next_freelist_gen(gen: u64) -> u64 {
    let next = gen.wrapping_add(1);
    if next == 0 {
        1
    } else {
        next
    }
}

pub(crate) fn quarantine_settled(
    killed: bool,
    kill_acked: bool,
    drained: impl FnOnce() -> bool,
    restarted: bool,
    stopped: bool,
) -> bool {
    if killed {
        kill_acked || stopped
    } else {
        restarted || drained()
    }
}

/// Whether a quarantined compute graph's pool may be released (`FreeListRelease`) and recycled
/// once `quarantine_settled` passes (stock `killed_pool_settled`, g17/queue/compute.rs:166-184).
///
/// On G17P (`!is_m5`), `ContextKill` acknowledgment or recovery cancellation can arrive while
/// firmware still holds internal references to unretired kicks on that pool slot; sending
/// `FreeListRelease` before `fl_ctrl.completed == fl_state.submitted` crashes RTKit (`FAR=0x8`,
/// NULL + 8 on the released pool slot). Wait until stamps and pool counters drain, a subsequent
/// GPU restart completes, or firmware stops.
pub(crate) fn compute_quarantine_pool_settled(
    is_m5: bool,
    pool_used: bool,
    drained_and_counters: impl FnOnce() -> bool,
    restarted: bool,
    stopped: bool,
) -> bool {
    is_m5 || !pool_used || stopped || restarted || drained_and_counters()
}

/// Where a graph the quarantine lets go goes (`quarantine_exit`).
#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(crate) enum QuarantineExit {
    /// Back to its pool, as a released graph goes, after its FreeListRelease.
    Recycle,
    /// Into the quarantine again: firmware still holds an item of it.
    Keep,
    /// Freed: firmware stopped.
    Free,
}

/// Where a graph the quarantine lets go (`quarantine_settled`) goes. Its QIDs' firmware
/// bindings name its queue records, rings and support pages until another owner rebinds them,
/// so while firmware runs it goes back to its pool and is never freed, as stock returns a
/// killed queue to service in place (`recycle_killed`, g17/queue/compute.rs:2497-2528). It
/// waits while firmware still holds an item of it (`consumed`; stock recycles only once the
/// ring is consumed, `recycle_quarantined_idle`, compute.rs:2529-2550). It is freed only once
/// firmware `stopped`.
pub(crate) fn quarantine_exit(stopped: bool, consumed: impl FnOnce() -> bool) -> QuarantineExit {
    if stopped {
        QuarantineExit::Free
    } else if consumed() {
        QuarantineExit::Recycle
    } else {
        QuarantineExit::Keep
    }
}

/// What a queue's close does with one of its SKSM graphs (`graph_release`).
#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(crate) enum GraphRelease {
    /// Firmware is done with it: its free list is released and it goes back to its pool, or
    /// into the quarantine, its context killed, should firmware not take that release.
    Release,
    /// Into the quarantine until firmware is done with it. `kill`: a ContextKill of its context
    /// is posted now.
    Quarantine { kill: bool },
    /// Firmware stopped and runs nothing of it any more: it goes.
    Free,
}

/// What a queue's close does with one of its SKSM graphs (`Queue::release_sksm_compute`,
/// `release_sksm_render`), by the firmware's state (`healthy`, `stopped`) and the graph's: its
/// work `drained`, a channel-error ack of it firmware has not consumed (`ack_unposted`), its
/// context `killed` already, or its context's compute `failed` (`compute_fault_pending`).
/// Released only when nothing of it remains for firmware and its context's compute did not
/// fail. Otherwise quarantined while firmware runs, its context killed by a healthy firmware
/// unless it was already: a context is killed at most once (`SksmContext::kill`), as stock kills
/// one only while no kill of it was published (`kill_releases_render`, `render_kill_eligible`,
/// `publish_compute_exit`, g17/runtime/compute_exit.rs:69-80, 322-326, 478-487): on stock, a
/// second kill of a killed context made the firmware fault on the killed pair's own tiling queue.
/// A closed context whose compute failed is killed even when its graphs drained, as stock's
/// `kill_route` takes the kill through the compute exit for it
/// (g17/runtime/compute_exit.rs:124-134, 469-477). A G17P compute graph still running a command
/// with ray-traversal scratch (`traversal`) is never killed unless its context's compute failed:
/// on the A18 Pro, killing a traversal that stopped making progress crashed the firmware or
/// stalled every later render, so it stays quarantined until its commands retire (stock
/// `active_traversal`, `exit_candidate`, g17/queue/compute/exit.rs:100-121).
pub(crate) const fn graph_release(
    healthy: bool,
    stopped: bool,
    drained: bool,
    ack_unposted: bool,
    killed: bool,
    failed: bool,
    traversal: bool,
) -> GraphRelease {
    if healthy && drained && !ack_unposted && !killed && !failed {
        GraphRelease::Release
    } else if !stopped {
        GraphRelease::Quarantine {
            kill: healthy && !killed && (!traversal || failed),
        }
    } else {
        GraphRelease::Free
    }
}

/// What a queue's close gives back (`QueueInner::take_held`): its Classic compute pipe, or its
/// SKSM graphs, with the claims that count them.
struct Held {
    comp_pipe: Option<KBox<ClassicCompPipe>>,
    sksm_comp: Option<KBox<SksmComputeGraph>>,
    sksm_siblings: KVec<ComputeSibling>,
    sksm_rend: Option<KBox<SksmRenderGraph>>,
    rend_sib: Option<RenderSibling>,
    qid_claim: Option<QuotaClaim>,
    rend_claim: Option<QuotaClaim>,
}

/// What `Queue::release_held` leaves for its close to finish (`Queue::finish_held`).
struct Released {
    /// A quarantine keeps the queue's own QID.
    keep_qid: bool,
    /// A quarantine holds the queue's VM.
    quarantined_vm: bool,
    /// The claims no quarantine took.
    qid_claim: Option<QuotaClaim>,
    rend_claim: Option<QuotaClaim>,
}

/// Action after [`backlog_work`] tries to arm its dependency callback(s).
#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(crate) enum BacklogArmAction {
    /// Armed or nothing left to publish: end this worker turn.
    Done,
    /// A waited fence already signalled before arm and the bounded retry budget remains: drop
    /// the inner lock and immediately re-enter `publish_backlog()` in this same worker turn.
    RetryNow,
    /// Requeue the worker via `w.kick()` and end this turn (bounded fallback or timed retry).
    Kick,
}

/// Decide the post-arm action for one [`backlog_work`] turn.
///
/// Only a fence wait whose `arm()` returned false (signalled before the callback attached) takes
/// the immediate in-worker retry, and at most once per turn (`retries_left > 0`). Timed retries
/// (`Next::Retry` / `Next::Later`) always end the turn with `Kick` so teardown boundaries remain
/// intact.
pub(crate) const fn backlog_arm_action(
    is_wait: bool,
    armed: bool,
    needs_kick: bool,
    retries_left: u8,
) -> BacklogArmAction {
    if is_wait {
        if armed {
            BacklogArmAction::Done
        } else if retries_left > 0 {
            BacklogArmAction::RetryNow
        } else {
            BacklogArmAction::Kick
        }
    } else if needs_kick {
        BacklogArmAction::Kick
    } else {
        BacklogArmAction::Done
    }
}

/// The backlog worker (`shim::Backlog`): publish what the queue's kept kicks no longer wait
/// for, then wait for the next one's dependency.
///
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
        let Some(w) = g.worker.as_ref() else {
            return;
        };
        let (is_wait, armed, needs_kick) = match next {
            Next::Wait(f) => (true, w.arm(0, &f), false),
            Next::Wait2(a, b) => (true, w.arm(0, &a) & w.arm(1, &b), false),
            Next::Retry | Next::Later => (false, false, true),
            Next::Done | Next::Idle => (false, false, false),
        };
        match backlog_arm_action(is_wait, armed, needs_kick, retries_left) {
            BacklogArmAction::Done => return,
            BacklogArmAction::RetryNow => {
                retries_left -= 1;
                drop(g);
            }
            BacklogArmAction::Kick => {
                w.kick();
                return;
            }
        }
    }
}

/// A kick's preallocated output fence (stock builds a submission's outputs before it
/// publishes, g17/fence.rs:1916-1960 `Outputs::new`), taken from its queue and given back unless
/// used, so a kick that ends with one engine's fence allocates nothing.
struct OutFenceLease<'a> {
    queue: &'a Queue,
    fence: Option<shim::OutFence>,
}

impl<'a> OutFenceLease<'a> {
    fn empty(queue: &'a Queue) -> Self {
        Self { queue, fence: None }
    }

    fn take(queue: &'a Queue) -> Self {
        let p = queue
            .out_fence
            .swap(core::ptr::null_mut(), Ordering::AcqRel);
        // SAFETY: `out_fence` holds only `OutFence::into_raw` pointers, owned by the slot.
        let fence = unsafe { shim::OutFence::from_raw(p) }.or_else(shim::OutFence::new);
        Self { queue, fence }
    }
}

impl Drop for OutFenceLease<'_> {
    fn drop(&mut self) {
        if let Some(fence) = self.fence.take() {
            let p = fence.into_raw();
            if self
                .queue
                .out_fence
                .compare_exchange(
                    core::ptr::null_mut(),
                    p,
                    Ordering::AcqRel,
                    Ordering::Acquire,
                )
                .is_err()
            {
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

/// QUEUE_CREATE's `render_scs_layout`: the per-core scratch pages of the largest ray-query layouts
/// of the queue's vertex and fragment stages, which its renders' scratch must fit (stock
/// `reserve_render_scs`, g17/queue/mod.rs:736-743, g16/queue.rs:378-394). Zero layouts reserve
/// nothing anywhere; another layout is refused with EOPNOTSUPP where renders run no ray queries,
/// with EINVAL when malformed, and with E2BIG when no render pool of `cores` enabled cores in
/// `clusters` holds it, or the G17P pool window cannot (`g17p_pool_fits`).
pub(crate) fn render_scs_pages(
    spec: &ChipSpec,
    cores: u32,
    clusters: u32,
    layouts: [u64; 2],
) -> Result<[u16; 2]> {
    if layouts == [0; 2] {
        return Ok([0; 2]);
    }
    if !ring::render_ray(spec) {
        return Err(EOPNOTSUPP);
    }
    let pages = [
        crate::rt::Gen1Scratch::new(layouts[0])?.pages(),
        crate::rt::Gen1Scratch::new(layouts[1])?.pages(),
    ];
    /* Classic: both stages of one render at a time fit an SCS-capable pool (stock
     * `reserve_render_scs`, g16/queue.rs:375-394). */
    if spec.is_classic() {
        crate::rt::classic::required_seeds(cores, &pages)?;
        return Ok(pages);
    }
    let pairs = u8::try_from(spec.render_pairs()).map_err(|_| EINVAL)?;
    let blocks = crate::rt::g17p_render_blocks(cores, clusters, pages, pairs)?;
    g17p_pool_fits(blocks)?;
    Ok(pages)
}

impl Queue {
    #[inline]
    fn sksm_target_layout(&self, cmd: &DecodedCmd) -> SksmTargetLayout {
        SksmTargetLayout::new_for(&cmd.render, self.num_clusters, !self.spec.is_sksm_v26b123())
    }

    #[inline]
    fn register_mailbox(&self, qid: u32, kick_gva: u64, dm: u64, prio: u8, error: &str) {
        self.fw.published_or_lost(
            self.fw
                .sksm_register_ksm_queue_mailbox(qid, kick_gva, dm, prio),
            error,
        );
    }

    /// TA owns the PB. M5 puts its PB slot in the fragment QID field too.
    #[inline(always)]
    fn encode_render_configs(
        &self,
        sr: &SksmRenderGraph,
        cfg: &mut [u8],
        install: bool,
        seeds: [u64; 2],
    ) {
        let fragment = if sr.is_m5 && !self.spec.is_j813_forms() {
            sr.pb_slot
        } else {
            sr.fs_qid
        };
        let encode = |dst: &mut [u8], dm, kick, ring, qid, seed| {
            let ta = dm == 0;
            cmd::encode_sksm_queue_config(
                dst,
                kick,
                ring,
                qid,
                install,
                self.policy.prio,
                dm,
                self.policy.policy,
                self.vm.asid(),
                sr.fl_ctrl.gpu_va,
                sr.fl_gen,
                sr.fl_slot,
                sr.ctx.scheduler_va(),
                sr.ctx.qos_id(),
                true,
                sr.owner_pid,
                if ta { sr.pb_graph.gpu_va } else { 0 },
                if ta { sr.pb_token } else { u64::MAX },
                if ta { sr.pb_slot } else { u32::MAX },
                if ta { fragment } else { u32::MAX },
                Some(seed),
                true,
            );
        };
        encode(
            &mut cfg[..0xc0],
            0,
            sr.ta_kick_gva,
            sr.ta_kick_ring.gpu_va,
            sr.ta_qid,
            seeds[0],
        );
        encode(
            &mut cfg[0x100..],
            1,
            sr.fs_kick_gva,
            sr.fs_kick_ring.gpu_va,
            sr.fs_qid,
            seeds[1],
        );
    }

    #[allow(clippy::too_many_arguments)]
    pub(crate) fn new(
        ddev: &AuroraDrmDevice<kernel::drm::Registered>,
        owner_file: *mut bindings::drm_file,
        quota: Arc<FileQuota>,
        qid_claim: QuotaClaim,
        spec: &'static ChipSpec,
        num_clusters: u32,
        num_cores: u32,
        compute_policy: Option<M5Policy>,
        fw: Arc<Firmware>,
        vm: Arc<Vm>,
        id: u32,
        usc_exec_base: u64,
        compute_timeout_ms: u32,
        render_scs: [u16; 2],
        priority: u32,
        usage: &Arc<EngineTime>,
        mem: &Arc<gem::FileMem>,
        req_ring_bytes: u32,
    ) -> Result<Arc<Self>> {
        let policy = SksmPolicy::of(priority, spec.is_m5_family())?;
        let owner_pid =
            u32::try_from(kernel::current!().group_leader().pid()).map_err(|_| EOVERFLOW)?;
        /* Stock creates a queue's context, its scheduler page and work storage, with the queue
         * (g17/runtime.rs:1701-1715, g17/context.rs:402-470). */
        let sksm_ctx = if spec.is_classic() {
            None
        } else {
            Some(SksmContext::new(ddev, &fw)?)
        };
        let ring_bytes = if req_ring_bytes == 0 {
            DEFAULT_RING_BYTES
        } else {
            req_ring_bytes
        };
        if !(MIN_RING_BYTES..=MAX_RING_BYTES).contains(&ring_bytes) || !ring_bytes.is_power_of_two()
        {
            return Err(EINVAL);
        }
        /* Binds the VM's ASID if it has none; detached again unless the queue is created. */
        let (witnessed, names) = fw.asid_pick_state();
        let attach = QueueAttach::new(vm.clone(), witnessed, names)?;

        /* The ring holds only packets. */
        let total_ring_bo_size = ring_bytes as usize;
        let mut pkt_buf = KVec::with_capacity(ring::MAX_PKT_BYTES as usize, GFP_KERNEL)?;
        pkt_buf.resize(ring::MAX_PKT_BYTES as usize, 0, GFP_KERNEL)?;
        /* Pre-size scratch, sibling list, backlog FIFOs, and G17P replay retention buffers at
         * queue creation so neither `publish_backlog()` nor paths holding `Queue::inner` enter
         * `GFP_KERNEL` direct reclaim. */
        let cmds_scratch = KVec::with_capacity(KICK_BATCH, GFP_KERNEL)?;
        let sksm_siblings = KVec::with_capacity(COMPUTE_CHANNELS_MAX, GFP_KERNEL)?;
        let backlog = [Fifo::with_capacity(FIFO_KEEP)?, Fifo::with_capacity(FIFO_KEEP)?];
        let mut retained = [KVVec::new(), KVVec::new()];
        let mut replay_members = KVec::new();
        if !spec.is_classic() && !spec.is_m5_family() {
            for (store, &n) in retained.iter_mut().zip(RETAINED.iter()) {
                store.resize(n, None, GFP_KERNEL)?;
            }
            replay_members.reserve(fence::STAMP_RING_SIZE, GFP_KERNEL)?;
        }
        let ring_bo = gem::create_internal_bo(ddev, total_ring_bo_size, false)?;
        let ring_mmap_offset = ring_bo.create_mmap_offset()?;
        let ring_vmap = ring_bo.owned_vmap::<0>()?;

        let progress_bo = gem::create_internal_bo(ddev, PAGE_SIZE, true)?;
        let progress_mmap_offset = progress_bo.create_mmap_offset()?;
        let progress_vmap = progress_bo.owned_vmap::<PAGE_SIZE>()?;

        let ring_ptr = ring_vmap.addr.cast::<u8>();
        let prog_ptr = progress_vmap.addr.cast::<uapi::drm_aurora_queue_progress>();
        // SAFETY: both vmaps are valid pinned mappings of their respective sizes.
        unsafe {
            core::ptr::write_bytes(ring_ptr, 0, total_ring_bo_size);
            core::ptr::write_bytes(prog_ptr.cast::<u8>(), 0, PAGE_SIZE);
        }

        /* One 64-entry window on M5 Pro, two 32-entry windows on M5 Max. */
        let render_live = if spec.is_m5_family() {
            let mut live = KVVec::new();
            live.resize(
                spec.render_pairs() * render_depth(true, spec.render_pairs()),
                None,
                GFP_KERNEL,
            )?;
            Some(live)
        } else {
            None
        };
        // SAFETY: `prog_ptr` is pinned by `progress_vmap` for the lifetime of `Queue`, and
        // `progress_timeline.detach()` runs in `PinnedDrop::drop` before `progress_vmap` drops.
        let progress_timeline =
            unsafe { shim::ProgressTimeline::new(&raw mut (*prog_ptr).completed_timeline) }
                .ok_or(ENOMEM)?;
        let render_log = RenderLog::new()?;
        let comp_log = ComputeLog::new()?;
        let qid = fw.alloc_qid()?;
        let (event_id, mut classic_comp, user_stamp_cpu, stamp_base) = if spec.is_classic() {
            let pipe = match fw.checkout_classic_comp_pipe(qid) {
                Ok(p) => p,
                Err(e) => {
                    fw.free_qid(qid);
                    return Err(e);
                }
            };
            let ev = pipe.event_id;
            let cpu = (pipe.fw_scratch.cpu as usize) + CL_USER_STAMP_OFF;
            let base = pipe.stamp_base;
            (ev, Some(pipe), cpu, base)
        } else {
            /* SKSM firmware state lives in the queue's graphs, checked out at its first kick. */
            (qid, None, 0, 0)
        };

        let vm_status_ptr = vm.status_page_ptr();
        let stamp_slot = match Arc::pin_init(
            StampSlot::new_with_base(qid, stamp_base, vm_status_ptr),
            GFP_KERNEL,
        ) {
            Ok(s) => s,
            Err(e) => {
                if let Some(pipe) = classic_comp.take() {
                    fw.return_classic_comp_pipe(pipe);
                }
                fw.free_qid(qid);
                return Err(e);
            }
        };
        let render_stamp_slot = match Arc::pin_init(StampSlot::new(qid, vm_status_ptr), GFP_KERNEL)
        {
            Ok(s) => s,
            Err(e) => {
                if let Some(pipe) = classic_comp.take() {
                    fw.return_classic_comp_pipe(pipe);
                }
                fw.free_qid(qid);
                return Err(e);
            }
        };

        /* The SKSM watchdog's allowance for every command of the queue (stock gives a queue's
         * render and compute jobs the allowance it asked for, g17/job.rs:1284-1290). */
        let allowance = crate::fw::sksm_allowance_ms(compute_timeout_ms);
        stamp_slot.set_allowance(allowance);
        render_stamp_slot.set_allowance(allowance);

        /* Firmware writes commands' ticks (`FwTimes`); they count as the file's busy time. A
         * Classic render's go to its VM's render slot (`Vm::lock_classic_render`). */
        stamp_slot.set_usage(usage.clone());
        render_stamp_slot.set_usage(usage.clone());

        let failed = match stamp_slot.ended_fence(EIO) {
            Ok(f) => f,
            Err(e) => {
                if let Some(pipe) = classic_comp.take() {
                    fw.return_classic_comp_pipe(pipe);
                }
                fw.free_qid(qid);
                return Err(e);
            }
        };
        let fw_for_err = fw.clone();
        let q = match Arc::pin_init(
            pin_init!(Self {
                id,
                qid,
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
                num_clusters: num_clusters.max(1),
                num_cores: num_cores.max(1),
                compute_policy: if spec.is_m5_family() { compute_policy } else { None },
                fw,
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
                failed,
                pending_kick <- new_mutex!(None),
                out_fence: core::sync::atomic::AtomicPtr::new(core::ptr::null_mut()),
                inner <- new_mutex!(QueueInner {
                    cons_bytes: 0,
                    /* Set once the queue exists: a failed init returns the pipe below. */
                    classic_comp: None,
                    sksm_compute: None,
                    sksm_siblings,
                    comp_order: [0; COMPUTE_CHANNELS_MAX],
                    comp_visibility: [ComputeVisibility::default(); COMPUTE_CHANNELS_MAX],
                    comp_seq: 0,
                    sksm_render: None,
                    render_sibling: None,
                    sibling_backoff_until: 0,
                    render_sibling_claimed: false,
                    render_order: [0; RENDER_PAIRS_MAX],
                    render_seq: 0,
                    ring_renders: 0,
                    renders_published: 0,
                    render_log,
                    ring_computes: 0,
                    computes_published: 0,
                    comp_log,
                    qid_claim: Some(qid_claim),
                    sksm_render_claim: None,
                    last_was_compute: true,
                    wait_burst: WaitBurst::default(),
                    last_comp_kick: [None; COMPUTE_CHANNELS_MAX],
                    last_fs_kick: [None; RENDER_PAIRS_MAX],
                    render_live,
                    render_live_seq: 0,
                    pending_render_ts: false,
                    pending_comp_ts: false,
                    foreign_ts_writers: ForeignTsWriters::new(),
                    kept_seq: 0,
                    last_sksm_reset_gen: 0,
                    classic_room_since: None,
                    replay_seen: [0; 2],
                    destroyed: false,
                    closed: Closed::Open,
                    cmds_scratch,
                    pkt_buf,
                    retained,
                    replay_members,
                    mesh_ticket: [None, None],
                    backlog,
                    lane_seq: [1; LANES],
                    lane_done: [0; LANES],
                    worker: None,
                    want_tvb_promote: false,
                    ring_vmap_ptr: ring_ptr,
                    progress_vmap_ptr: prog_ptr,
                }),
            }),
            GFP_KERNEL,
        ) {
            Ok(q) => q,
            Err(e) => {
                /* Firmware knows a Classic pipe: it goes back to the pool, never freed. */
                if let Some(pipe) = classic_comp.take() {
                    fw_for_err.return_classic_comp_pipe(pipe);
                }
                fw_for_err.free_qid(qid);
                return Err(e);
            }
        };
        /* The queue detaches itself when dropped. */
        attach.keep();
        q.inner.lock().classic_comp = classic_comp;
        if !q.spec.is_classic() {
            q.fw.note_sksm_queue(true);
            /* Every open queue may need a render graph for its first pair: other queues' idle
             * second pairs go back while there are too few. */
            if q.spec.render_pairs() > 1 {
                q.reclaim_render_siblings();
            }
        }
        crate::shim::vma_allow(q.ring_bo.as_raw(), owner_file)?;
        crate::shim::vma_allow(q.progress_bo.as_raw(), owner_file)?;
        /* The pipe's commands get the queue's own timeout, as stock gives a queue's compute
         * the allowance it asked for (g17/timeout.rs `allowance_ms`). */
        let watch = crate::fw::ProgressWatch {
            timeout_ms: q.wait_timeout_ms(),
            tiling_stamp_cpu: 0,
            unit: event_id,
            sksm: None,
        };
        q.fw.register_slot(
            event_id,
            q.stamp_slot.clone(),
            user_stamp_cpu,
            q.vm.asid(),
            u32::MAX,
            Some(watch),
        );
        let worker = shim::Backlog::new_with_util_min(
            backlog_work,
            Arc::as_ptr(&q).cast_mut().cast(),
            q.fw.backlog_util_min(),
        )
        .ok_or(ENOMEM)?;
        /* G17P: work a restart kept is held for the worker's decision (`settle_restart`). */
        if !q.spec.is_classic() && !q.spec.is_m5_family() {
            q.stamp_slot.set_replay_worker(worker.as_raw());
            q.render_stamp_slot.set_replay_worker(worker.as_raw());
        }
        q.inner.lock().worker = Some(worker);
        Ok(q)
    }

    fn resolve_timestamps(
        &self,
        cmd: &ring::DecodedCmd,
        is_compute: bool,
    ) -> Result<Option<KBox<TsDropNode>>> {
        if !cmd.has_timestamps {
            return Ok(None);
        }
        let ts = &cmd.timestamps;
        let vas: [u64; 4] = if is_compute {
            [ts.compute_start_va, ts.compute_end_va, 0, 0]
        } else {
            [
                ts.ta_start_va,
                ts.ta_end_va,
                ts.frag_start_va,
                ts.frag_end_va,
            ]
        };
        let mut out: KVec<TimestampWrite> = KVec::new();
        for (which, &va) in vas.iter().enumerate() {
            if va == 0 {
                continue;
            }
            /* A cell no mapping backs would silently never be written. */
            let (bo, off) = self.vm.lookup_bo_at_va(va).ok_or(EINVAL)?;
            out.push(TimestampWrite::new(bo, off, which)?, GFP_KERNEL)?;
        }
        if out.is_empty() {
            Ok(None)
        } else {
            Ok(Some(TsDropNode::new(out)?))
        }
    }

    #[inline]
    fn wait_timeout_ms(&self) -> u32 {
        let base = crate::module_parameters::hang_timeout_ms
            .value()
            .clamp(500, 60_000);
        if self.compute_timeout_ms != 0 {
            self.compute_timeout_ms.clamp(500, 60_000)
        } else {
            base
        }
    }

    /// The pool an M5 render needs: its plan's ideal, or without a plan the ideal of a render
    /// running no programs, as stock plans every M5 render and builds its pool to the plan's
    /// ideal (`prepare_command`, g17/runtime/backend.rs:654-661; `Sizes::geometry`,
    /// g17/fw/m5/pool_budget.rs:146-152).
    /// Refuse a packet whose plan no pool can back, before anything of its KICK is committed: an
    /// M5 render plan whose pool the render-pool arena could never hold. A compute plan's pool is
    /// admitted where it is placed and charged, up to the board's inventory, as in stock
    /// (`VaArena`, `GrownPool`).
    /// A G17P dispatch's ray-traversal scratch must fit a compute pool's page list (E2BIG, stock
    /// `required_blocks`, g17/fw/compute_pool.rs:37-50, checked at its submission), and that
    /// pool the G17P pool window (`g17p_pool_fits`).
    fn plan_fits(&self, cmd: &DecodedCmd) -> Result {
        if cmd.has_resources
            && cmd.pkt_type != uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE as u16
        {
            m5_render_pool_fits(&self.m5_render_need(cmd)?)?;
        }
        /* Classic firmware takes a render's attachments: mapped for it, as stock checks them. */
        if self.spec.is_classic() {
            let att = &cmd.attachments;
            self.vm
                .check_attachments(att.ranges.get(..att.count).ok_or(EINVAL)?)?;
        }
        let need = self.compute_pool_need(cmd)?;
        if !cmd.has_resources && need != 0 {
            g17p_pool_fits(need)?;
        }
        /* Classic: the scratch fits an SCS-capable pool (E2BIG, stock `check_compute_ray`,
         * g16/command.rs:1386-1402, checked at its submission). */
        if self.spec.is_classic()
            && cmd.pkt_type == uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE as u16
        {
            crate::rt::classic::Seeds::compute(self.num_cores, cmd.compute_ray.gen1.pages())?;
        }
        /* A render's stage scratch must fit what its queue reserved: its render pool was sized
         * for that (EINVAL beyond it, stock g17/queue/mod.rs:292-299). */
        if cmd.render_ray.iter().any(|s| s.scratch.enabled()) {
            let pages = cmd.render_ray.map(|s| s.scratch.pages());
            if self.spec.is_classic() {
                crate::rt::classic::Seeds::render(self.num_cores, pages, self.render_scs)?;
            } else if self.g17p_render_blocks(pages)? > self.g17p_render_blocks(self.render_scs)? {
                return Err(EINVAL);
            }
        }
        Ok(())
    }

    /// Blocks of the G17P render pool of this queue's renders with `pages` of stage scratch per
    /// core (stock `render_scs_blocks`, g17/runtime/backend.rs:685-692).
    fn g17p_render_blocks(&self, pages: [u16; 2]) -> Result<usize> {
        let pairs = u8::try_from(self.spec.render_pairs()).map_err(|_| EINVAL)?;
        crate::rt::g17p_render_blocks(self.num_cores, self.num_clusters, pages, pairs)
    }

    /// The blocks of the render pool this queue's G17P renders run on, beyond a render graph's
    /// default pool: its reservation's (`render_scs`), else zero.
    fn g17p_render_need(&self) -> Result<usize> {
        if self.spec.is_classic() || self.spec.is_m5_family() || self.render_scs == [0; 2] {
            return Ok(0);
        }
        self.g17p_render_blocks(self.render_scs)
    }

    /// The blocks of the compute pool `cmd` runs on beyond its graph's default pool: an M5
    /// compute plan's, a G17P dispatch's with ray-traversal scratch (stock
    /// `Backend::compute_capacity`, g17/runtime.rs:3676-3688), else zero.
    fn compute_pool_need(&self, cmd: &DecodedCmd) -> Result<usize> {
        if cmd.pkt_type != uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE as u16 {
            return Ok(0);
        }
        if cmd.has_resources {
            return Ok(cmd.compute_plan.geometry.blocks);
        }
        let scratch = cmd.compute_ray.gen1;
        if self.spec.is_classic() || (!scratch.enabled() && !self.spec.is_sksm_v26b123()) {
            return Ok(0);
        }
        crate::rt::g17p_compute_blocks(self.num_cores, scratch.pages())
    }

    fn m5_render_need(&self, cmd: &DecodedCmd) -> Result<PoolGeometry> {
        let plan = if cmd.has_resources {
            cmd.render_plan
        } else {
            self.compute_policy
                .as_ref()
                .ok_or(EINVAL)?
                .plan_render(core::iter::empty(), self.policy.prio)?
        };
        if plan.minimum_bytes == 0 || plan.minimum_bytes > plan.ideal_bytes {
            return Err(EINVAL);
        }
        let board = crate::chip::m5_board();
        let blocks =
            usize::try_from(plan.ideal_bytes / board.block_bytes() as u64).map_err(|_| EINVAL)?;
        PoolGeometry::g17s(board, blocks)
    }

    /// Wait for what firmware frees as it consumes, `take` it: an item slot a command reuses,
    /// room on a submit ring. As stock's publication waits for room on its item ring and its
    /// work ring: EAGAIN, an event pass queued, and a wait for the next one (`item_capacity`,
    /// g17/queue/compute.rs:3261-3270; g17/runtime.rs:5020-5063), where its event worker polls
    /// the ring's consumption for waiters. A KICK (`from_kick`) never waits: the command, and the
    /// rest of the KICK, go to the backlog worker, behind the next event pass. The worker requeues
    /// the command behind it with the queue's lock released, until `take` succeeds or the bound
    /// `limit_ns` since `since` runs out: `timed_out` then, retried as before. Returns what is to
    /// be stored back in `since`.
    fn await_fw<T>(
        &self,
        mut take: impl FnMut() -> Result<Option<T>>,
        since: Option<u64>,
        from_kick: bool,
        limit_ns: u64,
        timed_out: impl FnOnce() -> Error,
        db: &mut KickDoorbells<'_>,
    ) -> (Result<Awaited<T>>, Option<u64>) {
        loop {
            /* Sampled before the check: a pass after it wakes the wait below. */
            let seen = self.fw.progress_observe();
            match take() {
                Ok(Some(t)) => return (Ok(Awaited::Ready(t)), None),
                Ok(None) => {}
                Err(e) => return (Err(e), since),
            }
            if !self.fw.is_healthy() {
                return (Err(EIO), since);
            }
            let now = shim::timer_ns();
            let start = since.unwrap_or(now);
            let waited = now.saturating_sub(start);
            if consume_wait(false, from_kick, waited, limit_ns) == ConsumeWait::TimedOut {
                /* The next try counts from here. */
                return (Err(timed_out()), Some(now));
            }
            /* No doorbell held back while waiting for firmware: it may be what firmware needs
             * to free what `take` waits for. */
            db.flush();
            match self
                .fw
                .progress_wait(seen, install_slice_ns(waited, limit_ns))
            {
                /* A pass ran since the check: check again now. */
                Ok(None) => continue,
                Ok(Some(f)) => {
                    self.fw.request_event_pass();
                    return (Ok(Awaited::Pending(Some(f))), Some(start));
                }
                Err(_) => return (Ok(Awaited::Pending(None)), Some(start)),
            }
        }
    }

    /// `await_fw` for an item slot a command reuses (`slot_consumed`, `rec_consumed`), bounded
    /// as the poll that waited for it in the KICK (`SLOT_REUSE_LIMIT_NS`); a timeout is logged
    /// (`what`) and ETIMEDOUT.
    #[allow(clippy::too_many_arguments)]
    fn await_consumed(
        &self,
        consumed: impl Fn() -> bool,
        since: Option<u64>,
        from_kick: bool,
        what: &str,
        qid: u32,
        in_flight: u32,
        db: &mut KickDoorbells<'_>,
    ) -> (Result<Awaited<()>>, Option<u64>) {
        self.await_fw(
            || Ok(consumed().then_some(())),
            since,
            from_kick,
            SLOT_REUSE_LIMIT_NS,
            || {
                self.fw.log_kick_timeout(
                    what,
                    qid,
                    self.vm.asid(),
                    in_flight,
                    (SLOT_REUSE_LIMIT_NS / 1_000_000) as u32,
                );
                ETIMEDOUT
            },
            db,
        )
    }

    /// `await_fw` for `n` records of room on submit ring `ring`, bounded as the wait in the KICK
    /// was (`RING_ROOM_LIMIT_NS`): EAGAIN then, retried.
    fn await_room(
        &self,
        ring: SubmitRing,
        n: u32,
        since: Option<u64>,
        from_kick: bool,
        db: &mut KickDoorbells<'_>,
    ) -> (Result<Awaited<RingRoom<'_>>>, Option<u64>) {
        self.await_fw(
            || self.fw.try_reserve_room(ring, n),
            since,
            from_kick,
            RING_ROOM_LIMIT_NS,
            || EAGAIN,
            db,
        )
    }

    /// M5: install compute channel `sc` (stamp slot `slot`), or configure it again after a GPU
    /// recovery or an owner change, before its next kick. The configuration is published inside
    /// the kick gate and the item producer it ends at is recorded; until firmware has consumed
    /// it the command is pending (`consume_wait`): a KICK keeps it for the backlog worker, which
    /// tries again at the next firmware event pass, or one admission slice later, with the
    /// queue's lock released, as stock returns EAGAIN and waits on its `progress` domain
    /// (g17/queue/compute.rs:3816-3872, `install_m5`, which records `m5_install`;
    /// g17/runtime.rs:5038-5063). It used to sleep on it in 1 ms steps under the queue's lock.
    /// Bounded like every wait on the queue's own work, from when it was published; a timeout
    /// keeps the recorded end, so a later try waits for that install instead of publishing a
    /// second one.
    fn install_m5_compute(
        &self,
        sc: &mut SksmComputeGraph,
        slot: &StampSlot,
        rgen: u64,
        wait_ms: u32,
        from_kick: bool,
        db: &mut KickDoorbells<'_>,
    ) -> Result<Install> {
        let prio = self.policy.prio;
        let qid = sc.qid;
        loop {
            /* An install a recovery has passed since is not waited for: the recovery dropped
             * the queue's unconsumed items, and `needs_reconfig` publishes it again. */
            if sc.m5_install_end.is_some_and(|(_, at, _)| at != rgen) {
                sc.m5_install_end = None;
            }
            if let Some((end, _, since)) = sc.m5_install_end {
                if self.fw.reset_generation() != rgen {
                    sc.m5_install_end = None;
                    return Ok(Install::Recovered);
                }
                if !self.fw.is_healthy() {
                    return Err(EIO);
                }
                /* Sampled before the check: a pass after it wakes the wait below. */
                let seen = self.fw.progress_observe();
                let now = shim::timer_ns();
                let waited = now.saturating_sub(since);
                let limit = u64::from(wait_ms) * 1_000_000;
                match consume_wait(sc.read_item_done() == end, from_kick, waited, limit) {
                    ConsumeWait::Proceed => {}
                    ConsumeWait::TimedOut => {
                        self.fw.log_kick_timeout(
                            "m5_comp_install",
                            qid,
                            self.vm.asid(),
                            slot.in_flight() as u32,
                            wait_ms,
                        );
                        /* Logged once per bound: the next try counts from here. */
                        sc.m5_install_end = Some((end, rgen, now));
                        return Err(ETIMEDOUT);
                    }
                    ConsumeWait::KeepForWorker | ConsumeWait::RetryLater => {
                        /* No doorbell held back while waiting for firmware. */
                        db.flush();
                        match self.fw.progress_wait(seen, install_slice_ns(waited, limit)) {
                            /* A pass ran since the check: check again now. */
                            Ok(None) => continue,
                            Ok(Some(f)) => {
                                /* Stock queues an event pass on each EAGAIN (`queue_events`):
                                 * the wait ends at that pass at the latest. */
                                self.fw.request_event_pass();
                                return Ok(Install::Pending(Some(f)));
                            }
                            Err(_) => return Ok(Install::Pending(None)),
                        }
                    }
                }
                sc.m5_install_end = None;
                sc.m5_installed = true;
                /* Firmware consumed the configuration binding the QID to this graph's scheduler
                 * page: the context it had, and a killed context's page the QID named before,
                 * can go. */
                drop(sc.ctx.consumed());
                self.fw.release_killed_sched_page(qid);
            }
            if !sc.is_m5 || (sc.m5_installed && !sc.needs_reconfig) {
                return Ok(Install::Ready);
            }
            /* Room and the kick gate may wait for firmware, and the install rings a doorbell of
             * its own: a held-back one rings first. */
            db.flush();
            let mut room = self
                .fw
                .reserve_room(SubmitRing::Sksm(usize::from(prio) * 3 + 2), 1)?;
            let _gate = self.fw.enter_kick_gate()?;
            if self.fw.reset_generation() != rgen {
                return Ok(Install::Recovered);
            }
            let reconfig = sc.m5_installed;
            let cfg_va = sc.records.gpu_va;
            // SAFETY: `records.cpu` covers `0xc0` bytes.
            unsafe {
                let cfg = core::slice::from_raw_parts_mut(sc.records.cpu, 0xc0);
                cmd::encode_sksm_queue_config(
                    cfg,
                    sc.kick_gva,
                    sc.kick_ring.gpu_va,
                    qid,
                    !reconfig,
                    prio,
                    2, /* Compute */
                    self.policy.policy,
                    self.vm.asid(),
                    0,
                    u64::MAX,
                    u32::MAX,
                    sc.ctx.scheduler_va(),
                    sc.ctx.qos_id(),
                    true,
                    sc.owner_pid,
                    0,
                    u64::MAX,
                    u32::MAX,
                    u32::MAX,
                    None,
                    true,
                );
            }
            sc.append_item(cfg_va);
            sc.publish_item_prod();
            self.fw.submit_sksm_work_slot(
                &mut room,
                sc.graph.gpu_va,
                qid,
                sc.item_prod as u16,
                !reconfig,
            );
            if !crate::chip::m5_board().j813_forms {
                let _ = self
                    .fw
                    .sksm_submit_m5_compute(qid, sc.kick_gva, prio, !reconfig, false);
            }
            self.fw.published_or_lost(
                self.fw.ring_sksm_mailbox_doorbell(2, prio),
                "M5 compute install doorbell refused",
            );
            sc.needs_reconfig = false;
            sc.m5_install_end = Some((sc.item_prod, rgen, shim::timer_ns()));
        }
    }

    /// M5: install this queue's render pair, or configure it again, as `install_m5_compute` does
    /// for compute: published inside the kick gate, its end recorded, and pending until firmware
    /// consumed it, a KICK keeping the command for the backlog worker, which tries again at the
    /// next event pass.
    fn install_m5_render(
        &self,
        sr: &mut SksmRenderGraph,
        slot: &StampSlot,
        rgen: u64,
        wait_ms: u32,
        from_kick: bool,
        db: &mut KickDoorbells<'_>,
    ) -> Result<Install> {
        let prio = self.policy.prio;
        loop {
            /* As in `install_m5_compute`: not an install from before a recovery. */
            if sr.m5_install_end.is_some_and(|(_, at, _)| at != rgen) {
                sr.m5_install_end = None;
            }
            if let Some((end, _, since)) = sr.m5_install_end {
                if self.fw.reset_generation() != rgen {
                    sr.m5_install_end = None;
                    return Ok(Install::Recovered);
                }
                if !self.fw.is_healthy() {
                    return Err(EIO);
                }
                /* Sampled before the check: a pass after it wakes the wait below. */
                let seen = self.fw.progress_observe();
                let now = shim::timer_ns();
                let waited = now.saturating_sub(since);
                let limit = u64::from(wait_ms) * 1_000_000;
                match consume_wait(sr.read_pair_done() == end, from_kick, waited, limit) {
                    ConsumeWait::Proceed => {}
                    ConsumeWait::TimedOut => {
                        self.fw.log_kick_timeout(
                            "m5_rend_install",
                            sr.fs_qid,
                            self.vm.asid(),
                            slot.in_flight() as u32,
                            wait_ms,
                        );
                        sr.m5_install_end = Some((end, rgen, now));
                        return Err(ETIMEDOUT);
                    }
                    ConsumeWait::KeepForWorker | ConsumeWait::RetryLater => {
                        /* No doorbell held back while waiting for firmware. */
                        db.flush();
                        match self.fw.progress_wait(seen, install_slice_ns(waited, limit)) {
                            /* A pass ran since the check: check again now. */
                            Ok(None) => continue,
                            Ok(Some(f)) => {
                                /* Stock queues an event pass on each EAGAIN (`queue_events`):
                                 * the wait ends at that pass at the latest. */
                                self.fw.request_event_pass();
                                return Ok(Install::Pending(Some(f)));
                            }
                            Err(_) => return Ok(Install::Pending(None)),
                        }
                    }
                }
                sr.m5_install_end = None;
                sr.m5_installed = true;
                /* As for compute: firmware consumed the configurations naming this page. */
                drop(sr.ctx.consumed());
                self.fw.release_killed_sched_page(sr.ta_qid);
                self.fw.release_killed_sched_page(sr.fs_qid);
            }
            if !sr.is_m5
                || crate::chip::m5_board().j813_forms
                || (sr.m5_installed && !sr.needs_reconfig)
            {
                return Ok(Install::Ready);
            }
            /* Room and the kick gate may wait for firmware, and the install rings a doorbell of
             * its own: a held-back one rings first. */
            db.flush();
            let mut room = self
                .fw
                .reserve_room(SubmitRing::Sksm(usize::from(prio) * 3 + 2), 2)?;
            let _gate = self.fw.enter_kick_gate()?;
            if self.fw.reset_generation() != rgen {
                return Ok(Install::Recovered);
            }
            let reconfig = sr.m5_installed;
            let ta_cfg_va = sr.records.gpu_va;
            let fs_cfg_va = sr.records.gpu_va + 0x100;
            let seed_ts = self.fw.qid_last_ts(sr.ta_qid);
            let init_seed = seed_ts | ((seed_ts & 0xff) << 40);
            /* The G17D's tiling queues are seeded with payload 0 (stock g17/queue/render.rs:
             * 1256-1270); their fragment checks read the paired fragment queue's. */
            let ta_seed = if crate::chip::m5_board().g17d_forms {
                seed_ts
            } else {
                init_seed
            };
            // SAFETY: the two configuration records occupy the first 0x1c0 bytes.
            let cfg = unsafe { core::slice::from_raw_parts_mut(sr.records.cpu, 0x1c0) };
            self.encode_render_configs(sr, cfg, !reconfig, [ta_seed, init_seed]);
            sr.append_ta_item(ta_cfg_va);
            sr.append_fs_item(fs_cfg_va);
            sr.publish_item_prods(RenderProducers::Both);
            let ring = 1u8 << prio;
            self.fw.submit_sksm_work_pair_m5(
                &mut room,
                sr.fs_qva,
                sr.fs_qid,
                sr.fs_item_prod as u16,
                sr.ta_qva,
                sr.ta_qid,
                sr.ta_item_prod as u16,
                sr.started & ring == 0,
            );
            sr.started |= ring;
            self.fw.published_or_lost(
                self.fw.ring_sksm_mailbox_doorbell(2, prio),
                "M5 render install doorbell refused",
            );
            sr.needs_reconfig = false;
            sr.m5_install_end = Some(((sr.ta_item_prod, sr.fs_item_prod), rgen, shim::timer_ns()));
        }
    }

    /// Keep the validated outputs and their aggregate fence across a partial KICK retry.
    pub(crate) fn kick(
        &self,
        ddev: &AuroraDrmDevice<kernel::drm::Registered>,
        file: &kernel::drm::File<AuroraFile>,
        args: &uapi::drm_aurora_kick,
    ) -> Result {
        let mut pending = self.pending_kick.lock();
        let (mut outputs, mut out) = match pending.take() {
            Some(saved) if saved.matches(args) => (
                saved.outputs,
                OutFenceLease {
                    queue: self,
                    fence: saved.fence,
                },
            ),
            old => {
                if let Some(saved) = old {
                    self.abandon_kick(saved);
                }
                (
                    KickOutputs::default(),
                    OutFenceLease {
                        queue: self,
                        fence: None,
                    },
                )
            }
        };
        let res = AuroraFile::with_kick_syncs(args, |inputs, signals| {
            self.kick_syncs(
                ddev,
                file,
                args.prod_bytes,
                args.flags,
                inputs,
                signals,
                &mut outputs,
                &mut out,
            )
        });
        let Err(e) = res else { return res };
        if !outputs.published {
            return Err(e);
        }
        if retry_kick(e) {
            *pending = Some(PendingKick {
                caller: ARef::from(&**kernel::current!()),
                request: *args,
                outputs,
                fence: out.fence.take(),
            });
            return Err(e);
        }
        /* A resumed KICK can fail before it reaches kick_failed(), e.g. reading its sync array. */
        self.kick_failed(e, true, &mut outputs, &mut out)
    }

    fn abandon_kick(&self, mut saved: PendingKick) {
        let mut out = OutFenceLease {
            queue: self,
            fence: saved.fence,
        };
        let _ = self.kick_failed(ECANCELED, true, &mut saved.outputs, &mut out);
    }

    #[allow(clippy::too_many_arguments)]
    fn kick_syncs<'a>(
        &'a self,
        ddev: &AuroraDrmDevice<kernel::drm::Registered>,
        file: &kernel::drm::File<AuroraFile>,
        prod_bytes: u32,
        kick_flags: u64,
        in_syncs: &[uapi::drm_aurora_sync],
        out_syncs: &[uapi::drm_aurora_sync],
        outputs: &mut KickOutputs,
        out: &mut OutFenceLease<'a>,
    ) -> Result {
        if in_syncs.len() > MAX_IN_SYNCS || out_syncs.len() > MAX_OUT_SYNCS {
            return Err(EINVAL);
        }
        self.stamp_slot.drain_retired_timestamps();
        self.render_stamp_slot.drain_retired_timestamps();
        if self.spec.is_classic() {
            self.vm.drain_classic_render_timestamps();
        }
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
            for slot in sib_slots.into_iter().flatten() {
                slot.drain_retired_timestamps();
            }
        }
        let resumed = outputs.published;

        /* Phase 1: Look up and validate all input & output syncobjs upfront
         * (stack-backed fast path for <= 4 syncs avoids kmalloc/kfree per kick) */
        let mut stack_wait: [Option<Fence>; 4] = [const { None }; 4];
        let mut stack_wait_len = 0usize;
        let mut heap_wait: KVec<Fence> = KVec::new();
        if in_syncs.len() > stack_wait.len() {
            heap_wait.reserve(in_syncs.len() - stack_wait.len(), GFP_KERNEL)?;
        }
        for s in in_syncs {
            let obj = SyncObj::lookup_handle(file, s.handle)?;
            let fence_opt = match s.sync_type {
                uapi::drm_aurora_sync_type_DRM_AURORA_SYNC_SYNCOBJ => {
                    if s.timeline_value != 0 {
                        return Err(EINVAL);
                    }
                    obj.fence_get()
                }
                uapi::drm_aurora_sync_type_DRM_AURORA_SYNC_TIMELINE_SYNCOBJ => {
                    if s.timeline_value != 0 {
                        if let Some(f) = obj.fence_get() {
                            f.chain_find_seqno(s.timeline_value)?
                        } else {
                            None
                        }
                    } else {
                        None
                    }
                }
                _ => return Err(EINVAL),
            };
            if let Some(f) = fence_opt {
                if stack_wait_len < stack_wait.len() {
                    stack_wait[stack_wait_len] = Some(f);
                    stack_wait_len += 1;
                } else {
                    heap_wait.push(f, GFP_KERNEL)?;
                }
            }
        }

        if !resumed {
            *outputs = Self::prepare_outputs(file, out_syncs)?;
            *out = OutFenceLease::take(self);
        }
        let stopped = if out.fence.is_none() {
            Some(ENOMEM)
        } else if !self.fw.is_healthy() {
            Some(self.fw.stopped_error())
        } else if self.vm.is_faulted() {
            Some(EIO)
        } else {
            None
        };
        if let Some(e) = stopped {
            return self.kick_failed(e, resumed, outputs, out);
        }

        /* In-fences cost the ioctl nothing: one that has signalled cleanly, or that firmware
         * waits for (`FwWaits`: on the M5 boards that take them, another queue's kick of this
         * VM), lets the kick publish now; one whose kick another queue keeps unpublished keeps
         * this one in the backlog until that kick is published, then firmware waits for it
         * (`publication_waits`); any other keeps it until it has signalled (`Deferred`). */
        let mut fw_waits = FwWaits::new();
        let mut waits: KVec<Fence> = KVec::new();
        let mut inputs: KVec<Fence> = KVec::new();
        let firmware_cross_waits = self.spec.firmware_cross_waits();
        let no_query_access =
            (kick_flags & u64::from(uapi::drm_aurora_kick_flags_DRM_AURORA_KICK_NO_QUERY_ACCESS))
                != 0;
        /* No in-fence (`heap_wait` fills only behind a full `stack_wait`): nothing to sort. */
        let in_fences = if stack_wait_len == 0 {
            &[][..]
        } else {
            &stack_wait[..stack_wait_len]
        };
        for f in core::iter::Iterator::chain(in_fences.iter().flatten(), heap_wait.iter()) {
            let signaled = shim::fence_is_signaled(f.raw());
            if signaled && shim::fence_error(f.raw()) == 0 {
                continue;
            }
            if !signaled
                && firmware_cross_waits
                && fw_waits.adopt(f, self.vm.id, no_query_access)
            {
                continue;
            }
            let sorted = if !signaled && firmware_cross_waits {
                publication_waits(f, self.vm.id, no_query_access, &mut waits)
            } else {
                Ok(false)
            };
            let pushed = sorted.and_then(|published| {
                let to = if published { &mut inputs } else { &mut waits };
                Ok(to.push(f.clone(), GFP_KERNEL)?)
            });
            if let Err(e) = pushed {
                return self.kick_failed(e, resumed, outputs, out);
            }
        }
        /* Pre-allocate/map all required VM pools, graphs, render targets, mesh buffers,
         * timestamp vmaps, and backlog FIFO room OUTSIDE `self.inner` (under `self.pending_kick`
         * + client memcg) BEFORE `kick_core()` acquires `self.inner`, pushes to `g.backlog`, or
         * attaches any unresolved `aurora_out` fence. Any failure is returned directly out of
         * KICK. */
        let mut prepared_ts = match self
            .mem
            .charging(|| self.prepare_kick_unlocked(ddev, prod_bytes))
        {
            Ok(ts) => ts,
            Err(e) => return self.kick_failed(e, resumed, outputs, out),
        };
        self.kick_core(
            ddev,
            Some(prod_bytes),
            no_query_access,
            &mut fw_waits,
            waits,
            inputs,
            &mut prepared_ts,
            outputs,
            out,
            resumed,
        )?;

        // A successful KICK can leave work in the backlog. Refresh the feed hint
        // for its submitter too, before it can block waiting for the output.
        if let Some((util_min, duration_ms)) = self.fw.syncobj_wait_hint() {
            file.set_syncobj_wait_hint(util_min, duration_ms);
        } else if outputs.burst {
            file.set_syncobj_wait_hint(self.fw.wait_util_min(), 8);
        }
        Ok(())
    }

    fn prepare_outputs(
        file: &kernel::drm::File<AuroraFile>,
        out_syncs: &[uapi::drm_aurora_sync],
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
                    if s.timeline_value != 0 {
                        return Err(EINVAL);
                    }
                    (obj, s.sync_type, 0, None)
                }
                uapi::drm_aurora_sync_type_DRM_AURORA_SYNC_TIMELINE_SYNCOBJ => {
                    if s.timeline_value == 0 {
                        return Err(EINVAL);
                    }
                    let chain = FenceChain::new()?;
                    (obj, s.sync_type, s.timeline_value, Some(chain))
                }
                uapi::drm_aurora_sync_type_DRM_AURORA_SYNC_TIMELINE_CUMULATIVE => {
                    if s.timeline_value == 0 || anchor_idx.is_some() {
                        return Err(EINVAL);
                    }
                    let chain = FenceChain::new()?;
                    anchor_idx = Some(i);
                    (obj, s.sync_type, s.timeline_value, Some(chain))
                }
                _ => return Err(EINVAL),
            };
            if stack_out_len < stack_out.len() {
                stack_out[stack_out_len] = Some(item);
                stack_out_len += 1;
            } else {
                heap_out.push(item, GFP_KERNEL)?;
            }
        }
        let mut scope = None;
        if let Some(aidx) = anchor_idx {
            let anchor = if aidx < stack_out_len {
                &stack_out[aidx].as_ref().ok_or(EINVAL)?.0
            } else {
                &heap_out[aidx - stack_out_len].0
            };
            let anchor_raw = anchor.as_raw();
            for (i, slot) in stack_out[..stack_out_len].iter().enumerate() {
                if i != aidx {
                    if let Some((obj, _, _, _)) = slot {
                        if obj.as_raw() == anchor_raw {
                            return Err(EINVAL);
                        }
                    }
                }
            }
            for (j, (obj, _, _, _)) in heap_out.iter().enumerate() {
                let i = stack_out_len + j;
                if i != aidx && obj.as_raw() == anchor_raw {
                    return Err(EINVAL);
                }
            }
            // The caller serializes updates to its private anchor. Reserve the scope before
            // commit only if another output needs earlier work.
            if out_syncs.len() > 1 {
                if let Some(prev) = anchor
                    .fence_get()
                    .filter(|f| !shim::fence_is_signaled(f.raw()))
                {
                    scope = Some((prev, shim::OutFence::new().ok_or(ENOMEM)?));
                }
            }
        }

        let tl_node = if anchor_idx.is_some() {
            Some(shim::TimelineNode::new().ok_or(ENOMEM)?)
        } else {
            None
        };

        Ok(KickOutputs {
            stack: stack_out,
            len: stack_out_len,
            heap: heap_out,
            anchor: anchor_idx.map(|index| OutputAnchor {
                index,
                scope,
                tl_node,
            }),
            published: false,
            burst: false,
        })
    }

    /// Publish a kick's commands: the ring up to the caller's producer, for a KICK, or with `None` those
    /// of a lane's oldest kept part once it waits for nothing (`publish_backlog`). A KICK's
    /// command that has to wait (for `waits`, another VM's Classic work holding the shared slot,
    /// the graph of its SKSM queue's first compute or render command the worker builds,
    /// `sksm_graph_from_worker`, ...), or comes behind kept work of its lane, is kept in the
    /// backlog (`keep_parts`), and the KICK's outputs get a fence that resolves once all it kept
    /// has published.
    #[allow(clippy::too_many_arguments)]
    fn kick_core(
        &self,
        _ddev: &AuroraDrmDevice<kernel::drm::Registered>,
        ring_prod: Option<u32>,
        kick_no_query_access: bool,
        fw_waits: &mut FwWaits,
        waits: KVec<Fence>,
        inputs: KVec<Fence>,
        prepared_ts: &mut KVec<(u32, KBox<TsDropNode>)>,
        outputs: &mut KickOutputs,
        out: &mut OutFenceLease<'_>,
        resumed: bool,
    ) -> Result<Next> {
        /* Bound on the waits below on this queue's own work (installs, WorkNodes, admission). */
        let wait_ms = self.wait_timeout_ms();

        /* An M5 doorbell held back for the next command of the batch, or for the queue's lock
         * to drop after the kick's last command (`may_defer_doorbell`): rung before any wait, at
         * the end of each batch, right after the lock drops (`unlock_then_ring`) and on every
         * way out. Made before the lock, so an exit that drops both drops the lock first. */
        let mut db = KickDoorbells::new(&*self.fw);

        /* Phase 2: per-queue lock. Every pending packet is taken, `KICK_BATCH` decoded and
         * checked at a time before any of them commits. */
        let mut g = self.inner.lock();
        /* G17P parks dropped computes at the front in publication order. Their old stamps
         * are gone but their numbers still count as published. The first remaining one bounds
         * the affected prefixes, including after a partial replay. The lock covers this batch. */
        let replay_from = if self.spec.is_m5_family() || self.spec.is_classic() {
            None
        } else {
            g.backlog[LANE_COMPUTE]
                .first()
                .filter(|d| !d.replay.is_empty())
                .and_then(|d| d.cmds.get(d.next))
                .map(|cmd| cmd.cseq)
        };
        let published = g.computes_published;
        let waits_for_replay = |cmd: &DecodedCmd| {
            replay_from.is_some()
                && render_compute_hold(cmd, published, replay_from)
                    == Some(KeepReason::Replay)
        };
        /* The backlog's oldest kick, published here once nothing it waits for is pending. */
        let mut head: Option<Deferred> = None;
        let prod_bytes = match ring_prod {
            Some(prod) => prod,
            None => {
                /* The oldest kept part of a lane that waits for nothing, a lane at a time: each
                 * lane publishes in its own order, as stock's per-engine schedulers do
                 * (g17/queue/mod.rs:569-577), and a part ordered after the other lane's waits
                 * until that one has ended. */
                let done = g.lane_done;
                let empty: [bool; LANES] =
                    core::array::from_fn(|l| g.backlog.get(l).is_none_or(Fifo::is_empty));
                let mut waiting: [Option<Fence>; LANES] = [const { None }; LANES];
                let mut chosen = None;
                let rend0_busy = self.render_stamp_slot.in_flight() > 0;
                let g17p_own_qid = (!self.spec.is_m5_family() && !self.spec.is_classic())
                    .then(|| g.sksm_compute.as_ref().map(|sc| sc.qid))
                    .flatten();
                for (lane, (backlog, wait)) in
                    g.backlog.iter_mut().zip(waiting.iter_mut()).enumerate()
                {
                    let Some(first) = backlog.first_mut() else {
                        continue;
                    };
                    /* A replay reuses lane_done, so the ordinary after check cannot order it.
                     * Let the compute lane run even for renders kept before the restart. */
                    if replay_from.is_some()
                        && lane == LANE_RENDER
                        && first.cmds.get(first.next).is_some_and(waits_for_replay)
                    {
                        continue;
                    }
                    if let Some((o, seq)) = first.after {
                        let ended = done.get(o).is_some_and(|d| *d >= seq);
                        if !ended && !empty.get(o).copied().unwrap_or(true) {
                            continue;
                        }
                    }
                    if let Some(f) = first.pending_wait() {
                        *wait = Some(f);
                        continue;
                    }
                    /* Its inputs firmware waits for, once their kicks are published. On G17P
                     * only a single-foreign-producer compute command without a local render
                     * producer carries cross-queue firmware waits; aggregate inputs unwrapping to
                     * >1 live foreign producer fall back straight to host waits inside
                     * settle_inputs_max. */
                    let is_first_compute = first.next < first.cmds.len()
                        && first.cmds[first.next].pkt_type
                            == uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE as u16;
                    let max_waits = if first.next >= first.cmds.len() {
                        0
                    } else if self.spec.firmware_render_cross_waits() {
                        FW_WAITS
                    } else if is_first_compute
                        && !(ring::render_target(&first.cmds[first.next]).is_some() && rend0_busy)
                    {
                        1
                    } else {
                        0
                    };
                    let own_qid = if is_first_compute { g17p_own_qid } else { None };
                    let no_query_access =
                        deferred_no_query_access(first.no_query_access, &first.cmds[first.next..]);
                    if settle_inputs_max(
                        &mut first.inputs,
                        &mut first.waits,
                        &mut first.failed,
                        max_waits,
                        own_qid,
                        no_query_access,
                        fw_waits,
                        self.vm.id,
                        self.fw.reset_generation(),
                    )
                    .is_err()
                    {
                        /* Pre-reserved `waits` failed under `GFP_NOWAIT` pressure; `first.inputs`
                         * stays intact. Bound retries so fences signal in finite time. */
                        first.nowait_retries = first.nowait_retries.saturating_add(1);
                        if first.nowait_retries < 4 {
                            return Ok(Next::Later);
                        }
                        let failed_part = backlog.pop_front().ok_or(EINVAL)?;
                        g.part_ended(&failed_part);
                        let comp = self.compute_pending_of(&g);
                        let rend = self.render_pending_of(&g);
                        let foreign = g.foreign_ts_writers.snapshot_pending();
                        drop(g);
                        self.resolve_deferred(failed_part, comp, rend, foreign, Some(ENOMEM));
                        return Ok(Next::Done);
                    }
                    if let Some(f) = first.pending_wait() {
                        *wait = Some(f);
                        continue;
                    }
                    chosen = Some(lane);
                    break;
                }
                let Some(lane) = chosen else {
                    if empty.iter().all(|e| *e) {
                        /* Nothing kept: sibling claims taken for the worker go back, and the
                         * queue waits for no Classic slot. Nothing is taken: a store a long
                         * backlog grew goes. */
                        for b in g.backlog.iter_mut() {
                            b.trim();
                        }
                        if self.spec.is_classic() {
                            self.fw.classic_forget_waiter(self.id);
                        }
                        return Ok(Next::Idle);
                    }
                    let [a, b] = waiting;
                    return Ok(match (a, b) {
                        (Some(a), Some(b)) => Next::Wait2(a, b),
                        (Some(f), None) | (None, Some(f)) => Next::Wait(f),
                        /* Each head publishes after the other lane's, which never holds:
                         * look again. */
                        (None, None) => Next::Retry,
                    });
                };
                let backlog = g.backlog.get_mut(lane).ok_or(EINVAL)?;
                /* `pop_front()` leaves `slots[head - 1]` open for `put_back()` (zero alloc). */
                let first = backlog.pop_front().ok_or(EINVAL)?;
                if first.failed {
                    g.part_ended(&first);
                    let comp = self.compute_pending_of(&g);
                    let rend = self.render_pending_of(&g);
                    let foreign = g.foreign_ts_writers.snapshot_pending();
                    drop(g);
                    self.resolve_deferred(first, comp, rend, foreign, Some(ECANCELED));
                    return Ok(Next::Done);
                }
                /* A replay of a queue its owner closed is cancelled, and one not published
                 * within its bound fails with ENODATA, without poisoning its VM (stock
                 * `replay_render_front`, g17/runtime/render/replay.rs:167-199). A failed
                 * VM fails it with EIO below, as any of its work. */
                if !first.replay.is_empty() {
                    let stalled =
                        fence::now_ns().saturating_sub(first.parked_at) >= REPLAY_STALL_NS;
                    let error = if g.destroyed || g.worker.is_none() {
                        Some(ECANCELED)
                    } else if stalled {
                        Some(ENODATA)
                    } else {
                        None
                    };
                    if let Some(e) = error {
                        g.part_ended(&first);
                        let comp = self.compute_pending_of(&g);
                        let rend = self.render_pending_of(&g);
                        let foreign = g.foreign_ts_writers.snapshot_pending();
                        drop(g);
                        self.resolve_deferred(first, comp, rend, foreign, Some(e));
                        return Ok(Next::Done);
                    }
                }
                head = Some(first);
                g.cons_bytes
            }
        };
        let pending = prod_bytes.wrapping_sub(g.cons_bytes);
        /* A queue closed for its open client takes nothing more: its VM failed. */
        let closed = g.closed != Closed::Open;
        if ring_prod.is_some() && (g.destroyed || closed || pending > self.ring_bytes) {
            let e = if g.destroyed {
                ENODEV
            } else if closed {
                EIO
            } else {
                EINVAL
            };
            drop(g);
            return self
                .kick_failed(e, resumed, outputs, out)
                .map(|()| Next::Done);
        }

        // SAFETY: the ring BO's vmap covers `self.ring_bytes` bytes of the pinned shmem BO.
        let ring_view =
            unsafe { ring::RingView::from_raw(g.ring_vmap_ptr, self.ring_bytes as usize) };

        let ring_mask = self.ring_bytes - 1;
        let render_limits = ring::RenderLimits::of(self.spec);
        let compute_resources = self
            .compute_policy
            .as_ref()
            .map(|policy| ring::PlanResources {
                policy,
                priority: self.policy.prio,
                /* Every M5 takes render programs, version 2 with mesh and object stages too, its
                 * pools built to their plans (stock `M5_FEATURES`, g17/mod.rs:1332-1343). */
                render: true,
                render_v2: true,
            });
        let is_g15_abi = self.spec.is_classic_g15();
        let mut last_fence: Option<Fence> = None;
        /* A KICK that waits, or comes behind a Classic queue's kept kicks, is kept whole,
         * however many are kept: stock's scheduler takes every job and its publication waits
         * (`Fifo`). Its commands go to their lanes; each waits for its in-fences, as each of
         * stock's commands keeps them (g17/queue/mod.rs:525-529). */
        let classic = self.spec.is_classic();
        if ring_prod.is_some()
            && (!waits.is_empty() || !inputs.is_empty() || (classic && g.kept_any()))
        {
            let cons = g.cons_bytes;
            let saved_renders = g.ring_renders;
            let saved_computes = g.ring_computes;
            let mut pkt_buf = core::mem::take(&mut g.pkt_buf);
            let why = if !waits.is_empty() {
                KeepReason::Waits
            } else if !inputs.is_empty() {
                KeepReason::Inputs
            } else {
                KeepReason::BehindEngine
            };
            let mut plan = KeepPlan::new([true; LANES]);
            let mut index = 0;
            let kept = self
                .plan_ring(
                    &mut plan,
                    &mut g,
                    (cons, prod_bytes),
                    (why, &mut index),
                    ring_view,
                    ring_mask,
                    &render_limits,
                    compute_resources.as_ref(),
                    &mut pkt_buf,
                )
                .and_then(|()| {
                    self.keep_parts(
                        &mut g,
                        plan,
                        waits,
                        inputs,
                        prepared_ts,
                        fw_waits,
                        kick_no_query_access,
                        out,
                    )
                });
            if kept.is_err() {
                g.ring_renders = saved_renders;
                g.ring_computes = saved_computes;
                g.advance_cons(cons);
            }
            g.pkt_buf = pkt_buf;
            drop(g);
            return self.kept_outputs(kept, resumed, outputs, out);
        }
        let mut cmds = core::mem::take(&mut g.cmds_scratch);
        let mut pkt_buf = core::mem::take(&mut g.pkt_buf);
        /* Defer `unclaim_render_sibling_if_unclaimed()` until after `g` drops so
         * `render_sibling_owners` is never blocking-locked while holding `self.inner`. */
        let mut unclaim_sibling = false;
        /* Set only when a transient `GFP_NOWAIT` `StampSlot` fence allocation fails on the
         * backlog signaling path (bounded retry; permanent `ENOMEM` always fails the fence). */
        let mut stamp_nowait_oom = false;
        /* One per render pair: each pair's graph keeps its own WorkNodes. */
        let mut render_wn: [SharedWn<'_>; RENDER_PAIRS_MAX] =
            core::array::from_fn(|_| SharedWn::new(self.spec.is_m5_family()));
        /* One per compute channel: each channel's graph keeps its own WorkNodes. */
        let mut compute_wn: [SharedWn<'_>; COMPUTE_CHANNELS_MAX] =
            core::array::from_fn(|_| SharedWn::new(self.spec.is_m5_family()));
        /* The command another VM's Classic work keeps out, or an SKSM queue's first compute or
         * render command (`sksm_graph_from_worker`): its index in the batch, the ring offset the
         * batch was read to, and that work's fence (`ClassicClaim::Blocked`; none for the
         * latter). */
        let mut blocked: Option<(usize, u32, Option<Fence>, KeepReason)> = None;
        /* The KICK's commands taken so far, published or kept: a kept one's index in it
         * (`aurora_keep`). */
        let mut kick_index = 0usize;
        /* What the KICK keeps: each lane that holds kept work keeps its commands, the other's
         * publish (`KeepPlan`). A Classic queue reaches here with nothing kept. */
        let mut plan = KeepPlan::new(core::array::from_fn(|l| {
            !classic && g.backlog.get(l).is_some_and(|b| !b.is_empty())
        }));
        let mut kick_long = false;
        let mut kick_scs = crate::rt::classic::Seeds::default();
        let mut kick_render_scs = crate::rt::classic::Seeds::default();
        let kick_start_cons = g.cons_bytes;
        let kick_start_renders = g.ring_renders;
        let kick_start_computes = g.ring_computes;
        let res: Result = (|| loop {
            cmds.clear();
            let mut tmp_cons = g.cons_bytes;
            let mut drained = true;
            /* A kept kick's commands, decoded at its KICK; the ring then has nothing for it. */
            if let Some(h) = head.as_ref() {
                for cmd in h.cmds.iter().skip(h.next).take(KICK_BATCH) {
                    cmds.push_within_capacity(cmd.clone()).map_err(|_| ENOMEM)?;
                }
                drained = h.next + cmds.len() == h.cmds.len();
            }
            /* Numbered from the renders and computes taken so far: those of the batch that
             * commit take them. */
            let mut renders = g.ring_renders;
            let mut computes = g.ring_computes;
            while let Some((mut cmd, is_nop)) = ring::read_next(
                ring_view,
                ring_mask,
                &mut tmp_cons,
                prod_bytes,
                &mut pkt_buf,
                &render_limits,
                compute_resources.as_ref(),
            )? {
                self.plan_fits(&cmd)?;
                if !is_nop {
                    ring::number(&mut cmd, &mut renders, &mut computes);
                    cmds.push_within_capacity(cmd).map_err(|_| ENOMEM)?;
                    if cmds.len() == KICK_BATCH {
                        drained = false;
                        break;
                    }
                }
            }

            /* Phase 3: Commit — push fences, encode wire packets, submit & ring doorbell */
            if !cmds.is_empty() {
                self.fw.poke_clpc();
            }

            /* Every command of a submission with a long one, a command that traces rays or builds
             * acceleration structures, gets the long execution allowance, so ordered helpers do
             * not time out waiting for it (stock `select_submission`, g17/timeout.rs:43-48):
             * the commands of the batch that holds it, and every later one of the KICK. */
            kick_long |= cmds.iter().any(|c| {
                /* Tables, not scratch alone (stock `long_job`, g17/command.rs:989-990,
                 * 1077-1081; `Command::long`, g16/command.rs:226-237). */
                let traces = c.compute_ray.tables.enabled()
                    || c.render_ray.iter().any(|s| s.tables.enabled());
                traces
                    || (u32::from(c.pkt_type) == uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE
                        && c.compute.compute_flags
                            & uapi::drm_aurora_compute_flags_DRM_AURORA_COMPUTE_AS_BUILD
                            != 0)
            });
            let long = kick_long;
            /* Classic: every compute of a submission with scratch runs on the VM's SCS-capable
             * units, whose pools hold the largest of them (stock `Cache::prepare`,
             * g16/resources.rs:2561-2576): the computes of the batch that holds one, and every
             * later one of the KICK. */
            if self.spec.is_classic() {
                for c in cmds.iter() {
                    if u32::from(c.pkt_type) == uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE {
                        kick_scs = kick_scs.fold(crate::rt::classic::Seeds::compute(
                            self.num_cores,
                            c.compute_ray.gen1.pages(),
                        )?);
                    } else {
                        kick_render_scs = kick_render_scs.fold(crate::rt::classic::Seeds::render(
                            self.num_cores,
                            c.render_ray.map(|s| s.scratch.pages()),
                            self.render_scs,
                        )?);
                    }
                }
            }
            let scs = kick_scs;
            let render_scs = kick_render_scs;
            'cmds: for (ci, cmd) in cmds.iter().enumerate() {
                /* The command before it was kept (`blocked`): a KICK keeps it in its lane and
                 * goes on; the backlog worker puts its kept kick back. */
                if let Some(b) = blocked.take() {
                    if head.is_some() {
                        blocked = Some(b);
                        return Err(EAGAIN);
                    }
                    db.flush();
                    self.plan_blocked(&mut plan, &mut g, &cmds, b, &mut kick_index)?;
                }
                /* A KICK's command of a lane that holds kept work is kept behind it, as is one
                 * with a barrier on the other lane's kept work, after that work. */
                if head.is_none() {
                    let lane = self.lane(cmd);
                    let o = LANES - 1 - lane;
                    let hold = if plan.held.get(o).copied().unwrap_or(false) {
                        self.cross_hold(&g, cmd, lane, replay_from)
                    } else {
                        None
                    };
                    if plan.held.get(lane).copied().unwrap_or(false) || hold.is_some() {
                        // A replay is checked at dispatch. Ordering it after the lane's tail
                        // could stall this render on a later, unrelated compute.
                        let after = if hold == Some(KeepReason::Barrier) {
                            plan.after_other(lane, g.newest_seq(o))
                        } else {
                            None
                        };
                        let why = hold.unwrap_or(KeepReason::BehindEngine);
                        db.flush();
                        plan.keep(lane, cmd, None, (why, kick_index), after)?;
                        g.took(cmd);
                        g.advance_cons(cmd.end_cons);
                        kick_index += 1;
                        continue 'cmds;
                    }
                } else if waits_for_replay(cmd) {
                    // The dependency starts partway through a kept batch. Keep only the suffix.
                    blocked = Some((ci, tmp_cons, None, KeepReason::Replay));
                    continue 'cmds;
                }
                /* A replay's command is published again under the fence it had, its
                 * republications counted and the watchdog's account of it kept
                 * (`Deferred::replay`). */
                let replay = head
                    .as_ref()
                    .and_then(|h| h.replay.get(h.next))
                    .map(|r| (r.parked.fence.clone(), r.parked.replays, r.parked.watch));
                /* It waits for the command it waited for in firmware at its first publication
                 * to end: the head goes back to the backlog kept behind it (`Deferred::gate`).
                 * Once that one failed, it is cancelled with the rest (stock
                 * `check_replay_dependencies`, `fail_replay` with PRODUCER_FAILED). */
                if let Some(r) = head.as_ref().and_then(|h| h.replay.get(h.next)) {
                    for p in r.producers.iter().flatten() {
                        if !shim::fence_is_signaled(p.raw()) {
                            blocked = Some((ci, tmp_cons, Some(p.clone()), KeepReason::Replay));
                            continue 'cmds;
                        }
                        if shim::fence_error(p.raw()) < 0 {
                            return Err(ECANCELED);
                        }
                    }
                }
                /* Prepared again from the start if a GPU recovery runs before the kick gate. */
                let fence = 'retry: loop {
                    let prep_rgen = self.fw.reset_generation();
                    /* `fail_stop` ended every registered slot's fences with EIO already. */
                    if !self.fw.is_healthy() {
                        return Err(EIO);
                    }
                    if self.vm.is_faulted() {
                        return Err(EIO);
                    }
                    let is_compute =
                        cmd.pkt_type == uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE as u16;
                    /* An SKSM render's target layout, computed once by the pre-check below. */
                    let mut render_layout: Option<SksmTargetLayout> = None;
                    /* M5: the TA mesh rendering buffer register of a task-stage render, else 0. */
                    let mut mesh_storage = 0u64;
                    /* The render pair an SKSM render runs on (`pick_render_pair`). */
                    let mut rend_pair = 0usize;

                    /* Pre-validate Classic render geometry & verify prebuilt per-VM backing
                     * without allocating or locking `vm.inner` under `Queue::inner`. */
                    let mut classic_render = None;
                    if self.spec.is_classic() {
                        if is_compute {
                            if g.classic_comp.is_none() {
                                return Err(ENODEV);
                            }
                            if scs.needed != 0 {
                                let have = self.vm.classic_scs_seeds();
                                if have == 0 {
                                    return Err(ENOMEM);
                                }
                                if have < scs.needed {
                                    return Err(E2BIG);
                                }
                            } else if !self.vm.classic_compute_ready() {
                                return Err(ENOMEM);
                            }
                        } else {
                            let probe_geo = ClassicGeometry::new(
                                &cmd.render,
                                0,
                                self.num_clusters,
                                self.spec.gpu_gen,
                            );
                            if probe_geo.tpc_bytes > CLASSIC_TPC_BYTES as u64
                                || probe_geo.tilemap_bytes > CLASSIC_TILEMAP_BYTES as u64
                            {
                                let (need, avail) =
                                    if probe_geo.tilemap_bytes > CLASSIC_TILEMAP_BYTES as u64 {
                                        (probe_geo.tilemap_bytes, CLASSIC_TILEMAP_BYTES as u64)
                                    } else {
                                        (probe_geo.tpc_bytes, CLASSIC_TPC_BYTES as u64)
                                    };
                                self.fw.warn_render_target(
                                    E2BIG,
                                    &cmd.render,
                                    &shim::RenderTargetBytes {
                                        tilemap: probe_geo.tilemap_bytes,
                                        record: probe_geo.tilemap_bytes,
                                        tpc: probe_geo.tpc_bytes,
                                        need,
                                        avail,
                                    },
                                );
                                return Err(E2BIG);
                            }
                            if render_scs.needed != 0 {
                                let have = self.vm.classic_scs_render_seeds();
                                if have == 0 {
                                    return Err(ENOMEM);
                                }
                                if have < render_scs.needed {
                                    return Err(E2BIG);
                                }
                            }
                            match self
                                .vm
                                .lock_classic_render_noalloc(&self.fw, ring_prod.is_some())?
                            {
                                ClassicRenderLock::Locked(st, rgen) => {
                                    let state = (*st).as_ref().ok_or(ENODEV)?;
                                    let want = render_scs.needed != 0;
                                    if want
                                        && !self.vm.classic_scs_render_ready(
                                            render_scs.needed,
                                            state.pipe.pair_id,
                                        )?
                                    {
                                        self.vm.prepare_classic_scs_render(state.pipe.pair_id)?;
                                    }
                                    if state.pipe.scs_mode != want
                                        && state.stamp_slot.in_flight() > 0
                                    {
                                        blocked = Some((
                                            ci,
                                            tmp_cons,
                                            state.stamp_slot.latest_pending(),
                                            KeepReason::ClassicSlot,
                                        ));
                                        continue 'cmds;
                                    }
                                    classic_render = Some((st, rgen))
                                }
                                ClassicRenderLock::Kept(gate) => {
                                    blocked = Some((ci, tmp_cons, gate, KeepReason::ClassicSlot));
                                    continue 'cmds;
                                }
                            }
                        }
                    } else if !is_compute {
                        let layout = self.sksm_target_layout(cmd);
                        if g.sksm_render.is_none() {
                            return Err(ENOMEM);
                        }
                        if self.spec.render_pairs() > 1 {
                            let footprint = Footprint::of(cmd).filter(|_| g.render_live.is_some());
                            let prior = cross_pair_prior(cmd, footprint.is_some());
                            let join = prior
                                .zip(footprint.as_ref())
                                .and_then(|(after, f)| self.render_overlap(&g, f, None, after))
                                .map(|(pair, _, _)| pair);
                            let spread =
                                g.render_sibling.is_some() && independent_render_burst(&cmds, ci);
                            if let Some(pair) = self.pick_render_pair(
                                &mut g,
                                join,
                                spread,
                                ring_prod.is_some(),
                                &mut unclaim_sibling,
                            ) {
                                rend_pair = pair;
                            } else {
                                rend_pair = 0;
                            }
                        }
                        let sr: &mut SksmRenderGraph = g.render_graph(rend_pair)?;
                        if !sr.targets.holds(&layout) {
                            return Err(ENOMEM);
                        }
                        if cmd.has_resources
                            && cmd.render_plan.mesh_class == resources::MESH_CLASS_TASK
                        {
                            mesh_storage = sr.mesh_storage_register_noalloc()?;
                        }
                        render_layout = Some(layout);
                    }

                    if is_compute && !self.spec.is_classic() && g.sksm_compute.is_none() {
                        return Err(ENOMEM);
                    }

                    /* M5: the compute channel the kick runs on (`compute_channel`). Any sibling
                     * graph was pre-built outside `Queue::inner` in `prepare_kick_unlocked()`. */
                    let mut comp_ch = 0usize;
                    let cost = cmd.compute.compute_flags & ring::COST_MASK;
                    if is_compute
                        && !self.spec.is_classic()
                        && (cost != 0 || self.spec.compute_channels() > 1)
                        && !g.sksm_siblings.is_empty()
                    {
                        // A dependent dispatch runs on the primary. A sibling's
                        // completion dependency is enough only for visible kicks.
                        if cmd.compute.prior_compute != 0
                            && self.spec.compute_visible_completion()
                        {
                            let wait = g.sksm_siblings.iter().enumerate().find_map(|(i, sib)| {
                                g.comp_visibility[i + 1].pending(&sib.slot)
                            });
                            if let Some(f) = wait {
                                blocked = Some((ci, tmp_cons, Some(f), KeepReason::Barrier));
                                continue 'cmds;
                            }
                        }
                        let bound = 1 + g.sksm_siblings.len();
                        let mut chans = [(0usize, 0u64); COMPUTE_CHANNELS_MAX];
                        chans[0] = (self.stamp_slot.in_flight(), g.comp_order[0]);
                        for (i, sib) in g.sksm_siblings.iter().enumerate() {
                            chans[i + 1] = (sib.slot.in_flight(), g.comp_order[i + 1]);
                        }
                        comp_ch = pick_compute_channel(
                            cmd,
                            fw_waits.primary_pending(prep_rgen),
                            self.stamp_slot.sustained(),
                            &chans[..bound],
                            ring_prod.is_some(),
                            false, // Siblings were already prepared outside the queue lock.
                        )
                        .unwrap_or(0);
                    }
                    let (comp_slot, comp_qid) = match comp_ch {
                        0 => (self.stamp_slot.clone(), self.qid),
                        ch => {
                            let sib = g.sksm_siblings.get(ch - 1).ok_or(ENODEV)?;
                            (sib.slot.clone(), sib.graph.qid)
                        }
                    };
                    let rend_slot = match rend_pair {
                        0 => self.render_stamp_slot.clone(),
                        _ => g.render_sibling.as_ref().ok_or(ENODEV)?.slot.clone(),
                    };

                    /* Backpressure (run BEFORE enter_kick_gate so blocked waits never hold kick_in_flight
                     * across firmware recovery). A Classic render waited for its pass slot above. */
                    if !self.spec.is_classic() || is_compute {
                        let (slot_ref, cap): (&StampSlot, usize) = if self.spec.is_classic() {
                            (&self.stamp_slot, CL_WORK_SLOTS.saturating_sub(1).max(1))
                        } else if is_compute {
                            /* Each channel holds stock's window (`COMPUTE_DEPTH` per queue). */
                            (&*comp_slot, SKSM_COMP_WINDOW)
                        } else {
                            (
                                &*rend_slot,
                                render_depth(self.spec.is_m5_family(), self.spec.render_pairs()),
                            )
                        };
                        /* A full window keeps the command, and the rest of the KICK, for the
                         * backlog worker behind the window's oldest command, as stock's
                         * publication waits for a credit with a fence callback (`RtInner::drain`,
                         * g17/job.rs:940-990), never its submit. */
                        if slot_ref.in_flight() >= cap {
                            if !self.fw.is_healthy() {
                                return Err(EIO);
                            }
                            if let Some(old_f) = slot_ref.oldest_pending() {
                                blocked = Some((ci, tmp_cons, Some(old_f), KeepReason::Window));
                                continue 'cmds;
                            }
                        }
                    }

                    /* A compute plan larger than this channel's M5 pool replaces the pool's
                     * backing, so every compute kick of the channel must retire first, and an M5
                     * render whose plan its pair's pool does not hold makes a new one, replacing
                     * a used one once its renders retired. Stock grows and makes pools on its
                     * publication worker (`begin_growth` waits for an idle queue, each channel
                     * with a pool of its own, g17/runtime.rs:2262-2268; render pools,
                     * g17/runtime/render/pools.rs). A KICK keeps the command, and the rest of the
                     * KICK, for the backlog worker; the worker requeues it behind the newest
                     * kick to retire (`pool_wait`) with the queue's lock released, then grows. */
                    let pool_retire = if is_compute {
                        let need = self.compute_pool_need(cmd)?;
                        let held = g.comp_graph(comp_ch).map_or(0, |sc| sc.pool_blocks());
                        (held < need).then(|| comp_slot.latest_pending())
                    } else if !is_compute && self.spec.is_m5_family() {
                        let need = self.m5_render_need(cmd)?;
                        let sr = g.render_graph(rend_pair)?;
                        (!sr.plan_pool_holds(&need)).then(|| {
                            sr.plan_pool_used
                                .then(|| rend_slot.latest_pending())
                                .flatten()
                        })
                    } else if !is_compute && self.g17p_render_need()? != 0 {
                        /* G17P: a queue that reserved render scratch runs its renders on a pool
                         * built for it (stock `Context::render_pool`, g17/context.rs:1016-1069). */
                        let need = self.g17p_render_need()?;
                        let sr = g.render_graph(rend_pair)?;
                        (sr.g17p_pool_blocks() < need).then(|| {
                            sr.plan_pool_used
                                .then(|| rend_slot.latest_pending())
                                .flatten()
                        })
                    } else {
                        None
                    };
                    if let Some(retire) = pool_retire {
                        match pool_wait(ring_prod.is_some(), retire) {
                            PoolWait::Grow => {}
                            PoolWait::KeepForWorker => {
                                blocked = Some((ci, tmp_cons, None, KeepReason::Pool));
                                continue 'cmds;
                            }
                            PoolWait::Retire(f) => {
                                blocked = Some((ci, tmp_cons, Some(f), KeepReason::Pool));
                                continue 'cmds;
                            }
                        }
                    }

                    /* Host-published timestamp barrier (SKSM): when an earlier render or compute kick
                     * carries host-written retirement timestamps (e.g. query pools or stamped VkEvents)
                     * that have not yet retired, wait for its completion fence BEFORE entering the kick
                     * gate so `TimestampWrite::write_hardirq()` has written and cleaned the timestamp
                     * memory before a dependent compute dispatch (such as a GPU VkEvent poll) reads it.
                     * Off the KICK: the command, and the rest of the KICK, go to the backlog worker
                     * behind that fence, as stock's publication waits for such writers
                     * (g17/queue/mod.rs:1005-1050), not its submit. */
                    /* Only a compute command that may access queries reads it: stock waits for
                     * such writers only then (`same_engine_wait_completed`,
                     * `cross_engine_wait_completed`, g17/queue/mod.rs:1005-1050). */
                    let query_access = cmd.compute.compute_flags
                        & uapi::drm_aurora_compute_flags_DRM_AURORA_COMPUTE_NO_QUERY_ACCESS
                        == 0;
                    /* It waits only for the newest render (compute command) on each pair
                     * (channel) whose timestamps the host has not written: that one's fence
                     * signals once they and every earlier command's of its slot are written
                     * (`host_timestamps_writer`). Firmware still orders it behind the newest
                     * kicks (`prior_render`, `prior_compute` below), as before. */
                    if !self.spec.is_classic() && is_compute && query_access {
                        if g.pending_render_ts {
                            match ts_barrier(
                                cmd.compute.prior_render != 0,
                                &self.render_ts_writers_of(&g),
                            ) {
                                TsBarrier::Clear => g.pending_render_ts = false,
                                TsBarrier::Pass => {}
                                TsBarrier::Wait(rf) => {
                                    /* Kept for the backlog worker, or requeued by it, behind
                                     * the render, with the queue's lock released. */
                                    blocked = Some((ci, tmp_cons, Some(rf), KeepReason::TsBarrier));
                                    continue 'cmds;
                                }
                            }
                        }
                        if g.pending_comp_ts {
                            match ts_barrier(
                                cmd.compute.prior_compute != 0,
                                &self.compute_ts_writers_of(&g),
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

                    /* An in-fence firmware was to wait for whose kick a recovery may have killed,
                     * or whose producer failed before publication, or a G17P command that cannot
                     * represent every firmware producer fence, or a host-timestamp-tagged source
                     * meeting a query-accessing compute command: fall back to host waits via the
                     * backlog worker. */
                    let channel = if is_compute { comp_ch } else { rend_pair };
                    let can_fw_wait = if is_compute {
                        self.spec.firmware_cross_waits()
                    } else {
                        self.spec.firmware_render_cross_waits()
                    };
                    if self.spec.firmware_cross_waits() {
                        let settled = can_fw_wait && fw_waits.settled(is_compute, channel, prep_rgen);
                        let g17p_own_qid = (!self.spec.is_m5_family() && is_compute)
                            .then(|| g.sksm_compute.as_ref().map(|sc| sc.qid))
                            .flatten();
                        let local_render_prod = !self.spec.is_m5_family()
                            && is_compute
                            && ring::render_target(cmd).is_some()
                            && self.render_busy(&g, 0);
                        let representable = self.spec.is_m5_family()
                            || g17p_fw_wait_representable(
                                fw_waits.live_foreign_count(g17p_own_qid),
                                local_render_prod,
                            );
                        let host_ts_blocked = is_compute && query_access && fw_waits.has_host_ts();
                        if (!can_fw_wait && fw_waits.has_pending())
                            || (can_fw_wait && (!settled || !representable || host_ts_blocked))
                        {
                            blocked = Some((ci, tmp_cons, None, KeepReason::FwSettle));
                            continue 'cmds;
                        }
                        if can_fw_wait
                            && fw_waits.has_host_ts()
                            && !g.foreign_ts_writers.can_record(fw_waits)
                        {
                            /* Wait on one pending foreign timestamp writer until an inline
                             * slot opens so no writer dependency is ever dropped. */
                            let gate = g
                                .foreign_ts_writers
                                .first_pending()
                                .or_else(|| fw_waits.first_host_ts_fence());
                            blocked = Some((ci, tmp_cons, gate, KeepReason::TsBarrier));
                            continue 'cmds;
                        }
                    }

                    /* Everything that waits, allocates or can fail runs here, before the kick gate and the
                     * stamp commit: the graph, pool growth, an M5 install, the descriptor and record
                     * slots, a WorkNode, room on the firmware rings, the timestamp cells and the G17P
                     * power hold. After the commit nothing fails (stock g17/mod.rs:955-975). */
                    /* Host timestamp BOs were pre-resolved & vmapped outside `Queue::inner` in
                     * `prepare_kick_unlocked()`, and are attached only after `rollback.commit()`
                     * so `TimestampWrite::drop` never runs under `Queue::inner`. */
                    let mut room;
                    let mut room2 = None;
                    let mut wn = None;
                    let mut wn_share = None;
                    let mut render_power = None;
                    let mut prior_render_bar = None;
                    if self.spec.is_classic() {
                        /* The render its `prior_render` names, as stock's G16 resolves the
                         * command's prefix of the queue's renders (`cross_engine_wait`,
                         * g16/engine.rs:2202-2212). */
                        if let Some(target) = ring::render_target(cmd) {
                            prior_render_bar = match g.render_log.through(target, 0) {
                                Through::Nothing => None,
                                Through::At(m) => self.vm.classic_render_barrier_through(
                                    m.stamp as u32,
                                    m.classic_target(),
                                    m.initbm,
                                ),
                                Through::Newest => self.vm.classic_render_barrier_info(),
                            };
                        }
                        /* Room on the Classic submit channels, off the KICK while they are full,
                         * as on SKSM: the KICK keeps the command, and the rest of the KICK, for
                         * the backlog worker behind the next event pass. */
                        let (first, second) = classic_room_rings(is_compute);
                        let (r, since) = self.await_fw(
                            || {
                                let Some(a) = self.fw.try_reserve_room(first, 1)? else {
                                    return Ok(None);
                                };
                                let Some(second) = second else {
                                    return Ok(Some((a, None)));
                                };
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
                            Awaited::Ready((r, r2)) => {
                                room = Some(r);
                                room2 = r2;
                            }
                            Awaited::Pending(next_pass) => {
                                blocked = Some((ci, tmp_cons, next_pass, KeepReason::Room));
                                continue 'cmds;
                            }
                        }
                    } else {
                        if g.last_sksm_reset_gen != prep_rgen {
                            g.last_sksm_reset_gen = prep_rgen;
                            self.keep_surviving_kicks(&mut g);
                            let pairs = self.spec.render_pairs();
                            g.forget_live(0, pairs);
                            g.forget_live(1, pairs);
                        }
                        if is_compute {
                            let need = self.compute_pool_need(cmd)?;
                            let sc: &mut SksmComputeGraph = g.comp_graph(comp_ch)?;
                            if sc.pool_blocks() < need {
                                return Err(ENOMEM);
                            }
                            if sc.last_reset_gen != prep_rgen {
                                sc.last_reset_gen = prep_rgen;
                                sc.needs_reconfig = true;
                                sc.registered = None;
                                /* The recovery killed this queue's kicks still in flight: the next one
                                 * must not wait on them. */
                                sc.kick_parent.clear();
                            }
                            match self.install_m5_compute(
                                sc,
                                &comp_slot,
                                prep_rgen,
                                wait_ms,
                                ring_prod.is_some(),
                                &mut db,
                            )? {
                                Install::Ready => {}
                                Install::Recovered => continue 'retry,
                                Install::Pending(next_pass) => {
                                    /* Kept for the backlog worker, or requeued by it, with the
                                     * queue's lock released until the next event pass. */
                                    blocked = Some((ci, tmp_cons, next_pass, KeepReason::Build));
                                    continue 'cmds;
                                }
                            }
                            let dslot = (sc.submitted as usize) % sc.desc_slots;
                            let rslot = (sc.submitted as usize) % SKSM_COMP_REC_SLOTS;
                            let (consumed, since) = self.await_consumed(
                                || sc.slot_consumed(dslot, rslot),
                                sc.consume_since,
                                ring_prod.is_some(),
                                "comp_slot_reuse",
                                comp_qid,
                                comp_slot.in_flight() as u32,
                                &mut db,
                            );
                            sc.consume_since = since;
                            if let Awaited::Pending(next_pass) = consumed? {
                                /* Kept for the backlog worker, or requeued by it. */
                                blocked = Some((ci, tmp_cons, next_pass, KeepReason::Room));
                                continue 'cmds;
                            }
                            /* Stock's `query_access`: a compute command shares its submission's
                             * work state only when it reads and writes no query
                             * (g17/command.rs:1084, g17/queue/mod.rs:863-877). */
                            let query_access = cmd.compute.compute_flags
                                & uapi::drm_aurora_compute_flags_DRM_AURORA_COMPUTE_NO_QUERY_ACCESS
                                == 0;
                            wn_share = compute_wn[comp_ch].take_share(prep_rgen, query_access);
                            if wn_share.is_none() {
                                match claim_sksm_wn(
                                    &self.fw,
                                    &self.vm,
                                    sc.ctx.wn_words(),
                                    &mut sc.wn_since,
                                    ring_prod.is_some(),
                                    wait_ms,
                                    &mut db,
                                )? {
                                    WnClaimed::Claimed(c) => wn = Some(c),
                                    WnClaimed::Busy(next) => {
                                        /* Kept for the backlog worker, or requeued by it. */
                                        blocked = Some((ci, tmp_cons, next, KeepReason::Room));
                                        continue 'cmds;
                                    }
                                }
                            }
                            /* Room on the work ring: off the KICK while it is full. */
                            let (r, since) = self.await_room(
                                SubmitRing::Sksm(usize::from(self.policy.prio) * 3 + 2),
                                1,
                                sc.room_since,
                                ring_prod.is_some(),
                                &mut db,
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
                            if sr.last_reset_gen != prep_rgen {
                                sr.last_reset_gen = prep_rgen;
                                sr.needs_reconfig = true;
                                sr.pb_initialized = false;
                                sr.registered = None;
                                sr.aux_fb_dirty = [true; SKSM_RENDER_SLOTS_MAX];
                            }
                            if sr.is_m5 {
                                let need = self.m5_render_need(cmd)?;
                                if !sr.plan_pool_holds(&need) {
                                    return Err(ENOMEM);
                                }
                            } else {
                                let need = self.g17p_render_need()?;
                                if need > sr.g17p_pool_blocks() {
                                    return Err(ENOMEM);
                                }
                            }
                            match self.install_m5_render(
                                sr,
                                &rend_slot,
                                prep_rgen,
                                wait_ms,
                                ring_prod.is_some(),
                                &mut db,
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
                                || sr.rec_consumed(rec_slot),
                                sr.consume_since,
                                ring_prod.is_some(),
                                "rend_slot_reuse",
                                sr.fs_qid,
                                rend_slot.in_flight() as u32,
                                &mut db,
                            );
                            sr.consume_since = since;
                            if let Awaited::Pending(next_pass) = consumed? {
                                blocked = Some((ci, tmp_cons, next_pass, KeepReason::Room));
                                continue 'cmds;
                            }
                            wn_share = render_wn[rend_pair].take_share(prep_rgen, false);
                            if wn_share.is_none() {
                                match claim_sksm_wn(
                                    &self.fw,
                                    &self.vm,
                                    sr.ctx.wn_words(),
                                    &mut sr.wn_since,
                                    ring_prod.is_some(),
                                    wait_ms,
                                    &mut db,
                                )? {
                                    WnClaimed::Claimed(c) => wn = Some(c),
                                    WnClaimed::Busy(next) => {
                                        /* Kept for the backlog worker, or requeued by it. */
                                        blocked = Some((ci, tmp_cons, next, KeepReason::Room));
                                        continue 'cmds;
                                    }
                                }
                            }
                            let ring = usize::from(self.policy.prio) * 3;
                            /* Room on the work rings (M5: one, two records; G17P: TA and FS):
                             * off the KICK while they are full. */
                            let is_m5 = sr.is_m5;
                            let host_port_m5 = is_m5 && !crate::chip::m5_board().j813_forms;
                            let (r, since) = self.await_fw(
                                || {
                                    if host_port_m5 {
                                        return Ok(self
                                            .fw
                                            .try_reserve_room(SubmitRing::Sksm(ring + 2), 2)?
                                            .map(|r| (r, None)));
                                    }
                                    let Some(ta) =
                                        self.fw.try_reserve_room(SubmitRing::Sksm(ring + 1), 1)?
                                    else {
                                        return Ok(None);
                                    };
                                    Ok(self
                                        .fw
                                        .try_reserve_room(SubmitRing::Sksm(ring), 1)?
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
                                Awaited::Ready((r, r2)) => {
                                    room = Some(r);
                                    room2 = r2;
                                }
                                Awaited::Pending(next_pass) => {
                                    blocked = Some((ci, tmp_cons, next_pass, KeepReason::Room));
                                    continue 'cmds;
                                }
                            }
                            if !sr.is_m5 && !sr.is_v26b123 {
                                let cur_sleep_epoch = self.fw.sleep_epoch();
                                if sr.registered_sleep_epoch != cur_sleep_epoch {
                                    sr.registered = None;
                                    sr.registered_sleep_epoch = cur_sleep_epoch;
                                }
                                /* Waiting for firmware to power the cores (or to take back a
                                 * release that did not retire) is the backlog worker's: the KICK
                                 * keeps the render, and the rest of the KICK. */
                                let waits = g17p_render_power_waits(
                                    sr.registered,
                                    self.policy.prio,
                                    self.fw.render_power_release_pending(),
                                );
                                if prepare_on_worker(!waits, ring_prod.is_some()) {
                                    blocked = Some((ci, tmp_cons, None, KeepReason::Build));
                                    continue 'cmds;
                                }
                                if sr.registered != Some(self.policy.prio) {
                                    /* G17P registers a pair at its first kick of a class under a core
                                     * power hold, held from before the kick gate until its outer slots
                                     * are posted. */
                                    render_power = Some(self.fw.hold_render_power()?);
                                } else {
                                    self.fw.retry_render_power_release();
                                }
                            }
                        }
                    }

                    /* The command's fence, allocated before the kick gate using `GFP_NOWAIT` so
                     * `Queue::inner` is never held across direct reclaim (and `publish_backlog()`
                     * never enters reclaim in the `dma_fence` signaling critical section). */
                    let mut stamp_prep: StampPrep = if let Some((f, n, w)) = replay.as_ref() {
                        let slot = if is_compute { &comp_slot } else { &rend_slot };
                        slot.prepare_replay(f, is_compute, n.saturating_add(1), *w)
                    } else {
                        let prep = if is_compute {
                            comp_slot.prepare_with_flags(true, GFP_NOWAIT)
                        } else if self.spec.is_classic() {
                            classic_render
                                .as_ref()
                                .and_then(|(st, _)| st.as_ref())
                                .ok_or(ENODEV)?
                                .stamp_slot
                                .prepare_with_flags(false, GFP_NOWAIT)
                        } else {
                            rend_slot.prepare_with_flags(false, GFP_NOWAIT)
                        };
                        match prep {
                            Ok(p) => p,
                            Err(e) => {
                                if ring_prod.is_none() && e == ENOMEM {
                                    stamp_nowait_oom = true;
                                }
                                db.flush();
                                return Err(e);
                            }
                        }
                    };
                    stamp_prep.barriers = ring::barrier_bits(cmd);

                    /* Classic: a compute that runs ray-tracing work, on the VM's SCS-capable units
                     * or with tables or an AS build (stock `rt_compute`, g16/engine.rs:2946-2948;
                     * `ComputeCommand::is_rt`, g16/command.rs:213-216). */
                    let classic_rt = is_compute
                        && (scs.needed != 0
                            || cmd.compute_ray.traces()
                            || cmd.compute.compute_flags
                                & uapi::drm_aurora_compute_flags_DRM_AURORA_COMPUTE_AS_BUILD
                                != 0);
                    /* Drop the displaced UMA page outside the kick gate. */
                    let mut _manager_freed: Option<Arc<crate::vm::ClassicScsFw>> = None;

                    /* Classic cross-VM claim, taken before enter_kick_gate and alive until
                     * classic_note_{compute,render}() runs. Another VM's work keeping it out
                     * keeps the rest of the kick (`Deferred`): nothing waits for it here. */
                    let _classic_guard = if self.spec.is_classic() {
                        /* The queue's class orders it against other VMs' waiting queues. */
                        let turn = crate::fw::ClassicTurn {
                            queue: self.id,
                            prio: self.policy.prio,
                        };
                        let claim = if is_compute {
                            /* The queue's pipe, by its fences' context (`self.failed`'s). */
                            let pipe = shim::fence_context_seqno(self.failed.raw()).0;
                            match self
                                .fw
                                .classic_begin_compute(self.vm.id, pipe, turn, classic_rt)
                            {
                                Ok(c) => c,
                                Err(e) => {
                                    if e == ENOMEM && head.is_some() {
                                        stamp_nowait_oom = true;
                                    }
                                    return Err(e);
                                }
                            }
                        } else {
                            let mesh = cmd.render.render_flags
                                & uapi::drm_aurora_render_flags_DRM_AURORA_RENDER_MESH_OUTPUT
                                != 0;
                            /* A render priming its pair's parameter buffer runs alone: into
                             * an idle engine, with nothing published behind it until it
                             * retires, as stock's G16 engine runs it. */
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
                            match self
                                .fw
                                .classic_begin_render(self.vm.id, mesh, initbm, turn)
                            {
                                Ok(c) => c,
                                Err(e) => {
                                    if e == ENOMEM && head.is_some() {
                                        stamp_nowait_oom = true;
                                    }
                                    return Err(e);
                                }
                            }
                        };
                        match claim {
                            ClassicClaim::Held(guard) => Some(guard),
                            ClassicClaim::Blocked(f) => {
                                blocked = Some((ci, tmp_cons, f, KeepReason::ClassicSlot));
                                continue 'cmds;
                            }
                        }
                    } else {
                        None
                    };

                    /* A18 Pro: a command that traces rays, or a render with mesh shading, runs
                     * for one VM at a time, and another VM's compute waits for it; other renders
                     * never wait (stock `Backend::exclusive`, g17/runtime/traversal.rs:88-118).
                     * Asked last, once the command can run. A command kept out waits for the
                     * job's fence on the backlog worker, as stock admits at publication: the
                     * KICK keeps it, and the rest of the KICK, with its place in line
                     * (`mesh_ticket`). */
                    let exclusive = cmd.traces_rays()
                        || (!is_compute
                            && cmd.render.render_flags
                                & uapi::drm_aurora_render_flags_DRM_AURORA_RENDER_MESH_OUTPUT
                                != 0);
                    if (exclusive || is_compute)
                        && self.spec.sched_tier
                            == uapi::drm_aurora_sched_tier_DRM_AURORA_TIER_SKSM_HAL200
                    {
                        /* The place a retried kick of this packet left in its lane, if any; any
                         * other of the lane ends. */
                        let lane = self.lane(cmd);
                        let mut ticket = g
                            .mesh_ticket
                            .get_mut(lane)
                            .and_then(Option::take)
                            .and_then(|(end, t)| (end == cmd.end_cons).then_some(t));
                        let admitted = self.fw.admit_mesh(
                            self.vm.id,
                            exclusive,
                            &mut ticket,
                            wait_ms,
                            ring_prod.is_some(),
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
                                if e == ENOMEM && head.is_some() {
                                    stamp_nowait_oom = true;
                                }
                                return Err(e);
                            }
                        }
                    }

                    /* A Classic render holds its pair's lock (`lock_classic_render`) from here
                     * to the post, so nothing below may take it again. A stopped GPU needs no
                     * abort here: `fail_stop` ended every registered slot's fences with EIO,
                     * the pair's FS slot included. A KICK never waits for a firmware recovery:
                     * it keeps the command, and the rest of the KICK, for the backlog worker,
                     * which waits for the recovery to end, as stock's engine publishes a queued
                     * job once it has. */
                    let Some(_kick_guard) = db.kick_gate(ring_prod.is_some())? else {
                        blocked = Some((ci, tmp_cons, None, KeepReason::FwSettle));
                        continue 'cmds;
                    };
                    if !self.fw.is_healthy() {
                        return Err(EIO);
                    }
                    if self.vm.is_faulted() {
                        return Err(EIO);
                    }
                    if self.fw.reset_generation() != prep_rgen {
                        /* A GPU recovery ran while this kick prepared: prepare again. */
                        continue 'retry;
                    }

                    let fence = if is_compute {
                        if self.spec.is_classic() {
                            /* Firmware writes the command's ticks into its work. The encoder puts
                             * a sampler heap in those words, which stock refuses on Classic
                             * (g16/command.rs:1413-1421): such a command's are not taken. */
                            let fw_times = g.classic_comp.as_ref().map_or(FwTimes::None, |pipe| {
                                if cmd.compute.sampler_heap != 0 || cmd.compute.sampler_count != 0 {
                                    return FwTimes::None;
                                }
                                let cw_off =
                                    (pipe.submitted as usize % CL_WORK_SLOTS) * CL_WORK_SLOT_STRIDE;
                                // SAFETY: the ticks lie inside the work slot at `cw_off`.
                                FwTimes::ClassicCompute(unsafe {
                                    pipe.work_obj.cpu.add(cw_off + CL_COMPUTE_TICKS_OFF)
                                })
                            });
                            let (fence, stamp_val) =
                                self.stamp_slot.push_full(&mut stamp_prep, None, fw_times)?;
                            let rollback =
                                StampRollback::new(&self.fw, &self.stamp_slot, stamp_val);
                            /* Bumps the UMA "submitted" counter firmware reads: only once the
                             * fence exists, so a failed push never leaves it one ahead. A KICK
                             * with scratch runs on the VM's SCS-capable units. */
                            let (pool, unit, manager) = if scs.needed != 0 {
                                let (refs, _seeds, k, page) = self.vm.commit_classic_scs()?;
                                (refs, Some(k), page)
                            } else {
                                let (refs, page) = self.vm.commit_classic_compute_pool()?;
                                (refs, None, page)
                            };
                            self.stamp_slot.set_ray(stamp_val, long, false);
                            let pipe: &mut ClassicCompPipe =
                                &mut **g.classic_comp.as_mut().ok_or(ENODEV)?;
                            let cl_room = room.as_mut().ok_or(ENODEV)?;
                            rollback.commit();
                            if cmd.has_timestamps && replay.is_none() {
                                let src = match head.as_mut() {
                                    Some(h) => &mut h.ts_writes,
                                    None => prepared_ts,
                                };
                                if let Some(i) = src.iter().position(|(c, _)| *c == cmd.end_cons) {
                                    let (_, w) = src.swap_remove(i);
                                    if let Some(w) =
                                        self.stamp_slot.attach_timestamps(stamp_val, Some(w))
                                    {
                                        let _ = src.push_within_capacity((cmd.end_cons, w));
                                    }
                                }
                            }
                            let cwork = &pipe.work_obj;
                            let scratch = &pipe.fw_scratch;
                            let cslot = (pipe.submitted as usize) % CL_WORK_SLOTS;
                            let cw_off = cslot * CL_WORK_SLOT_STRIDE;
                            let cs_off = cw_off + 0x2000;
                            let cb_off = cw_off + 0x3000; /* per-slot isolated barrier */
                            let work_fw_va = cwork.gpu_va + cw_off as u64;
                            let work_low_va = pipe.work_gva + cw_off as u64;
                            let seq_fw_va = cwork.gpu_va + cs_off as u64;
                            let barrier_fw_va = cwork.gpu_va + cb_off as u64;
                            let stamp_va = scratch.gpu_va + CL_USER_STAMP_OFF as u64;
                            let qinfo_va = scratch.gpu_va + CL_QINFO_OFF as u64;
                            let notifier_va = scratch.gpu_va + (CL_NOTIFIER_OFF + 0x400) as u64;
                            let fw_stamp_va = scratch.gpu_va + CL_FW_STAMP_OFF as u64;
                            let target_stamp = (stamp_val as u32).wrapping_mul(0x100);
                            let comp_idx = self.fw.classic_next_compute_index();
                            let is_first = !pipe.registered;
                            pipe.submitted = pipe.submitted.wrapping_add(1);
                            pipe.last_target = target_stamp;
                            pipe.last_rgen = self.fw.reset_generation();

                            let p = ComputeEncodeParams {
                                desc_low_va: work_low_va,
                                desc_fw_va: work_fw_va,
                                seq_fw_va,
                                qinfo_fw_va: qinfo_va,
                                notifier_fw_va: notifier_va,
                                fw_stamp_va,
                                stats_fw_va: self.fw.classic_compute_activity_va(),
                                descriptor_fw_va: pool.descriptor_fw,
                                counter_fw_va: pool.counter_fw,
                                its_fw_va: pool.its_fw,
                                aux_fw_va: pool.aux_fw,
                                aux_gva: pool.aux_gva,
                                context_store_gva: pool.context_store_gva,
                                pool_state_gva: pool.pool_state_gva,
                                page_list_gva: pool.page_list_gva,
                                cdm_base_va: cmd.compute.cdm_ctrl_stream_base,
                                cdm_end_va: cmd.compute.cdm_ctrl_stream_end,
                                sampler_heap_va: cmd.compute.sampler_heap,
                                sampler_count: cmd.compute.sampler_count,
                                usc_exec_base: self.usc_exec_base,
                                preempt_va: pool.preempt_gva,
                                stamp_va,
                                /* TTB1 firmware-written timestamp pointers must remain kernel-owned */
                                ts_start_va: 0,
                                ts_end_va: 0,
                                context_id: self.vm.asid(),
                                stamp_val: target_stamp,
                                event_slot: self.event_id,
                                uma_slot: pool.uma_slot,
                                compute_index: comp_idx,
                                binding_generation: self.vm.binding_generation(),
                                is_g15s: is_g15_abi,
                                ray: cmd.compute_ray,
                            };

                            // SAFETY: `cw_off + 0x3040 <= CL_WORK_TOTAL_BYTES`.
                            unsafe {
                                let w_dst =
                                    core::slice::from_raw_parts_mut(cwork.cpu.add(cw_off), 0x1000);
                                let s_dst =
                                    core::slice::from_raw_parts_mut(cwork.cpu.add(cs_off), 0x300);
                                cmd::encode_classic_compute(w_dst, Some(s_dst), &p);
                            }
                            self.vm.mark_binding_published();
                            /* Completed by the barrier before the queue-state producer below, as the
                             * render path cleans its work images and orders them with one barrier. */
                            cwork.clean_range_nodsb(cw_off, 0xc00);
                            cwork.clean_range_nodsb(cs_off, 0x300);

                            /* Optional FS -> Compute hardware barrier (waiting on VM FS user_stamp).
                             * It holds on G15S, whose FS -> compute barriers always do, when the
                             * producer render ran InitBM, or while any render on the device that
                             * runs it is in flight (stock `fs2c`, g16/engine.rs:3993-4003). */
                            let mut c_head = pipe.head;
                            if let Some((fs_user_stamp_va, fs_target, fs_ev, fs_had_initbm)) =
                                prior_render_bar
                            {
                                // SAFETY: `cb_off + 0x40 <= CL_WORK_TOTAL_BYTES`.
                                unsafe {
                                    let bd = core::slice::from_raw_parts_mut(
                                        cwork.cpu.add(cb_off),
                                        0x40,
                                    );
                                    cmd::encode_classic_barrier(
                                        bd,
                                        fs_user_stamp_va,
                                        fs_target,
                                        fs_ev,
                                        target_stamp,
                                        is_g15_abi
                                            || fs_had_initbm
                                            || self.fw.classic_initbm_in_flight(),
                                    );
                                }
                                cwork.clean_range_nodsb(cb_off, 0x40);
                                let ridx = (c_head & 0xff) as usize;
                                c_head = (c_head + 1) & 0xff;
                                // SAFETY: `CL_RING_OFF + ridx * 8` is inside `fw_scratch`.
                                unsafe {
                                    core::ptr::write_volatile(
                                        scratch.cpu.add(CL_RING_OFF + ridx * 8).cast::<u64>(),
                                        barrier_fw_va.to_le(),
                                    );
                                }
                            }

                            /* Append work FW VA, advance notifier threshold, and publish qstate.WRITE */
                            let ring_idx = (c_head & 0xff) as usize;
                            let next_head = (c_head + 1) & 0xff;
                            pipe.head = next_head;
                            // SAFETY: `CL_RING_OFF + ring_idx * 8`, `CL_THRESHOLD_OFF`, `CL_QSTATE_OFF + 0x40` lie inside `fw_scratch`.
                            unsafe {
                                core::ptr::write_volatile(
                                    scratch.cpu.add(CL_RING_OFF + ring_idx * 8).cast::<u64>(),
                                    work_fw_va.to_le(),
                                );
                                core::ptr::write_volatile(
                                    scratch.cpu.add(CL_THRESHOLD_OFF).cast::<u32>(),
                                    (stamp_val as u32).to_le(),
                                );
                                /* The work image cleans above, the ring entry and the threshold,
                                 * complete before the producer exposes them. */
                                shim::dsb_sy();
                                core::ptr::write_volatile(
                                    scratch.cpu.add(CL_QSTATE_OFF + 0x40).cast::<u32>(),
                                    next_head.to_le(),
                                );
                                shim::dsb_sy();
                            }

                            self.fw.published_or_lost(
                                self.fw.submit_classic_work(
                                    cl_room,
                                    qinfo_va,
                                    next_head as u16,
                                    self.event_id as u8,
                                    is_first,
                                ),
                                "compute doorbell refused",
                            );
                            pipe.registered = true;
                            self.fw
                                .classic_note_compute(self.vm.id, fence.clone(), classic_rt);
                            _manager_freed = match unit {
                                Some(k) => self.fw.classic_scs_bind(k, &manager, &fence),
                                None => self.fw.classic_base_bind(&manager, &fence),
                            };
                            g.computes_published = g.computes_published.max(cmd.cseq);
                            g.last_was_compute = true;
                            fence
                        } else {
                            /* The command's ticks come with its completion record (`set_kick`
                             * below), on G17P as on M5. */
                            let fw_times = g.comp_graph(comp_ch).map_or(FwTimes::None, |sc| {
                                if sc.is_m5 {
                                    FwTimes::M5Compute([0; 2])
                                } else {
                                    FwTimes::G17pCompute([0; 2])
                                }
                            });
                            /* Stock's `parent_retired` (`g17/queue/compute.rs:3355-3360`): no
                             * compute command of the channel is left in flight. */
                            let parent_retired = comp_slot.in_flight() == 0;
                            /* A dependent compute stays on the primary, which orders its
                             * own kicks. Join the last producer through the requested prefix
                             * on each other channel. Only visible kicks can run there. */
                            let mut chan_deps = [(0u32, 0u64, 0u64); COMPUTE_CHANNELS_MAX];
                            let mut chan_deps_len = 0;
                            let back = cmd.compute.prior_compute;
                            if back != 0 {
                                for (i, sib) in g.sksm_siblings.iter().enumerate() {
                                    if sib.slot.in_flight() == 0 {
                                        continue;
                                    }
                                    let ch = i + 1;
                                    let through = g.comp_log.compute_prior(cmd.cseq, back, ch);
                                    if let CompThrough::At(m) = through {
                                        if m.stamp <= sib.slot.retired_lockless() {
                                            continue;
                                        }
                                    }
                                    if let Some((q, ts)) =
                                        comp_kick_through(g.last_comp_kick[ch], through)
                                    {
                                        chan_deps[chan_deps_len] = (q, ts, DEP_COMPLETION);
                                        chan_deps_len += 1;
                                    }
                                }
                            }
                            let (fence, stamp_val) =
                                comp_slot.push_full(&mut stamp_prep, None, fw_times)?;
                            let rollback = StampRollback::new(&self.fw, &comp_slot, stamp_val);
                            /* SKSM Compute (G17P HAL200 / M5 HAL300) */
                            /* On each render pair still in flight, the FS kick of the render its
                             * `prior_render` names, or of the newest before it there. */
                            let mut comp_prior_render = [None; RENDER_PAIRS_MAX];
                            let mut through = [Through::Nothing; RENDER_PAIRS_MAX];
                            if let Some(target) = ring::render_target(cmd) {
                                /* On M5 (HAL300), cross-engine FS -> Compute MUST use class 1
                                 * (COMPLETION_DEPENDENCY), not class 2 (COMPUTE_PIPELINED_DEPENDENCY);
                                 * the G17D forms take the pipelined class (stock
                                 * g17/fw/m5/compute.rs:40-48 `explicit_dependency`). */
                                let dep_class = m5_dependency_class(self.spec.is_m5_family());
                                for (pair, (dep, at)) in comp_prior_render
                                    .iter_mut()
                                    .zip(through.iter_mut())
                                    .enumerate()
                                {
                                    if self.render_busy(&g, pair) {
                                        *at = g.render_log.through(target, pair);
                                        *dep = fs_kick_through(g.last_fs_kick[pair], *at)
                                            .map(|(fqid, fts)| (fqid, fts, dep_class));
                                    }
                                }
                            }
                            /* G17P: the render it waits for in firmware on its first pair. */
                            let producer = comp_prior_render
                                .first()
                                .copied()
                                .flatten()
                                .filter(|_| !self.spec.is_m5_family())
                                .and_then(|_| match through.first() {
                                    Some(Through::At(m)) => {
                                        self.render_stamp_slot.pending_fence(m.stamp)
                                    }
                                    _ => self.render_stamp_slot.latest_pending(),
                                });
                            let shared_comp_seq = g.comp_seq;
                            let sc: &mut SksmComputeGraph = g.comp_graph(comp_ch)?;
                            let wn_turn = match (wn.take(), wn_share.take()) {
                                (Some(claim), _) => WnTurn::Own(claim),
                                (None, Some(share)) => WnTurn::Shared(share),
                                (None, None) => return Err(ENODEV),
                            };
                            let sk_room = room.as_mut().ok_or(ENODEV)?;
                            let is_m5 = sc.is_m5;
                            let SksmPolicy {
                                prio,
                                policy,
                                qos_class,
                                qos_share,
                            } = self.policy;
                            let qos_slot = sc.ctx.qos_id();
                            let scheduler_va = sc.ctx.scheduler_va();

                            let is_first = sc.submitted == 0;
                            let kick_count =
                                compute_kick_count(is_m5, shared_comp_seq, sc.submitted);
                            let dslot = (sc.submitted as usize) % sc.desc_slots;
                            let rslot = (sc.submitted as usize) % SKSM_COMP_REC_SLOTS;
                            /* Nothing below fails: the work is published. The kick timestamp is taken
                             * only now, so a failed attempt never leaves a gap in the chain. */
                            rollback.commit();
                            if replay.is_some() {
                                if let Some(r) =
                                    head.as_mut().and_then(|h| h.replay.get_mut(h.next))
                                {
                                    r.parked.timestamps = comp_slot
                                        .attach_timestamps(stamp_val, r.parked.timestamps.take());
                                }
                            } else if cmd.has_timestamps {
                                let src = match head.as_mut() {
                                    Some(h) => &mut h.ts_writes,
                                    None => prepared_ts,
                                };
                                if let Some(i) = src.iter().position(|(c, _)| *c == cmd.end_cons) {
                                    let (_, w) = src.swap_remove(i);
                                    if let Some(w) =
                                        comp_slot.attach_timestamps(stamp_val, Some(w))
                                    {
                                        let _ = src.push_within_capacity((cmd.end_cons, w));
                                    }
                                }
                            }
                            /* One completion, the compute command, on a WorkNode it may share. */
                            let (wn_held, wn_kicks) = wn_turn.commit(
                                &comp_slot,
                                stamp_val,
                                sc.ctx.cpu(),
                                prep_rgen,
                                cmd.has_timestamps,
                                COMPUTE_WN_KICKS,
                            );
                            let (wn_word, wn_idx) = (wn_held.word, wn_held.idx);
                            compute_wn[comp_ch].open = Some(wn_held);
                            let cfg_update = !is_m5 && (is_first || sc.needs_reconfig);
                            let emit_cfg = cfg_update || (!is_m5 && sc.needs_steady_cfg);
                            sc.needs_reconfig = false;
                            sc.needs_steady_cfg = cfg_update;
                            let (prev_ts, kick_ts) = self.fw.qid_next_ts(comp_qid);
                            comp_slot.set_kick(stamp_val, kick_ts);
                            comp_slot.set_ray(
                                stamp_val,
                                long,
                                !is_m5 && cmd.compute_ray.gen1.enabled(),
                            );
                            let parent_ts = sc.kick_parent.take(prev_ts);
                            /* A kick without a parent, or whose parent has retired, pipelines on
                             * it (stock `parent_dependency`, `g17/fw/m5/compute.rs:54-60`). */
                            let parent_pipelined = parent_ts == 0 || parent_retired;
                            sc.submitted = sc.submitted.wrapping_add(1);
                            sc.pool_used = true;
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
                            /* G17P / T6040: the words a restart reads to tell whether it ran. */
                            if !is_m5 {
                                comp_slot.set_ticks(stamp_val, ticks_cpu.cast_const().cast());
                            }
                            let target_stamp = (stamp_val as u32).wrapping_mul(0x100);
                            sc.last_target_stamp = Some(target_stamp);
                            let support_va = sc.support.gpu_va;

                            /* Freshly initialize this retired WriteCombined WorkNode (0xc8 B only,
                             * preserving the firmware-owned [0xc8..0x100) stride tail) & counters. */
                            // SAFETY: the context object is 48 KiB WriteCombined, `wn_idx < 63`, `fl_state + 0` is coherent.
                            unsafe {
                                publish_sksm_work_node_wc(
                                    sc.ctx.cpu(),
                                    sc.ctx.va(),
                                    wn_idx,
                                    wn_word,
                                    COMPUTE_WN_KICKS,
                                    wn_kicks,
                                );

                                let fp = sc.fl_state.cpu.cast::<u64>();
                                let fv = u64::from_le(core::ptr::read_volatile(fp)).wrapping_add(1);
                                core::ptr::write_volatile(fp, fv.to_le());
                            }

                            let matrix_ops = is_m5
                                && (cmd.compute.compute_flags
                                    & uapi::drm_aurora_compute_flags_DRM_AURORA_COMPUTE_USES_MATRIX)
                                    != 0;
                            let board = is_m5.then(crate::chip::m5_board);
                            let cargs = SksmComputeArgs {
                                desc_low_va,
                                preempt_gva: sc.preempt_gva,
                                operand_gva: sc.operand_gva,
                                usage_gva: sc.usage_gva,
                                usage_fw_va: sc.usage.gpu_va,
                                cdm_base_va: cmd.compute.cdm_ctrl_stream_base,
                                /* Decode checked `end > base`, both 4-byte aligned. */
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
                                /* TTB1 firmware-written timestamp pointers must remain kernel-owned */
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
                                } else if board.is_some_and(|b| b.j813_forms) {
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
                                g17d: board.is_some_and(|b| b.g17d_forms),
                                j813_forms: board.is_some_and(|b| b.j813_forms),
                                g17p_regs: board.is_some_and(|b| b.g17p_regs),
                                common26_tail: board.is_some_and(|b| b.common26_graph),
                                ray: cmd.compute_ray,
                            };

                            let is_v26b123 = sc.is_v26b123;
                            // SAFETY: `desc_off + 0x1000 <= descriptors.size`.
                            let mcache_count = unsafe {
                                let dst = core::slice::from_raw_parts_mut(
                                    sc.descriptors.cpu.add(desc_off),
                                    0x1000,
                                );
                                if is_m5 {
                                    cmd::encode_sksm_compute_m5(dst, &cargs);
                                    None
                                } else if is_v26b123 {
                                    cmd::encode_sksm_compute_v25f84(dst, &cargs);
                                    None
                                } else {
                                    cmd::encode_sksm_compute_g17p(dst, &cargs);
                                    if cmd.attachments.count != 0 {
                                        cmd::write_sksm_compute_mcache_g17p(
                                            dst,
                                            self.vm.asid(),
                                            &cmd.attachments.ranges[..cmd.attachments.count],
                                        )
                                    } else {
                                        None
                                    }
                                }
                            };
                            /* Ordered by the publish below, as stock edits its descriptor in
                             * place (g17/queue/compute.rs:3497-3499). */

                            /* Write 0x200-byte KickEntry at kick_ring[kick_ts & 0xff] */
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
                                true,
                                comp_ch,
                                own_qid,
                                &mut comp_deps[comp_deps_len..],
                            );
                            comp_deps_len += fw_taken;
                            let ke_off = kick_entry_off(kick_ts);
                            let j813 = is_m5 && crate::chip::m5_board().j813_forms;
                            let g17p_regs = is_m5 && crate::chip::m5_board().g17p_regs;
                            // SAFETY: `ke_off + 0x200 <= 0x20000`.
                            unsafe {
                                let ke = core::slice::from_raw_parts_mut(
                                    sc.kick_ring.cpu.add(ke_off),
                                    0x200,
                                );
                                let deps = &comp_deps[..comp_deps_len];
                                let queue_va = sc.graph.gpu_va;
                                let asid = self.vm.asid();
                                let scs = cmd.compute_ray.scratch();
                                if is_v26b123 {
                                    cmd::encode_sksm_kick_entry_v25f84(
                                        ke,
                                        comp_qid,
                                        prio,
                                        kick_ts,
                                        parent_ts,
                                        deps,
                                        desc_fw_va,
                                        desc_low_va,
                                        queue_va,
                                        qos_slot,
                                        asid,
                                        scs,
                                    );
                                } else {
                                    cmd::encode_sksm_kick_entry(
                                        ke,
                                        comp_qid,
                                        prio,
                                        kick_ts,
                                        parent_ts,
                                        parent_pipelined,
                                        deps,
                                        desc_fw_va,
                                        desc_low_va,
                                        queue_va,
                                        qos_slot,
                                        asid,
                                        is_m5,
                                        is_m5 && crate::chip::m5_board().g17d_forms,
                                        j813,
                                        g17p_regs,
                                        matrix_ops,
                                        scs,
                                    );
                                }
                                if let Some(count) = mcache_count {
                                    cmd::set_sksm_kick_entry_mcache(
                                        ke,
                                        desc_low_va + cmd::G17P_MCACHE_OFFSET as u64,
                                        count,
                                    );
                                }
                            }

                            /* Write QueueConfig (only when needed) & Announce/Notification records */
                            // SAFETY: `rec_off + 0x840 <= records.size`; `ticks_cpu` has 0x10
                            // bytes; `cfg_cpu` has `SKSM_QUEUE_CONFIG_BYTES` (`cfg_record`).
                            unsafe {
                                let rbase = sc.records.cpu.add(rec_off);
                                /* No ticks until this command's are written (`FwTimes`); the
                                 * publish below orders the stores. */
                                core::ptr::write_bytes(ticks_cpu, 0, 0x10);
                                if is_m5 || emit_cfg {
                                    let cfg = core::slice::from_raw_parts_mut(
                                        cfg_cpu,
                                        SKSM_QUEUE_CONFIG_BYTES,
                                    );
                                    cmd::encode_sksm_queue_config(
                                        cfg,
                                        sc.kick_gva,
                                        sc.kick_ring.gpu_va,
                                        comp_qid,
                                        !is_m5 && is_first,
                                        prio,
                                        2, /* Compute */
                                        policy,
                                        self.vm.asid(),
                                        sc.fl_ctrl.gpu_va,
                                        sc.fl_gen,
                                        sc.fl_slot,
                                        scheduler_va,
                                        qos_slot,
                                        is_m5 || cfg_update,
                                        sc.owner_pid,
                                        0,
                                        u64::MAX,
                                        u32::MAX,
                                        u32::MAX,
                                        (is_m5 && is_first).then_some(prev_ts),
                                        is_m5 || cfg_update,
                                    );
                                }
                                let ann = core::slice::from_raw_parts_mut(rbase.add(0x800), 0x40);
                                if is_m5 && !j813 {
                                    cmd::encode_sksm_kick_predecessor(ann, comp_qid, kick_ts);
                                } else {
                                    cmd::encode_sksm_kick_announce(ann, comp_qid, prio, 2, kick_ts);
                                    if !is_m5 && is_first {
                                        /* Names the same parent as the kick entry, as stock's
                                         * `KickPredecessor` does. */
                                        let pred =
                                            core::slice::from_raw_parts_mut(rbase.add(0x400), 0x40);
                                        cmd::encode_sksm_kick_predecessor(
                                            pred, comp_qid, parent_ts,
                                        );
                                    }
                                }
                            }

                            if !is_m5 {
                                if is_first {
                                    /* G17P 26A428 (PoweredRenderPairs): firmware registers compute queues from
                                     * QueueConfig(install=true) in the item ring — NEVER touch KSM MMIO here. */
                                    self.fw.activate_sksm_compute();
                                }
                                if let Some(ref ch) = sc.context_high {
                                    // SAFETY: `ch.cpu` is 128 KiB coherent DMA memory.
                                    unsafe {
                                        if is_first {
                                            let ci = core::slice::from_raw_parts_mut(
                                                ch.cpu.add(0x200),
                                                0x200,
                                            );
                                            cmd::encode_sksm_queue_context_item(
                                                ci,
                                                desc_fw_va,
                                                sc.graph.gpu_va,
                                                comp_qid,
                                            );
                                            ch.clean_range(0x200, 0x200);
                                        } else {
                                            core::ptr::write_volatile(
                                                ch.cpu.add(0x210).cast::<u64>(),
                                                desc_fw_va.to_le(),
                                            );
                                            ch.clean_range(0x200, 64);
                                        }
                                    }
                                }
                            }
                            self.fw.sksm_qos_publish(
                                &comp_slot,
                                stamp_val,
                                &[QosOwner {
                                    qid: comp_qid as u8,
                                    qos: qos_slot as u8,
                                    dm: 2,
                                }],
                                scheduler_va,
                                qos_class,
                                qos_share,
                            );
                            if !is_m5 {
                                if is_v26b123 && sc.registered != Some(prio) {
                                    self.register_mailbox(
                                        comp_qid,
                                        sc.kick_gva,
                                        2,
                                        prio,
                                        "compute KSM mailbox register refused",
                                    );
                                    sc.registered = Some(prio);
                                }
                                sc.append_item(desc_fw_va);
                            }
                            if is_m5 || emit_cfg {
                                sc.append_item(cfg_va);
                            }
                            if j813 {
                                sc.append_item(desc_fw_va);
                            }
                            sc.append_item(ann_va);
                            if !is_m5 && is_first {
                                sc.append_item(pred_va);
                            }
                            sc.publish_item_prod();
                            sc.rec_item_end[rslot] = Some(sc.item_prod);
                            sc.desc_item_end[dslot] = Some(sc.item_prod);
                            /* Only the first non-M5 (or J813 mailbox) kick of this class opens its ring. */
                            let mbox_open = !is_m5 || j813;
                            let ring = if mbox_open { 1u8 << prio } else { 0 };
                            let first_on_ring = mbox_open && sc.started & ring == 0;
                            if mbox_open {
                                sc.started |= ring;
                            }
                            self.fw.submit_sksm_work_slot(
                                sk_room,
                                sc.graph.gpu_va,
                                comp_qid,
                                sc.item_prod as u16,
                                first_on_ring,
                            );
                            if !is_m5 {
                                self.fw.published_or_lost(
                                    self.fw.ring_sksm_mailbox_doorbell(2, prio),
                                    "compute doorbell refused",
                                );
                            } else {
                                if !j813 {
                                    self.fw.published_or_lost(
                                        self.fw.sksm_submit_m5_compute(
                                            comp_qid,
                                            sc.kick_gva,
                                            prio,
                                            is_first,
                                            true,
                                        ),
                                        "M5 compute host port refused",
                                    );
                                    self.fw.note_m5_submission_history(1);
                                }
                                /* Everything above is published. The doorbell waits for the
                                 * batch's next command, compute or render, while firmware runs
                                 * this channel's earlier kicks. Otherwise it,
                                 * and any held back before it, rings now. */
                                db.publish(
                                    DoorbellKey {
                                        compute: true,
                                        dm: 2,
                                        prio,
                                    },
                                    !j813
                                        && may_defer_doorbell(
                                            is_m5,
                                            !parent_retired,
                                            cmds.get(ci + 1),
                                            drained,
                                        ),
                                );
                            }
                            g.last_comp_kick[comp_ch] = Some((comp_qid, kick_ts));
                            g.published_compute(
                                cmd,
                                ComputeMark {
                                    seq: cmd.cseq,
                                    kick: kick_ts,
                                    stamp: stamp_val,
                                    ch: comp_ch as u8,
                                },
                            );
                            if !is_m5 {
                                /* Retain the actual foreign/render producer AND any omitted
                                 * same-QID compute producer so retirement and G17P restart replay
                                 * propagate errors from either fence without dropping them. */
                                let mut retained_producers: [Option<Fence>; 2] = [None, None];
                                if let Some(p) = producer {
                                    self.render_stamp_slot.note_firmware_consumer(&p);
                                    comp_slot.set_producer(stamp_val, &p);
                                    retained_producers[0] = Some(p);
                                } else if let Some(pf) = fw_waits.first_foreign_fence(Some(comp_qid))
                                {
                                    comp_slot.set_producer(stamp_val, &pf);
                                    retained_producers[0] = Some(pf);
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
                            /* Another queue of the VM may wait for this command in firmware on
                             * G17P HAL200 and on M5 once its stream ends with the memory-scoped
                             * flush (stock `source_eligibility`, g17/sync_input.rs:634-658). Tag
                             * whether host-written timestamps are pending on this slot; adopted
                             * foreign timestamp writers are carried directly in this queue's
                             * visible output fences (`OutFence`) so downstream queues and CPU
                             * waiters always wait on the actual writer until `write_hardirq()`
                             * completes. A render of its own queue waits in firmware either way. */
                            let visible = cmd.compute.compute_flags
                            & uapi::drm_aurora_compute_flags_DRM_AURORA_COMPUTE_VISIBLE_COMPLETION
                                != 0;
                            let visible_ok = !self.spec.compute_visible_completion() || visible;
                            g.comp_visibility[comp_ch].publish(stamp_val, visible_ok);
                            if self.spec.firmware_cross_waits() && visible_ok {
                                fence::export_source(
                                    &fence,
                                    FwSource {
                                        qid: comp_qid,
                                        ts: kick_ts,
                                        render: false,
                                        vm: self.vm.id,
                                        gen: prep_rgen,
                                        has_host_ts: comp_slot.host_timestamps_pending(),
                                    },
                                );
                            }
                            if cmd.has_timestamps {
                                g.pending_comp_ts = true;
                            }
                            g.last_was_compute = true;
                            fence
                        }
                    } else if self.spec.is_classic() {
                        let comp_bar = if self.stamp_slot.in_flight() > 0 {
                            g.classic_comp.as_ref().and_then(|cp| {
                                if cp.submitted > 0 {
                                    Some((
                                        cp.fw_scratch.gpu_va + CL_USER_STAMP_OFF as u64,
                                        cp.last_target,
                                        cp.event_id,
                                    ))
                                } else {
                                    None
                                }
                            })
                        } else {
                            None
                        };
                        let (mut rp_guard, prepared_rgen) = classic_render.take().ok_or(ENODEV)?;
                        let fs_room = room.as_mut().ok_or(ENODEV)?;
                        let ta_room = room2.as_mut().ok_or(ENODEV)?;
                        let st = (*rp_guard).as_mut().ok_or(ENODEV)?;
                        let render_in_flight = st.stamp_slot.in_flight() > 0;
                        let rslot = (st.pipe.submitted as usize) % CLASSIC_RENDER_SLOTS;

                        /* Firmware writes the pass's ticks into its scene. */
                        let fw_times = st
                            .pipe
                            .pool
                            .as_deref()
                            .map_or(FwTimes::None, |rp| rp.pass_ticks(rslot));
                        let (fence, stamp_val) =
                            st.stamp_slot.push_full(&mut stamp_prep, None, fw_times)?;
                        let rollback = StampRollback::new(&self.fw, &st.stamp_slot, stamp_val);
                        /* On the VM's SCS-capable allocator with stage scratch in the KICK; a new
                         * InitBM epoch when the pair's last render was of the other kind (it
                         * drained, above). */
                        let want_scs = render_scs.needed != 0;
                        let mode_changed = st.pipe.scs_mode != want_scs;
                        let mut scs_guard = self.vm.lock_classic_scs_render();
                        let scs_alloc = if want_scs {
                            Some(&mut **(*scs_guard).as_mut().ok_or(ENODEV)?)
                        } else {
                            None
                        };
                        let scs_page = scs_alloc.as_deref().map(Vm::classic_scs_render_page);
                        let (acq, reset_changed) = Vm::classic_render_acquire(
                            st.pipe.pool.as_deref().ok_or(ENODEV)?,
                            self.vm.id,
                            rslot,
                            prepared_rgen,
                            mode_changed,
                            scs_alloc,
                        );
                        drop(scs_guard);
                        st.pipe.scs_mode = want_scs;
                        st.stamp_slot.set_ray(stamp_val, long, false);
                        rollback.commit();
                        if cmd.has_timestamps && replay.is_none() {
                            let src = match head.as_mut() {
                                Some(h) => &mut h.ts_writes,
                                None => prepared_ts,
                            };
                            if let Some(i) = src.iter().position(|(c, _)| *c == cmd.end_cons) {
                                let (_, w) = src.swap_remove(i);
                                if let Some(w) =
                                    st.stamp_slot.attach_timestamps(stamp_val, Some(w))
                                {
                                    let _ = src.push_within_capacity((cmd.end_cons, w));
                                }
                            }
                        }
                        st.last_render_had_initbm = acq.init_buffer;
                        if acq.init_buffer {
                            st.stamp_slot
                                .note_initbm(stamp_val, self.fw.classic_initbm_live());
                        }
                        /* Stock's cross-engine barrier type: Stamp unless the producer, the
                         * consumer or any live render on the device runs InitBM
                         * (`cross_engine_barrier_type`, g16/engine.rs:150-168, 4364-4371). */
                        let initbm_live = self.fw.classic_initbm_in_flight();
                        let geo = ClassicGeometry::new(
                            &cmd.render,
                            acq.heap_gva,
                            self.num_clusters,
                            self.spec.gpu_gen,
                        );
                        let pipe: &mut crate::fw::ClassicRenderPipe = &mut st.pipe;
                        if reset_changed {
                            pipe.slot_target = [0; CLASSIC_RENDER_SLOTS];
                        }
                        let rg = &pipe.rgraph;
                        let rw = &pipe.rwork;
                        let mark = RenderMark {
                            seq: cmd.rseq,
                            pair: 0,
                            kick: stamp_val,
                            stamp: u64::from(pipe.pair_id),
                            initbm: acq.init_buffer,
                        };
                        let target_stamp = mark.classic_target();
                        let is_first_r = !pipe.registered;
                        let prev_submitted = pipe.submitted;
                        let prev_fs_target = pipe.last_target;
                        let draw_uuid = self.fw.classic_next_draw_uuid();
                        pipe.submitted = pipe.submitted.wrapping_add(1);
                        pipe.last_target = target_stamp;
                        pipe.last_rgen = prepared_rgen;
                        g.published_render(cmd, mark);

                        let rw_off = rslot * CL_R_WORK_SLOT_STRIDE;
                        let ta_work_off = rw_off;
                        let ta_seq_off = rw_off + 0x2000;
                        let ta_bar_off = rw_off + 0x3000; /* per-slot isolated Compute->TA barrier */
                        let fs_work_off = rw_off + 0x4000;
                        let fs_seq_off = rw_off + 0x6000;
                        let fs_bar_off = rw_off + 0x7000; /* per-slot isolated Compute->FS barrier */

                        let rbase = rg.gpu_va;
                        let ta_qinfo_va = rbase + CL_R_TA_QINFO_OFF as u64;
                        let fs_qinfo_va = rbase + CL_R_FS_QINFO_OFF as u64;
                        let rrefs = ClassicRenderRefs {
                            ta_notifier: rbase + CL_R_TA_NOTIFIER_OFF as u64,
                            fs_notifier: rbase + CL_R_FS_NOTIFIER_OFF as u64,
                            qinfo: [ta_qinfo_va, fs_qinfo_va],
                            user_stamp: [
                                rbase + CL_R_TA_USER_STAMP_OFF as u64,
                                rbase + CL_R_FS_USER_STAMP_OFF as u64,
                            ],
                            fw_stamp: [
                                rbase + CL_R_TA_FW_STAMP_OFF as u64,
                                rbase + CL_R_FS_FW_STAMP_OFF as u64,
                            ],
                            uma_mgr: acq.uma_mgr_fw,
                            uma_aux: acq.uma_aux_fw,
                            uma_gpu: acq.uma_gpu,
                            pb_mgr: acq.pb_mgr_fw,
                            pb_init_blocks: acq.pb_init_blocks,
                            parameter_id: acq.parameter_id,
                            activity: [
                                self.fw.classic_ta_activity_va(),
                                self.fw.classic_fs_activity_va(),
                            ],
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
                            fs_work_gva: pipe.rwork_gva + fs_work_off as u64,
                            ta_seq: rw.gpu_va + ta_seq_off as u64,
                            fs_seq: rw.gpu_va + fs_seq_off as u64,
                            scene: acq.scene_fw,
                            tpc_gva: acq.tpc_gva,
                            tpc_fw: acq.tpc_fw,
                            tilemap_gva: acq.tilemap_gva,
                            heap_gva: acq.heap_gva,
                            scene_user_gva: acq.scene_user_gva,
                            scene_list_gva: acq.scene_list_gva,
                            scratch_fw: acq.scratch_fw,
                            pre_gva: acq.pre_gva,
                            aux_gva: acq.aux_gva,
                        };

                        // SAFETY: `acq.scene_cpu` is 16 KiB; `rw_off + 0x8000 <= CL_R_WORK_TOTAL_BYTES`.
                        unsafe {
                            let sc = core::slice::from_raw_parts_mut(acq.scene_cpu, 0x800);
                            cmd::encode_classic_scene(
                                sc,
                                &rrefs,
                                &prefs,
                                self.vm.asid(),
                                target_stamp,
                                acq.init_buffer,
                            );

                            let ta_w =
                                core::slice::from_raw_parts_mut(rw.cpu.add(ta_work_off), 0x940);
                            let ta_s =
                                core::slice::from_raw_parts_mut(rw.cpu.add(ta_seq_off), 0x300);
                            let fs_w =
                                core::slice::from_raw_parts_mut(rw.cpu.add(fs_work_off), 0xca0);
                            let fs_s =
                                core::slice::from_raw_parts_mut(rw.cpu.add(fs_seq_off), 0x380);
                            cmd::encode_classic_ta_v26(
                                ta_w,
                                ta_s,
                                is_g15_abi,
                                &rrefs,
                                &prefs,
                                &cmd.render,
                                &geo,
                                self.vm.asid(),
                                target_stamp,
                                &cmd.render_ray[0],
                            );
                            cmd::encode_classic_fs_v26(
                                fs_w,
                                fs_s,
                                is_g15_abi,
                                &rrefs,
                                &prefs,
                                &cmd.render,
                                &geo,
                                self.vm.asid(),
                                target_stamp,
                                &cmd.render_ray[1],
                            );
                            cmd::encode_classic_fs_attachments(
                                fs_s,
                                is_g15_abi,
                                cmd.attachments
                                    .ranges
                                    .get(..cmd.attachments.count)
                                    .unwrap_or(&[]),
                            );
                        }
                        rw.clean_range_nodsb(ta_work_off, 0x940);
                        rw.clean_range_nodsb(ta_seq_off, 0x300);
                        rw.clean_range_nodsb(fs_work_off, 0xca0);
                        rw.clean_range_nodsb(fs_seq_off, 0x380);
                        shim::dsb_sy();
                        self.vm.mark_binding_published();

                        /* Push TA ring entries:
                         * [Compute->TA hold barrier before InitBM if active], [InitBM],
                         * [optional FS->TA barrier], [optional Compute->TA barrier], ta_work */
                        let (ta_comp_t, frag_comp_t) = ring::render_compute_targets(cmd);
                        let mut ta_head = pipe.ta_head;
                        let mut ta_waited_compute = false;
                        if acq.init_buffer && (ta_comp_t.is_some() || is_g15_abi) {
                            if let Some((comp_user_stamp_va, comp_target, comp_ev)) = comp_bar {
                                let ta_comp_bar_off = ta_bar_off + 0x40;
                                // SAFETY: `ta_comp_bar_off + 0x40 <= CL_R_WORK_TOTAL_BYTES`.
                                unsafe {
                                    let bd = core::slice::from_raw_parts_mut(
                                        rw.cpu.add(ta_comp_bar_off),
                                        0x40,
                                    );
                                    cmd::encode_classic_barrier(
                                        bd,
                                        comp_user_stamp_va,
                                        comp_target,
                                        comp_ev,
                                        target_stamp,
                                        true,
                                    );
                                }
                                rw.clean_range_nodsb(ta_comp_bar_off, 0x40);
                                let idx = (ta_head & 0xff) as usize;
                                ta_head = (ta_head + 1) & 0xff;
                                // SAFETY: inside `CL_R_TA_RING_OFF`.
                                unsafe {
                                    core::ptr::write_volatile(
                                        rg.cpu.add(CL_R_TA_RING_OFF + idx * 8).cast::<u64>(),
                                        (rw.gpu_va + ta_comp_bar_off as u64).to_le(),
                                    );
                                }
                                ta_waited_compute = true;
                            }
                        }
                        if acq.init_buffer {
                            let idx = (ta_head & 0xff) as usize;
                            ta_head = (ta_head + 1) & 0xff;
                            // SAFETY: inside `CL_R_TA_RING_OFF` (256 x 8 B).
                            unsafe {
                                core::ptr::write_volatile(
                                    rg.cpu.add(CL_R_TA_RING_OFF + idx * 8).cast::<u64>(),
                                    (acq.scene_fw + 0x300).to_le(),
                                );
                            }
                        }
                        if !acq.init_buffer
                            && render_in_flight
                            && cmd.render.ta_prior_render != 0
                            && prev_submitted > 0
                            && prev_fs_target != 0
                        {
                            // SAFETY: `ta_bar_off + 0x40 <= CL_R_WORK_TOTAL_BYTES`.
                            unsafe {
                                let bd =
                                    core::slice::from_raw_parts_mut(rw.cpu.add(ta_bar_off), 0x40);
                                cmd::encode_classic_barrier(
                                    bd,
                                    rrefs.fw_stamp[1],
                                    prev_fs_target,
                                    pipe.fs_event_id,
                                    target_stamp,
                                    initbm_live,
                                );
                            }
                            rw.clean_range_nodsb(ta_bar_off, 0x40);
                            let idx = (ta_head & 0xff) as usize;
                            ta_head = (ta_head + 1) & 0xff;
                            // SAFETY: inside `CL_R_TA_RING_OFF`.
                            unsafe {
                                core::ptr::write_volatile(
                                    rg.cpu.add(CL_R_TA_RING_OFF + idx * 8).cast::<u64>(),
                                    (rw.gpu_va + ta_bar_off as u64).to_le(),
                                );
                            }
                        }
                        if !ta_waited_compute && ta_comp_t.is_some() {
                            if let Some((comp_user_stamp_va, comp_target, comp_ev)) = comp_bar {
                                let ta_comp_bar_off = ta_bar_off + 0x40;
                                // SAFETY: `ta_comp_bar_off + 0x40 <= CL_R_WORK_TOTAL_BYTES`.
                                unsafe {
                                    let bd = core::slice::from_raw_parts_mut(
                                        rw.cpu.add(ta_comp_bar_off),
                                        0x40,
                                    );
                                    cmd::encode_classic_barrier(
                                        bd,
                                        comp_user_stamp_va,
                                        comp_target,
                                        comp_ev,
                                        target_stamp,
                                        acq.init_buffer || initbm_live,
                                    );
                                }
                                rw.clean_range_nodsb(ta_comp_bar_off, 0x40);
                                let idx = (ta_head & 0xff) as usize;
                                ta_head = (ta_head + 1) & 0xff;
                                // SAFETY: inside `CL_R_TA_RING_OFF`.
                                unsafe {
                                    core::ptr::write_volatile(
                                        rg.cpu.add(CL_R_TA_RING_OFF + idx * 8).cast::<u64>(),
                                        (rw.gpu_va + ta_comp_bar_off as u64).to_le(),
                                    );
                                }
                                ta_waited_compute = true;
                            }
                        }
                        let ta_idx = (ta_head & 0xff) as usize;
                        ta_head = (ta_head + 1) & 0xff;
                        pipe.ta_head = ta_head;
                        // SAFETY: inside `CL_R_TA_RING_OFF`, `CL_R_THRESHOLD_OFF`, & `CL_R_TA_QSTATE_OFF`.
                        unsafe {
                            core::ptr::write_volatile(
                                rg.cpu.add(CL_R_TA_RING_OFF + ta_idx * 8).cast::<u64>(),
                                prefs.ta_work.to_le(),
                            );
                            /* Advance both TA & FS notifier thresholds to this pair's dense draw ordinal
                             * before publishing TA/FS producers (matches g16::engine). */
                            core::ptr::write_volatile(
                                rg.cpu.add(CL_R_THRESHOLD_OFF).cast::<u32>(),
                                (stamp_val as u32).to_le(),
                            );
                            core::ptr::write_volatile(
                                rg.cpu.add(CL_R_THRESHOLD_OFF + 8).cast::<u32>(),
                                (stamp_val as u32).to_le(),
                            );
                            shim::dsb_sy();
                            core::ptr::write_volatile(
                                rg.cpu.add(CL_R_TA_QSTATE_OFF + 0x40).cast::<u32>(),
                                ta_head.to_le(),
                            );
                            shim::dsb_sy();
                        }

                        /* Push FS ring entries: [optional Compute->FS barrier FIRST], own-TA barrier
                         * (scene + 0x340), fs_work (matches g16::engine::submit_render). */
                        let mut fs_head = pipe.fs_head;
                        if frag_comp_t.is_some() && !ta_waited_compute {
                            if let Some((comp_user_stamp_va, comp_target, comp_ev)) = comp_bar {
                                // SAFETY: `fs_bar_off + 0x40 <= CL_R_WORK_TOTAL_BYTES`.
                                unsafe {
                                    let bd = core::slice::from_raw_parts_mut(
                                        rw.cpu.add(fs_bar_off),
                                        0x40,
                                    );
                                    cmd::encode_classic_barrier(
                                        bd,
                                        comp_user_stamp_va,
                                        comp_target,
                                        comp_ev,
                                        target_stamp,
                                        acq.init_buffer || initbm_live,
                                    );
                                }
                                rw.clean_range_nodsb(fs_bar_off, 0x40);
                                let idx = (fs_head & 0xff) as usize;
                                fs_head = (fs_head + 1) & 0xff;
                                // SAFETY: inside `CL_R_FS_RING_OFF`.
                                unsafe {
                                    core::ptr::write_volatile(
                                        rg.cpu.add(CL_R_FS_RING_OFF + idx * 8).cast::<u64>(),
                                        (rw.gpu_va + fs_bar_off as u64).to_le(),
                                    );
                                }
                            }
                        }
                        {
                            let idx = (fs_head & 0xff) as usize;
                            fs_head = (fs_head + 1) & 0xff;
                            // SAFETY: inside `CL_R_FS_RING_OFF`.
                            unsafe {
                                core::ptr::write_volatile(
                                    rg.cpu.add(CL_R_FS_RING_OFF + idx * 8).cast::<u64>(),
                                    (acq.scene_fw + 0x340).to_le(),
                                );
                            }
                        }
                        let fs_idx = (fs_head & 0xff) as usize;
                        fs_head = (fs_head + 1) & 0xff;
                        pipe.fs_head = fs_head;
                        // SAFETY: inside `CL_R_FS_RING_OFF` & `CL_R_FS_QSTATE_OFF`.
                        unsafe {
                            core::ptr::write_volatile(
                                rg.cpu.add(CL_R_FS_RING_OFF + fs_idx * 8).cast::<u64>(),
                                prefs.fs_work.to_le(),
                            );
                            shim::dsb_sy();
                            core::ptr::write_volatile(
                                rg.cpu.add(CL_R_FS_QSTATE_OFF + 0x40).cast::<u32>(),
                                fs_head.to_le(),
                            );
                            shim::dsb_sy();
                        }

                        /* Ring FS channel before TA channel so FS barrier is armed before TA starts */
                        self.fw.published_or_lost(
                            self.fw.submit_classic_work(
                                fs_room,
                                fs_qinfo_va,
                                fs_head as u16,
                                pipe.fs_event_id as u8,
                                is_first_r,
                            ),
                            "FS doorbell refused",
                        );
                        self.fw.published_or_lost(
                            self.fw.submit_classic_work(
                                ta_room,
                                ta_qinfo_va,
                                ta_head as u16,
                                pipe.ta_event_id as u8,
                                is_first_r,
                            ),
                            "TA doorbell refused",
                        );
                        pipe.slot_target[rslot] = target_stamp;
                        pipe.slot_ta_head[rslot] = ta_head;
                        pipe.slot_fs_head[rslot] = fs_head;
                        pipe.registered = true;
                        if let Some(page) = scs_page.as_ref() {
                            _manager_freed = pipe.scs_bound.bind(page, &fence);
                        }
                        /* A stop the sweep of which missed this push (see below). */
                        if !self.fw.is_healthy() {
                            st.stamp_slot.abort_all(EIO);
                        }
                        drop(rp_guard);
                        self.fw.classic_note_render(
                            self.vm.id,
                            fence.clone(),
                            cmd.render.render_flags
                                & uapi::drm_aurora_render_flags_DRM_AURORA_RENDER_MESH_OUTPUT
                                != 0,
                            acq.init_buffer,
                        );
                        g.last_was_compute = false;
                        fence
                    } else {
                        /* SKSM Render (G17P HAL200 & M5 HAL300); the pre-check took the graph. */
                        /* Firmware writes the pass's ticks into its record (`ts_va`). */
                        let fw_times = g.render_graph(rend_pair).map_or(FwTimes::None, |sr| {
                            let rslot = (sr.submitted as usize) % SKSM_RENDER_REC_SLOTS;
                            let at = rslot * SKSM_RENDER_REC_STRIDE + SKSM_REC_TS_OFF;
                            // SAFETY: `at + 0x20 <= records.size`.
                            let p = unsafe { sr.records.cpu.add(at) }.cast::<u64>();
                            if sr.is_m5 {
                                FwTimes::M5Render(p)
                            } else {
                                FwTimes::G17pRender(p)
                            }
                        });
                        /* Whether the pair had renders in flight before this one: an M5 doorbell
                         * is held back only for a busy pair (`may_defer_doorbell`), and G17P uses
                         * the pre-push depth for adaptive TA notification (`ta_notify_for_depth`). */
                        let rend_in_flight = rend_slot.in_flight();
                        let rend_busy = rend_in_flight > 0;
                        let batch_renders = cmds
                            .iter()
                            .filter(|c| {
                                c.pkt_type
                                    == uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER as u16
                            })
                            .count()
                            .min(u16::MAX as usize) as u16;
                        let render_backlog = g.backlog[LANE_RENDER].len();
                        let (fence, stamp_val) =
                            rend_slot.push_full(&mut stamp_prep, None, fw_times)?;
                        let rollback = StampRollback::new(&self.fw, &rend_slot, stamp_val);
                        /* The newest kick of each compute channel still in flight. */
                        let mut prior_comp_kicks = [None; COMPUTE_CHANNELS_MAX];
                        if self.stamp_slot.in_flight() > 0 {
                            prior_comp_kicks[0] = g.last_comp_kick[0];
                        }
                        for (ch, sib) in g.sksm_siblings.iter().enumerate() {
                            if sib.slot.in_flight() > 0 {
                                prior_comp_kicks[ch + 1] = g.last_comp_kick[ch + 1];
                            }
                        }
                        /* G17P: the compute command it waits for in firmware on channel 0. */
                        let (ta_comp_target, frag_comp_target) = ring::render_compute_targets(cmd);
                        let producer = (!self.spec.is_m5_family())
                            .then(|| ta_comp_target.max(frag_comp_target))
                            .flatten()
                            .filter(|_| prior_comp_kicks[0].is_some())
                            .and_then(|t| match g.comp_log.through(t, 0) {
                                CompThrough::Nothing => None,
                                CompThrough::At(m) => self.stamp_slot.pending_fence(m.stamp),
                                CompThrough::Newest => self.stamp_slot.latest_pending(),
                            });
                        /* The newest FS kick of the queue's other render pair, while it has
                         * renders in flight. */
                        let other_pair = 1 - rend_pair;
                        let other_busy = self.render_busy(&g, other_pair);
                        let mut other_fs_kick = if other_busy {
                            g.last_fs_kick[other_pair]
                        } else {
                            None
                        };
                        /* Track attachment overlap past the requested prefix: the other pair gates
                         * tiling on any overlapping fragment, and on M5 same-pair overlaps past an
                         * exact prefix feed `m5_same_pair_order` so 3D waits strictly via class 1. */
                        let footprint = Footprint::of(cmd).filter(|_| g.render_live.is_some());
                        let mut hazards = [None; RENDER_PAIRS_MAX];
                        if let (Some(f), Some(live)) = (footprint.as_ref(), g.render_live.as_ref())
                        {
                            if !render_covered(cmd) {
                                let depth = render_depth(true, self.spec.render_pairs());
                                let start = rend_pair * depth;
                                hazards[rend_pair] = prior_fragment(
                                    &live[start..start + depth],
                                    f,
                                    rend_slot.retired_lockless(),
                                    stamp_val,
                                    self.spec.render_pairs() == 1,
                                );
                                if other_busy {
                                    hazards[other_pair] = self
                                        .render_overlap(&g, f, Some(other_pair), 0)
                                        .map(|(_, kick, _)| kick);
                                }
                            } else if let Some(target) = cross_pair_prior(cmd, true) {
                                if self.spec.is_m5_family() {
                                    hazards[rend_pair] = self
                                        .render_overlap(&g, f, Some(rend_pair), target)
                                        .map(|(_, kick, _)| kick);
                                }
                                if other_busy {
                                    let overlap = self
                                        .render_overlap(&g, f, Some(other_pair), target)
                                        .map(|(_, kick, _)| kick);
                                    other_fs_kick = g.render_log.render_wait(
                                        target, other_pair, other_fs_kick, overlap,
                                    );
                                }
                            }
                        }
                        let is_m5_pre = self.spec.is_m5_family();
                        let (ta_log_through, frag_log_through) = if is_m5_pre {
                            (
                                same_pair_log_through(
                                    &g.render_log,
                                    cmd.rseq,
                                    cmd.render.ta_prior_render,
                                    rend_pair,
                                ),
                                same_pair_log_through(
                                    &g.render_log,
                                    cmd.rseq,
                                    cmd.render.frag_prior_render,
                                    rend_pair,
                                ),
                            )
                        } else {
                            (Through::Newest, Through::Newest)
                        };
                        let comp_dep_class = m5_dependency_class(is_m5_pre);
                        /* On M5, a partial render runs a fragment pass during tiling before
                         * `fs_deps` is consulted, so always promote `frag_comp_target` onto the
                         * tiling kick (`ta_target.max(frag_target)`) while still narrowing to the
                         * exact compute prefix (R1/R8). G17P keeps split TA/FS compute waits. */
                        let mut ta_comp_deps = [(0u32, 0u64, 0u64); COMPUTE_CHANNELS_MAX];
                        let mut fs_comp_deps = [(0u32, 0u64, 0u64); COMPUTE_CHANNELS_MAX];
                        let (ta_comp_n, fs_comp_n) = resolve_render_compute_deps(
                            &g.comp_log,
                            &prior_comp_kicks,
                            ta_comp_target,
                            frag_comp_target,
                            promote_frag_compute_to_ta(
                                is_m5_pre,
                                self.spec.render_pairs(),
                                other_busy,
                            ),
                            comp_dep_class,
                            &mut ta_comp_deps,
                            &mut fs_comp_deps,
                        );
                        let sr: &mut SksmRenderGraph = g.render_graph(rend_pair)?;
                        let wn_turn = match (wn.take(), wn_share.take()) {
                            (Some(claim), _) => WnTurn::Own(claim),
                            (None, Some(share)) => WnTurn::Shared(share),
                            (None, None) => return Err(ENODEV),
                        };
                        let (ta_ids, fs_ids) =
                            cmd::render_object_ids(sr.obj_pred).ok_or(EOVERFLOW)?;
                        let sk_room = room.as_mut().ok_or(ENODEV)?;
                        let is_m5 = sr.is_m5;
                        let is_v26b123 = sr.is_v26b123;
                        let has_gtp = sr.has_gtp;
                        let g17d = is_m5 && crate::chip::m5_board().g17d_forms;
                        let SksmPolicy {
                            prio,
                            qos_class: row_qos_class,
                            qos_share,
                            ..
                        } = self.policy;
                        let qos_slot = sr.ctx.qos_id();
                        let scheduler_va = sr.ctx.scheduler_va();
                        let pb_va = sr.pb_graph.gpu_va;

                        /* A graph a queue holds always has its bulk (`checkout_or_create`); the pre-check
                         * made the records and TPC object in use hold the target. */
                        let bulk = sr.bulk.as_ref().ok_or(ENODEV)?;
                        let layout = render_layout.ok_or(EINVAL)?;
                        let j813 = is_m5 && crate::chip::m5_board().j813_forms;
                        let ta_room = if is_m5 && !j813 {
                            None
                        } else {
                            Some(room2.as_mut().ok_or(ENODEV)?)
                        };
                        let state_obj = &bulk.state_obj;
                        let ordinal = sr.submitted;
                        let is_first = ordinal == 0;
                        let rslot = (ordinal as usize) % sksm_render_slots(is_m5);
                        let (rec_gva, rec_cpu, bytes) = sr.records_in_use(bulk);
                        let clear = layout
                            .clear_range(is_m5, rslot, sr.targets.stride() as usize, bytes)
                            .ok_or(ERANGE)?;
                        let rec_slot = (ordinal as usize) % SKSM_RENDER_REC_SLOTS;
                        if render_power.is_some() {
                            /* The cores must be on, under the hold, for the pair's registration. */
                            self.fw.sksm_render_powered()?;
                        }
                        /* Nothing below fails: the work is published. The kick timestamps are taken
                         * only now, so a failed attempt never leaves a gap in the chain. */
                        rollback.commit();
                        if !sr.tvb_published {
                            sr.publish_tvb(&self.vm);
                            sr.tvb_published = true;
                        }
                        if replay.is_some() {
                            if let Some(r) = head.as_mut().and_then(|h| h.replay.get_mut(h.next)) {
                                r.parked.timestamps = rend_slot
                                    .attach_timestamps(stamp_val, r.parked.timestamps.take());
                            }
                        } else if cmd.has_timestamps {
                            let src = match head.as_mut() {
                                Some(h) => &mut h.ts_writes,
                                None => prepared_ts,
                            };
                            if let Some(i) = src.iter().position(|(c, _)| *c == cmd.end_cons) {
                                let (_, w) = src.swap_remove(i);
                                if let Some(w) = rend_slot.attach_timestamps(stamp_val, Some(w)) {
                                    let _ = src.push_within_capacity((cmd.end_cons, w));
                                }
                            }
                        }
                        /* Two completions, tiling and fragment, on a WorkNode it may share. */
                        let (wn_held, wn_kicks) = wn_turn.commit(
                            &rend_slot,
                            stamp_val,
                            sr.ctx.cpu(),
                            prep_rgen,
                            cmd.has_timestamps,
                            RENDER_WN_KICKS,
                        );
                        let (wn_word, wn_idx) = (wn_held.word, wn_held.idx);
                        render_wn[rend_pair].open = Some(wn_held);
                        let emit_cfg = (!is_m5 || j813) && (is_first || sr.needs_reconfig);
                        sr.needs_reconfig = false;
                        let (prev_ts, kick_ts) = self.fw.qid_next_ts(sr.ta_qid);
                        let _ = self.fw.qid_next_ts(sr.fs_qid);
                        rend_slot.set_kick(stamp_val, kick_ts);
                        rend_slot.set_ray(stamp_val, long, false);
                        /* The parent's predecessor, once the pair has a previous pass (stock
                         * g17/kick.rs:927-932 `ancestor`); only the G17D forms name it. */
                        let ancestor =
                            (ordinal > 0).then(|| prev_ts.wrapping_sub(1) & ((1u64 << 40) - 1));
                        let pass_seq = (kick_ts & 0xff) as u8;
                        sr.submitted = sr.submitted.wrapping_add(1);
                        sr.plan_pool_used = true;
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

                        let state_off = rslot * SKSM_STATE_SLOT_STRIDE;
                        let (ta_page, fs_page, aux_page) =
                            sksm_state_pages(is_m5, self.num_clusters);
                        let deflake_va = sr.state_gva + state_off as u64;
                        let ta_status_va = deflake_va + ta_page as u64;
                        let [ta_usage_fw_va, fs_usage_fw_va] = if is_m5 {
                            let (off, usage) = m5_render_usage(sr.ta_support.gpu_va, rslot);
                            // SAFETY: rslot owns this pair within the support page until
                            // retirement. The ring publish orders these WC stores.
                            unsafe {
                                core::ptr::write_bytes(
                                    sr.ta_support.cpu.add(off),
                                    0,
                                    2 * M5_USAGE_BYTES,
                                );
                            }
                            usage
                        } else {
                            [0; 2]
                        };
                        let fs_status_va = deflake_va + fs_page as u64;
                        let fs_status_fw_va = state_obj.gpu_va + (state_off + fs_page) as u64;
                        let aux_fb_va = deflake_va + aux_page as u64;

                        let num_clusters: u32 = self.num_clusters;

                        /* Clear per-pass TA & FS status words, scrub 32 KiB aux_fb only on fresh/VM-switched slot, and write viewport */
                        // SAFETY: offsets lie inside `SKSM_STATE_SLOT_STRIDE` (`0x18000`) of `state_obj`.
                        unsafe {
                            core::ptr::write_bytes(state_obj.cpu.add(state_off + ta_page), 0, 64);
                            core::ptr::write_bytes(state_obj.cpu.add(state_off + fs_page), 0, 64);
                            if sr.aux_fb_dirty[rslot] {
                                core::ptr::write_bytes(
                                    state_obj.cpu.add(state_off + aux_page),
                                    0,
                                    0x8000,
                                );
                                sr.aux_fb_dirty[rslot] = false;
                            }
                            if !is_m5 && !is_v26b123 {
                                let vp = core::slice::from_raw_parts_mut(
                                    state_obj.cpu.add(state_off + 0x900),
                                    0x28,
                                );
                                cmd::encode_sksm_viewport(
                                    vp,
                                    cmd.render.width_px.max(1),
                                    cmd.render.height_px.max(1),
                                    0x0c00,
                                );
                            } else if num_clusters <= 4 {
                                let vp_off = if num_clusters == 4 { 0x1000 } else { 0x9c0 };
                                let vp = core::slice::from_raw_parts_mut(
                                    state_obj.cpu.add(state_off + vp_off),
                                    0x28,
                                );
                                cmd::encode_sksm_viewport(
                                    vp,
                                    cmd.render.width_px.max(1),
                                    cmd.render.height_px.max(1),
                                    0x3000,
                                );
                            }
                        }

                        /* Prepare PB scene (used=0, generation=1, buffer_id) */
                        /* A scene and its scratch slot (`scene % 0x24` on G17P) belong to one render
                         * until it completes: stock picks only a scene whose scratch slot no render in
                         * flight holds (`Scenes::select`, g17/buffer.rs:193-245). On G17P, whose 0x24
                         * scratch slots are fewer than its scenes, the render slot names the scene:
                         * the window's 32 slots give 32 different scratch slots, and a slot is reused
                         * only after its render retired. M5 scratches every scene, and its 64-render
                         * window never wraps onto a scene in flight. */
                        let scene_idx = if is_m5 {
                            SKSM_PB_FIRST_SCENE
                                + ((ordinal as usize) % (SKSM_PB_SCENES - SKSM_PB_FIRST_SCENE))
                        } else {
                            SKSM_PB_FIRST_SCENE + rslot
                        };
                        let scene_table_off: usize = if is_m5 { 0x400 } else { 0x38000 };
                        let pb_counter_off: usize = if is_m5 { 0x200 } else { 0x28000 };
                        let scene_off = scene_table_off + scene_idx * 0x80;
                        // SAFETY: `scene_off + 0x80` and `0x0c` lie inside `pb_graph`.
                        unsafe {
                            core::ptr::write_volatile(
                                sr.pb_graph.cpu.add(scene_off + 0x48).cast::<u32>(),
                                0,
                            );
                            core::ptr::copy_nonoverlapping(
                                1u64.to_le_bytes().as_ptr(),
                                sr.pb_graph.cpu.add(scene_off + 0x4c),
                                8,
                            );
                            core::ptr::write_volatile(
                                sr.pb_graph.cpu.add(0x0c).cast::<u32>(),
                                sr.pb_slot.to_le(),
                            );
                        }

                        let scene_va = pb_va + (scene_off as u64);
                        let scene_end_va =
                            pb_va + (scene_table_off as u64) + (SKSM_PB_SCENES as u64) * 0x80;
                        let (scratch_slots, scratch_stride, metric_stride) = if is_m5 {
                            (SKSM_PB_SCENES, 64usize, 64usize)
                        } else {
                            (0x24usize, 0x20usize, 4usize)
                        };
                        let (pm_scratch, pm_metric) = cmd::sksm_scene_registers(
                            is_m5,
                            scene_idx,
                            sr.pb_scratch_gva,
                            sr.metrics_client_gva,
                            scratch_slots,
                            scratch_stride,
                            metric_stride,
                        );

                        let target_stamp = (stamp_val as u32).wrapping_mul(0x100);
                        sr.last_target_stamp = Some(target_stamp);
                        let prev_target = target_stamp.wrapping_sub(0x100);
                        let busy = |support: &FwObj| {
                            // SAFETY: the graph pins both support pages through publication.
                            let raw = unsafe {
                                core::ptr::read_volatile(
                                    support.cpu.add(SKSM_SUPPORT_STAMP_OFF).cast::<u32>(),
                                )
                            };
                            !crate::target::stamp_passed(u32::from_le(raw), prev_target, is_m5)
                        };
                        let fragment_busy = ordinal > 0 && busy(&sr.fs_support);
                        let m5_order = if is_m5 {
                            m5_same_pair_order(
                                ordinal,
                                prev_ts,
                                fragment_busy,
                                cmd.render.ta_prior_render,
                                cmd.render.frag_prior_render,
                                hazards[rend_pair].is_some(),
                                ta_log_through,
                                frag_log_through,
                            )
                        } else {
                            M5SamePairOrder {
                                ta_wait_ts: (ordinal > 0 && cmd.render.ta_prior_render != 0)
                                    .then_some(prev_ts),
                                skip_same_pair_hazard_ta: false,
                                fs_parent_class: 3,
                                fs_aux_control: 3,
                            }
                        };
                        let m5_pair_busy = is_m5 && fragment_busy && busy(&sr.ta_support);
                        let (tilemap_va, layermeta_va, heapmeta_va) = {
                            let base_va = rec_gva + clear.start as u64;
                            // SAFETY: clear_range checked the slot and backing before commit.
                            // Publication orders the WC stores with the commands.
                            unsafe {
                                core::ptr::write_bytes(rec_cpu.add(clear.start), 0, clear.len())
                            };
                            (
                                base_va,
                                base_va + layout.layer_off,
                                base_va + layout.heap_off,
                            )
                        };
                        let tpc_size = layout.tpc;
                        let tpc_va = sr.tpc_in_use();
                        let gtp_va = sr.targets.geometry().gtp_va(tpc_va, has_gtp);
                        let (sgx_2104, sgx_210c) = self.fw.sgx_render_hw_ids();
                        let rargs = SksmRenderArgs {
                            pkt: &cmd.render,
                            usc_exec_base: self.usc_exec_base,
                            context_id: self.vm.asid(),
                            context_generation: self.vm.asid_generation(),
                            ta_qid: sr.ta_qid,
                            render_channel: rend_pair as u32,
                            fs_qid: sr.fs_qid,
                            ta_desc_low_va,
                            fs_desc_low_va,
                            ta_stamp_va: sr.ta_support.gpu_va + SKSM_SUPPORT_STAMP_OFF as u64,
                            ta_aux_stamp_va: sr.ta_support.gpu_va
                                + (SKSM_SUPPORT_STAMP_OFF + 8) as u64,
                            fs_stamp_va: sr.fs_support.gpu_va + SKSM_SUPPORT_STAMP_OFF as u64,
                            fs_aux_stamp_va: sr.fs_support.gpu_va
                                + (SKSM_SUPPORT_STAMP_OFF + 8) as u64,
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
                            fs_aux_control: if j813 { 0 } else { m5_order.fs_aux_control },
                            ta_notify: if is_m5 {
                                true
                            } else {
                                cmd::ta_notify_for_depth(
                                    ordinal,
                                    rend_in_flight,
                                    batch_renders,
                                    render_backlog,
                                    sksm_render_slots(false),
                                )
                            },
                            work_state_word: wn_word,
                            ta_ids,
                            fs_ids,
                            stages: if cmd.has_resources {
                                cmd.render_plan.stages
                            } else {
                                resources::RENDER_DEFAULT_STAGES
                            },
                            g17d,
                            j813_forms: is_m5 && crate::chip::m5_board().j813_forms,
                            g17p_regs: is_m5 && crate::chip::m5_board().g17p_regs,
                            common26_tail: is_m5 && crate::chip::m5_board().common26_graph,
                            mesh_class: if cmd.has_resources {
                                cmd.render_plan.mesh_class
                            } else {
                                resources::MESH_CLASS_NONE
                            },
                            mesh_storage,
                            ray: cmd.render_ray,
                        };

                        // SAFETY: the slot is host-owned until publication. TA occupies at most
                        // 0x1000 bytes, FS at most 0x3000 at +0x4000, within the 0x8000-byte slot.
                        let (ta_rce, fs_rce) = unsafe {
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
                                if is_v26b123 {
                                    cmd::encode_sksm_render_v25g83(ta, fs, &rargs)
                                } else {
                                    cmd::encode_sksm_render_g17p(ta, fs, &rargs)
                                }
                            }
                        };

                        let init_bm_va = sr.records.gpu_va + (rec_off + 0x400) as u64;
                        let emit_init_bm = is_v26b123 && !sr.pb_initialized;
                        /* Write QueueConfig & Announce/Notification records before item publication */
                        let prev_seed = prev_ts | (u64::from(pass_seq.wrapping_sub(1)) << 40);
                        // SAFETY: `rec_off + SKSM_REC_TS_OFF + 0x20 <= records.size`.
                        unsafe {
                            let rbase = sr.records.cpu.add(rec_off);
                            /* No ticks until firmware writes this pass's (`FwTimes`). */
                            /* As for compute: ordered by the publish below. */
                            core::ptr::write_bytes(rbase.add(SKSM_REC_TS_OFF), 0, 0x20);
                            if emit_init_bm {
                                let init_bm =
                                    core::slice::from_raw_parts_mut(rbase.add(0x400), 0x18);
                                cmd::encode_sksm_init_buffer_manager(
                                    init_bm,
                                    self.vm.asid(),
                                    sr.pb_slot,
                                    pb_va,
                                    target_stamp,
                                );
                            }
                            if emit_cfg {
                                let cfg = core::slice::from_raw_parts_mut(rbase, 0x1c0);
                                self.encode_render_configs(sr, cfg, is_first, [prev_seed; 2]);
                            }
                            let ta = core::slice::from_raw_parts_mut(rbase.add(0x200), 0x40);
                            let fs = core::slice::from_raw_parts_mut(rbase.add(0x300), 0x40);
                            if is_m5 && !j813 {
                                cmd::encode_sksm_kick_predecessor(ta, sr.ta_qid, kick_ts);
                                cmd::encode_sksm_kick_predecessor(fs, sr.fs_qid, kick_ts);
                            } else {
                                cmd::encode_sksm_kick_announce(ta, sr.ta_qid, prio, 0, kick_ts);
                                cmd::encode_sksm_kick_announce(fs, sr.fs_qid, prio, 1, kick_ts);
                            }
                        }

                        let ke_off = kick_entry_off(kick_ts);
                        /* Same-pair render ordering: on M5, honor exact `ta_prior_render` on TA so
                         * fragment-only dependencies and same-pair attachment hazards can overlap
                         * TA(B) with 3D(A), while strictly ordering 3D(B) after 3D(A) via 3D
                         * self-parent class 1 paired with `0x0a741 = 0`. Independent renders keep
                         * class 3 + `0x0a741 = 3` pipelining. On G17P HAL200, honor split TA vs FS
                         * barriers as before.
                         * Cross-engine Compute -> TA/FS barriers also ride directly in KickEntry so
                         * GPU-side VkEvent polling compute dispatches never stall the host ioctl. */
                        let mut ta_deps = [(0u32, 0u64, 0u64);
                            RENDER_PAIRS_MAX + COMPUTE_CHANNELS_MAX + FW_WAITS];
                        let mut ta_deps_len = 0usize;
                        let prior_render = if is_m5 {
                            render_covered(cmd)
                        } else {
                            cmd.render.ta_prior_render != 0
                        };
                        /* Same-pair TA wait: on M5, honor exact `ta_prior_render` (`0` = none,
                         * `> 1` = older kick from `RenderLog`, `1` = `prev_ts`) and order
                         * fragment-only dependencies via the 3D self-parent class-1 + `0x0a741=0`. */
                        if let Some(wait_ts) = m5_order.ta_wait_ts {
                            ta_deps[ta_deps_len] = (sr.fs_qid, wait_ts, 2u64);
                            ta_deps_len += 1;
                        }
                        /* The other pair waits through the requested prefix and any later overlap. */
                        if let (true, Some((oqid, ots))) = (prior_render, other_fs_kick) {
                            ta_deps[ta_deps_len] = (oqid, ots, 2u64);
                            ta_deps_len += 1;
                        }
                        /* Without an explicit barrier, wait for the newest overlapping fragment
                         * on the other pair; on M5, same-pair attachment hazards ride on the
                         * class-1 3D self-parent so TA can still overlap. */
                        for (pair_i, hazard) in hazards.into_iter().enumerate() {
                            if let Some((hqid, hts)) = hazard {
                                if !(m5_order.skip_same_pair_hazard_ta && pair_i == rend_pair) {
                                    ta_deps[ta_deps_len] = (hqid, hts, 2u64);
                                    ta_deps_len += 1;
                                }
                            }
                        }
                        for dep in ta_comp_deps.iter().take(ta_comp_n) {
                            ta_deps[ta_deps_len] = *dep;
                            ta_deps_len += 1;
                        }
                        let mut fs_deps = [(0u32, 0u64, 0u64); 1 + COMPUTE_CHANNELS_MAX];
                        fs_deps[0] = (sr.ta_qid, kick_ts, 1u64);
                        for (i, dep) in fs_comp_deps.iter().take(fs_comp_n).enumerate() {
                            fs_deps[1 + i] = *dep;
                        }
                        let fs_deps_len = 1 + fs_comp_n;
                        /* Other queues' kicks this KICK waits for in firmware (`FwWaits`); FS
                         * follows TA. */
                        let fw_taken =
                            fw_waits.take(false, rend_pair, &mut ta_deps[ta_deps_len..]);
                        ta_deps_len += fw_taken;

                        // M5 writes TA first. HAL200 publishes the FS announcement between kicks.
                        let encode_ta = |sr: &SksmRenderGraph| {
                            // SAFETY: each kick ring has 256 slots of 0x200 bytes.
                            let ta = unsafe {
                                core::slice::from_raw_parts_mut(
                                    sr.ta_kick_ring.cpu.add(ke_off),
                                    0x200,
                                )
                            };
                            cmd::encode_sksm_render_kick_entry(
                                ta,
                                is_m5,
                                false,
                                sr.ta_qid,
                                prio,
                                kick_ts,
                                prev_ts,
                                &ta_deps[..ta_deps_len],
                                ta_desc_fw_va,
                                ta_desc_low_va,
                                sr.ta_qva,
                                qos_slot,
                                ta_rce,
                                g17d,
                                None,
                                !is_m5 && cmd.render_ray[0].scratch.enabled(),
                            );
                        };
                        let encode_fs = |sr: &SksmRenderGraph| {
                            // SAFETY: each kick ring has 256 slots of 0x200 bytes.
                            let fs = unsafe {
                                core::slice::from_raw_parts_mut(
                                    sr.fs_kick_ring.cpu.add(ke_off),
                                    0x200,
                                )
                            };
                            cmd::encode_sksm_render_kick_entry_with_parent_class(
                                fs,
                                is_m5,
                                true,
                                sr.fs_qid,
                                prio,
                                kick_ts,
                                prev_ts,
                                m5_order.fs_parent_class,
                                &fs_deps[..fs_deps_len],
                                fs_desc_fw_va,
                                fs_desc_low_va,
                                sr.fs_qva,
                                qos_slot,
                                fs_rce,
                                g17d,
                                if is_m5 { ancestor } else { None },
                                !is_m5 && cmd.render_ray[1].scratch.enabled(),
                            );
                        };
                        let publish_qos = |sr: &SksmRenderGraph| {
                            /* Fragment then tiling, as stock publishes a render's two owners
                             * (`qos_publish_pair`, g17/port.rs:1055-1077). */
                            self.fw.sksm_qos_publish(
                                &rend_slot,
                                stamp_val,
                                &[
                                    QosOwner {
                                        qid: sr.fs_qid as u8,
                                        qos: qos_slot as u8,
                                        dm: 1,
                                    },
                                    QosOwner {
                                        qid: sr.ta_qid as u8,
                                        qos: qos_slot as u8,
                                        dm: 0,
                                    },
                                ],
                                scheduler_va,
                                row_qos_class,
                                qos_share,
                            );
                        };
                        if is_m5 {
                            encode_ta(sr);
                            encode_fs(sr);
                        } else {
                            /* HAL200 submission order:
                             * 1. FS prefix (desc [+ cfg]) -> publish FS prefix
                             * 2. FS KickEntry commit -> FS KickAnnounce -> publish FS kick
                             * 3. TA KickEntry commit
                             * 4. QoS publish (FS, then TA) -> KSM registration
                             * 5. Accounting counters (+2 work, +2 freelist, +1 pb) -> TA items
                             * 6. Release power hold BEFORE advancing outer work-ring producers
                             * 7. Outer work-pair (FS, then TA) -> pipe-0 doorbell */
                            sr.append_fs_item(fs_desc_fw_va);
                            if emit_cfg {
                                sr.append_fs_item(fs_cfg_va);
                            }
                            sr.publish_item_prods(RenderProducers::Fragment);

                            encode_fs(sr);
                            shim::dsb_sy();
                            sr.append_fs_item(fs_ann_va);
                            sr.publish_item_prods(RenderProducers::Fragment);

                            encode_ta(sr);
                            shim::dsb_sy();
                            publish_qos(sr);
                            if sr.registered != Some(prio) {
                                if is_v26b123 {
                                    self.register_mailbox(
                                        sr.fs_qid,
                                        sr.fs_kick_gva,
                                        1,
                                        prio,
                                        "FS KSM mailbox register refused",
                                    );
                                    self.register_mailbox(
                                        sr.ta_qid,
                                        sr.ta_kick_gva,
                                        0,
                                        prio,
                                        "TA KSM mailbox register refused",
                                    );
                                } else {
                                    /* Under the power hold taken before the kick gate. */
                                    self.fw.sksm_register_render_pair_g17p(
                                        sr.fs_qid,
                                        sr.fs_kick_gva,
                                        sr.ta_qid,
                                        sr.ta_kick_gva,
                                        prio,
                                    );
                                }
                                sr.registered = Some(prio);
                            }
                        }

                        // SAFETY: the context covers 48 KiB, wn_idx < 63, and the free-list
                        // and PB counter offsets lie inside the graph's live DMA allocations.
                        unsafe {
                            publish_sksm_work_node_wc(
                                sr.ctx.cpu(),
                                sr.ctx.va(),
                                wn_idx,
                                wn_word,
                                RENDER_WN_KICKS,
                                wn_kicks,
                            );

                            let fp = sr.fl_state.cpu.cast::<u64>();
                            let fv = u64::from_le(core::ptr::read_volatile(fp)).wrapping_add(2);
                            core::ptr::write_volatile(fp, fv.to_le());

                            let pb_cnt = sr.pb_graph.cpu.add(pb_counter_off).cast::<u32>();
                            let pnv =
                                u32::from_le(core::ptr::read_volatile(pb_cnt)).wrapping_add(1);
                            core::ptr::write_volatile(pb_cnt, pnv.to_le());
                        }
                        if !is_m5 {
                            if emit_init_bm {
                                sr.append_ta_item(init_bm_va);
                                sr.pb_initialized = true;
                            }
                            sr.append_ta_item(ta_desc_fw_va);
                            if emit_cfg {
                                sr.append_ta_item(ta_cfg_va);
                            }
                            sr.append_ta_item(ta_ann_va);
                            sr.publish_item_prods(RenderProducers::Tiling);
                            sr.ta_rec_item_end[rec_slot] = Some(sr.ta_item_prod);
                            sr.fs_rec_item_end[rec_slot] = Some(sr.fs_item_prod);

                            /* Release the power hold before advancing the outer work-ring producers. */
                            drop(render_power.take());
                            if let Some(ta_room) = ta_room {
                                /* First on their ring: the pair's first kick of this class. */
                                let ring = 1u8 << prio;
                                self.fw.submit_sksm_work_pair_g17p(
                                    sk_room,
                                    ta_room,
                                    sr.fs_qva,
                                    sr.fs_qid,
                                    sr.fs_item_prod as u16,
                                    sr.ta_qva,
                                    sr.ta_qid,
                                    sr.ta_item_prod as u16,
                                    sr.started & ring == 0,
                                );
                                sr.started |= ring;
                            }
                            self.fw.published_or_lost(
                                self.fw.ring_sksm_mailbox_doorbell(0, prio),
                                "render doorbell refused",
                            );
                        } else {
                            shim::dsb_sy();
                            publish_qos(sr);

                            /* Common 26B123 / J813 submits render pairs through the TA/FS work
                             * rings and pipe-0 doorbell alone (no host port or KSM writes). */
                            if j813 {
                                if emit_cfg {
                                    sr.append_ta_item(ta_cfg_va);
                                    sr.append_fs_item(fs_cfg_va);
                                }
                                sr.append_ta_item(ta_desc_fw_va);
                                sr.append_fs_item(fs_desc_fw_va);
                                sr.append_ta_item(ta_ann_va);
                                sr.append_fs_item(fs_ann_va);
                                sr.publish_item_prods(RenderProducers::Both);
                                sr.ta_rec_item_end[rec_slot] = Some(sr.ta_item_prod);
                                sr.fs_rec_item_end[rec_slot] = Some(sr.fs_item_prod);
                                if let Some(ta_room) = ta_room {
                                    let ring = 1u8 << prio;
                                    self.fw.submit_sksm_work_pair_g17p(
                                        sk_room,
                                        ta_room,
                                        sr.fs_qva,
                                        sr.fs_qid,
                                        sr.fs_item_prod as u16,
                                        sr.ta_qva,
                                        sr.ta_qid,
                                        sr.ta_item_prod as u16,
                                        sr.started & ring == 0,
                                    );
                                    sr.started |= ring;
                                }
                                db.flush();
                                self.fw.published_or_lost(
                                    self.fw.ring_sksm_mailbox_doorbell(0, prio),
                                    "render doorbell refused",
                                );
                            } else {
                            /* The host port is configured at the pair's first kick of a class. The
                             * G17D firmware takes no host-only render kicks (stock initdata.rs:3079
                             * `host_only_render_kicks: false`). */
                            let configure = sr.registered != Some(prio);
                            let host_only_done = if m5_pair_busy && !configure && !g17d {
                                /* A host-only advance rings no doorbell: one held back for
                                 * earlier work rings before it, as it did before this kick. */
                                db.flush();
                                // SAFETY: `fs_support.cpu` & `ta_support.cpu` + `SKSM_SUPPORT_STAMP_OFF` are valid cells.
                                let (fs_sp, ta_sp) = unsafe {
                                    (
                                        sr.fs_support.cpu.add(SKSM_SUPPORT_STAMP_OFF),
                                        sr.ta_support.cpu.add(SKSM_SUPPORT_STAMP_OFF),
                                    )
                                };
                                self.fw.sksm_try_advance_m5_render_pair(
                                    sr.fs_qid,
                                    sr.ta_qid,
                                    fs_sp,
                                    ta_sp,
                                    prev_target,
                                )
                            } else {
                                self.fw.sksm_submit_m5_render_pair(
                                    sr.fs_qid,
                                    sr.fs_kick_gva,
                                    sr.ta_qid,
                                    sr.ta_kick_gva,
                                    prio,
                                    configure,
                                    false,
                                );
                                sr.registered = Some(prio);
                                false
                            };
                            if host_only_done {
                                self.fw.note_m5_submission_history(2);
                            } else {
                                sr.append_ta_item(ta_ann_va);
                                sr.append_fs_item(fs_ann_va);
                                sr.publish_item_prods(RenderProducers::Both);
                                sr.ta_rec_item_end[rec_slot] = Some(sr.ta_item_prod);
                                sr.fs_rec_item_end[rec_slot] = Some(sr.fs_item_prod);
                                self.fw.submit_sksm_work_pair_m5(
                                    sk_room,
                                    sr.fs_qva,
                                    sr.fs_qid,
                                    sr.fs_item_prod as u16,
                                    sr.ta_qva,
                                    sr.ta_qid,
                                    sr.ta_item_prod as u16,
                                    false,
                                );
                                self.fw.note_m5_submission_history(2);
                                /* Everything above is published. The doorbell waits for the
                                 * batch's next command, render or compute, while firmware runs
                                 * both of this pair's stages. Otherwise it, and any held
                                 * back before it, rings now. */
                                db.publish(
                                    DoorbellKey {
                                        compute: false,
                                        dm: 2,
                                        prio,
                                    },
                                    may_defer_doorbell(
                                        is_m5,
                                        rend_busy && m5_pair_busy,
                                        cmds.get(ci + 1),
                                        drained,
                                    ),
                                );
                                if !rend_busy
                                    && !other_busy
                                    && batch_renders == 1
                                    && render_backlog == 0
                                    && outputs.len != 0
                                {
                                    self.fw.probe_render_stamp(&rend_slot);
                                }
                            }
                            }
                        }

                        let fs_qid_rec = sr.fs_qid;
                        g.last_fs_kick[rend_pair] = Some((fs_qid_rec, kick_ts));
                        g.published_render(
                            cmd,
                            RenderMark {
                                seq: cmd.rseq,
                                pair: rend_pair as u8,
                                kick: kick_ts,
                                stamp: stamp_val,
                                initbm: false,
                            },
                        );
                        if !is_m5 {
                            /* As for compute: the compute command it waits for in firmware. */
                            if let Some(p) = producer.as_ref() {
                                self.stamp_slot.note_firmware_consumer(p);
                                rend_slot.set_producer(stamp_val, p);
                            }
                            g.retain(RETAINED_RENDER, stamp_val, cmd, [producer, None]);
                        }
                        g.render_live_seq = g.render_live_seq.wrapping_add(1);
                        let seq = g.render_live_seq;
                        if let Some(live) = g.render_live.as_mut() {
                            let per_pair = render_depth(true, self.spec.render_pairs());
                            live[rend_pair * per_pair + (stamp_val as usize) % per_pair] =
                                footprint.map(|footprint| LiveRender {
                                    stamp: stamp_val,
                                    seq,
                                    ord: cmd.rseq,
                                    fs_kick: (fs_qid_rec, kick_ts),
                                    footprint,
                                });
                        }
                        if self.spec.firmware_render_cross_waits() && fw_waits.has_host_ts() {
                            g.foreign_ts_writers.record(fw_waits);
                        }
                        /* On M5 another queue of the VM may wait for this pass's fragment kick in
                         * firmware, its queues sharing the VM's context (stock
                         * `firmware_render_sources`). Tag whether host-written timestamps are
                         * pending on this slot; adopted foreign timestamp writers are carried
                         * directly in this queue's visible output fences (`OutFence`). */
                        if self.spec.firmware_render_cross_waits() {
                            fence::export_source(
                                &fence,
                                FwSource {
                                    qid: fs_qid_rec,
                                    ts: kick_ts,
                                    render: true,
                                    vm: self.vm.id,
                                    gen: prep_rgen,
                                    has_host_ts: rend_slot.host_timestamps_pending(),
                                },
                            );
                        }
                        if cmd.has_timestamps {
                            g.pending_render_ts = true;
                        }
                        g.last_was_compute = false;
                        fence
                    };
                    /* `fail_stop` clears `healthy` and then sweeps every slot once. A stop that
                     * raced this kick in the gate (an IRQ, another queue's refused doorbell, a
                     * recovery overrun) may have swept this slot before the push, and with
                     * firmware stopped the fence would never end: end it here. The sweep and the
                     * push meet under the slot's lock, so this load sees the stop whenever the
                     * sweep came first. A Classic render's pair slot was checked above. */
                    if !self.fw.is_healthy() && (is_compute || !self.spec.is_classic()) {
                        if is_compute {
                            comp_slot.abort_all(EIO);
                        } else {
                            rend_slot.abort_all(EIO);
                        }
                    }
                    break 'retry fence;
                };
                /* The admission place this command took, kept in its lane. */
                let lane = self.lane(cmd);
                if let Some(slot) = g.mesh_ticket.get_mut(lane) {
                    if slot.as_ref().is_some_and(|(end, _)| *end == cmd.end_cons) {
                        if let Some((_, ticket)) = slot.take() {
                            ticket.commit(&fence);
                        }
                    }
                }

                last_fence = Some(fence);
                if let Some(h) = head.as_mut() {
                    h.next += 1;
                    continue;
                }
                kick_index += 1;
                g.took(cmd);
                /* Advance consumer offset per committed packet so a later packet failure never replays earlier ones. */
                g.cons_bytes = cmd.end_cons;
                if !g.progress_vmap_ptr.is_null() {
                    core::sync::atomic::fence(Ordering::Release);
                    // SAFETY: `progress_vmap_ptr` is pinned for the lifetime of `Queue`.
                    unsafe {
                        core::ptr::write_volatile(
                            &raw mut (*g.progress_vmap_ptr).ring_cons,
                            cmd.end_cons,
                        );
                    }
                }
            }
            /* The last command of a batch with more to read holds back no doorbell
             * (`may_defer_doorbell`); one a command left pending without its own rings here,
             * before the ring is read again. The kick's last batch keeps its last command's
             * doorbell for after the queue's lock (`unlock_then_ring`). */
            if !drained {
                db.flush();
            }

            /* The batch's last command was kept: as at the top of the loop. */
            if let Some(b) = blocked.take() {
                if head.is_some() {
                    blocked = Some(b);
                    return Err(EAGAIN);
                }
                db.flush();
                self.plan_blocked(&mut plan, &mut g, &cmds, b, &mut kick_index)?;
            }

            /* Advance past the NOP packets the batch ended with. */
            g.cons_bytes = tmp_cons;
            if !g.progress_vmap_ptr.is_null() {
                core::sync::atomic::fence(Ordering::Release);
                // SAFETY: `progress_vmap_ptr` is pinned for the lifetime of `Queue`.
                unsafe {
                    core::ptr::write_volatile(&raw mut (*g.progress_vmap_ptr).ring_cons, tmp_cons);
                }
            }
            if drained {
                return Ok(());
            }
        })();
        /* Whatever else ended the batch (blocked, EAGAIN, an error), a doorbell held back rings
         * now, before anything waits on its work or the backlog worker takes the rest. A kick
         * that published all it read rings its last doorbell once the lock is dropped below
         * (`unlock_then_ring`), with nothing that waits or allocates before. */
        if res.is_err() || !plan.is_empty() {
            db.flush();
        }
        /* The KICK's commands are all published: their last WorkNodes go back once they
         * completed. */
        drop(render_wn);
        drop(compute_wn);
        /* Kept for later (`Deferred`): the rest of a kick from the command another VM's Classic
         * work keeps out, as stock's G16 engine keeps such a command pending (g16/engine.rs:1-13),
         * or from an SKSM queue's first compute or render command, whose graph the worker builds;
         * or a KICK that published no command, whose outputs still come after its in-fences. */
        let mut kept: Option<Result<Fence>> = None;
        let mut requeued: Option<Next> = None;
        /* A KICK that kept commands and then met a wait it would retry keeps the rest too: its
         * kept commands are past the ring's consumer already, and a KICK never waits. */
        let res = match res {
            Err(e)
                if head.is_none()
                    && !plan.is_empty()
                    && [EAGAIN, EINTR, ERESTARTSYS, ETIMEDOUT].contains(&e) =>
            {
                plan.held = [true; LANES];
                let cons = g.cons_bytes;
                self.plan_ring(
                    &mut plan,
                    &mut g,
                    (cons, prod_bytes),
                    (KeepReason::Room, &mut kick_index),
                    ring_view,
                    ring_mask,
                    &render_limits,
                    compute_resources.as_ref(),
                    &mut pkt_buf,
                )
            }
            other => other,
        };
        /* A KICK that published all it brought, the common case, passes this one test. */
        let deferring = blocked.is_some() || head.is_some() || fw_waits.adopted || !plan.is_empty();
        if deferring {
            if let Some((_, _, blocker, reason)) = blocked.take() {
                if let Some(mut h) = head.take() {
                    /* `h.next` is that command. Without its blocker's fence it is tried again. */
                    if blocker.is_some() || reason == KeepReason::Replay {
                        self.trace_keep(h.cmds.get(h.next), (reason, h.next), blocker.as_ref());
                    }
                    let other = g.backlog.get(h.lane ^ 1).is_some_and(|b| !b.is_empty());
                    let advanced_replay = replay_from.is_some()
                        && h.lane == LANE_COMPUTE
                        && last_fence.is_some()
                        && !g.backlog[LANE_RENDER].is_empty();
                    requeued = Some(blocked_next(
                        blocker.as_ref(),
                        reason,
                        other || advanced_replay,
                    ));
                    h.gate = blocker;
                    Self::requeue(&mut g, h);
                }
            } else if head.is_none() && res.is_ok() && !plan.is_empty() {
                /* What the KICK kept, in its lanes; the firmware waits it adopted are taken again
                 * at their publication. */
                kept = Some(self.keep_parts(
                    &mut g,
                    plan,
                    KVec::new(),
                    KVec::new(),
                    prepared_ts,
                    fw_waits,
                    kick_no_query_access,
                    out,
                ));
            } else if head.is_none() && res.is_ok() && fw_waits.untaken() {
                db.flush();
                /* A KICK that published no command: its outputs still come after its
                 * in-fences. */
                let mut plan = KeepPlan::new([true; LANES]);
                kept = Some(plan.ensure_part((KeepReason::Waits, kick_index)).and_then(
                    |()| {
                        self.keep_parts(
                            &mut g,
                            plan,
                            KVec::new(),
                            KVec::new(),
                            prepared_ts,
                            fw_waits,
                            kick_no_query_access,
                            out,
                        )
                    },
                ));
            }
        }
        if head.is_none()
            && last_fence.is_none()
            && (res.is_err() || kept.as_ref().is_some_and(Result::is_err))
        {
            g.ring_renders = kick_start_renders;
            g.ring_computes = kick_start_computes;
            g.advance_cons(kick_start_cons);
        }
        cmds.clear();
        g.cmds_scratch = cmds;
        g.pkt_buf = pkt_buf;
        /* A packet the retried kick goes on from keeps its admission place; after any other
         * failure it is not submitted again, and its job ends. */
        if let Err(e) = res.as_ref() {
            if ![EAGAIN, EINTR, ERESTARTSYS, ETIMEDOUT].contains(e) {
                g.mesh_ticket = [None, None];
            } else if let Some(h) = head.take() {
                Self::requeue(&mut g, h);
                requeued = Some(Next::Retry);
            }
        }
        let last_was_compute = g.last_was_compute;
        if deferring {
            let finish = |g, db: &mut _| {
                finish_backlog_pass(g, db, last_fence.is_some(), || {
                    self.fw.arm_progress_watchdog();
                });
                if unclaim_sibling {
                    self.unclaim_render_sibling_if_unclaimed();
                }
            };
            if let Some(next) = requeued {
                finish(g, &mut db);
                return Ok(next);
            }
            if let Some(mut h) = head.take() {
                if matches!(res, Err(ENOMEM)) && stamp_nowait_oom && h.nowait_retries < 4 {
                    h.nowait_retries += 1;
                    Self::requeue(&mut g, h);
                    finish(g, &mut db);
                    return Ok(Next::Later);
                }
                g.part_ended(&h);
                finish(g, &mut db);
                self.finish_deferred(h, res.err());
                return Ok(Next::Done);
            }
        }
        let burst = cfg!(CONFIG_UCLAMP_TASK)
            && ring_prod.is_some()
            && !resumed
            && kept.is_none()
            && res.is_ok()
            && kick_index == 1
            && outputs.len != 0
            && g.wait_burst.note(shim::timer_ns());
        unlock_then_ring(g, &mut db);
        if unclaim_sibling {
            self.unclaim_render_sibling_if_unclaimed();
        }
        if let Some(kept) = kept {
            return self.kept_outputs(kept, resumed || last_fence.is_some(), outputs, out);
        }

        if let Err(e) = res {
            /* Every ETIMEDOUT here comes from a wait before a commit: on the queue's own work
             * (backpressure, a Classic pass slot, pool growth, timestamp barriers, M5 installs,
             * WorkNodes, item consumption), on another VM's Classic work, or on a recovery at the
             * kick gate. Nothing of that packet was committed and `cons_bytes` covers the earlier
             * ones, so it is retried as the in-fence slices are (EAGAIN, out-syncs untouched); a
             * GPU that really hangs ends through recovery or `fail_stop` (EIO). Stock never fails
             * a submission for a busy GPU: its jobs wait as dependencies. */
            let e = if e == ETIMEDOUT { EAGAIN } else { e };
            return self
                .kick_failed(e, resumed || last_fence.is_some(), outputs, out)
                .map(|()| Next::Done);
        }
        outputs.published = false;
        if last_fence.is_some() {
            self.fw.arm_progress_watchdog();
        }

        /* The out-syncs get one fence that covers every compute channel and render pair of
         * the queue, so that they never signal while another still has work in flight, and
         * signal in submission order: each one's latest pending command, which covers its
         * earlier ones. With more than one, a kick's output fence, which the completion pass
         * signals directly (stock's one `ExportFence` per submission). */
        let (mut pending, mut rend, foreign) = self.pending();
        match last_fence {
            Some(lf) if last_was_compute => {
                if pending.iter().all(Option::is_none) {
                    pending[0] = Some(lf);
                }
            }
            Some(lf) => {
                if rend.iter().all(Option::is_none) {
                    rend[0] = Some(lf);
                }
            }
            None => {}
        }
        let mut all: [Option<Fence>; OUT_LEAVES] = [const { None }; OUT_LEAVES];
        for (a, p) in all.iter_mut().zip(core::iter::Iterator::chain(
            core::iter::Iterator::chain(pending.into_iter(), rend),
            foreign,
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
            1 => all
                .into_iter()
                .flatten()
                .next()
                .unwrap_or_else(shim::fence_stub),
            _ => {
                /* Never one engine's or channel's fence alone: the out-sync would signal while
                 * another still runs. The output fence was allocated before the commit. */
                let Some(of) = out.fence.take() else {
                    return self
                        .kick_failed(EIO, true, outputs, out)
                        .map(|()| Next::Done);
                };
                of.arm(&leaves[..n], None)
            }
        };
        outputs.attach(final_fence, Some(&self.progress_timeline))?;
        outputs.burst = burst && n == 1;
        Ok(Next::Done)
    }

    /// Keep the rest of a KICK in the backlog until `gate`, what its first command was kept
    /// behind, and `waits`, its inputs, have signalled (`Deferred`): `first`, then the ring's
    /// packets from `cons` to `prod`, decoded now, after which the ring moves past them. The worker learns of a backlog that was empty. Returns the fence the
    /// kick's outputs get, which resolves once it has published.
    #[allow(clippy::too_many_arguments)]
    /// `aurora_keep` for command `cmd`, kept for `why` (the reason, its index in its KICK or
    /// kept kick) behind `awaited`, with its engine's depth on the queue's first channel or pair.
    fn trace_keep(
        &self,
        cmd: Option<&DecodedCmd>,
        why: (KeepReason, usize),
        awaited: Option<&Fence>,
    ) {
        let compute = cmd
            .is_some_and(|c| c.pkt_type == uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE as u16);
        let depth = if compute {
            self.stamp_slot.in_flight()
        } else {
            self.render_stamp_slot.in_flight()
        };
        shim::trace_keep(
            self.id,
            self.qid,
            u8::from(compute),
            why.1 as u32,
            why.0 as u8,
            awaited,
            depth as u32,
        );
    }

    /// The lane `cmd` is kept in (`LANES`): its engine's on SKSM, the one lane on Classic.
    fn lane(&self, cmd: &DecodedCmd) -> usize {
        if !self.spec.is_classic()
            && cmd.pkt_type == uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE as u16
        {
            LANE_COMPUTE
        } else {
            LANE_RENDER
        }
    }

    /// Why `cmd` must wait for the queue's work on the other engine that may not be
    /// published yet (a compute's `prior_render` naming a render not published, a render stage's
    /// prior compute), which orders it across lanes on SKSM. A compute whose render is published
    /// waits for it in firmware only, as stock waits through the named prefix alone (g17/job.rs:
    /// 56-107, `ordering_firmware_sched_wait`, g17/queue/mod.rs:511-514).
    fn cross_hold(
        &self,
        g: &QueueInner,
        cmd: &DecodedCmd,
        lane: usize,
        replay_from: Option<u64>,
    ) -> Option<KeepReason> {
        if self.spec.is_classic() {
            return None;
        }
        if lane == LANE_COMPUTE {
            return ring::render_target(cmd)
                .filter(|&t| t > g.renders_published)
                .map(|_| KeepReason::Barrier);
        }
        render_compute_hold(cmd, g.computes_published, replay_from)
    }

    /// Plan the ring's commands in `span` (from, to) as kept (`KeepPlan`), each lane in its
    /// order and a command with a barrier on the other lane's kept work after it, for `why`
    /// (the reason, and the KICK index counting them); the ring is consumed through `to`.
    #[allow(clippy::too_many_arguments)]
    fn plan_ring(
        &self,
        plan: &mut KeepPlan,
        g: &mut QueueInner,
        span: (u32, u32),
        why: (KeepReason, &mut usize),
        ring_view: ring::RingView,
        ring_mask: u32,
        render_limits: &ring::RenderLimits,
        compute_resources: Option<&ring::PlanResources<'_>>,
        pkt_buf: &mut [u8],
    ) -> Result {
        let (mut cons, prod) = span;
        let (reason, index) = why;
        let mut renders = g.ring_renders;
        let mut computes = g.ring_computes;
        while let Some((mut cmd, is_nop)) = ring::read_next(
            ring_view,
            ring_mask,
            &mut cons,
            prod,
            pkt_buf,
            render_limits,
            compute_resources,
        )? {
            self.plan_fits(&cmd)?;
            if is_nop {
                continue;
            }
            ring::number(&mut cmd, &mut renders, &mut computes);
            let lane = self.lane(&cmd);
            let o = LANES - 1 - lane;
            // Already kept. The worker checks for replays when it takes this part.
            let after = if plan.held.get(o).copied().unwrap_or(false)
                && self.cross_hold(g, &cmd, lane, None).is_some()
            {
                plan.after_other(lane, g.newest_seq(o))
            } else {
                None
            };
            let r = if after.is_some() {
                KeepReason::Barrier
            } else {
                reason
            };
            plan.keep(lane, &cmd, None, (r, *index), after)?;
            *index += 1;
        }
        plan.ensure_part((reason, *index))?;
        g.ring_renders = renders;
        g.ring_computes = computes;
        g.advance_cons(prod);
        Ok(())
    }

    /// A KICK's command `b.0` of `cmds`, kept for `b.3` behind `b.2` (`blocked`): planned in its
    /// lane, which holds the KICK's later commands of it from now on, and consumed.
    fn plan_blocked(
        &self,
        plan: &mut KeepPlan,
        g: &mut QueueInner,
        cmds: &[DecodedCmd],
        b: (usize, u32, Option<Fence>, KeepReason),
        index: &mut usize,
    ) -> Result {
        let (ci, _, gate, reason) = b;
        let cmd = cmds.get(ci).ok_or(EINVAL)?;
        plan.keep(self.lane(cmd), cmd, gate, (reason, *index), None)?;
        g.took(cmd);
        g.advance_cons(cmd.end_cons);
        *index += 1;
        Ok(())
    }

    /// Keep the parts of `plan` in their lanes' backlogs, each behind `waits` and `inputs` (and
    /// the firmware waits the KICK adopted, as inputs), with one output fence for the KICK that
    /// resolves once every part has ended (`KickParts`). Runs under `self.inner` with zero
    /// `GFP_KERNEL` allocations; all fallible `GFP_NOWAIT` reservations complete before mutating
    /// `g.backlog`, `g.kept_seq`, `g.lane_seq`, `prepared_ts`, or taking `out.fence`.
    #[allow(clippy::too_many_arguments)]
    fn keep_parts(
        &self,
        g: &mut QueueInner,
        plan: KeepPlan,
        waits: KVec<Fence>,
        mut inputs: KVec<Fence>,
        prepared_ts: &mut KVec<(u32, KBox<TsDropNode>)>,
        fw_waits: &mut FwWaits,
        no_query_access: bool,
        out: &mut OutFenceLease<'_>,
    ) -> Result<Fence> {
        if out.fence.is_none() {
            return Err(ENOMEM);
        }
        fw_waits.drain_into(&mut inputs)?;
        let mut per_lane = [0usize; LANES];
        for p in plan.parts.iter() {
            if let Some(n) = per_lane.get_mut(p.lane) {
                *n += 1;
            }
        }
        for (b, n) in g.backlog.iter_mut().zip(per_lane) {
            if n > 0 {
                b.reserve_for_nowait(n)?;
            }
        }
        let n = plan.parts.len();
        let shared = if n > 1 {
            Some(Arc::new(
                KickParts {
                    left: core::sync::atomic::AtomicU32::new(n as u32),
                    error: core::sync::atomic::AtomicI32::new(0),
                },
                GFP_NOWAIT,
            )?)
        } else {
            None
        };
        /* Every part but the last waits for copies of the inputs. */
        let mut copies = KVec::with_capacity(n.saturating_sub(1), GFP_NOWAIT)?;
        for _ in 1..n {
            let mut w = KVec::with_capacity(waits.len(), GFP_NOWAIT)?;
            let mut i = KVec::with_capacity(inputs.len(), GFP_NOWAIT)?;
            for f in waits.iter() {
                let _ = w.push_within_capacity(f.clone());
            }
            for f in inputs.iter() {
                let _ = i.push_within_capacity(f.clone());
            }
            let _ = copies.push_within_capacity((w, i));
        }
        let mut seqs = KVec::with_capacity(n, GFP_NOWAIT)?;
        /* Pre-allocate every part's timestamp vec before mutating `g` or taking `out.fence`. */
        let mut ts_vecs: KVec<KVec<(u32, KBox<TsDropNode>)>> =
            KVec::with_capacity(n, GFP_NOWAIT)?;
        for p in plan.parts.iter() {
            let want_ts = if prepared_ts.is_empty() {
                0
            } else {
                p.cmds.iter().filter(|c| c.has_timestamps).count()
            };
            let v = if want_ts > 0 {
                KVec::with_capacity(want_ts, GFP_NOWAIT)?
            } else {
                KVec::new()
            };
            let _ = ts_vecs.push_within_capacity(v);
        }
        /* All fallible allocations succeeded above; commit atomically below. */
        let fence = out.fence.take().ok_or(ENOMEM)?.defer();
        /* Another queue's kick of the VM that waits for this one does so in firmware once it is
         * published (`publication_waits`). The backlog is named by the context of the queue's
         * fences (`self.failed`'s, of its own stamp slot: never another queue's, never 0). */
        if self.spec.firmware_cross_waits() {
            g.kept_seq += 1;
            shim::out_keep(
                &fence,
                self.vm.id,
                /* Independent lanes can publish out of order. Only combine
                 * unresolved leaves whose publication follows the same FIFO. */
                if n == 1 {
                    let context = shim::fence_context_seqno(self.failed.raw()).0;
                    context
                        .checked_mul(2)
                        .map_or(0, |id| id + plan.parts[0].lane as u64)
                } else {
                    0
                },
                g.kept_seq,
            );
        }
        let was_idle: [bool; LANES] =
            core::array::from_fn(|l| g.backlog.get(l).is_none_or(Fifo::is_empty));
        let mut last = Some((waits, inputs));
        let mut copies = copies.into_iter();
        let mut ts_vecs = ts_vecs.into_iter();
        for p in plan.parts {
            let (w, i) = copies.next().or_else(|| last.take()).ok_or(EINVAL)?;
            let mut ts_writes = ts_vecs.next().unwrap_or_else(KVec::new);
            let seq = g.lane_seq.get(p.lane).copied().ok_or(EINVAL)?;
            if let Some(s) = g.lane_seq.get_mut(p.lane) {
                *s += 1;
            }
            let after = p.after.and_then(|a| match a {
                After::Part(j) => seqs.get(j).copied(),
                After::Seq(s) => Some((LANES - 1 - p.lane, s)),
            });
            let _ = seqs.push_within_capacity((p.lane, seq));
            self.trace_keep(
                p.cmds.first(),
                p.why,
                p.gate.as_ref().or(w.last()).or(i.last()),
            );
            if !prepared_ts.is_empty() {
                for cmd in p.cmds.iter() {
                    if cmd.has_timestamps {
                        if let Some(pos) =
                            prepared_ts.iter().position(|(c, _)| *c == cmd.end_cons)
                        {
                            let entry = prepared_ts.swap_remove(pos);
                            let _ = ts_writes.push_within_capacity(entry);
                        }
                    }
                }
            }
            let d = Deferred {
                waits: w,
                inputs: i,
                gate: p.gate,
                failed: false,
                no_query_access,
                cmds: p.cmds,
                next: 0,
                out: Some(fence.clone()),
                replay: KVec::new(),
                parked_at: 0,
                lane: p.lane,
                seq,
                after,
                nowait_retries: 0,
                ts_writes,
                parts: shared.clone(),
            };
            /* Its room was made above. */
            if let Some(backlog) = g.backlog.get_mut(p.lane) {
                let _ = backlog.push_back(d);
            }
        }
        if was_idle
            .iter()
            .zip(per_lane)
            .any(|(idle, n)| *idle && n > 0)
        {
            if let Some(w) = g.worker.as_ref() {
                w.kick();
            }
        }
        Ok(fence)
    }

    /// The outputs of a KICK kept in the backlog (`keep_parts`): the fence that resolves once
    /// it has published, or, when it could not be kept, the failure.
    fn kept_outputs(
        &self,
        kept: Result<Fence>,
        published: bool,
        outputs: &mut KickOutputs,
        out: &mut OutFenceLease<'_>,
    ) -> Result<Next> {
        match kept {
            Ok(fence) => {
                outputs.published = false;
                if published {
                    self.fw.arm_progress_watchdog();
                }
                outputs.attach(fence, Some(&self.progress_timeline))?;
                Ok(Next::Done)
            }
            Err(e) => self
                .kick_failed(e, published, outputs, out)
                .map(|()| Next::Done),
        }
    }

    /// Put the backlog's oldest kick back in front, taken from it this pass: into the slot its take
    /// left (`Fifo::put_back`), so it is never lost, however long the backlog was.
    fn requeue(g: &mut QueueInner, h: Deferred) {
        let lane = h.lane.min(LANES - 1);
        if let Some(b) = g.backlog.get_mut(lane) {
            b.put_back(h);
        }
    }

    /// End kept kick `d`: its outputs resolve once the queue's work published before has
    /// ended, with `error` if there is one.
    fn finish_deferred(&self, d: Deferred, error: Option<Error>) {
        let (comp, rend, foreign) = self.pending();
        self.resolve_deferred(d, comp, rend, foreign, error);
    }

    fn resolve_deferred(
        &self,
        mut d: Deferred,
        comp: [Option<Fence>; COMPUTE_CHANNELS_MAX],
        rend: [Option<Fence>; RENDER_PAIRS_MAX],
        foreign: [Option<Fence>; FOREIGN_TS_MAX],
        error: Option<Error>,
    ) {
        /* Link timestamp write nodes onto `stamp_slot.retired_ts` (O(1), unbounded, zero alloc)
         * so `drm_gem_shmem_vunmap()` / `dma_resv_lock()` never runs on `publish_backlog()`. */
        let ts_writes = core::mem::take(&mut d.ts_writes);
        /* A replay's commands not published again end with its error, as stock fails a parked
         * replay's successors with it (`fail_replay`, g17/queue/render.rs:3312-3335). */
        let next = d.next;
        for mut r in d.replay.into_iter().skip(next) {
            if let Some(ts) = r.parked.timestamps.take() {
                self.stamp_slot.defer_timestamps(ts);
            }
            r.parked.fence.set_error(error.unwrap_or(ECANCELED));
            r.parked.fence.signal();
        }
        for (_, ts) in ts_writes {
            self.stamp_slot.defer_timestamps(ts);
        }
        let Some(out) = d.out else {
            return;
        };
        /* A KICK kept in more than one lane resolves with its last part to end, with the first
         * error a part ended with. */
        let mut error = error;
        if let Some(p) = d.parts.as_ref() {
            if let Some(e) = error {
                let _ =
                    p.error
                        .compare_exchange(0, e.to_errno(), Ordering::AcqRel, Ordering::Acquire);
            }
            if p.left.fetch_sub(1, Ordering::AcqRel) > 1 {
                return;
            }
            let e = p.error.load(Ordering::Acquire);
            error = (e != 0).then(|| Error::from_errno(e));
        }
        /* Every compute channel's and render pair's newest command plus still-pending adopted
         * foreign host-timestamp writers, as a KICK's. */
        let mut leaves = [core::ptr::null_mut(); OUT_LEAVES];
        for (leaf, f) in leaves.iter_mut().zip(core::iter::Iterator::chain(
            core::iter::Iterator::chain(comp.iter(), rend.iter()),
            foreign.iter(),
        )) {
            *leaf = f.as_ref().map_or(core::ptr::null_mut(), |f| f.raw());
        }
        if error.is_some() {
            // SAFETY: the VM pins the status page. Other queues can clear this aligned
            // word concurrently. Publish the failure before signaling any output.
            unsafe {
                core::sync::atomic::AtomicU32::from_ptr(
                    &raw mut (*self.vm.status_page_ptr()).deferred_ok,
                )
                .store(0, Ordering::Release);
            }
        }
        shim::out_resolve(&out, &leaves, error);
    }

    /// Publish the backlog's kicks that no longer wait, oldest first (the backlog worker,
    /// outside any ioctl, as stock's scheduler publishes from its worker). Returns what the next
    /// one waits for.
    fn publish_backlog(&self) -> Next {
        let Some(reg) = self.dev.registration_guard() else {
            self.cancel_backlog(ENODEV);
            return Next::Idle;
        };
        /* A G17P queue whose VM failed as its own is closed for its open client first. */
        if let Some(next) = self.close_for_open_client() {
            return next;
        }
        /* Work a G17P restart kept is decided on first: a replay comes before every kept KICK. */
        if let Some(next) = self.settle_restart() {
            return next;
        }
        /* Backlog publication is the sole dma_fence signaling path for deferred `aurora_out`
         * fences: VM pools, graphs, and targets were pre-allocated in `KICK` under `self.mem`
         * before `aurora_out` was published. Never charge client memcg or allocate `GFP_KERNEL`
         * fences inside this signaling critical section. */
        loop {
            let mut outputs = KickOutputs::default();
            let mut out = OutFenceLease::empty(self);
            let mut no_ts = KVec::new();
            match self.kick_core(
                &reg,
                None,
                false,
                &mut FwWaits::new(),
                KVec::new(),
                KVec::new(),
                &mut no_ts,
                &mut outputs,
                &mut out,
                false,
            ) {
                Ok(Next::Done) => continue,
                Ok(next) => return next,
                Err(_) => return Next::Retry,
            }
        }
    }

    /// G17P: decide on the work a firmware restart kept on the queue's compute channel and on
    /// its render pair (`StampSlot::mark_g17p_restart`), each apart (`settle_engine`), as stock
    /// decides each render pair and compute queue apart (`replay_abandoned`,
    /// g17/queue/render.rs:3031-3192; compute's replay, g17/queue/compute.rs:1677-1760). Runs on
    /// the backlog worker, never while firmware is in recovery. `Some` while a decision waits.
    fn settle_restart(&self) -> Option<Next> {
        if self.spec.is_classic() || self.spec.is_m5_family() {
            return None;
        }
        let mut next = None;
        for engine in [RETAINED_COMPUTE, RETAINED_RENDER] {
            if let Some(n) = self.settle_engine(engine) {
                next = Some(n);
            }
        }
        next
    }

    /// G17P: decide on the work a firmware restart kept on one engine's slot (`engine`), which
    /// the slot holds once firmware retired it, with everything after it (`StampSlot::
    /// restart_set`). Its pending commands form the set, in their order, decided as stock
    /// decides a pair's (`decide_replay`):
    /// - commands that ran before anything was dropped retire as before;
    /// - a set firmware retired whole without running any of it is published again, in its
    ///   order and under its fences, ahead of every kept KICK (`Deferred::replay`);
    /// - a set where something ran after a dropped command, a dropped command started, or a
    ///   dropped command has a consumer on the other engine (`fence::consumed`: that consumer's
    ///   firmware wait ended when firmware retired it), fails with ENODATA, which stays out of
    ///   the VM status (stock `fail_dropped`, 3193-3230);
    /// - a set with failed work retires as before (`Refuse`);
    /// - a set with something still running waits; a compute command firmware has not retired
    ///   `KEPT_COMPUTE_NS` after the restart fails with ECANCELED, as before.
    ///
    /// The other engine's command that waited for a dropped one in firmware fails at its own
    /// retirement (`StampEntry::producer`, stock `check_firmware_producers`). Replaying or
    /// failing needs two looks `ABANDON_GRACE_NS` apart.
    fn settle_engine(&self, engine: usize) -> Option<Next> {
        let lane = if engine == RETAINED_COMPUTE {
            LANE_COMPUTE
        } else {
            LANE_RENDER
        };
        let slot = if engine == RETAINED_COMPUTE {
            &*self.stamp_slot
        } else {
            &*self.render_stamp_slot
        };
        let Some(kept_at) = slot.kept_since() else {
            slot.watch_restart(false);
            return None;
        };
        if self.fw.is_classic_recovering() {
            return Some(Next::Later);
        }
        let now = fence::now_ns();
        let mut g = self.inner.lock();
        let mut members = core::mem::take(&mut g.replay_members);
        members.clear();
        slot.restart_set(&mut members);
        /* Commands about to retire as decided before are no part of the set. */
        let set = || members.iter().filter(|m| !m.released);
        /* What ran before anything was dropped retires as before. */
        if let Some(ran) = set().take_while(|m| m.group.innocent && m.group.ran).last() {
            let through = ran.published;
            g.replay_members = members;
            drop(g);
            slot.release_kept(through);
            return Some(Next::Later);
        }
        let Some(seen) = g.replay_seen.get_mut(engine) else {
            g.replay_members = members;
            return None;
        };
        let decision = fence::decide_replay(set().map(|m| m.group));
        /* The oldest compute command's record, for the log. */
        let words = set().find_map(|m| m.words);
        match decision {
            ReplayDecision::Wait => {
                *seen = 0;
                if !set().any(|m| m.kept_compute) {
                    /* Each retirement of the rest tells the worker. */
                    g.replay_members = members;
                    slot.watch_restart(true);
                    return None;
                }
                if now.saturating_sub(kept_at) < KEPT_COMPUTE_NS {
                    g.replay_members = members;
                    return Some(Next::Later);
                }
                g.replay_members = members;
                drop(g);
                slot.fail_kept_compute(ECANCELED);
                return Some(Next::Later);
            }
            ReplayDecision::Refuse => {
                *seen = 0;
                g.replay_members = members;
                drop(g);
                slot.release_kept(u64::MAX);
                return None;
            }
            ReplayDecision::Replay | ReplayDecision::Fail => {}
        }
        if *seen == 0 || now.saturating_sub(*seen) < ABANDON_GRACE_NS {
            if *seen == 0 {
                *seen = now;
            }
            g.replay_members = members;
            return Some(Next::Later);
        }
        /* The slot gives up all it has pending: nothing may be about to retire. */
        if members.iter().any(|m| m.released) {
            g.replay_members = members;
            return Some(Next::Later);
        }
        *seen = 0;
        /* Everything a replay needs, made before the slot gives its commands up. */
        let mut cmds: KVec<DecodedCmd> = KVec::new();
        let mut replay: KVec<Replayed> = KVec::new();
        let mut parked: KVec<Parked> = KVec::new();
        /* A set whose oldest command was published again as often as it may be fails, its
         * successors, which use its output, with it (stock `replay_abandoned`,
         * g17/queue/render.rs:3137-3150). */
        let exhausted = set().next().is_some_and(|m| m.group.exhausted);
        let ready = decision == ReplayDecision::Replay
            && !exhausted
            && set().all(|m| g.retained(engine, m.stamp).is_some())
            && cmds.reserve(members.len(), GFP_NOWAIT).is_ok()
            && replay.reserve(members.len(), GFP_NOWAIT).is_ok()
            && parked.reserve(fence::STAMP_RING_SIZE, GFP_NOWAIT).is_ok()
            && g.backlog
                .get_mut(lane)
                .is_some_and(|b| b.reserve_nowait().is_ok());
        let what = if engine == RETAINED_COMPUTE {
            "compute"
        } else {
            "render"
        };
        if !ready {
            /* What cannot run again in order fails at once, without poisoning its VM. */
            let mut list = RestartList::new();
            for m in members.iter() {
                list.push(m, g.retained(engine, m.stamp).is_some());
            }
            let count = members.len();
            g.replay_members = members;
            drop(g);
            slot.abort_all(ENODATA);
            self.fw.maybe_clear_pmp_gpu_busy();
            let how = if exhausted {
                "were published again too often and fail"
            } else {
                "cannot all run again in order and fail"
            };
            self.fw.note_restart_replay(
                self.qid,
                self.vm.asid(),
                count,
                what,
                how,
                list.as_str(),
                words,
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
            if cmds.push_within_capacity(r.cmd.clone()).is_err() {
                p.fence.set_error(ENODATA);
                p.fence.signal();
                continue;
            }
            if let Err(back) = replay.push_within_capacity(Replayed {
                parked: p,
                producers,
            }) {
                cmds.pop();
                back.0.parked.fence.set_error(ENODATA);
                back.0.parked.fence.signal();
            }
        }
        let n = cmds.len();
        /* Ahead of its lane's kept parts, it ends as the lane's last part to end did. */
        let seq = g.lane_done.get(lane).copied().unwrap_or(0);
        let d = Deferred {
            waits: KVec::new(),
            inputs: KVec::new(),
            gate: None,
            failed: false,
            no_query_access: false,
            cmds,
            next: 0,
            out: None,
            replay,
            parked_at: now,
            lane,
            seq,
            after: None,
            nowait_retries: 0,
            ts_writes: KVec::new(),
            parts: None,
        };
        let pushed = match g.backlog.get_mut(lane) {
            Some(b) => b.push_front(d),
            None => Err(d),
        };
        if let Err(d) = pushed {
            let comp = self.compute_pending_of(&g);
            let rend = self.render_pending_of(&g);
            let foreign = g.foreign_ts_writers.snapshot_pending();
            drop(g);
            self.resolve_deferred(d, comp, rend, foreign, Some(ENODATA));
            self.fw.note_restart_replay(
                self.qid,
                self.vm.asid(),
                n,
                what,
                "are published again",
                "",
                words,
            );
            return None;
        }
        drop(g);
        self.fw.note_restart_replay(
            self.qid,
            self.vm.asid(),
            n,
            what,
            "are published again",
            "",
            words,
        );
        None
    }

    /// Cancel every kept kick with `error`, oldest first, releasing `self.inner` before
    /// resolving/dropping each `Deferred` so `TimestampWrite::drop` never runs under `self.inner`.
    fn cancel_backlog(&self, error: Error) {
        loop {
            let (d, comp, rend, foreign) = {
                let mut g = self.inner.lock();
                let next = g.backlog[0].pop_front().or_else(|| g.backlog[1].pop_front());
                let Some(d) = next else {
                    return;
                };
                (
                    d,
                    self.compute_pending_of(&g),
                    self.render_pending_of(&g),
                    g.foreign_ts_writers.snapshot_pending(),
                )
            };
            self.resolve_deferred(d, comp, rend, foreign, Some(error));
        }
    }

    /// The queue goes: its worker stops; kept kicks wait at most a second for what they wait
    /// for (killable), publishing as they can, and the rest are cancelled (ECANCELED, in
    /// order), as a closing stock queue does (g16/queue.rs:21-24).
    fn close_backlog(&self) {
        /* The slots stop holding work a restart kept before the worker goes; what they hold
         * retires as before. */
        for slot in [&self.stamp_slot, &self.render_stamp_slot] {
            slot.set_replay_worker(core::ptr::null_mut());
            slot.release_kept(u64::MAX);
        }
        let worker = self.inner.lock().worker.take();
        drop(worker);
        let deadline = crate::fence::now_ns().saturating_add(1_000_000_000);
        loop {
            let left_ms = deadline.saturating_sub(crate::fence::now_ns()) / 1_000_000;
            match self.publish_backlog() {
                Next::Idle => return,
                _ if left_ms == 0 => break,
                Next::Wait(f) | Next::Wait2(f, _) => {
                    if shim::fence_wait(f.raw(), left_ms as u32).is_err() {
                        break;
                    }
                }
                Next::Retry | Next::Later | Next::Done => fsleep(Delta::from_micros(50)),
            }
        }
        self.cancel_backlog(ECANCELED);
        if self.spec.is_classic() {
            self.fw.classic_forget_waiter(self.id);
        }
    }

    /// A kick failed with `e` once its syncs were looked up; `published` if it, or the earlier
    /// call it retries, committed a packet. A failure to be retried (EAGAIN and signals:
    /// drmIoctl calls the KICK again, which goes on from `cons_bytes`) leaves the out-syncs
    /// alone, and so does a refusal (ENOMEM, ENOSPC) with nothing published, which the caller
    /// may report and submit again (stock DRM_ASAHI_FEATURE_SUBMIT_REFUSAL_UNTOUCHED,
    /// file.rs:2220-2223). Any other failure gives every out-sync a fence that ends once the
    /// published work has, carrying the error, so an exported fence never reports plain success
    /// for work that was dropped (g17/fence.rs:1864-1911 `fail_unsubmitted`, `Outputs`); ENOMEM
    /// and ENOSPC after a commit are EIO (`submit_result`).
    fn kick_failed(
        &self,
        e: Error,
        published: bool,
        outputs: &mut KickOutputs,
        out: &mut OutFenceLease<'_>,
    ) -> Result {
        if published {
            self.fw.arm_progress_watchdog();
        }
        if retry_kick(e) {
            outputs.published = published;
            return Err(e);
        }
        outputs.published = false;
        let refusal = e == ENOMEM || e == ENOSPC;
        if refusal && !published {
            return Err(e);
        }
        let failed = self.failed_fence(published, out);
        outputs.attach(failed, Some(&self.progress_timeline))?;
        Err(if refusal { EIO } else { e })
    }

    /// The fence a failed kick's out-syncs get: once `published` work exists, one that ends
    /// when this queue's pending work has, carrying `self.failed`'s EIO, armed in the kick's
    /// preallocated fence, retained across retries. Otherwise use the completed `self.failed`.
    fn failed_fence(&self, published: bool, out: &mut OutFenceLease<'_>) -> Fence {
        if !published {
            return self.failed.clone();
        }
        let (comp, rend, foreign) = self.pending();
        let Some(of) = out.fence.take() else {
            return self.failed.clone();
        };
        let mut leaves = [core::ptr::null_mut(); OUT_LEAVES];
        for (leaf, f) in leaves.iter_mut().zip(core::iter::Iterator::chain(
            core::iter::Iterator::chain(comp.iter(), rend.iter()),
            foreign.iter(),
        )) {
            *leaf = f.as_ref().map_or(core::ptr::null_mut(), |f| f.raw());
        }
        of.arm(&leaves, Some(EIO))
    }

    /// The newest pending command of each compute channel of `g`, the primary's first.
    fn compute_pending_of(&self, g: &QueueInner) -> [Option<Fence>; COMPUTE_CHANNELS_MAX] {
        let mut pending = [const { None }; COMPUTE_CHANNELS_MAX];
        pending[0] = self.stamp_slot.latest_pending();
        for (p, sib) in pending[1..].iter_mut().zip(g.sksm_siblings.iter()) {
            *p = sib.slot.latest_pending();
        }
        pending
    }

    /// The newest command of each compute channel of `g`, the primary's first, whose timestamps
    /// the host has not written (`StampSlot::host_timestamps_writer`).
    fn compute_ts_writers_of(&self, g: &QueueInner) -> [Option<Fence>; COMPUTE_CHANNELS_MAX] {
        let mut writers = [const { None }; COMPUTE_CHANNELS_MAX];
        writers[0] = self.stamp_slot.host_timestamps_writer();
        for (w, sib) in writers[1..].iter_mut().zip(g.sksm_siblings.iter()) {
            *w = sib.slot.host_timestamps_writer();
        }
        writers
    }

    /// The newest render of each SKSM render pair of `g`, the queue's own first, whose
    /// timestamps the host has not written (`StampSlot::host_timestamps_writer`).
    fn render_ts_writers_of(&self, g: &QueueInner) -> [Option<Fence>; RENDER_PAIRS_MAX] {
        [
            self.render_stamp_slot.host_timestamps_writer(),
            g.render_sibling
                .as_ref()
                .and_then(|sib| sib.slot.host_timestamps_writer()),
        ]
    }

    /// The newest pending render of each render pair of `g`, the queue's own first.
    fn render_pending_of(&self, g: &QueueInner) -> [Option<Fence>; RENDER_PAIRS_MAX] {
        let mut pending = [const { None }; RENDER_PAIRS_MAX];
        pending[0] = if self.spec.is_classic() {
            self.vm.latest_classic_render_fence()
        } else {
            self.render_stamp_slot.latest_pending()
        };
        pending[1] = g
            .render_sibling
            .as_ref()
            .and_then(|sib| sib.slot.latest_pending());
        pending
    }

    /// The newest render in flight of `g` with a queue ordinal past `after` (`cross_pair_prior`)
    /// that `footprint` overlaps, on `pair` or on either pair (`None`), as its pair, fragment
    /// kick and ordinal (`render_join`).
    fn render_overlap(
        &self,
        g: &QueueInner,
        footprint: &Footprint,
        pair: Option<usize>,
        after: u64,
    ) -> Option<(usize, (u32, u64), u64)> {
        let live = g.render_live.as_ref()?;
        let retired = [
            self.render_stamp_slot.retired_lockless(),
            g.render_sibling
                .as_ref()
                .map_or(u64::MAX, |sib| sib.slot.retired_lockless()),
        ];
        find_live_render_overlap(
            live,
            self.spec.render_pairs(),
            retired,
            footprint,
            pair,
            after,
        )
    }

    /// Whether render pair `pair` of `g` has renders in flight.
    /// The first publication after a GPU recovery: the newest kick each compute channel and
    /// render pair recorded (`last_comp_kick`, `last_fs_kick`), which later kicks wait for in
    /// firmware, becomes the newest one the recovery left running (`StampSlot::surviving_kick`),
    /// or none. A G17P restart keeps the renders that had not started, and firmware runs them
    /// after it: a compute command with a barrier on the queue's renders still waits for them,
    /// as stock waits for every retained render whose fence has not signalled whatever
    /// recovery came between (`render_prefix_at` and `collect_dependencies`,
    /// g17/runtime/render/dependencies.rs:16-49, g17/queue/render/dependencies.rs:123-141).
    /// Forgetting them all let it read their attachments before they were written. A kick the
    /// recovery failed or retired is forgotten, as before.
    fn keep_surviving_kicks(&self, g: &mut QueueInner) {
        let QueueInner {
            last_comp_kick,
            last_fs_kick,
            sksm_siblings,
            render_sibling,
            ..
        } = g;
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
            _ => g
                .render_sibling
                .as_ref()
                .is_some_and(|sib| sib.slot.in_flight() > 0),
        }
    }

    /// `compute_pending_of` and `render_pending_of` the queue, which must not be locked.
    #[allow(clippy::type_complexity)]
    fn pending(
        &self,
    ) -> (
        [Option<Fence>; COMPUTE_CHANNELS_MAX],
        [Option<Fence>; RENDER_PAIRS_MAX],
        [Option<Fence>; FOREIGN_TS_MAX],
    ) {
        let mut g = self.inner.lock();
        (
            self.compute_pending_of(&g),
            self.render_pending_of(&g),
            g.foreign_ts_writers.snapshot_pending(),
        )
    }

    /// M5 Max: the render pair a render runs on (`render_pair`). The queue claims its second
    /// pair while it has no render in flight, as stock claims an owner's sibling, and binds it
    /// when a render first takes it, on the backlog worker, as stock builds a claimed sibling on
    /// its publication worker (`acquire_for`, `claim_sibling`, g17/queue/admission.rs:357-470,
    /// 653-703; `ensure_render`, g17/runtime/render/prepare.rs:921-950). A KICK (`from_kick`)
    /// whose render takes it unbound takes its render-graph claim and gets `None`: the render is
    /// kept for the worker (`sibling_bind`). A second pair that cannot be bound gives its claim
    /// back, and the render runs on the queue's own.
    fn pick_render_pair(
        &self,
        g: &mut QueueInner,
        join: Option<usize>,
        spread: bool,
        from_kick: bool,
        unclaim_sibling: &mut bool,
    ) -> Option<usize> {
        let mut pairs = [(0usize, 0u64, false); RENDER_PAIRS_MAX];
        let own = &self.render_stamp_slot;
        pairs[0] = (own.in_flight(), g.render_order[0], own.sustained());
        if let Some(sib) = g.render_sibling.as_ref() {
            pairs[1] = (
                sib.slot.in_flight(),
                g.render_order[1],
                sib.slot.sustained(),
            );
        } else if !g.render_sibling_claimed && pairs[0].0 == 0 {
            g.render_sibling_claimed = self.try_claim_render_sibling();
        }
        let held = if g.render_sibling_claimed { 2 } else { 1 };
        let spread = spread && g.render_sibling.is_some();
        let mut pair =
            render_pair(&pairs[..held], render_depth(true, RENDER_PAIRS_MAX), join, spread);
        if pair == 1 && g.render_sibling.is_none() {
            /* The second render pair is claimed and built outside `self.inner` in
             * `prepare_kick_unlocked()`. If unbound here, run on pair 0 and drop any stale
             * claim outside `self.inner` on the backlog path. */
            if !from_kick {
                *unclaim_sibling = true;
                g.render_sibling_claimed = false;
            }
            pair = 0;
        }
        g.render_seq = g.render_seq.wrapping_add(1);
        g.render_order[pair] = g.render_seq;
        Some(pair)
    }

    /// Non-blockingly claim a second render pair for the queue while one stays for the first pair
    /// of every open queue, as stock claims an owner's sibling only from surplus (`claim_sibling`,
    /// g17/queue/admission.rs:653-703). Uses `try_lock()` so holding `self.inner` never inverts
    /// lock order with `reclaim_render_siblings()` or stalls on its release window.
    fn try_claim_render_sibling(&self) -> bool {
        let Some(mut owners) = self.fw.render_sibling_owners().try_lock() else {
            return false;
        };
        let me = core::ptr::from_ref(self);
        if owners.iter().any(|o| core::ptr::eq(o.0, me)) {
            return true;
        }
        if self.fw.render_pair_demand(owners.len()) + 1 > crate::fw::SKSM_RENDER_GRAPH_SLOTS {
            return false;
        }
        owners.push_within_capacity(SiblingOwner(me)).is_ok()
    }

    /// Give the queue's claim on a second render pair back.
    fn unclaim_render_sibling(&self) {
        let me = core::ptr::from_ref(self);
        self.fw
            .render_sibling_owners()
            .lock()
            .retain(|o| !core::ptr::eq(o.0, me));
    }

    /// Give the queue's claim on a second render pair back only if still unclaimed, preserving
    /// lock order (`render_sibling_owners -> self.inner`) so a concurrent re-claim is never lost.
    fn unclaim_render_sibling_if_unclaimed(&self) {
        let me = core::ptr::from_ref(self);
        let mut owners = self.fw.render_sibling_owners().lock();
        if !self.inner.lock().render_sibling_claimed {
            owners.retain(|o| !core::ptr::eq(o.0, me));
        }
    }

    /// Build the queue's claimed second render pair on the backlog worker, outside its lock
    /// (`prebuild`), under the render-graph claim a KICK took (`pick_render_pair`): a render graph
    /// for pair 1, with a stamp slot of its own, as stock builds a claimed sibling.
    fn build_render_sibling(
        &self,
        ddev: &AuroraDrmDevice<kernel::drm::Registered>,
        claim: QuotaClaim,
    ) -> Result<RenderSibling> {
        let slot = Arc::pin_init(
            StampSlot::new(self.qid, self.vm.status_page_ptr()),
            GFP_KERNEL,
        )?;
        slot.set_usage(self.usage.clone());
        /* The queue's watchdog allowance, as its first pair's. */
        slot.set_allowance(self.render_stamp_slot.allowance_ms());
        let graph = SksmRenderGraph::checkout_or_create(
            ddev,
            self.fw.clone(),
            &self.vm,
            self.spec,
            &self.policy,
            self.owner_pid,
            self.sksm_ctx()?,
            &slot,
            1,
        )?;
        Ok(RenderSibling {
            graph,
            slot,
            claim: Some(claim),
        })
    }

    /// Pre-allocate, map, and install all backing resources required for `[cons_bytes..prod_bytes]`
    /// OUTSIDE `self.inner` (under `self.pending_kick` and caller memcg via `self.mem.charging`)
    /// BEFORE `kick_core()` acquires `self.inner`, pushes to `g.backlog`, or publishes any
    /// unresolved `aurora_out` fence. Any required allocation/quota/mapping error is returned
    /// directly out of the `KICK` ioctl instead of reaching `publish_backlog()`.
    fn prepare_kick_unlocked(
        &self,
        ddev: &AuroraDrmDevice<kernel::drm::Registered>,
        prod_bytes: u32,
    ) -> Result<KVec<(u32, KBox<TsDropNode>)>> {
        let (cons_start, ring_vmap_ptr) = {
            let g = self.inner.lock();
            if g.destroyed
                || g.closed != Closed::Open
                || self.vm.is_faulted()
                || prod_bytes.wrapping_sub(g.cons_bytes) > self.ring_bytes
            {
                return Ok(KVec::new());
            }
            (g.cons_bytes, g.ring_vmap_ptr)
        };
        let mut pkt_buf = KVec::with_capacity(ring::MAX_PKT_BYTES as usize, GFP_KERNEL)?;
        pkt_buf.resize(ring::MAX_PKT_BYTES as usize, 0, GFP_KERNEL)?;
        // SAFETY: the ring BO's vmap covers `self.ring_bytes` bytes of the pinned shmem BO and
        // `self.pending_kick` serializes all `KICK` ioctls (only `KICK` advances `cons_bytes`).
        let ring_view =
            unsafe { ring::RingView::from_raw(ring_vmap_ptr, self.ring_bytes as usize) };
        let ring_mask = self.ring_bytes - 1;
        let render_limits = ring::RenderLimits::of(self.spec);
        let compute_resources = self
            .compute_policy
            .as_ref()
            .map(|policy| ring::PlanResources {
                policy,
                priority: self.policy.prio,
                render: true,
                render_v2: true,
            });
        let classic = self.spec.is_classic();
        let is_m5 = self.spec.is_m5_family();
        let compute_pkt = uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE as u16;
        let mut cons = cons_start;
        let mut cmd_count = 0usize;
        let mut computes = false;
        let mut channels = self.spec.compute_channels();
        let mut computes_non_scs = false;
        let mut renders = false;
        let mut scs = crate::rt::classic::Seeds::default();
        let mut render_scs = crate::rt::classic::Seeds::default();
        let mut max_m5_comp: Option<PoolGeometry> = None;
        let mut max_g17p_comp = 0usize;
        let mut max_m5_rend: Option<PoolGeometry> = None;
        let mut render_targets: KVec<(SksmTargetLayout, uapi::drm_aurora_pkt_render)> = KVec::new();
        let mut need_g17p_mesh = false;
        let mut need_m5_mesh = false;
        let mut large_m5_render = false;
        let mut prepared_ts: KVec<(u32, KBox<TsDropNode>)> = KVec::new();
        while let Some((cmd, is_nop)) = ring::read_next(
            ring_view,
            ring_mask,
            &mut cons,
            prod_bytes,
            &mut pkt_buf,
            &render_limits,
            compute_resources.as_ref(),
        )? {
            self.plan_fits(&cmd)?;
            if is_nop {
                continue;
            }
            cmd_count += 1;
            let is_compute = cmd.pkt_type == compute_pkt;
            if cmd.has_timestamps {
                if let Some(writes) = self.resolve_timestamps(&cmd, is_compute)? {
                    prepared_ts.push((cmd.end_cons, writes), GFP_KERNEL)?;
                }
            }
            if is_compute {
                computes = true;
                // Allocate extra channels only for work eligible to spread.
                // AUTO waits for evidence before spending queue quota.
                let cost = cmd.compute.compute_flags & ring::COST_MASK;
                if cost != 0
                    && cmd.compute.prior_compute == 0
                    && cmd.compute.compute_flags
                        & uapi::drm_aurora_compute_flags_DRM_AURORA_COMPUTE_VISIBLE_COMPLETION
                        != 0
                    && compute_spread(cost, self.stamp_slot.sustained())
                {
                    channels = COMPUTE_CHANNELS_MAX;
                }
                if classic {
                    let s = crate::rt::classic::Seeds::compute(
                        self.num_cores,
                        cmd.compute_ray.gen1.pages(),
                    )?;
                    if s.needed == 0 {
                        computes_non_scs = true;
                    }
                    scs = scs.fold(s);
                } else if is_m5 {
                    let need = self.compute_pool_need(&cmd)?;
                    if need > 0
                        && max_m5_comp.is_none_or(|g| cmd.compute_plan.geometry.blocks > g.blocks)
                    {
                        max_m5_comp = Some(cmd.compute_plan.geometry);
                    }
                } else {
                    max_g17p_comp = max_g17p_comp.max(self.compute_pool_need(&cmd)?);
                }
            } else {
                renders = true;
                if classic {
                    let s = crate::rt::classic::Seeds::render(
                        self.num_cores,
                        cmd.render_ray.map(|r| r.scratch.pages()),
                        self.render_scs,
                    )?;
                    render_scs = render_scs.fold(s);
                } else {
                    let layout = self.sksm_target_layout(&cmd);
                    let covered = render_targets.iter().any(|(l, _)| {
                        l.tpc >= layout.tpc
                            && l.record >= layout.record
                            && l.tilemap >= layout.tilemap
                            && l.segment >= layout.segment
                    });
                    if !covered {
                        render_targets.push((layout, cmd.render), GFP_KERNEL)?;
                    }
                    if is_m5 {
                        if !large_m5_render
                            && m5_tvb_should_latch(0, cmd.render.width_px, cmd.render.height_px)
                        {
                            large_m5_render = true;
                        }
                        let need = self.m5_render_need(&cmd)?;
                        if max_m5_rend.is_none_or(|g| need.blocks > g.blocks) {
                            max_m5_rend = Some(need);
                        }
                        if cmd.has_resources
                            && cmd.render_plan.mesh_class == resources::MESH_CLASS_TASK
                        {
                            need_m5_mesh = true;
                        }
                    } else if cmd.render.render_flags
                        & uapi::drm_aurora_render_flags_DRM_AURORA_RENDER_MESH_OUTPUT
                        != 0
                    {
                        need_g17p_mesh = true;
                    }
                }
            }
        }
        /* Pre-grow backlog FIFOs outside `self.inner` so `keep_parts()` never blocks in reclaim. */
        let min_room = cmd_count.max(1);
        for l in 0..LANES {
            let grow_cap = self.inner.lock().backlog[l].needs_grow(min_room);
            if let Some(cap) = grow_cap {
                let new_slots = KVVec::with_capacity(cap, GFP_KERNEL)?;
                let old = {
                    let mut g = self.inner.lock();
                    if g.backlog[l].needs_grow(min_room).is_some() {
                        Some(g.backlog[l].grow_into(new_slots))
                    } else {
                        Some(new_slots)
                    }
                };
                drop(old);
            }
        }
        if classic {
            if scs.needed != 0 && self.vm.classic_scs_seeds() == 0 {
                self.vm.ensure_classic_scs(ddev, &self.fw, scs.pool)?;
            }
            if computes_non_scs && !self.vm.classic_compute_ready() {
                self.vm.ensure_classic_compute_mapped(ddev, &self.fw)?;
            }
            if renders {
                self.vm.claim_classic_render_at_kick()?;
                self.vm
                    .ensure_classic_render_ready(ddev, &self.fw, &self.usage, false)?;
                if render_scs.needed != 0 {
                    if self.vm.classic_scs_render_seeds() == 0 {
                        self.vm
                            .ensure_classic_scs_render(ddev, &self.fw, render_scs.pool)?;
                    }
                    if let Some(pair_id) = self.vm.classic_render_mapped_pair_id() {
                        if !self
                            .vm
                            .classic_scs_render_ready(render_scs.needed, pair_id)?
                        {
                            self.vm.prepare_classic_scs_render(pair_id)?;
                        }
                    }
                }
            }
            return Ok(prepared_ts);
        }
        /* Fold any pending backlog commands into SKSM pool/target/mesh requirements before
         * building optional siblings so a brand-new sibling is never installed undersized. */
        let (bl_tpc, bl_rec, bl_seg) = {
            let g = self.inner.lock();
            let mut bl_tpc: Option<(SksmTargetLayout, uapi::drm_aurora_pkt_render)> = None;
            let mut bl_rec: Option<(SksmTargetLayout, uapi::drm_aurora_pkt_render)> = None;
            let mut bl_seg: Option<(SksmTargetLayout, uapi::drm_aurora_pkt_render)> = None;
            for d in g.backlog.iter().flat_map(Fifo::iter) {
                for cmd in d.cmds.iter().skip(d.next) {
                    if cmd.pkt_type == compute_pkt {
                        if is_m5 {
                            if let Ok(need) = self.compute_pool_need(cmd) {
                                if need > 0
                                    && max_m5_comp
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
                        if bl_tpc
                            .as_ref()
                            .is_none_or(|(l, _)| layout.tpc > l.tpc || layout.tilemap > l.tilemap)
                        {
                            bl_tpc = Some((layout, cmd.render));
                        }
                        if bl_rec.as_ref().is_none_or(|(l, _)| layout.record > l.record) {
                            bl_rec = Some((layout, cmd.render));
                        }
                        if bl_seg
                            .as_ref()
                            .is_none_or(|(l, _)| layout.segment > l.segment)
                        {
                            bl_seg = Some((layout, cmd.render));
                        }
                        if is_m5 {
                            if let Ok(need) = self.m5_render_need(cmd) {
                                if max_m5_rend.is_none_or(|m| need.blocks > m.blocks) {
                                    max_m5_rend = Some(need);
                                }
                            }
                            if cmd.has_resources
                                && cmd.render_plan.mesh_class == resources::MESH_CLASS_TASK
                            {
                                need_m5_mesh = true;
                            }
                        } else if cmd.render.render_flags
                            & uapi::drm_aurora_render_flags_DRM_AURORA_RENDER_MESH_OUTPUT
                            != 0
                        {
                            need_g17p_mesh = true;
                        }
                    }
                }
            }
            (bl_tpc, bl_rec, bl_seg)
        };
        for item in [bl_tpc, bl_rec, bl_seg].into_iter().flatten() {
            let covered = render_targets.iter().any(|(l, _)| {
                l.tpc >= item.0.tpc
                    && l.record >= item.0.record
                    && l.tilemap >= item.0.tilemap
                    && l.segment >= item.0.segment
            });
            if !covered {
                render_targets.push(item, GFP_KERNEL)?;
            }
        }
        /* SKSM: ensure required primary graphs (propagating errors directly to KICK). */
        if computes {
            let built = build_unlocked(
                &self.inner,
                |g| {
                    (g.closed == Closed::Open && !self.vm.is_faulted() && g.sksm_compute.is_none())
                        .then_some(())
                },
                |()| {
                    SksmComputeGraph::checkout_or_create(
                        ddev,
                        &self.fw,
                        &self.vm,
                        self.spec,
                        self.qid,
                        &self.policy,
                        self.owner_pid,
                        self.sksm_ctx()?,
                        &self.stamp_slot,
                    )
                },
                |g, sc| {
                    if g.sksm_compute.is_none() {
                        g.sksm_compute = Some(sc);
                        None
                    } else {
                        Some(sc)
                    }
                },
            )?;
            if let Built::Returned(sc) = built {
                self.release_sksm_compute(sc, &self.stamp_slot, &mut None, false);
            }
        }
        if renders {
            let need_claim = {
                let g = self.inner.lock();
                g.closed == Closed::Open
                    && !self.vm.is_faulted()
                    && g.sksm_render.is_none()
                    && g.sksm_render_claim.is_none()
            };
            if need_claim {
                let claim = self.quota.claim(QuotaKind::SksmRenderGraph)?;
                let leftover = {
                    let mut g = self.inner.lock();
                    if g.sksm_render.is_none() && g.sksm_render_claim.is_none() {
                        g.sksm_render_claim = Some(claim);
                        None
                    } else {
                        Some(claim)
                    }
                };
                drop(leftover);
            }
            let built = build_unlocked(
                &self.inner,
                |g| {
                    (g.closed == Closed::Open
                        && !self.vm.is_faulted()
                        && g.sksm_render.is_none()
                        && g.sksm_render_claim.is_some())
                    .then_some(())
                },
                |()| {
                    SksmRenderGraph::checkout_or_create(
                        ddev,
                        self.fw.clone(),
                        &self.vm,
                        self.spec,
                        &self.policy,
                        self.owner_pid,
                        self.sksm_ctx()?,
                        &self.render_stamp_slot,
                        0,
                    )
                },
                |g, sr| {
                    if g.sksm_render.is_none() {
                        g.sksm_render = Some(sr);
                        None
                    } else {
                        Some(sr)
                    }
                },
            )?;
            if let Built::Returned(sr) = built {
                self.release_sksm_render(sr, &self.render_stamp_slot, &mut None, false);
            }
        }
        /* Best-effort optional sibling graphs (M5 compute channels / M5 Max second render pair).
         * Pre-size each new sibling outside `self.inner` BEFORE installing it into `g` so
         * `publish_backlog()` never routes a queued command onto an undersized sibling. */
        if computes && channels > 1 {
            let want_sib = {
                let g = self.inner.lock();
                g.closed == Closed::Open
                    && !self.vm.is_faulted()
                    && g.sksm_compute.is_some()
                    && shim::timer_ns() >= g.sibling_backoff_until
                    && 1 + g.sksm_siblings.len() < channels
                    && (self.stamp_slot.in_flight() > 0 || !g.backlog[LANE_COMPUTE].is_empty())
            };
            if want_sib {
                let sibling = self
                    .quota
                    .claim(QuotaKind::Queue)
                    .and_then(|claim| self.build_compute_sibling(ddev, claim));
                if let Ok(mut sib) = sibling {
                    let sized = if is_m5 {
                        if let Some(geom) = max_m5_comp {
                            self.presize_new_compute_sibling(ddev, &mut sib.graph, geom)
                        } else {
                            Ok(())
                        }
                    } else {
                        Ok(())
                    };
                    let rejected = if sized.is_ok() {
                        let mut g = self.inner.lock();
                        if g.closed == Closed::Open
                            && !self.vm.is_faulted()
                            && 1 + g.sksm_siblings.len() < channels
                        {
                            g.sksm_siblings.push_within_capacity(sib).err().map(|e| e.0)
                        } else {
                            Some(sib)
                        }
                    } else {
                        Some(sib)
                    };
                    if let Some(sib) = rejected {
                        self.unbuild_compute_sibling(sib);
                    }
                } else {
                    self.inner.lock().sibling_backoff_until =
                        shim::timer_ns().saturating_add(SIBLING_HEADROOM_BACKOFF_NS);
                }
            }
        }
        if renders && self.spec.render_pairs() > 1 {
            let want_rsib = {
                let g = self.inner.lock();
                g.closed == Closed::Open
                    && !self.vm.is_faulted()
                    && g.sksm_render.is_some()
                    && g.render_sibling.is_none()
                    && g.render_sibling_claimed
            };
            if want_rsib {
                if let Ok(claim) = self.quota.claim(QuotaKind::SksmRenderGraph) {
                    if let Ok(mut sib) = self.build_render_sibling(ddev, claim) {
                        let sized = self.presize_new_render_sibling(
                            ddev,
                            &mut sib.graph,
                            &render_targets,
                            need_m5_mesh,
                            max_m5_rend,
                        );
                        let rejected = if sized.is_ok() {
                            let mut g = self.inner.lock();
                            if g.closed == Closed::Open
                                && !self.vm.is_faulted()
                                && g.render_sibling.is_none()
                                && g.render_sibling_claimed
                            {
                                g.render_sibling = Some(sib);
                                None
                            } else {
                                Some(sib)
                            }
                        } else {
                            Some(sib)
                        };
                        if let Some(mut sib) = rejected {
                            self.release_sksm_render(sib.graph, &sib.slot, &mut sib.claim, false);
                        }
                    }
                }
            }
        }
        /* SKSM compute plan pool growth outside `self.inner` across all bound compute channels. */
        if is_m5 {
            if let Some(geom) = max_m5_comp {
                let n_ch = 1 + self.inner.lock().sksm_siblings.len();
                for ch in 0..n_ch {
                    self.prepare_compute_pool_unlocked(ddev, ch, Some(geom), geom.blocks)?;
                }
            }
        } else if max_g17p_comp > 0 {
            self.prepare_compute_pool_unlocked(ddev, 0, None, max_g17p_comp)?;
        }
        /* SKSM render targets, mesh buffers, TVB growth, M5 idle heap, and render plan pools. */
        if renders {
            let n_pairs = {
                let mut g = self.inner.lock();
                if large_m5_render {
                    g.want_tvb_promote = true;
                }
                if g.render_sibling.is_some() { 2 } else { 1 }
            };
            let g17p_rend_blocks = self.g17p_render_need()?;
            for pair in 0..n_pairs {
                self.prepare_render_pair_unlocked(
                    ddev,
                    pair,
                    &render_targets,
                    need_m5_mesh,
                    need_g17p_mesh,
                    max_m5_rend,
                    g17p_rend_blocks,
                )?;
            }
        }
        Ok(prepared_ts)
    }

    /// Pre-size a brand-new M5 compute sibling graph's pool outside `self.inner` before publishing
    /// it into `QueueInner::sksm_siblings`.
    fn presize_new_compute_sibling(
        &self,
        ddev: &AuroraDrmDevice<kernel::drm::Registered>,
        sc: &mut SksmComputeGraph,
        geom: PoolGeometry,
    ) -> Result {
        if sc.pool_blocks() >= geom.blocks {
            return Ok(());
        }
        let board = crate::chip::m5_board();
        let bytes = geom.backing_bytes()?;
        if SksmPoolLayout::m5_with_blocks(board, false, 0, geom.blocks).total != bytes {
            return Err(EINVAL);
        }
        let obj = GrownObj::new_pool(ddev, &self.fw, &self.vm, bytes as u64)?;
        let pool = SksmPoolLayout::m5_with_blocks(board, false, obj.gva, geom.blocks);
        if let Err(e) = pool.seed_tables(obj.mem()) {
            self.vm.unmap_internal_ranges(&[(obj.gva, obj.bytes)]);
            return Err(e);
        }
        let mut pending = Some(obj);
        let res = sc.install_pool_unlocked(
            self.vm.id,
            self.vm.asid(),
            &mut pending,
            geom.blocks,
            pool,
        );
        if let Some(unused) = pending {
            self.vm.unmap_internal_ranges(&[(unused.gva, unused.bytes)]);
        }
        match res {
            Ok(Some(old)) => {
                self.vm
                    .unmap_internal_ranges(&[(old.obj.gva, old.obj.bytes)]);
                Ok(())
            }
            Ok(None) => Ok(()),
            Err(e) => Err(e),
        }
    }

    /// Pre-size a brand-new M5 Max render sibling graph's targets, mesh storage, and plan pool
    /// outside `self.inner` before publishing it into `QueueInner::render_sibling`.
    fn presize_new_render_sibling(
        &self,
        ddev: &AuroraDrmDevice<kernel::drm::Registered>,
        sr: &mut SksmRenderGraph,
        render_targets: &[(SksmTargetLayout, uapi::drm_aurora_pkt_render)],
        need_m5_mesh: bool,
        max_m5_rend: Option<PoolGeometry>,
    ) -> Result {
        for (layout, _) in render_targets.iter() {
            let plan = sr
                .targets
                .plan_growth_unlocked(&self.fw, &self.vm, layout)
                .map_err(|r| r.err)?;
            if let Some(plan) = plan {
                let alloc = plan
                    .allocate(ddev, &self.fw, &self.vm)
                    .map_err(|r| r.err)?;
                let mut discard_out = KVec::with_capacity(2, GFP_KERNEL)?;
                sr.targets.install_growth(alloc, None, &mut discard_out);
                for obj in discard_out {
                    obj.discard(&self.vm);
                }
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
                let obj = GrownObj::new_render_pool(ddev, &self.fw, &self.vm, bytes)?;
                let pool = SksmPoolLayout::m5_with_blocks(
                    crate::chip::m5_board(),
                    true,
                    obj.gva,
                    geom.blocks,
                );
                let seeded = if pool.total as u64 != bytes {
                    Err(EINVAL)
                } else {
                    pool.seed_tables(obj.mem())
                };
                if let Err(e) = seeded {
                    self.vm.unmap_internal_ranges(&[(obj.gva, obj.bytes)]);
                    return Err(e);
                }
                let mut pending = Some(obj);
                let res = sr.install_render_pool_unlocked(
                    self.vm.id,
                    self.vm.asid(),
                    &mut pending,
                    geom.blocks,
                    pool,
                );
                if let Some(unused) = pending {
                    self.vm.unmap_internal_ranges(&[(unused.gva, unused.bytes)]);
                }
                match res {
                    Ok(Some(old)) => {
                        self.vm
                            .unmap_internal_ranges(&[(old.obj.gva, old.obj.bytes)]);
                    }
                    Ok(None) => {}
                    Err(e) => return Err(e),
                }
            }
        }
        Ok(())
    }

    /// Grow compute channel `ch`'s plan pool outside `self.inner` (draining outside `self.inner`
    /// if needed) and unmap any replaced pool outside `self.inner`.
    fn prepare_compute_pool_unlocked(
        &self,
        ddev: &AuroraDrmDevice<kernel::drm::Registered>,
        ch: usize,
        m5_geom: Option<PoolGeometry>,
        blocks: usize,
    ) -> Result {
        let need = {
            let g = self.inner.lock();
            if g.closed != Closed::Open || self.vm.is_faulted() {
                return Ok(());
            }
            let sc = match ch {
                0 => g.sksm_compute.as_deref(),
                _ => g.sksm_siblings.get(ch - 1).map(|s| &*s.graph),
            };
            sc.is_some_and(|sc| sc.pool_blocks() < blocks)
        };
        if !need {
            return Ok(());
        }
        let (obj, pool) = if let Some(geom) = m5_geom {
            let board = crate::chip::m5_board();
            let bytes = geom.backing_bytes()?;
            if SksmPoolLayout::m5_with_blocks(board, false, 0, geom.blocks).total != bytes {
                return Err(EINVAL);
            }
            let obj = GrownObj::new_pool(ddev, &self.fw, &self.vm, bytes as u64)?;
            let pool = SksmPoolLayout::m5_with_blocks(board, false, obj.gva, geom.blocks);
            if let Err(e) = pool.seed_tables(obj.mem()) {
                self.vm.unmap_internal_ranges(&[(obj.gva, obj.bytes)]);
                return Err(e);
            }
            (obj, pool)
        } else {
            if blocks > crate::rt::G17P_MAX_BLOCKS {
                return Err(EINVAL);
            }
            let bytes = SksmPoolLayout::g17p_with_blocks(false, 0, blocks).total as u64;
            let obj = GrownObj::new_g17p_pool(ddev, &self.fw, &self.vm, bytes)?;
            let pool = SksmPoolLayout::g17p_with_blocks(false, obj.gva, blocks);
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
                if g.closed != Closed::Open || self.vm.is_faulted() {
                    break Ok(None);
                }
                let slot = match ch {
                    0 => Some(self.stamp_slot.clone()),
                    _ => g.sksm_siblings.get(ch - 1).map(|s| s.slot.clone()),
                };
                let sc = match ch {
                    0 => g.sksm_compute.as_deref_mut(),
                    _ => g.sksm_siblings.get_mut(ch - 1).map(|s| &mut *s.graph),
                };
                match sc {
                    Some(sc) => (
                        sc.install_pool_unlocked(
                            self.vm.id,
                            self.vm.asid(),
                            &mut pending_obj,
                            blocks,
                            pool,
                        ),
                        slot.and_then(|s| s.latest_pending()),
                    ),
                    None => break Ok(None),
                }
            };
            match step {
                Ok(old) => break Ok(old),
                Err(e) if e == EAGAIN => {
                    let left_ms = deadline.saturating_sub(fence::now_ns()) / 1_000_000;
                    if left_ms == 0 || !self.fw.is_healthy() {
                        break Err(EAGAIN);
                    }
                    if let Some(f) = wait_fence {
                        if let Err(we) = shim::fence_wait(f.raw(), left_ms.min(50) as u32) {
                            if we == EINTR || we == ERESTARTSYS {
                                break Err(we);
                            }
                        }
                    } else {
                        fsleep(Delta::from_micros(50));
                    }
                }
                Err(e) => break Err(e),
            }
        };
        if let Some(unused) = pending_obj {
            self.vm.unmap_internal_ranges(&[(unused.gva, unused.bytes)]);
        }
        match res {
            Ok(Some(old)) => {
                self.vm
                    .unmap_internal_ranges(&[(old.obj.gva, old.obj.bytes)]);
                Ok(())
            }
            Ok(None) => Ok(()),
            Err(e) => Err(e),
        }
    }

    /// Prepare SKSM render pair `pair` outside `self.inner`: sweep retired targets, grow targets,
    /// allocate M5 mesh storage / G17P mesh TVB / M5 idle heap, and grow the render plan pool.
    #[allow(clippy::too_many_arguments)]
    fn prepare_render_pair_unlocked(
        &self,
        ddev: &AuroraDrmDevice<kernel::drm::Registered>,
        pair: usize,
        render_targets: &[(SksmTargetLayout, uapi::drm_aurora_pkt_render)],
        need_m5_mesh: bool,
        need_g17p_mesh: bool,
        max_m5_rend: Option<PoolGeometry>,
        g17p_rend_blocks: usize,
    ) -> Result {
        let is_m5 = self.spec.is_m5_family();
        /* 1. Sweep completed retired target objects outside `self.inner`. */
        let has_retired = {
            let g = self.inner.lock();
            if g.closed != Closed::Open || self.vm.is_faulted() {
                return Ok(());
            }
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
            for obj in swept {
                obj.discard(&self.vm);
            }
        }
        /* 2. Grow TPC & record targets outside `self.inner`. */
        for (layout, cmd_render) in render_targets.iter() {
            let plan = {
                let g = self.inner.lock();
                if g.closed != Closed::Open || self.vm.is_faulted() {
                    return Ok(());
                }
                let sr = match pair {
                    0 => g.sksm_render.as_deref(),
                    _ => g.render_sibling.as_ref().map(|s| &*s.graph),
                };
                match sr {
                    Some(sr) => sr.targets.plan_growth_unlocked(&self.fw, &self.vm, layout),
                    None => return Ok(()),
                }
            };
            let plan = match plan {
                Ok(Some(p)) => p,
                Ok(None) => continue,
                Err(r) => {
                    self.fw.warn_render_target(
                        r.err,
                        cmd_render,
                        &shim::RenderTargetBytes {
                            tilemap: layout.tilemap,
                            record: layout.record,
                            tpc: layout.tpc,
                            need: r.need,
                            avail: r.avail,
                        },
                    );
                    return Err(r.err);
                }
            };
            let alloc = match plan.allocate(ddev, &self.fw, &self.vm) {
                Ok(a) => a,
                Err(r) => {
                    self.fw.warn_render_target(
                        r.err,
                        cmd_render,
                        &shim::RenderTargetBytes {
                            tilemap: layout.tilemap,
                            record: layout.record,
                            tpc: layout.tpc,
                            need: r.need,
                            avail: r.avail,
                        },
                    );
                    return Err(r.err);
                }
            };
            let mut discard_out = KVec::with_capacity(2, GFP_KERNEL)?;
            let leftover = {
                let mut g = self.inner.lock();
                let sr = match pair {
                    0 => g.sksm_render.as_deref_mut(),
                    _ => g.render_sibling.as_mut().map(|s| &mut *s.graph),
                };
                if let Some(sr) = sr {
                    let busy = if sr.is_drained() {
                        None
                    } else {
                        sr.last_target_stamp
                    };
                    sr.targets.install_growth(alloc, busy, &mut discard_out);
                    None
                } else {
                    Some(alloc)
                }
            };
            if let Some(alloc) = leftover {
                alloc.discard(&self.vm);
            }
            for obj in discard_out {
                obj.discard(&self.vm);
            }
        }
        /* 3. M5 TA mesh storage buffer outside `self.inner`. */
        if need_m5_mesh {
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
                if let Some(storage) = leftover {
                    storage.discard(&self.vm);
                }
            }
        }
        self.prepare_tvb_unlocked(ddev, pair, need_g17p_mesh)?;
        /* 5. Render plan pool growth outside `self.inner` (M5 or G17P ray-query reservation). */
        if is_m5 {
            if let Some(geom) = max_m5_rend {
                self.prepare_render_pool_unlocked(ddev, pair, Some(geom), geom.blocks)?;
            }
        } else if g17p_rend_blocks > 0 {
            self.prepare_render_pool_unlocked(ddev, pair, None, g17p_rend_blocks)?;
        }
        Ok(())
    }

    /// Snapshot the binding and inventory, allocate without the queue lock, then
    /// revalidate against both backlog publication and firmware-driven growth.
    fn prepare_tvb_unlocked(
        &self,
        ddev: &AuroraDrmDevice<kernel::drm::Registered>,
        pair: usize,
        mesh: bool,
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
            let Ok(sr) = g.render_graph(pair) else {
                return Ok(());
            };
            let (target, idle) = if is_m5 {
                if sr.submitted == 0 || in_flight != 0 {
                    return Ok(());
                }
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
                    } else {
                        return Ok(());
                    }
                };
                (target, true)
            } else {
                let target = if mesh {
                    G17P_MESH_TVB_BLOCKS
                } else if sr.is_v26b123 {
                    return Ok(());
                } else if let Some(target) = sr.g17p_auto_tvb_target() {
                    target
                } else {
                    return Ok(());
                };
                let TvbStep::Grow { idle } = sr.tvb_growth(ddev, target, mesh) else {
                    return Ok(());
                };
                (target, idle)
            };
            let guard = sr.tvb_growth.lock();
            let blocks = sr.tvb_blocks + guard.grown;
            if blocks >= target {
                return Ok(());
            }
            let before = if is_m5 {
                let inventory = sr.m5_inventory();
                if target > sr.pb_layout.slots / 3
                    || !sr.pb_layout.m5_idle_inventory(inventory, blocks)
                {
                    return Ok(());
                }
                Some(inventory)
            } else {
                None
            };
            (
                sr.tvb_growth.clone(),
                sr.pb_token,
                blocks,
                target - blocks,
                sr.tvb_blk_bytes,
                sr.tvb_stride,
                before,
                mesh && idle && !is_m5,
            )
        };

        let mut made = PendingExtensions {
            vm: &self.vm,
            exts: KVec::new(),
        };
        let mut added = KVec::new();
        let admitted = |bytes| {
            ddev.registration_data_with(|reg| {
                let limit = reg.ledger.device_limit();
                limit == 0 || reg.ledger.device_used().saturating_add(bytes) <= limit - limit / 8
            })
        };
        let prepared = (|| -> Result {
            let count = want.div_ceil(TVB_EXTENSION_BLOCKS);
            growth.lock().exts.reserve(count, GFP_KERNEL)?;
            made.exts.reserve(count, GFP_KERNEL)?;
            added.reserve(want, GFP_KERNEL)?;
            tvb_chunks(want, !strict, |n| {
                let allocate = if is_m5 {
                    let bytes = (n * blk_bytes) as u64;
                    if !admitted(bytes) {
                        return Err(ENOMEM);
                    }
                    GrownObj::new_m5_blocks
                } else {
                    GrownObj::new_blocks
                };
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

        // PendingExtensions rolls back any uncommitted mappings after all guards drop.
        let mut g = self.inner.lock();
        if g.closed != Closed::Open || self.vm.is_faulted() {
            return Ok(());
        }
        let Ok(sr) = g.render_graph(pair) else {
            return Ok(());
        };
        if sr.pb_token != token || !Arc::ptr_eq(&growth, &sr.tvb_growth) {
            return Ok(());
        }
        let mut guard = growth.lock();
        let idle = sr.is_drained();
        let installed = prepared.and_then(|()| {
            let _gate = self.fw.kick_gate(true)?.ok_or(EAGAIN)?;
            if !self.fw.is_healthy()
                || self.fw.reset_generation() != generation
                || sr.tvb_blocks + guard.grown != blocks
            {
                return Err(EAGAIN);
            }
            if !idle && !admitted(0) {
                return Err(ENOMEM);
            }
            if let Some(inventory) = before {
                if !idle || sr.m5_inventory() != inventory {
                    return Err(EAGAIN);
                }
                sr.install_idle_heap(blocks, added.iter().copied(), inventory[2] as usize);
                // SAFETY: aligned control word of the drained graph under the kick gate.
                unsafe {
                    let reset = sr.pb_graph.cpu.add(SksmRenderGraph::M5_PB_RESET);
                    core::ptr::write_volatile(reset.cast(), 1u32.to_le());
                }
                shim::dsb_sy();
            } else {
                sr.install_tvb_growth(blocks, &added, idle)?;
            }
            made.commit(&mut guard, added.len());
            Ok(())
        });
        if should_defer_tvb(&installed, added.len(), want) {
            sr.tvb_deferred = Some(Instant::<Monotonic>::now());
        }
        if strict && idle {
            installed?;
        }
        Ok(())
    }

    /// Grow render pair `pair`'s plan pool outside `self.inner` (draining outside `self.inner` if
    /// used and still running) and unmap any replaced pool outside `self.inner`.
    fn prepare_render_pool_unlocked(
        &self,
        ddev: &AuroraDrmDevice<kernel::drm::Registered>,
        pair: usize,
        m5_geom: Option<PoolGeometry>,
        blocks: usize,
    ) -> Result {
        let need = {
            let g = self.inner.lock();
            if g.closed != Closed::Open || self.vm.is_faulted() {
                return Ok(());
            }
            let sr = match pair {
                0 => g.sksm_render.as_deref(),
                _ => g.render_sibling.as_ref().map(|s| &*s.graph),
            };
            sr.is_some_and(|sr| {
                if let Some(geom) = m5_geom {
                    !sr.plan_pool_holds(&geom)
                } else {
                    blocks > sr.g17p_pool_blocks()
                }
            })
        };
        if !need {
            return Ok(());
        }
        let (obj, pool) = if let Some(geom) = m5_geom {
            m5_render_pool_fits(&geom)?;
            let bytes = geom.backing_bytes()? as u64;
            let obj = GrownObj::new_render_pool(ddev, &self.fw, &self.vm, bytes)?;
            let pool = SksmPoolLayout::m5_with_blocks(
                crate::chip::m5_board(),
                true,
                obj.gva,
                geom.blocks,
            );
            let seeded = if pool.total as u64 != bytes {
                Err(EINVAL)
            } else {
                pool.seed_tables(obj.mem())
            };
            if let Err(e) = seeded {
                self.vm.unmap_internal_ranges(&[(obj.gva, obj.bytes)]);
                return Err(e);
            }
            (obj, pool)
        } else {
            if blocks > crate::rt::G17P_MAX_BLOCKS {
                return Err(EINVAL);
            }
            let bytes = SksmPoolLayout::g17p_with_blocks(true, 0, blocks).total as u64;
            let obj = GrownObj::new_g17p_pool(ddev, &self.fw, &self.vm, bytes)?;
            let pool = SksmPoolLayout::g17p_with_blocks(true, obj.gva, blocks);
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
                if g.closed != Closed::Open || self.vm.is_faulted() {
                    break Ok(None);
                }
                let slot = match pair {
                    0 => Some(self.render_stamp_slot.clone()),
                    _ => g.render_sibling.as_ref().map(|s| s.slot.clone()),
                };
                let sr = match pair {
                    0 => g.sksm_render.as_deref_mut(),
                    _ => g.render_sibling.as_mut().map(|s| &mut *s.graph),
                };
                match sr {
                    Some(sr) => (
                        sr.install_render_pool_unlocked(
                            self.vm.id,
                            self.vm.asid(),
                            &mut pending_obj,
                            blocks,
                            pool,
                        ),
                        slot.and_then(|s| s.latest_pending()),
                    ),
                    None => break Ok(None),
                }
            };
            match step {
                Ok(old) => break Ok(old),
                Err(e) if e == EAGAIN => {
                    let left_ms = deadline.saturating_sub(fence::now_ns()) / 1_000_000;
                    if left_ms == 0 || !self.fw.is_healthy() {
                        break Err(EAGAIN);
                    }
                    if let Some(f) = wait_fence {
                        if let Err(we) = shim::fence_wait(f.raw(), left_ms.min(50) as u32) {
                            if we == EINTR || we == ERESTARTSYS {
                                break Err(we);
                            }
                        }
                    } else {
                        fsleep(Delta::from_micros(50));
                    }
                }
                Err(e) => break Err(e),
            }
        };
        if let Some(unused) = pending_obj {
            self.vm.unmap_internal_ranges(&[(unused.gva, unused.bytes)]);
        }
        match res {
            Ok(Some(old)) => {
                self.vm
                    .unmap_internal_ranges(&[(old.obj.gva, old.obj.bytes)]);
                Ok(())
            }
            Ok(None) => Ok(()),
            Err(e) => Err(e),
        }
    }

    /// Take other queues' idle second render pairs back while the open queues need more render
    /// graphs than there are, claimed ones not bound yet first, as stock does when it opens a
    /// queue (`reclaim_sibling`, g17/queue/admission.rs:797-820, 1378-1384). Releases reclaimed
    /// graphs and retired timestamps AFTER dropping `render_sibling_owners` so that mutex never
    /// nests `vm.inner` or `drm_gem_shmem_vunmap()`.
    fn reclaim_render_siblings(&self) {
        type Reclaimed = (RenderSibling, Arc<Vm>, Arc<Firmware>);
        let mut reclaimed: [Option<Reclaimed>; crate::fw::SKSM_RENDER_GRAPH_SLOTS] =
            [const { None }; crate::fw::SKSM_RENDER_GRAPH_SLOTS];
        let mut reclaimed_len = 0usize;
        {
            let mut owners = self.fw.render_sibling_owners().lock();
            for bound in [false, true] {
                let mut i = 0;
                while i < owners.len()
                    && self.fw.render_pair_demand(owners.len())
                        > crate::fw::SKSM_RENDER_GRAPH_SLOTS
                {
                    // SAFETY: a queue in the list stays alive while it is there (`SiblingOwner`),
                    // and the list's lock is held.
                    let q = unsafe { &*owners[i].0 };
                    let taken = match q.inner.try_lock() {
                        Some(mut g)
                            if g.render_sibling.is_some() == bound && !q.render_busy(&g, 1) =>
                        {
                            g.render_sibling_claimed = false;
                            g.last_fs_kick[1] = None;
                            g.render_order[1] = 0;
                            g.forget_live(1, q.spec.render_pairs());
                            Some((g.render_sibling.take(), q.vm.clone(), q.fw.clone()))
                        }
                        _ => None,
                    };
                    let Some((sib, vm, fw)) = taken else {
                        i += 1;
                        continue;
                    };
                    owners.swap_remove(i);
                    if let Some(sib) = sib {
                        if let Some(dst) = reclaimed.get_mut(reclaimed_len) {
                            *dst = Some((sib, vm, fw));
                            reclaimed_len += 1;
                        }
                    }
                }
            }
        }
        for (mut sib, vm, fw) in reclaimed.into_iter().flatten() {
            /* An open queue's idle pair: its context is not closed, so not killed. */
            if Self::release_sksm_render_of(&fw, &vm, sib.graph, &sib.slot, &mut sib.claim, false) {
                vm.note_quarantine();
            }
            sib.slot.drain_retired_timestamps();
        }
    }

    /// M5: build a sibling compute channel for the queue on the backlog worker, outside its lock
    /// (`prebuild`), as stock adds one on its publication worker when its compute fans out and
    /// every bound channel is busy (`try_add_compute_sibling`, g17/runtime.rs:2268-2360, 4995):
    /// under the KICK's QID claim, a QID, a stamp slot for it, and a compute
    /// graph on it, the QID's pooled one where it has one.
    fn build_compute_sibling(
        &self,
        ddev: &AuroraDrmDevice<kernel::drm::Registered>,
        claim: QuotaClaim,
    ) -> Result<ComputeSibling> {
        let qid = self.fw.alloc_qid()?;
        let slot = match Arc::pin_init(StampSlot::new(qid, self.vm.status_page_ptr()), GFP_KERNEL) {
            Ok(slot) => slot,
            Err(e) => {
                self.fw.free_qid(qid);
                return Err(e);
            }
        };
        slot.set_usage(self.usage.clone());
        /* The queue's watchdog allowance, as its primary channel's. */
        slot.set_allowance(self.stamp_slot.allowance_ms());
        let graph = match SksmComputeGraph::checkout_or_create(
            ddev,
            &self.fw,
            &self.vm,
            self.spec,
            qid,
            &self.policy,
            self.owner_pid,
            self.sksm_ctx()?,
            &slot,
        ) {
            Ok(graph) => graph,
            Err(e) => {
                self.fw.finish_slot(qid);
                self.fw.free_qid(qid);
                return Err(e);
            }
        };
        Ok(ComputeSibling {
            graph,
            slot,
            claim: Some(claim),
        })
    }

    /// Give back a sibling channel built but not bound (`prebuild`).
    fn unbuild_compute_sibling(&self, mut sib: ComputeSibling) {
        let qid = sib.graph.qid;
        if !self.release_sksm_compute(sib.graph, &sib.slot, &mut sib.claim, false) {
            self.fw.free_qid(qid);
        }
    }

    /// The queue's firmware context (SKSM).
    fn sksm_ctx(&self) -> Result<&Arc<SksmContext>> {
        self.sksm_ctx.as_ref().ok_or(ENODEV)
    }

    /// Release the queue's context as its drop begins, once its graphs drained: firmware's
    /// scheduling state of it goes (SchedulerStateRelease, naming its scheduler page), as stock's
    /// teardown releases a context once its queues are idle (g17/runtime/teardown.rs:105-140),
    /// before any of its graphs can go to another owner. `used`: a graph published work naming
    /// it. A killed context is not released, nor one whose graphs did not drain or have a
    /// channel-error ack firmware has not taken: their releases kill it. Nor one whose compute
    /// `failed` (`compute_fault_pending`): stock kills such a context (`kill_route`,
    /// g17/runtime/compute_exit.rs:124-134), and its graphs' release does. One firmware does not
    /// release is killed. A killed context's graphs go to the quarantine.
    fn release_context(
        &self,
        used: bool,
        failed: bool,
        drained: impl Fn() -> bool,
        acks_pending: impl Fn(&Firmware) -> bool,
    ) {
        let Some(ctx) = self.sksm_ctx.as_ref() else {
            return;
        };
        if used {
            ctx.note_published();
        }
        if !ctx.published.load(Ordering::Relaxed) || ctx.killed() || failed {
            return;
        }
        let mut done = false;
        for _ in 0..10000 {
            if !self.fw.is_healthy() {
                return;
            }
            if drained() {
                done = true;
                break;
            }
            fsleep(Delta::from_micros(50));
        }
        self.fw.post_channel_error_acks();
        if !done || acks_pending(&self.fw) {
            return;
        }
        ctx.release_scheduler_state((u64::from(self.qid) + 1) | (1u64 << 62));
    }

    /// Give compute channel graph `sc` back once firmware is done with it, as the queue's drop
    /// does for each of its channels: to the pool when it drained and firmware released its
    /// state, else into the quarantine with `claim`. `slot` is the channel's stamp slot; `failed`,
    /// that the queue's context's compute failed (`graph_release`). True when the graph went to
    /// the quarantine, which keeps its QID and the VM.
    fn release_sksm_compute(
        &self,
        mut sc: KBox<SksmComputeGraph>,
        slot: &StampSlot,
        claim: &mut Option<QuotaClaim>,
        failed: bool,
    ) -> bool {
        let qid = sc.qid;
        let mut kept = false;
        let mut drained = sc.is_drained() && sc.pool_settled();
        if !drained && self.fw.is_healthy() {
            for _ in 0..10000 {
                if sc.is_drained() && sc.pool_settled() {
                    drained = true;
                    break;
                }
                if !self.fw.is_healthy() {
                    break;
                }
                fsleep(Delta::from_micros(50));
            }
        }
        self.vm.release_sksm_wns_of(slot);
        sc.stamp_base = slot.current_stamp();
        /* Released directly only once a channel-error ack of the queue is on the ring
         * ahead of the release, which firmware then consumes first; otherwise the
         * quarantine holds the graph until firmware consumed the ack. */
        self.fw.post_channel_error_acks();
        let ack_unposted = self.fw.channel_ack_pending(&[qid], true);
        let route = graph_release(
            self.fw.is_healthy(),
            self.fw.stopped(),
            drained,
            ack_unposted,
            sc.ctx.killed(),
            failed,
            !sc.is_m5 && slot.traversal_running(),
        );
        if route == GraphRelease::Release {
            if sc.submitted > 0 {
                /* Firmware's scheduling state of the queue's context goes once all its graphs
                 * are released (`release_context`). */
                sc.ctx.note_published();
                let fl_ok = !sc.pool_used || sc.ctx.release_freelist(sc.fl_gen, sc.fl_slot);
                if fl_ok {
                    self.fw.finish_slot(qid);
                    sc.reset_for_pool();
                    sc.unbind_vm(&self.vm);
                    /* Its kicks ran: firmware bound the queue to this owner's context. */
                    drop(sc.ctx.consumed());
                    self.fw.return_sksm_comp_graph(sc);
                    /* This owner published on its own scheduler page (G17P binds it at the
                     * first kick): a killed predecessor's page can go. */
                    self.fw.release_killed_sched_page(qid);
                } else {
                    /* Release timed out: keep VM/ASID pinned (user BOs go to the scratch page
                     * once userspace has released the VM and no queue uses it). The context is
                     * killed, by the watchdog already or here. */
                    let kill_cookie = sc.ctx.kill(
                        (u64::from(qid) + 1) | (sc.submitted.wrapping_add(1) << 16),
                        true,
                        failed,
                    );
                    self.fw.log_sksm_quarantine(
                        "compute",
                        qid,
                        self.vm.asid(),
                        true,
                        sc.submitted,
                        sc.item_prod,
                        sc.read_item_done(),
                    );
                    sc.kill_cookie = kill_cookie;
                    sc.quarantine_rgen = self.fw.reset_generation();
                    sc.pinned_vm = Some(self.vm.clone());
                    sc.quarantine_claim = claim.take();
                    kept = true;
                    self.fw.quarantine_sksm_comp_graph(sc);
                }
            } else {
                self.fw.finish_slot(qid);
                sc.restore_default_pool();
                sc.unbind_vm(&self.vm);
                self.fw.return_sksm_comp_graph(sc);
            }
        } else if let GraphRelease::Quarantine { kill } = route {
            /* Undrained, or firmware cannot take the release because it is unhealthy but
             * still running. Ask a healthy firmware to stop this compute context before
             * quarantining so abandoned queues do not accumulate live scheduler state on
             * RTKit; an unhealthy one keeps the graph until it stops (shutdown). */
            let kill_cookie = sc.ctx.kill(
                (u64::from(qid) + 1) | (sc.submitted.wrapping_add(1) << 16),
                kill,
                failed,
            );
            /* Keep VM/ASID pinned (user BOs go to the scratch page once userspace has
             * released the VM and no queue uses it) so firmware never triggers an
             * unmapped-ASID recovery storm. */
            self.fw.log_sksm_quarantine(
                "compute",
                qid,
                self.vm.asid(),
                drained,
                sc.submitted,
                sc.item_prod,
                sc.read_item_done(),
            );
            sc.kill_cookie = kill_cookie;
            sc.quarantine_rgen = self.fw.reset_generation();
            sc.pinned_vm = Some(self.vm.clone());
            sc.quarantine_claim = claim.take();
            kept = true;
            self.fw.quarantine_sksm_comp_graph(sc);
        } else {
            self.fw.finish_slot(qid);
            sc.unbind_vm(&self.vm);
            drop(sc);
        }
        kept
    }

    /// Give render graph `sr` back once firmware is done with it, as the queue's drop does for
    /// each of its render pairs: to the pool when it drained and firmware released its state,
    /// else into the quarantine with `claim`. `slot` is the pair's stamp slot; `failed`, that the
    /// queue's context's compute failed (`graph_release`). True when the graph went to the
    /// quarantine, which keeps the VM.
    fn release_sksm_render(
        &self,
        sr: KBox<SksmRenderGraph>,
        slot: &StampSlot,
        claim: &mut Option<QuotaClaim>,
        failed: bool,
    ) -> bool {
        Self::release_sksm_render_of(&self.fw, &self.vm, sr, slot, claim, failed)
    }

    fn release_sksm_render_of(
        fw: &Arc<Firmware>,
        vm: &Arc<Vm>,
        mut sr: KBox<SksmRenderGraph>,
        slot: &StampSlot,
        claim: &mut Option<QuotaClaim>,
        failed: bool,
    ) -> bool {
        let mut kept = false;
        let mut drained = sr.is_drained();
        if !drained && fw.is_healthy() {
            for _ in 0..10000 {
                if sr.is_drained() {
                    drained = true;
                    break;
                }
                if !fw.is_healthy() {
                    break;
                }
                fsleep(Delta::from_micros(50));
            }
        }
        sr.unpublish_tvb();
        vm.release_sksm_wns_of(slot);
        sr.stamp_base = slot.current_stamp();
        let slot_id = sr.slot_id;
        /* As for compute: an unposted ack keeps the pair in the quarantine. */
        fw.post_channel_error_acks();
        let ack_unposted = fw.channel_ack_pending(&sr.qids(), true);
        let route = graph_release(
            fw.is_healthy(),
            fw.stopped(),
            drained,
            ack_unposted,
            sr.ctx.killed(),
            failed,
            false,
        );
        if route == GraphRelease::Release {
            if sr.queues_published() {
                /* As for compute: the context's scheduling state goes with the queue. */
                sr.ctx.note_published();
                let fl_ok = !sr.plan_pool_used || sr.ctx.release_freelist(sr.fl_gen, sr.fl_slot);
                if fl_ok {
                    fw.finish_slot(sr.fs_qid);
                    sr.reset_for_pool(fw);
                    sr.unbind_vm(vm);
                    /* As for compute: firmware bound the pair to this owner's context. */
                    drop(sr.ctx.consumed());
                    let qids = sr.qids();
                    fw.return_sksm_render_graph(slot_id, Some(sr));
                    /* As for compute (G17P binds the page at the first kick). */
                    for qid in qids {
                        fw.release_killed_sched_page(qid);
                    }
                } else {
                    /* Release timed out: ask firmware to stop the context and quarantine until
                     * reclaimed. */
                    let kill_cookie = sr.ctx.kill(
                        (u64::from(sr.fs_qid) + 1)
                            | (sr.submitted.wrapping_add(1) << 16)
                            | (1u64 << 63),
                        true,
                        failed,
                    );
                    let (d_ta, d_fs) = sr.read_pair_done();
                    fw.log_sksm_quarantine(
                        "render",
                        sr.fs_qid,
                        vm.asid(),
                        true,
                        sr.submitted,
                        (sr.ta_item_prod << 16) | (sr.fs_item_prod & 0xffff),
                        (d_ta << 16) | (d_fs & 0xffff),
                    );
                    sr.kill_cookie = kill_cookie;
                    sr.quarantine_rgen = fw.reset_generation();
                    sr.pinned_vm = Some(vm.clone());
                    sr.quarantine_claim = claim.take();
                    kept = true;
                    fw.quarantine_sksm_render_graph(slot_id, sr);
                }
            } else {
                fw.finish_slot(sr.fs_qid);
                sr.unbind_vm(vm);
                fw.return_sksm_render_graph(slot_id, Some(sr));
            }
        } else if let GraphRelease::Quarantine { kill } = route {
            /* Undrained, or unhealthy firmware that still runs: ContextKill (healthy
             * firmware only) and quarantine until reclaimed or firmware stops. */
            let kill_cookie = sr.ctx.kill(
                (u64::from(sr.fs_qid) + 1) | (sr.submitted.wrapping_add(1) << 16) | (1u64 << 63),
                kill,
                failed,
            );
            let (d_ta, d_fs) = sr.read_pair_done();
            fw.log_sksm_quarantine(
                "render",
                sr.fs_qid,
                vm.asid(),
                drained,
                sr.submitted,
                (sr.ta_item_prod << 16) | (sr.fs_item_prod & 0xffff),
                (d_ta << 16) | (d_fs & 0xffff),
            );
            sr.kill_cookie = kill_cookie;
            sr.quarantine_rgen = fw.reset_generation();
            sr.pinned_vm = Some(vm.clone());
            sr.quarantine_claim = claim.take();
            kept = true;
            fw.quarantine_sksm_render_graph(slot_id, sr);
        } else {
            fw.finish_slot(sr.fs_qid);
            sr.unbind_vm(vm);
            drop(sr);
            fw.return_sksm_render_graph(slot_id, None);
        }
        kept
    }

    /// `QUEUE_DESTROY`: refuse further kicks. As in stock (`file.rs` queue_destroy), the
    /// queue's fences end only through completion or a GPU recovery, never here; dropping the
    /// queue returns or quarantines its pipes and graphs.
    pub(crate) fn destroy(&self) {
        self.inner.lock().destroyed = true;
    }

    /// Give back what a close took (`QueueInner::take_held`) once firmware is done with it: the
    /// Classic compute pipe, or the queue's context and then each SKSM graph, to its pool or into
    /// the quarantine (`release_context`, `release_sksm_compute`, `release_sksm_render`). The
    /// queue's drop runs it, and so does the kernel's close for an open client
    /// (`close_for_open_client`). Claims move into a quarantine with what they count; what is
    /// left for the close to finish is returned (`finish_held`).
    fn release_held(&self, held: Held) -> Released {
        let Held {
            comp_pipe,
            sksm_comp,
            sksm_siblings,
            sksm_rend,
            rend_sib,
            mut qid_claim,
            mut rend_claim,
        } = held;
        let mut keep_qid_quarantined = false;
        let mut quarantined_vm = false;
        if let Some(mut pipe) = comp_pipe {
            // SAFETY: offsets lie within `fw_scratch` (`CL_PIPE_SCRATCH_BYTES` = 0x5000).
            let drained = unsafe {
                self.fw.classic_qstate_idle(
                    pipe.fw_scratch.cpu.add(CL_QSTATE_OFF),
                    pipe.fw_scratch.cpu.add(CL_USER_STAMP_OFF),
                    pipe.last_target,
                )
            };
            pipe.stamp_base = self.stamp_slot.current_stamp();
            if drained {
                self.fw.finish_slot(self.event_id);
                self.fw.return_classic_comp_pipe(pipe);
            } else {
                /* The slot stays registered: the job's fence ends when it completes or a GPU
                 * recovery drops it, and the quarantine reclaim finishes the slot. */
                /* The last job may still run in this VM: keep the pipe and its QID out of use
                 * and the VM (ASID, page tables) alive until firmware reclaims the pipe. */
                keep_qid_quarantined = true;
                quarantined_vm = true;
                self.fw
                    .quarantine_classic_comp_pipe(pipe, self.vm.clone(), qid_claim.take());
            }
        } else {
            if self.fw.is_classic_recovering() {
                for _ in 0..12_000 {
                    if !self.fw.is_classic_recovering() || !self.fw.is_healthy() {
                        break;
                    }
                    fsleep(Delta::from_millis(1));
                }
            }
            /* Whether the context's compute failed: the firmware failed a command of a compute
             * queue of it and still holds commands of it (stock `compute_failed`,
             * g17/runtime/compute_exit.rs:742-747). Its context is then killed, once, and none of
             * its graphs goes back before the kill is acknowledged (`graph_release`,
             * `quarantine_settled`). */
            let failed = sksm_siblings
                .iter()
                .any(|s| s.graph.fault_pending(s.slot.compute_fault()))
                || sksm_comp
                    .as_deref()
                    .is_some_and(|g| g.fault_pending(self.stamp_slot.compute_fault()));
            /* The queue's context first, before any graph can go to another owner. */
            {
                let comps = || {
                    Iterator::chain(
                        sksm_siblings.iter().map(|s| &*s.graph),
                        sksm_comp.as_deref(),
                    )
                };
                let rends =
                    || Iterator::chain(rend_sib.iter().map(|s| &*s.graph), sksm_rend.as_deref());
                self.release_context(
                    comps().any(|g| g.submitted > 0) || rends().any(|g| g.queues_published()),
                    failed,
                    || comps().all(|g| g.is_drained() && g.pool_settled())
                        && rends().all(|g| g.is_drained()),
                    |fw| {
                        comps().any(|g| fw.channel_ack_pending(&[g.qid], true))
                            || rends().any(|g| fw.channel_ack_pending(&g.qids(), true))
                    },
                );
            }
            /* Siblings before the primary, as stock tears a queue's channels down
             * (`rollback_unpublished_compute`, g17/runtime.rs:1311-1320). */
            for mut sib in sksm_siblings {
                let qid = sib.graph.qid;
                let kept = self.release_sksm_compute(sib.graph, &sib.slot, &mut sib.claim, failed);
                sib.slot.drain_retired_timestamps();
                if !kept {
                    self.fw.free_qid(qid);
                }
                quarantined_vm |= kept;
            }
            if let Some(sc) = sksm_comp {
                keep_qid_quarantined =
                    self.release_sksm_compute(sc, &self.stamp_slot, &mut qid_claim, failed);
                quarantined_vm |= keep_qid_quarantined;
            }
            /* The second render pair before the queue's own, as compute siblings go first. */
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
        Released {
            keep_qid: keep_qid_quarantined,
            quarantined_vm,
            qid_claim,
            rend_claim,
        }
    }

    /// Finish a close (`release_held`): the queue's QID goes back unless a quarantine keeps it,
    /// the pooled graphs may go idle, the queue no longer counts as open, and its claims go back.
    fn finish_held(&self, released: Released) {
        let Released {
            keep_qid,
            qid_claim,
            rend_claim,
            ..
        } = released;
        if !keep_qid {
            self.fw.free_qid(self.qid);
        }
        if !self.spec.is_classic() {
            /* The graphs returned above, and any pooled compute graph of the QID freed above,
             * can now go idle. */
            self.fw.arm_sksm_idle_shrink(SKSM_GRAPH_IDLE_SHRINK);
            self.fw.note_sksm_queue(false);
        }
        drop(rend_claim);
        drop(qid_claim);
    }

    /// G17P: close the queue for its client, which still holds it, once its VM failed as its
    /// own: a GPU recovery found it guilty, a compute fault failed its command, or the watchdog
    /// did. Stock closes such a context's queues on its client's behalf after a restart, as the
    /// client's own close would (`close_failed_owners` and `close_for_open_client`,
    /// g17/runtime/compute_exit.rs:489-550; who, `failed_open_owner`). Nothing of the VM runs
    /// again: every later KICK of it fails (`Vm::is_faulted`). But a client that keeps its queue
    /// open after its lost device kept the queue's graphs bound to firmware, with whatever the
    /// firmware's handling of the fault left in them, until it closed the queue.
    ///
    /// The close is the queue's own (`release_held`, as its drop runs it): the queue's context is
    /// released, or killed with its undrained graphs quarantined; each drained graph goes back
    /// to its pool; its QID and claims go back, and it no longer counts as open (`finish_held`).
    /// Its kept kicks fail with EIO, as all of the failed VM's work does, and the admission place
    /// of a kept A18 Pro mesh render ends. The queue stays attached to its VM, which keeps its
    /// ASID, and keeps its context, the scheduler page allocated, until its client closes it, as
    /// stock holds a context for its open client (`Context::held_by_open_client`). Unlike stock,
    /// the context's scheduler state is released now, not at that close: here a graph goes back
    /// to its pool only after it (`release_context`). That close, the queue's drop, finds the
    /// firmware state taken (`Closed`): it releases, kills and frees none of it again.
    ///
    /// Runs on the queue's backlog worker, which a recovery, a compute fault or the watchdog
    /// tells (`StampSlot::kick_worker`), never during a recovery: `Some(Next::Later)` while one
    /// runs.
    fn close_for_open_client(&self) -> Option<Next> {
        let g17p = !self.spec.is_classic() && !self.spec.is_m5_family();
        /* Every pass of the worker asks: a VM that did not fail costs no lock. */
        let vm_failed = self.vm.is_faulted();
        if !g17p || !vm_failed {
            return None;
        }
        let held = {
            let mut g = self.inner.lock();
            /* Not once its client destroyed it, or its drop took the worker. */
            let open = !g.destroyed && g.worker.is_some() && g.closed == Closed::Open;
            let holds = g.sksm_compute.is_some()
                || g.sksm_render.is_some()
                || !g.sksm_siblings.is_empty()
                || g.render_sibling.is_some();
            match failed_open_owner(
                g17p,
                vm_failed,
                open,
                holds,
                self.fw.is_healthy(),
                self.fw.is_classic_recovering(),
            ) {
                OpenOwner::Keep => return None,
                OpenOwner::Later => return Some(Next::Later),
                OpenOwner::Close => {}
            }
            if !g.closed.close(true) {
                return None;
            }
            g.mesh_ticket = [None, None];
            g.take_held()
        };
        self.cancel_backlog(EIO);
        let released = self.release_held(held);
        let quarantined = released.quarantined_vm;
        if quarantined {
            /* A quarantine holds the VM from now on; the queue detaches from it at its drop
             * (`Vm::note_queue_detached`). */
            self.vm.note_quarantine();
        }
        self.finish_held(released);
        self.fw.note_closed_for_open_client(
            self.qid,
            self.vm.asid(),
            self.fw.reset_generation(),
            quarantined,
        );
        None
    }
}

#[pinned_drop]
impl PinnedDrop for Queue {
    fn drop(self: Pin<&mut Self>) {
        /* No kept kick publishes from here on, so none claims the second pair again; then out of
         * the second-pair list before anything else (`SiblingOwner`). */
        if let Some(saved) = self.pending_kick.lock().take() {
            self.abandon_kick(saved);
        }
        self.close_backlog();
        self.unclaim_render_sibling();
        let of = self.out_fence.swap(core::ptr::null_mut(), Ordering::AcqRel);
        // SAFETY: `out_fence` holds only `OutFence::into_raw` pointers, owned by the slot.
        drop(unsafe { shim::OutFence::from_raw(of) });
        /* Only the first close gives the firmware state back: nothing when the kernel closed the
         * queue for its open client already (`close_for_open_client`). */
        let held = {
            let mut g = self.inner.lock();
            g.closed.close(false).then(|| g.take_held())
        };
        let released = held.map(|held| self.release_held(held));
        /* A slot still registered (its pipe or graph quarantined) keeps its pending fences;
         * only the progress page, freed with this queue, is detached from it. */
        self.progress_timeline.detach();
        self.stamp_slot.drain_retired_timestamps();
        self.render_stamp_slot.drain_retired_timestamps();
        if self.spec.is_classic() {
            self.vm.drain_classic_render_timestamps();
        }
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
            for slot in sib_slots.into_iter().flatten() {
                slot.drain_retired_timestamps();
            }
        }
        crate::shim::vma_revoke(self.progress_bo.as_raw(), self.owner_file);
        crate::shim::vma_revoke(self.ring_bo.as_raw(), self.owner_file);
        /* Firmware may have seen the VM's ASID up to here. */
        self.vm.note_asid_fence(self.fw.control_fence());
        Vm::note_queue_detached(
            &self.vm,
            released.as_ref().is_some_and(|r| r.quarantined_vm),
        );
        if let Some(released) = released {
            self.finish_held(released);
        }
    }
}

#[kernel::macros::kunit_tests(aurora_render_overlap)]
mod render_overlap_tests {
    use super::*;

    #[test]
    fn test_upper_half_render_hazard() {
        let mut live = KVVec::new();
        assert!(live.resize(64, None, GFP_KERNEL).is_ok());
        let mut ranges = ring::Attachments {
            ranges: [(0, 0); ring::MAX_ATTACHMENTS],
            count: 1,
        };
        ranges.ranges[0] = (0x1000, 0x2000);
        let footprint = Footprint { ranges, whole: false };
        let kick = (7, 105);
        live[33] = Some(LiveRender {
            stamp: 33,
            seq: 33,
            ord: 33,
            fs_kick: kick,
            footprint,
        });

        // An older exact prefix leaves stamp 33 uncovered on a single pair.
        let lookup = |pairs, retired, pair, after| {
            find_live_render_overlap(&live, pairs, retired, &footprint, pair, after)
        };
        let pending = [32, u64::MAX];
        assert_eq!(lookup(1, pending, Some(0), 32), Some((0, kick, 33)));
        assert_eq!(lookup(1, pending, None, 32), Some((0, kick, 33)));
        assert_eq!(lookup(1, pending, Some(0), 33), None);
        assert_eq!(lookup(1, [33, u64::MAX], Some(0), 32), None);

        // The same slot belongs to the sibling on a two-pair queue.
        assert_eq!(lookup(2, [0, 32], Some(0), 32), None);
        assert_eq!(lookup(2, [0, 32], Some(1), 32), Some((1, kick, 33)));
    }

    #[test]
    fn test_tvb_defer_ignores_eagain_race() {
        assert!(!should_defer_tvb(&Ok(()), 20, 20));
        assert!(!should_defer_tvb(&Err(EAGAIN), 20, 20));
        assert!(should_defer_tvb(&Ok(()), 10, 20));
        assert!(should_defer_tvb(&Err(ENOMEM), 20, 20));
        assert!(should_defer_tvb(&Err(ENOSPC), 20, 20));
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
        let split = Footprint {
            whole: false,
            ..whole
        };
        let entry = |stamp, footprint| {
            Some(LiveRender {
                stamp,
                seq: stamp,
                ord: stamp,
                fs_kick: (7, stamp),
                footprint,
            })
        };
        // render.tvb reuses one whole target without a render barrier.
        let live = [entry(2, whole), entry(1, split)];
        assert!(!render_covered(&cmd));
        assert_eq!(prior_fragment(&live, &whole, 1, 3, true), None);
        assert_eq!(prior_fragment(&live, &whole, 0, 3, true), Some((7, 1)));
        assert_eq!(prior_fragment(&live, &split, 0, 3, true), Some((7, 2)));
        assert_eq!(prior_fragment(&live, &whole, 1, 3, false), Some((7, 2)));
        // Either explicit render prefix bypasses the whole-pass exception.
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
            StampSlot::new_with_base(0, 0, core::ptr::null_mut()),
            GFP_KERNEL,
        )?;
        let (published, stamp) = slot.push(true)?;
        let mut outputs = KickOutputs::default();
        outputs.stack[0] = Some((
            timeline.clone(),
            uapi::drm_aurora_sync_type_DRM_AURORA_SYNC_TIMELINE_SYNCOBJ,
            1,
            Some(FenceChain::new()?),
        ));
        outputs.len = 1;
        outputs.published = true;
        let request = uapi::drm_aurora_kick {
            prod_bytes: 32,
            out_sync_count: 1,
            ..Default::default()
        };
        let mut saved = PendingKick {
            caller: ARef::from(&**kernel::current!()),
            request,
            outputs,
            fence: Some(shim::OutFence::new().ok_or(ENOMEM)?),
        };

        if !saved.matches(&request) || timeline.fence_get().is_some() {
            return Ok(false);
        }
        let another = uapi::drm_aurora_kick {
            prod_bytes: 64,
            ..request
        };
        if saved.matches(&another) {
            return Ok(false);
        }
        // Terminal retry failure uses the prepared nodes and waits for the published prefix.
        let failed = saved
            .fence
            .take()
            .ok_or(EINVAL)?
            .arm(&[published.raw()], Some(EIO));
        saved.outputs.attach(failed.clone(), None)?;
        let point = timeline
            .fence_get()
            .ok_or(EINVAL)?
            .chain_find_seqno(1)?
            .ok_or(EINVAL)?;
        if shim::fence_is_signaled(point.raw()) {
            return Ok(false);
        }
        slot.retire_hardirq(stamp, 1);
        Ok(shim::fence_is_signaled(point.raw())
            && shim::fence_error(failed.raw()) == EIO.to_errno())
    }

    #[test]
    fn test_g17p_partial_replay_reselects_before_sleep() {
        let gate = shim::fence_stub();
        // c3 republished, c4 blocked. Revisit the render lane before sleeping on c4's gate.
        assert!(matches!(blocked_next(Some(&gate), KeepReason::Replay, true), Next::Done));
        // Without progress the gate wins, so a second pass cannot spin.
        assert!(matches!(blocked_next(Some(&gate), KeepReason::Replay, false), Next::Wait(_)));
        // A render that reached the dependent suffix yields directly to compute.
        assert!(matches!(blocked_next(None, KeepReason::Replay, false), Next::Done));
        assert!(matches!(blocked_next(None, KeepReason::Room, false), Next::Retry));
    }

    #[test]
    fn test_partial_kick_timeline_waits_for_published_prefix_on_error() {
        assert!(matches!(retry_timeline(), Ok(true)));
    }
}
