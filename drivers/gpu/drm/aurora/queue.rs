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
    SKSM_G17P_PB_SCRATCH_SLOTS, SKSM_ITEM_RING_ENTRIES, SKSM_PB_FIRST_SCENE, SKSM_PB_SCENES,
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

mod backlog;
mod doorbell;
mod kick;
mod ordering;
mod prepare;
mod reclaim;
mod sksm_compute;
mod sksm_layout;
mod sksm_render;
mod submit_classic;
mod submit_sksm;
mod tier3;
mod waits;
#[cfg(CONFIG_KUNIT = "y")]
mod tests;

pub(crate) use backlog::*;
pub(crate) use doorbell::*;
pub(crate) use kick::*;
pub(crate) use ordering::*;
pub(crate) use reclaim::*;
pub(crate) use sksm_compute::*;
pub(crate) use sksm_layout::*;
pub(crate) use sksm_render::*;
pub(crate) use waits::*;

const MAX_IN_SYNCS: usize = 2048;
const MAX_OUT_SYNCS: usize = 2048;
const KICK_BATCH: usize = 32;
pub(crate) const FW_WAITS: usize = 8;
const DEP_COMPLETION: u64 = 1;
const DEP_TILING_BARRIER: u64 = 2;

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

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub(crate) enum SiblingDrop {
    #[default]
    None,
    Idle,
    Pressure,
}

