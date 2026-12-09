// SPDX-License-Identifier: GPL-2.0-only

//! Firmware memory pool, RTKit dual-ASC / Classic 27.2 boot runtime,
//! direct lockless doorbell submission, and hard-IRQ event retirement.

#![allow(dead_code)]

use core::ffi::c_void;
use core::sync::atomic::{AtomicBool, AtomicI32, AtomicU32, AtomicU64, Ordering};
use kernel::bindings;
use kernel::dma_fence::{Fence, RawDmaFence};
use kernel::error::to_result;
use kernel::prelude::*;
use kernel::sync::{new_mutex, new_spinlock_irq, Arc, Mutex, SpinLockIrq};
use kernel::time::{delay::fsleep, Delta, Instant, Monotonic};

use crate::abi::{
    self, put_u32, put_u64, AbiProfile, FwDevctlRec, FwEventRecord, FwRingState, SksmWorkSlot,
};
use crate::chip::{
    ChipSpec, DoorbellKind, HostBlockMode, OppTable, Topology, UatMode, CHIP_F_AXI2AF,
    CHIP_F_DUAL_ASC, CHIP_F_FABRIC_BRIDGE, CHIP_F_M5_FW_PREP, CHIP_F_SKSM_AWAIT_ACK, MAX_QIDS,
    PAGE_SIZE,
};
use crate::fence::{FlushIdPool, StampSlot};
use crate::file::QuotaClaim;
use crate::initdata::{self, FwBuf, InitData};
use crate::regs;
use crate::shim::{self, AppleMbox, IoRegion};
use crate::target::{target_arena_end, TargetArena, TARGET_ARENA_START};
use crate::uat::{
    Uat, PTE_FW_CACHED_RW, PTE_FW_SHARED_RW, PTE_GPU_FW_SHARED_RW, PTE_GPU_SHARED_RW,
};

const FW_INITDATA_MAGIC_PREFIX: u64 = 0x0081_0000_0000_0000;
const FW_ADDR_LOW44_MASK: u64 = 0x0000_0fff_ffff_ffff;
const CLASSIC_DOORBELL_PREFIX: u64 = 0x0083_0000_0000_0000;
const CLASSIC_DEVCTL_INIT_DB: u64 = 0x0083_0000_0000_0011;
const CLASSIC_DEVCTL_DB: u64 = 0x0084_0000_0000_0011;

/* Classic 27.2 device-lifetime persistent compute pipe offsets (`0x5000` B scratch) */
pub(crate) const CL_PIPE_SCRATCH_BYTES: usize = 0x5000;
pub(crate) const CL_USER_STAMP_OFF: usize = 0x0000;
pub(crate) const CL_FW_STAMP_OFF: usize = 0x0040;
pub(crate) const CL_THRESHOLD_OFF: usize = 0x0080;
pub(crate) const CL_QSTATE_OFF: usize = 0x0100;
pub(crate) const CL_JOB_LIST_OFF: usize = 0x0180;
pub(crate) const CL_RING_OFF: usize = 0x0200;
pub(crate) const CL_NOTIFIER_OFF: usize = 0x1000;
pub(crate) const CL_QINFO_OFF: usize = 0x2000;
pub(crate) const CL_WORK_SLOTS: usize = 32;
pub(crate) const CL_WORK_SLOT_STRIDE: usize = 0x4000;
pub(crate) const CL_WORK_TOTAL_BYTES: usize = CL_WORK_SLOTS * CL_WORK_SLOT_STRIDE;

/* Classic 27.2 device-lifetime persistent render pipe offsets (`0x9000` B graph) */
pub(crate) const CL_R_GRAPH_BYTES: usize = 0x9000;
pub(crate) const CL_R_TA_USER_STAMP_OFF: usize = 0x0000;
pub(crate) const CL_R_FS_USER_STAMP_OFF: usize = 0x0040;
pub(crate) const CL_R_TA_FW_STAMP_OFF: usize = 0x0080;
pub(crate) const CL_R_FS_FW_STAMP_OFF: usize = 0x00c0;
pub(crate) const CL_R_THRESHOLD_OFF: usize = 0x0100;
pub(crate) const CL_R_TA_QSTATE_OFF: usize = 0x0140;
pub(crate) const CL_R_FS_QSTATE_OFF: usize = 0x01c0;
pub(crate) const CL_R_TA_JOB_LIST_OFF: usize = 0x0240;
pub(crate) const CL_R_FS_JOB_LIST_OFF: usize = 0x0280;
pub(crate) const CL_R_TA_RING_OFF: usize = 0x1000;
pub(crate) const CL_R_FS_RING_OFF: usize = 0x1800;
pub(crate) const CL_R_TA_NOTIFIER_OFF: usize = 0x2000;
pub(crate) const CL_R_FS_NOTIFIER_OFF: usize = 0x3000;
pub(crate) const CL_R_TA_QINFO_OFF: usize = 0x4000;
pub(crate) const CL_R_FS_QINFO_OFF: usize = 0x6800;
pub(crate) const CL_R_WORK_SLOT_STRIDE: usize = 0x8000;
pub(crate) const CL_R_WORK_TOTAL_BYTES: usize =
    crate::vm::CLASSIC_RENDER_SLOTS * CL_R_WORK_SLOT_STRIDE;

/// How long a Classic pipe's last job is given to finish before the pipe is quarantined
/// (`drain_classic_qstate`): `CLASSIC_DRAIN_POLLS` polls `CLASSIC_DRAIN_POLL_US` apart (0.5 s).
/// A VM waiting for its quarantined render pair to be reclaimed polls at the same interval.
pub(crate) const CLASSIC_DRAIN_POLLS: u32 = 2000;
pub(crate) const CLASSIC_DRAIN_POLL_US: i64 = 250;

/// Device-lifetime Classic 27.2 Compute pipe. Once registered with RTKit (`new_queue = 1`),
/// its `qinfo` VA remains live in firmware until shutdown, so pipes are recycled across
/// queues and NEVER unmapped or freed while firmware is running.
pub(crate) struct ClassicCompPipe {
    pub(crate) qid: u32,
    pub(crate) event_id: u32,
    pub(crate) fw_scratch: FwObj,
    pub(crate) work_obj: FwObj,
    pub(crate) work_gva: u64,
    pub(crate) head: u32,
    pub(crate) submitted: u64,
    pub(crate) stamp_base: u64,
    pub(crate) last_target: u32,
    /// Reset generation when the job `last_target` names was submitted.
    pub(crate) last_rgen: u64,
    pub(crate) registered: bool,
}

/// Device-lifetime Classic 27.2 Render `(TA, FS)` pipe pair, leased at most one per `Vm`
/// so all render queues inside one `Vm` serialize onto a single in-order pair.
pub(crate) struct ClassicRenderPipe {
    pub(crate) pair_id: u32,
    pub(crate) ta_event_id: u32,
    pub(crate) fs_event_id: u32,
    pub(crate) rgraph: FwObj,
    pub(crate) rwork: FwObj,
    pub(crate) rwork_gva: u64,
    pub(crate) ta_head: u32,
    pub(crate) fs_head: u32,
    pub(crate) submitted: u64,
    pub(crate) stamp_base: u64,
    pub(crate) last_target: u32,
    /// Reset generation when the job `last_target` names was submitted.
    pub(crate) last_rgen: u64,
    pub(crate) slot_target: [u32; crate::vm::CLASSIC_RENDER_SLOTS],
    pub(crate) slot_ta_head: [u32; crate::vm::CLASSIC_RENDER_SLOTS],
    pub(crate) slot_fs_head: [u32; crate::vm::CLASSIC_RENDER_SLOTS],
    pub(crate) registered: bool,
    pub(crate) pool: Option<KBox<crate::vm::ClassicRenderPool>>,
    /// When the pair last went back to the pool idle (`return_classic_render_pipe`); `None`
    /// until then.
    pub(crate) idle_since: Option<Instant<Monotonic>>,
}

pub(crate) const CLASSIC_RENDER_MAX_PAIRS: usize = 20;
pub(crate) const CLASSIC_COMP_MAX_PIPES: usize = 32;
/// First SKSM compute QID.
pub(crate) const SKSM_COMP_QID_BASE: u32 = 32;
/// SKSM compute graphs, one per compute QID in `[32 .. 64)`.
pub(crate) const SKSM_COMP_GRAPH_SLOTS: usize = 32;
/// SKSM render graphs, one per `(TA, FS)` QID pair (`sksm_render_pair_qids`).
///
/// Every queue holds one compute QID for its lifetime, so the device admits at most
/// `SKSM_COMP_GRAPH_SLOTS` queues. Stock G17 reserves one dedicated render pair for every open
/// logical queue (drm/asahi `hw/t8140.rs` `queues`: "The QID budget reserves one physical pair
/// per logical owner"; `g17/kick.rs` `render_fits`), so a queue's first render never waits for
/// a pair other queues hold. Here that is one render graph for every queue the device admits;
/// the render graphs' VA layouts (`SksmRenderLayout`) have exactly that many slots.
pub(crate) const SKSM_RENDER_GRAPH_SLOTS: usize = SKSM_COMP_GRAPH_SLOTS;

/// Render pairs in the QIDs below the compute QIDs; the others sit above them.
const SKSM_LOW_RENDER_PAIRS: u32 = SKSM_COMP_QID_BASE / 2;

/// `(TA, FS)` QIDs of SKSM render pair `pair` (`0 .. SKSM_RENDER_GRAPH_SLOTS`): the first
/// `SKSM_LOW_RENDER_PAIRS` pairs take `[0 .. 32)`, the others `[64 .. 96)`, above the compute
/// QIDs. TA is even and FS the next QID, so an installed QID never changes engine. Stock G17
/// installs render pairs anywhere in the firmware's 128-QID namespace (`g17/kick.rs`
/// `QueueIds::reserve`).
pub(crate) const fn sksm_render_pair_qids(pair: u32) -> (u32, u32) {
    let ta = if pair < SKSM_LOW_RENDER_PAIRS {
        2 * pair
    } else {
        SKSM_COMP_QID_BASE + SKSM_COMP_GRAPH_SLOTS as u32 + 2 * (pair - SKSM_LOW_RENDER_PAIRS)
    };
    (ta, ta + 1)
}

/// The render pair whose TA QID is `ta_qid`: the inverse of `sksm_render_pair_qids`.
pub(crate) const fn sksm_render_pair_of(ta_qid: u32) -> u32 {
    if ta_qid < SKSM_COMP_QID_BASE {
        ta_qid / 2
    } else {
        SKSM_LOW_RENDER_PAIRS + (ta_qid - SKSM_COMP_QID_BASE - SKSM_COMP_GRAPH_SLOTS as u32) / 2
    }
}

const _: () = {
    assert!(SKSM_RENDER_GRAPH_SLOTS <= u32::BITS as usize);
    assert!(sksm_render_pair_qids(SKSM_RENDER_GRAPH_SLOTS as u32 - 1).1 < MAX_QIDS);
};

/// The SKSM render pool slot a checkout takes, given the slots in use, those holding a warm pooled
/// graph and those holding any pooled graph (warm, or shrunk to its retained set by the idle
/// shrink): the lowest free slot holding a warm graph, so a queue gets one whenever the pool has
/// one; else the lowest free slot holding a shrunk graph, whose bulk is then re-created; else the
/// lowest free slot, where a graph is created. `None` when every slot is in use.
pub(crate) const fn render_checkout_slot(in_use: u32, warm: u32, pooled: u32) -> Option<u32> {
    let free = !in_use & (u32::MAX >> (u32::BITS - SKSM_RENDER_GRAPH_SLOTS as u32));
    let pick = if free & warm != 0 {
        free & warm
    } else if free & pooled != 0 {
        free & pooled
    } else {
        free
    };
    if pick == 0 {
        None
    } else {
        Some(pick.trailing_zeros())
    }
}

/// How long a pooled SKSM graph sits unused before the idle shrink frees its bulk: drm/asahi's G16
/// `IDLE_SHRINK_MS` (5000 ms, `g16/pools/uma_shrink.rs`), the render quiescence after which its
/// `Shared::run_uma_shrink` (`g16/mod.rs`) gives an idle VM's render pool memory back.
pub(crate) const SKSM_GRAPH_IDLE_SHRINK: Delta = Delta::from_millis(5000);

/// A pooled SKSM graph as the idle shrink sees it: its retained set, which stays allocated for its
/// QID or render pair for the device's lifetime, and its bulk, which the shrink frees and the next
/// checkout re-creates (`SksmComputeGraph`, `SksmRenderGraph`).
pub(crate) trait PooledGraph {
    /// The graph holds its bulk.
    fn warm(&self) -> bool;
    /// Firmware has finished with the graph (`is_drained`).
    fn firmware_done(&self) -> bool;
    /// Free the bulk and keep the retained set. Never allocates.
    fn shrink(&mut self);
}

impl<T: PooledGraph> PooledGraph for KBox<T> {
    fn warm(&self) -> bool {
        (**self).warm()
    }
    fn firmware_done(&self) -> bool {
        (**self).firmware_done()
    }
    fn shrink(&mut self) {
        (**self).shrink()
    }
}

/// A graph back in its pool, and when it went back.
struct Idle<G> {
    graph: G,
    since: Instant<Monotonic>,
}

/// A device-lifetime pool of SKSM graphs that no queue holds: at most one in each of its `N`
/// slots (`N <= 64`), each with the time it went back.
///
/// The idle shrink (`shrink_step`) frees the bulk of graphs that have sat here for
/// `SKSM_GRAPH_IDLE_SHRINK`, down to a warm floor of one graph, and leaves each one's retained set
/// in its slot. Stock's idle shrink likewise takes a render pool down to its permanent base
/// (`uma_shrink::BASE_PAGES`) and never to nothing, so the next render needs no allocation first.
/// A graph is the smallest unit here, so the floor is one warm graph.
pub(crate) struct IdlePool<G, const N: usize> {
    slots: [Option<Idle<G>>; N],
}

/// What the idle shrink did with an `IdlePool`.
#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(crate) enum ShrinkStep {
    /// It freed the bulk of the graph in the slot named, which keeps its retained set there.
    Shrunk(usize),
    /// Nothing to free now. Look again after the delay, when the next warm graph above the floor
    /// has been idle long enough; with `None`, only once another graph goes back.
    Wait(Option<Delta>),
}

impl<G: PooledGraph, const N: usize> IdlePool<G, N> {
    pub(crate) const fn new() -> Self {
        const_assert!(N <= u64::BITS as usize);
        Self {
            slots: [const { None }; N],
        }
    }

    /// Put `graph` into slot `i`, idle from `now`.
    pub(crate) fn put(&mut self, i: usize, graph: G, now: Instant<Monotonic>) {
        if let Some(slot) = self.slots.get_mut(i) {
            *slot = Some(Idle { graph, since: now });
        }
    }

    /// Take slot `i`'s graph out, for a checkout.
    pub(crate) fn take(&mut self, i: usize) -> Option<G> {
        self.slots.get_mut(i)?.take().map(|e| e.graph)
    }

    /// The slots holding a graph, warm or shrunk.
    pub(crate) fn occupied(&self) -> u64 {
        self.slots_where(|_| true)
    }

    /// The slots holding a warm graph.
    pub(crate) fn warm(&self) -> u64 {
        self.slots_where(PooledGraph::warm)
    }

    fn slots_where(&self, f: impl Fn(&G) -> bool) -> u64 {
        let mut mask = 0u64;
        for (i, slot) in self.slots.iter().enumerate() {
            if slot.as_ref().is_some_and(|e| f(&e.graph)) {
                mask |= 1u64 << i;
            }
        }
        mask
    }

    /// Free every graph (device teardown).
    pub(crate) fn clear(&mut self) {
        for slot in self.slots.iter_mut() {
            *slot = None;
        }
    }

    /// The idle shrink's next step at `now`.
    ///
    /// Slots in `held` belong to a checkout (a render slot in use, a compute QID a queue holds),
    /// so the shrink leaves their graphs alone: a checkout always wins over the shrink. Of the
    /// other warm graphs, the lowest-numbered one is the warm floor and stays: for render, the
    /// one the next checkout takes (`render_checkout_slot`). Any other warm graph idle for
    /// `SKSM_GRAPH_IDLE_SHRINK` has its bulk freed in its slot once `firmware_done` confirms
    /// that firmware has finished with it; one it does not confirm stays warm.
    pub(crate) fn shrink_step(&mut self, now: Instant<Monotonic>, held: u64) -> ShrinkStep {
        let unheld = self.warm() & !held;
        /* Every unheld warm graph but the floor, the lowest one. */
        let mut rest = unheld & unheld.wrapping_sub(1);
        let mut next: Option<Delta> = None;
        while rest != 0 {
            let i = rest.trailing_zeros() as usize;
            rest &= rest - 1;
            let Some(e) = self.slots.get_mut(i).and_then(Option::as_mut) else {
                continue;
            };
            let left = SKSM_GRAPH_IDLE_SHRINK - (now - e.since);
            if left.is_negative() || left.is_zero() {
                if e.graph.firmware_done() {
                    e.graph.shrink();
                    return ShrinkStep::Shrunk(i);
                }
            } else {
                next = Some(next.map_or(left, |n| n.min(left)));
            }
        }
        ShrinkStep::Wait(next)
    }
}

/// A Classic compute pipe whose last job had not finished when its queue was dropped. It keeps
/// its QID, still counts against the file that created the queue, and pins the VM (ASID and
/// page tables) the job runs in until it is reclaimed.
struct ClassicCompQuarantine {
    pipe: KBox<ClassicCompPipe>,
    vm: Arc<crate::vm::Vm>,
    _claim: Option<QuotaClaim>,
}

/// A Classic render pair whose last job had not finished when its VM released it. It keeps its
/// `in_use` bit, still counts against the VM's file, and pins the VM it runs in until it is
/// reclaimed.
struct ClassicRenderQuarantine {
    pipe: KBox<ClassicRenderPipe>,
    vm: Arc<crate::vm::Vm>,
    _claim: Option<QuotaClaim>,
}

/// Take every entry of `slots` that `ready` accepts and pass it to `release` with no lock held
/// (releasing an entry can drop the last reference to a VM, which may need the quarantine and
/// pool locks). Candidates are found under one lock hold and recorded as bits; each is then
/// re-checked and taken under its own short lock hold, so no array of entries is kept on the
/// stack and nothing is allocated.
fn reclaim_ready<T, const N: usize>(
    slots: &Mutex<[Option<T>; N]>,
    ready: impl Fn(&T) -> bool,
    mut release: impl FnMut(T),
) {
    const_assert!(N <= 64);
    let mut candidates = 0u64;
    {
        let q = slots.lock();
        for (i, e) in q.iter().enumerate() {
            if e.as_ref().is_some_and(&ready) {
                candidates |= 1u64 << i;
            }
        }
    }
    while candidates != 0 {
        let i = candidates.trailing_zeros() as usize;
        candidates &= candidates - 1;
        /* The entry may have been reclaimed, or the slot reused, since the scan. */
        let taken = {
            let mut q = slots.lock();
            match q.get_mut(i) {
                Some(e) if e.as_ref().is_some_and(&ready) => e.take(),
                _ => None,
            }
        };
        if let Some(e) = taken {
            release(e);
        }
    }
}

/// Whether a quarantined Classic queue is done with its last job: firmware finished every ring
/// entry (`ring_done`) and either the completion stamp confirms the job (`stamp_done`) or a GPU
/// recovery has ended since it was submitted at reset generation `last_rgen` (a job killed by
/// recovery never writes its stamp, and the recovery may have ended before the quarantine).
pub(crate) fn classic_pipe_reclaimable(
    ring_done: bool,
    stamp_done: bool,
    last_rgen: u64,
    cur_rgen: u64,
) -> bool {
    ring_done && (stamp_done || cur_rgen > last_rgen)
}

struct ClassicRenderPipePool {
    in_use: u32,
    next_hint: u32,
    pipes: [Option<KBox<ClassicRenderPipe>>; CLASSIC_RENDER_MAX_PAIRS],
}

#[derive(Copy, Clone, Default)]
struct TvbGrowReq {
    vm_slot: i32,
    buffer_slot: u32,
    counter: u32,
    subpipe: u32,
    halt_count: u64,
}

struct TvbGrowQueue {
    ring: [TvbGrowReq; 32],
    head: usize,
    tail: usize,
}

struct SksmRenderGraphPool {
    in_use: u32,
    graphs: IdlePool<KBox<crate::queue::SksmRenderGraph>, SKSM_RENDER_GRAPH_SLOTS>,
}

/// Device-wide Classic 27.2 cross-VM engine activity tracker:
/// atomically prevents cross-VM Compute/Render overlap and shared Compute `uma_slot=1` contention
/// while preserving full cross-VM Render parallelism across distinct pairs.
struct ClassicEngineTrack {
    active_comps: KVec<(u32, Fence)>,
    active_renders: KVec<(u32, Fence)>,
    pub_comps: KVec<u32>,
    pub_renders: KVec<u32>,
}

/// RAII claim held across Classic 27.2 submission publication so no competing VM
/// can slip through `classic_begin_*` before `classic_note_*` publishes the fence.
pub(crate) struct ClassicSubmitGuard<'a> {
    fw: &'a Firmware,
    vm_id: u32,
    is_compute: bool,
}

impl Drop for ClassicSubmitGuard<'_> {
    fn drop(&mut self) {
        let mut tr = self.fw.classic_engine_track.lock();
        let list = if self.is_compute {
            &mut tr.pub_comps
        } else {
            &mut tr.pub_renders
        };
        if let Some(pos) = list.iter().position(|&id| id == self.vm_id) {
            let _ = list.swap_remove(pos);
        }
    }
}

/// RAII exclusion guard preventing concurrent ring/PointerBlock mutation during firmware recovery.
pub(crate) struct KickGateGuard<'a> {
    fw: &'a Firmware,
}

impl Drop for KickGateGuard<'_> {
    fn drop(&mut self) {
        self.fw.kick_in_flight.fetch_sub(1, Ordering::Release);
    }
}

/* =========================================================================
 * Owned Firmware Non-CMA DMA Object (RAII Drop)
 * ========================================================================= */

pub(crate) struct FwObj {
    handle: *mut shim::FwMemHandle,
    pub(crate) cpu: *mut u8,
    pub(crate) pages: KVec<u64>,
    pub(crate) dma: u64,
    pub(crate) gpu_va: u64,
    pub(crate) lower_va: u64,
    pub(crate) size: usize,
    pool: Option<Arc<FwPool>>,
}

// SAFETY: Firmware objects are device-lifetime coherent DMA allocations synchronized by owners.
unsafe impl Send for FwObj {}
// SAFETY: Concurrent access is partitioned by offset or ring ownership.
unsafe impl Sync for FwObj {}

impl FwObj {
    pub(crate) fn as_fw_buf(&self) -> FwBuf {
        FwBuf {
            cpu: self.cpu,
            pages_ptr: self.pages.as_ptr(),
            nr_pages: self.pages.len(),
            dma: self.dma,
            gpu_va: self.gpu_va,
            size: self.size,
        }
    }

    #[inline]
    pub(crate) fn pages_slice(&self, byte_off: usize, byte_len: usize) -> &[u64] {
        let start = byte_off >> crate::chip::PAGE_SHIFT;
        let count = (byte_len + PAGE_SIZE - 1) >> crate::chip::PAGE_SHIFT;
        let end = start.saturating_add(count).min(self.pages.len());
        if start >= end {
            &[]
        } else {
            &self.pages[start..end]
        }
    }

    pub(crate) fn clean_all(&self) {
        if !self.cpu.is_null() && self.size > 0 {
            shim::clean_range(self.cpu, self.size);
        }
    }

    pub(crate) fn clean_range(&self, off: usize, len: usize) {
        if !self.cpu.is_null() && off.saturating_add(len) <= self.size {
            // SAFETY: bounds checked above.
            unsafe { shim::clean_range(self.cpu.add(off), len) };
        }
    }

    pub(crate) fn clean_range_nodsb(&self, off: usize, len: usize) {
        if !self.cpu.is_null() && off.saturating_add(len) <= self.size {
            // SAFETY: bounds checked above.
            unsafe { shim::clean_range_nodsb(self.cpu.add(off), len) };
        }
    }
}

impl Drop for FwObj {
    fn drop(&mut self) {
        if let Some(pool) = self.pool.take() {
            if self.lower_va != 0 && self.size != 0 {
                pool.uat
                    .unmap_lower_fw_range(self.lower_va, self.size as u64);
            }
            pool.recycle(self.gpu_va, self.size);
        }
        if !self.handle.is_null() {
            shim::fw_free(self.handle);
            self.handle = core::ptr::null_mut();
            self.cpu = core::ptr::null_mut();
        }
    }
}

struct FwPoolInner {
    cursor_va: u64,
    free_list: KVec<(u64, usize)>,
}

#[pin_data]
pub(crate) struct FwPool {
    dev: *mut bindings::device,
    spec: &'static ChipSpec,
    uat: Arc<Uat>,
    #[pin]
    inner: Mutex<FwPoolInner>,
}

// SAFETY: Pool allocations are serialized by `inner` Mutex.
unsafe impl Send for FwPool {}
// SAFETY: Pool allocations are serialized by `inner` Mutex.
unsafe impl Sync for FwPool {}

impl FwPool {
    fn new(
        dev: *mut bindings::device,
        spec: &'static ChipSpec,
        uat: Arc<Uat>,
    ) -> Result<Arc<Self>> {
        /* Place host FW allocations starting at fw_host_va_base + 0x1000_0000 (cleanly clear of FW mappings) */
        let start = spec.fw_host_va_base + 0x0010_0000;
        Arc::pin_init(
            pin_init!(Self {
                dev,
                spec,
                uat,
                inner <- new_mutex!(FwPoolInner {
                    cursor_va: start,
                    free_list: KVec::new(),
                }),
            }),
            GFP_KERNEL,
        )
    }

    fn recycle(&self, gpu_va: u64, size: usize) {
        if size == 0 {
            return;
        }
        let rel_va = gpu_va.wrapping_sub(self.spec.ttb1_base);
        self.uat.unmap_kernel_fw_range(rel_va, size as u64);
        /* TTB1 firmware PTEs are global (nG=0): mirror and globally invalidate TLBs
         * BEFORE freeing backing DMA pages or reusing the TTB1 VA in `free_list`. */
        self.uat.sync_and_mirror();
        shim::tlbi_vmalle1os();
        let mut g = self.inner.lock();
        if g.free_list.len() < 256 {
            let _ = g.free_list.push((gpu_va, size), GFP_KERNEL);
        }
    }

    pub(crate) fn alloc_raw(
        self: &Arc<Self>,
        req_size: usize,
        pte_attrs: u64,
        sync: bool,
    ) -> Result<FwObj> {
        self.alloc_raw_mode(req_size, pte_attrs, sync, false)
    }

    pub(crate) fn alloc_raw_wc(
        self: &Arc<Self>,
        req_size: usize,
        pte_attrs: u64,
        sync: bool,
    ) -> Result<FwObj> {
        self.alloc_raw_mode(req_size, pte_attrs, sync, true)
    }

    fn alloc_raw_mode(
        self: &Arc<Self>,
        req_size: usize,
        pte_attrs: u64,
        sync: bool,
        wc: bool,
    ) -> Result<FwObj> {
        let size = (req_size + PAGE_SIZE - 1) & !(PAGE_SIZE - 1);
        if size == 0 {
            return Err(EINVAL);
        }
        let (cpu, pages, handle) = if wc {
            shim::fw_alloc_wc(self.dev, size).ok_or(ENOMEM)?
        } else {
            shim::fw_alloc(self.dev, size).ok_or(ENOMEM)?
        };
        let dma = pages.first().copied().unwrap_or(0);
        let gpu_va = {
            let mut g = self.inner.lock();
            if let Some(pos) = g.free_list.iter().position(|&(_, sz)| sz == size) {
                g.free_list.swap_remove(pos).0
            } else {
                let va = g.cursor_va;
                g.cursor_va = va + (size as u64) + (PAGE_SIZE as u64); /* 16 KiB guard page */
                va
            }
        };

        let rel_va = gpu_va.wrapping_sub(self.spec.ttb1_base);
        if let Err(e) = self.uat.map_kernel_fw_pages(rel_va, &pages, pte_attrs) {
            {
                let mut g = self.inner.lock();
                if g.free_list.len() < 256 {
                    let _ = g.free_list.push((gpu_va, size), GFP_KERNEL);
                }
            }
            shim::fw_free(handle);
            return Err(e);
        }
        if sync {
            self.uat.sync_and_mirror();
        }
        Ok(FwObj {
            handle,
            cpu,
            pages,
            dma,
            gpu_va,
            lower_va: 0,
            size,
            pool: Some(self.clone()),
        })
    }

    pub(crate) fn alloc(self: &Arc<Self>, req_size: usize, pte_attrs: u64) -> Result<FwObj> {
        self.alloc_raw(req_size, pte_attrs, true)
    }

    pub(crate) fn alloc_nosync(self: &Arc<Self>, req_size: usize, pte_attrs: u64) -> Result<FwObj> {
        self.alloc_raw(req_size, pte_attrs, false)
    }

    /// Map an existing page list (e.g. non-contiguous GEM shmem pages) into TTB1
    /// firmware VA space and return its base firmware GPU VA.
    pub(crate) fn map_pages(&self, pages: &[u64], pte_attrs: u64) -> Result<u64> {
        let size = pages.len().checked_mul(PAGE_SIZE).ok_or(EINVAL)?;
        if size == 0 {
            return Err(EINVAL);
        }
        let gpu_va = {
            let mut g = self.inner.lock();
            let va = g.cursor_va;
            g.cursor_va = va + (size as u64) + (PAGE_SIZE as u64); /* 16 KiB guard page */
            va
        };
        let base_rel = gpu_va.wrapping_sub(self.spec.ttb1_base);
        for (i, &pa) in pages.iter().enumerate() {
            let rel = base_rel + (i as u64) * (PAGE_SIZE as u64);
            self.uat
                .map_kernel_fw_range(rel, pa, PAGE_SIZE as u64, pte_attrs)?;
        }
        self.uat.sync_and_mirror();
        Ok(gpu_va)
    }
}

/* =========================================================================
 * RTKit Callback State & Dual Static Vtables
 * ========================================================================= */

struct RtkitCookie {
    fw: *const Firmware,
    is_secondary: bool,
}

unsafe extern "C" fn classic_recovery_work_cb(ctx: *mut c_void) {
    if ctx.is_null() {
        return;
    }
    // SAFETY: `ctx` is `&Firmware` and `shutdown()` cancels this work before `Firmware` drops.
    let fw = unsafe { &*(ctx.cast::<Firmware>()) };
    fw.run_classic_recovery();
}

unsafe extern "C" fn sksm_tvb_work_cb(ctx: *mut c_void) {
    if ctx.is_null() {
        return;
    }
    // SAFETY: `ctx` is `&Firmware` and `shutdown()` cancels this work before `Firmware` drops.
    let fw = unsafe { &*(ctx.cast::<Firmware>()) };
    fw.run_sksm_tvb_grow();
}