pub(super) const fn forget_live_watermark(cur: u64, through: u64) -> u64 {
    if through == 0 {
        0
    } else if cur > through {
        cur
    } else {
        through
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
    /// When this queue last placed a render on its second render pair (or built it).
    render_sibling_used_ns: u64,
    /// Give the second render pair back at the next kick (idle timeout or pool pressure).
    render_sibling_drop: SiblingDrop,
    /// Renders placed on the current second render pair since it was built.
    render_sibling_renders: u32,
    /// Idle give-backs in a row of second pairs that took few renders
    /// ([`g17p_sibling_drop_backoff`]).
    render_sibling_drop_streak: u8,
    /// Pending sibling drop/backoff originated from G17P TVB pressure (`prepare_tvb_unlocked`
    /// or `presize_new_render_sibling`), selecting exponential TVB pressure backoff.
    render_sibling_tvb_pressure: bool,
    /// Consecutive G17P sibling TVB pressure drops/refusals without reaching 64 renders.
    render_sibling_tvb_pressure_streak: u8,
    /// When this queue last saw independent (`join.is_none()`) G17P sibling demand or ran on
    /// Pair 1, so single-pair serialized streams keep full arena headroom (`min_heaps = 1`).
    render_indep_demand_ns: u64,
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
    /// Per-pair stamp through which `render_live` footprints were cleared across a reset while
    /// renders may still be in flight; reset to 0 on idle teardown.
    render_live_forgotten: [u64; RENDER_PAIRS_MAX],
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
    /// Preallocated batch buffer for deferred items completed during one backlog WorkNode-sharing
    /// pass, so the backlog worker resolves them after releasing `inner` without allocating.
    completed_backlog: KVec<CompletedBacklog>,
    worker: Option<shim::Backlog>,
    want_tvb_promote: bool,
    ring_vmap_ptr: *mut u8,
    progress_vmap_ptr: *mut uapi::drm_aurora_queue_progress,
}

// SAFETY: pointers refer to pinned GEM shmem vmaps owned by `Queue` for its lifetime.
unsafe impl Send for QueueInner {}

/// Drop a parked `Behind` mesh ticket unless its `end_cons` still matches the command at the
/// head of its lane's backlog.
pub(crate) fn prune_mesh_ticket_slot(
    slot: &mut Option<(u32, Ticket)>,
    head_end_cons: Option<u32>,
) {
    let keep = slot
        .as_ref()
        .is_some_and(|(end, _)| head_end_cons == Some(*end));
    if !keep {
        *slot = None;
    }
}

impl QueueInner {
    fn kept_any(&self) -> bool { self.backlog.iter().any(|b| !b.is_empty()) }
    fn has_kept_sibling_render(&self) -> bool {
        self.backlog[LANE_RENDER].iter().any(|d| {
            d.replay
                .get(d.next..)
                .is_some_and(|rest| rest.iter().any(|r| r.sibling.is_some()))
        })
    }
    fn prune_mesh_tickets(&mut self) {
        for lane in 0..LANES {
            let head_end = self.backlog[lane]
                .first()
                .and_then(|d| d.cmds.get(d.next))
                .map(|c| c.end_cons);
            prune_mesh_ticket_slot(&mut self.mesh_ticket[lane], head_end);
        }
    }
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
    /// Forgets what compute channel `ch` ran on the QID it gives back: kick numbers count per QID.
    fn forget_channel(&mut self, ch: usize) {
        self.last_comp_kick[ch] = None;
        self.comp_order[ch] = 0;
        self.comp_visibility[ch] = ComputeVisibility::default();
        self.comp_log.clear_channel(ch);
    }
    fn forget_live(&mut self, pair: usize, pairs: usize, through: u64) {
        if let Some(live) = self.render_live.as_mut() { clear_live_render_pair(live, pair, pairs); }
        if let Some(slot) = self.render_live_forgotten.get_mut(pair) {
            *slot = forget_live_watermark(*slot, through);
        }
    }
    /// Forget the second render pair's kicks; returns whether a built one never took a render.
    fn forget_sibling(&mut self, pairs: usize) -> bool {
        let unused = self.render_sibling.is_some() && self.render_sibling_renders == 0;
        self.render_sibling_renders = 0;
        self.last_fs_kick[1] = None;
        self.render_order[1] = 0;
        self.forget_live(1, pairs, 0);
        self.render_log.clear_pair(1);
        self.render_sibling_drop = SiblingDrop::None;
        self.render_sibling_tvb_pressure = false;
        unused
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
    let pairs = g17p_pool_pairs(spec)?;
    let blocks = crate::rt::g17p_render_blocks(cores, clusters, pages, pairs)?;
    g17p_pool_fits(blocks)?;
    Ok(pages)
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

/// The longest compute timeout a client can ask for.
pub(crate) const COMPUTE_WAIT_MAX_MS: u32 = 60_000;

fn compute_wait_ms(compute_timeout_ms: u32) -> u32 {
    let base = crate::module_parameters::hang_timeout_ms.value().clamp(500, COMPUTE_WAIT_MAX_MS);
    if compute_timeout_ms != 0 {
        compute_timeout_ms.clamp(500, COMPUTE_WAIT_MAX_MS)
    } else { base }
}

enum ClassicComputeOutcome {
    Submitted(Fence),
    Blocked(Fence),
}

enum ClassicRenderOutcome {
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
        if !ring::valid_usc_exec_base(spec, usc_exec_base) {
            return Err(EINVAL);
        }
        let owner_pid =
            u32::try_from(kernel::current!().group_leader().pid()).map_err(|_| EOVERFLOW)?;
        let ring_bytes = if req_ring_bytes == 0 { DEFAULT_RING_BYTES } else { req_ring_bytes };
        if !(MIN_RING_BYTES..=MAX_RING_BYTES).contains(&ring_bytes) || !ring_bytes.is_power_of_two()
        {
            return Err(EINVAL);
        }
        let (witnessed, names) = fw.asid_pick_state();
        let attach = QueueAttach::new(vm.clone(), fw.clone(), witnessed, names)?;
        let sksm_ctx = if spec.is_classic_or_tier3() {
            None
        } else {
            Some(SksmContext::new(ddev, &fw, vm.asid())?)
        };
        let budget = QueueBudget::new()?;
        let total_ring_bo_size = ring_bytes as usize;
        let mut pkt_buf = KVec::with_capacity(ring::MAX_PKT_BYTES as usize, GFP_KERNEL)?;
        pkt_buf.resize(ring::MAX_PKT_BYTES as usize, 0, GFP_KERNEL)?;
        let cmds_scratch = KVVec::with_capacity(KICK_BATCH, GFP_KERNEL)?;
        let kick_scratch = KickScratch::new_boxed()?;
        let sksm_siblings = KVec::with_capacity(COMPUTE_CHANNELS_MAX, GFP_KERNEL)?;
        let backlog = [Fifo::with_capacity(FIFO_KEEP)?, Fifo::with_capacity(FIFO_KEEP)?];
        let head_box = KBox::<Deferred>::new_uninit(GFP_KERNEL)?;
        let completed_backlog = if spec.is_classic_or_tier3() {
            KVec::new()
        } else {
            KVec::with_capacity(BACKLOG_WN_BATCH_CAP, GFP_KERNEL)?
        };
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
                render_pairs * sksm_render_window_depth(spec.is_m5_family(), render_pairs, 1),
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
        if !spec.is_m5_family() && render_pairs > 1 {
            render_stamp_slot.set_render_hysteresis(true);
        }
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
                    render_sibling_claimed: false,
                    render_sibling_used_ns: 0, render_sibling_drop: SiblingDrop::None,
                    render_sibling_renders: 0, render_sibling_drop_streak: 0,
                    render_sibling_tvb_pressure: false, render_sibling_tvb_pressure_streak: 0,
                    render_indep_demand_ns: 0,
                    render_order: [0; RENDER_PAIRS_MAX],
                    render_seq: 0, ring_renders: 0, renders_published: 0, render_log,
                    ring_computes: 0, computes_published: 0, comp_log, qid_claim: None,
                    sksm_render_claim: None, last_use_ns: [0; 2], last_was_compute: true,
                    tier3_comp_fence: None, tier3_comp_qi: None, tier3_render_fence: None,
                    tier3_comp_ts_fence: None, tier3_render_ts_fence: None,
                    last_comp_kick: [None; COMPUTE_CHANNELS_MAX],
                    last_fs_kick: [None; RENDER_PAIRS_MAX], render_live,
                    render_live_forgotten: [0; RENDER_PAIRS_MAX],
                    render_scratch_fp, render_scratch_fp_valid: false, render_live_seq: 0,
                    pending_render_ts: false, pending_comp_ts: false,
                    foreign_ts_writers: ForeignTsWriters::new(), kept_seq: 0,
                    last_sksm_reset_gen: 0, classic_room_since: None, classic_slot_since: None,
                    replay_seen: [0; 2], drain_wait_since: [0; 2],
                    destroyed: false, closed: Closed::Open, cmds_scratch, retained,
                    replay_members, mesh_ticket: [None, None], backlog, lane_seq: [1; LANES],
                    lane_done: [0; LANES], head_box: Some(head_box), completed_backlog,
                    worker: None,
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

    #[inline]
    fn wait_timeout_ms(&self) -> u32 { compute_wait_ms(self.compute_timeout_ms) }
    /// The newest compute of this queue still pending on its primary slot.
    fn latest_compute(&self, g: &QueueInner) -> Option<Fence> {
        if self.spec.is_classic() {
            g.own_compute.pending(&self.stamp_slot)
        } else { self.stamp_slot.latest_pending() }
    }

    fn sksm_ctx(&self) -> Result<&Arc<SksmContext>> { self.sksm_ctx.as_ref().ok_or(ENODEV) }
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
            let failure = sksm_release_failure(
                self.spec.is_m5_family(),
                [],
                [self.render_stamp_slot.timed_out()],
                [self.stamp_slot.traversal_running()],
                self.sksm_ctx.as_ref().is_some_and(|c| c.traversal_spared()),
            );
            self.release_sksm_render(sr, &self.render_stamp_slot, &mut None, failure)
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