unsafe extern "C" fn sksm_idle_shrink_work_cb(ctx: *mut c_void) {
    if ctx.is_null() {
        return;
    }
    // SAFETY: `ctx` is `&Firmware`, and `Firmware`'s drop cancels and frees this work first.
    let fw = unsafe { &*(ctx.cast::<Firmware>()) };
    fw.run_sksm_idle_shrink();
}

unsafe extern "C" fn rtkit_crashed_cb(cookie: *mut c_void, _crashlog: *const c_void, _size: usize) {
    if cookie.is_null() {
        return;
    }
    // SAFETY: `cookie` is a heap-allocated `RtkitCookie` valid until `apple_rtkit_free`.
    let c = unsafe { &*(cookie as *const RtkitCookie) };
    // SAFETY: `fw` outlives `apple_rtkit_free`.
    let fw = unsafe { &*c.fw };
    fw.crashed.store(1, Ordering::Release);
    fw.healthy.store(false, Ordering::Release);
    fw.fault_count.fetch_add(1, Ordering::Relaxed);
    fw.reset_gen.fetch_add(1, Ordering::AcqRel);
    if !fw.raw_dev.is_null() {
        // SAFETY: `raw_dev` is valid for Firmware lifetime.
        let dev: &kernel::device::Device = unsafe { kernel::device::Device::from_raw(fw.raw_dev) };
        dev_err!(
            dev,
            "Aurora GPU firmware crashed; aborting in-flight fences\n"
        );
    }
    fw.abort_all_slots(EIO);
}

unsafe extern "C" fn rtkit_recv_early_cb(cookie: *mut c_void, ep: u8, msg: u64) -> bool {
    if cookie.is_null() {
        return false;
    }
    // SAFETY: `cookie` is live while RTKit callbacks are registered.
    let c = unsafe { &*(cookie as *const RtkitCookie) };
    // SAFETY: `fw` outlives `apple_rtkit_free`.
    let fw = unsafe { &*c.fw };
    fw.handle_msg_irq(c.is_secondary, ep, msg)
}

unsafe extern "C" fn rtkit_recv_cb(cookie: *mut c_void, ep: u8, msg: u64) {
    if cookie.is_null() {
        return;
    }
    // SAFETY: `cookie` is live while RTKit callbacks are registered.
    let c = unsafe { &*(cookie as *const RtkitCookie) };
    // SAFETY: `fw` outlives `apple_rtkit_free`.
    let fw = unsafe { &*c.fw };
    let _ = fw.handle_msg_irq(c.is_secondary, ep, msg);
}

unsafe extern "C" fn rtkit_shmem_setup_cb(
    cookie: *mut c_void,
    bfr: *mut bindings::apple_rtkit_shmem,
) -> core::ffi::c_int {
    if cookie.is_null() || bfr.is_null() {
        return EINVAL.to_errno();
    }
    // SAFETY: valid pointers from RTKit core.
    let c = unsafe { &*(cookie as *const RtkitCookie) };
    let fw = unsafe { &*c.fw };
    let b = unsafe { &mut *bfr };

    if b.size == 0 {
        return EINVAL.to_errno();
    }

    /* Firmware-placed buffer (COPROC_PLACES_BUFFERS on G15/G16/G17+): map WC for crashlogs */
    if b.iova != 0 {
        if b.iova >= 0x8_0000_0000 && b.iova < 0x1000_0000_0000 && b.size <= 0x10_0000 {
            let mapped = shim::memremap(b.iova, b.size, false);
            if !mapped.is_null() {
                b.iomem = mapped.cast::<c_void>();
            }
        }
        b.is_mapped = true;
        fw.shmem_ready.store(1, Ordering::Release);
        return 0;
    }

    /* Host-allocated RTKit buffer: allocate DMA & map into kernel UAT TTB1 */
    let size = (b.size + PAGE_SIZE - 1) & !(PAGE_SIZE - 1);
    let Some((cpu, dma)) = shim::dma_alloc(fw.raw_dev, size) else {
        return ENOMEM.to_errno();
    };
    let Ok(va) = fw.reserve_rtkit_iova(size) else {
        shim::dma_free(fw.raw_dev, size, cpu, dma);
        return ENOMEM.to_errno();
    };
    let rel = va.wrapping_sub(fw.spec.ttb1_base);
    if let Err(e) = fw
        .uat
        .map_kernel_fw_range(rel, dma, size as u64, PTE_FW_SHARED_RW)
    {
        shim::dma_free(fw.raw_dev, size, cpu, dma);
        return e.to_errno();
    }
    fw.uat.sync_and_mirror();

    b.iova = va & FW_ADDR_LOW44_MASK;
    b.buffer = cpu.cast::<c_void>();
    b.private = dma as usize as *mut c_void;
    b.is_mapped = false;
    fw.shmem_ready.store(1, Ordering::Release);
    0
}

unsafe extern "C" fn rtkit_shmem_destroy_cb(
    cookie: *mut c_void,
    bfr: *mut bindings::apple_rtkit_shmem,
) {
    if cookie.is_null() || bfr.is_null() {
        return;
    }
    // SAFETY: valid pointers from RTKit core.
    let c = unsafe { &*(cookie as *const RtkitCookie) };
    let fw = unsafe { &*c.fw };
    let b = unsafe { &mut *bfr };
    if b.is_mapped && !b.iomem.is_null() {
        shim::mem_unmap(b.iomem.cast::<u8>(), false);
        b.iomem = core::ptr::null_mut();
        b.is_mapped = false;
    } else if !b.is_mapped && !b.buffer.is_null() {
        let size = (b.size + PAGE_SIZE - 1) & !(PAGE_SIZE - 1);
        let dma = b.private as usize as u64;
        shim::dma_free(fw.raw_dev, size, b.buffer.cast::<u8>(), dma);
        b.buffer = core::ptr::null_mut();
        b.private = core::ptr::null_mut();
    }
}

/* Classic 27.2: NO APPLE_RTKIT_RECV_EARLY_RAW (proven on M4 mini + M3 Pro!) */
static CLASSIC_RTKIT_OPS: bindings::apple_rtkit_ops = bindings::apple_rtkit_ops {
    flags: bindings::APPLE_RTKIT_COPROC_PLACES_BUFFERS,
    syslog_is_debug: None,
    crashed: Some(rtkit_crashed_cb),
    recv_message: Some(rtkit_recv_cb),
    recv_message_timed: None,
    recv_message_early: Some(rtkit_recv_early_cb),
    shmem_setup: Some(rtkit_shmem_setup_cb),
    shmem_setup_ep: None,
    shmem_destroy: Some(rtkit_shmem_destroy_cb),
    protocol_version: 12,
};

/* SKSM HAL200/300: COPROC_PLACES_BUFFERS + RECV_EARLY_RAW + protocol_version 12 */
static SKSM_RTKIT_OPS: bindings::apple_rtkit_ops = bindings::apple_rtkit_ops {
    flags: bindings::APPLE_RTKIT_COPROC_PLACES_BUFFERS | bindings::APPLE_RTKIT_RECV_EARLY_RAW,
    syslog_is_debug: None,
    crashed: Some(rtkit_crashed_cb),
    recv_message: Some(rtkit_recv_cb),
    recv_message_timed: None,
    recv_message_early: Some(rtkit_recv_early_cb),
    shmem_setup: Some(rtkit_shmem_setup_cb),
    shmem_setup_ep: None,
    shmem_destroy: Some(rtkit_shmem_destroy_cb),
    protocol_version: 12,
};

/* =========================================================================
 * Owned InitData Backing Store
 * ========================================================================= */

struct OwnedInitData {
    _root: FwObj,
    _region_a: FwObj,
    _fwctl: FwObj,
    _log_buf: FwObj,
    _bundle: FwObj,
    _priv_cluster: FwObj,
    _hwdata_b: Option<FwObj>,
    _policy: FwObj,
    _qos: Option<FwObj>,
    _zero_page: Option<FwObj>,
    _compute_sched: Option<FwObj>,
    _stamp_page: FwObj,
    _pb_desc: Option<FwObj>,
    _page_pool_desc: Option<FwObj>,
    _comp_ring0: Option<FwObj>,
    _comp_ring1: Option<FwObj>,
    _lower_uma: Option<FwObj>,
    _lower_param: Option<FwObj>,
    data: InitData,
}

/* =========================================================================
 * Top-Level Firmware Runtime
 * ========================================================================= */

struct ClassicTxState {
    prod: [u32; 12],
    devctl_prod: u32,
}

struct SksmTxState {
    work_prod: [u32; 12],
    work_states: [*mut FwRingState; 12],
    work_rings: [*mut SksmWorkSlot; 12],
    devctl_prod: u32,
    queue_submitted: [u32; 128],
    owner_submitted: [u32; 128],
    dm_submitted: [u64; 4],
    intervals: u64,
}

struct QidPool {
    bitmap: [u64; 2], /* 128 QIDs: [0..32) and [64..96) render TA/FS pairs, [32..64) compute */
}

#[derive(Clone)]
struct SlotEntry {
    slot: Arc<StampSlot>,
    user_stamp_cpu: usize,
    asid: u32,
    aux_qid: u32,
}

struct KilledCookies {
    ring: [u64; 64],
    head: usize,
}

#[pin_data(PinnedDrop)]
pub(crate) struct Firmware {
    raw_dev: *mut bindings::device,
    spec: &'static ChipSpec,
    profile: &'static AbiProfile,
    uat: Arc<Uat>,
    pool: Arc<FwPool>,
    sgx_phys: u64,
    sgx_base: *mut u8,
    sgx_size: u64,
    asc_base: *mut u8,
    asc_size: u64,
    mbox_pri: *mut AppleMbox,
    mbox_sec: *mut AppleMbox,

    rtk_pri: AtomicU64,
    rtk_sec: AtomicU64,
    cookie_pri: AtomicU64,
    cookie_sec: AtomicU64,
    rtkit_iova_cursor: AtomicU64,

    /* Lockless fast-path pointers published once at boot (safe in hard-IRQ!) */
    event_state_ptr: AtomicU64,
    event_ring_ptr: AtomicU64,
    sec_event_state_ptr: AtomicU64,
    sec_event_ring_ptr: AtomicU64,
    stats_state_ptr: AtomicU64,
    priv_cpu_ptr: AtomicU64,
    priv_gpu_va: AtomicU64,
    classic_sched_ctx_va: AtomicU64,
    sksm_zero_cpu: AtomicU64,
    sksm_csched_va: AtomicU64,
    sksm_qos_cpu: AtomicU64,
    sksm_pp_cpu: AtomicU64,
    sksm_pb_cpu: AtomicU64,
    sksm_policy_cpu: AtomicU64,
    m5_status_cfg_cpu: AtomicU64,
    clpc_ctx: AtomicU64,
    sgx_2104: AtomicU32,
    sgx_210c: AtomicU32,
    sksm_compute_active: AtomicBool,
    m5_gating_held: AtomicBool,

    shmem_ready: AtomicI32,
    crashed: AtomicI32,
    init_acked: AtomicBool,
    power_on_done: AtomicBool,
    healthy: AtomicBool,
    shutdown_done: AtomicBool,
    fault_count: AtomicU64,
    fw_event_log_budget: AtomicU32,
    fw_event_log_last_tick: AtomicU64,
    reset_gen: AtomicU64,
    completions_total: AtomicU64,
    classic_recovery_work: AtomicU64,
    classic_recovery_active: AtomicBool,
    kick_in_flight: AtomicU32,
    irq_slot_readers: AtomicU32,
    classic_last_fault_info: AtomicU64,
    classic_last_fault_addr: AtomicU64,
    classic_last_blamed_qid: AtomicI32,
    sksm_tvb_work: AtomicU64,
    /// The idle shrink of the SKSM graph pools (`run_sksm_idle_shrink`).
    sksm_shrink_work: AtomicU64,
    sksm_pb_token: AtomicU64,
    sksm_pblock_cpu: [AtomicU64; MAX_QIDS as usize],
    last_m5_render_diag: [AtomicU64; 10],

    #[pin]
    init_store: Mutex<Option<OwnedInitData>>,
    #[pin]
    classic_boot_graph: Mutex<Option<FwObj>>,
    #[pin]
    pub(crate) classic_comp_pool: Mutex<Option<KBox<crate::vm::ClassicComputePool>>>,
    #[pin]
    classic_comp_pipes: Mutex<[Option<KBox<ClassicCompPipe>>; CLASSIC_COMP_MAX_PIPES]>,
    #[pin]
    classic_render_pipes: Mutex<ClassicRenderPipePool>,
    #[pin]
    quarantined_classic_comp: Mutex<[Option<ClassicCompQuarantine>; CLASSIC_COMP_MAX_PIPES]>,
    #[pin]
    quarantined_classic_render: Mutex<[Option<ClassicRenderQuarantine>; CLASSIC_RENDER_MAX_PAIRS]>,
    #[pin]
    classic_engine_track: Mutex<ClassicEngineTrack>,
    #[pin]
    sksm_comp_graphs: Mutex<IdlePool<KBox<crate::queue::SksmComputeGraph>, SKSM_COMP_GRAPH_SLOTS>>,
    #[pin]
    sksm_render_graphs: Mutex<SksmRenderGraphPool>,
    #[pin]
    /* Indexed like `sksm_comp_graphs`: a quarantined graph keeps its QID, so each index holds at
     * most one graph and quarantining never needs an allocation that could fail. */
    quarantined_sksm_comp:
        Mutex<[Option<KBox<crate::queue::SksmComputeGraph>>; SKSM_COMP_GRAPH_SLOTS]>,
    #[pin]
    /* Indexed by render slot id, which a quarantined graph keeps (its `in_use` bit stays set). */
    quarantined_sksm_render:
        Mutex<[Option<KBox<crate::queue::SksmRenderGraph>>; SKSM_RENDER_GRAPH_SLOTS]>,
    #[pin]
    /* GPU VA of the render graphs' grown target objects (`target.rs`). A leaf lock: held only
     * to pick or give back a range. */
    sksm_target_arena: Mutex<TargetArena>,
    #[pin]
    sksm_tvb_queue: SpinLockIrq<TvbGrowQueue>,
    #[pin]
    classic_tx: Mutex<ClassicTxState>,
    #[pin]
    sksm_tx: Mutex<SksmTxState>,
    #[pin]
    qids: SpinLockIrq<QidPool>,
    qid_ts: [AtomicU64; MAX_QIDS as usize],
    #[pin]
    flush_ids: FlushIdPool,
    #[pin]
    killed_cookies: SpinLockIrq<KilledCookies>,
    #[pin]
    slots: SpinLockIrq<[Option<SlotEntry>; MAX_QIDS as usize]>,
    #[pin]
    event_lock: SpinLockIrq<()>,
}

// SAFETY: All interior pointers are synchronized by atomics, leaf SpinLockIrq, or Mutex.
unsafe impl Send for Firmware {}
// SAFETY: Concurrent access is strictly synchronized.
unsafe impl Sync for Firmware {}

impl Firmware {
    #[allow(clippy::too_many_arguments)]
    pub(crate) fn boot(
        raw_dev: *mut bindings::device,
        _raw_pdev: *mut bindings::platform_device,
        spec: &'static ChipSpec,
        topo: &Topology,
        opp: &OppTable,
        uat: Arc<Uat>,
        asc: &IoRegion,
        sgx: &IoRegion,
    ) -> Result<Arc<Self>> {
        let abi_id = abi::detect_abi_id(spec, raw_dev);
        let profile = abi::select_profile(spec, abi_id);
        let pool = FwPool::new(raw_dev, spec, uat.clone())?;
        let mbox_pri = if !spec.is_classic() {
            shim::mbox_get(raw_dev, 0)
        } else {
            core::ptr::null_mut()
        };
        let mbox_sec = if !spec.is_classic() && spec.has_flag(CHIP_F_DUAL_ASC) {
            shim::mbox_get(raw_dev, 1)
        } else {
            core::ptr::null_mut()
        };

        let fw = Arc::pin_init(
            pin_init!(Self {
                raw_dev,
                spec,
                profile,
                uat,
                pool,
                sgx_phys: sgx.phys,
                sgx_base: sgx.base,
                sgx_size: sgx.size,
                asc_base: asc.base,
                asc_size: asc.size,
                mbox_pri,
                mbox_sec,
                rtk_pri: AtomicU64::new(0),
                rtk_sec: AtomicU64::new(0),
                cookie_pri: AtomicU64::new(0),
                cookie_sec: AtomicU64::new(0),
                rtkit_iova_cursor: AtomicU64::new(spec.fw_host_va_base + 0x4000_0000),
                event_state_ptr: AtomicU64::new(0),
                event_ring_ptr: AtomicU64::new(0),
                sec_event_state_ptr: AtomicU64::new(0),
                sec_event_ring_ptr: AtomicU64::new(0),
                stats_state_ptr: AtomicU64::new(0),
                priv_cpu_ptr: AtomicU64::new(0),
                priv_gpu_va: AtomicU64::new(0),
                classic_sched_ctx_va: AtomicU64::new(0),
                sksm_zero_cpu: AtomicU64::new(0),
                sksm_csched_va: AtomicU64::new(0),
                sksm_qos_cpu: AtomicU64::new(0),
                sksm_pp_cpu: AtomicU64::new(0),
                sksm_pb_cpu: AtomicU64::new(0),
                sksm_policy_cpu: AtomicU64::new(0),
                m5_status_cfg_cpu: AtomicU64::new(0),
                clpc_ctx: AtomicU64::new(0),
                sgx_2104: AtomicU32::new(
                    if !sgx.base.is_null() && sgx.size > 0xe01420 {
                        sgx.read32(0xe0141c) & 1
                    } else {
                        0
                    },
                ),
                sgx_210c: AtomicU32::new(
                    if !sgx.base.is_null() && sgx.size > 0xe01484 {
                        sgx.read32(0xe01480) & 0xf
                    } else {
                        0
                    },
                ),
                sksm_compute_active: AtomicBool::new(false),
                m5_gating_held: AtomicBool::new(false),
                shmem_ready: AtomicI32::new(0),
                crashed: AtomicI32::new(0),
                init_acked: AtomicBool::new(false),
                power_on_done: AtomicBool::new(false),
                healthy: AtomicBool::new(false),
                shutdown_done: AtomicBool::new(false),
                fault_count: AtomicU64::new(0),
                fw_event_log_budget: AtomicU32::new(16),
                fw_event_log_last_tick: AtomicU64::new(0),
                reset_gen: AtomicU64::new(0),
                completions_total: AtomicU64::new(0),
                classic_recovery_work: AtomicU64::new(0),
                classic_recovery_active: AtomicBool::new(false),
                kick_in_flight: AtomicU32::new(0),
                irq_slot_readers: AtomicU32::new(0),
                classic_last_fault_info: AtomicU64::new(0),
                classic_last_fault_addr: AtomicU64::new(0),
                classic_last_blamed_qid: AtomicI32::new(-1),
                sksm_tvb_work: AtomicU64::new(0),
                sksm_shrink_work: AtomicU64::new(0),
                sksm_pb_token: AtomicU64::new(1),
                sksm_pblock_cpu: [const { AtomicU64::new(0) }; MAX_QIDS as usize],
                last_m5_render_diag: [const { AtomicU64::new(0) }; 10],
                init_store <- new_mutex!(None),
                classic_boot_graph <- new_mutex!(None),
                classic_comp_pool <- new_mutex!(None),
                classic_comp_pipes <- new_mutex!([const { None }; CLASSIC_COMP_MAX_PIPES]),
                classic_render_pipes <- new_mutex!(ClassicRenderPipePool {
                    in_use: 0,
                    next_hint: 0,
                    pipes: [const { None }; CLASSIC_RENDER_MAX_PAIRS],
                }),
                quarantined_classic_comp <- new_mutex!([const { None }; CLASSIC_COMP_MAX_PIPES]),
                quarantined_classic_render <- new_mutex!([const { None }; CLASSIC_RENDER_MAX_PAIRS]),
                classic_engine_track <- new_mutex!(ClassicEngineTrack {
                    active_comps: KVec::new(),
                    active_renders: KVec::new(),
                    pub_comps: KVec::new(),
                    pub_renders: KVec::new(),
                }),
                sksm_comp_graphs <- new_mutex!(IdlePool::new()),
                sksm_render_graphs <- new_mutex!(SksmRenderGraphPool {
                    in_use: 0,
                    graphs: IdlePool::new(),
                }),
                quarantined_sksm_comp <- new_mutex!([const { None }; SKSM_COMP_GRAPH_SLOTS]),
                quarantined_sksm_render <- new_mutex!([const { None }; SKSM_RENDER_GRAPH_SLOTS]),
                sksm_target_arena <- new_mutex!(TargetArena::new(
                    TARGET_ARENA_START,
                    target_arena_end(spec.is_m5_family()),
                )),
                sksm_tvb_queue <- new_spinlock_irq!(TvbGrowQueue {
                    ring: [TvbGrowReq {
                        vm_slot: 0,
                        buffer_slot: 0,
                        counter: 0,
                        subpipe: 0,
                        halt_count: 0,
                    }; 32],
                    head: 0,
                    tail: 0,
                }),
                classic_tx <- new_mutex!(ClassicTxState {
                    prod: [0; 12],
                    devctl_prod: 1,
                }),
                sksm_tx <- new_mutex!(SksmTxState {
                    work_prod: [0; 12],
                    work_states: [core::ptr::null_mut(); 12],
                    work_rings: [core::ptr::null_mut(); 12],
                    devctl_prod: 1,
                    queue_submitted: [0; 128],
                    owner_submitted: [0; 128],
                    dm_submitted: [0; 4],
                    intervals: 0,
                }),
                qids <- new_spinlock_irq!(QidPool {
                    bitmap: [0; 2],
                }),
                qid_ts: [const { AtomicU64::new(0) }; MAX_QIDS as usize],
                flush_ids <- FlushIdPool::new(),
                killed_cookies <- new_spinlock_irq!(KilledCookies {
                    ring: [0u64; 64],
                    head: 0,
                }),
                slots <- new_spinlock_irq!([const { None }; MAX_QIDS as usize]),
                event_lock <- new_spinlock_irq!(()),
            }),
            GFP_KERNEL,
        )?;

        let rw = shim::work_alloc(
            classic_recovery_work_cb,
            Arc::as_ptr(&fw) as *const Firmware as *mut c_void,
        );
        fw.classic_recovery_work
            .store(rw as usize as u64, Ordering::Release);

        if spec.is_classic() {
            fw.boot_classic(topo, opp, asc)?;
        } else {
            let w = shim::work_alloc(
                sksm_tvb_work_cb,
                Arc::as_ptr(&fw) as *const Firmware as *mut c_void,
            );
            fw.sksm_tvb_work.store(w as usize as u64, Ordering::Release);
            let sw = shim::delayed_work_alloc(
                sksm_idle_shrink_work_cb,
                Arc::as_ptr(&fw) as *const Firmware as *mut c_void,
            );
            if sw.is_null() {
                return Err(ENOMEM);
            }
            fw.sksm_shrink_work
                .store(sw as usize as u64, Ordering::Release);
            fw.boot_sksm(topo, opp, asc)?;
        }

        if fw.crashed.load(Ordering::Acquire) != 0 {
            fw.shutdown();
            return Err(EIO);
        }
        fw.healthy.store(true, Ordering::Release);
        Ok(fw)
    }

    fn reserve_rtkit_iova(&self, size: usize) -> Result<u64> {
        let aligned = ((size + PAGE_SIZE - 1) & !(PAGE_SIZE - 1)) as u64;
        let va = self
            .rtkit_iova_cursor
            .fetch_add(aligned + PAGE_SIZE as u64, Ordering::Relaxed);
        Ok(va)
    }

    fn alloc_and_init_classic(&self, topo: &Topology, opp: &OppTable) -> Result<OwnedInitData> {
        let p = self.profile;
        let root = self.pool.alloc(p.initdata_root_size, PTE_FW_SHARED_RW)?;
        let region_a = self.pool.alloc(0x4000, PTE_FW_SHARED_RW)?;
        let fwctl = self.pool.alloc(0x4000, PTE_FW_SHARED_RW)?;
        let log_buf = self
            .pool
            .alloc(initdata::CLASSIC_LOG_BUF_SIZE, PTE_FW_SHARED_RW)?;
        let bundle = self.pool.alloc(0x8000, PTE_FW_CACHED_RW)?;
        let priv_cluster = self.pool.alloc(0x90000, PTE_FW_SHARED_RW)?;
        let hwdata_b = self.pool.alloc(0x8000, PTE_FW_SHARED_RW)?;
        let policy = self.pool.alloc(0x4000, PTE_FW_SHARED_RW)?;
        let stamp_page = self.pool.alloc(PAGE_SIZE, PTE_GPU_FW_SHARED_RW)?;
        let lower_uma = self.pool.alloc(0x8000, PTE_GPU_FW_SHARED_RW)?;
        let lower_param = self.pool.alloc(0x8000, PTE_GPU_FW_SHARED_RW)?;

        let mut data = InitData {
            profile: p,
            root: root.as_fw_buf(),
            region_a: region_a.as_fw_buf(),
            fwctl: fwctl.as_fw_buf(),
            log_buf: log_buf.as_fw_buf(),
            bundle: bundle.as_fw_buf(),
            priv_cluster: priv_cluster.as_fw_buf(),
            hwdata_b: hwdata_b.as_fw_buf(),
            policy: policy.as_fw_buf(),
            qos: FwBuf::empty(),
            zero_page: FwBuf::empty(),
            stamp_page: stamp_page.as_fw_buf(),
            pb_desc: FwBuf::empty(),
            page_pool_desc: FwBuf::empty(),
            comp_ring0: FwBuf::empty(),
            comp_ring1: FwBuf::empty(),
            lower_uma: lower_uma.as_fw_buf(),
            lower_param: lower_param.as_fw_buf(),
            pri_ctrl_state: core::ptr::null_mut(),
            sec_ctrl_state: core::ptr::null_mut(),
            pri_devctl_ring: core::ptr::null_mut(),
            sec_devctl_ring: core::ptr::null_mut(),
            event_state: core::ptr::null_mut(),
            event_ring: core::ptr::null_mut(),
            sec_event_state: core::ptr::null_mut(),
            sec_event_ring: core::ptr::null_mut(),
            work_states: [core::ptr::null_mut(); 12],
            work_rings: [core::ptr::null_mut(); 12],
            ready_ctrl_word: core::ptr::null_mut(),
            pri_devctl_prod: 0,
        };

        initdata::populate_mmio_regmap(
            self.spec,
            self.sgx_phys,
            Some(&self.uat),
            data.bundle.as_mut_slice(),
        );
        initdata::populate_classic_bundle(
            self.spec,
            self.sgx_phys,
            Some(&self.uat),
            opp,
            topo.num_cores_total,
            &mut data,
        );

        root.clean_all();
        region_a.clean_all();
        fwctl.clean_all();
        bundle.clean_all();
        priv_cluster.clean_all();
        hwdata_b.clean_all();
        policy.clean_all();
        lower_uma.clean_all();
        lower_param.clean_all();

        Ok(OwnedInitData {
            _root: root,
            _region_a: region_a,
            _fwctl: fwctl,
            _log_buf: log_buf,
            _bundle: bundle,
            _priv_cluster: priv_cluster,
            _hwdata_b: Some(hwdata_b),
            _policy: policy,
            _qos: None,
            _zero_page: None,
            _compute_sched: None,
            _stamp_page: stamp_page,
            _pb_desc: None,
            _page_pool_desc: None,
            _comp_ring0: None,
            _comp_ring1: None,
            _lower_uma: Some(lower_uma),
            _lower_param: Some(lower_param),
            data,
        })
    }

    fn alloc_and_init_sksm(&self, topo: &Topology, opp: &OppTable) -> Result<OwnedInitData> {
        let p = self.profile;
        let root = self
            .pool
            .alloc_raw_wc(p.initdata_root_size, PTE_FW_SHARED_RW, true)?;
        let region_a = self.pool.alloc_raw_wc(0x4000, PTE_FW_SHARED_RW, true)?;
        let fwctl = self.pool.alloc_raw_wc(0x4000, PTE_FW_SHARED_RW, true)?;
        let log_buf = self.pool.alloc(0x10000, PTE_FW_SHARED_RW)?;
        let bundle = self.pool.alloc(0x34000, PTE_FW_SHARED_RW)?;
        let priv_cluster = self.pool.alloc_raw_wc(0x180000, PTE_FW_SHARED_RW, true)?;
        let policy = self.pool.alloc(0x4000, PTE_FW_SHARED_RW)?;
        let qos = self.pool.alloc_raw_wc(0x4000, PTE_FW_SHARED_RW, true)?;
        let zero_page = self.pool.alloc(PAGE_SIZE, PTE_GPU_FW_SHARED_RW)?;
        let compute_sched = self.pool.alloc(PAGE_SIZE, PTE_FW_SHARED_RW)?;
        // SAFETY: `compute_sched.cpu` is a 16 KiB coherent DMA allocation.
        unsafe {
            let cs = core::slice::from_raw_parts_mut(compute_sched.cpu, 0x40);
            cs.fill(0);
            put_u64(cs, 0x00, 0x0000_0100_0000_ffff);
            put_u64(cs, 0x20, 0x0002_0000_0000_0000);
            put_u64(cs, 0x30, 0x0000_0000_ff00_0000);
        }
        let stamp_page = self
            .pool
            .alloc_raw_wc(PAGE_SIZE, PTE_GPU_FW_SHARED_RW, true)?;
        let pb_desc = self
            .pool
            .alloc_raw_wc(PAGE_SIZE, PTE_GPU_FW_SHARED_RW, true)?;
        let page_pool_desc = self
            .pool
            .alloc_raw_wc(PAGE_SIZE, PTE_GPU_FW_SHARED_RW, true)?;
        let comp_ring0 = self.pool.alloc(
            if self.spec.is_m5_family() {
                0xa0000
            } else {
                0x24000
            },
            PTE_GPU_FW_SHARED_RW,
        )?;
        let comp_ring1 = self.pool.alloc(
            if self.spec.is_m5_family() {
                PAGE_SIZE
            } else {
                0x24000
            },
            PTE_GPU_FW_SHARED_RW,
        )?;
        let kick_shared = if self.spec.is_m5_family() {
            Some(self.pool.alloc(PAGE_SIZE, PTE_GPU_FW_SHARED_RW)?)
        } else {
            None
        };

        let mut data = InitData {
            profile: p,
            root: root.as_fw_buf(),
            region_a: region_a.as_fw_buf(),
            fwctl: fwctl.as_fw_buf(),
            log_buf: log_buf.as_fw_buf(),
            bundle: bundle.as_fw_buf(),
            priv_cluster: priv_cluster.as_fw_buf(),
            hwdata_b: FwBuf::empty(),
            policy: policy.as_fw_buf(),
            qos: qos.as_fw_buf(),
            zero_page: zero_page.as_fw_buf(),
            stamp_page: stamp_page.as_fw_buf(),
            pb_desc: pb_desc.as_fw_buf(),
            page_pool_desc: page_pool_desc.as_fw_buf(),
            comp_ring0: comp_ring0.as_fw_buf(),
            comp_ring1: comp_ring1.as_fw_buf(),
            lower_uma: kick_shared
                .as_ref()
                .map_or(FwBuf::empty(), |k| k.as_fw_buf()),
            lower_param: FwBuf::empty(),
            pri_ctrl_state: core::ptr::null_mut(),
            sec_ctrl_state: core::ptr::null_mut(),
            pri_devctl_ring: core::ptr::null_mut(),
            sec_devctl_ring: core::ptr::null_mut(),
            event_state: core::ptr::null_mut(),
            event_ring: core::ptr::null_mut(),
            sec_event_state: core::ptr::null_mut(),
            sec_event_ring: core::ptr::null_mut(),
            work_states: [core::ptr::null_mut(); 12],
            work_rings: [core::ptr::null_mut(); 12],
            ready_ctrl_word: core::ptr::null_mut(),
            pri_devctl_prod: 0,
        };

        initdata::populate_mmio_regmap(
            self.spec,
            self.sgx_phys,
            Some(&self.uat),
            data.bundle.as_mut_slice(),
        );
        initdata::populate_sksm_bundle(self.spec, topo, Some(&self.uat), opp, &mut data);

        root.clean_all();
        region_a.clean_all();
        fwctl.clean_all();
        bundle.clean_all();
        priv_cluster.clean_all();
        policy.clean_all();
        qos.clean_all();
        zero_page.clean_all();
        compute_sched.clean_all();
        pb_desc.clean_all();
        page_pool_desc.clean_all();
        comp_ring0.clean_all();
        comp_ring1.clean_all();
        if let Some(ref ks) = kick_shared {
            ks.clean_all();
        }

        self.sksm_zero_cpu
            .store(zero_page.cpu as usize as u64, Ordering::Release);
        self.sksm_csched_va
            .store(compute_sched.gpu_va, Ordering::Release);
        self.sksm_qos_cpu
            .store(qos.cpu as usize as u64, Ordering::Release);
        self.sksm_pp_cpu
            .store(page_pool_desc.cpu as usize as u64, Ordering::Release);
        self.sksm_pb_cpu
            .store(pb_desc.cpu as usize as u64, Ordering::Release);
        self.sksm_policy_cpu
            .store(policy.cpu as usize as u64, Ordering::Release);
        if self.spec.is_m5_family() {
            // SAFETY: `priv_cluster` is `0x180000` bytes; M5 `status_config` starts at `0x00ea80`.
            let sc_ptr = unsafe { priv_cluster.cpu.add(0x00ea80) };
            self.m5_status_cfg_cpu
                .store(sc_ptr as usize as u64, Ordering::Release);
        }
        {
            let mut tx = self.sksm_tx.lock();
            tx.work_states = data.work_states;
            tx.work_rings = data.work_rings;
        }

        Ok(OwnedInitData {
            _root: root,
            _region_a: region_a,
            _fwctl: fwctl,
            _log_buf: log_buf,
            _bundle: bundle,
            _priv_cluster: priv_cluster,
            _hwdata_b: None,
            _policy: policy,
            _qos: Some(qos),
            _zero_page: Some(zero_page),
            _compute_sched: Some(compute_sched),
            _stamp_page: stamp_page,
            _pb_desc: Some(pb_desc),
            _page_pool_desc: Some(page_pool_desc),
            _comp_ring0: Some(comp_ring0),
            _comp_ring1: Some(comp_ring1),
            _lower_uma: kick_shared,
            _lower_param: None,
            data,
        })
    }

    fn init_rtkit_instance(
        &self,
        mbox_idx: i32,
        is_secondary: bool,
        classic: bool,
    ) -> Result<*mut bindings::apple_rtkit> {
        let cookie = KBox::new(
            RtkitCookie {
                fw: self as *const Self,
                is_secondary,
            },
            GFP_KERNEL,
        )?;
        let cookie_raw = KBox::into_raw(cookie);
        let ops = if classic {
            &CLASSIC_RTKIT_OPS
        } else {
            &SKSM_RTKIT_OPS
        };

        // SAFETY: `raw_dev`, `cookie_raw`, and static `ops` remain valid until `apple_rtkit_free`.
        let rtk = unsafe {
            bindings::apple_rtkit_init(
                self.raw_dev,
                cookie_raw.cast::<c_void>(),
                core::ptr::null(),
                mbox_idx,
                ops,
            )
        };
        if rtk.is_null() || (rtk as isize) < 0 && (rtk as isize) >= -4095 {
            // SAFETY: reclaim cookie on init error.
            let _ = unsafe { KBox::from_raw(cookie_raw) };
            return Err(EIO);
        }
        if is_secondary {
            self.cookie_sec.store(cookie_raw as u64, Ordering::Release);
            self.rtk_sec.store(rtk as u64, Ordering::Release);
        } else {
            self.cookie_pri.store(cookie_raw as u64, Ordering::Release);
            self.rtk_pri.store(rtk as u64, Ordering::Release);
        }
        Ok(rtk)
    }

    fn classic_enable_axi2af(&self) {
        if self.sgx_base.is_null()
            || !self.spec.has_flag(CHIP_F_AXI2AF)
            || self.sgx_size <= 0x0100_0108
        {
            return;
        }
        for off in [regs::SGX_G16_AXI2AF_0, regs::SGX_G16_AXI2AF_1] {
            // SAFETY: bounds checked above.
            unsafe {
                let p = self.sgx_base.add(off).cast::<u32>();
                let v = core::ptr::read_volatile(p);
                core::ptr::write_volatile(p, v | 1);
            }
        }
        shim::dsb_sy();
    }

    fn classic_publish_host_block(&self) {
        const G16G_OFFS: [usize; 13] = [
            0x00, 0x20, 0x40, 0x08, 0x28, 0x48, 0x10, 0x30, 0x50, 0x18, 0x38, 0x58, 0x60,
        ];
        const G15S_OFFS: [usize; 3] = [0x00, 0x1808, 0x3010];

        if self.sgx_base.is_null() || self.sgx_size <= 0x00d6_40c4 {
            return;
        }
        let is_mc_hb = matches!(self.spec.host_block, HostBlockMode::MultiCluster3);
        let offs: &[usize] = if is_mc_hb { &G15S_OFFS } else { &G16G_OFFS };
        for &o in offs {
            // SAFETY: bounds checked above.
            unsafe {
                let p = self.sgx_base.add(regs::SGX_SCRATCH_BASE + o).cast::<u32>();
                let _ = core::ptr::read_volatile(p);
                core::ptr::write_volatile(p, 0);
            }
        }
        if !is_mc_hb {
            // SAFETY: bounds checked above.
            unsafe {
                let _ = core::ptr::read_volatile(
                    self.sgx_base.add(regs::SGX_SCRATCH_STATUS).cast::<u32>(),
                );
                let r = self.sgx_base.add(regs::SGX_SCRATCH_READY).cast::<u32>();
                let _ = core::ptr::read_volatile(r);
                core::ptr::write_volatile(r, 1);
            }
        }
        shim::dsb_sy();
    }

    fn classic_set_generation(&self, gen: u32) {
        if matches!(self.spec.host_block, HostBlockMode::MultiCluster3) {
            return;
        }
        if self.sgx_base.is_null() || self.sgx_size <= 0x00d6_0004 {
            return;
        }
        // SAFETY: bounds checked above.
        unsafe {
            core::ptr::write_volatile(self.sgx_base.add(regs::SGX_SCRATCH_BASE).cast::<u32>(), gen);
        }
        shim::dsb_sy();
    }

    fn boot_classic(&self, topo: &Topology, opp: &OppTable, asc: &IoRegion) -> Result {
        let is_g15s = self.spec.is_multicluster_host_block();
        self.classic_enable_axi2af();

        let rtk = self.init_rtkit_instance(0, false, true)?;
        let owned = self.alloc_and_init_classic(topo, opp)?;
        let root_va = owned.data.root.gpu_va;
        let log_va = owned.data.log_buf.gpu_va;
        let log_sz = owned.data.log_buf.size;
        let ctrl_state = owned.data.pri_ctrl_state;
        let devctl_ring = owned.data.pri_devctl_ring;
        let ready_word = owned.data.ready_ctrl_word;
        self.event_state_ptr
            .store(owned.data.event_state as usize as u64, Ordering::Release);
        self.event_ring_ptr
            .store(owned.data.event_ring as usize as u64, Ordering::Release);
        self.sec_event_state_ptr.store(
            owned.data.sec_event_state as usize as u64,
            Ordering::Release,
        );
        self.sec_event_ring_ptr
            .store(owned.data.sec_event_ring as usize as u64, Ordering::Release);
        // SAFETY: `priv_cluster` is 0x90000 bytes; stats ring state sits at +0x00c0.
        self.stats_state_ptr.store(
            unsafe { owned.data.priv_cluster.cpu.add(0x00c0) } as usize as u64,
            Ordering::Release,
        );
        self.priv_cpu_ptr.store(
            owned.data.priv_cluster.cpu as usize as u64,
            Ordering::Release,
        );
        self.priv_gpu_va
            .store(owned.data.priv_cluster.gpu_va, Ordering::Release);
        *self.init_store.lock() = Some(owned);

        self.uat.pre_run_ppl_bootstrap();

        /* Assert ASC_CPU_RUN AFTER apple_rtkit_init & PPL handoff publish */
        // SAFETY: `rtk` is live.
        unsafe { bindings::apple_rtkit_set_recv_enabled(rtk, true) };
        if asc.size >= (regs::ASC_CPU_CONTROL + 4) as u64 {
            let v = asc.read32(regs::ASC_CPU_CONTROL);
            asc.write32(regs::ASC_CPU_CONTROL, v | regs::ASC_CPU_RUN);
            shim::dsb_sy();
        }

        if let Err(e) = self.uat.await_ppl_magic() {
            if !self.raw_dev.is_null() && asc.size >= (regs::ASC_CPU_STATUS + 4) as u64 {
                // SAFETY: `raw_dev` is valid during probe.
                let dev: &kernel::device::Device =
                    unsafe { kernel::device::Device::from_raw(self.raw_dev) };
                dev_warn!(
                    dev,
                    "PPL handshake timed out (asc_ctl={:#x} asc_st={:#x})\n",
                    asc.read32(regs::ASC_CPU_CONTROL),
                    asc.read32(regs::ASC_CPU_STATUS),
                );
            }
            return Err(e);
        }

        let log_msg = (0x9u64 << 52)
            | ((((log_sz >> 12) as u64) & 0xff) << 44)
            | (log_va & FW_ADDR_LOW44_MASK);
        shim::rtkit_boot_with_log(rtk, log_msg, &self.shmem_ready, &self.crashed)?;

        self.classic_publish_host_block();

        // SAFETY: `rtk` is live.
        to_result(unsafe { bindings::apple_rtkit_start_ep(rtk, regs::EP_FIRMWARE) })?;
        to_result(unsafe { bindings::apple_rtkit_start_ep(rtk, regs::EP_DOORBELL) })?;

        /* Send MSG_INITDATA */
        let init_msg = regs::rtkit_msg_initdata(root_va);
        // SAFETY: `rtk` is live.
        to_result(unsafe {
            bindings::apple_rtkit_send_message(
                rtk,
                regs::EP_FIRMWARE,
                init_msg,
                core::ptr::null_mut(),
                false,
            )
        })?;

        /* 1. Opening NOP (prod=1) & wait READY == 1 + cons/comp >= 1 */
        let init_db = if is_g15s {
            regs::RTKIT_DB_DEVCTL_27_2
        } else {
            regs::RTKIT_DB_DEVCTL_INIT
        };
        let recv_db = if is_g15s {
            regs::RTKIT_DB_G15S_RECV
        } else {
            regs::RTKIT_DB_G16G_RECV
        };
        self.classic_set_generation(1);
        self.send_classic_devctl_doorbell(rtk, init_db)?;
        self.wait_classic_devctl(ctrl_state, ready_word, 1, true)?;

        /* 2. Submit IMPORT_GLOBALS (0x35) & wait cons/comp >= 2 */
        self.submit_classic_devctl_rec(
            rtk,
            ctrl_state,
            devctl_ring,
            abi::DEVCTL_IMPORT_GLOBALS,
            0,
        )?;

        /* 3. Submit IDLE_POWER_OFF (0x0a, arg0=0 hold awake) & wait cons/comp >= 3 */
        self.submit_classic_devctl_rec(
            rtk,
            ctrl_state,
            devctl_ring,
            abi::DEVCTL_IDLE_POWER_OFF,
            0,
        )?;

        /* 4. Arm receive doorbell & confirm firmware settles cleanly */
        self.send_classic_devctl_doorbell(rtk, recv_db)?;
        for _ in 0..20 {
            if self.crashed.load(Ordering::Acquire) != 0 {
                return Err(EIO);
            }
            fsleep(Delta::from_micros(1000));
        }

        /* 5. Register shared Classic 27.2 scheduling context via TA zero-stamp barrier */
        self.register_classic_context(is_g15s)?;

        /* 6. Lift Classic 27.2 pstate selectors from startup S1 (100) to full OPP ceiling */
        let ceiling = (opp.count.saturating_sub(1)).clamp(1, 10);
        let pstate_val = (ceiling as u32) * 100;
        {
            let store = self.init_store.lock();
            if let Some(ref owned) = *store {
                let pol = owned.data.policy.cpu;
                if !pol.is_null() && owned.data.policy.size >= 0x100 {
                    // SAFETY: `policy` (`globals`) is a live 16 KiB coherent DMA buffer.
                    unsafe {
                        for off in [0x8cusize, 0x90, 0x9c] {
                            core::ptr::write_volatile(
                                pol.add(off).cast::<u32>(),
                                pstate_val.to_le(),
                            );
                        }
                        shim::clean_range(pol.add(0x80), 64);
                    }
                    shim::dsb_sy();
                }
            }
        }
        if !self.raw_dev.is_null() {
            // SAFETY: `raw_dev` is live during probe.
            let dev: &kernel::device::Device =
                unsafe { kernel::device::Device::from_raw(self.raw_dev) };
            dev_info!(
                dev,
                "Classic 27.2 pstate ceiling raised to S{} ({} MHz, selector={})\n",
                ceiling,
                opp.freq_mhz[ceiling],
                pstate_val,
            );
        }
        Ok(())
    }

    fn register_classic_context(&self, is_g15s: bool) -> Result {
        let reg = self.alloc_fw_obj(0x10000, false)?;
        let base_va = reg.gpu_va;
        let sched_ctx_va = base_va + 0x0000;
        let qstate_va = base_va + 0x0100;
        let job_list_va = base_va + 0x0200;
        let zero_va = base_va + 0x0300;
        let barrier_va = base_va + 0x0400;
        let ring_va = base_va + 0x0800;
        let qinfo_va = base_va + 0x2000;

        // SAFETY: `reg.cpu` is a 64 KiB coherent DMA allocation.
        unsafe {
            let buf = core::slice::from_raw_parts_mut(reg.cpu, 0x10000);
            buf.fill(0);
            crate::cmd::encode_classic_sched_ctx(&mut buf[0x0000..0x0038]);
            put_u32(buf, 0x0100 + 0x50, 256); /* qstate.CAP */
            put_u64(buf, 0x0200 + 0x08, job_list_va); /* job_list.SELF */
            put_u32(buf, 0x0400 + 0x00, 4); /* BARRIER op */
            put_u64(buf, 0x0400 + 0x04, zero_va);
            put_u64(buf, 0x0400 + 0x0c, zero_va);
            put_u32(buf, 0x0400 + 0x20, 0x80);
            put_u64(buf, 0x0800, barrier_va); /* ring[0] */
            crate::cmd::encode_classic_qinfo(
                &mut buf[0x2000..0x2000 + 0x24c0],
                is_g15s,
                qstate_va,
                ring_va,
                job_list_va,
                qinfo_va,
                sched_ctx_va,
            );
        }
        reg.clean_all();
        shim::dsb_sy();

        // SAFETY: `reg.cpu` is valid; publish qstate.WRITE = 1 after ring[0].
        unsafe {
            core::ptr::write_volatile(reg.cpu.add(0x0100 + 0x40).cast::<u32>(), 1u32.to_le());
        }
        reg.clean_range(0x0100, 0x60);
        shim::dsb_sy();

        self.submit_classic_work(0, qinfo_va, 1, 0, true)?;

        let mut registered = false;
        let mut ctx_word = 0u32;
        for _ in 0..2000 {
            if self.crashed.load(Ordering::Acquire) != 0 {
                return Err(EIO);
            }
            self.drain_events_hardirq();
            shim::flush_inval_range(reg.cpu, 0x200);
            // SAFETY: `reg.cpu` covers sched_ctx (+0x0000) and qstate (+0x0100).
            let (ctx, qread) = unsafe {
                (
                    u32::from_le(core::ptr::read_volatile(reg.cpu.cast::<u32>())),
                    u32::from_le(core::ptr::read_volatile(
                        reg.cpu.add(0x0100 + 0x30).cast::<u32>(),
                    )),
                )
            };
            ctx_word = ctx;
            let ctx_ok =
                (ctx & 0xff) != 0xff && ((ctx >> 8) & 0xff) != 0xff && ((ctx >> 16) & 0xff) == 4;
            if ctx_ok && qread == 1 {
                registered = true;
                break;
            }
            fsleep(Delta::from_micros(1000));
        }

        if !registered {
            return Err(ETIMEDOUT);
        }
        self.classic_sched_ctx_va
            .store(sched_ctx_va, Ordering::Release);
        *self.classic_boot_graph.lock() = Some(reg);

        // SAFETY: `raw_dev` is live during probe.
        let dev: &kernel::device::Device =
            unsafe { kernel::device::Device::from_raw(self.raw_dev) };
        dev_info!(
            dev,
            "Classic 27.2 scheduler context registered (sched_ctx={:#x}, state={:#x})\n",
            sched_ctx_va,
            ctx_word,
        );
        Ok(())
    }

    fn submit_classic_devctl_rec(
        &self,
        rtk: *mut bindings::apple_rtkit,
        ctrl_state: *mut FwRingState,
        devctl_ring: *mut FwDevctlRec,
        opcode: u32,
        arg0: u32,
    ) -> Result {
        if devctl_ring.is_null() || ctrl_state.is_null() {
            return Ok(());
        }
        let target = {
            let mut tx = self.classic_tx.lock();
            let slot = (tx.devctl_prod & 0xff) as usize;
            // SAFETY: `slot < 256` inside 256-slot devctl ring.
            unsafe {
                let rec = devctl_ring.add(slot);
                core::ptr::write_bytes(rec, 0, 1);
                core::ptr::write_volatile(&raw mut (*rec).opcode, opcode.to_le());
                core::ptr::write_volatile(&raw mut (*rec).arg0, arg0.to_le());
                shim::clean_range(rec.cast::<u8>(), core::mem::size_of::<FwDevctlRec>());
                tx.devctl_prod = tx.devctl_prod.wrapping_add(1);
                self.classic_set_generation(tx.devctl_prod);
                core::ptr::write_volatile(&raw mut (*ctrl_state).producer, tx.devctl_prod.to_le());
                shim::clean_range(ctrl_state.cast::<u8>(), core::mem::size_of::<FwRingState>());
                shim::dsb_sy();
            }
            tx.devctl_prod
        };
        self.send_classic_devctl_doorbell(rtk, regs::RTKIT_DB_DEVCTL_27_2)?;
        self.wait_classic_devctl(ctrl_state, core::ptr::null_mut(), target, false)
    }

    fn send_classic_devctl_doorbell(&self, rtk: *mut bindings::apple_rtkit, msg: u64) -> Result {
        // SAFETY: `rtk` is live.
        to_result(unsafe {
            bindings::apple_rtkit_send_message(
                rtk,
                regs::EP_DOORBELL,
                msg,
                core::ptr::null_mut(),
                false,
            )
        })
    }

    fn wait_classic_devctl(
        &self,
        ctrl_state: *mut FwRingState,
        ready_word: *mut u32,
        target: u32,
        check_ready: bool,
    ) -> Result {
        if ctrl_state.is_null() {
            return Ok(());
        }
        let is_g15_abi = self.spec.is_classic_g15();
        let mut stable_ms = 0u32;
        for _ in 0..1000 {
            if self.crashed.load(Ordering::Acquire) != 0 {
                return Err(EIO);
            }
            shim::flush_inval_range(ctrl_state.cast::<u8>(), core::mem::size_of::<FwRingState>());
            // SAFETY: `ctrl_state` and `ready_word` are valid coherent pointers.
            let (cons, comp, ready) = unsafe {
                let c = u32::from_le(core::ptr::read_volatile(&raw const (*ctrl_state).consumer));
                let k = if is_g15_abi {
                    u32::from_le(core::ptr::read_volatile(
                        ctrl_state.cast::<u8>().add(8).cast::<u32>(),
                    ))
                } else {
                    u32::from_le(core::ptr::read_volatile(
                        &raw const (*ctrl_state).completion,
                    ))
                };
                let r = if check_ready && !ready_word.is_null() {
                    shim::flush_inval_range(ready_word.cast::<u8>(), 4);
                    u32::from_le(core::ptr::read_volatile(ready_word))
                } else {
                    1
                };
                (c, k, r)
            };
            if cons >= target && comp >= target && ready == 1 {
                if !check_ready || {
                    stable_ms += 1;
                    stable_ms >= 50
                } {
                    return Ok(());
                }
            } else {
                stable_ms = 0;
            }
            fsleep(Delta::from_micros(1000));
        }
        Err(ETIMEDOUT)
    }

    fn sksm_preboot_hw_setup(&self) {
        if self.sgx_base.is_null() {
            return;
        }
        if self.spec.has_flag(CHIP_F_FABRIC_BRIDGE)
            && self.sgx_size > (regs::SGX_G17_BRIDGE_CTRL_1 + 4) as u64
        {
            for off in [regs::SGX_G17_BRIDGE_CTRL_0, regs::SGX_G17_BRIDGE_CTRL_1] {
                // SAFETY: bounds checked above.
                unsafe {
                    let p = self.sgx_base.add(off).cast::<u32>();
                    let v = core::ptr::read_volatile(p);
                    core::ptr::write_volatile(p, v | 1);
                }
            }
            shim::dsb_sy();
        }
    }

    fn sksm_postboot_hw_setup(&self) {
        if self.sgx_base.is_null() {
            return;
        }
        if self.spec.has_flag(CHIP_F_M5_FW_PREP)
            && self.sgx_size > (regs::SGX_G17_M5_PREP + 4) as u64
        {
            // SAFETY: bounds checked above.
            unsafe {
                let p = self.sgx_base.add(regs::SGX_G17_M5_PREP).cast::<u32>();
                let v = core::ptr::read_volatile(p);
                core::ptr::write_volatile(p, v | 1);
            }
        }
        if !self.spec.is_m5_family() && self.sgx_size > (regs::SGX_G17_GATING_CTRL + 4) as u64 {
            // SAFETY: bounds checked above.
            unsafe {
                let p = self.sgx_base.add(regs::SGX_G17_GATING_CTRL).cast::<u32>();
                let v = core::ptr::read_volatile(p);
                core::ptr::write_volatile(p, v & !0x6);
            }
        }
        shim::dsb_sy();
    }

    fn boot_sksm(&self, topo: &Topology, opp: &OppTable, asc: &IoRegion) -> Result {
        let dual_asc = self.spec.has_flag(CHIP_F_DUAL_ASC);
        let await_ack = self.spec.has_flag(CHIP_F_SKSM_AWAIT_ACK);

        /* 1. Enable fabric bridge BEFORE starting any ASC CPU (required on T8140 G17P) */
        self.sksm_preboot_hw_setup();

        /* 2. Register RTKit instance(s) BEFORE starting ASC CPU(s) */
        let rtk_pri = self.init_rtkit_instance(0, false, false)?;
        let rtk_sec = if dual_asc {
            Some(self.init_rtkit_instance(1, true, false)?)
        } else {
            None
        };

        /* 3. Sequentially start primary ASC -> wake -> start_ep(0x20, 0x21) */
        // SAFETY: `rtk_pri` is live.
        unsafe { bindings::apple_rtkit_set_recv_enabled(rtk_pri, true) };
        if !self.mbox_pri.is_null() {
            shim::mbox_start_cpu(self.mbox_pri)?;
        } else if asc.size >= (regs::ASC_CPU_CONTROL + 4) as u64 {
            let v = asc.read32(regs::ASC_CPU_CONTROL);
            asc.write32(regs::ASC_CPU_CONTROL, v | regs::ASC_CPU_RUN);
        }
        // SAFETY: `rtk_pri` is live.
        to_result(unsafe { bindings::apple_rtkit_wake(rtk_pri) })?;
        to_result(unsafe { bindings::apple_rtkit_start_ep(rtk_pri, regs::EP_FIRMWARE) })?;
        to_result(unsafe { bindings::apple_rtkit_start_ep(rtk_pri, regs::EP_DOORBELL) })?;

        /* 4. Then start secondary ASC -> wake -> start_ep(0x20, 0x21) */
        if let Some(sec) = rtk_sec {
            // SAFETY: `sec` is live.
            unsafe { bindings::apple_rtkit_set_recv_enabled(sec, true) };
            if !self.mbox_sec.is_null() {
                shim::mbox_start_cpu(self.mbox_sec)?;
            }
            // SAFETY: `sec` is live.
            to_result(unsafe { bindings::apple_rtkit_wake(sec) })?;
            to_result(unsafe { bindings::apple_rtkit_start_ep(sec, regs::EP_FIRMWARE) })?;
            to_result(unsafe { bindings::apple_rtkit_start_ep(sec, regs::EP_DOORBELL) })?;
        }

        /* 5. Adopt PublishedRoots L1[2] BEFORE allocating & mapping InitData */
        if self.spec.uat_mode == UatMode::PublishedRoots {
            let (roots, fw_l2) = self.uat.post_wake_adopt_published_roots()?;
            // SAFETY: `raw_dev` is valid during probe.
            let dev: &kernel::device::Device =
                unsafe { kernel::device::Device::from_raw(self.raw_dev) };
            dev_info!(
                dev,
                "UAT PublishedRoots adopted: root[0..2]={:#x} {:#x} {:#x} (fw_l2={:#x})\n",
                roots[0],
                roots[1],
                roots[2],
                fw_l2,
            );
        }

        let owned = self.alloc_and_init_sksm(topo, opp)?;
        let root_va = owned.data.root.gpu_va;
        let pri_ctrl = owned.data.pri_ctrl_state;
        let sec_ctrl = owned.data.sec_ctrl_state;
        self.event_state_ptr
            .store(owned.data.event_state as usize as u64, Ordering::Release);
        self.event_ring_ptr
            .store(owned.data.event_ring as usize as u64, Ordering::Release);
        self.sec_event_state_ptr.store(
            owned.data.sec_event_state as usize as u64,
            Ordering::Release,
        );
        self.sec_event_ring_ptr
            .store(owned.data.sec_event_ring as usize as u64, Ordering::Release);
        let pri_status_a_off: usize = if self.spec.is_m5_family() {
            0x00f200
        } else {
            0x00ee40
        };
        // SAFETY: `priv_cluster` is 0x180000 bytes; SKSM stats state sits at `pri_status_a_off + 0x280`.
        self.stats_state_ptr.store(
            unsafe { owned.data.priv_cluster.cpu.add(pri_status_a_off + 0x280) } as usize as u64,
            Ordering::Release,
        );
        self.priv_cpu_ptr.store(
            owned.data.priv_cluster.cpu as usize as u64,
            Ordering::Release,
        );
        self.priv_gpu_va
            .store(owned.data.priv_cluster.gpu_va, Ordering::Release);
        *self.init_store.lock() = Some(owned);
        self.uat.sync_and_mirror();
        self.sksm_postboot_hw_setup();

        /* 6. Send InitData to primary (and secondary) + await 0x09 ACK */
        self.send_sksm_initdata(rtk_pri, root_va, await_ack)?;
        if let Some(sec) = rtk_sec {
            self.send_sksm_initdata(sec, root_va + 0x8000, await_ack)?;
        }

        /* 7. Send POWER_ON_DONE (0x89 << 48) on EP 0x21 */
        if await_ack {
            // SAFETY: `rtk_pri` / `rtk_sec` are live.
            unsafe {
                let _ = bindings::apple_rtkit_send_message(
                    rtk_pri,
                    regs::EP_DOORBELL,
                    regs::RTKIT_MSG_POWER_ON_DONE,
                    core::ptr::null_mut(),
                    false,
                );
                if let Some(sec) = rtk_sec {
                    let _ = bindings::apple_rtkit_send_message(
                        sec,
                        regs::EP_DOORBELL,
                        regs::RTKIT_MSG_POWER_ON_DONE,
                        core::ptr::null_mut(),
                        false,
                    );
                }
            }
        }

        /* 8. Wait for opening DevCtl records to retire (up to 100 ms, checking crash) */
        for _ in 0..100 {
            if self.crashed.load(Ordering::Acquire) != 0 {
                return Err(EIO);
            }
            let pri_ok = if !pri_ctrl.is_null() {
                shim::flush_inval_range(pri_ctrl.cast::<u8>(), core::mem::size_of::<FwRingState>());
                // SAFETY: valid coherent pointer.
                unsafe {
                    u32::from_le(core::ptr::read_volatile(&raw const (*pri_ctrl).consumer)) == 1
                        && u32::from_le(core::ptr::read_volatile(&raw const (*pri_ctrl).completion))
                            == 1
                }
            } else {
                true
            };
            let sec_ok = !dual_asc || sec_ctrl.is_null() || {
                shim::flush_inval_range(sec_ctrl.cast::<u8>(), core::mem::size_of::<FwRingState>());
                // SAFETY: valid coherent pointer.
                unsafe {
                    u32::from_le(core::ptr::read_volatile(&raw const (*sec_ctrl).consumer)) == 1
                        && u32::from_le(core::ptr::read_volatile(&raw const (*sec_ctrl).completion))
                            == 1
                }
            };
            if pri_ok && sec_ok {
                return Ok(());
            }
            fsleep(Delta::from_micros(1000));
        }
        if self.crashed.load(Ordering::Acquire) != 0 {
            return Err(EIO);
        }
        Ok(())
    }

    fn send_sksm_initdata(
        &self,
        rtk: *mut bindings::apple_rtkit,
        root_va: u64,
        await_ack: bool,
    ) -> Result {
        if self.crashed.load(Ordering::Acquire) != 0 {
            return Err(EIO);
        }
        if await_ack {
            self.init_acked.store(false, Ordering::Release);
        }
        // SAFETY: `rtk` is live.
        to_result(unsafe {
            bindings::apple_rtkit_send_message(
                rtk,
                regs::EP_FIRMWARE,
                regs::rtkit_msg_initdata(root_va),
                core::ptr::null_mut(),
                false,
            )
        })?;
        if await_ack {
            for _ in 0..4000 {
                if self.crashed.load(Ordering::Acquire) != 0 {
                    return Err(EIO);
                }
                if self.init_acked.load(Ordering::Acquire) {
                    return Ok(());
                }
                fsleep(Delta::from_micros(500));
            }
            return Err(ETIMEDOUT);
        }
        if self.crashed.load(Ordering::Acquire) != 0 {
            return Err(EIO);
        }
        Ok(())
    }

    /// Raw hard-IRQ & threaded message handler: drains completion events directly
    /// into per-QID leaf `StampSlot`s with ZERO global device mutex.
    fn handle_msg_irq(&self, is_secondary: bool, ep: u8, msg: u64) -> bool {
        if ep != regs::EP_FIRMWARE {
            return false;
        }
        if (msg >> 48) == regs::RTKIT_MSG_INITDATA_ACK {
            self.init_acked.store(true, Ordering::Release);
            return true;
        }
        if msg == regs::RTKIT_MSG_EVENTS {
            self.drain_event_ring_hardirq(is_secondary);
            return true;
        }
        false
    }

    fn drain_events_hardirq(&self) {
        self.drain_event_ring_hardirq(false);
        if self.sec_event_state_ptr.load(Ordering::Acquire) != 0 {
            self.drain_event_ring_hardirq(true);
        }
    }

    fn drain_event_ring_hardirq(&self, is_secondary: bool) {
        let _guard = self.event_lock.lock();
        let (st, ring) = if is_secondary {
            (
                self.sec_event_state_ptr.load(Ordering::Acquire) as usize as *mut FwRingState,
                self.sec_event_ring_ptr.load(Ordering::Acquire) as usize as *mut FwEventRecord,
            )
        } else {
            (
                self.event_state_ptr.load(Ordering::Acquire) as usize as *mut FwRingState,
                self.event_ring_ptr.load(Ordering::Acquire) as usize as *mut FwEventRecord,
            )
        };
        if st.is_null() || ring.is_null() {
            return;
        }

        shim::flush_inval_range(st.cast::<u8>(), core::mem::size_of::<FwRingState>());
        // SAFETY: `st` and `ring` are valid device-lifetime 256-slot event rings.
        unsafe {
            let mut cons = u32::from_le(core::ptr::read_volatile(&raw const (*st).consumer));
            let prod = u32::from_le(core::ptr::read_volatile(&raw const (*st).producer));
            let gpu_ts = shim::timer_counter();
            let mut processed = 0u32;

            while cons != prod && processed < 256 {
                let idx = (cons & 0xff) as usize;
                let rec = ring.add(idx);
                shim::flush_inval_range(rec.cast::<u8>(), core::mem::size_of::<FwEventRecord>());
                let tag = u32::from_le(core::ptr::read_volatile(&raw const (*rec).tag));
                if tag == abi::EVENT_TAG_STAMP {
                    /* 128-bit event completion bitmask across words[0..4] */
                    for w in 0..4usize {
                        let mut bits =
                            u32::from_le(core::ptr::read_volatile(&raw const (*rec).words[w]));
                        while bits != 0 {
                            let b = bits.trailing_zeros();
                            bits &= bits - 1;
                            let ev = (w as u32) * 32 + b;
                            self.retire_qid_hardirq(ev, gpu_ts);
                        }
                    }
                } else if !self.spec.is_classic() && tag == abi::EVENT_TAG_TVB_GROW {
                    let w0 = u32::from_le(core::ptr::read_volatile(&raw const (*rec).words[0]));
                    let w1 = u32::from_le(core::ptr::read_volatile(&raw const (*rec).words[1]));
                    let w2 = u32::from_le(core::ptr::read_volatile(&raw const (*rec).words[2]));
                    let w3 = u32::from_le(core::ptr::read_volatile(&raw const (*rec).words[3]));
                    let w4 = u32::from_le(core::ptr::read_volatile(&raw const (*rec).words[4]));
                    let w5 = u32::from_le(core::ptr::read_volatile(&raw const (*rec).words[5]));
                    let req = TvbGrowReq {
                        vm_slot: w0 as i32,
                        buffer_slot: w1,
                        counter: w2,
                        subpipe: w3,
                        halt_count: (w4 as u64) | ((w5 as u64) << 32),
                    };
                    {
                        let mut q = self.sksm_tvb_queue.lock();
                        let next_head = (q.head + 1) & 31;
                        if next_head != q.tail {
                            let idx = q.head;
                            q.ring[idx] = req;
                            q.head = next_head;
                        }
                    }
                    let w =
                        self.sksm_tvb_work.load(Ordering::Acquire) as usize as *mut shim::WorkCtx;
                    let _ = shim::work_queue(w);
                } else if !self.spec.is_classic() && tag == abi::EVENT_TAG_CTX_KILLED {
                    /* ContextKill (0x29) acknowledgement from firmware: record cookie(s) for quarantine reclaim. */
                    let w0 = u32::from_le(core::ptr::read_volatile(&raw const (*rec).words[0]));
                    let w1 = u32::from_le(core::ptr::read_volatile(&raw const (*rec).words[1]));
                    let w2 = u32::from_le(core::ptr::read_volatile(&raw const (*rec).words[2]));
                    let w3 = u32::from_le(core::ptr::read_volatile(&raw const (*rec).words[3]));
                    let c0 = (w0 as u64) | ((w1 as u64) << 32);
                    let c1 = (w2 as u64) | ((w3 as u64) << 32);
                    let mut kc = self.killed_cookies.lock();
                    for c in [c0, c1] {
                        if c != 0 {
                            let idx = kc.head & 63;
                            kc.ring[idx] = c;
                            kc.head = kc.head.wrapping_add(1);
                        }
                    }
                } else {
                    let w0 = u32::from_le(core::ptr::read_volatile(&raw const (*rec).words[0]));
                    let w1 = u32::from_le(core::ptr::read_volatile(&raw const (*rec).words[1]));
                    let w2 = u32::from_le(core::ptr::read_volatile(&raw const (*rec).words[2]));
                    let w3 = u32::from_le(core::ptr::read_volatile(&raw const (*rec).words[3]));
                    let (finfo, faddr) = if !self.sgx_base.is_null() && self.sgx_size > 0xd8d0 {
                        (
                            core::ptr::read_volatile(self.sgx_base.add(0xd8c0).cast::<u64>()),
                            core::ptr::read_volatile(self.sgx_base.add(0xd8c8).cast::<u64>()),
                        )
                    } else {
                        (0, 0)
                    };
                    if !self.raw_dev.is_null() && self.allow_fw_event_log() {
                        let dev: &kernel::device::Device =
                            kernel::device::Device::from_raw(self.raw_dev);
                        dev_warn!(
                            dev,
                            "fw event tag={} w=[{:#x},{:#x},{:#x},{:#x}] fault_info={:#x} fault_addr={:#x}\n",
                            tag, w0, w1, w2, w3, finfo, faddr,
                        );
                    }
                    if tag == abi::EVENT_TAG_FAULT || tag == abi::EVENT_TAG_RESTART {
                        self.fault_count.fetch_add(1, Ordering::Relaxed);
                        if self.spec.is_classic() || tag == abi::EVENT_TAG_RESTART {
                            self.classic_last_fault_info.store(finfo, Ordering::Release);
                            self.classic_last_fault_addr.store(faddr, Ordering::Release);
                            if tag == abi::EVENT_TAG_RESTART {
                                self.classic_last_blamed_qid
                                    .store(w2 as i32, Ordering::Release);
                            }
                            let w = self.classic_recovery_work.load(Ordering::Acquire) as usize
                                as *mut shim::WorkCtx;
                            let _ = shim::work_queue(w);
                        } else if tag == abi::EVENT_TAG_FAULT && w2 < MAX_QIDS {
                            self.irq_slot_readers.fetch_add(1, Ordering::AcqRel);
                            let entry = self.slots.lock()[w2 as usize].clone();
                            if let Some(ent) = entry {
                                ent.slot.note_fault_hardirq(
                                    kernel::uapi::drm_aurora_vm_status_code_DRM_AURORA_VM_STATUS_FAULT,
                                    faddr << 6,
                                    ((finfo >> 9) & 0xff) as u32,
                                    (finfo & 0xffff_ffff) as u32,
                                    self.reset_generation(),
                                );
                                ent.slot.retire_hardirq(
                                    (w3 / 0x100) as u64,
                                    gpu_ts,
                                    &self.completions_total,
                                );
                                drop(ent);
                            }
                            self.irq_slot_readers.fetch_sub(1, Ordering::Release);
                        }
                    }
                }
                cons = cons.wrapping_add(1) & 0xff;
                processed += 1;
            }
            if processed != 0 {
                core::ptr::write_volatile(&raw mut (*st).consumer, cons.to_le());
                shim::clean_range(st.cast::<u8>(), core::mem::size_of::<FwRingState>());
                shim::dsb_sy();
            }
        }

        /* Drain firmware stats ring periodically (every 16 completions) so telemetry
         * never backs up while avoiding 2 extra cache ops + DSB SY on every completion IRQ. */
        if (self.completions_total.load(Ordering::Relaxed) & 0xf) == 0 {
            let stats_st =
                self.stats_state_ptr.load(Ordering::Acquire) as usize as *mut FwRingState;
            if !stats_st.is_null() {
                shim::flush_inval_range(stats_st.cast::<u8>(), core::mem::size_of::<FwRingState>());
                // SAFETY: `stats_st` is a valid device-lifetime `FwRingState`.
                unsafe {
                    let sc =
                        u32::from_le(core::ptr::read_volatile(&raw const (*stats_st).consumer));
                    let sp =
                        u32::from_le(core::ptr::read_volatile(&raw const (*stats_st).producer));
                    if sc != sp && sp < 256 {
                        core::ptr::write_volatile(&raw mut (*stats_st).consumer, sp.to_le());
                        shim::clean_range(
                            stats_st.cast::<u8>(),
                            core::mem::size_of::<FwRingState>(),
                        );
                    }
                }
            }
        }
    }

    pub(crate) fn allow_fw_event_log(&self) -> bool {
        let now = shim::timer_counter();
        let interval = (shim::timer_freq() / 5).max(1); /* ~200 ms refill */
        let prev = self.fw_event_log_last_tick.load(Ordering::Relaxed);
        if now.wrapping_sub(prev) >= interval {
            if self
                .fw_event_log_last_tick
                .compare_exchange(prev, now, Ordering::Relaxed, Ordering::Relaxed)
                .is_ok()
            {
                self.fw_event_log_budget.store(15, Ordering::Relaxed);
                return true;
            }
        }
        let mut cur = self.fw_event_log_budget.load(Ordering::Relaxed);
        while cur > 0 {
            match self.fw_event_log_budget.compare_exchange_weak(
                cur,
                cur - 1,
                Ordering::Relaxed,
                Ordering::Relaxed,
            ) {
                Ok(_) => return true,
                Err(next) => cur = next,
            }
        }
        false
    }

    fn was_cookie_killed(&self, cookie: u64) -> bool {
        if cookie == 0 {
            return false;
        }
        let kc = self.killed_cookies.lock();
        kc.ring.iter().any(|&c| c == cookie)
    }

    fn release_m5_gating_hold(&self) {
        if self.m5_gating_held.swap(false, Ordering::AcqRel)
            && !self.sgx_base.is_null()
            && self.sgx_size > (regs::SGX_G17_GATING_CTRL + 4) as u64
        {
            // SAFETY: bounds checked above.
            unsafe {
                let p = self.sgx_base.add(regs::SGX_G17_GATING_CTRL).cast::<u32>();
                let v = core::ptr::read_volatile(p);
                core::ptr::write_volatile(p, v & !0x4);
                let _ = core::ptr::read_volatile(p);
            }
            shim::dsb_sy();
        }
    }

    pub(crate) fn sync_irq_slot_readers(&self) {
        for _ in 0..200 {
            if self.irq_slot_readers.load(Ordering::Acquire) == 0 {
                break;
            }
            fsleep(Delta::from_micros(50));
        }
    }

    /// The completion stamp in a pipe's `user_stamp` cell (24 bits, `stamp * 0x100` on the wire).
    ///
    /// # Safety
    /// `p` must point to a live `user_stamp` cell of at least 64 bytes.
    unsafe fn read_user_stamp(p: *mut u8) -> u64 {
        shim::flush_inval_range(p, 64);
        // SAFETY: the caller guarantees `p` is a live `user_stamp` cell.
        let raw = u32::from_le(unsafe { core::ptr::read_volatile(p.cast::<u32>()) });
        (raw / 0x100) as u64
    }

    /// Retire, from task context, every entry of `slot` that the `user_stamp` cell at
    /// `stamp_cpu` shows finished, exactly as the completion IRQ would have.
    ///
    /// # Safety
    /// `stamp_cpu` must point to the live `user_stamp` cell `slot` was registered with.
    pub(crate) unsafe fn retire_to_user_stamp(&self, slot: &StampSlot, stamp_cpu: *mut u8) {
        // SAFETY: guaranteed by the caller.
        let hw_stamp = unsafe { Self::read_user_stamp(stamp_cpu) };
        slot.retire_hardirq(hw_stamp, shim::timer_counter(), &self.completions_total);
    }

    fn retire_qid_hardirq(&self, ev: u32, gpu_ts: u64) {
        if ev >= MAX_QIDS {
            return;
        }
        self.irq_slot_readers.fetch_add(1, Ordering::AcqRel);
        let entry = self.slots.lock()[ev as usize].clone();
        if let Some(ent) = entry {
            let hw_stamp = if ent.user_stamp_cpu != 0 {
                // SAFETY: `user_stamp_cpu` points to the queue's live uncached `user_stamp` cell.
                unsafe { Self::read_user_stamp(ent.user_stamp_cpu as *mut u8) }
            } else {
                u64::MAX
            };
            ent.slot
                .retire_hardirq(hw_stamp, gpu_ts, &self.completions_total);
            drop(ent);
        }
        self.irq_slot_readers.fetch_sub(1, Ordering::Release);
    }

    /// Submit one 0x18-byte `SubmitRecord` to Classic 27.2 channel `ch` (0=TA, 1=FS, 2=Compute)
    /// and ring mailbox EP 0x21 doorbell `0x0083_0000_0000_0000 | ch`.
    pub(crate) fn submit_classic_work(
        &self,
        ch: usize,
        qinfo_va: u64,
        head: u16,
        event_slot: u8,
        new_queue: bool,
    ) -> Result {
        if ch >= 12 {
            return Err(EINVAL);
        }
        let is_g15_abi = self.spec.is_classic_g15();
        let ring_hdr: usize = if is_g15_abi { 8 } else { 0 };
        let rtk = self.rtk_pri.load(Ordering::Acquire) as *mut bindings::apple_rtkit;
        let priv_cpu = self.priv_cpu_ptr.load(Ordering::Acquire) as usize as *mut u8;
        if rtk.is_null() || priv_cpu.is_null() {
            return Err(ENODEV);
        }

        let st_off = 0x400 + ch * 0x40;
        let rg_off = 0x31000 + ch * 0x2000;

        let mut tx = self.classic_tx.lock();
        let prod = tx.prod[ch] & 0xff;
        /* Backpressure against the 256-slot submit channel ring (`AHEAD_RECORDS = 128`)
         * so concurrent workers can never lap unconsumed firmware submit records.
         * Check `crashed` rather than `is_healthy()` because `register_classic_sched_ctx()`
         * invokes `submit_classic_work()` during `Firmware::boot()` before `healthy` flips true. */
        let mut waited = 0u32;
        loop {
            if self.crashed.load(Ordering::Acquire) != 0 {
                return Err(EIO);
            }
            // SAFETY: `st_off` lies inside `priv_cluster` (0x90000 bytes).
            let cons = unsafe {
                let rp = priv_cpu.add(st_off).cast::<u32>();
                shim::flush_inval_range(rp.cast::<u8>(), 64);
                u32::from_le(core::ptr::read_volatile(rp)) & 0xff
            };
            if (prod.wrapping_sub(cons) & 0xff) < 128 {
                break;
            }
            if waited >= 2000 {
                return Err(ETIMEDOUT);
            }
            waited += 1;
            fsleep(Delta::from_micros(250));
        }
        let rec_off = rg_off + ring_hdr + (prod as usize) * 0x18;

        // SAFETY: offsets are inside `priv_cluster` (0x90000 bytes).
        unsafe {
            let p = priv_cpu.add(rec_off);
            let slice = core::slice::from_raw_parts_mut(p, 0x18);
            slice.fill(0);
            put_u64(slice, 0x00, shim::timer_counter());
            put_u64(slice, 0x08, qinfo_va);
            put_u32(slice, 0x10, ch as u32);
            slice[0x14..0x16].copy_from_slice(&head.to_le_bytes());
            slice[0x16] = event_slot;
            slice[0x17] = u8::from(new_queue);
            shim::clean_range(p, 0x18);

            let next_prod = (prod + 1) & 0xff;
            tx.prod[ch] = next_prod;
            if ring_hdr != 0 {
                let wp = priv_cpu.add(rg_off).cast::<u32>();
                core::ptr::write_volatile(wp, next_prod.to_le());
                shim::clean_range(wp.cast::<u8>(), 64);
            } else {
                let wp = priv_cpu.add(st_off + 0x20).cast::<u32>();
                core::ptr::write_volatile(wp, next_prod.to_le());
                shim::clean_range(wp.cast::<u8>(), 64);
            }
            shim::dsb_sy();
        }
        drop(tx);

        let db_msg = CLASSIC_DOORBELL_PREFIX | (ch as u64);
        // SAFETY: `rtk` is live.
        to_result(unsafe {
            bindings::apple_rtkit_send_message(
                rtk,
                regs::EP_DOORBELL,
                db_msg,
                core::ptr::null_mut(),
                false,
            )
        })
    }

    /// Mark G17P compute active once before first compute kick.
    /// `zero_page` (MainConfig +0x2d0) must remain zeroed, matching `bundle.zero`.
    pub(crate) fn activate_sksm_compute(&self) {
        if self.spec.is_m5_family() {
            return;
        }
        let _ = self.sksm_compute_active.swap(true, Ordering::AcqRel);
    }

    /// Install a G17P compute `PagePoolDescriptor` at `slot` (0x20-byte stride).
    pub(crate) fn sksm_install_page_pool_g17p(&self, slot: u32, page_list_gva: u64, blocks: usize) {
        let pp_cpu = self.sksm_pp_cpu.load(Ordering::Acquire) as usize as *mut u8;
        let off = (slot as usize) * 0x20;
        if pp_cpu.is_null() || off + 0x20 > PAGE_SIZE {
            return;
        }
        let pages = (blocks as u64) * 0x100;
        // SAFETY: `off + 0x20 <= PAGE_SIZE` inside `page_pool_desc`.
        unsafe {
            let p = core::slice::from_raw_parts_mut(pp_cpu.add(off), 0x20);
            put_u64(p, 0x00, (0x4_0000u64 << 41) | (page_list_gva >> 7));
            put_u64(p, 0x08, pages << 33);
            put_u64(p, 0x10, pages);
            put_u64(p, 0x18, 0);
        }
        // SAFETY: aligned cache clean.
        unsafe { shim::clean_range(pp_cpu.add(off & !63), 64) };
        shim::dsb_sy();
    }

    /// Install an M5 compute or render `PagePoolDescriptor` at `slot` (0x40-byte stride).
    #[allow(clippy::too_many_arguments)]
    pub(crate) fn sksm_install_page_pool_m5(
        &self,
        slot: u32,
        dir_gva: u64,
        freelist_gva: u64,
        blocks: usize,
        dir_entries: u32,
        block_bytes: usize,
        freelist_bytes: usize,
        is_render: bool,
    ) {
        let pp_cpu = self.sksm_pp_cpu.load(Ordering::Acquire) as usize as *mut u8;
        let off = (slot as usize) * 0x40;
        if pp_cpu.is_null() || off + 0x40 > PAGE_SIZE {
            return;
        }
        let pages = (blocks as u64) * ((block_bytes as u64) >> 12);
        // SAFETY: `off + 0x40 <= PAGE_SIZE` inside `page_pool_desc`.
        unsafe {
            let p = core::slice::from_raw_parts_mut(pp_cpu.add(off), 0x40);
            put_u64(p, 0x00, dir_gva >> 7);
            put_u64(p, 0x08, pages << 32);
            put_u64(p, 0x10, pages | ((dir_entries as u64) << 32));
            put_u64(p, 0x18, 0);
            if is_render {
                put_u64(
                    p,
                    0x20,
                    (freelist_gva >> 6) | (((block_bytes as u64) >> 12) << 44),
                );
                put_u64(p, 0x28, blocks as u64);
                put_u64(p, 0x30, 0);
                put_u64(p, 0x38, blocks as u64);
            } else {
                put_u64(
                    p,
                    0x20,
                    (freelist_gva >> 6) | (((freelist_bytes as u64) >> 12) << 44),
                );
                put_u64(p, 0x28, 0);
                put_u64(p, 0x30, 0);
                put_u64(p, 0x38, 0);
            }
        }
        // SAFETY: aligned cache clean.
        unsafe { shim::clean_range(pp_cpu.add(off), 64) };
        shim::dsb_sy();
    }

    /// Publish QoS row and monotonically increasing submission counters before exposing work.
    pub(crate) fn sksm_qos_publish(
        &self,
        qid: u32,
        qos_slot: u32,
        dm: u32,
        scheduler_va: u64,
        qos_class: u8,
        qos_share: u32,
    ) {
        let qos_cpu = self.sksm_qos_cpu.load(Ordering::Acquire) as usize as *mut u8;
        if qos_cpu.is_null() || qid >= 128 || qos_slot >= 128 || dm >= 3 {
            return;
        }
        let mut tx = self.sksm_tx.lock();
        let q = qid as usize;
        let o = qos_slot as usize;
        let d = dm as usize;
        let t = shim::timer_counter();
        tx.queue_submitted[q] = tx.queue_submitted[q].wrapping_add(1);
        tx.owner_submitted[o] = tx.owner_submitted[o].wrapping_add(1);
        tx.dm_submitted[d] = tx.dm_submitted[d].wrapping_add(1);
        tx.intervals = tx.intervals.wrapping_add(1);

        // SAFETY: `qos_cpu` is a 16 KiB coherent DMA allocation; `Qos` is 0xe40 bytes.
        unsafe {
            let buf = core::slice::from_raw_parts_mut(qos_cpu, 0x1000);
            buf[q * 8] = qos_slot as u8;
            buf[q * 8 + 1] = qos_class;
            put_u64(buf, 0x800 + o * 8, scheduler_va);
            put_u32(buf, 0xc00 + o * 4, qos_share);
            shim::dsb_sy();
            put_u32(buf, 0x400 + q * 4, tx.queue_submitted[q]);
            put_u32(buf, 0x600 + o * 4, tx.owner_submitted[o]);
            put_u64(buf, 0xe08 + d * 8, t);
            put_u64(buf, 0xe20 + d * 8, tx.dm_submitted[d]);
            put_u64(buf, 0xe00, tx.intervals);
            /* Clean only the 6 modified 64-byte cache lines with a single trailing DSB SY */
            shim::clean_range_nodsb(qos_cpu.add((q * 8) & !63), 64);
            shim::clean_range_nodsb(qos_cpu.add((0x400 + q * 4) & !63), 64);
            shim::clean_range_nodsb(qos_cpu.add((0x600 + o * 4) & !63), 64);
            shim::clean_range_nodsb(qos_cpu.add((0x800 + o * 8) & !63), 64);
            shim::clean_range_nodsb(qos_cpu.add((0xc00 + o * 4) & !63), 64);
            shim::clean_range_nodsb(qos_cpu.add(0xe00), 64);
        }
        shim::dsb_sy();
    }

    /// Register a KSM queue slot via SGX host-port mailbox MMIO (only on Mailbox-registration builds).
    /// Refuses with EAGAIN if cores are power-gated (`SGX + 0xe01000 & 0xf == 0`) to never hang AXI.
    pub(crate) fn sksm_register_ksm_queue(
        &self,
        qid: u32,
        ring_low_va: u64,
        dm: u32,
        prio: u8,
    ) -> Result {
        if qid >= 128 || self.sgx_base.is_null() || self.sgx_size <= 0xe01004 {
            return Err(EINVAL);
        }
        // SAFETY: bounds checked above (`self.sgx_size > 0xe01004`).
        let core_pwr =
            unsafe { core::ptr::read_volatile(self.sgx_base.add(0xe01000).cast::<u32>()) };
        if (core_pwr & 0xf) == 0 {
            return Err(EAGAIN);
        }
        const KSM_MAILBOX_TAG: usize = 0x4090;
        const KSM_MAILBOX_DATA: usize = 0x4098;
        const KSM_MAILBOX_FLAGS: u64 = (1 << 42) | (1 << 53);
        const KSM_SLOT_DESCRIPTOR: u64 = 0x21008;
        const KSM_SLOT_TIMESTAMP: u64 = 0x21020;
        const KSM_SELECT: usize = 0x103a8;
        const KSM_RUN_SET: usize = 0x21068;
        const KSM_RUN_CLEAR: usize = 0x21078;
        const KSM_RUNNING: [usize; 2] = [0x21038, 0x21040];

        let term = (3u64 * (4 - u64::from(prio)) + 0x3fe).wrapping_shl(54);
        let desc = (((dm as u64) + 1) << 60) | (ring_low_va & 0x0000_07ff_ffff_ffe0) | term;
        let tag = |reg: u64| reg | KSM_MAILBOX_FLAGS | ((qid as u64) << 43);
        let bit = 1u64 << (qid & 63);
        let (low, high) = if qid < 64 { (bit, 0u64) } else { (0u64, bit) };
        let running = KSM_RUNNING[usize::from(qid >= 64)];

        let _tx = self.sksm_tx.lock();
        // SAFETY: bounds checked above (`self.sgx_size > 0x21088`).
        unsafe {
            let rd64 = |off: usize| core::ptr::read_volatile(self.sgx_base.add(off).cast::<u64>());
            let wr64 = |off: usize, val: u64| {
                core::ptr::write_volatile(self.sgx_base.add(off).cast::<u64>(), val);
            };
            if rd64(running) & bit != 0 {
                wr64(KSM_RUN_CLEAR + 8, high);
                wr64(KSM_RUN_CLEAR, low);
            }
            wr64(KSM_MAILBOX_TAG, tag(KSM_SLOT_DESCRIPTOR));
            wr64(KSM_MAILBOX_DATA, desc);
            wr64(KSM_MAILBOX_TAG, tag(KSM_SLOT_TIMESTAMP));
            let _ = rd64(KSM_MAILBOX_DATA);
            wr64(KSM_MAILBOX_TAG, tag(KSM_SLOT_DESCRIPTOR));
            let mut rb = rd64(KSM_MAILBOX_DATA);
            if rb != desc {
                wr64(KSM_SELECT, qid as u64);
                wr64(KSM_SLOT_DESCRIPTOR as usize, desc);
                rb = rd64(KSM_SLOT_DESCRIPTOR as usize);
            }
            if rb != desc {
                return Err(EIO);
            }
            if rd64(running) & bit == 0 {
                wr64(KSM_RUN_SET + 8, high);
                wr64(KSM_RUN_SET, low);
            }
            wr64(KSM_MAILBOX_TAG, tag(KSM_SLOT_TIMESTAMP));
            let _ = rd64(KSM_MAILBOX_DATA);
        }
        shim::dsb_sy();
        Ok(())
    }

    /// Issue an M5 host-port compute configuration and/or kick advance with core gating held.
    pub(crate) fn sksm_submit_m5_compute(
        &self,
        qid: u32,
        ring_low_va: u64,
        prio: u8,
        configure: bool,
        advance: bool,
    ) -> Result {
        if qid >= 128
            || self.sgx_base.is_null()
            || self.sgx_size <= (regs::SGX_G17_GATING_CTRL + 4) as u64
        {
            return Err(EINVAL);
        }
        let tag = 0x0020_0800_0002_1008u64 | ((qid as u64) << 44);
        let term = (3u64 * (4 - u64::from(prio)) + 0x3fe).wrapping_shl(54);
        let payload = (3u64 << 60) | (ring_low_va & 0x0000_07ff_ffff_ffe0) | term;
        let bit = 1u64 << (qid & 63);
        let (low, high) = if qid < 64 { (bit, 0u64) } else { (0u64, bit) };

        let _tx = self.sksm_tx.lock();
        if !self.raw_dev.is_null() && configure && advance {
            // SAFETY: `raw_dev` is valid for Firmware lifetime.
            let dev: &kernel::device::Device =
                unsafe { kernel::device::Device::from_raw(self.raw_dev) };
            let core_pwr = if self.sgx_size > 0xe01004 {
                // SAFETY: bounds checked above.
                unsafe { core::ptr::read_volatile(self.sgx_base.add(0xe01000).cast::<u32>()) }
            } else {
                0
            };
            dev_dbg!(
                dev,
                "m5 compute kick qid={} prio={} tag={:#x} payload={:#x} core_pwr={:#x}\n",
                qid,
                prio,
                tag,
                payload,
                core_pwr,
            );
        }
        // SAFETY: bounds checked above.
        unsafe {
            let gating_ptr = self.sgx_base.add(regs::SGX_G17_GATING_CTRL).cast::<u32>();
            let wr64 = |off: usize, val: u64| {
                core::ptr::write_volatile(self.sgx_base.add(off).cast::<u64>(), val);
            };
            let already_held = self.m5_gating_held.load(Ordering::Acquire);
            if !already_held {
                let g0 = core::ptr::read_volatile(gating_ptr);
                core::ptr::write_volatile(gating_ptr, g0 | 0x4);
                let _ = core::ptr::read_volatile(gating_ptr);
            }

            if configure {
                wr64(0x21080, high);
                wr64(0x21078, low);
                wr64(0x4090, tag);
                wr64(0x4098, payload);
                wr64(0x21070, high);
                wr64(0x21068, low);
            }
            if advance {
                wr64(0x4090, tag + 0x10);
                wr64(0x4098, 1);
                /* Hold G17_GATING_HOLD persistently across doorbell & active compute work */
                self.m5_gating_held.store(true, Ordering::Release);
            }
            shim::dsb_sy();

            if !advance && !already_held {
                let g1 = core::ptr::read_volatile(gating_ptr);
                core::ptr::write_volatile(gating_ptr, g1 & !0x4);
                let _ = core::ptr::read_volatile(gating_ptr);
            }
        }
        Ok(())
    }

    /// Append one 0x18-byte `SksmWorkSlot` into the `(prio, dm)` outer work ring.
    pub(crate) fn submit_sksm_work_slot(
        &self,
        prio: u8,
        dm: u32,
        queue_va: u64,
        qid: u32,
        items_end: u16,
        first: bool,
    ) -> Result {
        if prio >= 4 || dm >= 3 || qid >= 128 {
            return Err(EINVAL);
        }
        let ch = (prio as usize) * 3 + (dm as usize);
        let mut tx = self.sksm_tx.lock();
        let st = tx.work_states[ch];
        let ring = tx.work_rings[ch];
        if st.is_null() || ring.is_null() {
            return Err(ENODEV);
        }
        let prod = tx.work_prod[ch] & 0xff;
        /* Backpressure if the 256-slot outer work ring is nearly full under burst traffic. */
        for _ in 0..2000u32 {
            shim::flush_inval_range(st.cast::<u8>(), core::mem::size_of::<FwRingState>());
            // SAFETY: `st` is a valid device-lifetime `FwRingState`.
            let cons = unsafe { u32::from_le(core::ptr::read_volatile(&raw const (*st).consumer)) };
            if ((prod.wrapping_sub(cons)) & 0xff) < 240 || !self.is_healthy() {
                break;
            }
            core::hint::spin_loop();
        }
        // SAFETY: `prod < 256` inside 256-slot SKSM work ring.
        unsafe {
            let slot = ring.add(prod as usize);
            core::ptr::write_bytes(slot, 0, 1);
            core::ptr::write_volatile(&raw mut (*slot).queue_va, queue_va.to_le());
            core::ptr::write_volatile(&raw mut (*slot).data_master, dm.to_le());
            core::ptr::write_volatile(&raw mut (*slot).items_end, items_end.to_le());
            core::ptr::write_volatile(&raw mut (*slot).qid, qid as u8);
            core::ptr::write_volatile(&raw mut (*slot).first, u8::from(first));
            shim::clean_range(slot.cast::<u8>(), core::mem::size_of::<SksmWorkSlot>());
            let next = (prod + 1) & 0xff;
            tx.work_prod[ch] = next;
            core::ptr::write_volatile(&raw mut (*st).producer, next.to_le());
            shim::clean_range(st.cast::<u8>(), core::mem::size_of::<FwRingState>());
        }
        Ok(())
    }

    /// Diagnostic snapshot of M5 firmware/KSM/UAT/event state when a first kick stalls.
    #[allow(clippy::too_many_arguments)]
    pub(crate) fn log_m5_stall_diag(
        &self,
        qid: u32,
        asid: u32,
        fl_slot: u32,
        item_prod: u32,
        item_done: u32,
        stamp: u32,
        ke_ev: u64,
        fl_done: u32,
        cmd_base: u64,
        cmd_end: u64,
        cflags: u32,
    ) {
        if self.raw_dev.is_null() {
            return;
        }
        // SAFETY: `raw_dev` is valid for Firmware lifetime.
        let dev: &kernel::device::Device =
            unsafe { kernel::device::Device::from_raw(self.raw_dev) };
        let (ttb0, ttb1, ho_slot, ho_unk2) = self.uat.diag_slot_state(asid);
        let priv_cpu = self.priv_cpu_ptr.load(Ordering::Acquire) as usize as *mut u8;
        let (rec_st, rec_reason, prog) = if !priv_cpu.is_null() {
            // SAFETY: `priv_cluster` is 0x180000 bytes; status_b sits at +0x340.
            unsafe {
                shim::flush_inval_range(priv_cpu.add(0x340 + 0x4aa0), 0x80);
                (
                    u32::from_le(core::ptr::read_volatile(
                        priv_cpu.add(0x340 + 0x4ae0).cast::<u32>(),
                    )),
                    u32::from_le(core::ptr::read_volatile(
                        priv_cpu.add(0x340 + 0x4aac).cast::<u32>(),
                    )),
                    u32::from_le(core::ptr::read_volatile(
                        priv_cpu.add(0x340 + 0x4b00).cast::<u32>(),
                    )),
                )
            }
        } else {
            (0, 0, 0)
        };
        let ev_st = self.event_state_ptr.load(Ordering::Acquire) as usize as *mut u8;
        let (ev_cons, ev_prod) = if !ev_st.is_null() {
            // SAFETY: valid device-lifetime event state (`consumer @ +0x00, producer @ +0x20`).
            unsafe {
                shim::flush_inval_range(ev_st, core::mem::size_of::<FwRingState>());
                (
                    u32::from_le(core::ptr::read_volatile(ev_st.cast::<u32>())),
                    u32::from_le(core::ptr::read_volatile(ev_st.add(0x20).cast::<u32>())),
                )
            }
        } else {
            (0, 0)
        };
        let (pwr, ksm_run, ksm_hi, finfo, faddr) =
            if !self.sgx_base.is_null() && self.sgx_size > 0xe01004 {
                // SAFETY: bounds checked above.
                unsafe {
                    let p = core::ptr::read_volatile(self.sgx_base.add(0xe01000).cast::<u32>());
                    if (p & 0xf) != 0 {
                        let kr = core::ptr::read_volatile(self.sgx_base.add(0x21038).cast::<u64>());
                        let kh = core::ptr::read_volatile(self.sgx_base.add(0x21040).cast::<u64>());
                        let fi = core::ptr::read_volatile(self.sgx_base.add(0xd8c0).cast::<u64>());
                        let fa = core::ptr::read_volatile(self.sgx_base.add(0xd8c8).cast::<u64>());
                        (p, kr, kh, fi, fa)
                    } else {
                        (p, 0, 0, 0, 0)
                    }
                }
            } else {
                (0, 0, 0, 0, 0)
            };
        dev_info!(
            dev,
            "m5 stall diag qid={} asid={} fl={} item={}/{} stamp={:#x} rec={}/{} prog={:#x} ev={}/{} pwr={:#x} ksm_run={:#x}/{:#x} fi={:#x} fa={:#x} ttb=({:#x},{:#x}) ho=({:#x},{}) ke={:#x} fld={} cmd=({:#x}..{:#x},f={:#x})\n",
            qid, asid, fl_slot, item_done, item_prod, stamp, rec_st, rec_reason, prog, ev_cons, ev_prod, pwr, ksm_run, ksm_hi, finfo, faddr, ttb0, ttb1, ho_slot, ho_unk2, ke_ev, fl_done, cmd_base, cmd_end, cflags,
        );
    }

    /// Attach optional CLPC GPU demand context (owned by `AuroraPlatformData`).
    pub(crate) fn set_clpc_ctx(&self, ctx: *mut shim::ClpcCtx) {
        let prev = self.clpc_ctx.swap(ctx as usize as u64, Ordering::AcqRel) as usize
            as *mut shim::ClpcCtx;
        if !prev.is_null() {
            shim::clpc_set_effort(prev, core::ptr::null_mut());
        }
        if !ctx.is_null() && !self.spec.is_classic() {
            let pol = self.sksm_policy_cpu.load(Ordering::Acquire) as usize as *mut u8;
            if !pol.is_null() {
                /* SKSM RegionC live effort + override words: +0xe4/+0xe8 on HAL200, +0xe8/+0xec on HAL300 (M5). */
                let effort_off: usize = if self.spec.is_m5_family() { 0xe8 } else { 0xe4 };
                // SAFETY: SKSM `RegionC` is >= 0xe60 bytes (`0x1ca0` on M5).
                let effort_ptr = unsafe { pol.add(effort_off) };
                shim::clpc_set_effort(ctx, effort_ptr);
            }
        }
    }

    /// Lockless hot-path CLPC GPU demand poke (lifts DCS memory & fabric floor).
    #[inline]
    pub(crate) fn poke_clpc(&self) {
        let p = self.clpc_ctx.load(Ordering::Acquire) as usize as *mut shim::ClpcCtx;
        shim::clpc_poke(p);
    }

    /// Locklessly account `submissions` (1 compute, 2 render) into M5 firmware's
    /// submission-history ring (`priv_cluster + 0x00ea80 + 0x73c..0x850`) for DVFS ramp.
    pub(crate) fn note_m5_submission_history(&self, submissions: u8) {
        let base = self.m5_status_cfg_cpu.load(Ordering::Acquire) as usize as *mut u8;
        if base.is_null() || submissions == 0 {
            return;
        }
        const OFF_HIST: usize = 0x73c;
        const OFF_GEN: usize = 0x74c;
        const OFF_SLOTS: usize = 0x750;
        for _ in 0..8 {
            // SAFETY: `base` points into live `priv_cluster` (`status_config`, >= 0x850 B).
            unsafe {
                shim::flush_inval_range(base.add(OFF_HIST & !63), 128);
                let g0 = u32::from_le(core::ptr::read_volatile(base.add(OFF_GEN).cast::<u32>()));
                if (g0 & 1) != 0 {
                    core::hint::spin_loop();
                    continue;
                }
                let w0 =
                    u32::from_le(core::ptr::read_volatile(base.add(OFF_HIST).cast::<u32>())) as u64;
                let w1 = u32::from_le(core::ptr::read_volatile(
                    base.add(OFF_HIST + 4).cast::<u32>(),
                )) as u64;
                let w2 = u32::from_le(core::ptr::read_volatile(
                    base.add(OFF_HIST + 8).cast::<u32>(),
                )) as u64;
                let w3 = u32::from_le(core::ptr::read_volatile(
                    base.add(OFF_HIST + 12).cast::<u32>(),
                )) as u64;
                core::sync::atomic::fence(Ordering::Acquire);
                let g1 = u32::from_le(core::ptr::read_volatile(base.add(OFF_GEN).cast::<u32>()));
                if g0 != g1 {
                    core::hint::spin_loop();
                    continue;
                }
                let period = w0 | (w1 << 32);
                let count = w2 | (w3 << 32);
                if period == 0 || count == 0 || count > 256 {
                    return;
                }
                let ticks = shim::timer_counter();
                let idx = ((ticks % period) / 25_000) as usize;
                if idx >= count as usize {
                    return;
                }
                let slot_ptr = base.add(OFF_SLOTS + idx);
                let nv = core::ptr::read_volatile(slot_ptr).wrapping_add(submissions);
                core::ptr::write_volatile(slot_ptr, nv);
                shim::clean_range(base.add((OFF_SLOTS + idx) & !63), 64);
                shim::dsb_sy();
                return;
            }
        }
    }

    /// Ring primary RTKit mailbox doorbell EP 0x21 for SKSM `(dm, prio)`.
    pub(crate) fn ring_sksm_mailbox_doorbell(&self, dm: u32, prio: u8) -> Result {
        let rtk = self.rtk_pri.load(Ordering::Acquire) as *mut bindings::apple_rtkit;
        if rtk.is_null() {
            return Err(ENODEV);
        }
        let msg = (0x83u64 << 48) | (dm as u64) | ((u64::from(prio)) << 2);
        // SAFETY: `rtk` is live.
        to_result(unsafe {
            bindings::apple_rtkit_send_message(
                rtk,
                regs::EP_DOORBELL,
                msg,
                core::ptr::null_mut(),
                false,
            )
        })
    }

    /// Return probed SGX render descriptor constants `(unk_2104, unk_210c)`.
    #[inline]
    pub(crate) fn sgx_render_hw_ids(&self) -> (u32, u32) {
        (
            self.sgx_2104.load(Ordering::Relaxed),
            self.sgx_210c.load(Ordering::Relaxed),
        )
    }

    /// Install or reload a parameter-buffer descriptor in `pb_desc[pb_slot * 0x10]`.
    pub(crate) fn sksm_install_pb_desc(&self, pb_slot: u32, page_list_client: u64, pages: u32) {
        let pb_cpu = self.sksm_pb_cpu.load(Ordering::Acquire) as usize as *mut u8;
        let off = (pb_slot as usize) * 0x10;
        if pb_cpu.is_null() || off + 0x10 > PAGE_SIZE {
            return;
        }
        const COUNT: u32 = 0x003f_ffff;
        let bias = if (page_list_client & (1u64 << 42)) == 0 {
            0x70_0000_0000u64
        } else {
            0
        };
        let seg = (page_list_client.wrapping_add(bias) & 0x70_0000_0000)
            | ((page_list_client >> 3) & 0x80_0000_0000);
        // SAFETY: `off + 0x10 <= PAGE_SIZE` inside `pb_desc`.
        unsafe {
            shim::flush_inval_range(pb_cpu.add(off & !63), 64);
            let p = pb_cpu.add(off).cast::<u32>();
            let prev = [
                u32::from_le(core::ptr::read_volatile(p)),
                u32::from_le(core::ptr::read_volatile(p.add(1))),
                u32::from_le(core::ptr::read_volatile(p.add(2))),
                u32::from_le(core::ptr::read_volatile(p.add(3))),
            ];
            let next = [
                (((page_list_client >> 4) as u32) & !7) | (prev[0] & 6),
                (((seg >> 8) as u32) & 0xf000_0000) | (prev[1] & 0x0fc0_0000) | (pages & COUNT),
                prev[2] & !COUNT,
                prev[3] & !(COUNT | 0x8000_0000),
            ];
            for (i, w) in next.iter().enumerate() {
                core::ptr::write_volatile(p.add(i), w.to_le());
            }
            shim::clean_range(pb_cpu.add(off & !63), 64);
        }
        shim::dsb_sy();
    }

    /// Increment the live unaligned `RegionC::POWER_ASSERT_TALLY` (`+0x0e51` G17P / `+0x1c99` M5)
    /// under `self.sksm_tx`. Must be called for every SKSM DevCtl record except `FreeListRelease`
    /// (`0x2e`) and `M5SchedulerStateRelease` (`0x13`) so firmware's drained-record counter stays
    /// in lockstep with host power assertions.
    ///
    /// # Safety
    /// Caller holds `self.sksm_tx`.
    unsafe fn inc_sksm_power_assert_tally(&self) {
        let pol_cpu = self.sksm_policy_cpu.load(Ordering::Acquire) as usize as *mut u8;
        if pol_cpu.is_null() {
            return;
        }
        let tally_off: usize = if self.spec.is_m5_family() {
            0x1c99
        } else {
            0x0e51
        };
        // SAFETY: `pol_cpu` covers 0x4000 bytes (`tally_off + 4 <= 0x4000`); serialized by `sksm_tx`.
        unsafe {
            shim::flush_inval_range(pol_cpu.add(tally_off & !63), 128);
            let p = pol_cpu.add(tally_off);
            let mut raw = [0u8; 4];
            core::ptr::copy_nonoverlapping(p, raw.as_mut_ptr(), 4);
            let nv = u32::from_le_bytes(raw).wrapping_add(1).to_le_bytes();
            core::ptr::copy_nonoverlapping(nv.as_ptr(), p, 4);
            shim::clean_range(pol_cpu.add(tally_off & !63), 128);
        }
    }

    /// Hold (`hold=true`) or release (`hold=false`) G17P core power via Primary DevCtl
    /// `IdlePowerOff(0/1)` + `RegionC::POWER_ASSERT_TALLY` (`+0x0e51` G17P / `+0x1c99` M5).
    pub(crate) fn sksm_devctl_power_hold(&self, hold: bool) -> Result {
        let rtk = self.rtk_pri.load(Ordering::Acquire) as *mut bindings::apple_rtkit;
        if rtk.is_null() {
            return Err(ENODEV);
        }
        let (ctrl_st, ring) = {
            let store = self.init_store.lock();
            let owned = store.as_ref().ok_or(ENODEV)?;
            (owned.data.pri_ctrl_state, owned.data.pri_devctl_ring)
        };
        if ctrl_st.is_null() || ring.is_null() {
            return Err(ENODEV);
        }
        let next = {
            let mut tx = self.sksm_tx.lock();
            let prod = tx.devctl_prod & 0xff;
            // SAFETY: `ring` has 256 `FwDevctlRec` slots.
            unsafe {
                let rec = ring.add(prod as usize);
                core::ptr::write_bytes(rec, 0, 1);
                core::ptr::write_volatile(
                    &raw mut (*rec).opcode,
                    abi::DEVCTL_IDLE_POWER_OFF.to_le(),
                );
                core::ptr::write_volatile(&raw mut (*rec).arg0, u32::from(!hold).to_le());
                shim::clean_range(rec.cast::<u8>(), core::mem::size_of::<FwDevctlRec>());

                /* Both `IdlePowerOff(0)` AND `IdlePowerOff(1)` count toward `POWER_ASSERT_TALLY`. */
                self.inc_sksm_power_assert_tally();
                shim::dsb_sy();

                let n = (prod + 1) & 0xff;
                tx.devctl_prod = n;
                core::ptr::write_volatile(&raw mut (*ctrl_st).producer, n.to_le());
                shim::clean_range(ctrl_st.cast::<u8>(), core::mem::size_of::<FwRingState>());
                shim::dsb_sy();
                n
            }
        };

        // SAFETY: `rtk` is live.
        to_result(unsafe {
            bindings::apple_rtkit_send_message(
                rtk,
                regs::EP_DOORBELL,
                CLASSIC_DEVCTL_DB,
                core::ptr::null_mut(),
                false,
            )
        })?;

        if hold {
            for _ in 0..200 {
                if self.crashed.load(Ordering::Acquire) != 0 {
                    return Err(EIO);
                }
                shim::flush_inval_range(ctrl_st.cast::<u8>(), core::mem::size_of::<FwRingState>());
                // SAFETY: `ctrl_st` is a valid device-lifetime `FwRingState`.
                let (cons, comp) = unsafe {
                    (
                        u32::from_le(core::ptr::read_volatile(&raw const (*ctrl_st).consumer)),
                        u32::from_le(core::ptr::read_volatile(&raw const (*ctrl_st).completion)),
                    )
                };
                let pwr = if !self.sgx_base.is_null() && self.sgx_size > 0xe01004 {
                    // SAFETY: bounds checked above.
                    unsafe { core::ptr::read_volatile(self.sgx_base.add(0xe01000).cast::<u32>()) }
                } else {
                    0
                };
                if (cons.wrapping_sub(next) & 0xff) < 128
                    && (comp.wrapping_sub(next) & 0xff) < 128
                    && (pwr & 0xf) != 0
                {
                    return Ok(());
                }
                fsleep(Delta::from_micros(500));
            }
            return Err(EAGAIN);
        }
        Ok(())
    }

    /// Write-only G17P `PoweredRenderPairs` KSM host-port registration (FS first, then TA).
    /// Acquires core power hold and leaves it held on success; caller MUST call
    /// `sksm_release_render_power_hold()` after publishing the outer work slots and
    /// immediately before ringing the doorbell.
    pub(crate) fn sksm_register_render_pair_g17p(
        &self,
        fs_qid: u32,
        fs_kick_gva: u64,
        ta_qid: u32,
        ta_kick_gva: u64,
        prio: u8,
    ) -> Result {
        if fs_qid >= 128 || ta_qid >= 128 || fs_qid == ta_qid || prio >= 4 {
            return Err(EINVAL);
        }
        if self.sgx_base.is_null() || self.sgx_size <= 0xe01004 {
            return Err(ENODEV);
        }
        self.sksm_devctl_power_hold(true)?;
        let res = (|| -> Result {
            // SAFETY: bounds checked above.
            let pwr =
                unsafe { core::ptr::read_volatile(self.sgx_base.add(0xe01000).cast::<u32>()) };
            if (pwr & 0xf) == 0 {
                return Err(EAGAIN);
            }
            const CONFIG_TAG: u64 = 0x0000_0400_0002_1008;
            let term = (3u64 * (4 - u64::from(prio)) + 0x3fe).wrapping_shl(54);
            let _tx = self.sksm_tx.lock();
            for (qid, va, dm) in [(fs_qid, fs_kick_gva, 1u64), (ta_qid, ta_kick_gva, 0u64)] {
                let tag = CONFIG_TAG | ((qid as u64) << 43);
                let payload = ((dm + 1) << 60) | (va & 0x0000_07ff_ffff_ffe0) | term;
                let (low, high) = if qid < 64 {
                    (1u64 << qid, 0u64)
                } else {
                    (0u64, 1u64 << (qid - 64))
                };
                // SAFETY: bounds checked above (`sgx_size > 0xe01004`).
                unsafe {
                    core::ptr::write_volatile(self.sgx_base.add(0x4090).cast::<u64>(), tag);
                    core::ptr::write_volatile(self.sgx_base.add(0x4098).cast::<u64>(), payload);
                    core::ptr::write_volatile(self.sgx_base.add(0x21070).cast::<u64>(), high);
                    core::ptr::write_volatile(self.sgx_base.add(0x21068).cast::<u64>(), low);
                }
            }
            shim::dsb_sy();
            Ok(())
        })();
        if res.is_err() {
            let _ = self.sksm_devctl_power_hold(false);
        }
        res
    }

    /// Release the G17P core power hold acquired by `sksm_register_render_pair_g17p`.
    pub(crate) fn sksm_release_render_power_hold(&self) {
        let _ = self.sksm_devctl_power_hold(false);
    }

    /// Issue an M5 host-port render-pair configuration and/or advance (FS first, then TA)
    /// under persistent `G17_GATING_HOLD`.
    #[allow(clippy::too_many_arguments)]
    pub(crate) fn sksm_submit_m5_render_pair(
        &self,
        fs_qid: u32,
        fs_kick_gva: u64,
        ta_qid: u32,
        ta_kick_gva: u64,
        prio: u8,
        configure: bool,
        invalidate: bool,
    ) -> Result {
        if fs_qid >= 128 || ta_qid >= 128 || fs_qid == ta_qid || prio >= 4 {
            return Err(EINVAL);
        }
        if self.sgx_base.is_null() || self.sgx_size <= (regs::SGX_G17_GATING_CTRL + 4) as u64 {
            return Err(ENODEV);
        }
        let term = (3u64 * (4 - u64::from(prio)) + 0x3fe).wrapping_shl(54);
        let _tx = self.sksm_tx.lock();
        // SAFETY: bounds checked above.
        unsafe {
            let gating_ptr = self.sgx_base.add(regs::SGX_G17_GATING_CTRL).cast::<u32>();
            if !self.m5_gating_held.load(Ordering::Acquire) {
                let g0 = core::ptr::read_volatile(gating_ptr);
                core::ptr::write_volatile(gating_ptr, g0 | 0x4);
                let _ = core::ptr::read_volatile(gating_ptr);
                self.m5_gating_held.store(true, Ordering::Release);
            }
            let wr64 = |off: usize, val: u64| {
                core::ptr::write_volatile(self.sgx_base.add(off).cast::<u64>(), val);
            };
            if configure {
                for (qid, va, dm) in [(fs_qid, fs_kick_gva, 1u64), (ta_qid, ta_kick_gva, 0u64)] {
                    let tag = 0x0020_0800_0002_1008u64 | ((qid as u64) << 44);
                    let payload = ((dm + 1) << 60) | (va & 0x0000_07ff_ffff_ffe0) | term;
                    let (low, high) = if qid < 64 {
                        (1u64 << qid, 0u64)
                    } else {
                        (0u64, 1u64 << (qid - 64))
                    };
                    if invalidate {
                        wr64(0x21080, high);
                        wr64(0x21078, low);
                    }
                    wr64(0x4090, tag);
                    wr64(0x4098, payload);
                    wr64(0x21070, high);
                    wr64(0x21068, low);
                }
            }
            for qid in [fs_qid, ta_qid] {
                let tag = 0x0020_0800_0002_1008u64 | ((qid as u64) << 44);
                wr64(0x4090, tag + 0x10);
                wr64(0x4098, 1);
            }
            shim::dsb_sy();
        }
        Ok(())
    }

    /// Fast host-only M5 render pair advance: writes KSM advance (FS then TA)
    /// under `G17_GATING_HOLD`, confirms SGX power via ordered MMIO readback and
    /// verifies both TA and FS stamps still lag `prev_target`.
    /// Returns `Ok(true)` if hardware absorbed the kick directly (skip outer work
    /// ring + mailbox doorbell), or `Ok(false)` if the caller must fall back to
    /// outer work ring + doorbell (the KSM advance itself was already written).
    pub(crate) fn sksm_try_advance_m5_render_pair(
        &self,
        fs_qid: u32,
        ta_qid: u32,
        fs_stamp_cpu: *mut u8,
        ta_stamp_cpu: *mut u8,
        prev_target: u32,
    ) -> Result<bool> {
        if fs_qid >= 128 || ta_qid >= 128 || fs_qid == ta_qid {
            return Err(EINVAL);
        }
        if self.sgx_base.is_null() || self.sgx_size <= 0xe01004 {
            return Err(ENODEV);
        }
        let _tx = self.sksm_tx.lock();
        // SAFETY: bounds checked above (`sgx_size > 0xe01004`); stamp pointers are coherent DMA cells.
        unsafe {
            let gating_ptr = self.sgx_base.add(regs::SGX_G17_GATING_CTRL).cast::<u32>();
            if !self.m5_gating_held.load(Ordering::Acquire) {
                let g0 = core::ptr::read_volatile(gating_ptr);
                core::ptr::write_volatile(gating_ptr, g0 | 0x4);
                let _ = core::ptr::read_volatile(gating_ptr);
                self.m5_gating_held.store(true, Ordering::Release);
            }
            let wr64 = |off: usize, val: u64| {
                core::ptr::write_volatile(self.sgx_base.add(off).cast::<u64>(), val);
            };
            for qid in [fs_qid, ta_qid] {
                let tag = 0x0020_0800_0002_1008u64 | ((qid as u64) << 44);
                wr64(0x4090, tag + 0x10);
                wr64(0x4098, 1);
            }
            shim::dsb_sy();
            let core_pwr = core::ptr::read_volatile(self.sgx_base.add(0xe01000).cast::<u32>());
            shim::dsb_sy();
            if (core_pwr & 0xf) == 0 {
                return Ok(false);
            }
            shim::flush_inval_range(fs_stamp_cpu, 64);
            shim::flush_inval_range(ta_stamp_cpu, 64);
            let fs_st = u32::from_le(core::ptr::read_volatile(fs_stamp_cpu.cast::<u32>()));
            let ta_st = u32::from_le(core::ptr::read_volatile(ta_stamp_cpu.cast::<u32>()));
            Ok(fs_st.wrapping_sub(prev_target) >= 0x8000_0000
                && ta_st.wrapping_sub(prev_target) >= 0x8000_0000)
        }
    }

    /// Atomically publish a G17P render outer pair (FS on `dm=1`, TA on `dm=0`):
    /// write both `SksmWorkSlot` bodies before advancing FS producer then TA producer.
    #[allow(clippy::too_many_arguments)]
    pub(crate) fn submit_sksm_work_pair_g17p(
        &self,
        prio: u8,
        fs_qva: u64,
        fs_qid: u32,
        fs_end: u16,
        fs_first: bool,
        ta_qva: u64,
        ta_qid: u32,
        ta_end: u16,
        ta_first: bool,
    ) -> Result {
        if prio >= 4 || fs_qid >= 128 || ta_qid >= 128 {
            return Err(EINVAL);
        }
        let ch_ta = (prio as usize) * 3;
        let ch_fs = ch_ta + 1;
        let mut tx = self.sksm_tx.lock();
        let st_fs = tx.work_states[ch_fs];
        let ring_fs = tx.work_rings[ch_fs];
        let st_ta = tx.work_states[ch_ta];
        let ring_ta = tx.work_rings[ch_ta];
        if st_fs.is_null() || ring_fs.is_null() || st_ta.is_null() || ring_ta.is_null() {
            return Err(ENODEV);
        }
        let p_fs = tx.work_prod[ch_fs] & 0xff;
        let n_fs = (p_fs + 1) & 0xff;
        let p_ta = tx.work_prod[ch_ta] & 0xff;
        let n_ta = (p_ta + 1) & 0xff;
        // SAFETY: `p_fs, p_ta < 256` inside 256-slot SKSM work rings.
        unsafe {
            let s_fs = ring_fs.add(p_fs as usize);
            core::ptr::write_bytes(s_fs, 0, 1);
            core::ptr::write_volatile(&raw mut (*s_fs).queue_va, fs_qva.to_le());
            core::ptr::write_volatile(&raw mut (*s_fs).data_master, 1u32.to_le());
            core::ptr::write_volatile(&raw mut (*s_fs).items_end, fs_end.to_le());
            core::ptr::write_volatile(&raw mut (*s_fs).qid, fs_qid as u8);
            core::ptr::write_volatile(&raw mut (*s_fs).first, u8::from(fs_first));
            shim::clean_range(s_fs.cast::<u8>(), core::mem::size_of::<SksmWorkSlot>());

            let s_ta = ring_ta.add(p_ta as usize);
            core::ptr::write_bytes(s_ta, 0, 1);
            core::ptr::write_volatile(&raw mut (*s_ta).queue_va, ta_qva.to_le());
            core::ptr::write_volatile(&raw mut (*s_ta).data_master, 0u32.to_le());
            core::ptr::write_volatile(&raw mut (*s_ta).items_end, ta_end.to_le());
            core::ptr::write_volatile(&raw mut (*s_ta).qid, ta_qid as u8);
            core::ptr::write_volatile(&raw mut (*s_ta).first, u8::from(ta_first));
            shim::clean_range(s_ta.cast::<u8>(), core::mem::size_of::<SksmWorkSlot>());

            shim::dsb_sy();
            tx.work_prod[ch_fs] = n_fs;
            core::ptr::write_volatile(&raw mut (*st_fs).producer, n_fs.to_le());
            shim::clean_range(st_fs.cast::<u8>(), core::mem::size_of::<FwRingState>());
            shim::dsb_sy();
            tx.work_prod[ch_ta] = n_ta;
            core::ptr::write_volatile(&raw mut (*st_ta).producer, n_ta.to_le());
            shim::clean_range(st_ta.cast::<u8>(), core::mem::size_of::<FwRingState>());
            shim::dsb_sy();
        }
        Ok(())
    }

    /// Atomically append an M5 render pair (FS first, then TA) onto the shared Compute outer ring
    /// (`dm = 2`) and advance producer by `+2` in a single store.
    #[allow(clippy::too_many_arguments)]
    pub(crate) fn submit_sksm_work_pair_m5(
        &self,
        prio: u8,
        fs_qva: u64,
        fs_qid: u32,
        fs_end: u16,
        fs_first: bool,
        ta_qva: u64,
        ta_qid: u32,
        ta_end: u16,
        ta_first: bool,
    ) -> Result {
        if prio >= 4 || fs_qid >= 128 || ta_qid >= 128 {
            return Err(EINVAL);
        }
        let ch = (prio as usize) * 3 + 2; /* shared Compute outer ring */
        let mut tx = self.sksm_tx.lock();
        let st = tx.work_states[ch];
        let ring = tx.work_rings[ch];
        if st.is_null() || ring.is_null() {
            return Err(ENODEV);
        }
        let p0 = tx.work_prod[ch] & 0xff;
        let p1 = (p0 + 1) & 0xff;
        let next = (p0 + 2) & 0xff;
        // SAFETY: `p0, p1 < 256` inside 256-slot SKSM work ring.
        unsafe {
            for (idx, qva, qid, end, first) in [
                (p0, fs_qva, fs_qid, fs_end, fs_first),
                (p1, ta_qva, ta_qid, ta_end, ta_first),
            ] {
                let slot = ring.add(idx as usize);
                core::ptr::write_bytes(slot, 0, 1);
                core::ptr::write_volatile(&raw mut (*slot).queue_va, qva.to_le());
                core::ptr::write_volatile(&raw mut (*slot).data_master, 2u32.to_le());
                core::ptr::write_volatile(&raw mut (*slot).items_end, end.to_le());
                core::ptr::write_volatile(&raw mut (*slot).qid, qid as u8);
                core::ptr::write_volatile(&raw mut (*slot).first, u8::from(first));
                shim::clean_range(slot.cast::<u8>(), core::mem::size_of::<SksmWorkSlot>());
            }
            tx.work_prod[ch] = next;
            core::ptr::write_volatile(&raw mut (*st).producer, next.to_le());
            shim::clean_range(st.cast::<u8>(), core::mem::size_of::<FwRingState>());
            shim::dsb_sy();
        }
        Ok(())
    }

    /// Map a physically contiguous DMA range into context-0 lower TTB0 VA space.
    pub(crate) fn map_lower_contig(&self, lower_gva: u64, dma: u64, size: u64) -> Result {
        self.uat
            .map_lower_fw_range(lower_gva, dma, size, PTE_GPU_SHARED_RW)?;
        self.uat.sync_and_mirror();
        Ok(())
    }

    /// Map non-contiguous pages into context-0 lower TTB0 VA space.
    pub(crate) fn map_lower_pages(&self, lower_gva: u64, pages: &[u64]) -> Result {
        for (i, &pa) in pages.iter().enumerate() {
            self.uat.map_lower_fw_range(
                lower_gva + (i as u64) * (PAGE_SIZE as u64),
                pa,
                PAGE_SIZE as u64,
                PTE_GPU_SHARED_RW,
            )?;
        }
        self.uat.sync_and_mirror();
        Ok(())
    }

    /// Invalidate firmware ASIDs 0..4 after publishing new SKSM compute objects.
    pub(crate) fn tlbi_fw_asids(&self) {
        self.uat.sync_and_mirror();
        for asid in 0..4u32 {
            self.uat.tlbi_asid(asid);
        }
    }

    /// Submit one SKSM work slot & ring direct HostPort / KSMFE doorbell.
    pub(crate) fn submit_sksm_work(&self, qid: u32, desc_va: u64, is_compute: bool) -> Result {
        let dm = if is_compute { 2 } else { 0 };
        self.submit_sksm_work_slot(2, dm, desc_va, qid, 1, false)?;
        self.ring_sksm_doorbell(qid);
        Ok(())
    }

    #[inline]
    fn ring_sksm_doorbell(&self, qid: u32) {
        if self.sgx_base.is_null() {
            return;
        }
        match self.spec.doorbell_kind {
            DoorbellKind::HostPort => {
                if self.sgx_size >= (regs::SGX_HOSTPORT_DATA + 8) as u64 {
                    let val = self.spec.hostport_tag_base
                        | ((qid as u64) << self.spec.hostport_qid_shift);
                    // SAFETY: bounds checked above.
                    unsafe {
                        core::ptr::write_volatile(
                            self.sgx_base.add(regs::SGX_HOSTPORT_BASE).cast::<u64>(),
                            val,
                        );
                        core::ptr::write_volatile(
                            self.sgx_base.add(regs::SGX_HOSTPORT_DATA).cast::<u64>(),
                            1,
                        );
                    }
                }
            }
            DoorbellKind::KsmfeDirect => {
                let off = self.spec.ksmfe_kick_base + (qid as usize) * 8;
                if self.sgx_size >= (off + 8) as u64 {
                    // SAFETY: bounds checked above.
                    unsafe {
                        core::ptr::write_volatile(self.sgx_base.add(off).cast::<u64>(), 1);
                    }
                }
            }
            DoorbellKind::Mailbox => {}
        }
    }

    pub(crate) fn alloc_fw_obj(&self, size: usize, gpu_accessible: bool) -> Result<FwObj> {
        let pte = if gpu_accessible {
            PTE_GPU_FW_SHARED_RW
        } else {
            PTE_FW_SHARED_RW
        };
        self.pool.alloc(size, pte)
    }

    pub(crate) fn alloc_fw_obj_wc(&self, size: usize, gpu_accessible: bool) -> Result<FwObj> {
        let pte = if gpu_accessible {
            PTE_GPU_FW_SHARED_RW
        } else {
            PTE_FW_SHARED_RW
        };
        self.pool.alloc_raw_wc(size, pte, true)
    }

    pub(crate) fn alloc_fw_obj_nosync(&self, size: usize, gpu_accessible: bool) -> Result<FwObj> {
        let pte = if gpu_accessible {
            PTE_GPU_FW_SHARED_RW
        } else {
            PTE_FW_SHARED_RW
        };
        self.pool.alloc_nosync(size, pte)
    }

    /// Allocate a WriteCombined firmware object mapped in TTB1 AND at `lower_gva` in context-0 TTB0
    /// (used for M5 compute descriptors to prevent dirty-line writebacks over firmware's `+0xfac` accounting).
    pub(crate) fn alloc_fw_obj_with_lower_wc(&self, size: usize, lower_gva: u64) -> Result<FwObj> {
        let mut obj = self.pool.alloc_raw_wc(size, PTE_GPU_FW_SHARED_RW, false)?;
        self.uat
            .map_lower_fw_pages(lower_gva, &obj.pages, PTE_GPU_FW_SHARED_RW)?;
        obj.lower_va = lower_gva;
        self.uat.sync_and_mirror();
        Ok(obj)
    }

    /// Allocate a firmware object mapped in TTB1 AND at `lower_gva` in context-0 TTB0
    /// so the GPU command processor can fetch register lists directly.
    pub(crate) fn alloc_fw_obj_with_lower(&self, size: usize, lower_gva: u64) -> Result<FwObj> {
        let mut obj = self.pool.alloc_nosync(size, PTE_GPU_FW_SHARED_RW)?;
        self.uat
            .map_lower_fw_pages(lower_gva, &obj.pages, PTE_GPU_FW_SHARED_RW)?;
        obj.lower_va = lower_gva;
        self.uat.sync_and_mirror();
        Ok(obj)
    }

    pub(crate) fn alloc_fw_obj_with_lower_nosync(
        &self,
        size: usize,
        lower_gva: u64,
    ) -> Result<FwObj> {
        let mut obj = self.pool.alloc_nosync(size, PTE_GPU_FW_SHARED_RW)?;
        self.uat
            .map_lower_fw_pages(lower_gva, &obj.pages, PTE_GPU_FW_SHARED_RW)?;
        obj.lower_va = lower_gva;
        Ok(obj)
    }

    /// Drain queued SKSM `EVENT_TAG_TVB_GROW` requests and reply `grew = 0` on
    /// Primary DevCtl so firmware cleanly performs a partial render instead of
    /// stalling TA forever waiting for host growth.
    fn run_sksm_tvb_grow(&self) {
        if !self.is_healthy() {
            return;
        }
        let rtk = self.rtk_pri.load(Ordering::Acquire) as *mut bindings::apple_rtkit;
        if rtk.is_null() {
            return;
        }
        let (ctrl_st, ring) = {
            let store = self.init_store.lock();
            match store.as_ref() {
                Some(owned) => (owned.data.pri_ctrl_state, owned.data.pri_devctl_ring),
                None => return,
            }
        };
        if ctrl_st.is_null() || ring.is_null() {
            return;
        }

        loop {
            if !self.is_healthy() {
                break;
            }
            let req = {
                let mut q = self.sksm_tvb_queue.lock();
                if q.head == q.tail {
                    break;
                }
                let idx = q.tail;
                q.tail = (q.tail + 1) & 31;
                q.ring[idx]
            };

            {
                let mut tx = self.sksm_tx.lock();
                let prod = tx.devctl_prod & 0xff;
                // SAFETY: `ring` has 256 0x40-byte `FwDevctlRec` slots.
                unsafe {
                    let rec = ring.add(prod as usize).cast::<u8>();
                    let slice =
                        core::slice::from_raw_parts_mut(rec, core::mem::size_of::<FwDevctlRec>());
                    slice.fill(0);
                    put_u32(slice, 0x00, abi::DEVCTL_TVB_GROW_REPLY);
                    put_u32(slice, 0x04, 0); /* grew = 0 -> clean partial render */
                    put_u32(slice, 0x08, req.buffer_slot);
                    put_u32(slice, 0x0c, req.vm_slot as u32);
                    put_u32(slice, 0x10, req.counter);
                    put_u32(slice, 0x14, req.subpipe);
                    put_u64(slice, 0x18, req.halt_count);
                    shim::clean_range(rec, core::mem::size_of::<FwDevctlRec>());

                    /* `TvbGrowReply` (0x08) counts toward `POWER_ASSERT_TALLY`. */
                    self.inc_sksm_power_assert_tally();
                    shim::dsb_sy();

                    let next = (prod + 1) & 0xff;
                    tx.devctl_prod = next;
                    core::ptr::write_volatile(&raw mut (*ctrl_st).producer, next.to_le());
                    shim::clean_range(ctrl_st.cast::<u8>(), core::mem::size_of::<FwRingState>());
                    shim::dsb_sy();
                }
            }

            // SAFETY: `rtk` is live.
            let _ = unsafe {
                bindings::apple_rtkit_send_message(
                    rtk,
                    regs::EP_DOORBELL,
                    CLASSIC_DEVCTL_DB,
                    core::ptr::null_mut(),
                    false,
                )
            };
        }
    }

    /// Synchronously release a drained SKSM logical scheduler state on Primary DevCtl
    /// (`0x14` on G17P HAL200, `0x13` on M5 HAL300) so firmware unbinds its PBState and
    /// scheduler slot before a recycled graph is rebound to another VM.
    pub(crate) fn sksm_release_scheduler_state(&self, sched_cpu: *mut u8, sched_va: u64) -> bool {
        if !self.is_healthy() || sched_cpu.is_null() || sched_va == 0 {
            return false;
        }
        let rtk = self.rtk_pri.load(Ordering::Acquire) as *mut bindings::apple_rtkit;
        if rtk.is_null() {
            return false;
        }
        let (ctrl_st, ring) = {
            let store = self.init_store.lock();
            match store.as_ref() {
                Some(owned) => (owned.data.pri_ctrl_state, owned.data.pri_devctl_ring),
                None => return false,
            }
        };
        if ctrl_st.is_null() || ring.is_null() {
            return false;
        }

        /* Read firmware-populated scheduler identity bytes at [0x00, 0x01, 0x04, 0x26]
         * and pack them in wire record order [byte(0x26), byte(0x00), byte(0x01), byte(0x04)]. */
        shim::flush_inval_range(sched_cpu, 64);
        // SAFETY: `sched_cpu` covers at least 0x4000 bytes of coherent DMA memory.
        let id = unsafe {
            [
                core::ptr::read_volatile(sched_cpu.add(0x26)),
                core::ptr::read_volatile(sched_cpu.add(0x00)),
                core::ptr::read_volatile(sched_cpu.add(0x01)),
                core::ptr::read_volatile(sched_cpu.add(0x04)),
            ]
        };
        let is_m5 = self.spec.is_m5_family();
        let opcode = if is_m5 {
            abi::DEVCTL_M5_SCHED_RELEASE
        } else {
            abi::DEVCTL_G17P_SCHED_RELEASE
        };

        let next = {
            let mut tx = self.sksm_tx.lock();
            let prod = tx.devctl_prod & 0xff;
            // SAFETY: `ring` has 256 0x40-byte `FwDevctlRec` slots.
            unsafe {
                let rec = ring.add(prod as usize).cast::<u8>();
                let slice =
                    core::slice::from_raw_parts_mut(rec, core::mem::size_of::<FwDevctlRec>());
                slice.fill(0);
                put_u32(slice, 0x00, opcode);
                put_u32(slice, 0x04, 0);
                slice[0x08..0x0c].copy_from_slice(&id);
                put_u64(slice, 0x0c, sched_va);
                shim::clean_range(rec, core::mem::size_of::<FwDevctlRec>());

                /* G17P `SchedulerStateRelease` (0x14) counts toward `POWER_ASSERT_TALLY`;
                 * M5 `M5SchedulerStateRelease` (0x13) does not. */
                if !is_m5 {
                    self.inc_sksm_power_assert_tally();
                }
                shim::dsb_sy();

                let n = (prod + 1) & 0xff;
                tx.devctl_prod = n;
                core::ptr::write_volatile(&raw mut (*ctrl_st).producer, n.to_le());
                shim::clean_range(ctrl_st.cast::<u8>(), core::mem::size_of::<FwRingState>());
                shim::dsb_sy();
                n
            }
        };

        // SAFETY: `rtk` is live.
        if unsafe {
            bindings::apple_rtkit_send_message(
                rtk,
                regs::EP_DOORBELL,
                CLASSIC_DEVCTL_DB,
                core::ptr::null_mut(),
                false,
            )
        } != 0
        {
            return false;
        }

        for _ in 0..4000 {
            if !self.is_healthy() {
                return false;
            }
            shim::flush_inval_range(ctrl_st.cast::<u8>(), core::mem::size_of::<FwRingState>());
            // SAFETY: `ctrl_st` is a valid device-lifetime `FwRingState`.
            let cons =
                unsafe { u32::from_le(core::ptr::read_volatile(&raw const (*ctrl_st).consumer)) };
            if (cons.wrapping_sub(next) & 0xff) < 128 {
                return true;
            }
            fsleep(Delta::from_micros(50));
        }
        false
    }

    /// Release an SKSM FreeList (`buffer_slot`, `generation`) via DevCtl `FreeListRelease (0x2e)`
    /// before detaching a queue from its VM/ASID so firmware never retains a stale `(asid, fl_slot)`
    /// binding across ASID reuse or recovery. Does NOT increment `POWER_ASSERT_TALLY`.
    pub(crate) fn sksm_release_freelist(&self, fl_gen: u64, fl_slot: u32) -> bool {
        if !self.is_healthy() || fl_gen == 0 {
            return false;
        }
        let rtk = self.rtk_pri.load(Ordering::Acquire) as *mut bindings::apple_rtkit;
        if rtk.is_null() {
            return false;
        }
        let (ctrl_st, ring) = {
            let store = self.init_store.lock();
            match store.as_ref() {
                Some(owned) => (owned.data.pri_ctrl_state, owned.data.pri_devctl_ring),
                None => return false,
            }
        };
        if ctrl_st.is_null() || ring.is_null() {
            return false;
        }

        let next = {
            let mut tx = self.sksm_tx.lock();
            let prod = tx.devctl_prod & 0xff;
            // SAFETY: `ring` has 256 0x40-byte `FwDevctlRec` slots.
            unsafe {
                let rec = ring.add(prod as usize).cast::<u8>();
                let slice =
                    core::slice::from_raw_parts_mut(rec, core::mem::size_of::<FwDevctlRec>());
                slice.fill(0);
                put_u32(slice, 0x00, abi::DEVCTL_FREELIST_RELEASE);
                put_u64(slice, 0x04, fl_gen);
                put_u32(slice, 0x0c, fl_slot);
                shim::clean_range(rec, core::mem::size_of::<FwDevctlRec>());
                shim::dsb_sy();

                let n = (prod + 1) & 0xff;
                tx.devctl_prod = n;
                core::ptr::write_volatile(&raw mut (*ctrl_st).producer, n.to_le());
                shim::clean_range(ctrl_st.cast::<u8>(), core::mem::size_of::<FwRingState>());
                shim::dsb_sy();
                n
            }
        };

        // SAFETY: `rtk` is live.
        if unsafe {
            bindings::apple_rtkit_send_message(
                rtk,
                regs::EP_DOORBELL,
                CLASSIC_DEVCTL_DB,
                core::ptr::null_mut(),
                false,
            )
        } != 0
        {
            return false;
        }

        for _ in 0..4000 {
            if !self.is_healthy() {
                return false;
            }
            shim::flush_inval_range(ctrl_st.cast::<u8>(), core::mem::size_of::<FwRingState>());
            // SAFETY: `ctrl_st` is a valid device-lifetime `FwRingState`.
            let cons =
                unsafe { u32::from_le(core::ptr::read_volatile(&raw const (*ctrl_st).consumer)) };
            if (cons.wrapping_sub(next) & 0xff) < 128 {
                return true;
            }
            fsleep(Delta::from_micros(50));
        }
        false
    }

    /// Ask firmware to stop an undrained SKSM context (`ContextKill = 0x29`) on teardown
    /// so abandoned hung queues do not accumulate live scheduler state on RTKit.
    pub(crate) fn sksm_context_kill(&self, sched_va: u64, cookie: u64) -> bool {
        if !self.is_healthy() || sched_va == 0 || cookie == 0 {
            return false;
        }
        let rtk = self.rtk_pri.load(Ordering::Acquire) as *mut bindings::apple_rtkit;
        if rtk.is_null() {
            return false;
        }
        let (ctrl_st, ring) = {
            let store = self.init_store.lock();
            match store.as_ref() {
                Some(owned) => (owned.data.pri_ctrl_state, owned.data.pri_devctl_ring),
                None => return false,
            }
        };
        if ctrl_st.is_null() || ring.is_null() {
            return false;
        }

        let next = {
            let mut tx = self.sksm_tx.lock();
            let prod = tx.devctl_prod & 0xff;
            // SAFETY: `ring` has 256 0x40-byte `FwDevctlRec` slots.
            unsafe {
                let rec = ring.add(prod as usize).cast::<u8>();
                let slice =
                    core::slice::from_raw_parts_mut(rec, core::mem::size_of::<FwDevctlRec>());
                slice.fill(0);
                put_u32(slice, 0x00, abi::DEVCTL_CONTEXT_KILL);
                put_u64(slice, 0x04, sched_va);
                put_u64(slice, 0x0c, cookie);
                shim::clean_range(rec, core::mem::size_of::<FwDevctlRec>());

                /* `ContextKill` (0x29) asserts GPU power and increments `POWER_ASSERT_TALLY`. */
                self.inc_sksm_power_assert_tally();
                shim::dsb_sy();

                let n = (prod + 1) & 0xff;
                tx.devctl_prod = n;
                core::ptr::write_volatile(&raw mut (*ctrl_st).producer, n.to_le());
                shim::clean_range(ctrl_st.cast::<u8>(), core::mem::size_of::<FwRingState>());
                shim::dsb_sy();
                n
            }
        };

        // SAFETY: `rtk` is live.
        if unsafe {
            bindings::apple_rtkit_send_message(
                rtk,
                regs::EP_DOORBELL,
                CLASSIC_DEVCTL_DB,
                core::ptr::null_mut(),
                false,
            )
        } != 0
        {
            return false;
        }

        for _ in 0..4000 {
            if !self.is_healthy() {
                return false;
            }
            shim::flush_inval_range(ctrl_st.cast::<u8>(), core::mem::size_of::<FwRingState>());
            // SAFETY: `ctrl_st` is a valid device-lifetime `FwRingState`.
            let cons =
                unsafe { u32::from_le(core::ptr::read_volatile(&raw const (*ctrl_st).consumer)) };
            if (cons.wrapping_sub(next) & 0xff) < 128 {
                return true;
            }
            fsleep(Delta::from_micros(50));
        }
        false
    }

    /// Allocate a fresh monotonic PB token so recycled SKSM render graphs never repeat
    /// an old `(context_id, pb_token)` identity across VM switches.
    #[inline]
    pub(crate) fn next_pb_token(&self) -> u64 {
        self.sksm_pb_token.fetch_add(1, Ordering::Relaxed)
    }

    #[inline]
    pub(crate) fn is_classic_recovering(&self) -> bool {
        self.classic_recovery_active.load(Ordering::Acquire)
    }

    /// Acquire the submission exclusion gate, waiting up to 12 s if firmware recovery is active.
    /// While held, `run_classic_recovery()` will wait for this guard to drop before publishing
    /// SKSM `recovery_target` pointers or writing recovery `phase = 2`.
    pub(crate) fn enter_kick_gate(&self) -> Result<KickGateGuard<'_>> {
        let mut waited_ms: u32 = 0;
        loop {
            while self.classic_recovery_active.load(Ordering::Acquire) {
                if !self.healthy.load(Ordering::Acquire) {
                    return Err(EIO);
                }
                if waited_ms >= 12_000 {
                    return Err(ETIMEDOUT);
                }
                fsleep(Delta::from_millis(1));
                waited_ms += 1;
            }
            self.kick_in_flight.fetch_add(1, Ordering::AcqRel);
            if !self.classic_recovery_active.load(Ordering::Acquire) {
                return Ok(KickGateGuard { fw: self });
            }
            self.kick_in_flight.fetch_sub(1, Ordering::Release);
        }
    }

    fn wait_fence_list(fences: &[Fence], wait_ms: u32) -> Result {
        for f in fences.iter() {
            if shim::fence_is_signaled(f.raw()) {
                continue;
            }
            // SAFETY: `f.raw()` is a live referenced `struct dma_fence`.
            let ret = unsafe {
                bindings::dma_fence_wait_timeout(
                    f.raw(),
                    true,
                    bindings::__msecs_to_jiffies(wait_ms) as isize,
                )
            };
            if ret < 0 {
                return Err(Error::from_errno(ret as i32));
            }
            if ret == 0 {
                return Err(ETIMEDOUT);
            }
        }
        Ok(())
    }

    /// Classic 27.2 cross-VM safety: atomically wait for any active or mid-publish Compute
    /// or Render of another VM and hold a publish claim until `classic_note_compute()` runs
    /// (protects shared compute `uma_slot = 1` and eliminates cross-VM compute/render races).
    pub(crate) fn classic_begin_compute(
        &self,
        vm_id: u32,
        wait_ms: u32,
    ) -> Result<ClassicSubmitGuard<'_>> {
        let mut pub_wait_us = 0u32;
        let max_pub_wait_us = wait_ms.saturating_mul(1000);
        loop {
            if !self.is_healthy() {
                return Err(EIO);
            }
            let mut to_wait: KVec<Fence> = KVec::new();
            let peer_pub = {
                let mut tr = self.classic_engine_track.lock();
                let mut i = 0usize;
                while i < tr.active_comps.len() {
                    if shim::fence_is_signaled(tr.active_comps[i].1.raw()) {
                        let _ = tr.active_comps.swap_remove(i);
                    } else {
                        if tr.active_comps[i].0 != vm_id {
                            let _ = to_wait.push(tr.active_comps[i].1.clone(), GFP_KERNEL);
                        }
                        i += 1;
                    }
                }
                let mut j = 0usize;
                while j < tr.active_renders.len() {
                    if shim::fence_is_signaled(tr.active_renders[j].1.raw()) {
                        let _ = tr.active_renders.swap_remove(j);
                    } else {
                        if tr.active_renders[j].0 != vm_id {
                            let _ = to_wait.push(tr.active_renders[j].1.clone(), GFP_KERNEL);
                        }
                        j += 1;
                    }
                }
                let peer = tr.pub_comps.iter().any(|&id| id != vm_id)
                    || tr.pub_renders.iter().any(|&id| id != vm_id);
                if to_wait.is_empty() && !peer {
                    tr.pub_comps.push(vm_id, GFP_KERNEL)?;
                    return Ok(ClassicSubmitGuard {
                        fw: self,
                        vm_id,
                        is_compute: true,
                    });
                }
                peer
            };
            if !to_wait.is_empty() {
                Self::wait_fence_list(&to_wait, wait_ms)?;
            } else if peer_pub {
                if pub_wait_us >= max_pub_wait_us {
                    return Err(ETIMEDOUT);
                }
                fsleep(Delta::from_micros(50));
                pub_wait_us = pub_wait_us.saturating_add(50);
            }
        }
    }

    /// Classic 27.2 cross-VM safety: atomically wait for any active or mid-publish Compute of
    /// another VM and hold a render publish claim until `classic_note_render()` runs. Renders
    /// of different VMs on distinct pairs still overlap in parallel.
    pub(crate) fn classic_begin_render(
        &self,
        vm_id: u32,
        wait_ms: u32,
    ) -> Result<ClassicSubmitGuard<'_>> {
        let mut pub_wait_us = 0u32;
        let max_pub_wait_us = wait_ms.saturating_mul(1000);
        loop {
            if !self.is_healthy() {
                return Err(EIO);
            }
            let mut to_wait: KVec<Fence> = KVec::new();
            let peer_pub = {
                let mut tr = self.classic_engine_track.lock();
                let mut i = 0usize;
                while i < tr.active_comps.len() {
                    if shim::fence_is_signaled(tr.active_comps[i].1.raw()) {
                        let _ = tr.active_comps.swap_remove(i);
                    } else {
                        if tr.active_comps[i].0 != vm_id {
                            let _ = to_wait.push(tr.active_comps[i].1.clone(), GFP_KERNEL);
                        }
                        i += 1;
                    }
                }
                let peer = tr.pub_comps.iter().any(|&id| id != vm_id);
                if to_wait.is_empty() && !peer {
                    tr.pub_renders.push(vm_id, GFP_KERNEL)?;
                    return Ok(ClassicSubmitGuard {
                        fw: self,
                        vm_id,
                        is_compute: false,
                    });
                }
                peer
            };
            if !to_wait.is_empty() {
                Self::wait_fence_list(&to_wait, wait_ms)?;
            } else if peer_pub {
                if pub_wait_us >= max_pub_wait_us {
                    return Err(ETIMEDOUT);
                }
                fsleep(Delta::from_micros(50));
                pub_wait_us = pub_wait_us.saturating_add(50);
            }
        }
    }

    pub(crate) fn classic_note_compute(&self, vm_id: u32, fence: Fence) {
        let mut tr = self.classic_engine_track.lock();
        let mut i = 0usize;
        while i < tr.active_comps.len() {
            if shim::fence_is_signaled(tr.active_comps[i].1.raw()) {
                let _ = tr.active_comps.swap_remove(i);
            } else {
                i += 1;
            }
        }
        let _ = tr.active_comps.push((vm_id, fence), GFP_KERNEL);
    }

    pub(crate) fn classic_note_render(&self, vm_id: u32, fence: Fence) {
        let mut tr = self.classic_engine_track.lock();
        let mut updated = false;
        let mut i = 0usize;
        while i < tr.active_renders.len() {
            if tr.active_renders[i].0 == vm_id {
                tr.active_renders[i].1 = fence.clone();
                updated = true;
                i += 1;
            } else if shim::fence_is_signaled(tr.active_renders[i].1.raw()) {
                let _ = tr.active_renders.swap_remove(i);
            } else {
                i += 1;
            }
        }
        if !updated {
            let _ = tr.active_renders.push((vm_id, fence), GFP_KERNEL);
        }
    }

    /// Register a retained SKSM queue's 0x80-byte `PointerBlock` CPU address for `qid`
    /// so `phase 1 -> 2` recovery can publish `recovery_target (+0x50) = producer (+0x40)`.
    pub(crate) fn register_sksm_pblock(&self, qid: u32, pblock_cpu: usize) {
        if qid < MAX_QIDS {
            self.sksm_pblock_cpu[qid as usize].store(pblock_cpu as u64, Ordering::Release);
        }
    }

    /// Clear a SKSM queue's `PointerBlock` pointer on final device teardown.
    pub(crate) fn unregister_sksm_pblock(&self, qid: u32) {
        if qid < MAX_QIDS {
            self.sksm_pblock_cpu[qid as usize].store(0, Ordering::Release);
        }
    }

    pub(crate) fn note_m5_render_diag(
        &self,
        p: &kernel::uapi::drm_aurora_pkt_render,
        usc_base: u64,
    ) {
        let geom = ((p.width_px as u64) << 48)
            | ((p.height_px as u64) << 32)
            | ((p.layers as u64) << 16)
            | (p.samples as u64);
        self.last_m5_render_diag[0].store(geom, Ordering::Relaxed);
        self.last_m5_render_diag[1].store(p.render_flags as u64, Ordering::Relaxed);
        self.last_m5_render_diag[2].store(p.vdm_ctrl_stream_base, Ordering::Relaxed);
        self.last_m5_render_diag[3].store(
            usc_base.wrapping_add((p.bg.usc_offset & !7) as u64),
            Ordering::Relaxed,
        );
        self.last_m5_render_diag[4].store(
            usc_base.wrapping_add((p.eot.usc_offset & !7) as u64),
            Ordering::Relaxed,
        );
        self.last_m5_render_diag[5].store(p.isp_scissor_base, Ordering::Relaxed);
        self.last_m5_render_diag[6].store(p.isp_dbias_base, Ordering::Relaxed);
        self.last_m5_render_diag[7].store(p.zls_ctrl, Ordering::Relaxed);
        let extra = u64::from(p.depth_base != 0)
            | (u64::from(p.stencil_base != 0) << 1)
            | ((p.utile_width_px as u64) << 8)
            | ((p.utile_height_px as u64) << 16)
            | ((p.sample_size_bytes as u64) << 24)
            | ((p.sampler_count as u64) << 40);
        self.last_m5_render_diag[8].store(extra, Ordering::Relaxed);
        self.last_m5_render_diag[9].store(p.isp_oclqry_base, Ordering::Relaxed);
    }

    pub(crate) fn log_kick_timeout(
        &self,
        site: &str,
        qid: u32,
        asid: u32,
        in_flight: u32,
        wait_ms: u32,
    ) {
        if !self.raw_dev.is_null() {
            // SAFETY: `raw_dev` is live for `Firmware` lifetime.
            let dev: &kernel::device::Device =
                unsafe { kernel::device::Device::from_raw(self.raw_dev) };
            dev_warn!(
                dev,
                "kick timeout site={} qid={} asid={} in_flight={} wait_ms={} healthy={} rgen={}\n",
                site,
                qid,
                asid,
                in_flight,
                wait_ms,
                self.healthy.load(Ordering::Acquire),
                self.reset_gen.load(Ordering::Acquire),
            );
        }
    }

    /// Rate-limited warning for a KICK refused with `err` because of the geometry of `pkt`'s
    /// render target.
    pub(crate) fn warn_render_target(
        &self,
        err: Error,
        pkt: &kernel::uapi::drm_aurora_pkt_render,
        bytes: &shim::RenderTargetBytes,
    ) {
        if !self.raw_dev.is_null() {
            shim::warn_render_target(self.raw_dev, err, pkt, bytes);
        }
    }

    /// Note a grown M5 compute pool. A pool only grows while its queue holds the graph, so a
    /// queue logs this a few times at most.
    pub(crate) fn log_m5_compute_pool_grown(&self, qid: u32, asid: u32, blocks: usize, va: u64) {
        if !self.raw_dev.is_null() {
            // SAFETY: `raw_dev` is live for `Firmware` lifetime.
            let dev: &kernel::device::Device =
                unsafe { kernel::device::Device::from_raw(self.raw_dev) };
            dev_info!(
                dev,
                "M5 compute pool qid={} asid={} grown to {} blocks at {:#x}\n",
                qid,
                asid,
                blocks,
                va,
            );
        }
    }

    #[allow(clippy::too_many_arguments)]
    pub(crate) fn log_sksm_quarantine(
        &self,
        kind: &str,
        qid: u32,
        asid: u32,
        drained: bool,
        submitted: u64,
        prod: u32,
        done: u32,
    ) {
        if !self.raw_dev.is_null() {
            // SAFETY: `raw_dev` is live for `Firmware` lifetime.
            let dev: &kernel::device::Device =
                unsafe { kernel::device::Device::from_raw(self.raw_dev) };
            dev_warn!(
                dev,
                "quarantining SKSM {} qid={} asid={} drained={} submitted={} prod={} done={}\n",
                kind,
                qid,
                asid,
                drained,
                submitted,
                prod,
                done,
            );
        }
    }

    /// Copy every active SKSM queue's live `producer (+0x40)` to `recovery_target (+0x50)`
    /// while firmware is parked in recovery `phase == 1`, before acknowledging `phase = 2`.
    fn publish_sksm_recovery_targets(&self) -> u32 {
        let mut updated = 0u32;
        for slot in self.sksm_pblock_cpu.iter() {
            let ptr = slot.load(Ordering::Acquire) as usize as *mut u8;
            if ptr.is_null() {
                continue;
            }
            shim::flush_inval_range(ptr, 0x80);
            // SAFETY: `ptr` points to a retained 0x80-byte coherent SKSM `PointerBlock`.
            unsafe {
                let prod = core::ptr::read_volatile(ptr.add(0x40).cast::<u32>());
                core::ptr::write_volatile(ptr.add(0x50).cast::<u32>(), prod);
            }
            shim::clean_range_nodsb(ptr, 0x80);
            updated += 1;
        }
        if updated > 0 {
            shim::dsb_sy();
        }
        updated
    }

    /// Execute the firmware fault/halt recovery handshake (`1 -> 2 -> 3 -> 0`) on:
    /// - Classic 27.2 (`26B123`): `FirmwareData::phase` (`priv_cluster + 0x18000 + 0x5190`)
    /// - G17P HAL200: `PrimaryStatusB::recovery_state` (`priv_cluster + 0x340 + 0x4900`)
    /// - M5 HAL300: `PrimaryStatusB::recovery_state` (`priv_cluster + 0x340 + 0x4ae0`)
    fn run_classic_recovery(&self) {
        if self.classic_recovery_active.swap(true, Ordering::AcqRel) {
            return;
        }
        let priv_cpu = self.priv_cpu_ptr.load(Ordering::Acquire) as usize as *mut u8;
        if !priv_cpu.is_null() && self.healthy.load(Ordering::Acquire) {
            let is_classic = self.spec.is_classic();
            let is_m5 = self.spec.is_m5_family();
            let (gen_off, phase_off, kind): (usize, usize, &str) = if is_classic {
                (0x18000 + 0x5180, 0x18000 + 0x5190, "Classic 27.2")
            } else if is_m5 {
                (0x340 + 0x4ad0, 0x340 + 0x4ae0, "M5 HAL300")
            } else {
                (0x340 + 0x48f0, 0x340 + 0x4900, "G17P HAL200")
            };
            // SAFETY: `priv_cluster` covers `phase_off + 64` and stays valid until `shutdown()`.
            let phase_ptr = unsafe { priv_cpu.add(phase_off).cast::<u32>() };
            // SAFETY: `priv_cluster` covers `gen_off + 64` and stays valid until `shutdown()`.
            let gen_ptr = unsafe { priv_cpu.add(gen_off).cast::<u64>() };

            let read_phase = || -> u32 {
                shim::flush_inval_range(phase_ptr.cast::<u8>(), 64);
                // SAFETY: `phase_ptr` is within live `priv_cluster`.
                u32::from_le(unsafe { core::ptr::read_volatile(phase_ptr) })
            };
            let write_phase = |val: u32| {
                // SAFETY: `phase_ptr` is within live `priv_cluster`.
                unsafe { core::ptr::write_volatile(phase_ptr, val.to_le()) };
                shim::clean_range(phase_ptr.cast::<u8>(), 64);
                shim::dsb_sy();
            };

            /* Step 1: Wait up to 200 ms for firmware to park at phase == 1. */
            let mut phase = read_phase();
            let mut waited_ms = 0u32;
            while phase == 0 && waited_ms < 200 && self.healthy.load(Ordering::Acquire) {
                fsleep(Delta::from_millis(1));
                waited_ms += 1;
                phase = read_phase();
                if phase == 0 && waited_ms >= 50 {
                    break;
                }
            }

            if phase == 1 && self.healthy.load(Ordering::Acquire) {
                shim::flush_inval_range(gen_ptr.cast::<u8>(), 64);
                // SAFETY: `gen_ptr` is within live `priv_cluster`.
                let fw_gen = u64::from_le(unsafe { core::ptr::read_volatile(gen_ptr) });
                let finfo = self.classic_last_fault_info.load(Ordering::Acquire);
                let faddr = self.classic_last_fault_addr.load(Ordering::Acquire);
                let blamed_qid = self.classic_last_blamed_qid.load(Ordering::Acquire);
                /* Exact Apple UAT fault_info layout:
                 * bits [22:17] = vm_slot (ASID), [16:9] = unit_code, [8:7] = level,
                 * bit 4 = read (1=R, 0=W), [3:1] = reason, addr = fault_addr << 6. */
                let fault_asid = ((finfo >> 17) & 0x3f) as u32;
                let fault_unit = ((finfo >> 9) & 0xff) as u32;
                let fault_level = ((finfo >> 7) & 3) as u32;
                let fault_rw = if (finfo & 0x10) != 0 { "R" } else { "W" };
                let fault_reason = ((finfo >> 1) & 7) as u32;
                let fault_va = faddr << 6;

                if !is_classic && !self.raw_dev.is_null() {
                    // SAFETY: `raw_dev` is live for `Firmware` lifetime.
                    let dev: &kernel::device::Device =
                        unsafe { kernel::device::Device::from_raw(self.raw_dev) };
                    if is_m5 {
                        // SAFETY: `status_b + 0x4aa0..0x4ac0` lies inside `priv_cluster`.
                        let (walked, slot_w, reason, detail, slot_mask) = unsafe {
                            let sb = priv_cpu.add(0x340 + 0x4aa0);
                            shim::flush_inval_range(sb, 64);
                            (
                                u32::from_le(core::ptr::read_volatile(sb.cast::<u32>())),
                                u32::from_le(core::ptr::read_volatile(sb.add(0x08).cast::<u32>())),
                                u32::from_le(core::ptr::read_volatile(sb.add(0x0c).cast::<u32>())),
                                u64::from_le(core::ptr::read_volatile(sb.add(0x10).cast::<u64>())),
                                u64::from_le(core::ptr::read_volatile(sb.add(0x18).cast::<u64>())),
                            )
                        };
                        let (b0_i, b0_a, b1_i, b1_a) =
                            if !self.sgx_base.is_null() && self.sgx_size > 0xd8d0 {
                                // SAFETY: `sgx_base` covers `0xd800..0xd8d0` and firmware is halted in phase 1.
                                unsafe {
                                    let sel_ptr = self.sgx_base.add(0xd800).cast::<u64>();
                                    let fi_ptr = self.sgx_base.add(0xd8c0).cast::<u64>();
                                    let fa_ptr = self.sgx_base.add(0xd8c8).cast::<u64>();
                                    let saved = core::ptr::read_volatile(sel_ptr);
                                    core::ptr::write_volatile(sel_ptr, 0);
                                    shim::dsb_sy();
                                    let i0 = core::ptr::read_volatile(fi_ptr);
                                    let a0 = core::ptr::read_volatile(fa_ptr);
                                    core::ptr::write_volatile(sel_ptr, 1);
                                    shim::dsb_sy();
                                    let i1 = core::ptr::read_volatile(fi_ptr);
                                    let a1 = core::ptr::read_volatile(fa_ptr);
                                    core::ptr::write_volatile(sel_ptr, saved);
                                    shim::dsb_sy();
                                    (i0, a0, i1, a1)
                                }
                            } else {
                                (0, 0, 0, 0)
                            };
                        let blamed_asid = if blamed_qid >= 0 && (blamed_qid as u32) < MAX_QIDS {
                            self.slots.lock()[blamed_qid as usize]
                                .as_ref()
                                .map_or(u32::MAX, |e| e.asid)
                        } else {
                            u32::MAX
                        };
                        let geom = self.last_m5_render_diag[0].load(Ordering::Relaxed);
                        dev_warn!(
                            dev,
                            "M5 HAL300 recovery gen={} blamed_qid={} blamed_asid={} asid={} unit={:#x} {} L{} rsn={} va={:#x} rec_rsn={} walked={} slot_word={:#x} slot_mask={:#x} detail={:#x} b0=[{:#x},{:#x}] b1=[{:#x},{:#x}]\n",
                            fw_gen, blamed_qid, blamed_asid, fault_asid, fault_unit, fault_rw, fault_level, fault_reason, fault_va, reason, walked, slot_w, slot_mask, detail, b0_i, b0_a, b1_i, b1_a,
                        );
                        let extra = self.last_m5_render_diag[8].load(Ordering::Relaxed);
                        dev_warn!(
                            dev,
                            "M5 last render: {}x{} L={} S={} ut={}x{} ssz={} smpl={} zs={} flags={:#x} vdm={:#x} bg={:#x} eot={:#x} scis={:#x} dbias={:#x} ocl={:#x} zls={:#x}\n",
                            (geom >> 48) & 0xffff,
                            (geom >> 32) & 0xffff,
                            (geom >> 16) & 0xffff,
                            geom & 0xffff,
                            (extra >> 8) & 0xff,
                            (extra >> 16) & 0xff,
                            (extra >> 24) & 0xffff,
                            (extra >> 40) & 0xffff,
                            extra & 3,
                            self.last_m5_render_diag[1].load(Ordering::Relaxed),
                            self.last_m5_render_diag[2].load(Ordering::Relaxed),
                            self.last_m5_render_diag[3].load(Ordering::Relaxed),
                            self.last_m5_render_diag[4].load(Ordering::Relaxed),
                            self.last_m5_render_diag[5].load(Ordering::Relaxed),
                            self.last_m5_render_diag[6].load(Ordering::Relaxed),
                            self.last_m5_render_diag[9].load(Ordering::Relaxed),
                            self.last_m5_render_diag[7].load(Ordering::Relaxed),
                        );
                    } else {
                        dev_warn!(
                            dev,
                            "G17P HAL200 recovery gen={} blamed_qid={} asid={} unit={:#x} {} L{} rsn={} va={:#x} fault_info={:#x}\n",
                            fw_gen, blamed_qid, fault_asid, fault_unit, fault_rw, fault_level, fault_reason, fault_va, finfo,
                        );
                    }
                }

                /* Wait for any in-progress host kick publishers to drain out of rings/PointerBlocks
                 * before publishing recovery targets and acknowledging phase = 2. */
                for _ in 0..500 {
                    if self.kick_in_flight.load(Ordering::Acquire) == 0 {
                        break;
                    }
                    fsleep(Delta::from_millis(1));
                }

                /* On SKSM (G17P HAL200 & M5 HAL300), publish PointerBlock[+0x50] = producer
                 * on all retained queues BEFORE acknowledging phase = 2 so firmware drops
                 * interrupted work instead of replaying it (G17P) or stalling in phase 2 (M5). */
                let updated_pblocks = if !is_classic {
                    self.publish_sksm_recovery_targets()
                } else {
                    0
                };

                /* Snapshot M5 progress word before acknowledging phase = 2. */
                let prog_before = if is_m5 {
                    // SAFETY: `status_b + 0x4b00` lies inside `priv_cluster`.
                    unsafe {
                        let p = priv_cpu.add(0x340 + 0x4b00);
                        shim::flush_inval_range(p, 64);
                        u32::from_le(core::ptr::read_volatile(p.cast::<u32>()))
                    }
                } else {
                    0
                };

                /* Step 2: Complete the full firmware halt/cleanup/resume handshake
                 * (`phase 2 -> wait phase 3 -> phase 0`) BEFORE waking callers by
                 * aborting fences, so no worker can drop VMs, return pipes, or submit
                 * new work while firmware is still mid-recovery. */
                write_phase(2);
                let max_ack_ms: u32 = if is_classic { 500 } else { 10_000 };
                let mut ack_ms = 0u32;
                let mut cur = read_phase();
                while cur != 3 && ack_ms < max_ack_ms && self.healthy.load(Ordering::Acquire) {
                    fsleep(Delta::from_millis(1));
                    ack_ms += 1;
                    cur = read_phase();
                }

                let recovered = cur == 3;
                let rgen = if recovered {
                    /* Step 3: Resume firmware (`phase = 0`) and publish new reset generation. */
                    write_phase(0);
                    let r = self.reset_gen.fetch_add(1, Ordering::AcqRel) + 1;
                    if !self.raw_dev.is_null() {
                        // SAFETY: `raw_dev` is live for `Firmware` lifetime.
                        let dev: &kernel::device::Device =
                            unsafe { kernel::device::Device::from_raw(self.raw_dev) };
                        dev_warn!(
                            dev,
                            "{} GPU recovery gen={} (reset={}) resumed\n",
                            kind,
                            fw_gen,
                            r,
                        );
                    }
                    r
                } else {
                    if !self.raw_dev.is_null() {
                        // SAFETY: `raw_dev` is live for `Firmware` lifetime.
                        let dev: &kernel::device::Device =
                            unsafe { kernel::device::Device::from_raw(self.raw_dev) };
                        let (hrec, prog) = if is_m5 {
                            // SAFETY: `status_b + 0x4af0..0x4b10` lies inside `priv_cluster`.
                            unsafe {
                                let p = priv_cpu.add(0x340 + 0x4af0);
                                shim::flush_inval_range(p, 64);
                                (
                                    u32::from_le(core::ptr::read_volatile(p.cast::<u32>())),
                                    u32::from_le(core::ptr::read_volatile(
                                        p.add(0x10).cast::<u32>(),
                                    )),
                                )
                            }
                        } else {
                            (0, 0)
                        };
                        let (pb_done, pb_read, pb_prod, pb_tgt) = if !is_classic
                            && blamed_qid >= 0
                            && (blamed_qid as u32) < MAX_QIDS
                        {
                            let pb = self.sksm_pblock_cpu[blamed_qid as usize]
                                .load(Ordering::Acquire)
                                as usize as *mut u8;
                            if !pb.is_null() {
                                shim::flush_inval_range(pb, 0x80);
                                // SAFETY: `pb` points to a retained 0x80-byte coherent PointerBlock.
                                unsafe {
                                    (
                                        u32::from_le(core::ptr::read_volatile(pb.cast::<u32>())),
                                        u32::from_le(core::ptr::read_volatile(
                                            pb.add(0x30).cast::<u32>(),
                                        )),
                                        u32::from_le(core::ptr::read_volatile(
                                            pb.add(0x40).cast::<u32>(),
                                        )),
                                        u32::from_le(core::ptr::read_volatile(
                                            pb.add(0x50).cast::<u32>(),
                                        )),
                                    )
                                }
                            } else {
                                (u32::MAX, u32::MAX, u32::MAX, u32::MAX)
                            }
                        } else {
                            (0, 0, 0, 0)
                        };
                        dev_err!(
                            dev,
                            "{} GPU recovery timed out waiting for phase 3 (phase={} host_rec={} prog={:#x}->{:#x} kicks={} pblocks={} blamed={} pb=[done={} rd={} prod={} tgt={}])\n",
                            kind,
                            cur,
                            hrec,
                            prog_before,
                            prog,
                            self.kick_in_flight.load(Ordering::Acquire),
                            updated_pblocks,
                            blamed_qid,
                            pb_done,
                            pb_read,
                            pb_prod,
                            pb_tgt,
                        );
                    }
                    /* Firmware failed to finish recovery: mark unhealthy and abort all slots. */
                    self.healthy.store(false, Ordering::Release);
                    self.abort_all_slots(EIO);
                    self.reset_generation()
                };

                /* Step 4: Now that firmware has resumed (and `reset_gen` is updated),
                 * fault ONLY the guilty client(s) matching `blamed_qid` or `fault_asid`
                 * and cancel innocent bystander fences without faulting their VMs. */
                if recovered {
                    let mut guilty: KVec<Arc<StampSlot>> = KVec::new();
                    let mut bystanders: KVec<Arc<StampSlot>> = KVec::new();
                    {
                        let slots = self.slots.lock();
                        for (qid, slot_opt) in slots.iter().enumerate() {
                            let Some(ent) = slot_opt else { continue };
                            let is_guilty = (blamed_qid >= 0
                                && (qid as u32 == blamed_qid as u32
                                    || ent.aux_qid == blamed_qid as u32))
                                || (fault_asid != 0 && ent.asid == fault_asid);
                            if is_guilty {
                                let _ = guilty.push(ent.slot.clone(), GFP_ATOMIC);
                            } else if ent.slot.in_flight() > 0 {
                                let _ = bystanders.push(ent.slot.clone(), GFP_ATOMIC);
                            }
                        }
                    }
                    /* Only a client firmware names (by queue or ASID) is faulted and sees the fault
                     * address. Without a name nobody is blamed: in-flight work is cancelled and
                     * every VM stays usable, since faulting a bystander would leave it unusable
                     * for good and hand it another client's fault address. */
                    for slot in guilty.iter() {
                        slot.note_fault_hardirq(
                            kernel::uapi::drm_aurora_vm_status_code_DRM_AURORA_VM_STATUS_FAULT,
                            fault_va,
                            fault_unit,
                            ((finfo >> 8) & 0xffff_ffff) as u32,
                            rgen,
                        );
                        slot.abort_all(EIO);
                    }
                    for slot in bystanders.iter() {
                        slot.abort_all(ECANCELED);
                    }
                    if !is_classic {
                        self.reclaim_quarantined_sksm();
                    }
                }
            }
        }
        self.classic_recovery_active.store(false, Ordering::Release);
        if self.spec.is_classic() {
            /* Outside the recovery window: dropping a pinned VM waits for recovery to end. */
            self.reclaim_quarantined_classic();
        }
    }

    /// Check out a device-lifetime Classic 27.2 Compute pipe for `qid` (`0..16`, events `15..=30`).
    /// Recycled pipes return with ZERO DMA allocation and ZERO TLBI, keeping their
    /// firmware-registered `qinfo` VA, ring `head`, and monotonic `stamp_base` intact.
    pub(crate) fn checkout_classic_comp_pipe(&self, qid: u32) -> Result<KBox<ClassicCompPipe>> {
        if (qid as usize) >= CLASSIC_COMP_MAX_PIPES {
            return Err(EINVAL);
        }
        if let Some(pipe) = self.classic_comp_pipes.lock()[qid as usize].take() {
            return Ok(pipe);
        }

        let is_g15_abi = self.spec.is_classic_g15();
        let event_id = 15 + qid;
        let work_gva = 0x70_0010_0000 + (qid as u64) * (CL_WORK_TOTAL_BYTES as u64);
        let fw_scratch = self.alloc_fw_obj_nosync(CL_PIPE_SCRATCH_BYTES, true)?;
        let work_obj = self.alloc_fw_obj_with_lower_nosync(CL_WORK_TOTAL_BYTES, work_gva)?;
        self.sync_and_tlbi_fw();

        let base = fw_scratch.gpu_va;
        let threshold_va = base + CL_THRESHOLD_OFF as u64;
        let qstate_va = base + CL_QSTATE_OFF as u64;
        let job_list_va = base + CL_JOB_LIST_OFF as u64;
        let ring_va = base + CL_RING_OFF as u64;
        let qinfo_va = base + CL_QINFO_OFF as u64;
        let sched_ctx_va = self.classic_sched_ctx_va();

        // SAFETY: `fw_scratch.cpu` covers `CL_PIPE_SCRATCH_BYTES` (`0x5000`) bytes.
        unsafe {
            let s = core::slice::from_raw_parts_mut(fw_scratch.cpu, CL_PIPE_SCRATCH_BYTES);
            s.fill(0);
            put_u64(s, CL_THRESHOLD_OFF, 1);
            put_u32(s, CL_QSTATE_OFF + 0x50, 256); /* CAP */
            put_u64(s, CL_JOB_LIST_OFF + 0x08, job_list_va);
            for eng in 0..3usize {
                let off = CL_NOTIFIER_OFF + eng * 0x200;
                crate::cmd::encode_classic_notifier(
                    &mut s[off..off + 0x118],
                    threshold_va + (eng as u64) * 8,
                    1,
                );
            }
            /* Compute notifier (+0x400) uses threshold[0] */
            put_u64(s, CL_NOTIFIER_OFF + 0x400, threshold_va);
            crate::cmd::encode_classic_qinfo(
                &mut s[CL_QINFO_OFF..CL_QINFO_OFF + 0x24c0],
                is_g15_abi,
                qstate_va,
                ring_va,
                job_list_va,
                qinfo_va,
                sched_ctx_va,
            );
        }
        fw_scratch.clean_range(0, CL_PIPE_SCRATCH_BYTES);
        shim::dsb_sy();

        Ok(KBox::new(
            ClassicCompPipe {
                qid,
                event_id,
                fw_scratch,
                work_obj,
                work_gva,
                head: 0,
                submitted: 0,
                stamp_base: 0,
                last_target: 0,
                last_rgen: 0,
                registered: false,
            },
            GFP_KERNEL,
        )?)
    }

    /// Return an idle Classic 27.2 Compute pipe to the device-lifetime pool without freeing it.
    pub(crate) fn return_classic_comp_pipe(&self, pipe: KBox<ClassicCompPipe>) {
        let qid = pipe.qid as usize;
        if qid < CLASSIC_COMP_MAX_PIPES {
            self.classic_comp_pipes.lock()[qid] = Some(pipe);
        }
    }

    /// Check out a device-lifetime Classic 27.2 Render `(TA, FS)` pipe pair (max 20 active VMs;
    /// firmware events `0x58..=0x7f` stay disjoint from Compute events `15..=46`).
    /// Always prefers the lowest free `pair_id` so warm device-lifetime PB/UMA pools are reused.
    pub(crate) fn checkout_classic_render_pipe(&self) -> Result<KBox<ClassicRenderPipe>> {
        let mut waited = 0u32;
        let (pair_id, existing) = loop {
            let found = {
                let mut pool = self.classic_render_pipes.lock();
                let mut chosen: Option<u32> = None;
                let cap = CLASSIC_RENDER_MAX_PAIRS as u32;
                for id in 0..cap {
                    if (pool.in_use & (1u32 << id)) == 0 {
                        pool.in_use |= 1u32 << id;
                        chosen = Some(id);
                        break;
                    }
                }
                chosen.map(|id| (id, pool.pipes[id as usize].take()))
            };
            if let Some(pair) = found {
                break pair;
            }
            if waited >= 250 || !self.is_healthy() {
                return Err(ENOSPC);
            }
            waited += 1;
            fsleep(Delta::from_millis(2));
        };

        if let Some(pipe) = existing {
            return Ok(pipe);
        }

        let init_res: Result<KBox<ClassicRenderPipe>> = (|| {
            let is_g15_abi = self.spec.is_classic_g15();
            /* Prefer native 0x70..=0x7f events for pair_id 0..8 and spill pair_id 8..20
             * into 0x58..=0x6f (disjoint from Compute 15..=46). */
            let (ta_event_id, fs_event_id) = if pair_id < 8 {
                (0x70 + 2 * pair_id, 0x71 + 2 * pair_id)
            } else {
                (0x58 + 2 * (pair_id - 8), 0x59 + 2 * (pair_id - 8))
            };
            let rgraph = self.alloc_fw_obj_nosync(CL_R_GRAPH_BYTES, true)?;
            let rwork_gva = 0x70_0200_0000 + (pair_id as u64) * (CL_R_WORK_TOTAL_BYTES as u64);
            let rwork = self.alloc_fw_obj_with_lower_nosync(CL_R_WORK_TOTAL_BYTES, rwork_gva)?;
            self.sync_and_tlbi_fw();

            let rbase = rgraph.gpu_va;
            let r_thresh_va = rbase + CL_R_THRESHOLD_OFF as u64;
            let ta_qs_va = rbase + CL_R_TA_QSTATE_OFF as u64;
            let fs_qs_va = rbase + CL_R_FS_QSTATE_OFF as u64;
            let ta_jl_va = rbase + CL_R_TA_JOB_LIST_OFF as u64;
            let fs_jl_va = rbase + CL_R_FS_JOB_LIST_OFF as u64;
            let ta_rg_va = rbase + CL_R_TA_RING_OFF as u64;
            let fs_rg_va = rbase + CL_R_FS_RING_OFF as u64;
            let ta_qi_va = rbase + CL_R_TA_QINFO_OFF as u64;
            let fs_qi_va = rbase + CL_R_FS_QINFO_OFF as u64;
            let sched_ctx_va = self.classic_sched_ctx_va();

            // SAFETY: `rgraph.cpu` covers `CL_R_GRAPH_BYTES` (`0x9000`) bytes.
            unsafe {
                let rs = core::slice::from_raw_parts_mut(rgraph.cpu, CL_R_GRAPH_BYTES);
                rs.fill(0);
                put_u64(rs, CL_R_THRESHOLD_OFF, 2);
                put_u64(rs, CL_R_THRESHOLD_OFF + 8, 2);
                put_u32(rs, CL_R_TA_QSTATE_OFF + 0x50, 256);
                put_u32(rs, CL_R_FS_QSTATE_OFF + 0x50, 256);
                put_u64(rs, CL_R_TA_JOB_LIST_OFF + 0x08, ta_jl_va);
                put_u64(rs, CL_R_FS_JOB_LIST_OFF + 0x08, fs_jl_va);
                for nbase in [CL_R_TA_NOTIFIER_OFF, CL_R_FS_NOTIFIER_OFF] {
                    for eng in 0..3usize {
                        let off = nbase + eng * 0x200;
                        crate::cmd::encode_classic_notifier(
                            &mut rs[off..off + 0x118],
                            r_thresh_va + (eng as u64) * 8,
                            1,
                        );
                    }
                }
                crate::cmd::encode_classic_qinfo(
                    &mut rs[CL_R_TA_QINFO_OFF..CL_R_TA_QINFO_OFF + 0x24c0],
                    is_g15_abi,
                    ta_qs_va,
                    ta_rg_va,
                    ta_jl_va,
                    ta_qi_va,
                    sched_ctx_va,
                );
                crate::cmd::encode_classic_qinfo(
                    &mut rs[CL_R_FS_QINFO_OFF..CL_R_FS_QINFO_OFF + 0x24c0],
                    is_g15_abi,
                    fs_qs_va,
                    fs_rg_va,
                    fs_jl_va,
                    fs_qi_va,
                    sched_ctx_va,
                );
            }
            rgraph.clean_all();
            shim::dsb_sy();

            Ok(KBox::new(
                ClassicRenderPipe {
                    pair_id,
                    ta_event_id,
                    fs_event_id,
                    rgraph,
                    rwork,
                    rwork_gva,
                    ta_head: 0,
                    fs_head: 0,
                    submitted: 0,
                    stamp_base: 0,
                    last_target: 0,
                    last_rgen: 0,
                    slot_target: [0; crate::vm::CLASSIC_RENDER_SLOTS],
                    slot_ta_head: [0; crate::vm::CLASSIC_RENDER_SLOTS],
                    slot_fs_head: [0; crate::vm::CLASSIC_RENDER_SLOTS],
                    registered: false,
                    pool: None,
                    idle_since: None,
                },
                GFP_KERNEL,
            )?)
        })();

        if init_res.is_err() {
            let mut pool = self.classic_render_pipes.lock();
            pool.in_use &= !(1u32 << pair_id);
        }
        init_res
    }

    /// Return an idle Classic 27.2 Render pipe pair to the device-lifetime pool without freeing it,
    /// noting when it went idle.
    pub(crate) fn return_classic_render_pipe(&self, mut pipe: KBox<ClassicRenderPipe>) {
        pipe.idle_since = Some(Instant::now());
        let id = pipe.pair_id as usize;
        if id < CLASSIC_RENDER_MAX_PAIRS {
            let mut pool = self.classic_render_pipes.lock();
            pool.pipes[id] = Some(pipe);
            pool.in_use &= !(1u32 << id);
        }
    }

    /// Take a device-lifetime pooled SKSM Compute graph for `qid` (range `32..64`).
    pub(crate) fn take_sksm_comp_graph(
        &self,
        qid: u32,
    ) -> Option<KBox<crate::queue::SksmComputeGraph>> {
        let idx = qid.checked_sub(SKSM_COMP_QID_BASE)? as usize;
        self.sksm_comp_graphs.lock().take(idx)
    }

    /// Return an idle SKSM Compute graph to the device-lifetime pool without freeing its FW VAs,
    /// noting when it went idle for the idle shrink.
    pub(crate) fn return_sksm_comp_graph(&self, g: KBox<crate::queue::SksmComputeGraph>) {
        if let Some(idx) = g.qid.checked_sub(SKSM_COMP_QID_BASE) {
            let i = idx as usize;
            if i < SKSM_COMP_GRAPH_SLOTS {
                self.sksm_comp_graphs.lock().put(i, g, Instant::now());
            }
        }
    }

    /// Slots of the compute graph pool whose QID a queue holds (`alloc_qid`): that queue is the
    /// only one that can check the graph out.
    fn sksm_comp_qids_held(&self) -> u64 {
        const_assert!(SKSM_COMP_QID_BASE as usize + SKSM_COMP_GRAPH_SLOTS <= u64::BITS as usize);
        let word = self.qids.lock().bitmap[0];
        (word >> SKSM_COMP_QID_BASE) & (u64::MAX >> (u64::BITS as usize - SKSM_COMP_GRAPH_SLOTS))
    }

    /// Reclaim quarantined SKSM compute/render graphs whose firmware contexts have
    /// finished draining, acknowledged `ContextKill` (`EVENT_TAG_CTX_KILLED`), or
    /// crossed a full GPU recovery (`reset_generation` advanced).
    pub(crate) fn reclaim_quarantined_sksm(&self) {
        let cur_rgen = self.reset_generation();
        /* Dropping a graph can drop the last reference to its pinned VM: never under the lock. */
        reclaim_ready(
            &self.quarantined_sksm_comp,
            |g| g.can_reclaim(cur_rgen, |c| self.was_cookie_killed(c)),
            |mut g| {
                let qid = g.qid;
                g.unbind_pinned_vm();
                drop(g);
                self.free_qid(qid);
            },
        );
        reclaim_ready(
            &self.quarantined_sksm_render,
            |g| g.can_reclaim(cur_rgen, |c| self.was_cookie_killed(c)),
            |mut g| {
                let slot_id = g.slot_id;
                g.unbind_pinned_vm();
                drop(g);
                self.return_sksm_render_graph(slot_id, None);
            },
        );
    }

    /// Reserve a device-lifetime SKSM Render graph pool slot (`render_checkout_slot`), returning
    /// the graph it holds, if any: warm, or shrunk to its retained set by the idle shrink.
    pub(crate) fn checkout_sksm_render_slot(
        &self,
    ) -> Result<(u32, Option<KBox<crate::queue::SksmRenderGraph>>)> {
        self.reclaim_quarantined_sksm();
        let mut pool = self.sksm_render_graphs.lock();
        /* `SKSM_RENDER_GRAPH_SLOTS <= u32::BITS`: every occupied slot fits in a `u32`. */
        let warm = pool.graphs.warm() as u32;
        let pooled = pool.graphs.occupied() as u32;
        let id = render_checkout_slot(pool.in_use, warm, pooled).ok_or(ENOSPC)?;
        pool.in_use |= 1u32 << id;
        Ok((id, pool.graphs.take(id as usize)))
    }

    /// Reserve `bytes` of GPU VA in the grown-target arena for a render graph's records or TPC
    /// object (`ENOMEM` when no free range holds them).
    pub(crate) fn alloc_target_va(&self, bytes: u64) -> Result<u64> {
        self.sksm_target_arena.lock().alloc(bytes)
    }

    /// Give back the grown-target arena range at `gva`.
    pub(crate) fn free_target_va(&self, gva: u64) {
        self.sksm_target_arena.lock().free(gva);
    }

    /// Bytes the grown-target arena spans.
    pub(crate) fn target_arena_bytes(&self) -> u64 {
        self.sksm_target_arena.lock().bytes()
    }

    /// Bytes of the largest free range in the grown-target arena.
    pub(crate) fn target_arena_free(&self) -> u64 {
        self.sksm_target_arena.lock().largest_free()
    }

    /// Return a SKSM Render graph (or release an unused slot on error/fault) to the pool, noting
    /// when it went idle for the idle shrink.
    pub(crate) fn return_sksm_render_graph(
        &self,
        slot_id: u32,
        g: Option<KBox<crate::queue::SksmRenderGraph>>,
    ) {
        let id = slot_id as usize;
        if id < SKSM_RENDER_GRAPH_SLOTS {
            let mut pool = self.sksm_render_graphs.lock();
            if let Some(graph) = g {
                pool.graphs.put(id, graph, Instant::now());
            }
            pool.in_use &= !(1u32 << id);
        }
    }

    /// Run the idle shrink after `delay`, or at its earlier expiry while it is armed (that run
    /// then re-arms for what is left). Never sleeps.
    pub(crate) fn arm_sksm_idle_shrink(&self, delay: Delta) {
        let ms = delay.as_millis_ceil().clamp(1, i64::from(u32::MAX)) as u32;
        shim::delayed_work_arm(self.sksm_shrink_work(), ms);
    }

    fn sksm_shrink_work(&self) -> *mut shim::DelayedWorkCtx {
        self.sksm_shrink_work.load(Ordering::Acquire) as usize as *mut shim::DelayedWorkCtx
    }

    /// Free the bulk of the pooled SKSM graphs left idle for `SKSM_GRAPH_IDLE_SHRINK`, down to a
    /// warm floor of one compute and one render graph (`IdlePool::shrink_step`), then re-arm for
    /// the next graph still counting down; a queue dropped later arms it for the rest. Runs from
    /// `sksm_shrink_work` on `system_dfl_wq`, in process context, under no spinlock.
    ///
    /// A graph is in a pool only once firmware is done with it: drained, with its scheduler state
    /// and free list released (`SchedulerStateRelease`, `FreeListRelease`) if it ran anything,
    /// and unbound from its client VM (any grown target objects or compute pool freed with it).
    /// Stock gives an idle queue's pool backing back after the same release and keeps the rest
    /// (`g17/freelist.rs` `ComputePool::take_pages`, `RenderPool::vacate`). The shrink frees a
    /// graph's bulk only (`SksmComputeGraph::shrink`, `SksmRenderGraph::shrink`): the lower-table
    /// aliases go, with a TLBI, before the pages, then the budget charge goes back. The retained
    /// set, which firmware's install of the graph's QID or pair names, stays in the slot with its
    /// PointerBlocks registered. Each step holds the pool lock, so a checkout of that slot waits
    /// for it and then gets the graph, retained set and all. Graphs of quarantined queues are
    /// never in a pool (their QIDs and render slots stay held).
    fn run_sksm_idle_shrink(&self) {
        let mut next = loop {
            if self.shutdown_done.load(Ordering::Acquire) || !self.is_healthy() {
                return;
            }
            /* Each step runs outside a recovery (the kick gate): a recovery restarts the
             * firmware's installed queues, and the step changes the lower table under one. */
            let Ok(_gate) = self.enter_kick_gate() else {
                return;
            };
            let mut pool = self.sksm_comp_graphs.lock();
            let held = self.sksm_comp_qids_held();
            match pool.shrink_step(Instant::now(), held) {
                ShrinkStep::Shrunk(_) => {}
                ShrinkStep::Wait(w) => break w,
            }
        };
        loop {
            if self.shutdown_done.load(Ordering::Acquire) || !self.is_healthy() {
                return;
            }
            let Ok(_gate) = self.enter_kick_gate() else {
                return;
            };
            let mut pool = self.sksm_render_graphs.lock();
            let held = u64::from(pool.in_use);
            match pool.graphs.shrink_step(Instant::now(), held) {
                ShrinkStep::Shrunk(_) => {}
                ShrinkStep::Wait(w) => {
                    if let Some(w) = w {
                        next = Some(next.map_or(w, |n| n.min(w)));
                    }
                    break;
                }
            }
        }
        if let Some(delay) = next {
            self.arm_sksm_idle_shrink(delay);
        }
    }

    /// Quarantine an undrained SKSM Render graph until it can be reclaimed, so its firmware
    /// `pb_slot` is never rebound to another VM and its DMA objects stay mapped. The render
    /// slot's `in_use` bit stays set until `reclaim_quarantined_sksm` returns it.
    pub(crate) fn quarantine_sksm_render_graph(
        &self,
        slot_id: u32,
        g: KBox<crate::queue::SksmRenderGraph>,
    ) {
        let mut q = self.quarantined_sksm_render.lock();
        match q.get_mut(slot_id as usize) {
            Some(slot @ None) => *slot = Some(g),
            _ => {
                /* Unreachable while slot ids are unique; never free memory firmware may use. */
                drop(q);
                pr_warn!(
                    "drm_aurora: render slot {} already quarantined, leaking graph\n",
                    slot_id
                );
                let _ = KBox::into_raw(g);
            }
        }
    }

    /// Quarantine an undrained SKSM Compute graph until it can be reclaimed, so its QID
    /// and DMA objects are never reused while firmware may still reference them.
    pub(crate) fn quarantine_sksm_comp_graph(&self, g: KBox<crate::queue::SksmComputeGraph>) {
        let idx = g.qid.wrapping_sub(32) as usize;
        let mut q = self.quarantined_sksm_comp.lock();
        match q.get_mut(idx) {
            Some(slot @ None) => *slot = Some(g),
            _ => {
                /* Unreachable while QIDs are unique; never free memory firmware may use. */
                drop(q);
                pr_warn!(
                    "drm_aurora: compute qid {} already quarantined, leaking graph\n",
                    g.qid
                );
                let _ = KBox::into_raw(g);
            }
        }
    }

    /// One non-blocking look at a Classic 27.2 `qstate` and completion stamp: returns
    /// `(ring_done, stamp_done)`, where `ring_done` means firmware has consumed and finished every
    /// ring entry (`DONE == READ == WRITE`) and `stamp_done` that the stamp reached `last_target`.
    fn classic_qstate_state(qs_cpu: *mut u8, stamp_cpu: *mut u8, last_target: u32) -> (bool, bool) {
        // SAFETY: `qs_cpu` covers 0x60 bytes of valid DMA memory; `stamp_cpu` (when non-null) covers 64 bytes.
        unsafe {
            shim::flush_inval_range(qs_cpu, 0x60);
            let dn = u32::from_le(core::ptr::read_volatile(qs_cpu.cast::<u32>()));
            let rd = u32::from_le(core::ptr::read_volatile(qs_cpu.add(0x30).cast::<u32>()));
            let wr = u32::from_le(core::ptr::read_volatile(qs_cpu.add(0x40).cast::<u32>()));
            let stamp_ok = if last_target == 0 || stamp_cpu.is_null() {
                true
            } else {
                shim::flush_inval_range(stamp_cpu, 64);
                let cur = u32::from_le(core::ptr::read_volatile(stamp_cpu.cast::<u32>()));
                cur.wrapping_sub(last_target) < 0x8000_0000
            };
            (dn == wr && rd == wr, stamp_ok)
        }
    }

    /// Wait up to 0.5 s for a Classic 27.2 `qstate` and completion stamp to drain. Returns true
    /// when drained, or when firmware is not running (nothing can still use the pipe); false
    /// means a job may still be running and the pipe must not be reused or its VM freed.
    pub(crate) fn drain_classic_qstate(
        &self,
        qs_cpu: *mut u8,
        stamp_cpu: *mut u8,
        last_target: u32,
    ) -> bool {
        if !self.spec.is_classic() || qs_cpu.is_null() {
            return true;
        }
        for _ in 0..CLASSIC_DRAIN_POLLS {
            if !self.is_healthy() {
                return true;
            }
            let (ring_done, stamp_done) =
                Self::classic_qstate_state(qs_cpu, stamp_cpu, last_target);
            if ring_done && stamp_done {
                return true;
            }
            fsleep(Delta::from_micros(CLASSIC_DRAIN_POLL_US));
        }
        !self.is_healthy()
    }

    /// Whether a quarantined Classic pipe can be reused (`classic_pipe_reclaimable` for each of
    /// its queues), given its last job's stamp target and the reset generation that job was
    /// submitted at. Firmware that is no longer running cannot use the pipe either.
    fn classic_quarantine_idle(
        &self,
        queues: &[(*mut u8, *mut u8)],
        last_target: u32,
        last_rgen: u64,
    ) -> bool {
        if !self.is_healthy() {
            return true;
        }
        let cur_rgen = self.reset_generation();
        queues.iter().all(|&(qs, stamp)| {
            let (ring_done, stamp_done) = Self::classic_qstate_state(qs, stamp, last_target);
            classic_pipe_reclaimable(ring_done, stamp_done, last_rgen, cur_rgen)
        })
    }

    /// Keep an undrained Classic compute pipe (and its QID) out of use and pin `vm` until
    /// `reclaim_quarantined_classic` finds it idle.
    pub(crate) fn quarantine_classic_comp_pipe(
        &self,
        pipe: KBox<ClassicCompPipe>,
        vm: Arc<crate::vm::Vm>,
        claim: Option<QuotaClaim>,
    ) {
        let mut q = self.quarantined_classic_comp.lock();
        match q.get_mut(pipe.qid as usize) {
            Some(slot @ None) => {
                *slot = Some(ClassicCompQuarantine {
                    pipe,
                    vm,
                    _claim: claim,
                })
            }
            _ => {
                /* Unreachable while QIDs are unique; never free memory firmware may use. */
                drop(q);
                pr_warn!(
                    "drm_aurora: classic compute pipe {} already quarantined, leaking it\n",
                    pipe.qid
                );
                /* The leaked pipe never returns to the pool, so it keeps counting too. */
                core::mem::forget(claim);
                let _ = KBox::into_raw(pipe);
                let _ = Arc::into_raw(vm);
            }
        }
    }

    /// Keep an undrained Classic render pair out of use (its `in_use` bit stays set) and pin
    /// `vm` until `reclaim_quarantined_classic` finds it idle.
    pub(crate) fn quarantine_classic_render_pipe(
        &self,
        pipe: KBox<ClassicRenderPipe>,
        vm: Arc<crate::vm::Vm>,
        claim: QuotaClaim,
    ) {
        let mut q = self.quarantined_classic_render.lock();
        match q.get_mut(pipe.pair_id as usize) {
            Some(slot @ None) => {
                *slot = Some(ClassicRenderQuarantine {
                    pipe,
                    vm,
                    _claim: Some(claim),
                })
            }
            _ => {
                /* Unreachable while pair ids are unique; never free memory firmware may use. */
                drop(q);
                pr_warn!(
                    "drm_aurora: classic render pair {} already quarantined, leaking it\n",
                    pipe.pair_id
                );
                /* The leaked pair never returns to the pool, so it keeps counting too. */
                core::mem::forget(claim);
                let _ = KBox::into_raw(pipe);
                let _ = Arc::into_raw(vm);
            }
        }
    }

    /// Return quarantined Classic pipes whose work has finished to their pools and release the
    /// VMs they pinned. Never call with a quarantine lock or the pipe pool locks held: dropping
    /// a VM may need them.
    pub(crate) fn reclaim_quarantined_classic(&self) {
        reclaim_ready(
            &self.quarantined_classic_comp,
            |e| {
                // SAFETY: offsets lie within `fw_scratch` (`CL_PIPE_SCRATCH_BYTES` = 0x5000).
                let qs = unsafe {
                    [(
                        e.pipe.fw_scratch.cpu.add(CL_QSTATE_OFF),
                        e.pipe.fw_scratch.cpu.add(CL_USER_STAMP_OFF),
                    )]
                };
                self.classic_quarantine_idle(&qs, e.pipe.last_target, e.pipe.last_rgen)
            },
            |e| {
                let ClassicCompQuarantine { pipe, vm, .. } = e;
                let qid = pipe.qid;
                self.return_classic_comp_pipe(pipe);
                self.free_qid(qid);
                drop(vm);
            },
        );
        reclaim_ready(
            &self.quarantined_classic_render,
            |e| {
                // SAFETY: offsets lie within `rgraph` (`CL_R_GRAPH_BYTES` = 0x9000).
                let qs = unsafe {
                    [
                        (
                            e.pipe.rgraph.cpu.add(CL_R_TA_QSTATE_OFF),
                            e.pipe.rgraph.cpu.add(CL_R_TA_USER_STAMP_OFF),
                        ),
                        (
                            e.pipe.rgraph.cpu.add(CL_R_FS_QSTATE_OFF),
                            e.pipe.rgraph.cpu.add(CL_R_FS_USER_STAMP_OFF),
                        ),
                    ]
                };
                self.classic_quarantine_idle(&qs, e.pipe.last_target, e.pipe.last_rgen)
            },
            |e| {
                let ClassicRenderQuarantine { pipe, vm, .. } = e;
                vm.release_quarantined_classic_render(pipe.pair_id);
                self.return_classic_render_pipe(pipe);
                drop(vm);
            },
        );
    }

    #[inline]
    pub(crate) fn sync_and_tlbi_fw(&self) {
        self.uat.sync_and_mirror();
    }

    pub(crate) fn unmap_lower_range(&self, va: u64, size: u64) {
        if va != 0 && size != 0 {
            self.uat.unmap_lower_fw_range(va, size);
        }
    }

    /// Unmap several context-0 lower-table ranges with one coalesced TLBI.
    pub(crate) fn unmap_lower_ranges(&self, ranges: &[(u64, u64)]) {
        if !ranges.is_empty() {
            self.uat.unmap_lower_fw_ranges(ranges);
        }
    }

    pub(crate) fn map_fw_pages(&self, pages: &[u64], gpu_accessible: bool) -> Result<u64> {
        let pte = if gpu_accessible {
            PTE_GPU_FW_SHARED_RW
        } else {
            PTE_FW_SHARED_RW
        };
        self.pool.map_pages(pages, pte)
    }

    #[inline]
    pub(crate) fn classic_sched_ctx_va(&self) -> u64 {
        self.classic_sched_ctx_va.load(Ordering::Acquire)
    }

    #[inline]
    pub(crate) fn classic_ta_activity_va(&self) -> u64 {
        let base = self.priv_gpu_va.load(Ordering::Acquire);
        if base != 0 {
            base + 0x2c004
        } else {
            0
        }
    }

    #[inline]
    pub(crate) fn classic_fs_activity_va(&self) -> u64 {
        let base = self.priv_gpu_va.load(Ordering::Acquire);
        if base != 0 {
            base + 0x2d008
        } else {
            0
        }
    }

    #[inline]
    pub(crate) fn classic_compute_activity_va(&self) -> u64 {
        let base = self.priv_gpu_va.load(Ordering::Acquire);
        if base != 0 {
            base + 0x2f000
        } else {
            0
        }
    }

    /// Allocate a Compute (or Classic) QID from `[floor .. limit)` so SKSM Compute QIDs
    /// never collide with Render TA/FS QIDs (`sksm_render_pair_qids`). On Classic, waits briefly
    /// if all 32 device-lifetime compute pipes are transiently held by concurrent multi-device
    /// clients.
    pub(crate) fn alloc_qid(&self) -> Result<u32> {
        let is_classic = self.spec.is_classic();
        if is_classic {
            self.reclaim_quarantined_classic();
        } else {
            self.reclaim_quarantined_sksm();
        }
        let floor: u32 = if is_classic { 0 } else { SKSM_COMP_QID_BASE };
        let limit: u32 = if is_classic {
            CLASSIC_COMP_MAX_PIPES as u32
        } else {
            SKSM_COMP_QID_BASE + SKSM_COMP_GRAPH_SLOTS as u32
        };
        let mut waited = 0u32;
        loop {
            {
                let mut g = self.qids.lock();
                for q in floor..limit {
                    let w = (q / 64) as usize;
                    let bit = 1u64 << (q % 64);
                    if (g.bitmap[w] & bit) == 0 {
                        g.bitmap[w] |= bit;
                        return Ok(q);
                    }
                }
            }
            if !is_classic || waited >= 250 || !self.is_healthy() {
                return Err(ENOSPC);
            }
            waited += 1;
            fsleep(Delta::from_millis(2));
        }
    }

    /// Allocate a dedicated SKSM Render `(ta_qid, fs_qid)` pair: the lowest free pair of
    /// `sksm_render_pair_qids` (`0, 1` first), so the first 16 render graphs keep `[0 .. 32)`.
    pub(crate) fn alloc_render_qid_pair(&self) -> Result<(u32, u32)> {
        let mut g = self.qids.lock();
        for pair in 0..SKSM_RENDER_GRAPH_SLOTS as u32 {
            let (ta, fs) = sksm_render_pair_qids(pair);
            /* `ta` is even, so both QIDs sit in the same bitmap word. */
            let w = (ta / 64) as usize;
            let mask = (1u64 << (ta % 64)) | (1u64 << (fs % 64));
            if (g.bitmap[w] & mask) == 0 {
                g.bitmap[w] |= mask;
                return Ok((ta, fs));
            }
        }
        Err(ENOSPC)
    }

    /// Read or advance the persistent monotonic 40-bit kick timestamp for `qid`.
    #[inline]
    pub(crate) fn qid_last_ts(&self, qid: u32) -> u64 {
        if qid < MAX_QIDS {
            self.qid_ts[qid as usize].load(Ordering::Acquire)
        } else {
            0
        }
    }

    #[inline]
    pub(crate) fn qid_next_ts(&self, qid: u32) -> (u64, u64) {
        if qid < MAX_QIDS {
            let prev = self.qid_ts[qid as usize].fetch_add(1, Ordering::AcqRel);
            (prev, prev + 1)
        } else {
            (0, 1)
        }
    }

    pub(crate) fn free_qid(&self, qid: u32) {
        if qid < MAX_QIDS {
            let mut g = self.qids.lock();
            g.bitmap[(qid / 64) as usize] &= !(1u64 << (qid % 64));
        }
    }

    pub(crate) fn register_slot(
        &self,
        ev: u32,
        slot: Arc<StampSlot>,
        user_stamp_cpu: usize,
        asid: u32,
        aux_qid: u32,
    ) {
        if ev < MAX_QIDS {
            self.slots.lock()[ev as usize] = Some(SlotEntry {
                slot,
                user_stamp_cpu,
                asid,
                aux_qid,
            });
        }
    }

    pub(crate) fn unregister_slot(&self, ev: u32) {
        if ev < MAX_QIDS {
            self.slots.lock()[ev as usize] = None;
        }
    }

    #[inline]
    pub(crate) fn is_healthy(&self) -> bool {
        self.healthy.load(Ordering::Acquire) && self.crashed.load(Ordering::Acquire) == 0
    }

    #[inline]
    pub(crate) fn fw_version(&self) -> (u32, u32, u32) {
        (self.profile.major, self.profile.minor, self.profile.patch)
    }

    #[inline]
    pub(crate) fn reset_generation(&self) -> u64 {
        self.reset_gen.load(Ordering::Acquire)
    }

    #[inline]
    pub(crate) fn completions_counter(&self) -> &AtomicU64 {
        &self.completions_total
    }

    pub(crate) fn abort_all_slots(&self, err: Error) {
        let mark_lost = err == EIO;
        let rgen = self.reset_generation();
        for i in 0..(MAX_QIDS as usize) {
            let slot = {
                let g = self.slots.lock();
                g[i].as_ref().map(|e| e.slot.clone())
            };
            if let Some(s) = slot {
                if mark_lost {
                    s.note_fault_hardirq(
                        kernel::uapi::drm_aurora_vm_status_code_DRM_AURORA_VM_STATUS_LOST,
                        0,
                        0,
                        0,
                        rgen,
                    );
                }
                s.abort_all(err);
            }
        }
    }

    fn halt_asc_cpu(&self) {
        if self.asc_base.is_null() || self.asc_size < (regs::ASC_CPU_STATUS + 4) as u64 {
            return;
        }
        /* Wait briefly for firmware to report CPU_STATUS_DOWN after idle/poweroff */
        for _ in 0..50 {
            // SAFETY: `ASC_CPU_STATUS` is within `asc_size`.
            let st = unsafe {
                core::ptr::read_volatile(self.asc_base.add(regs::ASC_CPU_STATUS).cast::<u32>())
            };
            if (st & regs::ASC_CPU_STATUS_DOWN) != 0 {
                break;
            }
            fsleep(Delta::from_micros(100));
        }
        /* Clear ASC_CPU_RUN twice from readback, matching RTKit sleep-stop sequence */
        // SAFETY: `ASC_CPU_CONTROL` is within `asc_size`.
        unsafe {
            let p = self.asc_base.add(regs::ASC_CPU_CONTROL).cast::<u32>();
            let v1 = core::ptr::read_volatile(p);
            core::ptr::write_volatile(p, v1 & !regs::ASC_CPU_RUN);
            let v2 = core::ptr::read_volatile(p);
            core::ptr::write_volatile(p, v2 & !regs::ASC_CPU_RUN);
        }
        shim::dsb_sy();
    }

    pub(crate) fn shutdown(&self) {
        if self.shutdown_done.swap(true, Ordering::AcqRel) {
            return;
        }
        let was_healthy = self.healthy.swap(false, Ordering::AcqRel);
        let work =
            self.classic_recovery_work.swap(0, Ordering::AcqRel) as usize as *mut shim::WorkCtx;
        shim::work_destroy(work);
        let tvb_work = self.sksm_tvb_work.swap(0, Ordering::AcqRel) as usize as *mut shim::WorkCtx;
        shim::work_destroy(tvb_work);
        /* A queue dropped later may arm the shrink again; it then finds `shutdown_done` set.
         * `Firmware`'s drop frees the work item. */
        shim::delayed_work_cancel(self.sksm_shrink_work());
        self.abort_all_slots(ENODEV);
        self.release_m5_gating_hold();

        let is_classic = self.spec.is_classic();
        let pri = self.rtk_pri.swap(0, Ordering::AcqRel) as *mut bindings::apple_rtkit;
        let sec = self.rtk_sec.swap(0, Ordering::AcqRel) as *mut bindings::apple_rtkit;

        /* Phase A: Quiesce primary (GFX) FIRST, then secondary (GFX1).
         * On dual-ASC SKSM chips (G17P/M5), GFX depends on GFX1 during IOP idle. */
        if !pri.is_null() && is_classic && was_healthy {
            /* Release boot-time IDLE_POWER_OFF(0) hold before idling/halting ASC
             * so Classic 27.2 GPU rails quiesce cleanly before ps_gfx power-gates. */
            let devctl = {
                let guard = self.init_store.lock();
                guard
                    .as_ref()
                    .map(|o| (o.data.pri_ctrl_state, o.data.pri_devctl_ring))
            };
            if let Some((ctrl_state, devctl_ring)) = devctl {
                let _ = self.submit_classic_devctl_rec(
                    pri,
                    ctrl_state,
                    devctl_ring,
                    abi::DEVCTL_IDLE_POWER_OFF,
                    1,
                );
            }
        }
        if was_healthy {
            if is_classic {
                if !pri.is_null() {
                    // SAFETY: `pri` was created by `apple_rtkit_init`.
                    unsafe {
                        if bindings::apple_rtkit_idle(pri) != 0 {
                            let _ = bindings::apple_rtkit_poweroff(pri);
                        }
                    }
                }
                if !sec.is_null() {
                    // SAFETY: `sec` was created by `apple_rtkit_init`.
                    unsafe {
                        if bindings::apple_rtkit_idle(sec) != 0 {
                            let _ = bindings::apple_rtkit_poweroff(sec);
                        }
                    }
                }
            } else {
                /* SKSM (G17P / M5): park Secondary FIRST, then Primary via clean shutdown
                 * so dual-ASC firmware quiesces cleanly before ASC CPUs stop and reprobe works. */
                if !sec.is_null() {
                    // SAFETY: `sec` was created by `apple_rtkit_init`.
                    unsafe {
                        if bindings::apple_rtkit_shutdown(sec) != 0 {
                            let _ = bindings::apple_rtkit_idle(sec);
                        }
                    }
                }
                if !pri.is_null() {
                    // SAFETY: `pri` was created by `apple_rtkit_init`.
                    unsafe {
                        if bindings::apple_rtkit_shutdown(pri) != 0 {
                            let _ = bindings::apple_rtkit_idle(pri);
                        }
                    }
                }
            }
        }

        /* Phase B: Mask mailbox RX and stop ASC CPUs (Secondary then Primary on SKSM). */
        if !sec.is_null() {
            // SAFETY: `sec` is valid until `apple_rtkit_free`.
            unsafe { bindings::apple_rtkit_set_recv_enabled(sec, false) };
            let _ = shim::mbox_stop_cpu(self.mbox_sec);
        } else {
            let _ = shim::mbox_stop_cpu(self.mbox_sec);
        }

        if !pri.is_null() {
            // SAFETY: `pri` is valid until `apple_rtkit_free`.
            unsafe { bindings::apple_rtkit_set_recv_enabled(pri, false) };
            if !shim::mbox_stop_cpu(self.mbox_pri) {
                self.halt_asc_cpu();
            }
            if !is_classic
                && !self.spec.is_m5_family()
                && !self.sgx_base.is_null()
                && self.sgx_size > (regs::SGX_G17_GATING_CTRL + 4) as u64
            {
                // SAFETY: bounds checked above.
                unsafe {
                    let p = self.sgx_base.add(regs::SGX_G17_GATING_CTRL).cast::<u32>();
                    let v = core::ptr::read_volatile(p);
                    core::ptr::write_volatile(p, v | 0x4);
                    let _ = core::ptr::read_volatile(p);
                }
            }
        } else if !shim::mbox_stop_cpu(self.mbox_pri) {
            self.halt_asc_cpu();
        }

        /* Disable G17 GPU-to-fabric bridge AFTER both ASC CPUs stop and BEFORE
         * apple_rtkit_free releases mailbox power references (required for M5 reprobe). */
        if !is_classic
            && self.spec.has_flag(CHIP_F_FABRIC_BRIDGE)
            && !self.sgx_base.is_null()
            && self.sgx_size > (regs::SGX_G17_BRIDGE_CTRL_1 + 4) as u64
        {
            for off in [regs::SGX_G17_BRIDGE_CTRL_0, regs::SGX_G17_BRIDGE_CTRL_1] {
                // SAFETY: bounds checked above.
                unsafe {
                    let p = self.sgx_base.add(off).cast::<u32>();
                    let v = core::ptr::read_volatile(p);
                    core::ptr::write_volatile(p, v & !1);
                }
            }
            shim::dsb_sy();
        }

        if !sec.is_null() {
            // SAFETY: `sec` is idle and its ASC CPU is stopped.
            unsafe { bindings::apple_rtkit_free(sec) };
        }
        let csec = self.cookie_sec.swap(0, Ordering::AcqRel) as *mut RtkitCookie;
        if !csec.is_null() {
            // SAFETY: reclaim `KBox<RtkitCookie>` after `apple_rtkit_free`.
            let _ = unsafe { KBox::from_raw(csec) };
        }

        if !pri.is_null() {
            // SAFETY: `pri` is idle and its ASC CPU is stopped.
            unsafe { bindings::apple_rtkit_free(pri) };
        }
        let cpri = self.cookie_pri.swap(0, Ordering::AcqRel) as *mut RtkitCookie;
        if !cpri.is_null() {
            // SAFETY: reclaim `KBox<RtkitCookie>` after `apple_rtkit_free`.
            let _ = unsafe { KBox::from_raw(cpri) };
        }
        for slot in self.sksm_pblock_cpu.iter() {
            slot.store(0, Ordering::Release);
        }
        self.sksm_comp_graphs.lock().clear();
        {
            let mut rg = self.sksm_render_graphs.lock();
            rg.graphs.clear();
            rg.in_use = 0;
        }
        {
            let comp = core::mem::replace(
                &mut *self.quarantined_sksm_comp.lock(),
                [const { None }; SKSM_COMP_GRAPH_SLOTS],
            );
            drop(comp);
            let rend = core::mem::replace(
                &mut *self.quarantined_sksm_render.lock(),
                [const { None }; SKSM_RENDER_GRAPH_SLOTS],
            );
            drop(rend);
        }
        {
            /* Firmware is stopped: nothing can still run in a quarantined pipe. */
            let comp = core::mem::replace(
                &mut *self.quarantined_classic_comp.lock(),
                [const { None }; CLASSIC_COMP_MAX_PIPES],
            );
            drop(comp);
            let rend = core::mem::replace(
                &mut *self.quarantined_classic_render.lock(),
                [const { None }; CLASSIC_RENDER_MAX_PAIRS],
            );
            drop(rend);
        }
        {
            let mut cp = self.classic_comp_pipes.lock();
            for slot in cp.iter_mut() {
                let _ = slot.take();
            }
        }
        {
            let mut rp = self.classic_render_pipes.lock();
            for slot in rp.pipes.iter_mut() {
                let _ = slot.take();
            }
            rp.in_use = 0;
        }
        self.sec_event_state_ptr.store(0, Ordering::Release);
        self.sec_event_ring_ptr.store(0, Ordering::Release);
        {
            let mut tr = self.classic_engine_track.lock();
            tr.active_comps.clear();
            tr.active_renders.clear();
            tr.pub_comps.clear();
            tr.pub_renders.clear();
        }
        let _ = self.classic_comp_pool.lock().take();
    }
}

#[pinned_drop]
impl PinnedDrop for Firmware {
    fn drop(self: Pin<&mut Self>) {
        self.shutdown();
        /* No queue is left to arm the idle shrink: free its work item. */
        let sw = self.sksm_shrink_work.swap(0, Ordering::AcqRel);
        shim::delayed_work_destroy(sw as usize as *mut shim::DelayedWorkCtx);
    }
}
