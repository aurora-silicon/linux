// SPDX-License-Identifier: GPL-2.0-only

//! Firmware memory pool, RTKit dual-ASC / Classic 27.2 boot runtime,
//! direct lockless doorbell submission, and hard-IRQ event retirement.

use core::ffi::c_void;
use core::sync::atomic::{AtomicBool, AtomicI32, AtomicU32, AtomicU64, Ordering};
use kernel::bindings;
use kernel::dma_fence::{Fence, RawDmaFence};
use kernel::error::to_result;
use kernel::prelude::*;
use kernel::sync::aref::ARef;
use kernel::sync::{new_mutex, new_spinlock_irq, Arc, Mutex, SpinLockIrq};
use kernel::time::{delay::fsleep, Delta, Instant, Monotonic};

use crate::abi::{
    self, put_u32, put_u64, AbiProfile, FwDevctlRec, FwEventRecord, FwRingState, SksmWorkSlot,
};
use crate::admission::{Admission, Job, Ticket};
use crate::chip::{
    ChipSpec, HostBlockMode, OppTable, Topology, UatMode, CHIP_F_AXI2AF, CHIP_F_DUAL_ASC,
    CHIP_F_FABRIC_BRIDGE, CHIP_F_IDLE_POWER_OFF, CHIP_F_M5_FW_PREP,
    CHIP_F_RENDER_BESIDE_LONG_COMPUTE, CHIP_F_SKSM_AWAIT_ACK, CLASSIC_HANDOFF_POWERED, MAX_QIDS,
    PAGE_SIZE,
};
use crate::fence::StampSlot;
use crate::file::QuotaClaim;
use crate::initdata::{self, FwBuf, InitData};
use crate::power::{self, Governor};
use crate::qos::{QosOwner, SksmQos};
use crate::regs;
use crate::shim::{self, AppleMbox, IoRegion};
use crate::t6040_v26b123 as v26;
use crate::target::{
    target_arena_end, target_arena_start, tvb, VaArena, G17P_POOL_WINDOW, M5_POOL_ARENA_START,
};
use crate::uat::{
    Uat, PTE_FW_CACHED_RW, PTE_FW_MMIO_RO, PTE_FW_MMIO_RW, PTE_FW_SHARED_RW, PTE_GPU_FW_SHARED_RW,
    PTE_GPU_SHARED_RW,
};

const FW_ADDR_LOW44_MASK: u64 = 0x0000_0fff_ffff_ffff;
const CLASSIC_DOORBELL_PREFIX: u64 = 0x0083_0000_0000_0000;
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

/// How long a kick waits for a Classic pass slot's last stamps once its fence ended:
/// `CLASSIC_DRAIN_POLLS` polls `CLASSIC_DRAIN_POLL_US` apart (0.5 s). A VM waiting for its
/// quarantined render pair to be reclaimed polls at the same interval.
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
    /// The pair's renders run on its VM's SCS-capable render allocator
    /// (`Vm::ensure_classic_scs_render`), not its own: a render of the other kind waits for the
    /// pair to drain and starts a new InitBM epoch, as stock never lets a base and an SCS render
    /// share an active UMA descriptor slot (`reusable_mode`, g16/pools.rs:1098-1108).
    pub(crate) scs_mode: bool,
    /// What firmware's UMA manager table names for the pair's slot of an SCS allocator
    /// (`ScsBinding::bind`).
    pub(crate) scs_bound: ScsBinding,
}

pub(crate) const CLASSIC_RENDER_MAX_PAIRS: usize = 20;
pub(crate) const CLASSIC_COMP_MAX_PIPES: usize = 32;
/// First SKSM compute QID.
pub(crate) const SKSM_COMP_QID_BASE: u32 = 32;
/// SKSM compute graphs, one per compute QID in `[32 .. 64)`.
pub(crate) const SKSM_COMP_GRAPH_SLOTS: usize = 32;

/// The scheduler pages of killed SKSM contexts, each with the QIDs whose queue records named it.
///
/// Firmware keeps a QID it killed (`ContextKill`) killed until a queue configuration binds it to
/// a scheduler page other than the one it has for it: until then each command of the QID is
/// retired unexecuted, with its stamp and a zero-length record (stock
/// g17/queue/compute.rs:2497-2507 `recycle_killed`). A killed context's objects would go back to
/// the firmware VA allocator, which hands a request the last freed VA of its size, so a QID's next
/// owner got the killed scheduler page's address back, and every job of every later client on
/// the QID "completed" without running. The killed page stays here, allocated, so the next
/// owner's page differs; it goes once firmware consumed a configuration binding each of its QIDs
/// elsewhere (`release`). Firmware's QoS rows of those QIDs name the page until then, too.
pub(crate) struct KilledSchedPages {
    pages: KVec<(u128, FwObj)>,
}

impl KilledSchedPages {
    pub(crate) const fn new() -> Self {
        Self { pages: KVec::new() }
    }

    /// Keep `page`, the scheduler page of a killed context whose queue records named `qids`. If
    /// even the small record cannot be allocated, the page is never freed: it must not be reused.
    pub(crate) fn park(&mut self, qids: u128, page: FwObj) {
        if self.pages.reserve(1, GFP_KERNEL).is_err() {
            core::mem::forget(page);
            return;
        }
        if let Err(e) = self.pages.push_within_capacity((qids, page)) {
            core::mem::forget(e);
        }
    }

    /// `qid` is bound to another scheduler page and firmware has seen it: no parked page holds it
    /// any more.
    pub(crate) fn release(&mut self, qid: u32) {
        if qid < u128::BITS {
            for (qids, _) in self.pages.iter_mut() {
                *qids &= !(1u128 << qid);
            }
        }
    }

    /// A parked page no QID holds any more, for the caller to drop outside the lock.
    pub(crate) fn take_released(&mut self) -> Option<FwObj> {
        let i = self.pages.iter().position(|(qids, _)| *qids == 0)?;
        Some(self.pages.swap_remove(i).1)
    }

    /// Whether `va` is a parked page's.
    pub(crate) fn holds_va(&self, va: u64) -> bool {
        self.pages.iter().any(|(_, p)| p.gpu_va == va)
    }

    /// Bit `qid` set for every QID firmware may still have killed.
    pub(crate) fn killed_mask(&self) -> u128 {
        self.pages.iter().fold(0, |m, (qids, _)| m | qids)
    }
}

/// The QIDs to keep from a new owner while others are free: on G17P, those firmware may still
/// have killed (`KilledSchedPages`). Its first command there retires unexecuted (ENODATA, as in
/// stock), since G17P binds the new scheduler page only with that command; M5 installs it first.
/// A killed QID goes to a new owner only when no other is free.
pub(crate) fn avoid_mask(killed: u128, is_m5: bool) -> u128 {
    if is_m5 {
        0
    } else {
        killed
    }
}

/// The first QID of `candidates` that `bitmap` shows free, preferring one outside `avoid`.
pub(crate) fn pick_qid(
    bitmap: &[u64; 2],
    candidates: impl Iterator<Item = u32> + Clone,
    avoid: u128,
) -> Option<u32> {
    let free = |q: u32| bitmap[(q / 64) as usize] & (1u64 << (q % 64)) == 0;
    let mut all = candidates.clone();
    let mut clean = candidates;
    clean
        .find(|&q| free(q) && avoid & (1u128 << q) == 0)
        .or_else(|| all.find(|&q| free(q)))
}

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
    /* The scrub worker tries compute slots as bits 0..32 and render slots as 32..64. */
    assert!(SKSM_COMP_GRAPH_SLOTS <= 32 && SKSM_RENDER_GRAPH_SLOTS <= 32);
};

/// The SKSM render pool slot a checkout takes, given the slots in use, those holding a warm pooled
/// graph whose bulk may go to the next VM as it is (`warm`) and those holding any pooled graph
/// (also one shrunk to its retained set by the idle shrink, or with a bulk the scrub worker has
/// not finished): the lowest free slot holding a warm graph, so a queue gets one whenever the
/// pool has one; else the lowest free slot holding another pooled graph, whose bulk is then made
/// anew; else the lowest free slot, where a graph is created. `None` when every slot is in use.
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

/// How long an M5 GPU runs nothing before the host releases its core gating hold, ms: stock's
/// `IDLE_HOLD_NS` (g17/power.rs:9), after which its idle check releases the hold.
const M5_GATING_IDLE_MS: u32 = 16;

/// A pooled SKSM graph as the idle shrink sees it: its retained set, which stays allocated for its
/// QID or render pair for the device's lifetime, and its bulk, which the shrink frees and the next
/// checkout re-creates (`SksmComputeGraph`, `SksmRenderGraph`).
pub(crate) trait PooledGraph {
    /// The graph holds its bulk.
    fn warm(&self) -> bool;
    /// The ASID its queue records still name for firmware (its last owner's), 0 for none.
    fn named_asid(&self) -> u32 {
        0
    }
    /// Firmware has finished with the graph (`is_drained`).
    fn firmware_done(&self) -> bool;
    /// Free the bulk and keep the retained set. Never allocates.
    fn shrink(&mut self);
    /// The graph holds a bulk that may go to the next VM as it is (`crate::queue::BulkScrub`).
    fn ready(&self) -> bool {
        self.warm()
    }
    /// The graph holds a bulk a VM may have written, which the scrub worker has not started on
    /// (`crate::queue::BulkScrub`).
    fn scrub_pending(&self) -> bool {
        false
    }
    /// Start the scrub of that bulk: the job zeroes it through its own references to its BOs,
    /// outside the pool lock (`Firmware::run_sksm_scrub`).
    fn begin_scrub(&mut self) -> Option<crate::queue::BulkScrubJob> {
        None
    }
    /// The scrub of generation `gen` ended, having zeroed everything (`ok`) or not.
    fn finish_scrub(&mut self, _gen: u32, _ok: bool) {}
}

impl<T: PooledGraph> PooledGraph for KBox<T> {
    fn warm(&self) -> bool {
        (**self).warm()
    }
    fn named_asid(&self) -> u32 {
        (**self).named_asid()
    }
    fn firmware_done(&self) -> bool {
        (**self).firmware_done()
    }
    fn shrink(&mut self) {
        (**self).shrink()
    }
    fn ready(&self) -> bool {
        (**self).ready()
    }
    fn scrub_pending(&self) -> bool {
        (**self).scrub_pending()
    }
    fn begin_scrub(&mut self) -> Option<crate::queue::BulkScrubJob> {
        (**self).begin_scrub()
    }
    fn finish_scrub(&mut self, gen: u32, ok: bool) {
        (**self).finish_scrub(gen, ok)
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

    /// The slots holding a graph whose bulk may go to the next VM as it is.
    pub(crate) fn ready(&self) -> u64 {
        self.slots_where(PooledGraph::ready)
    }

    /// The slots holding a graph whose bulk the scrub worker has to zero.
    pub(crate) fn scrub_pending(&self) -> u64 {
        self.slots_where(PooledGraph::scrub_pending)
    }

    /// The ASIDs (below 64) the queue records of the graphs here still name.
    pub(crate) fn named_asids(&self) -> u64 {
        self.slots
            .iter()
            .flatten()
            .map(|e| e.graph.named_asid())
            .filter(|&a| a != 0 && a < u64::BITS)
            .fold(0, |m, a| m | (1u64 << a))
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

    /// Start the scrub of the lowest slot not in `skip` whose graph has one to start
    /// (`PooledGraph::begin_scrub`): the slot and the job, which runs outside the pool lock.
    pub(crate) fn begin_scrub(&mut self, skip: u64) -> Option<(usize, crate::queue::BulkScrubJob)> {
        for (i, slot) in self.slots.iter_mut().enumerate() {
            if skip & (1u64 << i) != 0 {
                continue;
            }
            if let Some(job) = slot.as_mut().and_then(|e| e.graph.begin_scrub()) {
                return Some((i, job));
            }
        }
        None
    }

    /// The scrub of generation `gen` begun for slot `i` ended (`PooledGraph::finish_scrub`). A
    /// graph a checkout took meanwhile is not here, and one it gave back since has another bulk.
    pub(crate) fn finish_scrub(&mut self, i: usize, gen: u32, ok: bool) {
        if let Some(e) = self.slots.get_mut(i).and_then(Option::as_mut) {
            e.graph.finish_scrub(gen, ok);
        }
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

/// The SKSM graphs in the quarantine that firmware's progress may let go: every one but those
/// kept until firmware stops (`held_until_stop`), counted as each enters and leaves it. While any
/// is there, each event pass queues the event work, which sweeps the quarantine
/// (`Firmware::reclaim_quarantined_sksm`). The sweep is where a quarantined graph goes back to its
/// pool, with its FreeListRelease round trip, as stock recycles a killed or quarantined queue on
/// its event worker's housekeeping pass (`service_compute_pools`, g17/runtime/events.rs:848,
/// g17/runtime.rs:5252-5269), never in a client's checkout. A checkout takes a free slot as the
/// pool is, and is refused when none is, as stock refuses a queue whose render pairs do not fit
/// (`try_reserve_queue_reclaiming`, g17/queue/admission.rs:1357-1390).
pub(crate) struct QuarantineWaiting(AtomicU32);

impl QuarantineWaiting {
    pub(crate) const fn new() -> Self {
        Self(AtomicU32::new(0))
    }

    /// A graph entered the quarantine.
    pub(crate) fn entered(&self, held_until_stop: bool) {
        if !held_until_stop {
            self.0.fetch_add(1, Ordering::Relaxed);
        }
    }

    /// A graph left the quarantine, as it entered it (`held_until_stop` is set only outside it).
    pub(crate) fn left(&self, held_until_stop: bool) {
        if !held_until_stop {
            self.0.fetch_sub(1, Ordering::Relaxed);
        }
    }

    /// Whether an event pass queues the sweep. A hint: a graph entering as the pass reads it
    /// waits for the next pass.
    pub(crate) fn sweep_due(&self) -> bool {
        self.0.load(Ordering::Relaxed) != 0
    }

    /// Firmware stopped and the quarantine was emptied.
    pub(crate) fn clear(&self) {
        self.0.store(0, Ordering::Relaxed);
    }
}

/// A failed context's ContextKill held while other contexts' compute runs goes beside it after
/// this long (stock `KILL_WAIT_LIMIT_NS`, g17/runtime/compute_exit.rs:26-29).
const SKSM_KILL_WAIT_LIMIT_NS: u64 = 5_000_000_000;
/// At most one kill goes beside other contexts' compute per this interval (stock
/// `PRESSED_KILL_INTERVAL_NS`, g17/runtime/compute_exit.rs:44).
const SKSM_KILL_BESIDE_INTERVAL_NS: u64 = 250_000_000;
/// M5: a held kill of a context whose compute did not fail goes this long after it was held
/// (stock `RECOVERY_WAIT_MS`, g17/timeout.rs:28-29: two-second polls for the allowance, the four
/// execution renewals and the eight deferrals).
const SKSM_KILL_RECOVERY_WAIT_NS: u64 = 26_000_000_000;

/// When a closed context's ContextKill is published (`sksm_kill_now`).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum KillNow {
    Now,
    /// Beside other contexts' compute, once held `SKSM_KILL_WAIT_LIMIT_NS` or while GPU memory
    /// is pressed: it takes the interval's token.
    Beside,
    Hold,
}

/// Whether a closed context's ContextKill is published now, as stock decides a compute exit's
/// kill (`publish_compute_exit`, `foreign_compute_running`, `kill_unsafe`, `kill_beside`,
/// g17/runtime/compute_exit.rs:85-97, 320-372, 690-779). A kill while other contexts' commands
/// run makes firmware restart the GPU, and repeated ones crash it: stock saw `agx_scheduler`
/// crash on the M4 Pro after kills published beside work a restart had resumed
/// (g17/queue/compute/exit.rs:154-158). So:
/// - the kill of a context whose compute `failed`, whose held commands never retire, waits only
///   while another context's compute runs (`foreign_compute`), and goes beside it once it was
///   held `SKSM_KILL_WAIT_LIMIT_NS` (`held_ns`), one per `SKSM_KILL_BESIDE_INTERVAL_NS`
///   (`token`); on M5 it goes at once;
/// - any other kill waits while another context's render or compute is in flight; on M5 at
///   most `SKSM_KILL_RECOVERY_WAIT_NS`;
/// - either goes at once on a GPU that retired nothing for five seconds (`stalled`).
///
/// A failed context's kill also goes beside other contexts' compute at once while GPU memory is
/// `pressed` (`gem::Ledger::pressed`), as stock's does (`kill_beside`), one per interval too:
/// what the killed context holds is freed only after its kill.
#[allow(clippy::too_many_arguments)]
pub(crate) fn sksm_kill_now(
    m5: bool,
    failed: bool,
    foreign_compute: bool,
    foreign_render: bool,
    stalled: bool,
    held_ns: u64,
    token: bool,
    pressed: bool,
) -> KillNow {
    if stalled {
        return KillNow::Now;
    }
    if failed {
        if m5 || !foreign_compute {
            KillNow::Now
        } else if token && (pressed || held_ns >= SKSM_KILL_WAIT_LIMIT_NS) {
            KillNow::Beside
        } else {
            KillNow::Hold
        }
    } else if (m5 && held_ns >= SKSM_KILL_RECOVERY_WAIT_NS) || !(foreign_compute || foreign_render)
    {
        KillNow::Now
    } else {
        KillNow::Hold
    }
}

/// A closed context's ContextKill held for a moment without other contexts' work
/// (`Firmware::kill_or_hold`). It keeps the context, and with it the scheduler page the kill
/// names, until the kill is published.
struct HeldKill {
    ctx: Arc<crate::queue::SksmContext>,
    cookie: u64,
    failed: bool,
    since: u64,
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
    pipes: [Option<KBox<ClassicRenderPipe>>; CLASSIC_RENDER_MAX_PAIRS],
}

/// A Classic render pair as a lease sees it (`classic_pair_pick`).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum PairLease {
    /// Checked out: leased, or being zeroed (`Firmware::run_classic_scrub`).
    Taken,
    /// Free with no pool yet (never used, or its pool was never made): the pool is made at the
    /// lease, from fresh pages.
    New,
    /// Free; its pool holds the data of the VM of this uid (0: none, zeroed).
    Owned(u64),
}

/// How a lease sees a free pair whose pool's owner is `pool_owner` (`None`: no pipe, or no pool
/// yet).
pub(crate) const fn pair_lease(pool_owner: Option<u64>) -> PairLease {
    match pool_owner {
        Some(o) => PairLease::Owned(o),
        None => PairLease::New,
    }
}

/// The free pair the VM of `uid` leases first, with nothing to zero: one whose pool holds no VM's
/// data, or `uid`'s own, which the lease only maps (on the backlog worker: a KICK never leases,
/// `Vm::ensure_classic_render_ready`).
pub(crate) fn classic_pair_ready(pairs: &[PairLease], uid: u64) -> Option<usize> {
    pairs
        .iter()
        .position(|p| matches!(*p, PairLease::Owned(o) if o == 0 || o == uid))
}

/// The free pair a lease by the VM of `uid` takes, and whether it must be zeroed before it is
/// mapped: first a pair whose pool holds no VM's data, or `uid`'s own, which the lease only maps
/// (`classic_pair_ready`); else the lowest free pair, a new one or one holding another VM's data,
/// which the lease zeroes before it maps anything (`Vm::ensure_classic_render_ready`). A pair the
/// scrub worker holds is taken: a lease never sees a pair whose zeroing has not finished.
pub(crate) fn classic_pair_pick(pairs: &[PairLease], uid: u64) -> Option<(usize, bool)> {
    if let Some(i) = classic_pair_ready(pairs, uid) {
        return Some((i, false));
    }
    pairs
        .iter()
        .position(|p| *p != PairLease::Taken)
        .map(|i| (i, matches!(pairs[i], PairLease::Owned(_))))
}

#[derive(Copy, Clone, Default, PartialEq, Eq)]
pub(crate) struct TvbGrowReq {
    /// Binding observed at IRQ ingress. Never sent on the wire.
    pub(crate) token: u64,
    pub(crate) vm_slot: i32,
    pub(crate) buffer_slot: u32,
    pub(crate) counter: u32,
    pub(crate) subpipe: u32,
    pub(crate) halt_count: u64,
}

impl TvbGrowReq {
    pub(crate) fn current(self, healthy: bool, generation: u64) -> bool {
        healthy && self.halt_count == generation
    }

    pub(crate) fn matches(self, token: u64, asid: u32) -> bool {
        self.token != 0
            && self.token == token
            && self.subpipe < 64
            && asid != 0
            && (self.vm_slot == -1 || self.vm_slot as u32 == asid)
    }

    pub(crate) fn reply(self, r: &mut [u8], grew: bool) {
        put_u32(r, 0x00, abi::DEVCTL_TVB_GROW_REPLY);
        put_u32(r, 0x04, u32::from(grew));
        put_u32(r, 0x08, self.buffer_slot);
        put_u32(r, 0x0c, self.vm_slot as u32);
        put_u32(r, 0x10, self.counter);
        put_u32(r, 0x14, self.subpipe);
        put_u64(r, 0x18, self.halt_count);
    }
}

pub(crate) struct TvbGrowQueue {
    owners: [Option<tvb::Owner>; SKSM_RENDER_GRAPH_SLOTS],
    ring: [TvbGrowReq; 32],
    head: usize,
    tail: usize,
    blocked: bool,
}

impl TvbGrowQueue {
    pub(crate) fn new() -> Self {
        Self {
            owners: [const { None }; SKSM_RENDER_GRAPH_SLOTS],
            ring: [TvbGrowReq::default(); 32],
            blocked: false,
            head: 0,
            tail: 0,
        }
    }

    pub(crate) fn owner(&self, req: TvbGrowReq) -> Option<&tvb::Owner> {
        self.owners[tvb::pair(req.buffer_slot)?]
            .as_ref()
            .filter(|o| {
                req.matches(o.token, o.asid)
                    && o.vm.asid() == o.asid
                    && o.vm.asid_generation() == o.generation
            })
    }

    /// Leave the active record at the tail until its reply is posted. Like stock,
    /// coalesce duplicate requests from either ASC, including the one being serviced.
    pub(crate) fn enqueue(&mut self, mut req: TvbGrowReq) -> bool {
        req.token = tvb::pair(req.buffer_slot)
            .and_then(|i| self.owners[i].as_ref())
            .map_or(0, |o| o.token);
        let mut i = self.tail;
        while i != self.head {
            if self.ring[i] == req {
                return true;
            }
            i = (i + 1) % self.ring.len();
        }
        let next = (self.head + 1) % self.ring.len();
        if next == self.tail {
            self.blocked = true;
            return false;
        }
        self.ring[self.head] = req;
        self.head = next;
        true
    }

    /// Whether the consumer must resume an event ring previously left full.
    pub(crate) fn finish(&mut self) -> bool {
        self.tail = (self.tail + 1) % self.ring.len();
        core::mem::take(&mut self.blocked)
    }
}

/// A `ChannelErrorAck` to post (stock g17/fw/channels.rs): the engine, the queue record the
/// firmware runs it from, and the stamp the event named.
#[derive(Copy, Clone, Default, PartialEq, Eq)]
struct ChannelAck {
    engine: u32,
    queue_va: u64,
    stamp: u32,
}

/// A queued `ChannelAck` and, once posted, the DevCtl producer after its record: it stays
/// queued until firmware consumed it (stock grow.rs `ChannelAck::cursor`).
#[derive(Copy, Clone, Default)]
struct ChannelAckEntry {
    ack: ChannelAck,
    /// The QID the channel error named: its queue stays out of reuse until firmware consumed
    /// the ack (`channel_ack_pending`).
    qid: u32,
    cursor: Option<u32>,
    /// A post was refused and logged; later refusals of this ack are not logged again.
    refused: bool,
}

/// Channel errors (M5 event 7) not yet consumed by firmware, oldest first. Nothing is dropped:
/// an ack the full ring cannot take waits in `overflow`, one per QID (`1 << 63 | engine << 32
/// | stamp`, 0 for none), until there is room.
struct ChannelAcks {
    ring: [ChannelAckEntry; CHANNEL_ACK_RING],
    head: usize,
    tail: usize,
    overflow: [u64; MAX_QIDS as usize],
    /// Timer count when firmware last consumed an ack, while the GPU cores have not been seen
    /// off since (`report_cores_after_ack`); 0 when nothing is to be reported.
    consumed_at: u64,
    /// The next "still on" report, in seconds after `consumed_at`.
    next_report_s: u64,
}

const CHANNEL_ACK_RING: usize = 32;
/// Retry period for acks not yet posted or not yet consumed.
const CHANNEL_ACK_RETRY_MS: u32 = 10;
/// How long, and how often, the cores are checked after the last ack was consumed.
const CHANNEL_ACK_IDLE_POLL_MS: u32 = 1000;
const CHANNEL_ACK_IDLE_LIMIT_S: u64 = 600;

struct SksmRenderGraphPool {
    in_use: u32,
    graphs: IdlePool<KBox<crate::queue::SksmRenderGraph>, SKSM_RENDER_GRAPH_SLOTS>,
}

/// Device-wide Classic 27.2 cross-VM engine activity tracker:
/// atomically prevents cross-VM Compute/Render overlap and shared Compute `uma_slot=1` contention
/// while preserving full cross-VM Render parallelism across distinct pairs, except for renders
/// with mesh shading, which never overlap another VM's render (stock g16/engine.rs:203-213).
pub(crate) struct ClassicEngineTrack {
    active_comps: KVec<(u32, Fence)>,
    /// Per-flight timing metadata for active Classic computes, used to separate same-VM renders
    /// from long compute dispatches where `!CHIP_F_RENDER_BESIDE_LONG_COMPUTE` (linux#5575/#5589).
    comp_timing: KVec<ClassicCompTiming>,
    /// The computes of `active_comps` that run ray-tracing work (`classic_begin_compute`).
    active_rt: KVec<(u32, Fence)>,
    /// The VMs of ray-tracing computes being published.
    pub_rt: KVec<u32>,
    /// The VMs of known-long computes (`classic_sends_long_compute`) currently being published.
    pub_long_comps: KVec<u32>,
    /// Until then (`fence::now_ns`), other ready work goes ahead of known-long compute after one
    /// retires (`CLASSIC_LONG_COMPUTE_GAP_NS`).
    long_compute_gap_ns: u64,
    /// Each VM's newest render, and its newest render with mesh shading.
    active_renders: KVec<(u32, Fence)>,
    active_mesh: KVec<(u32, Fence)>,
    pub_comps: KVec<u32>,
    /// The VMs of renders being published, and of those with mesh shading.
    pub_renders: KVec<u32>,
    pub_mesh: KVec<u32>,
    /// Queues whose commands other VMs' work keeps out, by priority (`ClassicTurn`).
    waiting: KVec<ClassicWaiter>,
    /// The render in flight that initializes its pair's parameter buffer (`InitBM`): nothing is
    /// published behind it until it retires (`initbm_blocker`).
    initbm: Option<Fence>,
    /// The queue whose render priming its pair's parameter buffer waits for the engine to drain,
    /// and the fence it waits for: no other queue publishes meanwhile (`drain_holder`).
    drain_for: Option<ClassicWaiter>,
}

/// Per-flight timing record for an active Classic compute command.
struct ClassicCompTiming {
    vm_id: u32,
    fence: Fence,
    slot: Arc<StampSlot>,
    published_ns: u64,
}

/// Classic: queue EWMA threshold (us) above which a queue is treated as sending long compute
/// (stock `sizes::LONG_COMPUTE_EMA_US`, linux#5575 / linux#5589).
pub(crate) const CLASSIC_LONG_COMPUTE_EMA_US: u32 = 50_000;
/// Classic: minimum in-flight execution age (ns) before an unknown-history compute counts as long
/// (stock `sizes::LONG_COMPUTE_INFLIGHT_NS`).
pub(crate) const CLASSIC_LONG_COMPUTE_INFLIGHT_NS: u64 = 10_000_000;
/// Classic: priority gap (ns) after a long compute retires during which other ready work goes
/// ahead of the next long compute (stock `sizes::LONG_COMPUTE_GAP_NS`).
pub(crate) const CLASSIC_LONG_COMPUTE_GAP_NS: u64 = 50_000_000;

/// Whether a Classic queue's recent compute EWMA marks it as sending long compute.
pub(crate) const fn classic_sends_long_compute(ewma_us: u32) -> bool {
    ewma_us >= CLASSIC_LONG_COMPUTE_EMA_US
}

/// Adaptive in-flight execution threshold (ns) before a Classic compute counts as long: twice the
/// queue's recent EWMA, clamped to `[10 ms, 50 ms]` (stock `long_compute_inflight_ns`, linux#5589).
pub(crate) const fn classic_long_compute_inflight_ns(ewma_us: u32) -> u64 {
    let twice = (ewma_us as u64).saturating_mul(2000);
    let max_ns = (CLASSIC_LONG_COMPUTE_EMA_US as u64) * 1000;
    if twice < CLASSIC_LONG_COMPUTE_INFLIGHT_NS {
        CLASSIC_LONG_COMPUTE_INFLIGHT_NS
    } else if twice > max_ns {
        max_ns
    } else {
        twice
    }
}

/// Whether an active Classic compute flight counts as long at monotonic time `now`, given its
/// queue EWMA (`ewma_us`) and execution start (`started_ns = published_ns.max(pipe_retired_ns)`).
pub(crate) const fn classic_compute_is_long(ewma_us: u32, started_ns: u64, now: u64) -> bool {
    classic_sends_long_compute(ewma_us)
        || now.saturating_sub(started_ns) >= classic_long_compute_inflight_ns(ewma_us)
}

/// Deadline for the post-long-compute fairness gap: anchored at the recorded retirement timestamp
/// when present so stale completions do not inject a fresh 50 ms window upon later discovery.
pub(crate) const fn classic_long_compute_gap_deadline(retired_ns: u64, now_mono: u64) -> u64 {
    let base = if retired_ns != 0 { retired_ns } else { now_mono };
    base.saturating_add(CLASSIC_LONG_COMPUTE_GAP_NS)
}

/// The last unsignaled fence of `list` from `vm_id` itself goes to `to_wait`; signaled ones leave.
fn same_vm_fences(list: &mut KVec<(u32, Fence)>, vm_id: u32, to_wait: &mut Option<Fence>) {
    let mut i = 0usize;
    while i < list.len() {
        if shim::fence_is_signaled(list[i].1.raw()) {
            let _ = list.swap_remove(i);
        } else {
            if list[i].0 == vm_id {
                *to_wait = Some(list[i].1.clone());
            }
            i += 1;
        }
    }
}

/// The queue a Classic claim is for and its priority class: `REALTIME - priority` (HIGH 1, MEDIUM
/// 2, LOW 3), as stock's G16 queue keeps it for its engine (`QueueState::priority`,
/// g16/queue.rs:52-54).
#[derive(Copy, Clone)]
pub(crate) struct ClassicTurn {
    pub(crate) queue: u32,
    pub(crate) prio: u8,
}

/// A queue whose command another VM's work keeps out of the shared slot (`ClassicEngineTrack`):
/// its VM, its class, and the fence it waits for, else since when it waits for none.
struct ClassicWaiter {
    queue: u32,
    vm_id: u32,
    prio: u8,
    waits: Option<Fence>,
    since: u64,
}

/// How long a waiter that waits for no fence stays ahead of lower classes: its worker retries
/// within this once its blocker is gone; one that stopped (its kick ended) falls out after it.
pub(crate) const CLASSIC_WAITER_GRACE_NS: u64 = 20_000_000;

/// Whether a waiter still counts: while its fence (`waits`: `Some(signalled)`) is unsignalled,
/// and for `CLASSIC_WAITER_GRACE_NS` after `since` without one.
pub(crate) const fn classic_waiter_live(waits: Option<bool>, since: u64, now: u64) -> bool {
    match waits {
        Some(false) => true,
        _ => now.saturating_sub(since) < CLASSIC_WAITER_GRACE_NS,
    }
}

/// Whether a claim of `vm_id` at class `prio` gives the free slot to a waiting queue of another
/// VM at a higher class (smaller `prio`), as stock's G16 engine serves the pending command of the
/// highest queue priority first (`Engine::pick`, g16/engine.rs:860-883; the handoff pick,
/// :1270-1290). Equal classes keep today's order.
pub(crate) fn classic_outranked(
    vm_id: u32,
    prio: u8,
    waiters: impl IntoIterator<Item = (u32, u8)>,
) -> bool {
    waiters.into_iter().any(|(v, p)| v != vm_id && p < prio)
}

/// The last unsignaled fence of `list` from a VM other than `vm_id` goes to `to_wait`, which a
/// command another VM's work keeps out waits behind; signaled ones leave the list. Never
/// allocates: one fence is all a KICK keeps a command behind, and it looks again once that
/// fence signals.
fn other_vms_fences(list: &mut KVec<(u32, Fence)>, vm_id: u32, to_wait: &mut Option<Fence>) {
    let mut i = 0usize;
    while i < list.len() {
        if shim::fence_is_signaled(list[i].1.raw()) {
            let _ = list.swap_remove(i);
        } else {
            if list[i].0 != vm_id {
                *to_wait = Some(list[i].1.clone());
            }
            i += 1;
        }
    }
}

/// `fence` becomes `vm_id`'s newest in `list`; signaled fences of other VMs leave it.
fn note_newest(list: &mut KVec<(u32, Fence)>, vm_id: u32, fence: &Fence) {
    let mut updated = false;
    let mut i = 0usize;
    while i < list.len() {
        if list[i].0 == vm_id {
            list[i].1 = fence.clone();
            updated = true;
            i += 1;
        } else if shim::fence_is_signaled(list[i].1.raw()) {
            let _ = list.swap_remove(i);
        } else {
            i += 1;
        }
    }
    if !updated {
        /* Room was reserved with the publish claim: nothing allocates in the kick gate. */
        let _ = list.push_within_capacity((vm_id, fence.clone()));
    }
}

impl ClassicEngineTrack {
    pub(crate) fn new() -> Self {
        Self {
            active_comps: KVec::new(),
            comp_timing: KVec::new(),
            active_rt: KVec::new(),
            pub_rt: KVec::new(),
            pub_long_comps: KVec::new(),
            long_compute_gap_ns: 0,
            active_renders: KVec::new(),
            active_mesh: KVec::new(),
            pub_comps: KVec::new(),
            pub_renders: KVec::new(),
            pub_mesh: KVec::new(),
            waiting: KVec::new(),
            initbm: None,
            drain_for: None,
        }
    }

    /// Prune signaled compute timing records; when a long compute retires on a chip that keeps
    /// renders apart from long compute, open the `CLASSIC_LONG_COMPUTE_GAP_NS` window.
    fn prune_comp_timing(&mut self, track_gap: bool, now_mono: u64) {
        let mut i = 0usize;
        while i < self.comp_timing.len() {
            if shim::fence_is_signaled(self.comp_timing[i].fence.raw()) {
                let done = self.comp_timing.swap_remove(i);
                if track_gap && classic_sends_long_compute(done.slot.compute_ewma_us()) {
                    let deadline = classic_long_compute_gap_deadline(
                        done.slot.retired_at_ns(),
                        now_mono,
                    );
                    self.long_compute_gap_ns = self.long_compute_gap_ns.max(deadline);
                }
            } else {
                i += 1;
            }
        }
    }

    /// Whether another queue's render priming its pair's parameter buffer waits for the engine
    /// to drain (`engine_busy`), which keeps out every command of `queue`, as stock's G16
    /// publication pass stops at a job that needs the engine drained, so nothing refills it
    /// ahead of that job (`needs_engine_drain`, g16/engine.rs:1251-1254). It holds while its
    /// fence is unsignalled, then for `CLASSIC_WAITER_GRACE_NS`, as a waiter does.
    pub(crate) fn drain_holder(&mut self, queue: u32, now: u64) -> bool {
        let Some(w) = self.drain_for.as_mut() else {
            return false;
        };
        if w.waits
            .as_ref()
            .is_some_and(|f| shim::fence_is_signaled(f.raw()))
        {
            w.waits = None;
            w.since = now;
        }
        if !classic_waiter_live(w.waits.as_ref().map(|_| false), w.since, now) {
            self.drain_for = None;
            return false;
        }
        w.queue != queue
    }

    /// `turn`'s render of `vm_id` priming its pair's parameter buffer waits for the engine to
    /// drain, behind `waits` if any: nothing else publishes meanwhile (`drain_holder`).
    pub(crate) fn hold_drain(
        &mut self,
        turn: ClassicTurn,
        vm_id: u32,
        waits: Option<Fence>,
        now: u64,
    ) {
        self.drain_for = Some(ClassicWaiter {
            queue: turn.queue,
            vm_id,
            prio: turn.prio,
            waits,
            since: now,
        });
    }

    /// `queue`'s priming render is claimed: the engine is its own.
    pub(crate) fn release_drain(&mut self, queue: u32) {
        if self.drain_for.as_ref().is_some_and(|w| w.queue == queue) {
            self.drain_for = None;
        }
    }

    /// The render in flight that initializes its pair's parameter buffer (`InitBM`), which keeps
    /// out every Classic command of every VM until it retires: a priming render runs alone, as
    /// stock's G16 engine queues nothing behind an `InitBM` flight (`can_queue_behind`,
    /// g16/engine.rs:1742-1752). Gone once it has signalled.
    pub(crate) fn initbm_blocker(&mut self) -> Option<Fence> {
        if self
            .initbm
            .as_ref()
            .is_some_and(|f| shim::fence_is_signaled(f.raw()))
        {
            self.initbm = None;
        }
        self.initbm.clone()
    }

    /// Whether any Classic work is in flight or being published, of any VM: the last unsignalled
    /// compute or render goes to `to_wait`, signalled ones leave. A render that initializes its
    /// pair's parameter buffer publishes only into an idle engine, as stock's G16 engine drains
    /// every flight before an `InitBM` render (`needs_engine_drain`, `render_can_pipeline`,
    /// g16/engine.rs:1580-1620). Never allocates.
    pub(crate) fn engine_busy(&mut self, to_wait: &mut Option<Fence>) -> bool {
        for list in [&mut self.active_comps, &mut self.active_renders] {
            let mut i = 0usize;
            while i < list.len() {
                if shim::fence_is_signaled(list[i].1.raw()) {
                    let _ = list.swap_remove(i);
                } else {
                    *to_wait = Some(list[i].1.clone());
                    i += 1;
                }
            }
        }
        to_wait.is_some() || !self.pub_comps.is_empty() || !self.pub_renders.is_empty()
    }

    /// Drop waiters that no longer count (`classic_waiter_live`); one whose fence signalled
    /// starts its grace now.
    fn prune_waiters(&mut self, now: u64) {
        let mut i = 0usize;
        while i < self.waiting.len() {
            let w = &mut self.waiting[i];
            if w.waits
                .as_ref()
                .is_some_and(|f| shim::fence_is_signaled(f.raw()))
            {
                w.waits = None;
                w.since = now;
            }
            let signalled = w.waits.as_ref().map(|_| false);
            if classic_waiter_live(signalled, w.since, now) {
                i += 1;
            } else {
                let _ = self.waiting.swap_remove(i);
            }
        }
    }

    /// `turn` of `vm_id` is kept out, waiting for `waits` if any. Best effort: without room it
    /// is not ordered.
    pub(crate) fn note_waiter(&mut self, turn: ClassicTurn, vm_id: u32, waits: Option<Fence>, now: u64) {
        if let Some(w) = self.waiting.iter_mut().find(|w| w.queue == turn.queue) {
            w.prio = turn.prio;
            w.waits = waits;
            w.since = now;
            return;
        }
        let _ = self.waiting.push(
            ClassicWaiter {
                queue: turn.queue,
                vm_id,
                prio: turn.prio,
                waits,
                since: now,
            },
            GFP_NOWAIT,
        );
    }

    /// `queue` waits no more.
    pub(crate) fn forget_waiter(&mut self, queue: u32) {
        self.waiting.retain(|w| w.queue != queue);
    }

    /// Whether another VM's queue of a higher class waits for the slot (`classic_outranked`).
    pub(crate) fn outranked(&self, vm_id: u32, prio: u8) -> bool {
        classic_outranked(vm_id, prio, self.waiting.iter().map(|w| (w.vm_id, w.prio)))
    }

    /// What a render of `vm_id` (with mesh shading if `mesh`) waits for: other VMs' running
    /// computes, and their running renders with mesh shading, or any of their renders if this
    /// one has mesh shading; the last of them goes to `to_wait`. Returns whether another VM is
    /// publishing such work.
    pub(crate) fn render_blockers(
        &mut self,
        vm_id: u32,
        mesh: bool,
        to_wait: &mut Option<Fence>,
    ) -> bool {
        other_vms_fences(&mut self.active_comps, vm_id, to_wait);
        if mesh {
            other_vms_fences(&mut self.active_renders, vm_id, to_wait);
        } else {
            other_vms_fences(&mut self.active_mesh, vm_id, to_wait);
        }
        let other = |list: &KVec<u32>| list.iter().any(|&id| id != vm_id);
        other(&self.pub_comps) || other(&self.pub_mesh) || (mesh && other(&self.pub_renders))
    }

    /// Claim the publication of a render of `vm_id`: room for its `note_render`, so nothing
    /// allocates in the kick gate, and its place among the VMs publishing one.
    pub(crate) fn claim_render(&mut self, vm_id: u32, mesh: bool) -> Result {
        let pending = self.pub_renders.len() + 1;
        self.active_renders.reserve(pending, GFP_NOWAIT)?;
        if mesh {
            let pending = self.pub_mesh.len() + 1;
            self.active_mesh.reserve(pending, GFP_NOWAIT)?;
            self.pub_mesh.reserve(1, GFP_NOWAIT)?;
        }
        self.pub_renders.push(vm_id, GFP_NOWAIT)?;
        if mesh {
            let _ = self.pub_mesh.push_within_capacity(vm_id);
        }
        Ok(())
    }

    /// The claim of `claim_render` ended.
    pub(crate) fn release_render(&mut self, vm_id: u32, mesh: bool) {
        remove_vm(&mut self.pub_renders, vm_id);
        if mesh {
            remove_vm(&mut self.pub_mesh, vm_id);
        }
    }

    /// A render of `vm_id` was published with `fence`, under its claim; `initbm` when it
    /// initializes its pair's parameter buffer (`initbm_blocker`).
    pub(crate) fn note_render(&mut self, vm_id: u32, fence: &Fence, mesh: bool, initbm: bool) {
        note_newest(&mut self.active_renders, vm_id, fence);
        if mesh {
            note_newest(&mut self.active_mesh, vm_id, fence);
        }
        if initbm {
            self.initbm = Some(fence.clone());
        }
    }
}

fn remove_vm(list: &mut KVec<u32>, vm_id: u32) {
    if let Some(pos) = list.iter().position(|&id| id == vm_id) {
        let _ = list.swap_remove(pos);
    }
}

/// How long a recovery waits for kicks inside the kick gate: ten times the mailbox TX timeout
/// (`APPLE_MBOX_TX_TIMEOUT`, 500 ms), the longest a doorbell inside the gate can block.
const KICK_GATE_DRAIN_MS: u32 = 5000;

/// RAII claim held across Classic 27.2 submission publication so no competing VM
/// can slip through `classic_begin_*` before `classic_note_*` publishes the fence.
/// Classic: whether a compute of `vm_id` on the pipe whose fences have context `pipe` keeps the VM
/// within `limit` pipes with compute in flight, as stock's pipe choice does
/// (`Config::vm_compute_pipes` in `has_compute_pipe_for_vm` and `choose_compute_pipe`,
/// g16/engine.rs, d1091dda497e). `active` holds the published computes still in flight and
/// `claims` the VMs whose claims are publishing one; each queue has its own pipe, so another
/// claim of `vm_id` is on another pipe. `None` when it does, or when its pipe has compute in
/// flight already. Otherwise the newest fence of another pipe of the VM, to publish behind,
/// or `Some(None)` while only claims of the VM keep it out. Stock sends such a compute to the
/// VM's active pipe, behind its commands; here, with a pipe per queue, it waits for that pipe
/// to drain.
pub(crate) fn vm_pipe_blocker(
    active: &[(u32, Fence)],
    claims: &[u32],
    vm_id: u32,
    pipe: u64,
    limit: usize,
) -> Option<Option<Fence>> {
    /* The VM's other pipes with compute in flight: context, newest sequence number and fence. */
    let mut others: [(u64, u64, Option<&Fence>); crate::chip::CLASSIC_VM_COMPUTE_PIPES] =
        [(0, 0, None); crate::chip::CLASSIC_VM_COMPUTE_PIPES];
    let mut n = 0;
    for (_, f) in active.iter().filter(|e| e.0 == vm_id) {
        let (ctx, seqno) = shim::fence_context_seqno(f.raw());
        if ctx == pipe {
            return None;
        }
        if let Some(o) = others[..n].iter_mut().find(|o| o.0 == ctx) {
            if seqno > o.1 {
                *o = (ctx, seqno, Some(f));
            }
        } else if n < others.len() {
            others[n] = (ctx, seqno, Some(f));
            n += 1;
        }
    }
    let publishing = claims.iter().filter(|&&id| id == vm_id).count();
    (n + publishing >= limit).then(|| others[..n].first().and_then(|o| o.2.cloned()))
}

/// Classic: a compute of `vm_id` that runs ray-tracing work (`rt`: scratch, tables or an AS
/// build, or a command of a KICK with scratch) or does not, and its VM's computes in flight
/// (`active`, those of them that run such work in `active_rt`): one of the other kind to publish
/// behind, as stock's SCS compute shares the engine only with SCS compute of its own VM, an SCS
/// item another compute overlaps reporting completion before its stores land
/// (`scs_compute_conflict`, g16/engine.rs:170-180). Another VM's computes keep both kinds out
/// already (`other_vms_fences`).
pub(crate) fn rt_compute_blocker(
    active: &[(u32, Fence)],
    active_rt: &[(u32, Fence)],
    vm_id: u32,
    rt: bool,
) -> Option<Fence> {
    let is_rt = |f: &Fence| active_rt.iter().any(|(_, r)| r.raw() == f.raw());
    active
        .iter()
        .filter(|(id, f)| *id == vm_id && !shim::fence_is_signaled(f.raw()))
        .find(|(_, f)| is_rt(f) != rt)
        .map(|(_, f)| f.clone())
}

/// The current and retiring manager pages for one Classic pool binding.
pub(crate) struct ScsBinding {
    /// The manager page the last command published with.
    bound: Option<Arc<crate::vm::ClassicScsFw>>,
    /// The page that one replaced, until the command that replaced it retires.
    replaced: Option<(Arc<crate::vm::ClassicScsFw>, Fence)>,
}

impl ScsBinding {
    pub(crate) const NONE: Self = Self {
        bound: None,
        replaced: None,
    };

    /// `page` is what firmware's UMA manager table names for the slot from the command with
    /// `fence` on. The page it replaced is kept until that command retires, as stock leases a
    /// manager until a later command on its slot retires (`PrivateComputeUma::uma_lease`,
    /// g16/slots.rs:101-105; `RenderUmaLease`, g16/pools.rs:303-313); returned once it may go,
    /// for the caller to drop outside the kick gate. Never allocates.
    pub(crate) fn bind(
        &mut self,
        page: &Arc<crate::vm::ClassicScsFw>,
        fence: &Fence,
    ) -> Option<Arc<crate::vm::ClassicScsFw>> {
        let mut freed = None;
        if self
            .replaced
            .as_ref()
            .is_some_and(|(_, f)| shim::fence_is_signaled(f.raw()))
        {
            freed = self.replaced.take().map(|(p, _)| p);
        }
        if self.bound.as_ref().is_some_and(|b| Arc::ptr_eq(b, page)) {
            return freed;
        }
        if let Some(old) = self.bound.replace(page.clone()) {
            if self.replaced.is_none() {
                self.replaced = Some((old, fence.clone()));
            } else {
                /* Pages change with the VM, and a command that binds another VM's page waits
                 * for every command before it on the slot (`classic_begin_compute`; a render
                 * pair changes VM only once idle), the one that replaced the older page
                 * included: unreachable. Firmware may name it still, so it stays. */
                core::mem::forget(old);
            }
        }
        freed
    }
}

/// Classic: the deadline, ms, of a pipe or pair whose oldest pending command is a long job (it
/// traces rays or builds acceleration structures, or comes in the same KICK as one,
/// `StampSlot::set_ray`): at least stock's ten seconds, unless the deadline is off (zero)
/// (`LONG_DEADLINE_MS`, `long_deadline_ms`, g16/recovery/logic.rs:239-256).
pub(crate) const fn classic_long_deadline_ms(ms: u32) -> u32 {
    const LONG_DEADLINE_MS: u32 = 10_000;
    if ms == 0 || ms >= LONG_DEADLINE_MS {
        ms
    } else {
        LONG_DEADLINE_MS
    }
}

/// What a Classic publication claim found (`Firmware::classic_begin_compute`).
/// What A18 Pro admission says of a command (`Firmware::admit_mesh`).
#[derive(Clone)]
pub(crate) enum MeshAdmission {
    /// It may run.
    Admitted,
    /// Another client's job keeps it out: the command waits for that job's fence, or, while the
    /// job has none yet, is tried again soon.
    Behind(Option<Fence>),
}

/// What a command kept out by a job with `fence` (none while it is not committed) does: wait
/// behind it (`Some`), from a KICK always, or poll the job until it is committed (`None`), on the
/// backlog worker only. A KICK never waits.
pub(crate) fn mesh_behind(fence: Option<Fence>, from_kick: bool) -> Option<MeshAdmission> {
    match fence {
        Some(f) => Some(MeshAdmission::Behind(Some(f))),
        None if from_kick => Some(MeshAdmission::Behind(None)),
        None => None,
    }
}

pub(crate) enum ClassicClaim<'a> {
    /// The claim, held until the command is published.
    Held(ClassicSubmitGuard<'a>),
    /// Another VM's work keeps the command out: that work's fence, or none while another VM's
    /// claim is still publishing.
    Blocked(Option<Fence>),
}

pub(crate) struct ClassicSubmitGuard<'a> {
    fw: &'a Firmware,
    vm_id: u32,
    is_compute: bool,
    mesh: bool,
    /// A compute that runs ray-tracing work.
    rt: bool,
    /// A compute from a queue sending long compute on a chip that separates it from renders.
    long_compute: bool,
}

impl Drop for ClassicSubmitGuard<'_> {
    fn drop(&mut self) {
        let mut tr = self.fw.classic_engine_track.lock();
        if self.is_compute {
            remove_vm(&mut tr.pub_comps, self.vm_id);
            if self.rt {
                remove_vm(&mut tr.pub_rt, self.vm_id);
            }
            if self.long_compute {
                remove_vm(&mut tr.pub_long_comps, self.vm_id);
            }
        } else {
            tr.release_render(self.vm_id, self.mesh);
        }
    }
}

/// RAII exclusion guard preventing concurrent ring/PointerBlock mutation during firmware recovery.
/// A firmware submit ring: a Classic 27.2 submit channel (0 TA, 1 FS, 2 compute), or an SKSM
/// outer work ring (`prio * 3 + dm`).
#[derive(Copy, Clone, PartialEq, Eq)]
pub(crate) enum SubmitRing {
    Classic(usize),
    Sksm(usize),
}

/// Room for records on a submit ring, taken before a kick commits its stamp
/// (`Firmware::reserve_room`), so posting after the commit never waits or fails: stock posts only
/// into room and refuses a full ring before anything is published (g16/channel.rs:203-229,
/// g17/initdata.rs `work_ready`). Room not posted into goes back on drop.
pub(crate) struct RingRoom<'a> {
    fw: &'a Firmware,
    ring: SubmitRing,
    n: u32,
}

impl RingRoom<'_> {
    /// Use one reserved record. Caller holds the ring's tx lock, passed as its `reserved` row.
    fn take(&mut self, reserved: &mut [u32; 12]) -> usize {
        let ch = match self.ring {
            SubmitRing::Classic(ch) | SubmitRing::Sksm(ch) => ch,
        };
        if self.n > 0 {
            self.n -= 1;
            reserved[ch] = reserved[ch].saturating_sub(1);
        }
        ch
    }
}

impl Drop for RingRoom<'_> {
    fn drop(&mut self) {
        if self.n == 0 {
            return;
        }
        match self.ring {
            SubmitRing::Classic(ch) => {
                let mut tx = self.fw.classic_tx.lock();
                tx.reserved[ch] = tx.reserved[ch].saturating_sub(self.n);
            }
            SubmitRing::Sksm(ch) => {
                let mut tx = self.fw.sksm_tx.lock();
                tx.work_reserved[ch] = tx.work_reserved[ch].saturating_sub(self.n);
            }
        }
    }
}

/// The Classic p-state governor and the state it last published (stock g16/power.rs `Power`).
pub(crate) struct ClassicPower {
    gov: Governor,
    effective: u32,
    /// Set once the boot has published the start state.
    ready: bool,
}

/// G17P core power held for a render pair's first registration (`Firmware::hold_render_power`),
/// released on drop.
pub(crate) struct RenderPowerHold<'a>(&'a Firmware);

impl Drop for RenderPowerHold<'_> {
    fn drop(&mut self) {
        let _ = self.0.sksm_devctl_power_hold(false);
    }
}

/// What a command does at the kick gate (`Firmware::kick_gate`) with a firmware recovery running
/// (`recovering`) or not, from a KICK (`from_kick`) or elsewhere (the backlog worker, firmware's
/// own work).
#[derive(Copy, Clone, PartialEq, Eq, Debug)]
pub(crate) enum KickGateStep {
    /// Enter the gate.
    Enter,
    /// Leave the command to the backlog worker: a KICK never waits for a recovery.
    Keep,
    /// Wait for the recovery to end.
    Wait,
}

pub(crate) const fn kick_gate_step(recovering: bool, from_kick: bool) -> KickGateStep {
    match (recovering, from_kick) {
        (false, _) => KickGateStep::Enter,
        (true, true) => KickGateStep::Keep,
        (true, false) => KickGateStep::Wait,
    }
}

/// What a caller does at the kick gate while Stage C live-client sleep has paused new
/// admissions (`sleeping`): user submissions and backlog workers wait (`wait_for_sleep = true`),
/// while KICK fast paths and firmware workers cancelled by `stage_a_prepare()` never block
/// (`wait_for_sleep = false`) to avoid AB-BA deadlocks with synchronous work cancellation.
pub(crate) const fn kick_gate_sleep_step(sleeping: bool, wait_for_sleep: bool) -> KickGateStep {
    match (sleeping, wait_for_sleep) {
        (false, _) => KickGateStep::Enter,
        (true, false) => KickGateStep::Keep,
        (true, true) => KickGateStep::Wait,
    }
}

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
    pub(crate) gpu_va: u64,
    pub(crate) lower_va: u64,
    pub(crate) size: usize,
    pool: Option<Arc<FwPool>>,
    /// Its kernel mapping is write-combined (`FwPool::alloc_raw_wc`): host stores go to memory,
    /// and no clean is needed or made (`clean_span`).
    wc: bool,
    /// At least one TTB1 page is mapped firmware-cached (`PTE_FW_CACHED_RW`): on drop while
    /// firmware is running, retain the mapping and backing pages in `FwPool`.
    /// Reuse follows the family's fence rules. Only ASC shutdown permits freeing.
    cached: Option<CachedFamily>,
    reuse_fence: u64,
    poisoned: bool,
}

// SAFETY: Firmware objects are device-lifetime coherent DMA allocations synchronized by owners.
unsafe impl Send for FwObj {}
// SAFETY: Concurrent access is partitioned by offset or ring ownership.
unsafe impl Sync for FwObj {}

impl FwObj {
    /// An object that owns nothing; dropping it frees nothing.
    pub(crate) fn empty() -> Self {
        Self {
            handle: core::ptr::null_mut(),
            cpu: core::ptr::null_mut(),
            pages: KVec::new(),
            gpu_va: 0,
            lower_va: 0,
            size: 0,
            pool: None,
            wc: false,
            cached: None,
            reuse_fence: 0,
            poisoned: false,
        }
    }

    pub(crate) fn cached_qrec(&self) -> bool {
        self.cached == Some(CachedFamily::Qrec)
    }

    fn take_retained(&mut self, family: CachedFamily) -> RetainedFwObj {
        RetainedFwObj {
            handle: core::mem::take(&mut self.handle),
            cpu: core::mem::take(&mut self.cpu),
            pages: core::mem::take(&mut self.pages),
            family,
            reuse_fence: self.reuse_fence,
            poisoned: self.poisoned,
            order: 0,
            gpu_va: self.gpu_va,
            size: self.size,
        }
    }

    pub(crate) fn set_cached_return(&mut self, fence: u64, poisoned: bool) {
        // A displaced binding may already be poisoned by its original owner.
        self.poisoned |= poisoned;
        self.reuse_fence = if self.poisoned { u64::MAX } else { fence };
    }

    pub(crate) fn as_fw_buf(&self) -> FwBuf {
        FwBuf {
            cpu: self.cpu,
            pages_ptr: self.pages.as_ptr(),
            nr_pages: self.pages.len(),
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

    /// Where a clean of `[off, off + len)` starts: nowhere for a write-combined object, whose
    /// host stores hold no cache lines, as stock cleans only its cacheable `FwCoherent` objects
    /// (`FwObject::stored`, g16/object.rs:178-184); nor past the object or without a mapping. A
    /// publication's `dsb sy` still orders the stores either way.
    fn clean_span(&self, off: usize, len: usize) -> Option<*mut u8> {
        if self.wc || self.cpu.is_null() || len == 0 || off.saturating_add(len) > self.size {
            return None;
        }
        // SAFETY: `off + len <= size`, inside the mapping.
        Some(unsafe { self.cpu.add(off) })
    }

    pub(crate) fn clean_all(&self) {
        if let Some(p) = self.clean_span(0, self.size) {
            shim::clean_range(p, self.size);
        }
    }

    pub(crate) fn clean_range(&self, off: usize, len: usize) {
        if let Some(p) = self.clean_span(off, len) {
            shim::clean_range(p, len);
        }
    }

    pub(crate) fn clean_range_nodsb(&self, off: usize, len: usize) {
        if let Some(p) = self.clean_span(off, len) {
            shim::clean_range_nodsb(p, len);
        }
    }

    /// KUnit: an object over `size` bytes at `cpu` that owns nothing, write-combined with `wc`.
    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn kunit_view(cpu: *mut u8, size: usize, wc: bool) -> Self {
        Self {
            handle: core::ptr::null_mut(),
            cpu,
            pages: KVec::new(),
            gpu_va: 0,
            lower_va: 0,
            size,
            pool: None,
            wc,
            cached: None,
            reuse_fence: 0,
            poisoned: false,
        }
    }

    /// KUnit: whether `clean_range(off, len)` makes a clean.
    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn kunit_cleans(&self, off: usize, len: usize) -> bool {
        self.clean_span(off, len).is_some()
    }
}

/// Base `uclamp_min` floor (half of `SCHED_CAPACITY_SCALE`) for syncobj wait hints on symmetric
/// systems and systems whose non-top CPUs already sit below 512.
pub(crate) const WAIT_UTIL_MIN_BASE: u32 = 512;
/// Upper cap on the midpoint-derived `uclamp_min` floor (7/8 of `SCHED_CAPACITY_SCALE`), leaving
/// thermal headroom below 1024 on top-capacity CPUs while still sitting strictly above non-top
/// capacities like M5 Max's 794-capacity M-cores.
pub(crate) const WAIT_UTIL_MIN_CAP: u32 = 896;

/// Compute the `uclamp_min` floor that steers latency-sensitive GPU waiters and workers onto
/// top-capacity CPUs on asymmetric systems from the machine's actual CPU capacities
/// `(max_non_top, top)`, without chip or board gates.
///
/// On symmetric systems (`max_non_top == 0`) or when `max_non_top < 512`, returns `512` (capped
/// below `top`). When `max_non_top >= 512` (e.g. 794 vs 1024 on M5 Max), picks the midpoint
/// between `max_non_top` and `top`, capped at `896` (or `max_non_top + 1` if `max_non_top >= 896`),
/// so `util_fits_cpu()` and `rt_task_fits_capacity()` reject non-top CPUs.
pub(crate) const fn top_cpu_util_min(max_non_top: u32, top: u32) -> u32 {
    if top == 0 || max_non_top == 0 || max_non_top >= top {
        return WAIT_UTIL_MIN_BASE;
    }
    if max_non_top < WAIT_UTIL_MIN_BASE {
        return if WAIT_UTIL_MIN_BASE < top {
            WAIT_UTIL_MIN_BASE
        } else {
            max_non_top + 1
        };
    }
    let mid = max_non_top + (top - max_non_top) / 2;
    let capped = if mid > WAIT_UTIL_MIN_CAP {
        WAIT_UTIL_MIN_CAP
    } else {
        mid
    };
    if capped > max_non_top {
        capped
    } else {
        max_non_top + 1
    }
}

/// Optional `uclamp_min` floor for `aurora_backlog` kthreads: non-zero only on asymmetric systems,
/// where it matches [`top_cpu_util_min`] so the scheduler keeps the worker on top-capacity CPUs
/// even if the RT default clamp sysctl is lowered.
pub(crate) const fn backlog_cpu_util_min(max_non_top: u32, top: u32) -> u32 {
    if top == 0 || max_non_top == 0 || max_non_top >= top {
        0
    } else {
        top_cpu_util_min(max_non_top, top)
    }
}

/// The firmware leaf of a write-combined object (`Firmware::alloc_fw_obj_wc_nosync`): uncached,
/// writable by the GPU too when `gpu_accessible`.
pub(crate) const fn fw_obj_wc_pte(gpu_accessible: bool) -> u64 {
    if gpu_accessible {
        PTE_GPU_FW_SHARED_RW
    } else {
        PTE_FW_SHARED_RW
    }
}

/// The firmware leaf of a write-combined object firmware reads through a cached mapping
/// (`Firmware::alloc_fw_obj_wc_fw_cached_nosync`): `PTE_FW_SHARED_RW` with only its cache
/// attribute changed, as stock's `set_fw_cached_prefix` changes it (mmu.rs:2058-2110).
pub(crate) const FW_OBJ_WC_FW_CACHED_PTE: u64 = PTE_FW_CACHED_RW;

/// Bounded firmware-cached object budgets (preventing unbounded retention on queue churn or
/// repeated failed graph setups, matching stock `g17/object.rs` bounded cached pools):
/// at most 64 WorkState contexts (3 MiB), 64 render queue objects (7 MiB),
/// 24 MiB of compute/render descriptors, and 192 total
/// firmware-cached objects; further allocations fall back transparently to uncached mappings.
#[derive(Clone, Copy, PartialEq, Eq)]
pub(crate) enum CachedFamily {
    Context,
    Descriptor,
    Qrec,
}

pub(crate) const FW_CACHED_QREC_MAX: usize = 64;
pub(crate) const FW_CACHED_CTX_MAX: usize = 64;
pub(crate) const FW_CACHED_DESC_MAX_BYTES: usize = 24 * 1024 * 1024;
pub(crate) const FW_CACHED_MAX_OBJS: usize = 192;

/// Pure accounting state for bounded firmware-cached object retention (also KUnit-tested).
#[derive(Default)]
pub(crate) struct FwCachedBudget {
    pub(crate) ctx_count: usize,
    pub(crate) qrec_count: usize,
    pub(crate) desc_bytes: usize,
    pub(crate) total_objs: usize,
    pub(crate) released: bool,
}

impl FwCachedBudget {
    pub(crate) fn can_reserve(&self, family: CachedFamily, size: usize) -> bool {
        if self.released || self.total_objs >= FW_CACHED_MAX_OBJS {
            return false;
        }
        match family {
            CachedFamily::Context => self.ctx_count < FW_CACHED_CTX_MAX,
            CachedFamily::Qrec => self.qrec_count < FW_CACHED_QREC_MAX,
            CachedFamily::Descriptor => self
                .desc_bytes
                .checked_add(size)
                .is_some_and(|n| n <= FW_CACHED_DESC_MAX_BYTES),
        }
    }

    pub(crate) fn commit_reserve(&mut self, family: CachedFamily, size: usize) {
        self.total_objs += 1;
        match family {
            CachedFamily::Context => self.ctx_count += 1,
            CachedFamily::Qrec => self.qrec_count += 1,
            CachedFamily::Descriptor => self.desc_bytes += size,
        }
    }

    pub(crate) fn rollback_reserve(&mut self, family: CachedFamily, size: usize) {
        self.total_objs = self.total_objs.saturating_sub(1);
        match family {
            CachedFamily::Context => self.ctx_count = self.ctx_count.saturating_sub(1),
            CachedFamily::Qrec => self.qrec_count = self.qrec_count.saturating_sub(1),
            CachedFamily::Descriptor => self.desc_bytes = self.desc_bytes.saturating_sub(size),
        }
    }

    /// Returns true if the pool has already released (late drop should free immediately).
    pub(crate) fn is_released(&self) -> bool {
        self.released
    }

    pub(crate) fn mark_released(&mut self) {
        self.ctx_count = 0;
        self.qrec_count = 0;
        self.desc_bytes = 0;
        self.total_objs = 0;
        self.released = true;
    }

    pub(crate) fn reset(&mut self) {
        self.released = false;
    }
}

const SKSM_CTX_SIZE: usize = 0xc000;
pub(crate) const SKSM_RENDER_QUEUE_SIZE: usize = 0x1c000;
const QREC_PREFIX: usize = 0x8000;
const _: () = assert!(MAX_QIDS as usize * 0xc0 <= QREC_PREFIX);

pub(crate) const fn render_queue_pte(spec: &ChipSpec, page: usize) -> u64 {
    if spec.has_flag(CHIP_F_DUAL_ASC) && !spec.is_m5_family() && page < QREC_PREFIX / PAGE_SIZE {
        PTE_FW_CACHED_RW
    } else {
        PTE_FW_SHARED_RW
    }
}

#[derive(Clone, Copy, Default)]
pub(crate) struct FwCachedStats {
    pub(crate) ctx_fresh: u64,
    pub(crate) ctx_reused: u64,
    pub(crate) ctx_uncached: u64,
    pub(crate) ctx_fence_pending: u64,
    pub(crate) ctx_poisoned: u64,
    pub(crate) desc_fresh: u64,
    pub(crate) desc_uncached: u64,
    pub(crate) ctx_retained: usize,
    pub(crate) desc_retained: usize,
    pub(crate) qrec_fresh: u64,
    pub(crate) qrec_reused: u64,
    pub(crate) qrec_uncached: u64,
    pub(crate) qrec_retained: usize,
}

impl FwCachedStats {
    pub(crate) fn allocated(&mut self, family: CachedFamily, cached: bool) {
        match (family, cached) {
            (CachedFamily::Context, true) => self.ctx_fresh += 1,
            (CachedFamily::Context, false) => self.ctx_uncached += 1,
            (CachedFamily::Descriptor, true) => self.desc_fresh += 1,
            (CachedFamily::Descriptor, false) => self.desc_uncached += 1,
            (CachedFamily::Qrec, true) => self.qrec_fresh += 1,
            (CachedFamily::Qrec, false) => self.qrec_uncached += 1,
        }
    }
}

pub(crate) struct RetainedFwObj {
    cpu: *mut u8,
    pages: KVec<u64>,
    family: CachedFamily,
    reuse_fence: u64,
    poisoned: bool,
    order: u64,
    handle: *mut shim::FwMemHandle,
    gpu_va: u64,
    size: usize,
}

#[cfg(CONFIG_KUNIT = "y")]
impl RetainedFwObj {
    /// An entry for exercising selection without a DMA allocation.
    pub(crate) fn kunit_entry(family: CachedFamily, fence: u64, poisoned: bool) -> Self {
        let size = if family == CachedFamily::Qrec {
            SKSM_RENDER_QUEUE_SIZE
        } else {
            SKSM_CTX_SIZE
        };
        let mut obj = FwObj::kunit_view(core::ptr::null_mut(), size, true);
        obj.set_cached_return(fence, poisoned);
        obj.take_retained(family)
    }

    pub(crate) fn kunit_fence(&self) -> u64 {
        self.reuse_fence
    }
}

// SAFETY: Ownership moves exclusively between the pool and a single live FwObj.
unsafe impl Send for RetainedFwObj {}
// SAFETY: Protected by `FwPool::inner`.
unsafe impl Sync for RetainedFwObj {}

impl Drop for FwObj {
    fn drop(&mut self) {
        if let Some(pool) = self.pool.take() {
            if self.lower_va != 0 && self.size != 0 {
                pool.uat
                    .unmap_lower_fw_range(self.lower_va, self.size as u64);
            }
            if let Some(family) = self.cached.filter(|_| !self.handle.is_null()) {
                pool.retain_cached(self.take_retained(family));
                return;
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

#[derive(Default)]
pub(crate) struct FwPoolInner {
    cursor_va: u64,
    free_list: KVec<(u64, usize)>,
    va_slots: usize,
    pub(crate) cached: FwCachedBudget,
    cached_retained: KVec<RetainedFwObj>,
    returns: u64,
    pub(crate) stats: FwCachedStats,
}

impl FwPoolInner {
    /// Reserve the return slot up front. A stopped firmware can give back all its graphs
    /// and every retained object at once, even under memory pressure.
    pub(crate) fn alloc_va(&mut self, size: usize) -> Result<u64> {
        if let Some(i) = self.free_list.iter().position(|&(_, sz)| sz == size) {
            return Ok(self.free_list.swap_remove(i).0);
        }
        let va = self.cursor_va;
        let next = va.checked_add(size as u64 + PAGE_SIZE as u64).ok_or(ENOSPC)?;
        let additional = self.va_slots + 1 - self.free_list.len();
        self.free_list.reserve(additional, GFP_KERNEL)?;
        self.va_slots += 1;
        self.cursor_va = next;
        Ok(va)
    }

    pub(crate) fn return_va(&mut self, va: u64, size: usize) {
        // Every live or retained FwObj owns exactly one of va_slots.
        let _ = self.free_list.push_within_capacity((va, size));
    }

    pub(crate) fn release_cached(&mut self) -> KVec<RetainedFwObj> {
        self.cached.mark_released();
        self.stats = FwCachedStats::default();
        self.returns = 0;
        core::mem::take(&mut self.cached_retained)
    }

    pub(crate) fn reserve_cached(&mut self, family: CachedFamily, size: usize) -> bool {
        if !self.cached.can_reserve(family, size) {
            return false;
        }
        let need = self.cached.total_objs + 1;
        if self.cached_retained.capacity() < need {
            let extra = need - self.cached_retained.len();
            if self.cached_retained.reserve(extra, GFP_KERNEL).is_err() {
                return false;
            }
        }
        self.cached.commit_reserve(family, size);
        true
    }

    pub(crate) fn retain(&mut self, mut obj: RetainedFwObj) {
        self.returns += 1;
        obj.order = self.returns;
        match obj.family {
            CachedFamily::Context => {
                self.stats.ctx_retained += 1;
                self.stats.ctx_poisoned += u64::from(obj.poisoned);
            }
            CachedFamily::Descriptor => self.stats.desc_retained += 1,
            CachedFamily::Qrec => self.stats.qrec_retained += 1,
        }
        // Each live or retained object owns a reservation, including across reuse.
        let _ = self.cached_retained.push_within_capacity(obj);
    }

    pub(crate) fn take_ctx(&mut self, witnessed: u64) -> Option<RetainedFwObj> {
        if self.cached.is_released() {
            return None;
        }
        let mut pending = false;
        let mut oldest = None;
        for (pos, e) in self.cached_retained.iter().enumerate() {
            if e.family != CachedFamily::Context || e.poisoned || e.size != SKSM_CTX_SIZE {
                continue;
            }
            if e.reuse_fence > witnessed {
                pending = true;
            } else if oldest.is_none_or(|(_, order)| e.order < order) {
                oldest = Some((pos, e.order));
            }
        }
        let Some((pos, _)) = oldest else {
            self.stats.ctx_fence_pending += u64::from(pending);
            return None;
        };
        let entry = self.cached_retained.remove(pos).ok()?;
        self.stats.ctx_retained -= 1;
        self.stats.ctx_reused += 1;
        Some(entry)
    }

    pub(crate) fn take_qrec(&mut self, witnessed: u64, released: u64) -> Option<RetainedFwObj> {
        if self.cached.is_released() {
            return None;
        }
        // Firmware writes the records. Passing the fence alone cannot evict its dirty
        // lines. Only a scheduler release posted strictly after that fence and consumed
        // by firmware proves a D-cache flush (asahi/g17/object.rs, Retained::ready).
        let pos = self.cached_retained.iter().position(|e| {
            e.family == CachedFamily::Qrec
                && e.size == SKSM_RENDER_QUEUE_SIZE
                && !e.poisoned
                && witnessed >= e.reuse_fence
                && released > e.reuse_fence
        })?;
        let entry = self.cached_retained.remove(pos).ok()?;
        self.stats.qrec_retained -= 1;
        self.stats.qrec_reused += 1;
        Some(entry)
    }
}

struct CachedPoolView(Arc<FwPool>);

impl kernel::debugfs::Writer for CachedPoolView {
    fn write(&self, f: &mut kernel::fmt::Formatter<'_>) -> kernel::fmt::Result {
        let s = self.0.inner.lock().stats;
        writeln!(f, "ctx_fresh={}", s.ctx_fresh)?;
        writeln!(f, "ctx_reused={}", s.ctx_reused)?;
        writeln!(f, "ctx_uncached={}", s.ctx_uncached)?;
        writeln!(f, "ctx_fence_pending={}", s.ctx_fence_pending)?;
        writeln!(f, "ctx_poisoned={}", s.ctx_poisoned)?;
        writeln!(f, "ctx_retained={}", s.ctx_retained)?;
        writeln!(f, "desc_fresh={}", s.desc_fresh)?;
        writeln!(f, "desc_uncached={}", s.desc_uncached)?;
        writeln!(f, "desc_retained={}", s.desc_retained)?;
        writeln!(f, "qrec_fresh={}", s.qrec_fresh)?;
        writeln!(f, "qrec_reused={}", s.qrec_reused)?;
        writeln!(f, "qrec_uncached={}", s.qrec_uncached)?;
        writeln!(f, "qrec_retained={}", s.qrec_retained)
    }
}

#[pin_data(PinnedDrop)]
pub(crate) struct FwPool {
    dev: *mut bindings::device,
    spec: &'static ChipSpec,
    uat: Arc<Uat>,
    #[pin]
    inner: Mutex<FwPoolInner>,
}

#[pinned_drop]
impl PinnedDrop for FwPool {
    fn drop(self: Pin<&mut Self>) {
        self.release_cached();
    }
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
                    ..Default::default()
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
        self.inner.lock().return_va(gpu_va, size);
    }

    fn reuse(self: &Arc<Self>, e: RetainedFwObj) -> FwObj {
        // SAFETY: The object is exclusively ours after its family's reuse checks.
        // Its WC mapping stayed live. Clear every page outside the lock.
        unsafe { core::ptr::write_bytes(e.cpu, 0, e.size) };
        shim::dsb_sy();
        FwObj {
            handle: e.handle,
            cpu: e.cpu,
            pages: e.pages,
            gpu_va: e.gpu_va,
            lower_va: 0,
            size: e.size,
            pool: Some(self.clone()),
            wc: true,
            cached: Some(e.family),
            reuse_fence: 0,
            poisoned: false,
        }
    }

    fn retain_cached(&self, obj: RetainedFwObj) {
        let late_drop = {
            let mut g = self.inner.lock();
            if g.cached.is_released() {
                Some(obj)
            } else {
                g.retain(obj);
                None
            }
        };
        if let Some(obj) = late_drop {
            self.recycle(obj.gpu_va, obj.size);
            if !obj.handle.is_null() {
                shim::fw_free(obj.handle);
            }
        }
    }

    /// Unmap and free all retained firmware-cached objects once firmware has stopped.
    pub(crate) fn release_cached(&self) {
        let retained = self.inner.lock().release_cached();
        if retained.is_empty() {
            return;
        }
        for obj in &retained {
            if obj.size != 0 {
                let rel_va = obj.gpu_va.wrapping_sub(self.spec.ttb1_base);
                self.uat.unmap_kernel_fw_range(rel_va, obj.size as u64);
            }
        }
        self.uat.sync_and_mirror();
        shim::tlbi_vmalle1os();
        {
            let mut g = self.inner.lock();
            for obj in &retained {
                g.return_va(obj.gpu_va, obj.size);
            }
        }
        for obj in retained {
            if !obj.handle.is_null() {
                shim::fw_free(obj.handle);
            }
        }
    }

    /// True when every firmware-cached object is already in `cached_retained` (zero live).
    pub(crate) fn all_cached_retained(&self) -> bool {
        let g = self.inner.lock();
        g.cached.total_objs == g.cached_retained.len()
    }

    /// Re-arm firmware-cached allocation accounting on fresh firmware boot.
    pub(crate) fn reset_cached_released(&self) {
        self.inner.lock().cached.reset();
    }

    /// Reserve both the bounded budget and one retention-vector slot BEFORE allocating or
    /// mapping a firmware-cached object, so drop-time retention can never OOM or lose a handle.
    pub(crate) fn try_reserve_cached(&self, family: CachedFamily, req_size: usize) -> bool {
        let size = (req_size + PAGE_SIZE - 1) & !(PAGE_SIZE - 1);
        self.inner.lock().reserve_cached(family, size)
    }

    /// Roll back a reserved firmware-cached slot if allocation/mapping failed before returning an
    /// `FwObj` to the caller.
    pub(crate) fn unreserve_cached(&self, family: CachedFamily, req_size: usize) {
        let size = (req_size + PAGE_SIZE - 1) & !(PAGE_SIZE - 1);
        self.inner.lock().cached.rollback_reserve(family, size);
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

    pub(crate) fn alloc_raw_wc_with(
        self: &Arc<Self>,
        req_size: usize,
        family: CachedFamily,
        sync: bool,
        attr_for: impl FnMut(usize) -> u64,
    ) -> Result<FwObj> {
        let size = (req_size + PAGE_SIZE - 1) & !(PAGE_SIZE - 1);
        if size == 0 {
            return Err(EINVAL);
        }
        let (cpu, pages, handle) = shim::fw_alloc_wc(self.dev, size).ok_or(ENOMEM)?;
        let gpu_va = self
            .inner
            .lock()
            .alloc_va(size)
            .inspect_err(|_| shim::fw_free(handle))?;
        let rel_va = gpu_va.wrapping_sub(self.spec.ttb1_base);
        if let Err(e) = self.uat.map_kernel_fw_pages_with(rel_va, &pages, attr_for) {
            self.inner.lock().return_va(gpu_va, size);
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
            gpu_va,
            lower_va: 0,
            size,
            pool: Some(self.clone()),
            wc: true,
            cached: Some(family),
            reuse_fence: 0,
            poisoned: false,
        })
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
        let gpu_va = self
            .inner
            .lock()
            .alloc_va(size)
            .inspect_err(|_| shim::fw_free(handle))?;
        let rel_va = gpu_va.wrapping_sub(self.spec.ttb1_base);
        if let Err(e) = self.uat.map_kernel_fw_pages(rel_va, &pages, pte_attrs) {
            self.inner.lock().return_va(gpu_va, size);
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
            gpu_va,
            lower_va: 0,
            size,
            pool: Some(self.clone()),
            wc,
            cached: None,
            reuse_fence: 0,
            poisoned: false,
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
            if let Err(e) = self
                .uat
                .map_kernel_fw_range(rel, pa, PAGE_SIZE as u64, pte_attrs)
            {
                if i > 0 {
                    self.uat
                        .unmap_kernel_fw_range(base_rel, (i as u64) * (PAGE_SIZE as u64));
                    self.uat.sync_and_mirror();
                }
                return Err(e);
            }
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

/// Classic Globals offsets of the host-owned p-state ceiling selectors (hundredths of a state).
const CLASSIC_PSTATE_SELECTORS: [usize; 3] = [0x8c, 0x90, 0x9c];
/// S1, the lowest powered state, as the selectors express it: the firmware starts there, and a
/// fail-stop drops the ceiling back to it (stock `FLOOR_SELECTOR`, g16/recovery.rs:28-30).
const CLASSIC_FLOOR_SELECTOR: u32 = 100;

extern "C" fn report_wedged_work_cb(ctx: *mut c_void) {
    if ctx.is_null() {
        return;
    }
    // SAFETY: `ctx` is `&Firmware`; `shutdown()` disables this work before `Firmware` drops.
    let fw = unsafe { &*(ctx.cast::<Firmware>()) };
    fw.report_wedged();
}

extern "C" fn progress_watchdog_cb(ctx: *mut c_void) {
    if ctx.is_null() {
        return;
    }
    // SAFETY: `ctx` is `&Firmware`, and `Firmware`'s drop cancels and frees this work first.
    let fw = unsafe { &*(ctx.cast::<Firmware>()) };
    fw.check_progress();
}

/// Private cluster offsets of the firmware recovery phase word (`run_classic_recovery`).
const G17P_RECOVERY_PHASE_OFF: usize = 0x340 + 0x4900;
const CLASSIC_RECOVERY_PHASE_OFF: usize = 0x18000 + 0x5190;

extern "C" fn classic_recovery_work_cb(ctx: *mut c_void) {
    if ctx.is_null() {
        return;
    }
    // SAFETY: `ctx` is `&Firmware` and `shutdown()` disables this work before `Firmware` drops.
    let fw = unsafe { &*(ctx.cast::<Firmware>()) };
    fw.run_classic_recovery();
}

/// Classic: reclaims drained quarantined compute/render pipes and drops their pinned VMs once
/// firmware finishes their last job (`Firmware::sweep_quarantine_soon`).
extern "C" fn classic_reclaim_work_cb(ctx: *mut c_void) {
    if ctx.is_null() {
        return;
    }
    // SAFETY: `ctx` is `&Firmware` and `shutdown()` disables this work before `Firmware` drops.
    let fw = unsafe { &*(ctx.cast::<Firmware>()) };
    if !fw.is_classic_recovering() {
        fw.reclaim_quarantined_classic();
    }
}

/// An event pass a waiter asked for (`Firmware::request_event_pass`).
extern "C" fn event_pass_work_cb(ctx: *mut c_void) {
    if ctx.is_null() {
        return;
    }
    // SAFETY: `ctx` is `&Firmware` and `shutdown()` disables this work before `Firmware` drops.
    let fw = unsafe { &*(ctx.cast::<Firmware>()) };
    if fw.is_healthy() {
        fw.drain_events_hardirq();
    }
}

/// SKSM events answered in task context: TVB-grow replies, and graphs whose context firmware
/// acknowledged killing (`EVENT_TAG_CTX_KILLED`), settled on that acknowledgement.
extern "C" fn sksm_event_work_cb(ctx: *mut c_void) {
    if ctx.is_null() {
        return;
    }
    // SAFETY: `ctx` is `&Firmware` and `shutdown()` disables this work before `Firmware` drops.
    let fw = unsafe { &*(ctx.cast::<Firmware>()) };
    fw.post_channel_error_acks();
    fw.run_sksm_tvb_grow();
    fw.reclaim_quarantined_sksm();
}

extern "C" fn channel_ack_work_cb(ctx: *mut c_void) {
    if ctx.is_null() {
        return;
    }
    // SAFETY: `ctx` is `&Firmware`, and `Firmware`'s drop cancels and frees this work first.
    let fw = unsafe { &*(ctx.cast::<Firmware>()) };
    fw.post_channel_error_acks();
    /* A quarantined graph may have been waiting for an ack firmware has now consumed. */
    fw.reclaim_quarantined_sksm();
}

/// How long after an event pass the stamps of commands firmware finished are read again while
/// they lag that event: stock's rescan hrtimer (`RESCAN_POLL_US`, g17/mod.rs:2119-2150).
const STAMP_RESCAN_NS: u64 = 50_000;

extern "C" fn stamp_rescan_cb(ctx: *mut c_void) -> bool {
    if ctx.is_null() {
        return false;
    }
    // SAFETY: `ctx` is `&Firmware`, and `Firmware`'s drop cancels and frees this timer first.
    let fw = unsafe { &*(ctx.cast::<Firmware>()) };
    fw.rescan_stamps()
}

extern "C" fn classic_scrub_work_cb(ctx: *mut c_void) {
    if ctx.is_null() {
        return;
    }
    // SAFETY: `ctx` is `&Firmware`, and `Firmware`'s drop cancels and frees this work first.
    let fw = unsafe { &*(ctx.cast::<Firmware>()) };
    fw.run_classic_scrub();
}

extern "C" fn classic_power_work_cb(ctx: *mut c_void) {
    if ctx.is_null() {
        return;
    }
    // SAFETY: `ctx` is `&Firmware`, and `Firmware`'s drop cancels and frees this work first.
    let fw = unsafe { &*(ctx.cast::<Firmware>()) };
    fw.classic_power_service(false);
}

extern "C" fn m5_gating_idle_work_cb(ctx: *mut c_void) {
    if ctx.is_null() {
        return;
    }
    // SAFETY: `ctx` is `&Firmware`, and `Firmware`'s drop cancels and frees this work first.
    let fw = unsafe { &*(ctx.cast::<Firmware>()) };
    fw.run_m5_gating_idle();
}

extern "C" fn m5_thermal_work_cb(ctx: *mut c_void) {
    if ctx.is_null() {
        return;
    }
    // SAFETY: `ctx` is `&Firmware`, and `Firmware`'s drop cancels and frees this work first.
    let fw = unsafe { &*(ctx.cast::<Firmware>()) };
    fw.run_m5_thermal_tick();
}

/// M5 shared power-policy & RegionC offsets (`asahi/g17/thermal.rs:62-68`).
const M5_BUNDLE_POLICY_OFF: usize = 0x5380;
const M5_REGION_C_POWER_BUDGET: usize = 0x88;
const M5_POLICY_LIMITER_MASK: usize = 0x44;
const M5_POLICY_LIMITER_LIMIT: usize = 0x48;
const M5_POLICY_GPU_POWER: usize = 0xad4;
const M5_LIMITER_EMERGENCY: u32 = 0x4;
const M5_LIMITER_FLOOR: u32 = 100;
const M5_THERMAL_PERIOD_MS: u32 = 1000;
const M5_THERMAL_IDLE_NS: u64 = 2_000_000_000;
const M5_FAN_STEP_RPM: u32 = 100;

/// Read M5 SoC hotspot temperature in mC (`smc-TCMb`, fallback `macsmc_soc_die` or max J714 GPU
/// die sensor + 6 C, matching `asahi/g17/thermal.rs:49-56,254-261`).
fn m5_hotspot_temp_mc() -> Option<i32> {
    const DIE_ZONES: [&CStr; 8] = [
        c"smc-Tg08",
        c"smc-Tg12",
        c"smc-Tg0O",
        c"smc-Tg0X",
        c"smc-Tg29",
        c"smc-Tg2P",
        c"smc-Tg1U",
        c"smc-Tg43",
    ];
    shim::zone_temp(c"smc-TCMb")
        .or_else(|| shim::zone_temp(c"macsmc_soc_die"))
        .or_else(|| {
            DIE_ZONES
                .iter()
                .filter_map(|z| shim::zone_temp(z))
                .max()
                .map(|t| t + 6_000)
        })
}

/// Compact M5 PI thermal power-budget controller and SMC fan ramp (`asahi/g17/thermal.rs`).
struct M5ThermalState {
    max_mw: u32,
    budget_mw: u32,
    unpublished: bool,
    active: bool,
    ceiling_mw: i64,
    integral_mw: i64,
    converged_mw: i64,
    prev_temp_mc: Option<i32>,
    last_step_ns: u64,
    target_offset_mc: i32,
    target_offset_ns: u64,
    was_clamped: bool,
    fans_active: bool,
}

impl M5ThermalState {
    const FLOOR_MW: i64 = 10_000;
    const CEILING_MIN_MW: i64 = 40_000;
    const STEP_MW: i64 = 250;
    const KP: i64 = 1500;
    const KI: i64 = 50;
    const KF: i64 = 2000;
    const ENGAGE_BELOW_MC: i32 = 4_000;
    const RELEASE_HYST_MC: i32 = 3_000;
    const CLAMP_STEP_MC: i32 = 1_000;
    const CLAMP_MAX_MC: i32 = 6_000;
    const CLAMP_RECOVER_NS: u64 = 600_000_000_000;
    const FAN_START_BELOW_MC: i32 = 8_000;
    const FAN_MAX_ABOVE_MC: i32 = 2_000;
    const FAN_RELEASE_HYST_MC: i32 = 3_000;

    const fn new() -> Self {
        Self {
            max_mw: 0,
            budget_mw: 0,
            unpublished: false,
            active: false,
            ceiling_mw: 0,
            integral_mw: 0,
            converged_mw: 0,
            prev_temp_mc: None,
            last_step_ns: 0,
            target_offset_mc: 0,
            target_offset_ns: 0,
            was_clamped: false,
            fans_active: false,
        }
    }

    #[allow(clippy::too_many_arguments)]
    fn step(
        &mut self,
        target_mc: Option<i32>,
        live_budget_mw: u32,
        fallback_max_mw: u32,
        power_mw: u32,
        clamped: bool,
        cap_mw: u32,
        temp_mc: Option<i32>,
        idle: bool,
        now_ns: u64,
    ) -> (Option<u32>, Option<u32>) {
        let Some(base_target_mc) = (!idle).then_some(target_mc).flatten() else {
            self.last_step_ns = now_ns;
            self.was_clamped = false;
            self.active = false;
            self.prev_temp_mc = None;
            let pub_budget = if self.max_mw != 0 {
                if live_budget_mw != self.budget_mw {
                    self.unpublished = true;
                }
                (self.budget_mw != self.max_mw || self.unpublished).then(|| {
                    self.budget_mw = self.max_mw;
                    self.unpublished = false;
                    self.max_mw
                })
            } else {
                None
            };
            let fan_req = self.fans_active.then_some(0);
            return (pub_budget, fan_req);
        };

        if self.max_mw == 0 {
            let init_max = if i64::from(live_budget_mw) >= Self::FLOOR_MW {
                live_budget_mw
            } else if i64::from(fallback_max_mw) >= Self::FLOOR_MW {
                fallback_max_mw
            } else {
                0
            };
            if init_max != 0 {
                self.max_mw = init_max;
                self.budget_mw = init_max;
            }
        } else if live_budget_mw != self.budget_mw {
            self.unpublished = true;
        }

        let dt_ms = if self.last_step_ns == 0 {
            1000
        } else {
            (now_ns.saturating_sub(self.last_step_ns) / 1_000_000).clamp(100, 5000) as i64
        };
        self.last_step_ns = now_ns;

        let target_floor_mc = base_target_mc.saturating_sub(Self::CLAMP_MAX_MC);
        let fan_start_mc = base_target_mc.saturating_sub(Self::FAN_START_BELOW_MC);
        let fan_max_mc = base_target_mc.saturating_add(Self::FAN_MAX_ABOVE_MC);
        let fan_release_mc = fan_start_mc.saturating_sub(Self::FAN_RELEASE_HYST_MC);

        let fan_req = match temp_mc {
            Some(temp) if temp >= fan_start_mc => {
                let span = (fan_max_mc - fan_start_mc).max(1);
                let permille = ((temp - fan_start_mc) * 1000 / span).clamp(1, 1000) as u32;
                Some(permille)
            }
            Some(temp) if self.fans_active && temp < fan_release_mc => Some(0),
            None if self.fans_active => Some(0),
            _ => None,
        };

        let max_off = (base_target_mc - target_floor_mc).max(0);
        if clamped && !self.was_clamped && self.active {
            self.target_offset_mc = (self.target_offset_mc + Self::CLAMP_STEP_MC).min(max_off);
            self.target_offset_ns = now_ns;
        } else if !clamped
            && self.target_offset_mc > 0
            && now_ns.saturating_sub(self.target_offset_ns) >= Self::CLAMP_RECOVER_NS
        {
            self.target_offset_mc = (self.target_offset_mc - Self::CLAMP_STEP_MC).max(0);
            self.target_offset_ns = now_ns;
        } else {
            self.target_offset_mc = self.target_offset_mc.min(max_off);
        }
        self.was_clamped = clamped;

        if self.max_mw == 0 {
            self.active = false;
            self.prev_temp_mc = None;
            return (None, fan_req);
        }

        let maximum = i64::from(self.max_mw);
        let desired = match temp_mc {
            None => {
                self.active = false;
                self.prev_temp_mc = None;
                maximum
            }
            Some(temp) => {
                let prev = self.prev_temp_mc.replace(temp).unwrap_or(temp);
                let target = (base_target_mc - self.target_offset_mc).max(target_floor_mc);
                let error_mc = i64::from(target - temp);
                let rise_mc_per_s = i64::from((temp - prev).max(0)) * 1000 / dt_ms;
                let prop = Self::KP * error_mc / 1000;
                let ff = Self::KF * rise_mc_per_s / 1000;
                if !self.active && temp >= target - Self::ENGAGE_BELOW_MC {
                    self.active = true;
                    self.ceiling_mw = i64::from(power_mw)
                        .max(Self::CEILING_MIN_MW)
                        .clamp(Self::FLOOR_MW, maximum);
                    self.integral_mw = if self.converged_mw != 0 {
                        self.converged_mw.min(self.ceiling_mw)
                    } else {
                        self.ceiling_mw * 3 / 5
                    };
                }
                if self.active && clamped {
                    i64::from(self.budget_mw)
                } else if self.active {
                    let floor = Self::FLOOR_MW.min(self.ceiling_mw);
                    let cand = self.integral_mw + Self::KI * error_mc * dt_ms / 1_000_000;
                    let out = prop + cand - ff;
                    let out = if out > self.ceiling_mw {
                        self.integral_mw = self.ceiling_mw - prop + ff;
                        self.ceiling_mw
                    } else if out < floor {
                        self.integral_mw = floor - prop + ff;
                        floor
                    } else {
                        self.integral_mw = cand;
                        self.converged_mw = cand;
                        out
                    };
                    if out >= self.ceiling_mw
                        && temp < target - Self::ENGAGE_BELOW_MC - Self::RELEASE_HYST_MC
                    {
                        self.active = false;
                        maximum
                    } else {
                        out
                    }
                } else {
                    maximum
                }
            }
        };

        let cap = if cap_mw != 0 {
            i64::from(cap_mw).max(Self::STEP_MW)
        } else {
            maximum
        };
        let capped = desired.min(cap);
        let target_mw = if capped >= maximum {
            maximum as u32
        } else {
            (capped - capped % Self::STEP_MW) as u32
        };
        let pub_budget = (target_mw != self.budget_mw || self.unpublished).then(|| {
            self.budget_mw = target_mw;
            self.unpublished = false;
            target_mw
        });
        (pub_budget, fan_req)
    }
}

extern "C" fn sksm_idle_shrink_work_cb(ctx: *mut c_void) {
    if ctx.is_null() {
        return;
    }
    // SAFETY: `ctx` is `&Firmware`, and `Firmware`'s drop cancels and frees this work first.
    let fw = unsafe { &*(ctx.cast::<Firmware>()) };
    fw.run_sksm_idle_shrink();
}

extern "C" fn sksm_scrub_work_cb(ctx: *mut c_void) {
    if ctx.is_null() {
        return;
    }
    // SAFETY: `ctx` is `&Firmware`, and `Firmware`'s drop cancels and frees this work first.
    let fw = unsafe { &*(ctx.cast::<Firmware>()) };
    fw.run_sksm_scrub();
}

extern "C" fn feed_work_cb(ctx: *mut c_void) {
    if ctx.is_null() {
        return;
    }
    // SAFETY: `ctx` is `&Firmware`, and `shutdown()` disables this work before `Firmware` drops.
    let fw = unsafe { &*(ctx.cast::<Firmware>()) };
    fw.run_feed_work();
}

/// Lock-free host-refill & GPU-bound stream detector (stock `asahi/g17/feed.rs`).
/// Tracks firmware execution intervals (`COMMAND_TIMESTAMP_HZ` = 24 MHz) so light/refill-bound
/// streams temporarily lift CPU frequency floors and GPU-bound streams keep submitters on P-cores.
pub(crate) struct FeedDetector {
    max_refill_ticks: u64,
    min_run_ticks: u64,
    turnaround_busy_sum_ticks: u64,
    last_end: AtomicU64,
    context_end: [AtomicU64; 16],
    context_run_start: [AtomicU64; 16],
    overlap_until: AtomicU64,
    idle: AtomicU64,
    busy: AtomicU64,
    streak: AtomicU32,
    until: AtomicU64,
    bound_until: AtomicU64,
    active: AtomicBool,
    pending: AtomicBool,
    stopping: AtomicBool,
}

impl FeedDetector {
    const MAX_REFILL_PER_SEC: u64 = 500;
    const FEED_MIN_RUN_PER_SEC: u64 = 125;
    const EWMA_WINDOW: u64 = 8;
    const STREAK_ON: u32 = 8;
    const STREAK_MAX: u32 = 64;
    const FEED_LINGER_NS: u64 = 8_000_000;
    const BOUND_LINGER_NS: u64 = 20_000_000;
    const TURNAROUND_MAX_PASS_PER_SEC: u64 = 250;
    const TURNAROUND_ENTER_DIV: u64 = 16;
    const TURNAROUND_HOLD_DIV: u64 = Self::TURNAROUND_ENTER_DIV * 3;
    const OVERLAP_CONCURRENT_DIV: u64 = 4;

    const fn new_inner(counter_hz: u64, min_run_ticks: u64) -> Self {
        Self {
            max_refill_ticks: counter_hz / Self::MAX_REFILL_PER_SEC,
            min_run_ticks,
            turnaround_busy_sum_ticks: (counter_hz / Self::TURNAROUND_MAX_PASS_PER_SEC)
                * Self::EWMA_WINDOW,
            last_end: AtomicU64::new(0),
            context_end: [const { AtomicU64::new(0) }; 16],
            context_run_start: [const { AtomicU64::new(0) }; 16],
            overlap_until: AtomicU64::new(0),
            idle: AtomicU64::new(0),
            busy: AtomicU64::new(0),
            streak: AtomicU32::new(0),
            until: AtomicU64::new(0),
            bound_until: AtomicU64::new(0),
            active: AtomicBool::new(false),
            pending: AtomicBool::new(false),
            stopping: AtomicBool::new(false),
        }
    }

    #[cfg(CONFIG_KUNIT)]
    pub(crate) const fn new(counter_hz: u64) -> Self {
        Self::new_inner(counter_hz, 0)
    }

    /// Detector with stock's 8 ms sustained-run gate (`FEED_MIN_RUN_PER_SEC`), preventing
    /// short paced bursts from pinning CPU frequency floors (`asahi/g17/feed.rs:51-53`).
    pub(crate) const fn new_gated(counter_hz: u64) -> Self {
        Self::new_inner(counter_hz, counter_hz / Self::FEED_MIN_RUN_PER_SEC)
    }

    fn decay_add(sum: &AtomicU64, add: u64) -> u64 {
        let mut next = 0;
        let _ = sum.try_update(Ordering::AcqRel, Ordering::Acquire, |value| {
            next = value - value / Self::EWMA_WINDOW + add;
            Some(next)
        });
        next
    }

    pub(crate) fn note(&self, context: u32, start: u64, end: u64, now_ns: u64) {
        if start == 0 || end <= start || self.max_refill_ticks == 0 {
            return;
        }
        let slot = (context as usize) & 15;
        let global_prev = self.last_end.fetch_max(end, Ordering::AcqRel);
        let ctx_prev = self.context_end[slot].fetch_max(end, Ordering::AcqRel);
        let ctx_paced =
            ctx_prev == 0 || start >= ctx_prev.saturating_add(self.max_refill_ticks);
        let run_start = if ctx_paced {
            self.context_run_start[slot].store(start, Ordering::Release);
            start
        } else {
            let prev_start = self.context_run_start[slot].load(Ordering::Acquire);
            if prev_start == 0 || start < prev_start {
                self.context_run_start[slot].store(start, Ordering::Release);
                start
            } else {
                prev_start
            }
        };
        let paced = global_prev == 0
            || (start >= global_prev && start - global_prev >= self.max_refill_ticks);
        let pass = end - start;
        let overlap = if global_prev > ctx_prev && start < global_prev {
            end.min(global_prev) - start
        } else {
            0
        };
        if overlap.saturating_mul(Self::OVERLAP_CONCURRENT_DIV) >= pass {
            self.overlap_until
                .fetch_max(now_ns.saturating_add(Self::FEED_LINGER_NS), Ordering::AcqRel);
        }
        let prev = if start < global_prev && now_ns < self.overlap_until.load(Ordering::Acquire) {
            ctx_prev
        } else {
            global_prev
        };
        let (idle, busy) = if prev == 0 {
            (0, pass)
        } else if start >= prev {
            let gap = start - prev;
            if gap < self.max_refill_ticks {
                (gap, pass)
            } else {
                (0, pass)
            }
        } else if end > prev {
            (0, end - prev)
        } else {
            (0, 0)
        };
        let (idle_sum, busy_sum) = if idle == 0 && busy == 0 {
            (
                self.idle.load(Ordering::Acquire),
                self.busy.load(Ordering::Acquire),
            )
        } else {
            (
                Self::decay_add(&self.idle, idle),
                Self::decay_add(&self.busy, busy),
            )
        };
        let streak = if paced {
            self.streak.store(0, Ordering::Release);
            0
        } else {
            match self.streak.try_update(Ordering::AcqRel, Ordering::Acquire, |value| {
                Some((value + 1).min(Self::STREAK_MAX))
            }) {
                Ok(value) => value + 1,
                Err(_) => 0,
            }
        };
        if streak < Self::STREAK_ON {
            return;
        }
        let refill_bound = idle_sum.saturating_mul(4) >= busy_sum;
        let turnaround_div = if self.active.load(Ordering::Acquire) {
            Self::TURNAROUND_HOLD_DIV
        } else {
            Self::TURNAROUND_ENTER_DIV
        };
        let turnaround_exposed = busy_sum <= self.turnaround_busy_sum_ticks
            && idle_sum.saturating_mul(turnaround_div) >= busy_sum;
        if refill_bound || turnaround_exposed {
            if end.saturating_sub(run_start) >= self.min_run_ticks {
                self.until
                    .fetch_max(now_ns.saturating_add(Self::FEED_LINGER_NS), Ordering::AcqRel);
                if !self.active.swap(true, Ordering::AcqRel) {
                    self.pending.store(true, Ordering::Release);
                }
            }
        } else {
            self.bound_until
                .fetch_max(now_ns.saturating_add(Self::BOUND_LINGER_NS), Ordering::AcqRel);
        }
    }

    #[inline]
    pub(crate) fn wanted(&self, now_ns: u64) -> bool {
        !self.stopping.load(Ordering::Acquire) && now_ns < self.until.load(Ordering::Acquire)
    }

    #[inline]
    pub(crate) fn bound(&self, now_ns: u64) -> bool {
        !self.stopping.load(Ordering::Acquire) && now_ns < self.bound_until.load(Ordering::Acquire)
    }

    #[inline]
    pub(crate) fn gpu_bound(&self, now_ns: u64) -> bool {
        self.bound(now_ns) && !self.wanted(now_ns)
    }

    #[inline]
    pub(crate) fn take_pending(&self) -> bool {
        self.pending.swap(false, Ordering::AcqRel)
    }

    pub(crate) fn begin_shutdown(&self) {
        self.stopping.store(true, Ordering::Release);
    }
}

extern "C" fn rtkit_crashed_cb(cookie: *mut c_void, _crashlog: *const c_void, _size: usize) {
    if cookie.is_null() {
        return;
    }
    // SAFETY: `cookie` is a heap-allocated `RtkitCookie` valid until `apple_rtkit_free`.
    let c = unsafe { &*(cookie as *const RtkitCookie) };
    // SAFETY: `fw` outlives `apple_rtkit_free`.
    let fw = unsafe { &*c.fw };
    fw.crashed.store(1, Ordering::Release);
    fw.fault_count.fetch_add(1, Ordering::Relaxed);
    if fw.healthy.load(Ordering::Acquire) {
        fw.fail_stop("Aurora GPU firmware crashed; aborting in-flight fences");
    } else {
        if !fw.raw_dev.is_null() {
            // SAFETY: `raw_dev` is valid for Firmware lifetime.
            let dev: &kernel::device::Device =
                unsafe { kernel::device::Device::from_raw(fw.raw_dev) };
            dev_err!(
                dev,
                "Aurora GPU firmware crashed; aborting in-flight fences\n"
            );
        }
        fw.abort_all_slots(EIO);
    }
}

extern "C" fn rtkit_recv_early_cb(cookie: *mut c_void, ep: u8, msg: u64) -> bool {
    if cookie.is_null() {
        return false;
    }
    // SAFETY: `cookie` is live while RTKit callbacks are registered.
    let c = unsafe { &*(cookie as *const RtkitCookie) };
    // SAFETY: `fw` outlives `apple_rtkit_free`.
    let fw = unsafe { &*c.fw };
    fw.handle_msg_irq(c.is_secondary, ep, msg)
}

extern "C" fn rtkit_recv_cb(cookie: *mut c_void, ep: u8, msg: u64) {
    if cookie.is_null() {
        return;
    }
    // SAFETY: `cookie` is live while RTKit callbacks are registered.
    let c = unsafe { &*(cookie as *const RtkitCookie) };
    // SAFETY: `fw` outlives `apple_rtkit_free`.
    let fw = unsafe { &*c.fw };
    let _ = fw.handle_msg_irq(c.is_secondary, ep, msg);
}

/// Maximum firmware-requested host RTKit shared-memory buffer (64 MiB).
pub(crate) const MAX_RTKIT_SHMEM_BYTES: usize = 64 << 20;

/// Align a firmware-supplied RTKit shmem byte count up to `PAGE_SIZE` without wrapping overflow.
pub(crate) const fn rtkit_shmem_aligned_size(raw: usize) -> Option<usize> {
    if raw == 0 || raw > MAX_RTKIT_SHMEM_BYTES {
        return None;
    }
    match raw.checked_add(PAGE_SIZE - 1) {
        Some(s) => Some(s & !(PAGE_SIZE - 1)),
        None => None,
    }
}

extern "C" fn rtkit_shmem_setup_cb(
    cookie: *mut c_void,
    bfr: *mut bindings::apple_rtkit_shmem,
) -> core::ffi::c_int {
    if cookie.is_null() || bfr.is_null() {
        return EINVAL.to_errno();
    }
    // SAFETY: RTKit passes the cookie it was registered with, live until `apple_rtkit_free`.
    let c = unsafe { &*(cookie as *const RtkitCookie) };
    // SAFETY: `fw` outlives `apple_rtkit_free`.
    let fw = unsafe { &*c.fw };
    // SAFETY: RTKit passes a buffer descriptor it owns, exclusively for this call.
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
    let Some(size) = rtkit_shmem_aligned_size(b.size) else {
        return EINVAL.to_errno();
    };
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

extern "C" fn rtkit_shmem_destroy_cb(cookie: *mut c_void, bfr: *mut bindings::apple_rtkit_shmem) {
    if cookie.is_null() || bfr.is_null() {
        return;
    }
    // SAFETY: RTKit passes the cookie it was registered with, live until `apple_rtkit_free`.
    let c = unsafe { &*(cookie as *const RtkitCookie) };
    // SAFETY: `fw` outlives `apple_rtkit_free`.
    let fw = unsafe { &*c.fw };
    // SAFETY: RTKit passes a buffer descriptor it owns, exclusively for this call.
    let b = unsafe { &mut *bfr };
    if b.is_mapped && !b.iomem.is_null() {
        shim::mem_unmap(b.iomem.cast::<u8>(), false);
        b.iomem = core::ptr::null_mut();
        b.is_mapped = false;
    } else if !b.is_mapped && !b.buffer.is_null() {
        if let Some(size) = rtkit_shmem_aligned_size(b.size) {
            let va = b.iova | (fw.spec.ttb1_base & !FW_ADDR_LOW44_MASK);
            let rel = va.wrapping_sub(fw.spec.ttb1_base);
            fw.uat.unmap_kernel_fw_range(rel, size as u64);
            fw.uat.sync_and_mirror();
            let dma = b.private as usize as u64;
            shim::dma_free(fw.raw_dev, size, b.buffer.cast::<u8>(), dma);
        }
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

/// Records of the SKSM compute completion ring (completion ring 0): one 0x40-byte record per
/// compute kick firmware completed, written before the kick's stamp, on G17P as on M5 (stock
/// `ComputeCompletion` and `COMPUTE_COMPLETION_SLOTS`, g17/initdata.rs:36-75).
const COMP_RECORDS: usize = 0x800;
const COMP_RECORD_BYTES: usize = 0x40;
/// Timestamp bits of a record's start and end words (stock `COMPLETION_TIME_MASK`).
const COMP_TIME_MASK: u64 = 0x003f_ffff_ffff_ffff;

/// Where the host's walk of the compute completion ring stands (stock
/// `retirement::walk_completions`): the slot firmware writes next, every slot's control word as
/// the walk last read it, and the slots whose times firmware was still writing then, to read
/// again. Empty until the ring exists.
struct CompScan {
    next: usize,
    seen: KVec<u64>,
    unfinished: [Option<usize>; COMP_UNFINISHED],
    /// Timer counter at the last whole-ring read (`fold_compute_records`).
    resynced_at: u64,
}

/// Records of the compute completion ring a walk reads again because firmware was still
/// writing their times. Older ones are given up when more arrive: their commands then report no
/// compute ticks, as stock's do when their record never completes.
const COMP_UNFINISHED: usize = 8;

impl CompScan {
    const fn empty() -> Self {
        Self {
            next: 0,
            seen: KVec::new(),
            unfinished: [None; COMP_UNFINISHED],
            resynced_at: 0,
        }
    }

    /// Read slot `at` again on later walks, giving up the oldest such slot if need be.
    fn read_again(&mut self, at: usize) {
        if self.unfinished.contains(&Some(at)) {
            return;
        }
        self.unfinished.rotate_right(1);
        self.unfinished[0] = Some(at);
    }
}

/// M5 submission history uses buckets of 25,000 firmware ticks. Skip an
/// unavailable host clock instead of indexing the ring in unknown units.
pub(crate) fn m5_history_slot(
    counter: u64,
    frequency: u64,
    period: u64,
    count: u64,
) -> Option<usize> {
    if frequency == 0 || period == 0 || count == 0 || count > 256 {
        return None;
    }
    let ticks = crate::qos::firmware_time(counter, frequency);
    let idx = (ticks % period) / 25_000;
    (idx < count).then_some(idx as usize)
}

/// Dual-ASC bundles are firmware-private and cached. HAL300 and single-ASC
/// completion rings retain their uncached, GPU-visible upper mapping.
pub(crate) const fn sksm_ring_ptes(spec: &ChipSpec) -> (u64, u64) {
    if spec.is_sksm_v26b123() {
        (PTE_FW_SHARED_RW, PTE_GPU_FW_SHARED_RW)
    } else if spec.is_m5_family() {
        (PTE_FW_CACHED_RW, PTE_GPU_FW_SHARED_RW)
    } else {
        (PTE_FW_CACHED_RW, PTE_FW_CACHED_RW)
    }
}

/// Single-ASC objects outside the bundle. Field order unwinds a failed boot in
/// reverse allocation order so the firmware VA free list retains its ordering.
struct V26Buffers {
    views: [FwObj; 5],
    fw_area: FwObj,
    aux: FwObj,
    aon: FwObj,
    policy: FwObj,
    power_state: FwObj,
    power_cfg: FwObj,
    hwdata: FwObj,
}

struct OwnedInitData {
    _root: FwObj,
    _region_a: FwObj,
    _fwctl: FwObj,
    _log_buf: FwObj,
    _bundle: FwObj,
    _priv_cluster: FwObj,
    _hwdata_b: Option<FwObj>,
    _policy: Option<FwObj>,
    _qos: Option<FwObj>,
    _zero_page: Option<FwObj>,
    _compute_sched: Option<FwObj>,
    _pb_desc: Option<FwObj>,
    _page_pool_desc: Option<FwObj>,
    _comp_ring0: Option<FwObj>,
    _comp_ring1: Option<FwObj>,
    _lower_uma: Option<FwObj>,
    _lower_param: Option<FwObj>,
    _v26: Option<([FwObj; 6], [FwObj; 5])>,
    data: InitData,
}

/* =========================================================================
 * Top-Level Firmware Runtime
 * ========================================================================= */

struct ClassicTxState {
    prod: [u32; 12],
    /// Records kicks reserved on each channel and have not posted yet (`reserve_room`).
    reserved: [u32; 12],
    devctl_prod: u32,
}

struct SksmTxState {
    work_prod: [u32; 12],
    /// Work-ring slots kicks reserved and have not posted yet (`reserve_room`).
    work_reserved: [u32; 12],
    work_states: [*mut FwRingState; 12],
    work_rings: [*mut SksmWorkSlot; 12],
    devctl_prod: u32,
    /// DevCtl records posted, the opening one included: `devctl_prod` without the wrap.
    devctl_posted: u64,
    /// Absolute DevCtl sequence of the latest witnessed G17P scheduler release.
    control_released: u64,
}

/// Snapshot a published record and advance the local cursor. Hand the slot back
/// to SKSM before dispatch (asahi/g17/channel.rs, Events::next). Classic publishes
/// the whole batch after handling it. A full TVB queue leaves the request
/// on the ring for the worker to retry, with neither cursor advanced.
///
/// # Safety
/// The caller has observed the producer and issued a load barrier. It owns the
/// 8-byte aligned slot at `rec` and the aligned WC consumer word until publication.
#[inline]
pub(crate) unsafe fn take_event(
    rec: *const FwEventRecord,
    consumer: *mut u32,
    cons: &mut u32,
    classic: bool,
    enqueue: impl FnOnce(TvbGrowReq) -> bool,
) -> Option<(u32, [u32; 17])> {
    let next = cons.wrapping_add(1) & 0xff;
    if classic {
        *cons = next;
        // SAFETY: the caller owns this slot until the batch completes. Keep Classic's
        // four payload loads for stamps and restarts, and its full dump otherwise.
        let tag = u32::from_le(unsafe { core::ptr::read_volatile(&raw const (*rec).tag) });
        let mut words = [0; 17];
        let count = match tag {
            abi::EVENT_TAG_STAMP | abi::EVENT_TAG_RESTART => 4,
            _ => words.len(),
        };
        for (i, word) in words[..count].iter_mut().enumerate() {
            // SAFETY: `i` is within the published record.
            *word = u32::from_le(unsafe { core::ptr::read_volatile(&raw const (*rec).words[i]) });
        }
        return Some((tag, words));
    }

    /* As in G17's read_words, fetch pairs of words from the WC mapping. */
    let mut raw = [0u32; 18];
    for (i, pair) in raw.chunks_exact_mut(2).enumerate() {
        // SAFETY: nine aligned loads cover the 0x48-byte record before publication.
        let value = u64::from_le(unsafe { rec.cast::<u64>().add(i).read_volatile() });
        pair[0] = value as u32;
        pair[1] = (value >> 32) as u32;
    }
    let [tag, words @ ..] = raw;
    if tag == abi::EVENT_TAG_TVB_GROW {
        let [w0, w1, w2, w3, w4, w5, ..] = words;
        if !enqueue(TvbGrowReq {
            token: 0,
            vm_slot: w0 as i32,
            buffer_slot: w1,
            counter: w2,
            subpipe: w3,
            halt_count: u64::from(w4) | (u64::from(w5) << 32),
        }) {
            return None;
        }
    }
    *cons = next;
    /* Complete the loads before returning the slot. The WC cursor needs a
     * barrier after the store, with no cache line to clean. */
    shim::dsb_ld();
    // SAFETY: the caller is the sole consumer under event_lock.
    unsafe { core::ptr::write_volatile(consumer, cons.to_le()) };
    shim::dsb_sy();
    Some((tag, words))
}

/// Leave one slot empty so the wrapped cursors always distinguish full from empty.
pub(crate) fn devctl_try_advance(prod: u32, cons: u32, posted: u64) -> Result<(u32, u64)> {
    let next = prod.wrapping_add(1) & 0xff;
    if next == cons & 0xff {
        return Err(EBUSY);
    }
    Ok((next, posted + 1))
}

pub(crate) fn devctl_witnessed(prod: u32, cons: u32, posted: u64) -> u64 {
    let pending = u64::from(prod.wrapping_sub(cons) & 0xff);
    posted.saturating_sub(pending)
}

pub(crate) fn devctl_fence(posted: u64) -> u64 {
    posted + 1
}

struct QidPool {
    bitmap: [u64; 2], /* 128 QIDs: [0..32) and [64..96) render TA/FS pairs, [32..64) compute */
}

/// The queue a firmware restart blames: the restart record's stamp field when it names a QID,
/// else -1 (stock `RestartEventRecord`, g17/fw/channels.rs:52-60, `{tag, generation: u64, stamp:
/// i32}`, whose stamp `State::request` takes as the blamed QID when it is in `0..QIDS`, -1 being
/// no attribution, g17/recovery.rs:277-301). `stamp` is the record's third word after the tag.
pub(crate) fn restart_blamed_qid(stamp: u32) -> i32 {
    if stamp < MAX_QIDS {
        stamp as i32
    } else {
        -1
    }
}

/// What an M5 firmware restart's blame names (`m5_restart_blame`).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum M5Blame {
    /// The blamed queue is a render pair of this ASID's VM with work in flight: a suspect
    /// (`progress_verdict`), as every pair with a running render is.
    Render(u32),
    /// The blamed queue is a compute queue, which a restart does not fail.
    Compute,
    /// The blamed queue holds nothing in flight.
    Idle,
    /// No queue holds the blamed QID, or the restart blames none.
    Unowned,
}

/// What an M5 (HAL300) firmware restart's blame names. M5 firmware leaves no evidence to check
/// its blame against: its recovery record and slot mask are only logged, and no slot keys are
/// sampled (`Attribution::Firmware`, g17/initdata.rs:2315-2323, g17/recovery/attribution.rs:
/// 189-193, 241-244). Stock keeps no collateral marks on M5, so its first blame of a render pair
/// with work in flight fails that pair's VM (`marks_collateral`, `collateral_before` and
/// `note_collateral` are off on M5, g17/runtime/events.rs:256-268; `settle_blamed_render`,
/// g17/runtime/render/settle.rs:285-302; `fail_after_observation`, g17/queue/render.rs:
/// 3617-3716). Here the blamed pair is a suspect, judged by the progress rule with every pair
/// running a render (`Firmware::m5_restart_verdict`). A blamed compute queue's command is not
/// failed by the restart, and a queue with nothing in flight leaves the blame unresolved
/// (`oldest_spared` None, g17/recovery.rs:636-638). `candidates` are the queues registered as
/// the blamed QID's owner was at the event: `(fs or compute QID, TA QID or u32::MAX, ASID,
/// commands in flight)`.
pub(crate) fn m5_restart_blame(
    blamed_qid: i32,
    candidates: impl IntoIterator<Item = (u32, u32, u32, usize)>,
) -> M5Blame {
    let Ok(blamed) = u32::try_from(blamed_qid) else {
        return M5Blame::Unowned;
    };
    let Some((_, aux, asid, in_flight)) = candidates
        .into_iter()
        .find(|&(qid, aux, _, _)| qid == blamed || aux == blamed)
    else {
        return M5Blame::Unowned;
    };
    if aux == u32::MAX {
        /* Not stock: stock marks a blamed compute queue's VM guilty for good (`recovery_guilty`,
         * g17/status.rs:31), and every later restart then fails its in-flight work as guilty
         * (g17/recovery.rs:659-669). M5 firmware blamed an innocent's compute queue for another
         * VM's render hang (the J714s's integ-2 watchdog row, render-shared, gen 2), and stock's
         * mark would have cost that innocent its device. A compute queue that really hangs is
         * caught by the SKSM watchdog with a ContextKill (that row's compute steps), so a blamed
         * compute queue makes nobody a suspect here. */
        M5Blame::Compute
    } else if in_flight == 0 {
        M5Blame::Idle
    } else {
        M5Blame::Render(asid)
    }
}

struct SlotEntry {
    slot: Arc<StampSlot>,
    m5_compute: bool,
    user_stamp_cpu: usize,
    asid: u32,
    aux_qid: u32,
    /// Unique per registration (`register_slot`): tells a QID's owners apart.
    reg_gen: u64,
    /// How the progress watchdog watches the slot (`check_progress`).
    watch: Option<ProgressWatch>,
    /// The tiling stamp the watchdog last read (`ProgressWatch::tiling_stamp_cpu`).
    tiling_seen: u32,
    /// SKSM: the watchdog's account of the slot's oldest pending command (`check_sksm_head`).
    head: HeadWatch,
}

/// The SKSM watchdog's account of one queue's oldest pending command, as stock keeps one per
/// scheduler job (`Timeout`, g17/job.rs:520-535): when it reached the head, when it expires
/// next, and the renewals it had.
#[derive(Clone, Copy, Default)]
pub(crate) struct HeadWatch {
    /// The head this account is for (`StampSlot::progress_since`); 0 for none.
    since: u64,
    pub(crate) next_expiry: u64,
    /// When the command first reached the head, from which its allowance counts: `since`,
    /// unless a restart published it again (`sksm_head_watch`).
    pub(crate) origin: u64,
    /// A restart published it again, and its next expiry renews it without counting.
    pub(crate) replayed: bool,
    pub(crate) shared: u8,
    pub(crate) deferrals: u8,
    pub(crate) excused: u32,
    /// The execution renewals a long job had (stock `execution_renewals`).
    pub(crate) execution: u8,
}

impl HeadWatch {
    /// What the account has granted, kept with the command (`StampSlot::set_head_watch`).
    pub(crate) fn account(&self) -> crate::fence::WatchAccount {
        crate::fence::WatchAccount {
            origin: self.origin,
            shared: self.shared,
            deferrals: self.deferrals,
            excused: self.excused,
            execution: self.execution,
        }
    }
}

/// The account of a command that became the head of its queue at `since`, its first expiry a
/// poll later. One a restart took and published again comes with the account it had (`carried`,
/// `StampSlot::take_head_carry`): its renewals and the time its allowance counts from stay, and
/// its next expiry is free, as stock keeps a job's timeout data across its replay and lets the
/// first expiry after it pass (`take_replay_timeout`, g17/job.rs:618-621,
/// g17/completion.rs:784-824). Starting it over gave a hung command a second allowance and a
/// second thirty seconds of sharing renewals after every restart.
pub(crate) fn sksm_head_watch(
    since: u64,
    carried: Option<crate::fence::WatchAccount>,
    poll_ns: u64,
) -> HeadWatch {
    let mut head = HeadWatch {
        since,
        next_expiry: since.saturating_add(poll_ns),
        origin: since,
        ..HeadWatch::default()
    };
    if let Some(a) = carried {
        head.origin = a.origin;
        head.replayed = true;
        head.shared = a.shared;
        head.deferrals = a.deferrals;
        head.excused = a.excused;
        head.execution = a.execution;
    }
    head
}

/// Why the SKSM watchdog renewed a head (`sksm_renewal`).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum Renewal {
    /// Inside the allowance its queue asked for.
    Allowance,
    /// A long job past its allowance (`renew_execution`).
    Execution,
    /// The first expiry after a restart published it again.
    Replayed,
    /// The GPU is shared.
    Shared,
    /// Behind another VM's older command that is inside its own longer allowance.
    Excused,
    /// Behind another VM's older command.
    Deferred,
    /// Behind another VM's older command, past its deferrals: that one's watchdog settles it.
    Waiting,
}

/// Whether the SKSM watchdog renews a head at an expiry (`Firmware::check_sksm_head`), and why,
/// by stock G17's rules in their order (`false_timeout`, g17/job.rs:612-660; g17/timeout.rs): a
/// head a restart published again passes its first expiry (`HeadWatch::replayed`); it has been
/// at the head `at_head_ms` of its queue's `allowance_ms`; it is a `long` job, one that traces
/// rays or builds acceleration structures (`Validated::long_job`); the GPU is `shared` by the
/// sharing rule; `blocker` is another VM's older pending command, `Some(true)` while that one is
/// inside its own longer allowance. Counts the renewal in `head`.
pub(crate) fn sksm_renewal(
    head: &mut HeadWatch,
    at_head_ms: u64,
    allowance_ms: u32,
    long: bool,
    shared: bool,
    blocker: Option<bool>,
) -> Option<Renewal> {
    if core::mem::take(&mut head.replayed) {
        return Some(Renewal::Replayed);
    }
    if at_head_ms < u64::from(allowance_ms) {
        if allowance_ms > SKSM_DEFAULT_ALLOWANCE_MS {
            head.shared = (head.shared + 1).min(SKSM_SHARED_RENEWALS);
        }
        return Some(Renewal::Allowance);
    }
    /* A long job gets four more polls, ten seconds in all (`renew_execution`,
     * g17/timeout.rs:151-157). */
    if long && head.execution < SKSM_EXECUTION_RENEWALS {
        head.execution += 1;
        return Some(Renewal::Execution);
    }
    if shared && head.shared < SKSM_SHARED_RENEWALS {
        head.shared += 1;
        return Some(Renewal::Shared);
    }
    match blocker {
        None => None,
        Some(true) if head.excused < SKSM_EXCUSE_LIMIT => {
            head.excused += 1;
            Some(Renewal::Excused)
        }
        Some(_) if head.deferrals < SKSM_MAX_RENEWALS => {
            head.deferrals += 1;
            Some(Renewal::Deferred)
        }
        Some(_) => Some(Renewal::Waiting),
    }
}

/// What a G17P firmware restart settled on (`Firmware::g17p_restart_verdict`): the ASIDs whose
/// VMs are guilty, one bit each.
struct G17pVerdict {
    guilty: u64,
    /// Only slots registered before this (`SlotEntry::reg_gen`) are blamed by ASID: the fault's
    /// registration point for a page fault, else the verdict's. An ASID changes owner only once
    /// no slot names it, so a later registration naming it is another VM's.
    before: u64,
}

/// Where a G17P restart's blame fell (`Firmware::g17p_restart_verdict`).
#[derive(Clone, Copy)]
enum Blame {
    /// Confirmed, or blamed again: the VM's work fails with EIO and the VM is lost.
    Guilty(u32),
    /// Unconfirmed, the first time: the VM's work is discarded with everyone's, the VM kept.
    Collateral(u32),
    /// The progress rule over the running renders (`progress_verdict`).
    Running(Progress),
    None,
}

/// The progress rule's verdict at a G17P or M5 restart (`g17p_progress_verdict`,
/// `progress_verdict`), as ASID bit masks: the suspected VMs, those guilty among them, and those
/// whose VM had failed before.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) struct Progress {
    pub(crate) suspects: u64,
    pub(crate) guilty: u64,
    pub(crate) failed: u64,
}

/// The progress rule at an M5 restart over the suspected render pairs: each with a running
/// render (tiler started, fragment end unwritten), and the blamed pair with work in flight
/// (`m5_restart_blame`). `(asid, repeated, failed)` for each, `repeated` when the pair was
/// suspected at the previous restart too and none of its work ran to its end since
/// (`StampSlot::running_before`), `failed` when its VM had failed before. Each such VM is
/// suspected. Those whose VM had failed come first and alone are guilty, as stock's `culprit`
/// takes a VM an earlier recovery found guilty (g17/runtime/render/recovery.rs:116-132); else
/// those with a repeated pair are. A hang never retires its render, so its pair is running at
/// each restart without progress in between; an innocent's work runs and retires between them.
/// The cost: a slow innocent whose renders are running at two restarts in a row, its pair
/// retiring nothing in between, is convicted. `None` without a suspect.
pub(crate) fn progress_verdict(
    running: impl IntoIterator<Item = (u32, bool, bool)>,
) -> Option<Progress> {
    let mut v = Progress {
        suspects: 0,
        guilty: 0,
        failed: 0,
    };
    for (asid, repeated, failed) in running {
        let bit = 1u64 << (asid & 63);
        v.suspects |= bit;
        if repeated {
            v.guilty |= bit;
        }
        if failed {
            v.failed |= bit;
        }
    }
    if v.failed != 0 {
        v.guilty = v.failed;
    }
    (v.suspects != 0).then_some(v)
}

/// The progress rule at a G17P restart over the render pairs with a running render, `(asid,
/// tiler start, repeated, failed)` for each, as `progress_verdict` takes them. Each such VM is
/// suspected, but only one can be guilty, as stock picks its suspect (`culprit`,
/// g17/runtime/render/recovery.rs:116-132): every VM that had failed before, else the VM whose
/// render's tiler started first, when one of its pairs was running at the previous restart too
/// with none of its work run to its end since. A later render waits behind that one: a VM whose
/// render is starved behind a hang at two restarts in a row is not convicted for it.
pub(crate) fn g17p_progress_verdict(
    running: impl IntoIterator<Item = (u32, u64, bool, bool)>,
) -> Option<Progress> {
    let mut v = Progress {
        suspects: 0,
        guilty: 0,
        failed: 0,
    };
    let mut repeated = 0u64;
    let mut first: Option<(u64, u32)> = None;
    for (asid, start, rep, failed) in running {
        let bit = 1u64 << (asid & 63);
        v.suspects |= bit;
        if rep {
            repeated |= bit;
        }
        if failed {
            v.failed |= bit;
        }
        if first.is_none_or(|(s, _)| start < s) {
            first = Some((start, asid));
        }
    }
    v.guilty = if v.failed != 0 {
        v.failed
    } else {
        first.map_or(0, |(_, asid)| repeated & (1u64 << (asid & 63)))
    };
    (v.suspects != 0).then_some(v)
}

/// What the device's work did lately, for the SKSM watchdog's sharing rule: the newest
/// publication ordinal any slot retired and when, and when any slot last retired a command.
#[derive(Clone, Copy, Default)]
struct RetireFacts {
    newest: u64,
    newest_at: u64,
    retired_at: u64,
}

/// One SKSM head's poll (`Firmware::check_sksm_head`).
enum SksmHead {
    Idle,
    /// Renewed, or not expired: look again then (ns).
    Next(u64),
    TimedOut(SksmTimeout),
}

/// A command the SKSM watchdog stopped renewing, and the VM it fails.
struct SksmTimeout {
    asid: u32,
    ev: u32,
    render: bool,
    kill_ctx: Option<Arc<crate::queue::SksmContext>>,
    at_head_ms: u64,
    allowance_ms: u32,
    shared: u8,
    deferrals: u8,
    excused: u32,
    failed_commands: usize,
}

/// Marks the cookie of a ContextKill the watchdog posts (`report_sksm_timeout`) apart from the
/// teardown's (`(qid + 1) | (submitted + 1) << 16`).
const SKSM_WATCHDOG_KILL: u64 = 1 << 63;

/// Stock G17's watchdog polls a job [`SKSM_POLL_MS`] after it reached the head of its queue and
/// every poll after that (`POLL_MS`, g17/timeout.rs:15-21).
const SKSM_POLL_MS: u32 = 2000;
/// The allowance of a queue that asked for none (`DEFAULT_ALLOWANCE_MS`, g17/timeout.rs:58-60).
const SKSM_DEFAULT_ALLOWANCE_MS: u32 = SKSM_POLL_MS;
/// The longest allowance a queue gets: stock's `compute_timeout_max_ms` default
/// (asahi_core.rs:200-203).
const SKSM_ALLOWANCE_MAX_MS: u32 = 30_000;
/// Polls a job is renewed while the GPU is shared (`SHARED_RENEWALS`, g17/timeout.rs:158-165).
const SKSM_SHARED_RENEWALS: u8 = 14;
/// Polls a long job is renewed on top of its allowance: native ray traversal and AS builds can
/// exceed one poll (`EXECUTION_RENEWALS`, g17/timeout.rs:17-22).
const SKSM_EXECUTION_RENEWALS: u8 = 4;
/// Some command retired this recently: the GPU is live (`LIVENESS_NS`, g17/timeout.rs:167-170).
const SKSM_LIVENESS_NS: u64 = 5_000_000_000;
/// Polls a job waiting behind another VM's older work is deferred (`MAX_RENEWALS`,
/// g17/timeout.rs:10).
const SKSM_MAX_RENEWALS: u8 = 8;

/// The watchdog allowance of a queue that asked for `requested_ms` (0: none): never below the
/// default, never above the maximum (stock `allowance_ms`, g17/timeout.rs:62-67).
pub(crate) const fn sksm_allowance_ms(requested_ms: u32) -> u32 {
    let ms = if requested_ms < SKSM_ALLOWANCE_MAX_MS {
        requested_ms
    } else {
        SKSM_ALLOWANCE_MAX_MS
    };
    if ms > SKSM_DEFAULT_ALLOWANCE_MS {
        ms
    } else {
        SKSM_DEFAULT_ALLOWANCE_MS
    }
}

/// Polls a waiting job may be excused behind another VM's command inside that one's allowance
/// (`excuse_limit`, g17/timeout.rs:135-141): the longest allowance in whole polls.
const SKSM_EXCUSE_LIMIT: u32 = SKSM_ALLOWANCE_MAX_MS.div_ceil(SKSM_POLL_MS);

/// How the progress watchdog watches a Classic slot (`Firmware::check_progress`): a pipe or
/// pair whose oldest pending command makes no progress for `timeout_ms` fail-stops the GPU, as
/// stock G16 fail-stops on its administrative completion-stamp deadline (`check_hangs`,
/// g16/recovery.rs:196-300).
#[derive(Clone)]
pub(crate) struct ProgressWatch {
    pub(crate) timeout_ms: u32,
    /// A render pair's tiling (TA) stamp cell, whose moves are progress too, as in stock's
    /// progress pass (g16/poll.rs:2055-2091); 0 for a compute pipe.
    pub(crate) tiling_stamp_cpu: usize,
    /// For the log: the pair's or pipe's id.
    pub(crate) unit: u32,
    /// SKSM: watched as stock G17's scheduler watchdog watches a job (`check_sksm_head`), not
    /// by the Classic deadline; `timeout_ms` is then unused.
    pub(crate) sksm: Option<SksmWatch>,
}

/// What the SKSM watchdog needs of a queue's slot besides the slot itself.
#[derive(Clone)]
pub(crate) struct SksmWatch {
    pub(crate) render: bool,
    /// M5 compute: the slot's context, held by `Arc` so its scheduler page stays alive across
    /// `report_sksm_timeout()` and its `ContextKill` serializes with `Queue::drop`.
    pub(crate) kill_ctx: Option<Arc<crate::queue::SksmContext>>,
}

struct KilledCookies {
    ring: [u64; 64],
    head: usize,
}

/// Words of a statistics-ring record and records in the ring (stock `g17/fw/channels.rs:30-34`
/// `EVENT_WORDS`, `STATISTICS_SLOTS`).
const STATS_RECORD_BYTES: usize = 18 * 4;
const STATS_RECORDS: u32 = 256;
/// The SKSM statistics ring from its ring state: status A + 0xafac0 and + 0x280 (stock
/// `g17/fw/initdata.rs:366-376` `status::STATS_RING`, `STATS_STATE`; `initdata.rs` points firmware
/// at both).
const STATS_RING_FROM_STATE: usize = 0xafac0 - 0x280;

/// Statuses of a reported performance state (stock `g17/telemetry.rs:12-14`).
const PSTATE_UNAVAILABLE: u32 = 0;
pub(crate) const PSTATE_VALID: u32 = 1;
pub(crate) const PSTATE_STALE: u32 = 2;
/// [`FwPstate::view`]: the cores read power-gated, so the GPU runs at state 0 (off).
pub(crate) const PSTATE_GATED: u32 = 1 << 10;
/// [`FwPstate::cutoff`] without a cutoff.
const STATS_NO_CUTOFF: u32 = u32::MAX;

/// The performance state firmware reports in its statistics records, for fdinfo, kept as stock's
/// `Telemetry` keeps it (`g17/telemetry.rs`, `g17/channel.rs` `Rings`).
struct FwPstate {
    /// Bits 7:0: the state; 9:8: its status (`PSTATE_*`); [`PSTATE_GATED`].
    view: AtomicU32,
    /// The cores read powered at the last observation (stock `Rings::statistics_powered`).
    powered: AtomicBool,
    /// Ring index up to which the records were queued before the cores powered up again: they
    /// are not taken, per firmware role (stock `Rings::statistics_cutoff`).
    cutoff: [AtomicU32; 2],
}

impl FwPstate {
    const fn new() -> Self {
        Self {
            view: AtomicU32::new(PSTATE_UNAVAILABLE << 8),
            powered: AtomicBool::new(true),
            cutoff: [const { AtomicU32::new(STATS_NO_CUTOFF) }; 2],
        }
    }

    fn update(&self, f: impl Fn(u32) -> u32) {
        let mut v = self.view.load(Ordering::Acquire);
        while let Err(now) =
            self.view
                .compare_exchange_weak(v, f(v), Ordering::AcqRel, Ordering::Acquire)
        {
            v = now;
        }
    }

    /// End the epoch: a state that was valid is stale (stock `Telemetry::invalidate`), and with
    /// `gated` the cores run at no state (`Telemetry::gate`).
    fn end_epoch(&self, gated: bool) {
        self.update(|v| {
            let status = (v >> 8) & 3;
            let status = if status == PSTATE_UNAVAILABLE {
                status
            } else {
                PSTATE_STALE
            };
            (v & 0xff) | (status << 8) | if gated { PSTATE_GATED } else { 0 }
        });
    }
}

/// The state a statistics record reports, from its words 0, 1 and 3: `None` for a record that
/// is not a performance state report (tag 0x1b), `Some(None)` for a report stock does not use
/// (its two state words differ, or the state is not in `1..=max_pstate`), and `Some(Some(state))`
/// (stock `Telemetry::record`, `g17/telemetry.rs:264-275`).
pub(crate) fn pstate_report(words: [u32; 3], max_pstate: u32) -> Option<Option<u32>> {
    let [tag, state, check] = words;
    (tag == 0x1b).then_some((state == check && state != 0 && state <= max_pstate).then_some(state))
}

/// What fdinfo prints for the state frequencies `mhz` (state 0 off) and the state `view` holds:
/// the frequency the GPU runs at, while known, and the highest, in Hz (stock `Reader::frequency`,
/// `StateFrequencies`, `g17/stats.rs:33-80`). `None` without a frequency.
pub(crate) fn state_frequency(mhz: &[u32], view: u32) -> Option<(Option<u64>, u64)> {
    let max = u64::from(*mhz.iter().max().filter(|&&m| m != 0)?) * 1_000_000;
    let (status, state) = if view & PSTATE_GATED != 0 {
        (PSTATE_VALID, 0)
    } else {
        ((view >> 8) & 3, view & 0xff)
    };
    let hz = mhz
        .get(state as usize)
        .filter(|&&m| m != 0)
        .map_or(0, |&m| u64::from(m) * 1_000_000);
    Some((
        (status == PSTATE_VALID && (hz != 0 || state == 0)).then_some(hz),
        max,
    ))
}

#[pin_data(PinnedDrop)]
pub(crate) struct Firmware {
    raw_dev: *mut bindings::device,
    spec: &'static ChipSpec,
    profile: &'static AbiProfile,
    uat: Arc<Uat>,
    /// The device's GPU memory ledger (`gem::Ledger::pressed`).
    ledger: Arc<crate::gem::Ledger>,
    #[pin]
    _cached_pool: kernel::debugfs::File<CachedPoolView>,
    pool: Arc<FwPool>,
    _sgx: IoRegion,
    _asc: IoRegion,
    sgx_phys: u64,
    sgx_base: *mut u8,
    sgx_size: u64,
    asc_base: *mut u8,
    asc_size: u64,
    mbox_pri: *mut AppleMbox,
    mbox_sec: *mut AppleMbox,

    rtk_pri: AtomicU64,
    rtk_sec: AtomicU64,
    /// Active callers borrowing `rtk_pri`; drained in `shutdown()` before `apple_rtkit_free`.
    rtk_users: AtomicU32,
    cookie_pri: AtomicU64,
    cookie_sec: AtomicU64,
    rtkit_iova_cursor: AtomicU64,

    /* Lockless fast-path pointers published once at boot (safe in hard-IRQ!) */
    event_state_ptr: AtomicU64,
    event_ring_ptr: AtomicU64,
    sec_event_state_ptr: AtomicU64,
    sec_event_ring_ptr: AtomicU64,
    /// Primary & secondary SKSM trace ring states (`status_a + 0x240`, 512 records).
    trace_state_ptr: AtomicU64,
    sec_trace_state_ptr: AtomicU64,
    stats_state_ptr: AtomicU64,
    /// The secondary firmware's statistics ring state (SKSM), 0 without one.
    sec_stats_state_ptr: AtomicU64,
    /// A drain of the statistics rings is under way: the primary's and secondary's event passes
    /// may run at once, and one drain at a time reads the records.
    stats_draining: AtomicBool,
    /// Monotonic timestamp (ns) of the last hard-IRQ trace/stats/MMIO report drain.
    last_report_drain_ns: AtomicU64,
    /// The frequency of each performance state the statistics records name, MHz; `None` where
    /// they are not read.
    state_mhz: Option<&'static [u32]>,
    pstate: FwPstate,
    priv_cpu_ptr: AtomicU64,
    priv_gpu_va: AtomicU64,
    classic_sched_ctx_va: AtomicU64,
    sksm_zero_cpu: AtomicU64,
    sksm_csched_va: AtomicU64,
    /// SKSM: the QoS table and its accounting (`sksm_qos_publish`).
    sksm_qos: Arc<SksmQos>,
    sksm_pp_cpu: AtomicU64,
    sksm_pb_cpu: AtomicU64,
    sksm_bundle_cpu: AtomicU64,
    sksm_policy_cpu: AtomicU64,
    m5_status_cfg_cpu: AtomicU64,
    /// Lockless seqlock cache of M5 submission-history `(gen, period, count)` so kicks avoid
    /// 4 WC reads (`seq == 0` empty, even `seq > 0` valid, odd `seq` writer updating).
    m5_hist_seq: AtomicU32,
    m5_hist_gen: AtomicU32,
    m5_hist_period: AtomicU64,
    m5_hist_count: AtomicU64,
    #[pin]
    clpc_ctx: SpinLockIrq<Option<Arc<shim::ClpcGuard>>>,
    /// Host-refill CPU frequency floor detector and actuator (`run_feed_work`).
    feed: FeedDetector,
    feed_qos: AtomicU64,
    feed_work: AtomicU64,
    feed_applied: AtomicBool,
    rx_util_applied: AtomicI32,
    /// Capacity-derived `uclamp_min` floor for blocking syncobj wait hints (`top_cpu_util_min`).
    wait_util_min: u32,
    /// Capacity-derived `uclamp_min` floor for `aurora_backlog` kthreads (`backlog_cpu_util_min`).
    backlog_util_min: u32,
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
    /// Both ASC CPUs are stopped (`shutdown`): firmware runs nothing any more.
    halted: AtomicBool,
    fault_count: AtomicU64,
    fw_event_log_budget: AtomicU32,
    fw_event_log_last_tick: AtomicU64,
    reset_gen: AtomicU64,
    classic_recovery_work: AtomicU64,
    /// Classic: sweeps drained quarantined pipes in task context (`classic_reclaim_work_cb`).
    classic_reclaim_work: AtomicU64,
    /// The Classic p-state governor (`classic_power_service`): its state, its work, the GLOBALS
    /// object it publishes the selectors in, and the start of its clock.
    #[pin]
    classic_power: SpinLockIrq<ClassicPower>,
    classic_power_work: AtomicU64,
    /// Classic: zeroes render pairs given back by a VM (`run_classic_scrub`).
    classic_scrub_work: AtomicU64,
    /// The `power_now` before which a publication changes nothing in the governor
    /// (`Governor::steady_until`, with its window's close armed); 0 when it may.
    classic_power_steady: AtomicU64,
    classic_globals_cpu: AtomicU64,
    power_epoch: Instant<Monotonic>,
    classic_recovery_active: AtomicBool,
    /// Classic: the progress watchdog (`check_progress`), armed while work is in flight.
    progress_watchdog: AtomicU64,
    /// Sends the DRM wedged uevent after a fail-stop, in task context (`report_wedged_work_cb`).
    wedged_work: AtomicU64,
    kick_in_flight: AtomicU32,
    classic_last_fault_info: AtomicU64,
    classic_last_fault_addr: AtomicU64,
    classic_last_blamed_qid: AtomicI32,
    /// The registration (`SlotEntry::reg_gen`) the blamed QID named when the fault was
    /// reported; 0 for none. A recovery blames that registration only, never a later owner.
    classic_last_blamed_gen: AtomicU64,
    /// The first registration (`SlotEntry::reg_gen`) made after the fault was reported; 0 for
    /// none. An ASID changes owner only once no slot names it, so a recovery blames by ASID
    /// only registrations older than this, never a VM the ASID was bound to since.
    classic_last_fault_gen: AtomicU64,
    /// Source of `SlotEntry::reg_gen`, taken under `slots`.
    slot_reg_gen: AtomicU64,
    /// Dedicated `sched_set_fifo_low` RT worker for `sksm_event_work` and `event_pass_work`.
    sksm_rt_worker: AtomicU64,
    sksm_event_work: AtomicU64,
    sksm_parked: AtomicBool,
    /// SKSM: an event pass run on request (`request_event_pass`), as stock's `queue_events`.
    event_pass_work: AtomicU64,
    /// The idle shrink of the SKSM graph pools (`run_sksm_idle_shrink`).
    sksm_shrink_work: AtomicU64,
    /// The scrub of the bulks VMs gave back to the SKSM graph pools (`run_sksm_scrub`).
    sksm_scrub_work: AtomicU64,
    /// Posts channel-error acks the DevCtl ring refused, reaps consumed ones, and reports the
    /// cores after them (`channel_ack_work_cb`).
    channel_ack_work: AtomicU64,
    /// SKSM: reads the stamps of commands firmware finished again while their stamps lag the
    /// event that reported them (`rescan_stamps`).
    stamp_rescan: AtomicU64,
    /// M5: the release of the core gating hold once the GPU idles (`run_m5_gating_idle`), and
    /// the timer count of the last retirement it measures the idle time from.
    m5_idle_work: AtomicU64,
    m5_last_busy: AtomicU64,
    /// M5: 1 Hz thermal power-budget governor, SMC fan ramp, and CLPC power reporting.
    m5_thermal_work: AtomicU64,
    m5_thermal_armed: AtomicBool,
    m5_thermal_active: AtomicBool,
    m5_thermal_last_activity_ns: AtomicU64,
    #[pin]
    m5_thermal: Mutex<M5ThermalState>,
    /// G17P: a registration's power release did not retire, so the next render gives the power
    /// back again (stock `registration_power_release_pending`).
    render_release_pending: AtomicBool,
    sksm_pb_token: AtomicU64,
    sksm_pblock_cpu: [AtomicU64; MAX_QIDS as usize],
    /// The QueueRecord firmware runs each SKSM QID from, named by a `ChannelErrorAck`.
    sksm_queue_va: [AtomicU64; MAX_QIDS as usize],

    #[pin]
    init_store: Mutex<Option<OwnedInitData>>,
    /// Registered DRM device for the wedged uevent and TVB growth, until `shutdown`.
    #[pin]
    wedge_target: Mutex<Option<ARef<crate::driver::AuroraDrmDevice>>>,
    #[pin]
    classic_boot_graph: Mutex<Option<FwObj>>,
    #[pin]
    classic_base_bound: Mutex<ScsBinding>,
    #[pin]
    classic_comp_pipes: Mutex<[Option<KBox<ClassicCompPipe>>; CLASSIC_COMP_MAX_PIPES]>,
    #[pin]
    classic_render_pipes: Mutex<ClassicRenderPipePool>,
    #[pin]
    quarantined_classic_comp: Mutex<[Option<ClassicCompQuarantine>; CLASSIC_COMP_MAX_PIPES]>,
    #[pin]
    quarantined_classic_render: Mutex<[Option<ClassicRenderQuarantine>; CLASSIC_RENDER_MAX_PAIRS]>,
    /// Quarantined Classic pipes an event pass sweeps the quarantine for.
    classic_quarantine_waiting: QuarantineWaiting,
    #[pin]
    classic_engine_track: Mutex<ClassicEngineTrack>,
    /// Classic: what firmware's UMA manager table names for each SCS unit's slot
    /// (`classic_scs_bind`).
    #[pin]
    classic_scs_bound: Mutex<[ScsBinding; crate::vm::CLASSIC_SCS_UNITS]>,
    /// The firmware's event passes, for work that waits on the next one: a command whose M5
    /// install firmware has not consumed yet (`Queue::install_m5_compute`). Each event pass
    /// notifies it, as each of stock's notifies its `progress` domain
    /// (g17/runtime/events.rs:725-735, g17/runtime.rs:5299-5304).
    progress: shim::Progress,
    /// A18 Pro: renders with mesh shading run for one VM at a time (`admit_mesh`).
    #[pin]
    mesh_admission: Mutex<Admission<Job>>,
    /// `mesh_admission` holds or waits for something: compute must ask it.
    mesh_busy: AtomicBool,
    #[pin]
    sksm_comp_graphs: Mutex<IdlePool<KBox<crate::queue::SksmComputeGraph>, SKSM_COMP_GRAPH_SLOTS>>,
    /// The scheduler pages of contexts firmware killed, each kept until every QID that named it
    /// is bound to another page (`KilledSchedPages`).
    #[pin]
    killed_sched_pages: Mutex<KilledSchedPages>,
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
    /// The quarantined SKSM graphs an event pass sweeps the quarantine for.
    sksm_quarantine_waiting: QuarantineWaiting,
    /// Closed contexts' ContextKills held while other contexts' work runs (`kill_or_hold`).
    #[pin]
    held_kills: Mutex<KVec<HeldKill>>,
    /// When the last held kill went beside other contexts' compute (`KillNow::Beside`).
    kill_beside_at: AtomicU64,
    /// SKSM queues open, each of which may need a render graph for its first render pair
    /// (`render_pair_demand`).
    sksm_queues: AtomicU32,
    #[pin]
    /* M5 Max: the queues holding a second render pair, claimed or bound
     * (`queue::Queue::try_claim_render_sibling`). Taken before a queue's lock is tried
     * (`reclaim_render_siblings`), or via `try_lock()` only when a queue's lock is held. */
    render_sibling_owners: Mutex<KVec<crate::queue::SiblingOwner>>,
    #[pin]
    /* GPU VA of the render graphs' grown target objects (`target.rs`). A leaf lock: held only
     * to pick or give back a range. */
    sksm_target_arena: Mutex<VaArena>,
    #[pin]
    /* GPU VA of the compute pools grown for an M5 plan (`target.rs`); on G17P the first gap of
     * the pool window (`G17P_POOL_WINDOW`). A leaf lock. */
    m5_pool_arena: Mutex<VaArena>,
    /// The arena M5 render pools take their VA from (`queue::M5_RENDER_POOL_ARENA`); on G17P the
    /// second gap of the pool window (`G17P_POOL_WINDOW`).
    #[pin]
    sksm_render_pool_arena: Mutex<VaArena>,
    #[pin]
    sksm_tvb_queue: SpinLockIrq<TvbGrowQueue>,
    #[pin]
    classic_tx: Mutex<ClassicTxState>,
    /// Classic: the renders published on the device, every queue and VM, for a render's work UUID
    /// (stock's engine-wide `draw`, g16/engine.rs:4116).
    classic_draws: AtomicU64,
    /// Classic: the compute commands published on the device, for a command's compute index
    /// (stock's engine-wide ordinal `n`, g16/engine.rs:3840).
    classic_computes: AtomicU64,
    /// Classic: the renders running InitBM in flight on the device, every queue and VM
    /// (`StampSlot::note_initbm`), stock's live flights carrying `InitBM`.
    classic_initbm_live: Arc<AtomicU32>,
    #[pin]
    sksm_tx: Mutex<SksmTxState>,
    #[pin]
    qids: SpinLockIrq<QidPool>,
    qid_ts: [AtomicU64; MAX_QIDS as usize],
    #[pin]
    killed_cookies: SpinLockIrq<KilledCookies>,
    #[pin]
    channel_acks: SpinLockIrq<ChannelAcks>,
    /// Serializes posting `channel_acks`, so an ack taken off the queue is posted before anyone
    /// else finds the queue empty (`post_channel_error_acks`).
    #[pin]
    channel_ack_post: Mutex<()>,
    /// Set once the first SKSM event 7 of this boot is logged in full.
    event7_logged: AtomicBool,
    #[pin]
    slots: SpinLockIrq<[Option<SlotEntry>; MAX_QIDS as usize]>,
    #[pin]
    event_lock: SpinLockIrq<()>,
    /// CPU address of the SKSM compute completion ring, 0 on Classic (`fold_compute_records`).
    comp_records_cpu: AtomicU64,
    /// Taken before `slots`.
    #[pin]
    comp_scan: SpinLockIrq<CompScan>,
    /// Open DRM client files (`AuroraFile` instances); checked by Stage A quiescence.
    open_files: AtomicU32,
    /// Stage A controlled same-driver warm restart state machine across deep sleep.
    #[pin]
    stage_a: Mutex<crate::sleep::StageAController>,
    /// Commit-time sleep stop handle allocated in `.prepare` and finished in `.complete`.
    stage_a_commit: AtomicU64,
    /// GFX PMGR power state word captured at commit-time stop for post-wake restore.
    stage_a_saved_ps: AtomicU32,
    /// Set while Stage C live-client deep sleep drains work and holds the device suspended.
    sleep_paused: AtomicBool,
    /// Monotonic warm-restart sleep epoch: live SKSM render pairs forget hardware
    /// registrations when this advances (stock `g17/sleep.rs:630`).
    sleep_epoch: AtomicU64,
}

/// RAII open-client counter guard held by [`crate::file::AuroraFile`].
pub(crate) struct ClientOpenGuard(Arc<Firmware>);

impl Drop for ClientOpenGuard {
    fn drop(&mut self) {
        self.0.open_files.fetch_sub(1, Ordering::AcqRel);
    }
}

// SAFETY: All interior pointers are synchronized by atomics, leaf SpinLockIrq, or Mutex.
unsafe impl Send for Firmware {}
// SAFETY: Concurrent access is strictly synchronized.
unsafe impl Sync for Firmware {}

/// Active-user guard keeping `rtk_pri` live across an RTKit call until `Firmware::shutdown()`
/// drains `rtk_users` to zero before calling `apple_rtkit_free()`.
struct RtkGuard<'a> {
    fw: &'a Firmware,
    ptr: *mut bindings::apple_rtkit,
}

impl Drop for RtkGuard<'_> {
    fn drop(&mut self) {
        self.fw.rtk_users.fetch_sub(1, Ordering::Release);
    }
}

impl Firmware {
    /// Borrow `rtk_pri` safely against concurrent `Firmware::shutdown()`.
    fn acquire_rtk_pri(&self) -> Option<RtkGuard<'_>> {
        self.rtk_users.fetch_add(1, Ordering::AcqRel);
        /* Pair with `Firmware::shutdown()` clearing `rtk_pri` before reading `rtk_users`. */
        core::sync::atomic::fence(Ordering::SeqCst);
        let ptr = self.rtk_pri.load(Ordering::Acquire) as *mut bindings::apple_rtkit;
        if ptr.is_null() {
            self.rtk_users.fetch_sub(1, Ordering::Release);
            return None;
        }
        Some(RtkGuard { fw: self, ptr })
    }

    #[allow(clippy::too_many_arguments)]
    pub(crate) fn boot(
        raw_dev: *mut bindings::device,
        _raw_pdev: *mut bindings::platform_device,
        spec: &'static ChipSpec,
        topo: &Topology,
        opp: &OppTable,
        uat: Arc<Uat>,
        ledger: Arc<crate::gem::Ledger>,
        asc: IoRegion,
        sgx: IoRegion,
    ) -> Result<Arc<Self>> {
        let profile = abi::select_profile(spec, raw_dev);
        let pool = FwPool::new(raw_dev, spec, uat.clone())?;
        let directory = kernel::debugfs::Dir::new(c"drm-aurora");
        let view = CachedPoolView(pool.clone());
        let progress = shim::Progress::new()?;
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

        let sgx_phys = sgx.phys;
        let sgx_base = sgx.base;
        let sgx_size = sgx.size;
        let asc_base = asc.base;
        let asc_size = asc.size;
        let sgx_2104_val = if !sgx.base.is_null() && sgx.size > 0xe01420 {
            sgx.read32(0xe0141c) & 1
        } else {
            0
        };
        let sgx_210c_val = if !sgx.base.is_null() && sgx.size > 0xe01484 {
            sgx.read32(0xe01480) & 0xf
        } else {
            0
        };
        let sksm_qos = Arc::pin_init(SksmQos::new(), GFP_KERNEL)?;
        let classic_initbm_live = Arc::new(AtomicU32::new(0), GFP_KERNEL)?;
        let (max_non_top_cap, top_cap) = shim::cpu_capacity_bounds();
        let wait_util_min = top_cpu_util_min(max_non_top_cap, top_cap);
        let backlog_util_min = backlog_cpu_util_min(max_non_top_cap, top_cap);
        let render_sibling_owners_init =
            KVec::with_capacity(SKSM_RENDER_GRAPH_SLOTS, GFP_KERNEL)?;
        let fw = Arc::pin_init(
            pin_init!(Self {
                raw_dev,
                spec,
                profile,
                uat,
                ledger,
                _cached_pool <- directory.read_only_file(c"cached_pool", view),
                pool,
                _sgx: sgx,
                _asc: asc,
                sgx_phys,
                sgx_base,
                sgx_size,
                asc_base,
                asc_size,
                mbox_pri,
                mbox_sec,
                rtk_pri: AtomicU64::new(0),
                rtk_sec: AtomicU64::new(0),
                rtk_users: AtomicU32::new(0),
                cookie_pri: AtomicU64::new(0),
                cookie_sec: AtomicU64::new(0),
                rtkit_iova_cursor: AtomicU64::new(spec.fw_host_va_base + 0x4000_0000),
                event_state_ptr: AtomicU64::new(0),
                event_ring_ptr: AtomicU64::new(0),
                sec_event_state_ptr: AtomicU64::new(0),
                sec_event_ring_ptr: AtomicU64::new(0),
                trace_state_ptr: AtomicU64::new(0),
                sec_trace_state_ptr: AtomicU64::new(0),
                stats_state_ptr: AtomicU64::new(0),
                sec_stats_state_ptr: AtomicU64::new(0),
                stats_draining: AtomicBool::new(false),
                last_report_drain_ns: AtomicU64::new(0),
                /* Stock reads the state on firmwares that report it, V26A428 (`g17/stats.rs:122-
                 * 129`), from the M5 board's state table (`g17/mod.rs:2738-2742`). */
                state_mhz: if spec.is_m5_family() {
                    Some(&crate::chip::M5_STATE_MHZ[..])
                } else {
                    None
                },
                pstate: FwPstate::new(),
                priv_cpu_ptr: AtomicU64::new(0),
                priv_gpu_va: AtomicU64::new(0),
                classic_sched_ctx_va: AtomicU64::new(0),
                sksm_zero_cpu: AtomicU64::new(0),
                sksm_csched_va: AtomicU64::new(0),
                sksm_qos,
                sksm_pp_cpu: AtomicU64::new(0),
                sksm_pb_cpu: AtomicU64::new(0),
                sksm_bundle_cpu: AtomicU64::new(0),
                sksm_policy_cpu: AtomicU64::new(0),
                m5_status_cfg_cpu: AtomicU64::new(0),
                m5_hist_seq: AtomicU32::new(0),
                m5_hist_gen: AtomicU32::new(0),
                m5_hist_period: AtomicU64::new(0),
                m5_hist_count: AtomicU64::new(0),
                clpc_ctx <- new_spinlock_irq!(None),
                feed: FeedDetector::new_gated(crate::fence::COMMAND_TIMESTAMP_HZ),
                feed_qos: AtomicU64::new(0),
                feed_work: AtomicU64::new(0),
                feed_applied: AtomicBool::new(false),
                rx_util_applied: AtomicI32::new(-1),
                wait_util_min,
                backlog_util_min,
                sgx_2104: AtomicU32::new(sgx_2104_val),
                sgx_210c: AtomicU32::new(sgx_210c_val),
                sksm_compute_active: AtomicBool::new(false),
                m5_gating_held: AtomicBool::new(false),
                shmem_ready: AtomicI32::new(0),
                crashed: AtomicI32::new(0),
                init_acked: AtomicBool::new(false),
                power_on_done: AtomicBool::new(false),
                healthy: AtomicBool::new(false),
                shutdown_done: AtomicBool::new(false),
                halted: AtomicBool::new(false),
                fault_count: AtomicU64::new(0),
                fw_event_log_budget: AtomicU32::new(16),
                fw_event_log_last_tick: AtomicU64::new(0),
                reset_gen: AtomicU64::new(0),
                classic_recovery_work: AtomicU64::new(0),
                classic_reclaim_work: AtomicU64::new(0),
                progress_watchdog: AtomicU64::new(0),
                wedged_work: AtomicU64::new(0),
                wedge_target <- new_mutex!(None),
                classic_power <- new_spinlock_irq!(ClassicPower {
                    gov: Governor::new(power::FLOOR),
                    effective: 1,
                    ready: false,
                }),
                classic_power_work: AtomicU64::new(0),
                classic_scrub_work: AtomicU64::new(0),
                classic_power_steady: AtomicU64::new(0),
                classic_globals_cpu: AtomicU64::new(0),
                power_epoch: Instant::now(),
                classic_recovery_active: AtomicBool::new(false),
                kick_in_flight: AtomicU32::new(0),
                classic_last_fault_info: AtomicU64::new(0),
                classic_last_fault_addr: AtomicU64::new(0),
                classic_last_blamed_qid: AtomicI32::new(-1),
                classic_last_blamed_gen: AtomicU64::new(0),
                classic_last_fault_gen: AtomicU64::new(0),
                slot_reg_gen: AtomicU64::new(1),
                sksm_rt_worker: AtomicU64::new(0),
                sksm_event_work: AtomicU64::new(0),
                sksm_parked: AtomicBool::new(false),
                event_pass_work: AtomicU64::new(0),
                sksm_shrink_work: AtomicU64::new(0),
                sksm_scrub_work: AtomicU64::new(0),
                channel_ack_work: AtomicU64::new(0),
                stamp_rescan: AtomicU64::new(0),
                m5_idle_work: AtomicU64::new(0),
                m5_last_busy: AtomicU64::new(0),
                m5_thermal_work: AtomicU64::new(0),
                m5_thermal_armed: AtomicBool::new(false),
                m5_thermal_active: AtomicBool::new(false),
                m5_thermal_last_activity_ns: AtomicU64::new(0),
                m5_thermal <- new_mutex!(M5ThermalState::new()),
                render_release_pending: AtomicBool::new(false),
                sksm_pb_token: AtomicU64::new(1),
                sksm_pblock_cpu: [const { AtomicU64::new(0) }; MAX_QIDS as usize],
                sksm_queue_va: [const { AtomicU64::new(0) }; MAX_QIDS as usize],
                init_store <- new_mutex!(None),
                classic_boot_graph <- new_mutex!(None),
                classic_base_bound <- new_mutex!(ScsBinding::NONE),
                classic_comp_pipes <- new_mutex!([const { None }; CLASSIC_COMP_MAX_PIPES]),
                classic_render_pipes <- new_mutex!(ClassicRenderPipePool {
                    in_use: 0,
                    pipes: [const { None }; CLASSIC_RENDER_MAX_PAIRS],
                }),
                quarantined_classic_comp <- new_mutex!([const { None }; CLASSIC_COMP_MAX_PIPES]),
                quarantined_classic_render <- new_mutex!([const { None }; CLASSIC_RENDER_MAX_PAIRS]),
                classic_quarantine_waiting: QuarantineWaiting::new(),
                classic_engine_track <- new_mutex!(ClassicEngineTrack::new()),
                classic_scs_bound <- new_mutex!([const { ScsBinding::NONE }; crate::vm::CLASSIC_SCS_UNITS]),
                progress,
                mesh_admission <- new_mutex!(Admission::new()),
                mesh_busy: AtomicBool::new(false),
                sksm_comp_graphs <- new_mutex!(IdlePool::new()),
                killed_sched_pages <- new_mutex!(KilledSchedPages::new()),
                sksm_render_graphs <- new_mutex!(SksmRenderGraphPool {
                    in_use: 0,
                    graphs: IdlePool::new(),
                }),
                quarantined_sksm_comp <- new_mutex!([const { None }; SKSM_COMP_GRAPH_SLOTS]),
                quarantined_sksm_render <- new_mutex!([const { None }; SKSM_RENDER_GRAPH_SLOTS]),
                sksm_quarantine_waiting: QuarantineWaiting::new(),
                held_kills <- new_mutex!(KVec::new()),
                kill_beside_at: AtomicU64::new(0),
                sksm_queues: AtomicU32::new(0),
                render_sibling_owners <- new_mutex!(render_sibling_owners_init),
                sksm_target_arena <- new_mutex!(VaArena::new(
                    target_arena_start(spec.is_m5_family()),
                    target_arena_end(spec.is_m5_family()),
                )),
                m5_pool_arena <- new_mutex!(if spec.is_m5_family() {
                    VaArena::new(M5_POOL_ARENA_START, crate::vm::M5_CANONICAL_RESV_END)
                } else if spec.is_classic() {
                    VaArena::new(0, 0)
                } else {
                    VaArena::new(G17P_POOL_WINDOW[0].start, G17P_POOL_WINDOW[0].end)
                }),
                sksm_render_pool_arena <- new_mutex!(if spec.is_m5_family() {
                    VaArena::new(
                        crate::queue::M5_RENDER_POOL_ARENA.start,
                        crate::queue::M5_RENDER_POOL_ARENA.end,
                    )
                } else if spec.is_classic() {
                    VaArena::new(0, 0)
                } else {
                    VaArena::new(G17P_POOL_WINDOW[1].start, G17P_POOL_WINDOW[1].end)
                }),
                sksm_tvb_queue <- new_spinlock_irq!(TvbGrowQueue::new()),
                classic_tx <- new_mutex!(ClassicTxState {
                    prod: [0; 12],
                    reserved: [0; 12],
                    devctl_prod: 1,
                }),
                classic_draws: AtomicU64::new(0),
                classic_computes: AtomicU64::new(0),
                classic_initbm_live,
                sksm_tx <- new_mutex!(SksmTxState {
                    work_prod: [0; 12],
                    work_reserved: [0; 12],
                    work_states: [core::ptr::null_mut(); 12],
                    work_rings: [core::ptr::null_mut(); 12],
                    devctl_prod: u32::from(!spec.is_sksm_v26b123()),
                    devctl_posted: u64::from(!spec.is_sksm_v26b123()),
                    control_released: 0,
                }),
                qids <- new_spinlock_irq!(QidPool {
                    bitmap: [0; 2],
                }),
                qid_ts: [const { AtomicU64::new(0) }; MAX_QIDS as usize],
                killed_cookies <- new_spinlock_irq!(KilledCookies {
                    ring: [0u64; 64],
                    head: 0,
                }),
                channel_acks <- new_spinlock_irq!(ChannelAcks {
                    ring: [ChannelAckEntry::default(); CHANNEL_ACK_RING],
                    head: 0,
                    tail: 0,
                    overflow: [0; MAX_QIDS as usize],
                    consumed_at: 0,
                    next_report_s: 0,
                }),
                channel_ack_post <- new_mutex!(()),
                event7_logged: AtomicBool::new(false),
                slots <- new_spinlock_irq!([const { None }; MAX_QIDS as usize]),
                event_lock <- new_spinlock_irq!(()),
                comp_records_cpu: AtomicU64::new(0),
                comp_scan <- new_spinlock_irq!(CompScan::empty()),
                open_files: AtomicU32::new(0),
                stage_a <- new_mutex!(crate::sleep::StageAController::new()),
                stage_a_commit: AtomicU64::new(0),
                stage_a_saved_ps: AtomicU32::new(0),
                sleep_paused: AtomicBool::new(false),
                sleep_epoch: AtomicU64::new(0),
            }),
            GFP_KERNEL,
        )?;

        let rw = shim::work_alloc(
            classic_recovery_work_cb,
            Arc::as_ptr(&fw).cast::<Firmware>() as *mut c_void,
        );
        if rw.is_null() {
            return Err(ENOMEM);
        }
        fw.classic_recovery_work
            .store(rw as usize as u64, Ordering::Release);
        let ww = shim::work_alloc(
            report_wedged_work_cb,
            Arc::as_ptr(&fw).cast::<Firmware>() as *mut c_void,
        );
        if ww.is_null() {
            return Err(ENOMEM);
        }
        fw.wedged_work.store(ww as usize as u64, Ordering::Release);

        let pw = shim::delayed_work_alloc(
            progress_watchdog_cb,
            Arc::as_ptr(&fw).cast::<Firmware>() as *mut c_void,
        );
        if pw.is_null() {
            return Err(ENOMEM);
        }
        fw.progress_watchdog
            .store(pw as usize as u64, Ordering::Release);

        let fw_work = shim::work_alloc(
            feed_work_cb,
            Arc::as_ptr(&fw).cast::<Firmware>() as *mut c_void,
        );
        if fw_work.is_null() {
            return Err(ENOMEM);
        }
        fw.feed_work
            .store(fw_work as usize as u64, Ordering::Release);
        /* Match stock asahi/g17 Feed policy: 50% CPU cluster floor on G17P/Classic, 100% on M5. */
        let floor_pct = if spec.is_m5_family() { 100 } else { 50 };
        let fq = shim::feed_qos_alloc(floor_pct);
        fw.feed_qos.store(fq as usize as u64, Ordering::Release);

        if spec.is_classic() {
            let cw = shim::work_alloc(
                classic_reclaim_work_cb,
                Arc::as_ptr(&fw).cast::<Firmware>() as *mut c_void,
            );
            if cw.is_null() {
                return Err(ENOMEM);
            }
            fw.classic_reclaim_work
                .store(cw as usize as u64, Ordering::Release);
            let pw = shim::delayed_work_alloc(
                classic_power_work_cb,
                Arc::as_ptr(&fw).cast::<Firmware>() as *mut c_void,
            );
            if pw.is_null() {
                return Err(ENOMEM);
            }
            fw.classic_power_work
                .store(pw as usize as u64, Ordering::Release);
            let zw = shim::delayed_work_alloc(
                classic_scrub_work_cb,
                Arc::as_ptr(&fw).cast::<Firmware>() as *mut c_void,
            );
            if zw.is_null() {
                return Err(ENOMEM);
            }
            fw.classic_scrub_work
                .store(zw as usize as u64, Ordering::Release);
            fw.boot_classic(topo, opp, &fw._asc)?;
        } else {
            let rtw = shim::rt_worker_alloc();
            if rtw.is_null() {
                return Err(ENOMEM);
            }
            fw.sksm_rt_worker
                .store(rtw as usize as u64, Ordering::Release);
            let w = shim::work_alloc_rt(
                rtw,
                sksm_event_work_cb,
                Arc::as_ptr(&fw).cast::<Firmware>() as *mut c_void,
            );
            if w.is_null() {
                return Err(ENOMEM);
            }
            fw.sksm_event_work
                .store(w as usize as u64, Ordering::Release);
            let pw = shim::work_alloc_rt(
                rtw,
                event_pass_work_cb,
                Arc::as_ptr(&fw).cast::<Firmware>() as *mut c_void,
            );
            if pw.is_null() {
                return Err(ENOMEM);
            }
            fw.event_pass_work
                .store(pw as usize as u64, Ordering::Release);
            let sw = shim::delayed_work_alloc(
                sksm_idle_shrink_work_cb,
                Arc::as_ptr(&fw).cast::<Firmware>() as *mut c_void,
            );
            if sw.is_null() {
                return Err(ENOMEM);
            }
            fw.sksm_shrink_work
                .store(sw as usize as u64, Ordering::Release);
            let zw = shim::delayed_work_alloc(
                sksm_scrub_work_cb,
                Arc::as_ptr(&fw).cast::<Firmware>() as *mut c_void,
            );
            if zw.is_null() {
                return Err(ENOMEM);
            }
            fw.sksm_scrub_work
                .store(zw as usize as u64, Ordering::Release);
            let aw = shim::delayed_work_alloc(
                channel_ack_work_cb,
                Arc::as_ptr(&fw).cast::<Firmware>() as *mut c_void,
            );
            if aw.is_null() {
                return Err(ENOMEM);
            }
            fw.channel_ack_work
                .store(aw as usize as u64, Ordering::Release);
            let rt = shim::hrtimer_alloc(
                stamp_rescan_cb,
                Arc::as_ptr(&fw).cast::<Firmware>() as *mut c_void,
                STAMP_RESCAN_NS,
            );
            if rt.is_null() {
                return Err(ENOMEM);
            }
            fw.stamp_rescan.store(rt as usize as u64, Ordering::Release);
            if spec.is_m5_family() {
                let iw = shim::delayed_work_alloc(
                    m5_gating_idle_work_cb,
                    Arc::as_ptr(&fw).cast::<Firmware>() as *mut c_void,
                );
                if iw.is_null() {
                    return Err(ENOMEM);
                }
                fw.m5_idle_work.store(iw as usize as u64, Ordering::Release);
                let tw = shim::delayed_work_alloc(
                    m5_thermal_work_cb,
                    Arc::as_ptr(&fw).cast::<Firmware>() as *mut c_void,
                );
                if tw.is_null() {
                    return Err(ENOMEM);
                }
                fw.m5_thermal_work
                    .store(tw as usize as u64, Ordering::Release);
            }
            fw.boot_sksm(topo, opp, &fw._asc)?;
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
        /* Every initdata object is write-combined, as stock g16 maps its boot-session objects
         * (`Objects::alloc_split`, g16/object.rs:994-1020); the firmware side keeps its class. */
        let wc = |size: usize, pte: u64| self.pool.alloc_raw_wc(size, pte, true);
        let root = wc(p.initdata_root_size, PTE_FW_SHARED_RW)?;
        let region_a = wc(0x4000, PTE_FW_SHARED_RW)?;
        let fwctl = wc(0x4000, PTE_FW_SHARED_RW)?;
        let log_buf = wc(initdata::CLASSIC_LOG_BUF_SIZE, PTE_FW_SHARED_RW)?;
        let bundle = wc(0x8000, PTE_FW_CACHED_RW)?;
        let priv_cluster = wc(initdata::CLASSIC_PRIV_CLUSTER_SIZE, PTE_FW_SHARED_RW)?;
        let hwdata_b = wc(0x8000, PTE_FW_SHARED_RW)?;
        let policy = wc(0x4000, PTE_FW_SHARED_RW)?;
        let lower_uma = wc(0x8000, PTE_GPU_FW_SHARED_RW)?;
        let lower_param = wc(0x8000, PTE_GPU_FW_SHARED_RW)?;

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
            // SAFETY: each `InitData` buffer is its own allocation and this is its only live slice.
            unsafe { data.bundle.as_mut_slice() },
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
            _policy: Some(policy),
            _qos: None,
            _zero_page: None,
            _compute_sched: None,
            _pb_desc: None,
            _page_pool_desc: None,
            _comp_ring0: None,
            _comp_ring1: None,
            _lower_uma: Some(lower_uma),
            _lower_param: Some(lower_param),
            _v26: None,
            data,
        })
    }

    fn populate_sksm_v26b123(
        &self,
        topo: &Topology,
        cal_chip: &crate::chip::T6040Calibration,
        extra: &V26Buffers,
        data: &mut InitData,
    ) -> Result {
        let V26Buffers {
            hwdata,
            power_cfg,
            power_state,
            aon,
            aux,
            fw_area,
            views,
            ..
        } = extra;
        // SAFETY: each buffer is a distinct, unpublished DMA allocation.
        unsafe {
            for buf in [
                &data.region_a,
                &data.fwctl,
                &data.bundle,
                &data.priv_cluster,
                &data.qos,
            ] {
                buf.as_mut_slice().fill(0);
            }
            for obj in core::iter::Iterator::chain([aux, fw_area].into_iter(), views) {
                core::slice::from_raw_parts_mut(obj.cpu, obj.size).fill(0);
            }
            let pb = data.pb_desc.as_mut_slice();
            pb.fill(0);
            put_u32(pb, 0x00, 0x1_9000);
            put_u32(pb, 0x04, 0x20);
            put_u32(pb, 0x10, 0x7_7000);
            put_u32(pb, 0x14, 0x80);
            put_u32(pb, 0x18, 0x17);
            put_u32(pb, 0x1c, 0x17);

            let pp = data.page_pool_desc.as_mut_slice();
            pp.fill(0);
            let page_list = |addr: u64| (0x4_0000u64 << 41) | (addr >> 7);
            put_u64(pp, 0x00, page_list(initdata::LOW_RENDER_PAGE_LIST));
            put_u64(pp, 0x08, 0x3d40_0000_3400);
            put_u64(pp, 0x10, 0x1d00);
            let c_pages: u64 = 21 * 0x100;
            put_u64(pp, 0x20, page_list(initdata::LOW_COMPUTE_POOL_PAGE_LIST));
            put_u64(pp, 0x28, c_pages << 33);
            put_u64(pp, 0x30, c_pages);
        }

        for (va, buf) in [
            (initdata::LOW_PB_DESCRIPTORS, &data.pb_desc),
            (initdata::LOW_PAGE_POOL_DESCRIPTORS, &data.page_pool_desc),
            (initdata::LOW_COMPLETION_RINGS[0], &data.comp_ring0),
            (initdata::LOW_COMPLETION_RINGS[1], &data.comp_ring1),
        ] {
            self.uat
                .map_lower_fw_pages(va, buf.pages(), PTE_GPU_SHARED_RW)?;
        }

        let cal = v26::V26b123Calibration {
            states_a: cal_chip.states_a,
            states_b: cal_chip.states_b,
            relative_a: cal_chip.relative_a,
            relative_b: cal_chip.relative_b,
            sram_min_mv: cal_chip.sram_min_mv,
            leakage: cal_chip.leakage,
            max_power_mw: cal_chip.max_power_mw,
            active_mcc_mask: None,
            aon_table: None,
            clusters: topo.num_clusters_total as usize,
            core_mask: u64::from(cal_chip.core_mask),
            base_pstate: 1,
        };
        let mut opps = [v26::V26b123Opp::default(); v26::V26B123_RAW_OPPS];
        for (i, slot) in opps.iter_mut().enumerate() {
            slot.freq_hz = u64::from(cal_chip.opp_freq_mhz[i]) * 1_000_000;
            slot.volt_uv[0] = cal_chip.opp_volt_mv[i][0] * 1000;
            slot.volt_uv[1] = cal_chip.opp_volt_mv[i][1] * 1000;
            slot.cells = 2;
        }
        let mut cs_opps = [v26::V26b123Opp::default(); v26::V26B123_AUX_PERF_STATES];
        let mut afr_opps = [v26::V26b123Opp::default(); v26::V26B123_AUX_PERF_STATES];
        let fill_aux = |out: &mut [v26::V26b123Opp], freq: &[u32], volt: &[u32]| {
            for (i, slot) in out.iter_mut().enumerate() {
                slot.freq_hz = u64::from(freq[i]) * 1_000_000;
                slot.volt_uv[0] = volt[i] * 1000;
                slot.cells = 1;
            }
        };
        let cs = &mut cs_opps[..cal_chip.cs_count];
        let afr = &mut afr_opps[..cal_chip.afr_count];
        fill_aux(cs, &cal_chip.cs_freq_mhz, &cal_chip.cs_volt_mv);
        fill_aux(afr, &cal_chip.afr_freq_mhz, &cal_chip.afr_volt_mv);

        let sgx_phys = if self.sgx_phys != 0 {
            self.sgx_phys
        } else {
            self.spec.default_sgx_phys
        };
        let mut windows = v26::T6040_REGISTER_WINDOWS;
        cal.apply_mcc(&mut windows, sgx_phys)?;
        let gptbat_va = windows
            .iter()
            .find(|w| w.phys == v26::GPTBAT_PHYS && w.size >= v26::GPTBAT_SIZE)
            .ok_or(EINVAL)?
            .va;

        // SAFETY: `hwdata` is an exclusive `V26B123_HWDATA_ALLOC_SIZE` DMA allocation.
        let hw_buf = unsafe { core::slice::from_raw_parts_mut(hwdata.cpu, hwdata.size) };
        v26::populate_v26b123_register_table(
            hw_buf,
            &windows,
            sgx_phys,
            |va, phys, span, flags| {
                let attrs = if flags != 0 {
                    PTE_FW_MMIO_RW
                } else {
                    PTE_FW_MMIO_RO
                };
                self.uat
                    .map_kernel_fw_range(va - self.spec.ttb1_base, phys, span, attrs)
            },
        )?;
        v26::populate_v26b123_hwdata(
            hw_buf,
            &v26::V26b123HwDataArgs {
                chip_id: self.spec.chip_id,
                active_cores: cal_chip.core_mask.count_ones(),
                opps: &opps,
                cs_opps: Some(cs),
                afr_opps: afr,
                cal: &cal,
                perf_a_replicate_lanes: false,
                gptbat_va,
                gptbat_size: v26::GPTBAT_SIZE,
                completion_low: initdata::LOW_COMPLETION_RINGS,
                completion_high: [data.comp_ring0.gpu_va, data.comp_ring1.gpu_va],
                qos_va: data.qos.gpu_va,
                auxiliary_va: aux.gpu_va,
                relative_words: None,
                legacy_hw_overlay: &[],
                overrides: &v26::T6040_HWDATA_OVERRIDES,
            },
        )?;

        let config_va = data.priv_cluster.gpu_va + v26::CONFIG_OFF as u64;
        // SAFETY: plain kernel entropy helper.
        let startup_word = unsafe { bindings::get_random_u32() };
        // SAFETY: each `FwObj` below is an exclusive DMA allocation.
        unsafe {
            v26::populate_v26b123_aon_table(
                core::slice::from_raw_parts_mut(aon.cpu, aon.size),
                &v26::T6040_AON_SENSORS,
            )?;
            v26::populate_v26b123_power_config(
                core::slice::from_raw_parts_mut(power_cfg.cpu, power_cfg.size),
                &v26::V26b123PowerConfigArgs {
                    config_va,
                    aon_va: aon.gpu_va,
                    startup_word,
                    max_power_mw: cal.max_power_mw,
                    leakage: &cal.leakage,
                    legacy_power_overlay: &[],
                },
            )?;
            v26::populate_v26b123_power_state(
                core::slice::from_raw_parts_mut(power_state.cpu, power_state.size),
                cal.max_power_mw,
                &v26::T6040_POWER_STATE_OVERRIDES,
            )?;
            v26::populate_v26b123_region_c(
                data.policy.as_mut_slice(),
                &v26::T6040_REGION_C,
                cal.max_power_mw,
            )?;

            let priv_buf = data.priv_cluster.as_mut_slice();
            put_u32(priv_buf, v26::STATUS_A_OFF + 0x04, 1);
            put_u32(priv_buf, v26::STATUS_B_OFF + 0x04, 1);
            put_u64(
                priv_buf,
                v26::STATUS_B_OFF + v26::STATUS_B_FWCTL_STATE_OFF,
                data.fwctl.gpu_va,
            );
            put_u64(
                priv_buf,
                v26::STATUS_B_OFF + v26::STATUS_B_FWCTL_RING_OFF,
                data.fwctl.gpu_va + v26::FWCTL_RING_OFF,
            );

            let bundle_buf = data.bundle.as_mut_slice();
            let main_va = data.bundle.gpu_va + v26::MAIN_CONFIG_OFF as u64;
            let status_a_va = data.priv_cluster.gpu_va + v26::STATUS_A_OFF as u64;
            let status_b_va = data.priv_cluster.gpu_va + v26::STATUS_B_OFF as u64;
            v26::populate_v26b123_main_config(
                &mut bundle_buf[v26::MAIN_CONFIG_OFF..v26::MAIN_CONFIG_OFF + v26::MAIN_CONFIG_SIZE],
                &v26::V26b123MainConfigArgs {
                    hw_data_va: hwdata.gpu_va,
                    main_config_va: main_va,
                    state_grid_va: data.priv_cluster.gpu_va,
                    status_a_va,
                    work_rings_va: data.bundle.gpu_va + v26::WORK_RINGS_OFF as u64,
                    view_va: views.each_ref().map(|v| v.gpu_va),
                    firmware_area_va: [fw_area.gpu_va; 2],
                    zero_page_va: data.zero_page.gpu_va,
                    pb_descriptors_low_va: initdata::LOW_PB_DESCRIPTORS,
                    pb_descriptors_va: data.pb_desc.gpu_va,
                    page_pool_descriptors_low_va: initdata::LOW_PAGE_POOL_DESCRIPTORS,
                    page_pool_descriptors_va: data.page_pool_desc.gpu_va,
                    power_config_va: power_cfg.gpu_va,
                },
            )?;
            v26::populate_v26b123_merged_root(
                data.root.as_mut_slice(),
                &v26::V26b123MergedRootArgs {
                    region_a_va: data.region_a.gpu_va,
                    main_config_va: main_va,
                    region_c_va: data.policy.gpu_va,
                    status_a_va,
                    status_b_va,
                    power_state_va: power_state.gpu_va,
                    config_va,
                    uat_ias: 42,
                    uat_oas: crate::uat::UAT_OAS_BITS,
                },
            )?;
        }

        let grid = data.priv_cluster.cpu;
        let bundle = data.bundle.cpu;
        // SAFETY: the v26 offsets lie in the private cluster and bundle allocated below.
        unsafe {
            for ch in 0..data.work_states.len() {
                data.work_states[ch] = grid.add(v26::v26b123_work_state_offset(ch)).cast();
                data.work_rings[ch] = bundle.add(v26::v26b123_work_ring_offset(ch)).cast();
            }
            data.pri_ctrl_state = grid.add(v26::V26B123_CONTROL_STATE_OFF).cast();
            data.pri_devctl_ring = bundle.add(v26::DEVCTL_RING_OFF).cast();
            let status = grid.add(v26::STATUS_A_OFF);
            data.event_state = status.add(0x40).cast();
            data.event_ring = status.add(0x2c0).cast();
            data.ready_ctrl_word = status.add(0x14).cast();
        }
        Ok(())
    }

    fn alloc_and_init_sksm(&self, topo: &Topology, opp: &OppTable) -> Result<OwnedInitData> {
        let p = self.profile;
        let (bundle_size, priv_size, cal) = if self.spec.is_sksm_v26b123() {
            let cal = opp.t6040_cal.as_ref().ok_or(EINVAL)?;
            (
                v26::V26B123_BUNDLE_SIZE,
                v26::V26B123_PRIV_CLUSTER_SIZE,
                Some(cal),
            )
        } else {
            (0x34000, 0x180000, None)
        };
        let is_m5 = cal.is_none() && self.spec.is_m5_family();
        let wc = |size| self.pool.alloc_raw_wc(size, PTE_FW_SHARED_RW, true);
        let page = || wc(0x4000);
        let root = wc(p.initdata_root_size)?;
        let region_a = page()?;
        let fwctl = page()?;
        let log_buf = self.pool.alloc(0x10000, PTE_FW_SHARED_RW)?;
        /* init_store owns these mappings from before the first InitData message until
         * after shutdown stops both ASCs. They need no pool retention on drop.
         * M5 uses a WB host mapping like stock's fixed_controller. Clean the
         * initial image below, then each work and devctl record before publish.
         * Ring cursors remain WC in priv_cluster. */
        let (bundle_pte, completion_pte) = sksm_ring_ptes(self.spec);
        let bundle = if is_m5 {
            self.pool.alloc(bundle_size, bundle_pte)?
        } else {
            self.pool.alloc_raw_wc(bundle_size, bundle_pte, true)?
        };
        let priv_cluster = wc(priv_size)?;
        let extra = if cal.is_some() {
            Some(V26Buffers {
                hwdata: wc(v26::V26B123_HWDATA_ALLOC_SIZE)?,
                power_cfg: wc(v26::V26B123_POWER_CONFIG_ALLOC_SIZE)?,
                power_state: wc(v26::V26B123_POWER_STATE_ALLOC_SIZE)?,
                policy: page()?,
                aon: page()?,
                aux: page()?,
                fw_area: page()?,
                views: [page()?, page()?, page()?, page()?, page()?],
            })
        } else {
            None
        };
        let mut policy = None;
        let policy_buf = match &extra {
            Some(v) => v.policy.as_fw_buf(),
            None => policy
                .insert(self.pool.alloc(0x4000, PTE_FW_SHARED_RW)?)
                .as_fw_buf(),
        };
        let qos = page()?;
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
        let desc = || {
            self.pool
                .alloc_raw_wc(PAGE_SIZE, PTE_GPU_FW_SHARED_RW, true)
        };
        let pb_desc = desc()?;
        let page_pool_desc = desc()?;
        let alloc_ring = |low_va, size| -> Result<FwObj> {
            let mut ring = self.pool.alloc(size, completion_pte)?;
            // Single-ASC firmware gets its aliases in populate_sksm_v26b123.
            if !is_m5 && cal.is_none() {
                self.uat
                    .map_lower_fw_pages(low_va, &ring.pages, PTE_GPU_SHARED_RW)?;
                ring.lower_va = low_va;
            }
            Ok(ring)
        };
        let [low0, low1] = initdata::LOW_COMPLETION_RINGS;
        let comp_ring0 = alloc_ring(low0, if is_m5 { 0xa0000 } else { 0x24000 })?;
        let comp_ring1 = alloc_ring(low1, if is_m5 { PAGE_SIZE } else { 0x24000 })?;
        let kick_shared = is_m5
            .then(|| self.pool.alloc(PAGE_SIZE, PTE_GPU_FW_SHARED_RW))
            .transpose()?;

        let mut data = InitData {
            profile: p,
            root: root.as_fw_buf(),
            region_a: region_a.as_fw_buf(),
            fwctl: fwctl.as_fw_buf(),
            log_buf: log_buf.as_fw_buf(),
            bundle: bundle.as_fw_buf(),
            priv_cluster: priv_cluster.as_fw_buf(),
            hwdata_b: FwBuf::empty(),
            policy: policy_buf,
            qos: qos.as_fw_buf(),
            zero_page: zero_page.as_fw_buf(),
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

        if let (Some(cal), Some(extra)) = (cal, &extra) {
            self.populate_sksm_v26b123(topo, cal, extra, &mut data)?;
        } else {
            initdata::populate_mmio_regmap(
                self.spec,
                self.sgx_phys,
                Some(&self.uat),
                // SAFETY: the unpublished bundle has no other live slice.
                unsafe { data.bundle.as_mut_slice() },
            );
            initdata::populate_sksm_bundle(self.spec, topo, Some(&self.uat), opp, &mut data);
        }

        if is_m5 {
            bundle.clean_all();
        }
        // Write-combined objects (including every v26-specific buffer) have no cache
        // lines to clean. Policy is cacheable only on the dual-ASC path.
        if let Some(cacheable) = &policy {
            cacheable.clean_all();
        }
        zero_page.clean_all();
        compute_sched.clean_all();
        comp_ring0.clean_all();
        comp_ring1.clean_all();
        if let Some(ks) = &kick_shared {
            ks.clean_all();
        }

        self.sksm_zero_cpu
            .store(zero_page.cpu as usize as u64, Ordering::Release);
        /* The ring starts empty: every slot's control word is 0. */
        let seen = KVec::from_elem(0u64, COMP_RECORDS, GFP_KERNEL)?;
        *self.comp_scan.lock() = CompScan {
            seen,
            ..CompScan::empty()
        };
        self.comp_records_cpu
            .store(comp_ring0.cpu as usize as u64, Ordering::Release);
        self.sksm_csched_va
            .store(compute_sched.gpu_va, Ordering::Release);
        self.sksm_qos.set_table(qos.cpu);
        self.sksm_pp_cpu
            .store(page_pool_desc.cpu as usize as u64, Ordering::Release);
        self.sksm_pb_cpu
            .store(pb_desc.cpu as usize as u64, Ordering::Release);
        self.sksm_bundle_cpu
            .store(bundle.cpu as usize as u64, Ordering::Release);
        self.sksm_policy_cpu
            .store(policy_buf.cpu as usize as u64, Ordering::Release);
        if is_m5 {
            // SAFETY: `priv_cluster` is `0x180000` bytes; M5 `status_config` starts at `0x00ea80`.
            let sc_ptr = unsafe { priv_cluster.cpu.add(0x00ea80) };
            self.m5_status_cfg_cpu
                .store(sc_ptr as usize as u64, Ordering::Release);
            self.m5_hist_seq.store(0, Ordering::Release);
        }
        {
            let mut tx = self.sksm_tx.lock();
            tx.work_states = data.work_states;
            tx.work_rings = data.work_rings;
            if extra.is_some() {
                tx.work_prod = [0; 12];
                tx.work_reserved = [0; 12];
                tx.devctl_prod = 0;
                tx.devctl_posted = 0;
            }
        }

        // Keep the normal shutdown order independent of allocation failure cleanup.
        let extra = extra.map(|v| {
            policy = Some(v.policy);
            (
                [
                    v.hwdata,
                    v.power_cfg,
                    v.power_state,
                    v.aon,
                    v.aux,
                    v.fw_area,
                ],
                v.views,
            )
        });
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
            _pb_desc: Some(pb_desc),
            _page_pool_desc: Some(page_pool_desc),
            _comp_ring0: Some(comp_ring0),
            _comp_ring1: Some(comp_ring1),
            _lower_uma: kick_shared,
            _lower_param: None,
            _v26: extra,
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
                fw: core::ptr::from_ref::<Self>(self),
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
        // Probe holds the domain. Keep auto-PM off until the idle policy is ready.
        // A missing power vote disables Stage A without failing ordinary GPU probe.
        let capture = self.stage_a_mmio_supported()
            && shim::g16_hold_for_snapshot(self.raw_dev).is_ok();
        self.classic_enable_axi2af();
        if capture {
            // Include the live bridge enables along with the boot loader's tunables.
            self.stage_a.lock().fabric =
                crate::sleep::FabricSnapshot::capture(self.spec, self.sgx_size, |off| {
                    // SAFETY: capture checks the complete window in the live SGX mapping.
                    unsafe { bindings::readl(self.sgx_base.add(off).cast()) }
                });
        }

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
        // SAFETY: `priv_cluster` is `CLASSIC_PRIV_CLUSTER_SIZE` (0x100000) bytes; stats ring state sits at +0x00c0.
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
        // SAFETY: `rtk` is live.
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

        /* 3. The idle policy: IDLE_POWER_OFF(1) lets the firmware power the GPU off while
         * idle, IDLE_POWER_OFF(0) keeps it powered. Stock allows it where the firmware records
         * the power state on the handoff page (the T8132), keeps the G15S powered, and keeps
         * GLOBALS +0x30 in step so a firmware re-import of the globals keeps the policy
         * (g16/boot.rs:932-951, hw.rs:511-516 and 1155-1160). */
        let allow_idle = self.spec.has_flag(CHIP_F_IDLE_POWER_OFF);
        self.classic_write_globals(&[(0x30, u32::from(allow_idle))]);
        self.submit_classic_devctl_rec(
            rtk,
            ctrl_state,
            devctl_ring,
            abi::DEVCTL_IDLE_POWER_OFF,
            u32::from(allow_idle),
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

        /* 6. The init data published S1 (100) in the three p-state selectors; from the first
         * publication on, the utilization governor requests S2 up to the board's top state from
         * the GPU's busy share (stock g16/power.rs:526-602 `service_power`, g16/initdata.rs:315
         * for the S1 start). */
        let top = power::top_of(opp.count as u32);
        {
            let store = self.init_store.lock();
            if let Some(ref owned) = *store {
                let pol = owned.data.policy.cpu;
                /* The selectors lie in the first 0x100 bytes (`floor_classic_power` too). */
                if !pol.is_null() && owned.data.policy.size >= 0x100 {
                    self.classic_globals_cpu
                        .store(pol as usize as u64, Ordering::Release);
                }
            }
        }
        {
            let mut p = self.classic_power.lock();
            p.gov = Governor::new(top);
            p.ready = true;
        }

        /* With the idle policy allowing it, PMGR automatic PM lets the firmware change the GFX
         * domain's actual state behind the retained vote (stock g16/boot.rs:1198-1202). */
        if allow_idle {
            if let Err(e) = shim::set_auto_pm(self.raw_dev, true) {
                // SAFETY: `raw_dev` is live during probe.
                let dev: &kernel::device::Device =
                    unsafe { kernel::device::Device::from_raw(self.raw_dev) };
                dev_warn!(dev, "PMGR automatic PM not enabled: {:?}\n", e);
            }
        }
        if !self.raw_dev.is_null() {
            // SAFETY: `raw_dev` is live during probe.
            let dev: &kernel::device::Device =
                unsafe { kernel::device::Device::from_raw(self.raw_dev) };
            dev_info!(
                dev,
                "Classic 27.2 p-state governed from S{} to S{} ({} to {} MHz), S1 until the first work\n",
                power::FLOOR,
                top,
                opp.freq_mhz[power::FLOOR as usize],
                opp.freq_mhz[top as usize],
            );
        }
        Ok(())
    }

    /// Write `words` (offset, value) into the Classic GLOBALS object the firmware reads live.
    fn classic_write_globals(&self, words: &[(usize, u32)]) {
        let store = self.init_store.lock();
        let Some(ref owned) = *store else {
            return;
        };
        let glob = owned.data.policy;
        if glob.cpu.is_null() {
            return;
        }
        for &(off, val) in words {
            if off + 4 > glob.size {
                continue;
            }
            // SAFETY: `policy` (`globals`) is a live coherent DMA buffer of `size` bytes.
            unsafe {
                core::ptr::write_volatile(glob.cpu.add(off).cast::<u32>(), val.to_le());
                shim::clean_range(glob.cpu.add(off & !63), 64);
            }
        }
        shim::dsb_sy();
    }

    fn register_classic_context(&self, is_g15s: bool) -> Result {
        /* Write-combined, as stock's boot-session graph objects (g16/graph.rs:163-176). */
        let reg = self.pool.alloc_raw_wc(0x10000, PTE_FW_SHARED_RW, true)?;
        let base_va = reg.gpu_va;
        let sched_ctx_va = base_va;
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
            put_u32(buf, 0x0400, 4); /* BARRIER op */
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

        // SAFETY: `reg.cpu` is valid; publish qstate.WRITE = 1 after ring[0].
        unsafe {
            core::ptr::write_volatile(reg.cpu.add(0x0100 + 0x40).cast::<u32>(), 1u32.to_le());
        }
        reg.clean_range(0x0100, 0x60);

        /* Boot posts on an empty ring: room is there at once. */
        let mut room = self.reserve_room(SubmitRing::Classic(0), 1)?;
        self.submit_classic_work(&mut room, qinfo_va, 1, 0, true)?;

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
            && self.sgx_size >= (regs::SGX_G17_BRIDGE_CTRL_1 + 4) as u64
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
        if self.spec.has_flag(CHIP_F_FABRIC_BRIDGE)
            && self.sgx_size >= (regs::SGX_G17_GATING_CTRL + 4) as u64
        {
            // SAFETY: bounds checked above.
            unsafe {
                let p = self.sgx_base.add(regs::SGX_G17_GATING_CTRL).cast::<u32>();
                let v = core::ptr::read_volatile(p);
                core::ptr::write_volatile(p, v & !0x6);
            }
        }
        shim::dsb_sy();
    }

    fn reset_sksm_statistics(&self) {
        /* A firmware (re)start ends the statistics epoch (stock `observe_statistics_power`). */
        for cutoff in &self.pstate.cutoff {
            cutoff.store(STATS_NO_CUTOFF, Ordering::Relaxed);
        }
        self.pstate.powered.store(true, Ordering::Relaxed);
        self.pstate.end_epoch(false);
        self.last_report_drain_ns.store(0, Ordering::Relaxed);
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
        // SAFETY: `rtk_pri` is live.
        to_result(unsafe { bindings::apple_rtkit_start_ep(rtk_pri, regs::EP_FIRMWARE) })?;
        // SAFETY: `rtk_pri` is live.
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
            // SAFETY: `sec` is live.
            to_result(unsafe { bindings::apple_rtkit_start_ep(sec, regs::EP_FIRMWARE) })?;
            // SAFETY: `sec` is live.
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

        let is_v26b123 = self.spec.is_sksm_v26b123();
        self.pool.reset_cached_released();
        let owned = self.alloc_and_init_sksm(topo, opp)?;
        let root_va = owned.data.root.gpu_va;
        let pri_ctrl = owned.data.pri_ctrl_state;
        let sec_ctrl = owned.data.sec_ctrl_state;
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
        // Both ASCs put trace and stats at StatusA +0x240/+0x280, event state at +0x40.
        let publish_stats = |event: *mut FwRingState, trace: &AtomicU64, stats: &AtomicU64| {
            let state = event.cast::<u8>();
            let at = |off| {
                if state.is_null() {
                    0
                } else {
                    state.wrapping_add(off) as usize as u64
                }
            };
            trace.store(at(0x200), Ordering::Release);
            stats.store(at(0x240), Ordering::Release);
        };
        publish_stats(
            owned.data.event_state,
            &self.trace_state_ptr,
            &self.stats_state_ptr,
        );
        publish_stats(
            owned.data.sec_event_state,
            &self.sec_trace_state_ptr,
            &self.sec_stats_state_ptr,
        );
        self.reset_sksm_statistics();
        self.priv_cpu_ptr.store(
            owned.data.priv_cluster.cpu as usize as u64,
            Ordering::Release,
        );
        self.priv_gpu_va
            .store(owned.data.priv_cluster.gpu_va, Ordering::Release);
        *self.init_store.lock() = Some(owned);
        self.uat.sync_and_mirror();
        self.sksm_postboot_hw_setup();

        /* 6. Send InitData to primary (and secondary) + await 0x09 ACK (or StatusA +0x14 == 1) */
        self.send_sksm_initdata(rtk_pri, root_va, await_ack)?;
        if is_v26b123 {
            /* Single-ASC v26b123 acknowledges InitData via StatusA +0x14 == 1 (`InitAck::Status`),
             * with no `POWER_ON_DONE` message and no opening DevCtl record. */
            for _ in 0..3000 {
                if self.crashed.load(Ordering::Acquire) != 0 {
                    return Err(EIO);
                }
                if !ready_word.is_null() {
                    shim::flush_inval_range(ready_word.cast::<u8>(), 4);
                    // SAFETY: `ready_word` is `priv_cluster + STATUS_A_OFF + 0x14`.
                    if unsafe { u32::from_le(core::ptr::read_volatile(ready_word)) } == 1 {
                        return Ok(());
                    }
                }
                fsleep(Delta::from_micros(1000));
            }
            return Err(ETIMEDOUT);
        }
        if let Some(sec) = rtk_sec {
            self.send_sksm_initdata(sec, root_va + 0x8000, await_ack)?;
        }

        /* 7. Send POWER_ON_DONE (0x89 << 48) on EP 0x21 */
        if await_ack {
            for rtk in [Some(rtk_pri), rtk_sec].into_iter().flatten() {
                // SAFETY: both RTKit instances are live during boot.
                unsafe {
                    let _ = bindings::apple_rtkit_send_message(
                        rtk,
                        regs::EP_DOORBELL,
                        regs::RTKIT_MSG_POWER_ON_DONE,
                        core::ptr::null_mut(),
                        false,
                    );
                }
            }
        }

        /* 8. Wait for opening DevCtl records to retire (up to 100 ms, checking crash) */
        let retired = |ctrl: *mut FwRingState| {
            if ctrl.is_null() {
                return true;
            }
            shim::flush_inval_range(ctrl.cast::<u8>(), core::mem::size_of::<FwRingState>());
            // SAFETY: both controllers point into live coherent ring state during boot.
            unsafe {
                u32::from_le(core::ptr::read_volatile(&raw const (*ctrl).consumer)) == 1
                    && u32::from_le(core::ptr::read_volatile(&raw const (*ctrl).completion)) == 1
            }
        };
        for _ in 0..100 {
            if self.crashed.load(Ordering::Acquire) != 0 {
                return Err(EIO);
            }
            let pri_ok = retired(pri_ctrl);
            let sec_ok = !dual_asc || retired(sec_ctrl);
            if pri_ok && sec_ok {
                return Ok(());
            }
            fsleep(Delta::from_micros(1000));
        }
        if self.crashed.load(Ordering::Acquire) != 0 {
            return Err(EIO);
        }
        /* Stock g17 `wait_for_opening`: firmware that never retires its opening records is
         * not running. */
        if !self.raw_dev.is_null() {
            // SAFETY: `raw_dev` is valid during probe.
            let dev: &kernel::device::Device =
                unsafe { kernel::device::Device::from_raw(self.raw_dev) };
            dev_err!(dev, "Firmware did not retire its opening records\n");
        }
        Err(ETIMEDOUT)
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
            shim::trace_irq(0, is_secondary, ep, msg);
            if self.spec.is_classic() {
                self.drain_event_ring_hardirq(is_secondary);
            } else {
                /* On dual-ASC SKSM (G17P/M5), service both event rings and any ready SKSM stamps
                 * on every event IRQ (matching stock asahi/g17/runtime/events.rs), so completions
                 * that landed before a secondary-ASC wake retire immediately without waiting for
                 * a later primary mailbox IRQ. */
                self.drain_events_hardirq();
            }
            shim::trace_irq(1, is_secondary, ep, msg);
            return true;
        }
        false
    }

    fn drain_events_hardirq(&self) {
        if self.sksm_parked.load(Ordering::Acquire) {
            return;
        }
        self.drain_one_event_ring_hardirq(false);
        if self.sec_event_state_ptr.load(Ordering::Acquire) != 0 {
            self.drain_one_event_ring_hardirq(true);
        }
        /* Always scan SKSM slots whose hardware stamp already advanced in memory so mixed IRQs
         * (e.g. one lagging/stale event bit alongside another ready slot) and no-bit wakes never
         * miss a completion, while trace/stats/progress/feed housekeeping runs once per IRQ. */
        if !self.spec.is_classic() {
            self.retire_ready_sksm_slots_hardirq();
        }
        self.finish_event_pass_hardirq();
    }

    /// Opportunistically retire any SKSM slot whose hardware stamp already advanced past its
    /// retired stamp in memory even when the triggering event batch carried no stamp bit for it.
    fn retire_ready_sksm_slots_hardirq(&self) {
        let _guard = self.event_lock.lock();
        let has_ready = {
            let slots = self.slots.lock();
            slots.iter().flatten().any(|ent| {
                if ent.slot.in_flight() == 0 {
                    return false;
                }
                let hw_stamp = Self::completion_stamp(ent);
                let delta = (hw_stamp as u32)
                    .wrapping_sub(ent.slot.retired_lockless() as u32)
                    & 0x00ff_ffff;
                delta != 0 && delta < 0x0080_0000
            })
        };
        if !has_ready {
            return;
        }
        self.fold_compute_records(&[0; 4]);
        let gpu_ts = shim::timer_counter();
        let now_ns = crate::fence::now_ns();
        let slots = self.slots.lock();
        let mut retired = 0u32;
        let mut lagging = false;
        for ent in slots.iter().flatten() {
            if ent.slot.in_flight() == 0 {
                continue;
            }
            let hw_stamp = Self::completion_stamp(ent);
            let delta = (hw_stamp as u32)
                .wrapping_sub(ent.slot.retired_lockless() as u32)
                & 0x00ff_ffff;
            if delta == 0 || delta >= 0x0080_0000 {
                continue;
            }
            let asid = ent.asid;
            retired += ent
                .slot
                .retire_hardirq_with_feed(hw_stamp, gpu_ts, |start, end| {
                    self.feed.note(asid, start, end, now_ns);
                });
            let now = Self::completion_stamp(ent);
            lagging |= ent.slot.needs_rescan(now, now_ns);
        }
        drop(slots);
        if lagging && self.is_healthy() {
            shim::hrtimer_arm(self.stamp_rescan());
        }
        if retired != 0 {
            self.note_m5_busy();
            self.progress.notify();
            self.sweep_quarantine_soon();
            self.maybe_queue_feed_work();
        }
    }

    fn drain_event_ring_hardirq(&self, is_secondary: bool) {
        self.drain_one_event_ring_hardirq(is_secondary);
        self.finish_event_pass_hardirq();
    }

    fn drain_one_event_ring_hardirq(&self, is_secondary: bool) {
        let _guard = self.event_lock.lock();
        if self.sksm_parked.load(Ordering::Acquire) {
            return;
        }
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

        let classic = self.spec.is_classic();
        /* The rings are write-combined on every tier: records are read after the producer, with
         * a load barrier between, as stock reads them (`Events::indices`, g16/event.rs:177-187). */
        // SAFETY: `st` and `ring` are valid device-lifetime 256-slot event rings.
        unsafe {
            let mut cons = u32::from_le(core::ptr::read_volatile(&raw const (*st).consumer));
            let mut prod = u32::from_le(core::ptr::read_volatile(&raw const (*st).producer));
            shim::dsb_ld();
            let mut gpu_ts = shim::timer_counter();
            let mut processed = 0u32;
            let mut lagging = false;

            /* Firmware may append a record while this pass runs without notifying again: once
             * the consumer is published, read the producer again, until the ring is empty or the
             * pass took a ring's worth. Stock reads the producer for every record and checks both
             * cursors again before its event worker goes idle (`Events::next`,
             * `Events::pending`, g17/channel.rs:415-490; g17/runtime/events.rs:699-704). */
            loop {
                let batch_start = cons;
                while cons != prod && processed < 256 {
                    let idx = (cons & 0xff) as usize;
                    // Both status areas and the 0x48-byte stride are 8-byte aligned.
                    let Some((tag, words)) = take_event(
                        ring.add(idx),
                        &raw mut (*st).consumer,
                        &mut cons,
                        classic,
                        |req| self.sksm_tvb_queue.lock().enqueue(req),
                    ) else {
                        // The TVB worker requests another pass when it frees space.
                        processed = 256;
                        break;
                    };
                    if tag == abi::EVENT_TAG_STAMP {
                        /* 128-bit event completion bitmask across words[0..4] */
                        let [w0, w1, w2, w3, ..] = words;
                        let events = [w0, w1, w2, w3];
                        self.fold_compute_records(&events);
                        for (w, &mask) in events.iter().enumerate() {
                            let mut bits = mask;
                            while bits != 0 {
                                let b = bits.trailing_zeros();
                                bits &= bits - 1;
                                let ev = (w as u32) * 32 + b;
                                lagging |= self.retire_qid_hardirq(ev, gpu_ts);
                            }
                        }
                    } else if !classic && tag == abi::EVENT_TAG_TVB_GROW {
                        let w = self.sksm_event_work.load(Ordering::Acquire) as usize
                            as *mut shim::WorkCtx;
                        let _ = shim::work_queue(w);
                    } else if !classic && tag == abi::EVENT_TAG_CTX_KILLED {
                        /* ContextKill (0x29) acknowledgement from firmware: record cookie(s) for quarantine reclaim. */
                        let [w0, w1, w2, w3, ..] = words;
                        let c0 = u64::from(w0) | (u64::from(w1) << 32);
                        let c1 = u64::from(w2) | (u64::from(w3) << 32);
                        {
                            let mut kc = self.killed_cookies.lock();
                            for c in [c0, c1] {
                                if c != 0 {
                                    let idx = kc.head & 63;
                                    kc.ring[idx] = c;
                                    kc.head = kc.head.wrapping_add(1);
                                }
                            }
                        }
                        /* Firmware runs nothing more of a killed context: settle its quarantined
                         * graph now (stock `context_killed`, g17/runtime/events.rs:105-107). */
                        let w = self.sksm_event_work.load(Ordering::Acquire) as usize
                            as *mut shim::WorkCtx;
                        let _ = shim::work_queue(w);
                    } else if !classic && tag == abi::EVENT_TAG_FAULT {
                        self.sksm_event7_hardirq(&words, gpu_ts);
                    } else if tag == abi::EVENT_TAG_RESTART {
                        let [w0, w1, w2, w3, ..] = words;
                        /* A firmware that powers the GPU off while idle has its registers read
                         * only while the handoff page says it is powered (stock
                         * g16/boot.rs:530-547 `while_powered`, for `fault_scan`). */
                        let read_fault = || {
                            let read = |off| {
                                core::ptr::read_volatile(self.sgx_base.add(off).cast::<u64>())
                            };
                            let (i0, a0) = (read(0xd8c0), read(0xd8c8));
                            if i0 != 0 || a0 != 0 || !self.spec.is_sksm_v26b123() {
                                return (i0, a0);
                            }
                            let sel_ptr = self.sgx_base.add(0xd800).cast::<u64>();
                            let saved = core::ptr::read_volatile(sel_ptr);
                            let mut out = (i0, a0);
                            for bank in 0u64..2 {
                                core::ptr::write_volatile(sel_ptr, (saved & !1) | bank);
                                let (fi, fa) = (read(0xd8c0), read(0xd8c8));
                                if fi != 0 || fa != 0 {
                                    out = (fi, fa);
                                    break;
                                }
                            }
                            core::ptr::write_volatile(sel_ptr, saved);
                            out
                        };
                        let (finfo, faddr) = if self.sgx_base.is_null() || self.sgx_size <= 0xd8d0 {
                            (0, 0)
                        } else if self.spec.has_flag(CHIP_F_IDLE_POWER_OFF) {
                            self.uat
                                .while_gpu_powered(CLASSIC_HANDOFF_POWERED, read_fault)
                                .unwrap_or((0, 0))
                        } else {
                            read_fault()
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
                        self.fault_count.fetch_add(1, Ordering::Relaxed);
                        self.classic_last_fault_info.store(finfo, Ordering::Release);
                        self.classic_last_fault_addr.store(faddr, Ordering::Release);
                        /* Which registration the QID names now: a queue dropped before the
                         * recovery runs frees its QID, and its next owner is not to blame. */
                        let blamed_qid = restart_blamed_qid(w2);
                        let (blamed_gen, fault_gen) = {
                            let slots = self.slots.lock();
                            let blamed = slots
                                .iter()
                                .enumerate()
                                .filter_map(|(q, e)| e.as_ref().map(|e| (q, e)))
                                .find(|(q, e)| {
                                    blamed_qid >= 0 && (*q as u32 == w2 || e.aux_qid == w2)
                                })
                                .map_or(0, |(_, e)| e.reg_gen);
                            (blamed, self.slot_reg_gen.load(Ordering::Relaxed))
                        };
                        self.classic_last_blamed_gen
                            .store(blamed_gen, Ordering::Release);
                        self.classic_last_fault_gen
                            .store(fault_gen, Ordering::Release);
                        self.classic_last_blamed_qid
                            .store(blamed_qid, Ordering::Release);
                        let w = self.classic_recovery_work.load(Ordering::Acquire) as usize
                            as *mut shim::WorkCtx;
                        let _ = shim::work_queue(w);
                    } else {
                        /* Any other record. Stock G17 consumes it unread (g17/fw/channels.rs
                         * `Event::Unknown`). Stock G16, which runs both Classic parts, accepts only
                         * kinds 1 and 4, logs any other in full and fail-stops
                         * (g16/event.rs:273-292, g16/poll.rs:232-235): no recovery is started for
                         * it. */
                        if !self.raw_dev.is_null() && (classic || self.allow_fw_event_log()) {
                            let dev: &kernel::device::Device =
                                kernel::device::Device::from_raw(self.raw_dev);
                            let w = words;
                            dev_warn!(
                                dev,
                                "fw event tag={} w=[{:#x} {:#x} {:#x} {:#x} {:#x} {:#x} {:#x} {:#x} {:#x} {:#x} {:#x} {:#x} {:#x} {:#x} {:#x} {:#x} {:#x}]\n",
                                tag, w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7], w[8], w[9],
                                w[10], w[11], w[12], w[13], w[14], w[15], w[16],
                            );
                        }
                        if classic {
                            self.fail_stop("unexpected firmware event");
                        }
                    }
                    processed += 1;
                }
                if classic && cons != batch_start {
                    core::ptr::write_volatile(&raw mut (*st).consumer, cons.to_le());
                    shim::dsb_sy();
                }
                if processed >= 256 {
                    break;
                }
                prod = u32::from_le(core::ptr::read_volatile(&raw const (*st).producer));
                if prod == cons {
                    break;
                }
                shim::dsb_ld();
                gpu_ts = shim::timer_counter();
            }
            if lagging && self.is_healthy() {
                shim::hrtimer_arm(self.stamp_rescan());
            }
        }
    }

    fn finish_event_pass_hardirq(&self) {
        /* Throttle trace/stats/MMIO (`sgx + 0xe01000`) drains to 20 ms (matching stock
         * `REPORT_DRAIN_NS`, g17/runtime/events.rs:20-21) while still keeping the rings drained. */
        const REPORT_DRAIN_NS: u64 = 20_000_000;
        let now_ns = crate::fence::now_ns();
        let last_drain = self.last_report_drain_ns.load(Ordering::Relaxed);
        if (last_drain == 0 || now_ns.saturating_sub(last_drain) >= REPORT_DRAIN_NS)
            && !self.stats_draining.swap(true, Ordering::Acquire)
        {
            self.last_report_drain_ns.store(now_ns, Ordering::Relaxed);
            for ptr in [&self.trace_state_ptr, &self.sec_trace_state_ptr] {
                let st = ptr.load(Ordering::Acquire) as usize as *mut FwRingState;
                if !st.is_null() {
                    // SAFETY: a published trace ring state is a valid device-lifetime `FwRingState`.
                    unsafe { self.drain_trace_ring(st) };
                }
            }
            for (role, ptr) in self.stats_states().enumerate() {
                let st = ptr.load(Ordering::Acquire) as usize as *mut FwRingState;
                if !st.is_null() {
                    // SAFETY: a published stats ring state is a valid device-lifetime
                    // `FwRingState`, followed by its ring on SKSM.
                    unsafe { self.drain_stats_ring(st, role) };
                }
            }
            self.stats_draining.store(false, Ordering::Release);
        }

        /* Work waiting on firmware's progress, such as an M5 install, checks again now, as
         * does a quarantined graph that may have drained. */
        self.progress.notify();
        self.sweep_quarantine_soon();
        self.maybe_queue_feed_work();
    }

    fn maybe_queue_feed_work(&self) {
        let mut queue = self.feed.take_pending();
        if !queue && !self.spec.is_m5_family() && !self.spec.is_classic() {
            let now = crate::fence::now_ns();
            let want_rx = if self.feed.gpu_bound(now) { 256 } else { -1 };
            if self.rx_util_applied.load(Ordering::Relaxed) != want_rx {
                queue = true;
            }
        }
        if queue {
            let w = self.feed_work.load(Ordering::Acquire) as usize as *mut shim::WorkCtx;
            let _ = shim::work_queue(w);
        }
    }

    fn sync_g17p_rx_util_min(&self, now_ns: u64) {
        if self.spec.is_m5_family() || self.spec.is_classic() {
            return;
        }
        let want = if self.feed.gpu_bound(now_ns) { 256 } else { -1 };
        if self.rx_util_applied.load(Ordering::Relaxed) == want {
            return;
        }
        if let Some(rtk) = self.acquire_rtk_pri() {
            if shim::rtkit_set_rx_util_min(rtk.ptr, want) == 0 {
                self.rx_util_applied.store(want, Ordering::Relaxed);
            }
        }
    }

    fn run_feed_work(&self) {
        const POLL_MS: i64 = 2;
        let qos = self.feed_qos.load(Ordering::Acquire) as usize as *mut shim::FeedQosCtx;
        loop {
            let now = crate::fence::now_ns();
            if self.feed.wanted(now) {
                let applied = shim::feed_qos_apply(qos, true);
                self.feed_applied.store(applied, Ordering::Relaxed);
                self.sync_g17p_rx_util_min(now);
                fsleep(Delta::from_millis(POLL_MS));
                continue;
            }
            let applied = shim::feed_qos_apply(qos, false);
            self.feed_applied.store(applied, Ordering::Relaxed);
            self.feed.active.store(false, Ordering::SeqCst);
            let now2 = crate::fence::now_ns();
            if self.feed.wanted(now2) && !self.feed.active.swap(true, Ordering::AcqRel) {
                continue;
            }
            self.sync_g17p_rx_util_min(now2);
            return;
        }
    }

    /// Capacity-derived `uclamp_min` floor for blocking syncobj waits (`top_cpu_util_min`).
    pub(crate) fn wait_util_min(&self) -> u32 {
        self.wait_util_min
    }

    /// Capacity-derived `uclamp_min` floor for `aurora_backlog` kthreads (`backlog_cpu_util_min`).
    pub(crate) fn backlog_util_min(&self) -> u32 {
        self.backlog_util_min
    }

    /// Temporary uclamp capacity hint `(util_min, duration_ms)` for blocking syncobj waits on
    /// active refill-bound or GPU-bound streams (stock `Feed::wait_hint`, g17/feed.rs:670-682).
    pub(crate) fn syncobj_wait_hint(&self) -> Option<(u32, u32)> {
        let now = crate::fence::now_ns();
        if (self.feed.wanted(now) && self.feed_applied.load(Ordering::Relaxed))
            || self.feed.bound(now)
        {
            Some((self.wait_util_min, 20))
        } else {
            None
        }
    }

    /// Queue the event/reclaim work to sweep the SKSM or Classic quarantine while an entry waits
    /// there for firmware's progress (`QuarantineWaiting`).
    fn sweep_quarantine_soon(&self) {
        if self.sksm_quarantine_waiting.sweep_due() {
            let w = self.sksm_event_work.load(Ordering::Acquire) as usize as *mut shim::WorkCtx;
            let _ = shim::work_queue(w);
        }
        if self.classic_quarantine_waiting.sweep_due() {
            let w =
                self.classic_reclaim_work.load(Ordering::Acquire) as usize as *mut shim::WorkCtx;
            let _ = shim::work_queue(w);
        }
    }

    /// Run one event pass soon, on a work item, as stock's publication queues its event worker
    /// when an install is still pending (`queue_events`, g17/runtime.rs:5061; g17/mod.rs:1968):
    /// a firmware that consumes the install without an event still ends the wait at that pass,
    /// not at the slice. Nothing on Classic.
    pub(crate) fn request_event_pass(&self) {
        let w = self.event_pass_work.load(Ordering::Acquire) as usize as *mut shim::WorkCtx;
        if !w.is_null() {
            let _ = shim::work_queue(w);
        }
    }

    /// Sample the firmware's event pass count, before checking what firmware has consumed
    /// (`shim::Progress::observe`).
    pub(crate) fn progress_observe(&self) -> u64 {
        self.progress.observe()
    }

    /// A fence the next event pass after `observed` signals, or `slice_ns` after its first waiter
    /// at the latest; `None` to check again at once (`shim::Progress::wait`).
    pub(crate) fn progress_wait(&self, observed: u64, slice_ns: u64) -> Result<Option<Fence>> {
        self.progress.wait(observed, slice_ns)
    }

    /// The statistics ring states of the primary and secondary firmware, 0 where there is none.
    fn stats_states(&self) -> impl Iterator<Item = &AtomicU64> {
        [&self.stats_state_ptr, &self.sec_stats_state_ptr].into_iter()
    }

    /// Consume all pending SKSM trace ring records in one consumer update (512 entries, matching
    /// stock `g17/fw/channels.rs:25-38` and `g17/channel.rs:301-373`).
    ///
    /// # Safety
    ///
    /// `st` is a valid device-lifetime `FwRingState`.
    unsafe fn drain_trace_ring(&self, st: *mut FwRingState) {
        const TRACE_RECORDS: u32 = 512;
        // SAFETY: the caller's.
        unsafe {
            let tc = u32::from_le(core::ptr::read_volatile(&raw const (*st).consumer));
            let tp = u32::from_le(core::ptr::read_volatile(&raw const (*st).producer));
            if tc != tp && tp < TRACE_RECORDS {
                shim::dsb_ld();
                core::ptr::write_volatile(&raw mut (*st).consumer, tp.to_le());
                shim::dsb_sy();
            }
        }
    }

    /// Take every record of the stats ring of firmware role `role`, whose state is `st`, and hand
    /// it back to firmware.
    ///
    /// # Safety
    ///
    /// `st` is a valid device-lifetime `FwRingState`; on SKSM its ring follows it
    /// (`note_stats_records`).
    unsafe fn drain_stats_ring(&self, st: *mut FwRingState, role: usize) {
        /* Write-combined on every tier, as the event rings. */
        // SAFETY: the caller's.
        unsafe {
            let sc = u32::from_le(core::ptr::read_volatile(&raw const (*st).consumer));
            let sp = u32::from_le(core::ptr::read_volatile(&raw const (*st).producer));
            if sc != sp && sp < STATS_RECORDS {
                shim::dsb_ld();
                if self.state_mhz.is_some() && sc < STATS_RECORDS {
                    self.observe_stats_power();
                    self.note_stats_records(st.cast::<u8>(), role, sc, sp);
                }
                core::ptr::write_volatile(&raw mut (*st).consumer, sp.to_le());
                shim::dsb_sy();
            }
        }
    }

    /// Observe whether the GPU cores are powered (`sgx + 0xe01000`, stock `g17/mod.rs:1186-1198`
    /// `observe_statistics_power` and `Rings::observe_statistics_power`, `g17/channel.rs:166-
    /// 206`). Gated cores run at no state. When they power up again the state is stale until the
    /// next report, and the records queued before that are not taken.
    fn observe_stats_power(&self) {
        if self.sgx_base.is_null() || self.sgx_size <= 0xe01004 {
            return;
        }
        // SAFETY: bounds checked above.
        let pwr = unsafe { core::ptr::read_volatile(self.sgx_base.add(0xe01000).cast::<u32>()) };
        let powered = pwr & 0xf != 0;
        if self.pstate.powered.swap(powered, Ordering::AcqRel) && powered {
            return;
        }
        self.pstate.end_epoch(!powered);
        if powered {
            for (ptr, cutoff) in self.stats_states().zip(&self.pstate.cutoff) {
                let st = ptr.load(Ordering::Acquire) as usize as *mut FwRingState;
                if st.is_null() {
                    continue;
                }
                // SAFETY: `st` is a valid device-lifetime `FwRingState`, write-combined.
                let producer =
                    u32::from_le(unsafe { core::ptr::read_volatile(&raw const (*st).producer) });
                if producer < STATS_RECORDS {
                    cutoff.store(producer, Ordering::Relaxed);
                }
            }
        }
    }

    /// Take the performance state reports among the statistics records `[from, to)`, as stock's
    /// `Rings::consume_report` does (`g17/channel.rs:323-352`), leaving out the records queued
    /// before the last power-up and those drained while the cores read gated.
    ///
    /// # Safety
    ///
    /// `state` is the SKSM statistics ring state of the firmware role `role`, `from` and `to`
    /// below [`STATS_RECORDS`].
    unsafe fn note_stats_records(&self, state: *const u8, role: usize, from: u32, to: u32) {
        let Some(cutoff) = self.pstate.cutoff.get(role) else {
            return;
        };
        let max_pstate = self
            .state_mhz
            .map_or(0, |m| m.len().saturating_sub(1) as u32);
        // SAFETY: the ring follows its state in `priv_cluster` (`STATS_RING_FROM_STATE`).
        let ring = unsafe { state.add(STATS_RING_FROM_STATE) };
        let mut i = from;
        while i != to {
            if cutoff.load(Ordering::Relaxed) == i {
                cutoff.store(STATS_NO_CUTOFF, Ordering::Relaxed);
            }
            if cutoff.load(Ordering::Relaxed) == STATS_NO_CUTOFF
                && self.pstate.powered.load(Ordering::Acquire)
            {
                // SAFETY: record `i < STATS_RECORDS` of the ring.
                let words = [0, 1, 3].map(|w| unsafe {
                    let rec = ring.add(i as usize * STATS_RECORD_BYTES).cast::<u32>();
                    u32::from_le(core::ptr::read_volatile(rec.add(w)))
                });
                match pstate_report(words, max_pstate) {
                    Some(Some(state)) => self.pstate.update(|_| (PSTATE_VALID << 8) | state),
                    Some(None) => self
                        .pstate
                        .update(|v| (v & !(3 << 8)) | (PSTATE_UNAVAILABLE << 8)),
                    None => {}
                }
            }
            i = (i + 1) % STATS_RECORDS;
        }
        if cutoff.load(Ordering::Relaxed) == to {
            cutoff.store(STATS_NO_CUTOFF, Ordering::Relaxed);
        }
    }

    /// The frequency the GPU runs at, while known, and its highest, in Hz, for fdinfo's
    /// `drm-curfreq-*` and `drm-maxfreq-*` (stock `StatsSnapshot::engine_frequency`, `stats.rs:
    /// 135-139`, which observes the cores' power at each read too).
    pub(crate) fn engine_frequency(&self) -> Option<(Option<u64>, u64)> {
        let mhz = self.state_mhz?;
        self.observe_stats_power();
        state_frequency(mhz, self.pstate.view.load(Ordering::Acquire))
    }

    /// SKSM firmware event 7 (`abi::decode_sksm_event7`). The first one of a boot is logged in
    /// full, outside any rate limit. A compute command it names fails with EIO and its VM is
    /// marked faulted, once the work before it retired (`StampSlot::fail_entry`); it never takes
    /// the device down. G17P reports a compute fault (stock g17/event.rs `ComputeFault`); M5 a
    /// channel error, which firmware keeps the queue stopped for until the host acknowledges it,
    /// so a `ChannelErrorAck` is queued as stock does for its channel errors (g17/event.rs
    /// `ChannelError`, g17/runtime/render/grow.rs `queue_channel_error`).
    fn sksm_event7_hardirq(&self, words: &[u32; 17], gpu_ts: u64) {
        self.fault_count.fetch_add(1, Ordering::Relaxed);
        let first = !self.event7_logged.swap(true, Ordering::AcqRel);
        if !self.raw_dev.is_null() && (first || self.allow_fw_event_log()) {
            // SAFETY: `raw_dev` is live for `Firmware` lifetime.
            let dev: &kernel::device::Device =
                unsafe { kernel::device::Device::from_raw(self.raw_dev) };
            let w = words;
            dev_warn!(
                dev,
                "fw event 7 w=[{:#x} {:#x} {:#x} {:#x} {:#x} {:#x} {:#x} {:#x} {:#x} {:#x} {:#x} {:#x} {:#x} {:#x} {:#x} {:#x} {:#x}]\n",
                w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7], w[8], w[9], w[10], w[11], w[12],
                w[13], w[14], w[15], w[16],
            );
        }
        let (qid, stamp, engine) = match abi::decode_sksm_event7(
            words,
            self.spec.is_m5_family() || self.spec.is_sksm_v26b123(),
        ) {
            abi::SksmEvent7::ComputeFault { qid, stamp } => (qid, stamp, None),
            abi::SksmEvent7::ChannelError {
                engine, qid, stamp, ..
            } => (qid, stamp, Some(engine)),
            abi::SksmEvent7::Unknown => return,
        };
        /* Stock fails a command only on a compute queue (g17/runtime/events.rs:108-116, the
         * channel error's `compute_fault` only for the compute engine, g17/event.rs:89-97). */
        let compute = (SKSM_COMP_QID_BASE..SKSM_COMP_QID_BASE + SKSM_COMP_GRAPH_SLOTS as u32)
            .contains(&qid)
            && engine.is_none_or(|e| e == abi::ENGINE_COMPUTE);
        if compute {
            let slots = self.slots.lock();
            if let Some(ent) = slots[qid as usize].as_ref() {
                /* The queue's teardown kills its context while the firmware holds commands of
                 * it (`queue::compute_fault_pending`). */
                ent.slot.note_compute_fault(stamp);
                /* Work the stamp cell shows finished retires first; the named command fails
                 * only if it is one this queue has pending, and only then is its VM faulted. */
                // SAFETY: as in `retire_qid_hardirq`.
                let hw_stamp = unsafe { Self::read_user_stamp(ent) };
                ent.slot.retire_hardirq(hw_stamp, gpu_ts);
                if ent.slot.fail_entry(u64::from(stamp / 0x100), EIO) {
                    ent.slot.note_fault_hardirq(
                        kernel::uapi::drm_aurora_vm_status_code_DRM_AURORA_VM_STATUS_FAULT,
                    );
                    /* G17P: each queue of the VM is closed for its open client
                     * (`Queue::close_for_open_client`). */
                    for o in slots.iter().flatten().filter(|o| o.asid == ent.asid) {
                        o.slot.kick_worker();
                    }
                }
            }
        }
        /* M5: stock decodes and acknowledges channel errors only for the V25G83 init graph
         * (T6041, g17/fw/channels.rs:184-196) and consumes M5's tag 7 unread. Not acknowledging
         * them left a render pair quarantined until reboot on stock on M5 hardware, so M5 acks
         * them here too; `post_channel_error_acks` reports whether firmware consumes each one
         * and whether the cores still power off afterwards. */
        let Some(engine) = engine else {
            return;
        };
        let queue_va = self.sksm_queue_va[qid as usize].load(Ordering::Acquire);
        if queue_va == 0 {
            /* Stock logs an error of a queue no longer bound and acknowledges nothing. */
            return;
        }
        let ack = ChannelAck {
            engine,
            queue_va,
            stamp,
        };
        {
            let mut q = self.channel_acks.lock();
            let mut i = q.tail;
            while i != q.head {
                if q.ring[i].ack == ack {
                    return;
                }
                i = (i + 1) % q.ring.len();
            }
            let next = (q.head + 1) % q.ring.len();
            if next == q.tail {
                /* Never dropped: it waits until the ring has room (`post_channel_error_acks`).
                 * Only a second error of the same QID meanwhile replaces it. */
                q.overflow[qid as usize] =
                    (1u64 << 63) | (u64::from(engine) << 32) | u64::from(stamp);
            } else {
                let h = q.head;
                q.ring[h] = ChannelAckEntry {
                    ack,
                    qid,
                    cursor: None,
                    refused: false,
                };
                q.head = next;
            }
        }
        let w = self.sksm_event_work.load(Ordering::Acquire) as usize as *mut shim::WorkCtx;
        let _ = shim::work_queue(w);
    }

    /// Post every queued `ChannelErrorAck` (`DEVCTL_CHANNEL_ERROR_ACK`, M5 event 7) on the
    /// primary DevCtl ring, oldest first; firmware releases the named queue's error state when
    /// it consumes one (stock g17/runtime/render/grow.rs `flush_channel_errors`). Runs from the
    /// DevCtl work, from `channel_ack_work`, and before a queue's graphs are released or
    /// killed, so an acknowledgement precedes the release of its queue on the ring. An ack the
    /// ring refuses stays queued and is posted again once there is room, and a posted one stays
    /// until firmware consumed it, as stock keeps them; `channel_ack_work` retries meanwhile.
    /// Once the last one was consumed, it reports whether the GPU cores still power off.
    pub(crate) fn post_channel_error_acks(&self) {
        let _post = self.channel_ack_post.lock();
        let dev: Option<&kernel::device::Device> = (!self.raw_dev.is_null()).then(|| {
            // SAFETY: `raw_dev` is live for `Firmware` lifetime.
            unsafe { kernel::device::Device::from_raw(self.raw_dev) }
        });
        let mut retry = false;
        /* Post, oldest first; entries leave the ring only here, so an index stays valid. */
        loop {
            let (idx, ack) = {
                let mut q = self.channel_acks.lock();
                self.refill_channel_acks(&mut q);
                let mut i = q.tail;
                let mut found = None;
                while i != q.head {
                    if q.ring[i].cursor.is_none() {
                        found = Some((i, q.ring[i].ack));
                        break;
                    }
                    i = (i + 1) % q.ring.len();
                }
                match found {
                    Some(f) => f,
                    None => break,
                }
            };
            let posted = self.sksm_devctl_post_waiting(true, |r| {
                put_u32(r, 0x00, abi::DEVCTL_CHANNEL_ERROR_ACK);
                put_u32(r, 0x04, ack.engine);
                put_u64(r, 0x08, ack.queue_va);
                put_u64(r, 0x10, u64::from(ack.stamp));
            });
            let first_refusal = {
                let mut q = self.channel_acks.lock();
                match posted {
                    Ok(next) => {
                        q.ring[idx].cursor = Some(next);
                        false
                    }
                    Err(_) => !core::mem::replace(&mut q.ring[idx].refused, true),
                }
            };
            match posted {
                Ok(_) => {
                    if let Some(dev) = dev {
                        dev_warn!(
                            dev,
                            "channel error engine={} queue={:#x} stamp={:#x}: ack posted\n",
                            ack.engine,
                            ack.queue_va,
                            ack.stamp,
                        );
                    }
                }
                Err(e) => {
                    if let (Some(dev), true) = (dev, first_refusal) {
                        dev_warn!(
                            dev,
                            "channel error engine={} queue={:#x} stamp={:#x}: ack refused ({:?}), kept pending\n",
                            ack.engine,
                            ack.queue_va,
                            ack.stamp,
                            e,
                        );
                    }
                    /* A stopped GPU consumes nothing; anything else is retried. */
                    retry = self.is_healthy();
                    break;
                }
            }
        }
        /* Forget acks firmware consumed, in ring order. */
        loop {
            let entry = {
                let q = self.channel_acks.lock();
                if q.tail == q.head {
                    break;
                }
                q.ring[q.tail]
            };
            let Some(cursor) = entry.cursor else {
                break;
            };
            if !self.sksm_devctl_consumed(cursor) {
                retry |= self.is_healthy();
                break;
            }
            {
                let mut q = self.channel_acks.lock();
                q.tail = (q.tail + 1) % q.ring.len();
                q.consumed_at = shim::timer_counter().max(1);
                q.next_report_s = 60;
            }
            if let Some(dev) = dev {
                dev_warn!(
                    dev,
                    "channel error ack consumed: engine={} queue={:#x} stamp={:#x}, power tally {}\n",
                    entry.ack.engine,
                    entry.ack.queue_va,
                    entry.ack.stamp,
                    self.sksm_power_assert_tally(),
                );
            }
        }
        let pending = {
            let q = self.channel_acks.lock();
            q.tail != q.head || q.overflow.iter().any(|&o| o != 0)
        };
        let delay = if retry || (pending && self.is_healthy()) {
            Some(CHANNEL_ACK_RETRY_MS)
        } else if self.report_cores_after_ack(dev) {
            Some(CHANNEL_ACK_IDLE_POLL_MS)
        } else {
            None
        };
        if let Some(ms) = delay {
            if !self.shutdown_done.load(Ordering::Acquire) {
                shim::delayed_work_arm(self.channel_ack_work(), ms);
            }
        }
    }

    /// Whether a channel-error ack naming one of `qids` is queued that firmware has not consumed
    /// (`posted_only`: that has not even been posted). Stock keeps such a queue or pair out of
    /// reuse, and releases nothing of it, until firmware consumed the ack (g17/event.rs:89-97,
    /// grow.rs:180-205): the ack names its QueueRecord.
    pub(crate) fn channel_ack_pending(&self, qids: &[u32], posted_only: bool) -> bool {
        let q = self.channel_acks.lock();
        if qids
            .iter()
            .any(|&qid| q.overflow.get(qid as usize).is_some_and(|&o| o != 0))
        {
            return true;
        }
        let mut i = q.tail;
        while i != q.head {
            let e = &q.ring[i];
            if qids.contains(&e.qid) && (!posted_only || e.cursor.is_none()) {
                return true;
            }
            i = (i + 1) % q.ring.len();
        }
        false
    }

    /// Move acks waiting in `overflow` into the ring while it has room. One whose queue is no
    /// longer bound is let go, as stock acknowledges nothing for an unbound queue.
    fn refill_channel_acks(&self, q: &mut ChannelAcks) {
        for qid in 0..q.overflow.len() {
            let next = (q.head + 1) % q.ring.len();
            if next == q.tail {
                return;
            }
            let o = core::mem::take(&mut q.overflow[qid]);
            if o == 0 {
                continue;
            }
            let queue_va = self.sksm_queue_va[qid].load(Ordering::Acquire);
            if queue_va == 0 {
                continue;
            }
            let h = q.head;
            q.ring[h] = ChannelAckEntry {
                ack: ChannelAck {
                    engine: ((o >> 32) & 0x7fff_ffff) as u32,
                    queue_va,
                    stamp: o as u32,
                },
                qid: qid as u32,
                cursor: None,
                refused: false,
            };
            q.head = next;
        }
    }

    /// After firmware consumed the last channel-error ack, whether the GPU cores still power
    /// off (`sgx + 0xe01000`, as the M5 render path reads them): an ack firmware does not count
    /// toward `POWER_ASSERT_TALLY` would keep them on for good. Logs the first time they read
    /// off, or every 60 s that they stay on, up to `CHANNEL_ACK_IDLE_LIMIT_S`. True while the
    /// check goes on.
    fn report_cores_after_ack(&self, dev: Option<&kernel::device::Device>) -> bool {
        let (since, report_s) = {
            let q = self.channel_acks.lock();
            (q.consumed_at, q.next_report_s)
        };
        if since == 0 || self.sgx_base.is_null() || self.sgx_size <= 0xe01004 {
            return false;
        }
        // SAFETY: bounds checked above.
        let pwr = unsafe { core::ptr::read_volatile(self.sgx_base.add(0xe01000).cast::<u32>()) };
        let freq = shim::timer_freq().max(1);
        let elapsed_ms = shim::timer_counter().saturating_sub(since) * 1000 / freq;
        let elapsed_s = elapsed_ms / 1000;
        let mut q = self.channel_acks.lock();
        if q.consumed_at != since {
            /* Another ack was consumed meanwhile: measure from it. */
            return true;
        }
        if (pwr & 0xf) == 0 {
            q.consumed_at = 0;
            drop(q);
            if let Some(dev) = dev {
                dev_warn!(
                    dev,
                    "channel error ack: GPU cores off {} ms after the last ack was consumed\n",
                    elapsed_ms,
                );
            }
            return false;
        }
        if elapsed_s >= report_s {
            q.next_report_s = report_s + 60;
            let give_up = elapsed_s >= CHANNEL_ACK_IDLE_LIMIT_S;
            if give_up {
                q.consumed_at = 0;
            }
            drop(q);
            if let Some(dev) = dev {
                dev_warn!(
                    dev,
                    "channel error ack: GPU cores still on {} s after the last ack was consumed (power {:#x})\n",
                    elapsed_s,
                    pwr,
                );
            }
            return !give_up;
        }
        true
    }

    #[inline]
    fn sksm_power_assert_tally_off(&self) -> usize {
        if self.spec.is_m5_family() {
            0x1c99
        } else if self.spec.is_sksm_v26b123() {
            v26::V26B123_REGION_C_POWER_ASSERT_TALLY_OFF
        } else {
            0x0e51
        }
    }

    /// The host's `RegionC::POWER_ASSERT_TALLY` (`inc_sksm_power_assert_tally`), for reports.
    fn sksm_power_assert_tally(&self) -> u32 {
        let pol_cpu = self.sksm_policy_cpu.load(Ordering::Acquire) as usize as *mut u8;
        if pol_cpu.is_null() {
            return 0;
        }
        let tally_off = self.sksm_power_assert_tally_off();
        let _tx = self.sksm_tx.lock();
        let mut raw = [0u8; 4];
        // SAFETY: `pol_cpu` covers 0x4000 bytes (`tally_off + 4 <= 0x4000`); serialized by
        // `sksm_tx` against `inc_sksm_power_assert_tally`.
        unsafe {
            shim::flush_inval_range(pol_cpu.add(tally_off & !63), 128);
            core::ptr::copy_nonoverlapping(pol_cpu.add(tally_off), raw.as_mut_ptr(), 4);
        }
        u32::from_le_bytes(raw)
    }

    /// Post one record on the primary SKSM DevCtl ring and ring its doorbell. `fill` writes the
    /// record, zeroed first. `asserts_power` counts it toward `POWER_ASSERT_TALLY`: every opcode
    /// but `FreeListRelease` and `M5SchedulerStateRelease` (stock g17/fw/channels.rs
    /// `DeviceControlOp::asserts_gpu_power`). A full ring is refused with EBUSY, never
    /// overwritten (stock `Rings::publish_control`). Returns the producer after the record:
    /// firmware has consumed it once its consumer passed that.
    fn sksm_devctl_post(&self, asserts_power: bool, fill: impl FnOnce(&mut [u8])) -> Result<u32> {
        self.sksm_devctl_post_seq(asserts_power, fill)
            .map(|(next, _)| next)
    }

    /// Capture the absolute sequence under the producer lock, before another post can race us.
    fn sksm_devctl_post_seq(
        &self,
        asserts_power: bool,
        fill: impl FnOnce(&mut [u8]),
    ) -> Result<(u32, u64)> {
        self.sksm_devctl_try_post(asserts_power, |r| {
            fill(r);
            Ok(())
        })
    }

    /// A fallible fill can discard a stale request without advancing the producer.
    fn sksm_devctl_try_post(
        &self,
        asserts_power: bool,
        fill: impl FnOnce(&mut [u8]) -> Result,
    ) -> Result<(u32, u64)> {
        if !self.is_healthy() {
            return Err(EIO);
        }
        let Some(rtk) = self.acquire_rtk_pri() else {
            return Err(ENODEV);
        };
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
            shim::flush_inval_range(ctrl_st.cast::<u8>(), core::mem::size_of::<FwRingState>());
            // SAFETY: `ctrl_st` is a valid device-lifetime `FwRingState`.
            let cons =
                unsafe { u32::from_le(core::ptr::read_volatile(&raw const (*ctrl_st).consumer)) };
            let (next, posted) = devctl_try_advance(prod, cons, tx.devctl_posted)?;
            // SAFETY: `ring` has 256 0x40-byte `FwDevctlRec` slots; `prod < 256`.
            unsafe {
                let rec = ring.add(prod as usize).cast::<u8>();
                let slice =
                    core::slice::from_raw_parts_mut(rec, core::mem::size_of::<FwDevctlRec>());
                slice.fill(0);
                fill(slice)?;
                shim::clean_range(rec, core::mem::size_of::<FwDevctlRec>());
                if asserts_power {
                    self.inc_sksm_power_assert_tally();
                }
                shim::dsb_sy();
                tx.devctl_prod = next;
                tx.devctl_posted = posted;
                core::ptr::write_volatile(&raw mut (*ctrl_st).producer, next.to_le());
                shim::clean_range(ctrl_st.cast::<u8>(), core::mem::size_of::<FwRingState>());
            }
            (next, posted)
        };
        // SAFETY: `rtk.ptr` is kept live by `RtkGuard` until after this call returns.
        to_result(unsafe {
            bindings::apple_rtkit_send_message(
                rtk.ptr,
                regs::EP_DOORBELL,
                CLASSIC_DEVCTL_DB,
                core::ptr::null_mut(),
                false,
            )
        })?;
        Ok(next)
    }

    /// `sksm_devctl_post`, waiting out a full ring as `sksm_context_kill` waits for its record:
    /// up to 200 ms while firmware stays healthy. Only for posts from task context outside the
    /// kick gate.
    fn sksm_devctl_post_waiting(
        &self,
        asserts_power: bool,
        fill: impl Fn(&mut [u8]),
    ) -> Result<u32> {
        let mut polls = 0u32;
        loop {
            match self.sksm_devctl_post(asserts_power, &fill) {
                Err(e) if e == EBUSY && polls < 4000 => {
                    polls += 1;
                    fsleep(Delta::from_micros(50));
                }
                r => return r,
            }
        }
    }

    /// The DevCtl records firmware has consumed, counted as `devctl_posted` counts them: how far
    /// it got through the ring, which it consumes in order (stock `control_witnessed`,
    /// g17/channel.rs:25-55).
    pub(crate) fn sksm_control_witnessed(&self) -> u64 {
        self.control_progress().0
    }

    /// Consumed DevCtl records and the last confirmed scheduler release, in the
    /// same absolute sequence space and sampled under the producer lock.
    fn control_progress(&self) -> (u64, u64) {
        let ctrl_st = {
            let store = self.init_store.lock();
            match store.as_ref() {
                Some(owned) => owned.data.pri_ctrl_state,
                None => return (0, 0),
            }
        };
        if ctrl_st.is_null() {
            return (0, 0);
        }
        let tx = self.sksm_tx.lock();
        shim::flush_inval_range(ctrl_st.cast::<u8>(), core::mem::size_of::<FwRingState>());
        // SAFETY: `ctrl_st` is a valid device-lifetime `FwRingState`.
        let cons =
            unsafe { u32::from_le(core::ptr::read_volatile(&raw const (*ctrl_st).consumer)) };
        (
            devctl_witnessed(tx.devctl_prod, cons, tx.devctl_posted),
            tx.control_released,
        )
    }

    /// A QoS ID for a new SKSM context (`SksmQos::acquire_id`).
    pub(crate) fn sksm_qos_acquire_id(&self) -> Option<u8> {
        self.sksm_qos.acquire_id(self.sksm_control_witnessed())
    }

    /// The fence of something firmware may have seen up to now: the next DevCtl record. Once
    /// firmware consumed one posted after this, it is done with everything before (stock
    /// `control_fence`, g17/channel.rs:33-42).
    pub(crate) fn control_fence(&self) -> u64 {
        devctl_fence(self.sksm_tx.lock().devctl_posted)
    }

    /// What a new VM's ASID is picked by (`Vm::attach_queue`, `uat::pick_asid`): firmware's
    /// control-ring progress, and the ASIDs the queue records of pooled SKSM graphs still name,
    /// as stock holds an application context while an installed queue record names it
    /// (`FirmwarePages::_hold`, g17/context.rs:252-266; `effective_fences`, mmu.rs:2347-2357).
    pub(crate) fn asid_pick_state(&self) -> (u64, u64) {
        let names = self.sksm_comp_graphs.lock().named_asids()
            | self.sksm_render_graphs.lock().graphs.named_asids();
        (self.sksm_control_witnessed(), names)
    }

    /// An SKSM context gives its QoS ID back. One firmware may have seen is fenced by the next
    /// DevCtl record (`control_fence`).
    pub(crate) fn sksm_qos_release_id(&self, id: u8, seen: bool) {
        let fence = if seen { self.control_fence() } else { 0 };
        self.sksm_qos.release_id(id, fence);
    }

    /// Whether firmware consumed the DevCtl record `sksm_devctl_post` returned `next` for.
    fn sksm_devctl_consumed(&self, next: u32) -> bool {
        let ctrl_st = {
            let store = self.init_store.lock();
            match store.as_ref() {
                Some(owned) => owned.data.pri_ctrl_state,
                None => return false,
            }
        };
        if ctrl_st.is_null() {
            return false;
        }
        shim::flush_inval_range(ctrl_st.cast::<u8>(), core::mem::size_of::<FwRingState>());
        // SAFETY: `ctrl_st` is a valid device-lifetime `FwRingState`.
        let cons =
            unsafe { u32::from_le(core::ptr::read_volatile(&raw const (*ctrl_st).consumer)) };
        (cons.wrapping_sub(next) & 0xff) < 128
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
        kc.ring.contains(&cookie)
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

    /// Normal IRQ and rescan retirement. Fault and stopped-queue settlement
    /// have their own evidence and continue to use the single stamp.
    fn completion_stamp(ent: &SlotEntry) -> u64 {
        let fs = ent.user_stamp_cpu as *mut u8;
        // Only M5 render registrations watch a tiling cell on SKSM.
        let ta = ent
            .watch
            .as_ref()
            .filter(|w| w.sksm.is_some())
            .map_or(0, |w| w.tiling_stamp_cpu);
        if ta == 0 {
            // SAFETY: the slots lock pins the registered cell.
            return unsafe { Self::read_user_stamp(ent) };
        }
        // SAFETY: both aligned WC cells live until unregister under the same lock.
        let (fs, ta) = unsafe {
            (
                u32::from_le(core::ptr::read_volatile(fs.cast::<u32>())),
                u32::from_le(core::ptr::read_volatile(ta as *const u32)),
            )
        };
        crate::fence::m5_render_stamp(ta, fs, ent.slot.retired_lockless())
    }

    /// The completion stamp in a pipe's `user_stamp` cell (24 bits, `stamp * 0x100` on the wire).
    ///
    /// # Safety
    /// The registration must still pin its stamp cell.
    unsafe fn read_user_stamp(ent: &SlotEntry) -> u64 {
        let p = ent.user_stamp_cpu as *mut u8;
        /* Every stamp cell is write-combined (SKSM support pages, Classic queue graphs), read as
         * stock reads a user stamp (g16/graph.rs:131; g17/port.rs:1022-1028). */
        // SAFETY: the caller guarantees `p` is a live `user_stamp` cell.
        let raw = u32::from_le(unsafe { core::ptr::read_volatile(p.cast::<u32>()) });
        if ent.m5_compute {
            crate::fence::m5_compute_stamp(raw, ent.slot.retired_lockless())
        } else {
            u64::from(raw / 0x100)
        }
    }

    /// Hand every compute completion record firmware appended since the last walk to the slot
    /// of its QID (`StampSlot::note_compute_record`), as stock's compute retirement takes a
    /// kick's execution times from its record (g17/initdata.rs:1280-1345,
    /// g17/queue/compute/retirement.rs:416-474). A record precedes its kick's stamp, so a walk
    /// before the stamps are read finds the record of every kick they retire. The walk stops at
    /// the first slot whose control word it has seen, where firmware writes next. A record whose
    /// times firmware is still writing is read again by later walks, and the walk goes on past it,
    /// as stock's does (`fold_reader` leaves such a record unobserved and reads the others).
    ///
    /// When a stamp of `events` covers a compute command whose record the walk did not find, the
    /// whole ring is read once and the next walk starts after its newest record, as stock does
    /// (`resync_compute_completions`, g17/initdata.rs:1314-1345, run when a covered request is
    /// still unobserved, g17/runtime.rs:3543-3558): firmware's first record need not be in slot
    /// 0, and a walk that stopped short of it would never reach it. In hard IRQ that read runs
    /// at most every 100 ms.
    fn fold_compute_records(&self, events: &[u32; 4]) {
        let ring = self.comp_records_cpu.load(Ordering::Acquire) as usize as *mut u8;
        if ring.is_null() {
            return;
        }
        let mut scan = self.comp_scan.lock();
        if scan.seen.len() != COMP_RECORDS {
            return;
        }
        let slots = self.slots.lock();
        core::sync::atomic::fence(Ordering::Acquire);
        for i in 0..COMP_UNFINISHED {
            let Some(at) = scan.unfinished[i] else {
                continue;
            };
            let (control, start, end) = Self::compute_record(ring, at);
            if control != scan.seen[at] {
                /* Firmware reused the slot: the walk reads its new record when it gets there. */
                scan.unfinished[i] = None;
            } else if start != 0 && end != 0 {
                scan.unfinished[i] = None;
                Self::hand_compute_record(&slots[..], control, start, end);
            }
        }
        for _ in 0..COMP_RECORDS {
            let at = scan.next;
            let (control, start, end) = Self::compute_record(ring, at);
            if control == scan.seen[at] {
                break;
            }
            scan.seen[at] = control;
            scan.next = (at + 1) % COMP_RECORDS;
            if start == 0 || end == 0 {
                scan.read_again(at);
            } else {
                Self::hand_compute_record(&slots[..], control, start, end);
            }
        }
        let missing = events.iter().enumerate().any(|(w, &mask)| {
            (0..32).filter(|b| mask & (1 << b) != 0).any(|b| {
                slots
                    .get(w * 32 + b)
                    .and_then(Option::as_ref)
                    .is_some_and(|ent| {
                        // SAFETY: as in `retire_qid_hardirq`.
                        let hw = unsafe { Self::read_user_stamp(ent) };
                        ent.slot.awaits_compute_record(hw)
                    })
            })
        });
        let now = shim::timer_counter();
        if !missing || now.wrapping_sub(scan.resynced_at) < shim::timer_freq() / 10 {
            return;
        }
        scan.resynced_at = now;
        core::sync::atomic::fence(Ordering::Acquire);
        let mut newest: Option<(usize, u64)> = None;
        for at in 0..COMP_RECORDS {
            let (control, start, end) = Self::compute_record(ring, at);
            scan.seen[at] = control;
            if control == 0 {
                continue;
            }
            if newest.is_none_or(|(_, latest)| end > latest) {
                newest = Some((at, end));
            }
            if start != 0 && end != 0 {
                Self::hand_compute_record(&slots[..], control, start, end);
            } else {
                scan.read_again(at);
            }
        }
        scan.next = newest.map_or(0, |(at, _)| (at + 1) % COMP_RECORDS);
    }

    /// Compute completion record `at` of `ring`: its control word and `[start, end]` ticks.
    /// `comp_ring0` is cache-coherent DMA (`asahi/g17/initdata.rs:1308`), ordered by the
    /// `Acquire` fence at the start of `fold_compute_records`.
    fn compute_record(ring: *mut u8, at: usize) -> (u64, u64, u64) {
        // SAFETY: `at < COMP_RECORDS`; the ring is a device-lifetime object of `COMP_RECORDS`
        // records.
        let rec = unsafe { ring.add(at * COMP_RECORD_BYTES) };
        // SAFETY: `word < 8` of the record above.
        let read = |word: usize| unsafe {
            u64::from_le(core::ptr::read_volatile(rec.cast::<u64>().add(word)))
        };
        (read(0), read(2) & COMP_TIME_MASK, read(5) & COMP_TIME_MASK)
    }

    /// Give a record's `[start, end]` to the pending command of the QID and kick its control word
    /// names (stock `fold_reader`, g17/queue/compute/retirement.rs:420-425).
    fn hand_compute_record(slots: &[Option<SlotEntry>], control: u64, start: u64, end: u64) {
        let qid = ((control >> 9) & 0x7f) as usize;
        let kick =
            (((control >> 8) & 0x00ff_ffff_ff00) | ((control >> 48) & 0xff)) & 0xff_ffff_ffff;
        if let Some(ent) = slots.get(qid).and_then(Option::as_ref) {
            ent.slot.note_compute_record(kick, start, end);
        }
    }

    /// Retire `ev`'s slot up to its stamp cell. Runs under `slots`, so `unregister_slot` (and
    /// `finish_slot`) is a barrier: once it returns, no IRQ uses the slot or its stamp cell.
    /// True when the stamps must be read again (`StampSlot::needs_rescan`, with the stamp cell
    /// read again): the event's completion may land after this retirement.
    fn retire_qid_hardirq(&self, ev: u32, gpu_ts: u64) -> bool {
        if ev >= MAX_QIDS {
            return false;
        }
        let slots = self.slots.lock();
        let lagging = slots[ev as usize].as_ref().is_some_and(|ent| {
            let hw_stamp = Self::completion_stamp(ent);
            let now_ns = crate::fence::now_ns();
            ent.slot.request_rescan(now_ns);
            let asid = ent.asid;
            ent.slot
                .retire_hardirq_with_feed(hw_stamp, gpu_ts, |start, end| {
                    self.feed.note(asid, start, end, now_ns);
                });
            if self.spec.is_classic() {
                return false;
            }
            let now = Self::completion_stamp(ent);
            ent.slot.needs_rescan(now, now_ns)
        });
        let drained =
            self.spec.is_classic() && !slots.iter().flatten().any(|e| e.slot.in_flight() > 0);
        drop(slots);
        if drained {
            self.classic_power_drained();
        }
        self.note_m5_busy();
        lagging
    }

    /// M5: a retirement under the core gating hold; the hold goes once nothing has run for
    /// `M5_GATING_IDLE_MS` since (`run_m5_gating_idle`).
    fn note_m5_busy(&self) {
        if self.m5_gating_held.load(Ordering::Relaxed) {
            self.m5_last_busy
                .store(shim::timer_counter(), Ordering::Relaxed);
            shim::delayed_work_arm(self.m5_idle_work(), M5_GATING_IDLE_MS);
        }
        self.note_m5_thermal_activity();
    }

    #[inline]
    fn note_m5_thermal_activity(&self) {
        if !self.spec.is_m5_family() || !self.is_healthy() {
            return;
        }
        self.m5_thermal_active.store(true, Ordering::Relaxed);
        if !self.m5_thermal_armed.swap(true, Ordering::AcqRel) {
            shim::delayed_work_arm(self.m5_thermal_work(), M5_THERMAL_PERIOD_MS);
        }
    }

    /// An isolated render in a refill-bound stream has no following kick
    /// to prompt another IRQ. Give its fragment stamp the normal bounded
    /// rescan window from publication, even if the mailbox is still quiet.
    pub(crate) fn probe_render_stamp(&self, slot: &StampSlot) {
        let now = crate::fence::now_ns();
        if self.feed.wanted(now) && !slot.sustained() {
            slot.request_rescan(now);
            shim::hrtimer_arm(self.stamp_rescan());
        }
    }

    /// The stamp rescan (`stamp_rescan_cb`), in hard-IRQ context: retire every SKSM slot whose
    /// stamps must be read again (`StampSlot::needs_rescan`), up to its stamp cell. A completion
    /// can lag the event that reports it, and no other event comes for it: stock reads the stamps
    /// again every 50 us while a finished command is not retired (`queue_poll`,
    /// g17/mod.rs:2119-2150), or while a noted completion is not observed on a pair with work in
    /// flight (`render_needs_rescan`, g17/runtime/render.rs:1852-1880). True while one still
    /// lags, to read them again.
    fn rescan_stamps(&self) -> bool {
        if !self.is_healthy() {
            return false;
        }
        let _guard = self.event_lock.lock();
        /* No stamp event here: the walk only, without the whole-ring read. */
        self.fold_compute_records(&[0; 4]);
        let gpu_ts = shim::timer_counter();
        let now_ns = crate::fence::now_ns();
        let slots = self.slots.lock();
        let mut lagging = false;
        let mut retired = 0;
        for ent in slots.iter().flatten() {
            let hw_stamp = Self::completion_stamp(ent);
            if !ent.slot.needs_rescan(hw_stamp, now_ns) {
                continue;
            }
            let asid = ent.asid;
            retired += ent
                .slot
                .retire_hardirq_with_feed(hw_stamp, gpu_ts, |start, end| {
                    self.feed.note(asid, start, end, now_ns);
                });
            let now = Self::completion_stamp(ent);
            lagging |= ent.slot.needs_rescan(now, now_ns);
        }
        drop(slots);
        if retired != 0 {
            self.note_m5_busy();
            self.progress.notify();
            self.sweep_quarantine_soon();
            self.maybe_queue_feed_work();
        }
        lagging
    }

    fn stamp_rescan(&self) -> *mut shim::HrTimerCtx {
        self.stamp_rescan.load(Ordering::Acquire) as usize as *mut shim::HrTimerCtx
    }

    fn power_now(&self) -> u64 {
        self.power_epoch.elapsed().as_nanos() as u64
    }

    /// The Classic governor's service (stock g16/power.rs:526-602 `service_power`, without the
    /// thermal and CLPC ceilings: the ceiling is the board's top state). It runs before every
    /// publication (`publishing`; stock g16/engine.rs:1194 then `stat_publish`, 4536), which then
    /// counts as busy, and from `classic_power_work` while the governor has something to check.
    /// A changed state is written to the three GLOBALS selectors before the publication's
    /// doorbell.
    pub(crate) fn classic_power_service(&self, publishing: bool) {
        let now = self.power_now();
        /* Busy at the top state inside a window whose close is armed: the service would change
         * nothing, so a publication skips the lock. */
        if publishing && now < self.classic_power_steady.load(Ordering::Acquire) {
            return;
        }
        let mut p = self.classic_power.lock();
        if !p.ready {
            return;
        }
        let limit = p.gov.top;
        let busy = p.gov.is_busy();
        let target = p.gov.govern(now, limit, busy);
        if target != p.effective {
            self.classic_publish_pstate(target);
            p.effective = target;
        }
        if publishing {
            p.gov.busy(now);
        }
        let next = p.gov.next_check(now, limit);
        if let Some(ns) = next {
            shim::delayed_work_arm(
                self.classic_power_work(),
                ns.div_ceil(1_000_000).min(u64::from(u32::MAX)) as u32,
            );
        }
        /* Set after the arm above: the window's close is pending whenever a publication skips. */
        self.classic_power_steady
            .store(p.gov.steady_until(limit).unwrap_or(0), Ordering::Release);
    }

    /// Every Classic submission retired: the governor's engine drained (stock g16/poll.rs:1886-
    /// 1891). A decaying state is given back a window later.
    fn classic_power_drained(&self) {
        let now = self.power_now();
        let mut p = self.classic_power.lock();
        if !p.ready {
            return;
        }
        p.gov.idle(now);
        self.classic_power_steady.store(0, Ordering::Release);
        let next = p.gov.next_check(now, p.gov.top);
        drop(p);
        if let Some(ns) = next {
            shim::delayed_work_arm(
                self.classic_power_work(),
                ns.div_ceil(1_000_000).min(u64::from(u32::MAX)) as u32,
            );
        }
    }

    /// Publish performance state `target` in the GLOBALS p-state selectors, in hundredths
    /// (stock g16/power.rs:593-596; 26B123 offsets 0x8c, 0x90 and 0x9c).
    /// Classic: the engine-wide ordinal of the render being published, from 1, and its work UUID,
    /// one more: stock's `draw` and `uuid: draw + 1` (g16/engine.rs:2771, 4116), so two pairs or
    /// VMs never give firmware one UUID.
    pub(crate) fn classic_next_draw_uuid(&self) -> u32 {
        let draw = self.classic_draws.fetch_add(1, Ordering::Relaxed) + 1;
        (draw as u32).wrapping_add(1)
    }

    /// Classic: the engine-wide index of the compute command being published, from 0: stock's
    /// `compute_index: n - 1` and command ID (g16/engine.rs:3840, 3933-3934), so two pipes or VMs
    /// never give firmware one index.
    pub(crate) fn classic_next_compute_index(&self) -> u32 {
        self.classic_computes.fetch_add(1, Ordering::Relaxed) as u32
    }

    /// Classic: the device's count of renders running InitBM in flight, for
    /// `StampSlot::note_initbm`.
    pub(crate) fn classic_initbm_live(&self) -> &Arc<AtomicU32> {
        &self.classic_initbm_live
    }

    /// Classic: whether a render running InitBM is in flight on the device, any queue or VM: a
    /// cross-engine barrier then holds, as stock's does while any live flight carries `InitBM`
    /// (`cross_engine_barrier_type`, g16/engine.rs:150-168, 4000-4003, 4364-4371).
    pub(crate) fn classic_initbm_in_flight(&self) -> bool {
        self.classic_initbm_live.load(Ordering::Acquire) != 0
    }

    fn classic_publish_pstate(&self, target: u32) {
        let g = self.classic_globals_cpu.load(Ordering::Acquire) as usize as *mut u8;
        if g.is_null() {
            return;
        }
        // SAFETY: `classic_globals_cpu` is the live GLOBALS object (16 KiB coherent DMA).
        unsafe {
            for off in [0x8cusize, 0x90, 0x9c] {
                core::ptr::write_volatile(g.add(off).cast::<u32>(), (target * 100).to_le());
            }
        }
        /* Write-combined GLOBALS: the selectors, then a barrier (stock g16/power.rs:591-595). */
        shim::dsb_sy();
    }

    fn classic_scrub_work(&self) -> *mut shim::DelayedWorkCtx {
        self.classic_scrub_work.load(Ordering::Acquire) as usize as *mut shim::DelayedWorkCtx
    }

    fn classic_power_work(&self) -> *mut shim::DelayedWorkCtx {
        self.classic_power_work.load(Ordering::Acquire) as usize as *mut shim::DelayedWorkCtx
    }

    fn m5_idle_work(&self) -> *mut shim::DelayedWorkCtx {
        self.m5_idle_work.load(Ordering::Acquire) as usize as *mut shim::DelayedWorkCtx
    }

    fn m5_thermal_work(&self) -> *mut shim::DelayedWorkCtx {
        self.m5_thermal_work.load(Ordering::Acquire) as usize as *mut shim::DelayedWorkCtx
    }

    fn publish_m5_power_budget(&self, budget_mw: u32) {
        let pol = self.sksm_policy_cpu.load(Ordering::Acquire) as usize as *mut u8;
        if pol.is_null() {
            return;
        }
        // SAFETY: `sksm_policy_cpu` is a live 0x4000-byte RegionC mapping (`0x88 + 4 <= 0x4000`).
        unsafe {
            let p = pol.add(M5_REGION_C_POWER_BUDGET);
            core::ptr::write_volatile(p.cast::<u32>(), budget_mw.to_le());
            shim::clean_range(p, 4);
        }
    }

    fn release_m5_thermal_outputs(&self) {
        let mut st = self.m5_thermal.lock();
        st.active = false;
        st.prev_temp_mc = None;
        if st.max_mw != 0 && (st.budget_mw != st.max_mw || st.unpublished) {
            self.publish_m5_power_budget(st.max_mw);
            st.budget_mw = st.max_mw;
            st.unpublished = false;
        }
        if st.fans_active && shim::fans_request(core::ptr::null_mut(), 0, 0) >= 0 {
            st.fans_active = false;
        }
        drop(st);
        let clpc = self.clpc_ctx.lock().clone();
        if let Some(clpc) = clpc {
            shim::clpc_set_power_mw(clpc.raw(), 0);
        }
    }

    fn run_m5_thermal_tick(&self) {
        if !self.spec.is_m5_family() {
            return;
        }
        if !self.is_healthy() {
            self.m5_thermal_armed.store(false, Ordering::Release);
            self.release_m5_thermal_outputs();
            return;
        }
        let pol = self.sksm_policy_cpu.load(Ordering::Acquire) as usize as *mut u8;
        let bundle = self.sksm_bundle_cpu.load(Ordering::Acquire) as usize as *mut u8;
        if pol.is_null() || bundle.is_null() {
            self.m5_thermal_armed.store(false, Ordering::Release);
            return;
        }
        let now_ns = crate::fence::now_ns();
        if self.m5_thermal_active.swap(false, Ordering::AcqRel) {
            self.m5_thermal_last_activity_ns
                .store(now_ns, Ordering::Relaxed);
        }
        let last = self.m5_thermal_last_activity_ns.load(Ordering::Relaxed);
        let idle = last == 0 || now_ns.saturating_sub(last) >= M5_THERMAL_IDLE_NS;
        // SAFETY: `pol` is 0x4000 bytes (`0x88 + 4`) and coherent WB `bundle` is 0x34000 bytes
        // (`0x5380 + 0xad4 + 4 <= 0x34000`).
        let (live_budget, power_mw, clamped) = unsafe {
            let live_budget = u32::from_le(core::ptr::read_volatile(
                pol.add(M5_REGION_C_POWER_BUDGET).cast::<u32>(),
            ));
            let base = bundle.add(M5_BUNDLE_POLICY_OFF);
            let power_mw = u32::from_le(core::ptr::read_volatile(
                base.add(M5_POLICY_GPU_POWER).cast::<u32>(),
            ));
            let mask = u32::from_le(core::ptr::read_volatile(
                base.add(M5_POLICY_LIMITER_MASK).cast::<u32>(),
            ));
            let limit = u32::from_le(core::ptr::read_volatile(
                base.add(M5_POLICY_LIMITER_LIMIT).cast::<u32>(),
            ));
            let clamped = (mask & M5_LIMITER_EMERGENCY) != 0 && limit <= M5_LIMITER_FLOOR;
            (live_budget, power_mw, clamped)
        };
        let target_mc = if idle {
            None
        } else {
            shim::zone_passive(c"macsmc_soc_die")
        };
        let clpc = self.clpc_ctx.lock().clone();
        let cap_mw = if let Some(ref clpc) = clpc {
            shim::clpc_set_power_mw(clpc.raw(), if idle { 0 } else { power_mw });
            if target_mc.is_some() {
                shim::clpc_power_cap(clpc.raw())
            } else {
                0
            }
        } else {
            0
        };
        let temp_mc = target_mc.and_then(|_| m5_hotspot_temp_mc());
        let mut st = self.m5_thermal.lock();
        let (pub_budget, fan_req) = st.step(
            target_mc,
            live_budget,
            self.spec.max_power_budget,
            power_mw,
            clamped,
            cap_mw,
            temp_mc,
            idle,
            now_ns,
        );
        if let Some(budget_mw) = pub_budget {
            self.publish_m5_power_budget(budget_mw);
        }
        if let Some(permille) = fan_req {
            let step = if permille != 0 && st.fans_active {
                M5_FAN_STEP_RPM
            } else {
                0
            };
            let ret = shim::fans_request(core::ptr::null_mut(), permille, step);
            if ret >= 0 {
                st.fans_active = permille != 0;
            } else if permille != 0 {
                // Multi-fan requests can fail partway after taking earlier fans manual;
                // immediately hand all fans back to SMC auto control.
                let rb = shim::fans_request(core::ptr::null_mut(), 0, 0);
                st.fans_active = rb < 0;
            }
        }
        let rearm = !idle || st.fans_active || (st.max_mw != 0 && st.budget_mw != st.max_mw);
        drop(st);
        if !self.is_healthy() {
            self.m5_thermal_armed.store(false, Ordering::Release);
            self.release_m5_thermal_outputs();
            return;
        }
        if rearm {
            shim::delayed_work_arm(self.m5_thermal_work(), M5_THERMAL_PERIOD_MS);
        } else {
            self.m5_thermal_armed.store(false, Ordering::Release);
            core::sync::atomic::fence(Ordering::SeqCst);
            if self.m5_thermal_active.load(Ordering::Acquire)
                && self.is_healthy()
                && !self.m5_thermal_armed.swap(true, Ordering::AcqRel)
            {
                shim::delayed_work_arm(self.m5_thermal_work(), M5_THERMAL_PERIOD_MS);
            }
        }
    }

    fn stop_m5_thermal(&self) {
        if !self.spec.is_m5_family() {
            return;
        }
        shim::delayed_work_cancel(self.m5_thermal_work());
        self.m5_thermal_active.store(false, Ordering::Release);
        self.m5_thermal_armed.store(false, Ordering::Release);
        self.release_m5_thermal_outputs();
    }

    /// Let the M5 cores power-gate again once nothing has run for `M5_GATING_IDLE_MS`: stock
    /// holds `G17_GATING_HOLD` from a work submission until its idle check finds the GPU idle
    /// for `IDLE_HOLD_NS` (g17/mod.rs:1228-1250 `idle_check`, g17/power.rs:9 and :218), then
    /// releases it (g17/port.rs:451 `release_m5_gating`). Runs from `m5_idle_work`, which every
    /// retirement under the hold arms; a submission takes the hold again before its doorbell
    /// (`sksm_submit_m5_compute`, `sksm_submit_m5_render_pair`), as stock's
    /// `submit_m5_work_held` does, so the first work after idle waits on the same readback
    /// stock's does.
    fn run_m5_gating_idle(&self) {
        if self.shutdown_done.load(Ordering::Acquire)
            || !self.m5_gating_held.load(Ordering::Acquire)
        {
            return;
        }
        /* Submissions take and set the hold under `sksm_tx`. */
        let _tx = self.sksm_tx.lock();
        if self.any_work_in_flight() {
            /* Its retirement arms this again. */
            return;
        }
        let hold = shim::timer_freq() * u64::from(M5_GATING_IDLE_MS) / 1000;
        let idle = shim::timer_counter().wrapping_sub(self.m5_last_busy.load(Ordering::Relaxed));
        if idle < hold {
            let left = (hold - idle) * 1000 / shim::timer_freq().max(1);
            shim::delayed_work_arm(self.m5_idle_work(), left as u32 + 1);
            return;
        }
        self.release_m5_gating_hold();
    }

    /// Whether any registered slot still has a submission firmware has not completed.
    fn any_work_in_flight(&self) -> bool {
        self.slots
            .lock()
            .iter()
            .flatten()
            .any(|e| e.slot.in_flight() > 0)
    }

    /// Stop completion delivery on `ev` and end every fence still pending on its slot: retire
    /// what the stamp cell shows finished, and cancel the rest. Call only once firmware can no
    /// longer run that work (it drained, was killed, or a GPU recovery dropped it): a fence
    /// never ends while its job may still run.
    pub(crate) fn finish_slot(&self, ev: u32) {
        if ev >= MAX_QIDS {
            return;
        }
        let Some(ent) = self.slots.lock()[ev as usize].take() else {
            return;
        };
        // SAFETY: as in `retire_qid_hardirq`; the caller still holds the pipe or graph.
        let hw_stamp = unsafe { Self::read_user_stamp(&ent) };
        ent.slot.retire_hardirq(hw_stamp, shim::timer_counter());
        ent.slot.abort_all(ECANCELED);
        ent.slot.drain_retired_timestamps();
    }

    /// Unconsumed records a Classic 27.2 submit channel may hold: the firmware's look-ahead
    /// (stock `hw::sizes::AHEAD_RECORDS`, g16/channel.rs `post_ahead`) on its 256-slot ring.
    const CLASSIC_AHEAD_RECORDS: u32 = 128;

    /// Reserve room for `n` records on `ring`. A Classic channel holds at most
    /// `CLASSIC_AHEAD_RECORDS` unconsumed records. An SKSM work-ring slot is free once both
    /// firmware consumers (+0x0 and +0x10) passed it (stock g17/initdata.rs `work_ready`: the next
    /// producer differs from both). A ring that stays full for 10 ms is refused with EAGAIN, before
    /// anything of the kick is committed, as stock refuses before its commit (g16/channel.rs:203-229,
    /// g17/port.rs:351-362); `drmIoctl` retries it. EIO once firmware crashed. Nothing sleeps
    /// holding a tx lock, so DevCtl records (TVB-grow replies, ContextKill) never wait behind a
    /// full ring.
    pub(crate) fn reserve_room(&self, ring: SubmitRing, n: u32) -> Result<RingRoom<'_>> {
        for _ in 0..40 {
            if self.crashed.load(Ordering::Acquire) != 0 {
                return Err(EIO);
            }
            if self.try_reserve(ring, n)? {
                return Ok(RingRoom { fw: self, ring, n });
            }
            fsleep(Delta::from_micros(250));
        }
        Err(EAGAIN)
    }

    /// `n` records of room on `ring` if it has them now, else `None`: a command that finds the
    /// ring full waits for room off the KICK (`Queue::await_fw`).
    pub(crate) fn try_reserve_room(
        &self,
        ring: SubmitRing,
        n: u32,
    ) -> Result<Option<RingRoom<'_>>> {
        if self.crashed.load(Ordering::Acquire) != 0 {
            return Err(EIO);
        }
        Ok(self
            .try_reserve(ring, n)?
            .then_some(RingRoom { fw: self, ring, n }))
    }

    fn try_reserve(&self, ring: SubmitRing, n: u32) -> Result<bool> {
        match ring {
            SubmitRing::Classic(ch) => {
                let priv_cpu = self.priv_cpu_ptr.load(Ordering::Acquire) as usize as *mut u8;
                if ch >= 3 || priv_cpu.is_null() {
                    return Err(ENODEV);
                }
                let mut tx = self.classic_tx.lock();
                // SAFETY: `0x400 + ch * 0x40` lies inside `priv_cluster`
                // (`CLASSIC_PRIV_CLUSTER_SIZE`, write-combined).
                let cons = unsafe {
                    let rp = priv_cpu.add(0x400 + ch * 0x40);
                    u32::from_le(core::ptr::read_volatile(rp.cast::<u32>())) & 0xff
                };
                let outstanding = tx.prod[ch].wrapping_sub(cons) & 0xff;
                if outstanding + tx.reserved[ch] + n > Self::CLASSIC_AHEAD_RECORDS {
                    return Ok(false);
                }
                tx.reserved[ch] += n;
                Ok(true)
            }
            SubmitRing::Sksm(ch) => {
                let mut tx = self.sksm_tx.lock();
                let st = tx.work_states.get(ch).copied().ok_or(EINVAL)?;
                if st.is_null() || tx.work_rings[ch].is_null() {
                    return Err(ENODEV);
                }
                // SAFETY: `st` is a valid device-lifetime `FwRingState`, write-combined.
                let (cons, cons_b) = unsafe {
                    (
                        u32::from_le(core::ptr::read_volatile(&raw const (*st).consumer)),
                        u32::from_le(core::ptr::read_volatile(&raw const (*st).completion)),
                    )
                };
                let prod = tx.work_prod[ch] & 0xff;
                let free = |c: u32| c.wrapping_sub(prod).wrapping_sub(1) & 0xff;
                if free(cons).min(free(cons_b)) < tx.work_reserved[ch] + n {
                    return Ok(false);
                }
                tx.work_reserved[ch] += n;
                Ok(true)
            }
        }
    }

    /// Post one 0x18-byte `SubmitRecord` into reserved room on a Classic 27.2 channel and ring
    /// mailbox EP 0x21 doorbell `0x0083_0000_0000_0000 | ch`. Only the doorbell can fail.
    pub(crate) fn submit_classic_work(
        &self,
        room: &mut RingRoom<'_>,
        qinfo_va: u64,
        head: u16,
        event_slot: u8,
        new_queue: bool,
    ) -> Result {
        let is_g15_abi = self.spec.is_classic_g15();
        let ring_hdr: usize = if is_g15_abi { 8 } else { 0 };
        let Some(rtk) = self.acquire_rtk_pri() else {
            return Err(ENODEV);
        };
        let priv_cpu = self.priv_cpu_ptr.load(Ordering::Acquire) as usize as *mut u8;
        if priv_cpu.is_null() {
            return Err(ENODEV);
        }
        self.classic_power_service(true);
        let mut tx = self.classic_tx.lock();
        let ch = room.take(&mut tx.reserved);
        let st_off = 0x400 + ch * 0x40;
        let rg_off = 0x31000 + ch * 0x2000;
        let prod = tx.prod[ch] & 0xff;
        let rec_off = rg_off + ring_hdr + (prod as usize) * 0x18;

        // SAFETY: offsets are inside `priv_cluster` (`CLASSIC_PRIV_CLUSTER_SIZE` bytes).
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
            /* Write-combined: the record, a barrier, the producer, a barrier, as stock posts
             * (`Channels::post_inner`, g16/channel.rs:220-227). */
            shim::dsb_sy();

            let next_prod = (prod + 1) & 0xff;
            tx.prod[ch] = next_prod;
            if ring_hdr != 0 {
                let wp = priv_cpu.add(rg_off).cast::<u32>();
                core::ptr::write_volatile(wp, next_prod.to_le());
            } else {
                let wp = priv_cpu.add(st_off + 0x20).cast::<u32>();
                core::ptr::write_volatile(wp, next_prod.to_le());
            }
            shim::dsb_sy();
        }
        drop(tx);

        let db_msg = CLASSIC_DOORBELL_PREFIX | (ch as u64);
        shim::trace_doorbell(0, ch as u32, 0, 0);
        // SAFETY: `rtk.ptr` is kept live by `RtkGuard` until after this call returns.
        let rc = unsafe {
            bindings::apple_rtkit_send_message(
                rtk.ptr,
                regs::EP_DOORBELL,
                db_msg,
                core::ptr::null_mut(),
                false,
            )
        };
        shim::trace_doorbell(1, ch as u32, 0, rc);
        to_result(rc)
    }

    /// A step after a kick committed its stamp failed (a doorbell the mailbox refused): the
    /// work is published and cannot be taken back, so the device is lost (`fail_stop`), which
    /// ends the kick's fences with EIO. Stock: "after a successful transaction, publication is
    /// infallible" (g17/mod.rs:955-975).
    pub(crate) fn published_or_lost(&self, r: Result, what: &str) {
        if r.is_err() {
            self.fail_stop(what);
        }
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
    }

    /// Install an M5 compute or render `PagePoolDescriptor` row (`cmd::encode_sksm_page_pool_m5`)
    /// at `slot` (0x40-byte stride).
    pub(crate) fn sksm_install_page_pool_m5(&self, slot: u32, row: &[u8; 0x40]) {
        let pp_cpu = self.sksm_pp_cpu.load(Ordering::Acquire) as usize as *mut u8;
        let off = (slot as usize) * 0x40;
        if pp_cpu.is_null() || off + 0x40 > PAGE_SIZE {
            return;
        }
        // SAFETY: `off + 0x40 <= PAGE_SIZE` inside `page_pool_desc`.
        unsafe {
            core::ptr::copy_nonoverlapping(row.as_ptr(), pp_cpu.add(off), 0x40);
        }
        // SAFETY: aligned cache clean.
        unsafe { shim::clean_range(pp_cpu.add(off), 64) };
    }

    /// Publish an SKSM command's queues (`owners`) in the QoS table before its work is exposed,
    /// and hand them to its stamp entry, which completes them when it leaves `slot`'s ring
    /// (stock `qos_publish`, g17/port.rs:1036-1077; the completions on retirement and
    /// cancellation, g17/port.rs:1081-1110).
    pub(crate) fn sksm_qos_publish(
        &self,
        slot: &StampSlot,
        stamp: u64,
        owners: &[QosOwner],
        scheduler_va: u64,
        qos_class: u8,
        qos_share: u32,
    ) {
        if self
            .sksm_qos
            .publish(owners, scheduler_va, qos_class, qos_share)
            && !slot.set_qos(stamp, &self.sksm_qos, owners)
        {
            self.sksm_qos.complete(owners);
        }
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
        let tag = 0x0020_0800_0002_1008u64 | (u64::from(qid) << 44);
        let term = (3u64 * (4 - u64::from(prio)) + 0x3fe).wrapping_shl(54);
        let payload = (3u64 << 60) | (ring_low_va & 0x0000_07ff_ffff_ffe0) | term;
        let bit = 1u64 << (qid & 63);
        let (low, high) = if qid < 64 { (bit, 0u64) } else { (0u64, bit) };

        let _tx = self.sksm_tx.lock();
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

    /// Write one slot. On M5 clean each slot separately, including a pair
    /// straddling the ring end. The first DSB in `publish_work_prod` completes
    /// the cleans before firmware can see the new producer.
    ///
    /// # Safety
    /// `ring` is a live 256-slot SKSM work ring and `prod < 256`.
    #[allow(clippy::too_many_arguments)]
    unsafe fn write_work_slot(
        &self,
        ring: *mut SksmWorkSlot,
        prod: u32,
        queue_va: u64,
        dm: u32,
        qid: u32,
        items_end: u16,
        first: bool,
    ) {
        // SAFETY: as the caller guarantees.
        unsafe {
            let slot = ring.add(prod as usize);
            core::ptr::write_bytes(slot, 0, 1);
            core::ptr::write_volatile(&raw mut (*slot).queue_va, queue_va.to_le());
            core::ptr::write_volatile(&raw mut (*slot).data_master, dm.to_le());
            core::ptr::write_volatile(&raw mut (*slot).items_end, items_end.to_le());
            core::ptr::write_volatile(&raw mut (*slot).qid, qid as u8);
            core::ptr::write_volatile(&raw mut (*slot).first, u8::from(first));
            if self.spec.is_m5_family() {
                shim::clean_range_nodsb(slot.cast(), core::mem::size_of::<SksmWorkSlot>());
            }
        }
    }

    /// Publish producer `next` of work ring `ch`, after the slots written before it, as stock
    /// stores the record, fences, stores the producer and fences (g17/port.rs:383-397). Caller
    /// holds `sksm_tx`.
    fn publish_work_prod(tx: &mut SksmTxState, ch: usize, next: u32) {
        let st = tx.work_states[ch];
        tx.work_prod[ch] = next;
        shim::dsb_sy();
        // SAFETY: `st` is the ring's valid device-lifetime `FwRingState` (`try_reserve`).
        unsafe {
            core::ptr::write_volatile(&raw mut (*st).producer, next.to_le());
        }
        shim::dsb_sy();
    }

    /// Post one `SksmWorkSlot` for queue `qid` into reserved room on its outer work ring.
    pub(crate) fn submit_sksm_work_slot(
        &self,
        room: &mut RingRoom<'_>,
        queue_va: u64,
        qid: u32,
        items_end: u16,
        first: bool,
    ) {
        let mut tx = self.sksm_tx.lock();
        let ch = room.take(&mut tx.work_reserved);
        let prod = tx.work_prod[ch] & 0xff;
        // SAFETY: `try_reserve` checked the ring; `prod < 256`.
        unsafe {
            self.write_work_slot(
                tx.work_rings[ch],
                prod,
                queue_va,
                (ch % 3) as u32,
                qid,
                items_end,
                first,
            );
        }
        Self::publish_work_prod(&mut tx, ch, (prod + 1) & 0xff);
    }

    /// Post a G17P render pair's work slots, FS then TA, into reserved room on their rings.
    #[allow(clippy::too_many_arguments)]
    pub(crate) fn submit_sksm_work_pair_g17p(
        &self,
        fs_room: &mut RingRoom<'_>,
        ta_room: &mut RingRoom<'_>,
        fs_qva: u64,
        fs_qid: u32,
        fs_end: u16,
        ta_qva: u64,
        ta_qid: u32,
        ta_end: u16,
        first: bool,
    ) {
        let mut tx = self.sksm_tx.lock();
        let ch_fs = fs_room.take(&mut tx.work_reserved);
        let ch_ta = ta_room.take(&mut tx.work_reserved);
        let p_fs = tx.work_prod[ch_fs] & 0xff;
        let p_ta = tx.work_prod[ch_ta] & 0xff;
        // SAFETY: `try_reserve` checked both rings; `p_fs, p_ta < 256`.
        unsafe {
            self.write_work_slot(tx.work_rings[ch_fs], p_fs, fs_qva, 1, fs_qid, fs_end, first);
            self.write_work_slot(tx.work_rings[ch_ta], p_ta, ta_qva, 0, ta_qid, ta_end, first);
        }
        Self::publish_work_prod(&mut tx, ch_fs, (p_fs + 1) & 0xff);
        Self::publish_work_prod(&mut tx, ch_ta, (p_ta + 1) & 0xff);
    }

    /// Post an M5 render pair (FS first, then TA) into two reserved slots of the shared compute
    /// outer ring (`dm = 2`), advancing its producer by 2 in a single store.
    #[allow(clippy::too_many_arguments)]
    pub(crate) fn submit_sksm_work_pair_m5(
        &self,
        room: &mut RingRoom<'_>,
        fs_qva: u64,
        fs_qid: u32,
        fs_end: u16,
        ta_qva: u64,
        ta_qid: u32,
        ta_end: u16,
        first: bool,
    ) {
        let mut tx = self.sksm_tx.lock();
        let ch = room.take(&mut tx.work_reserved);
        let _ = room.take(&mut tx.work_reserved);
        let p0 = tx.work_prod[ch] & 0xff;
        let p1 = (p0 + 1) & 0xff;
        // SAFETY: `try_reserve` checked the ring; `p0, p1 < 256`.
        unsafe {
            self.write_work_slot(tx.work_rings[ch], p0, fs_qva, 2, fs_qid, fs_end, first);
            self.write_work_slot(tx.work_rings[ch], p1, ta_qva, 2, ta_qid, ta_end, first);
        }
        Self::publish_work_prod(&mut tx, ch, (p0 + 2) & 0xff);
    }

    /// Attach optional CLPC GPU demand context (shared via `Arc` with `AuroraPlatformData`).
    pub(crate) fn set_clpc_ctx(&self, ctx: Option<Arc<shim::ClpcGuard>>) {
        let prev = {
            let mut slot = self.clpc_ctx.lock();
            core::mem::replace(&mut *slot, ctx)
        };
        if let Some(prev) = prev {
            shim::clpc_set_power_mw(prev.raw(), 0);
            shim::clpc_set_effort(prev.raw(), core::ptr::null_mut());
        }
        self.restore_clpc_effort();
    }

    fn restore_clpc_effort(&self) {
        let ctx = self.clpc_ctx.lock().clone();
        if let Some(cur) = ctx {
            if !self.spec.is_classic() {
                let pol = self.sksm_policy_cpu.load(Ordering::Acquire) as usize as *mut u8;
                if !pol.is_null() {
                    /* SKSM RegionC live effort + override words: +0xe4/+0xe8 on HAL200,
                     * +0xe8/+0xec on HAL300 (M5) and v26b123 (+4 shifted RegionC). */
                    let effort_off: usize =
                        if self.spec.is_m5_family() || self.spec.is_sksm_v26b123() {
                            0xe8
                        } else {
                            0xe4
                        };
                    // SAFETY: SKSM `RegionC` is >= 0xe60 bytes (`0x1ca0` on M5).
                    let effort_ptr = unsafe { pol.add(effort_off) };
                    shim::clpc_set_effort(cur.raw(), effort_ptr);
                }
            }
        }
    }

    /// Hot-path CLPC GPU demand poke (lifts DCS memory & fabric floor).
    #[inline]
    pub(crate) fn poke_clpc(&self) {
        let guard = {
            let slot = self.clpc_ctx.lock();
            slot.as_ref().cloned()
        };
        if let Some(clpc) = guard {
            shim::clpc_poke(clpc.raw());
        }
        self.note_m5_thermal_activity();
    }

    /// Locklessly account `submissions` (1 compute, 2 render) into M5 firmware's
    /// submission-history ring (`priv_cluster + 0x00ea80 + 0x73c..0x850` on 27.0,
    /// `+ 0x74c..0x860` on 27.2+) for DVFS ramp.
    pub(crate) fn note_m5_submission_history(&self, submissions: u8) {
        let base = self.m5_status_cfg_cpu.load(Ordering::Acquire) as usize as *mut u8;
        if base.is_null() || submissions == 0 {
            return;
        }
        let (off_hist, off_gen, off_slots) =
            initdata::m5_submission_history_offs(self.profile.abi_id);
        for _ in 0..8 {
            // SAFETY: `base` points into live `priv_cluster` (`status_config`, `off_slots + 256` within `priv_cluster`).
            unsafe {
                let g0 = u32::from_le(core::ptr::read_volatile(base.add(off_gen).cast::<u32>()));
                if (g0 & 1) != 0 {
                    core::hint::spin_loop();
                    continue;
                }
                let cached = {
                    let s0 = self.m5_hist_seq.load(Ordering::Acquire);
                    if s0 != 0 && (s0 & 1) == 0 {
                        let gen = self.m5_hist_gen.load(Ordering::Relaxed);
                        let period = self.m5_hist_period.load(Ordering::Relaxed);
                        let count = self.m5_hist_count.load(Ordering::Relaxed);
                        core::sync::atomic::fence(Ordering::Acquire);
                        let s1 = self.m5_hist_seq.load(Ordering::Relaxed);
                        (s0 == s1 && gen == g0).then_some((period, count))
                    } else {
                        None
                    }
                };
                let (period, count) = match cached {
                    Some(geom) => geom,
                    None => {
                        let w0 = u64::from(u32::from_le(core::ptr::read_volatile(
                            base.add(off_hist).cast::<u32>(),
                        )));
                        let w1 = u64::from(u32::from_le(core::ptr::read_volatile(
                            base.add(off_hist + 4).cast::<u32>(),
                        )));
                        let w2 = u64::from(u32::from_le(core::ptr::read_volatile(
                            base.add(off_hist + 8).cast::<u32>(),
                        )));
                        let w3 = u64::from(u32::from_le(core::ptr::read_volatile(
                            base.add(off_hist + 12).cast::<u32>(),
                        )));
                        core::sync::atomic::fence(Ordering::Acquire);
                        let g1 = u32::from_le(core::ptr::read_volatile(
                            base.add(off_gen).cast::<u32>(),
                        ));
                        if g0 != g1 {
                            core::hint::spin_loop();
                            continue;
                        }
                        let period = w0 | (w1 << 32);
                        let count = w2 | (w3 << 32);
                        let seq = self.m5_hist_seq.load(Ordering::Relaxed);
                        if (seq & 1) == 0
                            && self
                                .m5_hist_seq
                                .compare_exchange(
                                    seq,
                                    seq.wrapping_add(1),
                                    Ordering::Acquire,
                                    Ordering::Relaxed,
                                )
                                .is_ok()
                        {
                            core::sync::atomic::fence(Ordering::Release);
                            self.m5_hist_gen.store(g0, Ordering::Relaxed);
                            self.m5_hist_period.store(period, Ordering::Relaxed);
                            self.m5_hist_count.store(count, Ordering::Relaxed);
                            let next = seq.wrapping_add(2);
                            self.m5_hist_seq
                                .store(if next == 0 { 2 } else { next }, Ordering::Release);
                        }
                        (period, count)
                    }
                };
                let Some(idx) =
                    m5_history_slot(shim::timer_counter(), shim::timer_freq(), period, count)
                else {
                    return;
                };
                let slot_ptr = base.add(off_slots + idx);
                let nv = core::ptr::read_volatile(slot_ptr).wrapping_add(submissions);
                core::ptr::write_volatile(slot_ptr, nv);
                shim::dsb_sy();
                return;
            }
        }
    }

    /// Register an SKSM queue KSM slot through the SGX firmware mailbox (`asahi/regs.rs:811-854`),
    /// required by single-ASC `v26b123` (`QueueRegistration::Mailbox`) where queues are bound by
    /// mailbox write + `KSM_RUN_SET` rather than direct `RegisterQueue` writes.
    pub(crate) fn sksm_register_ksm_queue_mailbox(
        &self,
        qid: u32,
        kick_gva: u64,
        dm: u64,
        prio: u8,
    ) -> Result {
        const ADDRESS_MASK: u64 = 0x0000_07ff_ffff_ffe0;
        if qid >= MAX_QIDS || prio >= 4 || dm > 2 || (kick_gva & !ADDRESS_MASK) != 0 {
            return Err(EINVAL);
        }
        if self.sgx_base.is_null() || self.sgx_size < (regs::KSM_RUN_CLEAR + 16) as u64 {
            return Err(ENODEV);
        }
        let term = (3 * (4 - u64::from(prio)) + 0x3fe).wrapping_shl(54);
        let descriptor = ((dm + 1) << 60) | kick_gva | term;
        let tag = |reg: u64| reg | regs::KSM_MAILBOX_FLAGS | (u64::from(qid) << 43);
        let bit = 1u64 << (qid & 63);
        let (low, high) = if qid < 64 { (bit, 0) } else { (0, bit) };
        let running = regs::KSM_RUNNING[usize::from(qid >= 64)];

        let _tx = self.sksm_tx.lock();
        // SAFETY: `sgx_base` is non-null and `sgx_size >= KSM_RUN_CLEAR + 16` covers all
        // KSM mailbox/select/running/run-set/run-clear 64-bit registers (`<= 0x21088`).
        let read64 = |off: usize| unsafe {
            u64::from_le(core::ptr::read_volatile(
                self.sgx_base.add(off).cast::<u64>(),
            ))
        };
        // SAFETY: same bounds check as `read64`.
        let write64 = |off: usize, val: u64| unsafe {
            core::ptr::write_volatile(self.sgx_base.add(off).cast::<u64>(), val.to_le());
        };

        if (read64(running) & bit) != 0 {
            write64(regs::KSM_RUN_CLEAR + 8, high);
            write64(regs::KSM_RUN_CLEAR, low);
        }
        write64(regs::KSM_MAILBOX_TAG, tag(regs::KSM_SLOT_DESCRIPTOR));
        write64(regs::KSM_MAILBOX_DATA, descriptor);
        write64(regs::KSM_MAILBOX_TAG, tag(regs::KSM_SLOT_TIMESTAMP));
        let _ = read64(regs::KSM_MAILBOX_DATA);
        write64(regs::KSM_MAILBOX_TAG, tag(regs::KSM_SLOT_DESCRIPTOR));
        let mut readback = read64(regs::KSM_MAILBOX_DATA);
        if readback != descriptor {
            write64(regs::KSM_SELECT, u64::from(qid));
            write64(regs::KSM_SLOT_DESCRIPTOR as usize, descriptor);
            readback = read64(regs::KSM_SLOT_DESCRIPTOR as usize);
        }
        if readback != descriptor {
            if !self.raw_dev.is_null() {
                // SAFETY: `raw_dev` is live for `Firmware` lifetime.
                let dev: &kernel::device::Device =
                    unsafe { kernel::device::Device::from_raw(self.raw_dev) };
                dev_err!(
                    dev,
                    "KSM queue {} slot descriptor {:#x} did not take (reads {:#x})\n",
                    qid,
                    descriptor,
                    readback,
                );
            }
            return Err(EIO);
        }
        if (read64(running) & bit) == 0 {
            write64(regs::KSM_RUN_SET + 8, high);
            write64(regs::KSM_RUN_SET, low);
        }
        write64(regs::KSM_MAILBOX_TAG, tag(regs::KSM_SLOT_TIMESTAMP));
        let _ = read64(regs::KSM_MAILBOX_DATA);
        shim::dsb_sy();
        Ok(())
    }

    /// Ring primary RTKit mailbox doorbell EP 0x21 for SKSM `(dm, prio)`.
    pub(crate) fn ring_sksm_mailbox_doorbell(&self, dm: u32, prio: u8) -> Result {
        let Some(rtk) = self.acquire_rtk_pri() else {
            return Err(ENODEV);
        };
        let msg = (0x83u64 << 48) | u64::from(dm) | ((u64::from(prio)) << 2);
        shim::trace_doorbell(0, dm, prio, 0);
        // SAFETY: `rtk.ptr` is kept live by `RtkGuard` until after this call returns.
        let rc = unsafe {
            bindings::apple_rtkit_send_message(
                rtk.ptr,
                regs::EP_DOORBELL,
                msg,
                core::ptr::null_mut(),
                false,
            )
        };
        shim::trace_doorbell(1, dm, prio, rc);
        to_result(rc)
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
        let tally_off = self.sksm_power_assert_tally_off();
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

    /// Post `IdlePowerOff(allow)` (`allow == false` keeps the G17P cores powered and powers them
    /// up now) on the primary DevCtl ring through the checked poster, counting it in
    /// `RegionC::POWER_ASSERT_TALLY` (`+0x0e51` G17P / `+0x1c99` M5). A full ring is never
    /// overwritten: EAGAIN, as stock `publish_control` (g17/channel.rs:384-395), or with `wait`
    /// waited out as other task-context posts are (`sksm_devctl_post_waiting`). Returns the
    /// producer the record takes the ring to.
    fn sksm_post_idle_power(&self, allow: bool, wait: bool) -> Result<u32> {
        let fill = |r: &mut [u8]| {
            put_u32(r, 0x00, abi::DEVCTL_IDLE_POWER_OFF);
            put_u32(r, 0x04, u32::from(allow));
        };
        if wait {
            return self.sksm_devctl_post_waiting(true, fill);
        }
        self.sksm_devctl_post(true, fill)
            .map_err(|e| if e == EBUSY { EAGAIN } else { e })
    }

    /// Wait for the primary DevCtl ring to have consumed and completed every record up to
    /// producer `next`, and with `powered` for the G17P cores to be on too: up to 20 ms for the
    /// record, then up to 250 ms more for the power, in 1 ms ticks (stock g17/power.rs:490-511
    /// `wait`, `RETIRE_POLLS` and `POWER_POLLS`).
    fn sksm_wait_idle_power(&self, next: u32, powered: bool) -> Result {
        const RETIRE_POLLS: u32 = 20;
        const POWER_POLLS: u32 = 250;
        let ctrl_st = {
            let store = self.init_store.lock();
            store.as_ref().ok_or(ENODEV)?.data.pri_ctrl_state
        };
        if ctrl_st.is_null() {
            return Err(ENODEV);
        }
        let mut retired = false;
        for elapsed in 0..RETIRE_POLLS + POWER_POLLS {
            if self.crashed.load(Ordering::Acquire) != 0 {
                return Err(EIO);
            }
            if !retired {
                shim::flush_inval_range(ctrl_st.cast::<u8>(), core::mem::size_of::<FwRingState>());
                // SAFETY: `ctrl_st` is a valid device-lifetime `FwRingState`.
                let (cons, comp) = unsafe {
                    (
                        u32::from_le(core::ptr::read_volatile(&raw const (*ctrl_st).consumer)),
                        u32::from_le(core::ptr::read_volatile(&raw const (*ctrl_st).completion)),
                    )
                };
                retired = (cons.wrapping_sub(next) & 0xff) < 128
                    && (comp.wrapping_sub(next) & 0xff) < 128;
                if !retired && elapsed + 1 >= RETIRE_POLLS {
                    break;
                }
            }
            if retired && (!powered || self.sksm_render_powered().is_ok()) {
                return Ok(());
            }
            fsleep(Delta::from_millis(1));
        }
        Err(ETIMEDOUT)
    }

    /// Hold (`hold == true`) or give back (`hold == false`) the G17P cores' power around a render
    /// pair's registration, as stock does (g17/power.rs:513-552 `acquire` and `release`). Outside
    /// the kick gate only.
    ///
    /// The hold sends `IdlePowerOff(0)` and waits for it and for the cores, sending it a second
    /// time where the cores were off before the first (a reassertion after a wake), up to three
    /// times; a hold that fails after posting is given back, and one refused by a full ring
    /// posted nothing to give back. Giving back sends `IdlePowerOff(1)` and waits for the record;
    /// where it does not retire, the next render gives the power back again
    /// (`retry_render_power_release`; stock `registration_power_release_pending`,
    /// g17/mod.rs:1356-1364, runtime/render.rs:938-950, which logs it).
    pub(crate) fn sksm_devctl_power_hold(&self, hold: bool) -> Result {
        if !hold {
            let res = self
                .sksm_post_idle_power(true, true)
                .and_then(|next| self.sksm_wait_idle_power(next, false));
            self.render_release_pending
                .store(res.is_err(), Ordering::Release);
            if let (Err(e), false) = (res, self.raw_dev.is_null()) {
                // SAFETY: `raw_dev` is live for `Firmware` lifetime.
                let dev: &kernel::device::Device =
                    unsafe { kernel::device::Device::from_raw(self.raw_dev) };
                dev_warn!(dev, "Could not restore render idle policy: {:?}\n", e);
            }
            return res;
        }
        let mut posted = false;
        let res = (|| {
            for _ in 0..3 {
                let powered = self.sksm_render_powered().is_ok();
                let next = self.sksm_post_idle_power(false, false)?;
                posted = true;
                self.sksm_wait_idle_power(next, true)?;
                if !powered {
                    let next = self.sksm_post_idle_power(false, false)?;
                    self.sksm_wait_idle_power(next, true)?;
                }
                if self.sksm_render_powered().is_ok() {
                    return Ok(());
                }
            }
            Err(EAGAIN)
        })();
        if res.is_err() && posted {
            let _ = self.sksm_devctl_power_hold(false);
        }
        res
    }

    /// Whether a registration's release of the G17P cores' power did not retire, so the next
    /// render gives it back again (`retry_render_power_release`).
    pub(crate) fn render_power_release_pending(&self) -> bool {
        self.render_release_pending.load(Ordering::Acquire)
    }

    /// Give the G17P cores' power back again when a registration's release did not retire, as
    /// stock's render path does while `registration_power_release_pending` is set
    /// (g17/runtime/render.rs:938-950). One atomic load otherwise.
    pub(crate) fn retry_render_power_release(&self) {
        if self.render_release_pending.load(Ordering::Acquire) {
            let _ = self.sksm_devctl_power_hold(false);
        }
    }

    /// Hold G17P core power for a render pair's first registration, from before the kick gate
    /// until its outer work slots are posted (drop). Stock holds idle descent for the whole first
    /// install, which a point-in-time power check did not (g17/runtime/render.rs:1004-1040,
    /// g17/power.rs `acquire`). A failed hold has been given back, or was never posted.
    pub(crate) fn hold_render_power(&self) -> Result<RenderPowerHold<'_>> {
        self.sksm_devctl_power_hold(true)?;
        Ok(RenderPowerHold(self))
    }

    /// Whether the G17P cores are on (`sgx + 0xe01000`), checked under the power hold before a
    /// kick that registers a pair commits: EAGAIN if not.
    pub(crate) fn sksm_render_powered(&self) -> Result {
        if self.sgx_base.is_null() || self.sgx_size <= 0xe01004 {
            return Err(ENODEV);
        }
        // SAFETY: bounds checked above.
        let pwr = unsafe { core::ptr::read_volatile(self.sgx_base.add(0xe01000).cast::<u32>()) };
        if (pwr & 0xf) == 0 {
            return Err(EAGAIN);
        }
        Ok(())
    }

    /// Write-only G17P `PoweredRenderPairs` KSM host-port registration (FS first, then TA), under
    /// the core power hold (`hold_render_power`) the kick checked (`sksm_render_powered`) before
    /// it committed.
    pub(crate) fn sksm_register_render_pair_g17p(
        &self,
        fs_qid: u32,
        fs_kick_gva: u64,
        ta_qid: u32,
        ta_kick_gva: u64,
        prio: u8,
    ) {
        if self.sgx_base.is_null() || self.sgx_size <= 0xe01004 {
            return;
        }
        const CONFIG_TAG: u64 = 0x0000_0400_0002_1008;
        let term = (3u64 * (4 - u64::from(prio)) + 0x3fe).wrapping_shl(54);
        let _tx = self.sksm_tx.lock();
        for (qid, va, dm) in [(fs_qid, fs_kick_gva, 1u64), (ta_qid, ta_kick_gva, 0u64)] {
            let tag = CONFIG_TAG | (u64::from(qid) << 43);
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
    ) {
        if self.sgx_base.is_null() || self.sgx_size <= (regs::SGX_G17_GATING_CTRL + 4) as u64 {
            return;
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
                    let tag = 0x0020_0800_0002_1008u64 | (u64::from(qid) << 44);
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
                let tag = 0x0020_0800_0002_1008u64 | (u64::from(qid) << 44);
                wr64(0x4090, tag + 0x10);
                wr64(0x4098, 1);
            }
            shim::dsb_sy();
        }
    }

    /// Fast host-only M5 render pair advance: writes KSM advance (FS then TA)
    /// under `G17_GATING_HOLD`, confirms SGX power via ordered MMIO readback and
    /// verifies both TA and FS stamps still lag `prev_target`.
    /// Returns true if hardware absorbed the kick directly (skip outer work
    /// ring + mailbox doorbell), or false if the caller must fall back to
    /// outer work ring + doorbell (the KSM advance itself was already written).
    pub(crate) fn sksm_try_advance_m5_render_pair(
        &self,
        fs_qid: u32,
        ta_qid: u32,
        fs_stamp_cpu: *mut u8,
        ta_stamp_cpu: *mut u8,
        prev_target: u32,
    ) -> bool {
        if self.sgx_base.is_null() || self.sgx_size <= 0xe01004 {
            return false;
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
                let tag = 0x0020_0800_0002_1008u64 | (u64::from(qid) << 44);
                wr64(0x4090, tag + 0x10);
                wr64(0x4098, 1);
            }
            shim::dsb_sy();
            let core_pwr = core::ptr::read_volatile(self.sgx_base.add(0xe01000).cast::<u32>());
            shim::dsb_sy();
            if (core_pwr & 0xf) == 0 {
                return false;
            }
            let fs_st = u32::from_le(core::ptr::read_volatile(fs_stamp_cpu.cast::<u32>()));
            let ta_st = u32::from_le(core::ptr::read_volatile(ta_stamp_cpu.cast::<u32>()));
            fs_st.wrapping_sub(prev_target) >= 0x8000_0000
                && ta_st.wrapping_sub(prev_target) >= 0x8000_0000
        }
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

    /// A write-back firmware object without the table sync: for a graph's build, which syncs once
    /// at its end, before firmware can reach any of its objects (`sync_and_tlbi_fw`), as stock
    /// maps a range with one cache maintenance pass and one invalidation
    /// (pgtable.rs:1269-1271).
    pub(crate) fn alloc_fw_obj_nosync(&self, size: usize, gpu_accessible: bool) -> Result<FwObj> {
        let pte = if gpu_accessible {
            PTE_GPU_FW_SHARED_RW
        } else {
            PTE_FW_SHARED_RW
        };
        self.pool.alloc_nosync(size, pte)
    }

    /// A WriteCombined firmware object, without the table sync (`alloc_fw_obj_nosync`).
    pub(crate) fn alloc_fw_obj_wc_nosync(
        &self,
        size: usize,
        gpu_accessible: bool,
    ) -> Result<FwObj> {
        self.pool
            .alloc_raw_wc(size, fw_obj_wc_pte(gpu_accessible), false)
    }

    /// A WriteCombined firmware object that firmware reads through a cached mapping
    /// (`PTE_FW_CACHED_RW`), without the table sync (`alloc_fw_obj_nosync`). Host stores go to
    /// memory; firmware-cached lines are not coherent with dirty firmware writes, so it is only
    /// for records the host alone writes and rewrites only once firmware consumed their last use,
    /// as stock maps its M5 compute configuration records (`CpuMap::WriteCombined` with a
    /// firmware-cached prefix, g17/queue/compute.rs:363-370, g17/object.rs:1336).
    ///
    /// Tagged with [`CachedFamily::Descriptor`] so dropping it while firmware is running retains
    /// its TTB1 mapping and backing pages in `FwPool` until firmware stops, falling back to an
    /// uncached mapping if the bounded cached budget is exhausted.
    pub(crate) fn alloc_fw_obj_wc_fw_cached_nosync(&self, size: usize) -> Result<FwObj> {
        let family = CachedFamily::Descriptor;
        if !self.pool.try_reserve_cached(family, size) {
            self.pool.inner.lock().stats.allocated(family, false);
            return self.alloc_fw_obj_wc_nosync(size, false);
        }
        let obj = self
            .pool
            .alloc_raw_wc_with(size, family, false, |_| FW_OBJ_WC_FW_CACHED_PTE)
            .inspect_err(|_| self.pool.unreserve_cached(family, size))?;
        self.pool.inner.lock().stats.allocated(family, true);
        Ok(obj)
    }

    /// Allocate a 48 KiB `SksmContext` object (page 0 scheduler, page 1 WorkNodes, page 2
    /// WorkHead + counters). On G17P (`!is_m5`), map the WorkNode page (`+0x4000..0x7fff`)
    /// firmware-cached (`PTE_FW_CACHED_RW`) while keeping scheduler and counter pages uncached,
    /// matching stock `g17/context.rs:445-460` (`8fd602ebb8b96`). Falls back to uncached once
    /// the bounded cached-context budget (`FW_CACHED_CTX_MAX`) is full.
    pub(crate) fn alloc_sksm_context_page_nosync(&self) -> Result<FwObj> {
        if self.spec.is_m5_family() || self.spec.is_classic() {
            return self.alloc_fw_obj_wc_nosync(SKSM_CTX_SIZE, false);
        }
        let witnessed = self.sksm_control_witnessed();
        let entry = self.pool.inner.lock().take_ctx(witnessed);
        if let Some(entry) = entry {
            return Ok(self.pool.reuse(entry));
        }
        let family = CachedFamily::Context;
        if !self.pool.try_reserve_cached(family, SKSM_CTX_SIZE) {
            self.pool.inner.lock().stats.allocated(family, false);
            return self.alloc_fw_obj_wc_nosync(SKSM_CTX_SIZE, false);
        }
        let page = self
            .pool
            .alloc_raw_wc_with(SKSM_CTX_SIZE, family, false, |pg| {
                if pg == 1 {
                    PTE_FW_CACHED_RW
                } else {
                    PTE_FW_SHARED_RW
                }
            })
            .inspect_err(|_| self.pool.unreserve_cached(family, SKSM_CTX_SIZE))?;
        self.pool.inner.lock().stats.allocated(family, true);
        Ok(page)
    }

    /// On G17P the host never rewrites the two published QueueRecord pages. Pointer blocks,
    /// the list head and the item rings share the uncached tail.
    pub(crate) fn alloc_render_queues_nosync(&self) -> Result<FwObj> {
        let size = SKSM_RENDER_QUEUE_SIZE;
        if render_queue_pte(self.spec, 0) == PTE_FW_SHARED_RW {
            return self.alloc_fw_obj_wc_nosync(size, false);
        }
        let (witnessed, released) = self.control_progress();
        let entry = self.pool.inner.lock().take_qrec(witnessed, released);
        if let Some(entry) = entry {
            return Ok(self.pool.reuse(entry));
        }
        let family = CachedFamily::Qrec;
        if !self.pool.try_reserve_cached(family, size) {
            self.pool.inner.lock().stats.allocated(family, false);
            return self.alloc_fw_obj_wc_nosync(size, false);
        }
        let obj = self
            .pool
            .alloc_raw_wc_with(size, family, false, |pg| render_queue_pte(self.spec, pg))
            .inspect_err(|_| self.pool.unreserve_cached(family, size))?;
        self.pool.inner.lock().stats.allocated(family, true);
        Ok(obj)
    }

    /// A WriteCombined firmware object mapped in TTB1 (firmware-cached when `fw_cached` is true
    /// and within the bounded descriptor budget, e.g. G17P compute/render descriptors matching
    /// stock `g17/queue/compute.rs:189-215` and `g17/queue/render/memory.rs:164-171`) AND
    /// uncached at `lower_gva` in context-0 TTB0, without the table sync.
    pub(crate) fn alloc_fw_obj_with_lower_wc_fw_cached_nosync(
        &self,
        size: usize,
        lower_gva: u64,
        fw_cached: bool,
    ) -> Result<FwObj> {
        if !fw_cached {
            return self.alloc_fw_obj_with_lower_wc_nosync(size, lower_gva);
        }
        let family = CachedFamily::Descriptor;
        if !self.pool.try_reserve_cached(family, size) {
            self.pool.inner.lock().stats.allocated(family, false);
            return self.alloc_fw_obj_with_lower_wc_nosync(size, lower_gva);
        }
        let mut obj = match self
            .pool
            .alloc_raw_wc_with(size, family, false, |_| PTE_FW_CACHED_RW)
        {
            Ok(o) => o,
            Err(e) => {
                self.pool.unreserve_cached(family, size);
                return Err(e);
            }
        };
        if let Err(e) = self
            .uat
            .map_lower_fw_pages(lower_gva, &obj.pages, PTE_GPU_FW_SHARED_RW)
        {
            /* Not yet published (`sync_and_tlbi_fw` has not run), so firmware never observed
             * this TTB1 mapping: unmap/free immediately and return the reserved budget slot. */
            obj.cached = None;
            drop(obj);
            self.pool.unreserve_cached(family, size);
            return Err(e);
        }
        obj.lower_va = lower_gva;
        self.pool.inner.lock().stats.allocated(family, true);
        Ok(obj)
    }

    /// A WriteCombined firmware object mapped in TTB1 AND at `lower_gva` in context-0 TTB0 (so no
    /// dirty-line writeback lands over what firmware writes there, such as an M5 compute
    /// descriptor's `+0xfac` accounting), without the table sync (`alloc_fw_obj_nosync`).
    pub(crate) fn alloc_fw_obj_with_lower_wc_nosync(
        &self,
        size: usize,
        lower_gva: u64,
    ) -> Result<FwObj> {
        let mut obj = self.pool.alloc_raw_wc(size, PTE_GPU_FW_SHARED_RW, false)?;
        self.uat
            .map_lower_fw_pages(lower_gva, &obj.pages, PTE_GPU_FW_SHARED_RW)?;
        obj.lower_va = lower_gva;
        Ok(obj)
    }

    /// A firmware object mapped in TTB1 AND at `lower_gva` in context-0 TTB0, so the GPU command
    /// processor can fetch register lists directly, without the table sync
    /// (`alloc_fw_obj_nosync`).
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

    /// The render QID lease owns this PB index exclusively until graph drop.
    pub(crate) fn register_tvb(&self, slot: u32, owner: tvb::Owner) {
        if let Some(pair) = tvb::pair(slot) {
            let old = self.sksm_tvb_queue.lock().owners[pair].replace(owner);
            drop(old);
        }
    }

    /// Called under the pair's growth mutex, before PB reset, unmap or QID reuse.
    pub(crate) fn unregister_tvb(&self, slot: u32, token: u64) {
        if let Some(pair) = tvb::pair(slot) {
            let old = {
                let mut q = self.sksm_tvb_queue.lock();
                q.owners[pair].take_if(|o| o.token == token)
            };
            drop(old);
        }
    }

    fn tvb_current(&self, req: TvbGrowReq) -> bool {
        req.current(self.is_healthy(), self.reset_generation())
    }

    /// Called with the original owner's growth lock held. This excludes removal,
    /// including a recycle back to the same VM and ASID while allocation slept.
    fn tvb_bound(&self, req: TvbGrowReq) -> bool {
        self.sksm_tvb_queue.lock().owner(req).is_some()
    }

    /// Service both ASCs on one work item. IRQ takes only the registry spinlock.
    /// Clone references there, then drop it before DRM registration, allocation,
    /// mapping, or taking the growth mutex. Never acquire a queue lock here.
    fn run_sksm_tvb_grow(&self) {
        while self.is_healthy() {
            let (req, owner) = {
                let q = self.sksm_tvb_queue.lock();
                if q.head == q.tail {
                    return;
                }
                let req = q.ring[q.tail];
                (req, q.owner(req).cloned())
            };
            if self.tvb_current(req) {
                self.reply_tvb(req, owner.as_ref());
            }
            if self.sksm_tvb_queue.lock().finish() {
                self.request_event_pass();
            }
        }
    }

    fn reply_tvb(&self, req: TvbGrowReq, owner: Option<&tvb::Owner>) {
        let target = self.wedge_target.lock().clone();
        let ddev = target.as_ref().and_then(|dev| dev.registration_guard());
        let mut prepared = owner.zip(ddev.as_deref()).and_then(|(o, dev)| {
            o.prepare(dev, || self.tvb_current(req) && self.tvb_bound(req))
            .ok()
        });

        // Lock order: growth -> nonblocking gate -> DevCtl TX -> registry (leaf).
        // Reserve the reply before mutating the inventory. Full-ring retries drop
        // all locks and the gate, then recheck the binding and recovery generation.
        // A refused allocation still gets the original request back with grew = 0.
        let mut polls = 0;
        loop {
            let mut growth = owner.map(|o| o.growth.lock());
            let Ok(Some(gate)) = self.kick_gate(true) else {
                // Recovery can wait for publishers, never wait for it under the heap lock.
                // Never wait on `sleep_paused` here: `stage_a_pause_sksm()` disables
                // `sksm_event_work` synchronously while `sleep_paused` is set.
                drop(growth);
                if !matches!(self.enter_kick_gate_no_sleep_wait(), Ok(Some(_)))
                    || !self.tvb_current(req)
                {
                    return;
                }
                continue;
            };
            if !self.tvb_current(req) {
                return;
            }
            let mut posted = false;
            let result = self.sksm_devctl_try_post(true, |r| {
                if !self.tvb_current(req) {
                    return Err(ECANCELED);
                }
                let grew = self.tvb_bound(req)
                    && prepared
                        .as_mut()
                        .zip(growth.as_deref_mut())
                        .is_some_and(|(plan, state)| plan.commit(state));
                req.reply(r, grew);
                posted = true;
                Ok(())
            });
            drop(growth);
            drop(gate);
            match result {
                Ok(_) => return,
                Err(_) if !self.tvb_current(req) => return,
                Err(EBUSY) if !posted && polls < 4000 => {
                    polls += 1;
                    fsleep(Delta::from_micros(50));
                }
                Err(_) => {
                    // Never repeat a published producer, even if the doorbell failed.
                    self.fail_stop("could not post TVB grow reply");
                    return;
                }
            }
        }
    }

    /// Synchronously release a drained SKSM logical scheduler state on Primary DevCtl
    /// (`0x14` on G17P HAL200, `0x13` on M5 HAL300) so firmware unbinds its PBState and
    /// scheduler slot before a recycled graph is rebound to another VM.
    pub(crate) fn sksm_release_scheduler_state(&self, sched_cpu: *mut u8, sched_va: u64) -> bool {
        if !self.is_healthy() || sched_cpu.is_null() || sched_va == 0 {
            return false;
        }
        /* An acknowledgement of a channel error of this queue goes first. */
        self.post_channel_error_acks();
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
        let use_m5_rel = self.spec.is_m5_family() || self.spec.is_sksm_v26b123();
        let opcode = if use_m5_rel {
            abi::DEVCTL_M5_SCHED_RELEASE
        } else {
            abi::DEVCTL_G17P_SCHED_RELEASE
        };

        let Ok((next, release_seq)) = self.sksm_devctl_post_seq(!use_m5_rel, |r| {
            put_u32(r, 0x00, opcode);
            r[0x08..0x0c].copy_from_slice(&id);
            put_u64(r, 0x0c, sched_va);
        }) else {
            return false;
        };

        for _ in 0..4000 {
            if !self.is_healthy() {
                return false;
            }
            if use_m5_rel {
                if self.sksm_devctl_consumed(next) {
                    return true;
                }
            } else if self.sksm_control_witnessed() >= release_seq {
                // Only this opcode flushes the ASC D-cache. A concurrent release may
                // already have completed, so never move the watermark backwards.
                let mut tx = self.sksm_tx.lock();
                tx.control_released = tx.control_released.max(release_seq);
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
        let Ok(next) = self.sksm_devctl_post(false, |r| {
            put_u32(r, 0x00, abi::DEVCTL_FREELIST_RELEASE);
            put_u64(r, 0x04, fl_gen);
            put_u32(r, 0x0c, fl_slot);
        }) else {
            return false;
        };

        for _ in 0..4000 {
            if !self.is_healthy() {
                return false;
            }
            if self.sksm_devctl_consumed(next) {
                return true;
            }
            fsleep(Delta::from_micros(50));
        }
        false
    }

    /// Ask firmware to stop an undrained SKSM context (`ContextKill = 0x29`) on teardown
    /// so abandoned hung queues do not accumulate live scheduler state on RTKit.
    pub(crate) fn sksm_context_kill(&self, sched_va: u64, cookie: u64) -> bool {
        if sched_va == 0 || cookie == 0 {
            return false;
        }
        /* An acknowledgement of a channel error of these queues goes first. */
        self.post_channel_error_acks();
        let Ok(next) = self.sksm_devctl_post_waiting(true, |r| {
            put_u32(r, 0x00, abi::DEVCTL_CONTEXT_KILL);
            put_u64(r, 0x04, sched_va);
            put_u64(r, 0x0c, cookie);
        }) else {
            return false;
        };
        for _ in 0..4000 {
            if !self.is_healthy() {
                return false;
            }
            if self.sksm_devctl_consumed(next) {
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

    /// Classic: the firmware's recovery phase word (`run_classic_recovery`), nonzero while
    /// firmware runs a recovery of its own; 0 before the rings exist.
    fn classic_recovery_phase(&self) -> u32 {
        let priv_cpu = self.priv_cpu_ptr.load(Ordering::Acquire) as usize as *mut u8;
        if priv_cpu.is_null() || !self.spec.is_classic() {
            return 0;
        }
        // SAFETY: `priv_cluster` covers the phase word and stays valid until `shutdown()`.
        unsafe {
            let p = priv_cpu.add(CLASSIC_RECOVERY_PHASE_OFF);
            shim::flush_inval_range(p, 64);
            u32::from_le(core::ptr::read_volatile(p.cast::<u32>()))
        }
    }

    /// Acquire the submission exclusion gate, waiting up to 12 s if firmware recovery is active
    /// or until Stage C system sleep finishes. While held, `run_classic_recovery()` and
    /// `stage_c_drain()` wait for this guard to drop.
    pub(crate) fn enter_kick_gate(&self) -> Result<KickGateGuard<'_>> {
        self.kick_gate_inner(false, true)?.ok_or(EIO)
    }

    /// Non-blocking submission exclusion gate for background housekeeping workers cancelled by
    /// `stage_a_prepare()` (`classic_scrub_work`, `sksm_scrub_work`, `sksm_shrink_work`).
    /// Returns `None` immediately when either recovery or Stage C sleep is active.
    pub(crate) fn try_enter_kick_gate(&self) -> Option<KickGateGuard<'_>> {
        self.kick_gate_inner(true, false).ok().flatten()
    }

    /// Wait for firmware recovery without blocking on `sleep_paused`, for `sksm_event_work`
    /// (`reply_tvb`), which `stage_a_pause_sksm()` disables while `sleep_paused` is set.
    fn enter_kick_gate_no_sleep_wait(&self) -> Result<Option<KickGateGuard<'_>>> {
        self.kick_gate_inner(false, false)
    }

    /// The submission exclusion gate (`enter_kick_gate`) for a command: from a KICK
    /// (`from_kick`) at once, or `None` while a firmware recovery or sleep pause runs, which the
    /// KICK leaves to the backlog worker; elsewhere waiting up to 12 s for recovery and across
    /// Stage C sleep (`kick_gate_step`, `kick_gate_sleep_step`).
    /// Stock's submit never waits for a recovery: it queues the job (`Engine::enqueue`,
    /// g16/engine.rs:1151-1179), and its engine, frozen for the recovery (g16/recovery.rs:578,
    /// 688), publishes it once the recovery has ended (g16/engine.rs:1229-1231).
    pub(crate) fn kick_gate(&self, from_kick: bool) -> Result<Option<KickGateGuard<'_>>> {
        self.kick_gate_inner(from_kick, !from_kick)
    }

    fn kick_gate_inner(
        &self,
        from_kick: bool,
        wait_for_sleep: bool,
    ) -> Result<Option<KickGateGuard<'_>>> {
        let mut waited_ms: u32 = 0;
        loop {
            let sleeping = self.sleep_paused.load(Ordering::Acquire);
            match kick_gate_sleep_step(sleeping, wait_for_sleep) {
                KickGateStep::Keep => return Ok(None),
                KickGateStep::Wait => {
                    if !self.healthy.load(Ordering::Acquire) {
                        return Err(EIO);
                    }
                    if shim::cond_resched_or_fatal() {
                        return Err(EINTR);
                    }
                    /* System sleep can last arbitrarily long; wait without the 12 s limit. */
                    fsleep(Delta::from_millis(5));
                    continue;
                }
                KickGateStep::Enter => {}
            }
            let recovering = self.classic_recovery_active.load(Ordering::Acquire);
            match kick_gate_step(recovering, from_kick) {
                KickGateStep::Keep => return Ok(None),
                KickGateStep::Wait => {
                    if !self.healthy.load(Ordering::Acquire) {
                        return Err(EIO);
                    }
                    if waited_ms >= 12_000 {
                        return Err(ETIMEDOUT);
                    }
                    if shim::cond_resched_or_fatal() {
                        return Err(EINTR);
                    }
                    fsleep(Delta::from_millis(1));
                    waited_ms += 1;
                    continue;
                }
                KickGateStep::Enter => {}
            }
            self.kick_in_flight.fetch_add(1, Ordering::AcqRel);
            if !self.classic_recovery_active.load(Ordering::Acquire)
                && !self.sleep_paused.load(Ordering::Acquire)
            {
                return Ok(Some(KickGateGuard { fw: self }));
            }
            self.kick_in_flight.fetch_sub(1, Ordering::Release);
        }
    }

    /// A18 Pro: admit a render with mesh shading (`exclusive`) or a compute command of `vm_id`
    /// as stock admits them (g17/runtime/traversal.rs:60-116). Asked last, once the command can
    /// run. `ticket` is the command's place: it gives the job the command's fence at its commit,
    /// and the caller keeps it while the command waits, so the command keeps its place in line as
    /// a stock job does until it runs. A compute command gets none while nothing is admitted or
    /// waiting.
    ///
    /// Never waits for the job that keeps the command out: its fence comes back
    /// (`MeshAdmission::Behind`), and the command waits for it on the backlog worker, as stock
    /// admits at publication (g17/queue/admission.rs:1473-1538). A job admitted but not yet
    /// committed has no fence: from a KICK (`from_kick`) the command is kept without one, and the
    /// worker polls the job until it is committed (bounded by `wait_ms`), which its submitter is
    /// about to do.
    pub(crate) fn admit_mesh(
        &self,
        vm_id: u32,
        exclusive: bool,
        ticket: &mut Option<Ticket>,
        wait_ms: u32,
        from_kick: bool,
    ) -> Result<MeshAdmission> {
        if ticket.is_none() {
            if !exclusive && !self.mesh_busy.load(Ordering::Acquire) {
                return Ok(MeshAdmission::Admitted);
            }
            *ticket = Some(Ticket::new(Job::new()?));
        }
        let job = ticket.as_ref().and_then(Ticket::job).ok_or(EINVAL)?.clone();
        loop {
            if !self.is_healthy() {
                return Err(EIO);
            }
            let blocker = {
                let mut st = self.mesh_admission.lock();
                let client = u64::from(vm_id);
                let blocker = if exclusive {
                    st.exclusive(client, &job, Job::ended)
                } else {
                    st.compute(client, &job, Job::ended)
                };
                self.mesh_busy.store(st.busy(), Ordering::Release);
                blocker
            };
            let Some(other) = blocker else {
                return Ok(MeshAdmission::Admitted);
            };
            match mesh_behind(other.fence(), from_kick) {
                Some(behind) => return Ok(behind),
                None => other.wait_committed(wait_ms)?,
            }
        }
    }

    /// Classic 27.2 cross-VM safety: claim the publication of a compute of `vm_id` on the pipe
    /// whose fences have context `pipe` (it shares UMA slot 1 with every other VM's compute),
    /// held until `classic_note_compute()` runs, or report what keeps it out: another VM's
    /// active compute or render, another VM's claim still publishing, or the VM's compute on as
    /// many other pipes as the chip lets one VM use (`vm_pipe_blocker`). The caller then defers
    /// the command (`queue.rs` `Deferred`), as stock's G16 engine keeps such a command in its
    /// pending list and never waits in the ioctl (g16/engine.rs:1-13, g16/job.rs:3-15).
    ///
    /// A compute that runs ray-tracing work (`rt`) also waits for its VM's other computes, and
    /// one that does not for its VM's ray-tracing ones (`rt_compute_blocker`); while any runs,
    /// the VM's compute stays on one pipe, as stock's runs on its pipe 0 alone then
    /// (`has_compute_pipe_for_vm`, `choose_compute_pipe`, g16/engine.rs:2390-2465).
    pub(crate) fn classic_begin_compute(
        &self,
        vm_id: u32,
        pipe: u64,
        turn: ClassicTurn,
        rt: bool,
        ewma_us: u32,
    ) -> Result<ClassicClaim<'_>> {
        if !self.is_healthy() {
            return Err(EIO);
        }
        let now = shim::timer_ns();
        let now_mono = crate::fence::now_ns();
        let sep_long = !self.spec.has_flag(CHIP_F_RENDER_BESIDE_LONG_COMPUTE);
        let is_long = sep_long && classic_sends_long_compute(ewma_us);
        let mut tr = self.classic_engine_track.lock();
        tr.prune_waiters(now);
        tr.prune_comp_timing(sep_long, now_mono);
        /* A render priming its pair's parameter buffer runs alone (`initbm_blocker`), into an
         * engine nothing refills while it waits (`drain_holder`). */
        if let Some(f) = tr.initbm_blocker() {
            tr.note_waiter(turn, vm_id, Some(f.clone()), now);
            return Ok(ClassicClaim::Blocked(Some(f)));
        }
        if tr.drain_holder(turn.queue, now) {
            tr.note_waiter(turn, vm_id, None, now);
            return Ok(ClassicClaim::Blocked(None));
        }
        let mut to_wait: Option<Fence> = None;
        other_vms_fences(&mut tr.active_comps, vm_id, &mut to_wait);
        other_vms_fences(&mut tr.active_renders, vm_id, &mut to_wait);
        if is_long {
            same_vm_fences(&mut tr.active_renders, vm_id, &mut to_wait);
        }
        if let Some(f) = to_wait {
            tr.note_waiter(turn, vm_id, Some(f.clone()), now);
            return Ok(ClassicClaim::Blocked(Some(f)));
        }
        if tr.pub_comps.iter().any(|&id| id != vm_id)
            || tr.pub_renders.iter().any(|&id| id != vm_id)
            || (is_long && tr.pub_renders.contains(&vm_id))
        {
            tr.note_waiter(turn, vm_id, None, now);
            return Ok(ClassicClaim::Blocked(None));
        }
        if is_long
            && now_mono < tr.long_compute_gap_ns
            && tr.waiting.iter().any(|w| w.queue != turn.queue)
        {
            /* Keep a gap-ineligible long compute out of priority arbitration so a lower-priority
             * waiting queue is not outranked into a 50 ms idle livelock. */
            tr.forget_waiter(turn.queue);
            return Ok(ClassicClaim::Blocked(None));
        }
        tr.active_rt
            .retain(|(_, f)| !shim::fence_is_signaled(f.raw()));
        if let Some(f) = rt_compute_blocker(&tr.active_comps, &tr.active_rt, vm_id, rt) {
            return Ok(ClassicClaim::Blocked(Some(f)));
        }
        if !rt && tr.pub_rt.contains(&vm_id) {
            return Ok(ClassicClaim::Blocked(None));
        }
        let limit = if rt {
            1
        } else {
            usize::from(self.spec.vm_compute_pipes)
        };
        if let Some(f) = vm_pipe_blocker(&tr.active_comps, &tr.pub_comps, vm_id, pipe, limit) {
            return Ok(ClassicClaim::Blocked(f));
        }
        /* The slot is free: a higher class of another VM waiting for it goes first. */
        if tr.outranked(vm_id, turn.prio) {
            tr.note_waiter(turn, vm_id, None, now);
            return Ok(ClassicClaim::Blocked(None));
        }
        tr.forget_waiter(turn.queue);
        /* Room for this claim's `classic_note_compute`, which runs in the kick gate and must
         * not allocate: one entry per claim still publishing. */
        let pending = tr.pub_comps.len() + 1;
        tr.active_comps.reserve(pending, GFP_NOWAIT)?;
        tr.comp_timing.reserve(pending, GFP_NOWAIT)?;
        if rt {
            let pending = tr.pub_rt.len() + 1;
            tr.active_rt.reserve(pending, GFP_NOWAIT)?;
            tr.pub_rt.reserve(1, GFP_NOWAIT)?;
        }
        if is_long {
            tr.pub_long_comps.reserve(1, GFP_NOWAIT)?;
        }
        tr.pub_comps.push(vm_id, GFP_NOWAIT)?;
        if rt {
            let _ = tr.pub_rt.push_within_capacity(vm_id);
        }
        if is_long {
            let _ = tr.pub_long_comps.push_within_capacity(vm_id);
        }
        Ok(ClassicClaim::Held(ClassicSubmitGuard {
            fw: self,
            vm_id,
            is_compute: true,
            mesh: false,
            rt,
            long_compute: is_long,
        }))
    }

    /// Classic 27.2 cross-VM safety: claim the publication of a render of `vm_id`, held until
    /// `classic_note_render()` runs, or report what keeps it out (another VM's active or
    /// publishing compute), as `classic_begin_compute` does. Renders of different VMs on
    /// distinct pairs still overlap in parallel unless either has mesh shading (`mesh`), as
    /// stock g16/engine.rs:203-213 and 1597-1604 keep them apart.
    /// Classic: `queue` has no command waiting for the shared slot any more (its backlog is
    /// empty, or it goes).
    pub(crate) fn classic_forget_waiter(&self, queue: u32) {
        self.classic_engine_track.lock().forget_waiter(queue);
    }

    /// `initbm`: the render initializes its pair's parameter buffer (`Vm::classic_render_initbm`).
    /// Such a render publishes only into an idle engine, and nothing publishes behind it until it
    /// retires, as stock's G16 engine drains every flight before a priming render and queues
    /// nothing behind one (`needs_engine_drain`, `can_queue_behind`, g16/engine.rs:1580-1620,
    /// 1742-1752).
    pub(crate) fn classic_begin_render(
        &self,
        vm_id: u32,
        mesh: bool,
        initbm: bool,
        turn: ClassicTurn,
    ) -> Result<ClassicClaim<'_>> {
        if !self.is_healthy() {
            return Err(EIO);
        }
        let now = shim::timer_ns();
        let now_mono = crate::fence::now_ns();
        let sep_long = !self.spec.has_flag(CHIP_F_RENDER_BESIDE_LONG_COMPUTE);
        let mut tr = self.classic_engine_track.lock();
        tr.prune_waiters(now);
        tr.prune_comp_timing(sep_long, now_mono);
        if let Some(f) = tr.initbm_blocker() {
            tr.note_waiter(turn, vm_id, Some(f.clone()), now);
            return Ok(ClassicClaim::Blocked(Some(f)));
        }
        if tr.drain_holder(turn.queue, now) {
            tr.note_waiter(turn, vm_id, None, now);
            return Ok(ClassicClaim::Blocked(None));
        }
        let mut to_wait: Option<Fence> = None;
        if initbm && tr.engine_busy(&mut to_wait) {
            /* Behind the last work in flight, or tried again while a claim still publishes;
             * nothing else publishes meanwhile. */
            tr.hold_drain(turn, vm_id, to_wait.clone(), now);
            tr.note_waiter(turn, vm_id, to_wait.clone(), now);
            return Ok(ClassicClaim::Blocked(to_wait));
        }
        let mut peer = tr.render_blockers(vm_id, mesh, &mut to_wait);
        if sep_long {
            for c in tr.comp_timing.iter() {
                if c.vm_id == vm_id {
                    let started_ns = c.published_ns.max(c.slot.retired_at_ns());
                    if classic_compute_is_long(c.slot.compute_ewma_us(), started_ns, now_mono) {
                        to_wait = Some(c.fence.clone());
                    }
                }
            }
            if tr.pub_long_comps.contains(&vm_id) {
                peer = true;
            }
        }
        if let Some(f) = to_wait {
            tr.note_waiter(turn, vm_id, Some(f.clone()), now);
            return Ok(ClassicClaim::Blocked(Some(f)));
        }
        if peer || tr.outranked(vm_id, turn.prio) {
            /* Another VM publishing, or a higher class of another VM waiting: it goes first. */
            tr.note_waiter(turn, vm_id, None, now);
            return Ok(ClassicClaim::Blocked(None));
        }
        tr.forget_waiter(turn.queue);
        /* Room for this claim's `classic_note_render`, as in `classic_begin_compute`. */
        tr.claim_render(vm_id, mesh)?;
        tr.release_drain(turn.queue);
        Ok(ClassicClaim::Held(ClassicSubmitGuard {
            fw: self,
            vm_id,
            is_compute: false,
            mesh,
            rt: false,
            long_compute: false,
        }))
    }

    /// Record a published Classic compute of `vm_id` (running ray-tracing work if `rt`), in the
    /// kick gate: the entries were reserved by its claim (`classic_begin_compute`), so this never
    /// allocates or fails.
    pub(crate) fn classic_note_compute(
        &self,
        vm_id: u32,
        fence: Fence,
        rt: bool,
        slot: &Arc<StampSlot>,
    ) {
        let now_mono = crate::fence::now_ns();
        let sep_long = !self.spec.has_flag(CHIP_F_RENDER_BESIDE_LONG_COMPUTE);
        let mut tr = self.classic_engine_track.lock();
        let mut i = 0usize;
        while i < tr.active_comps.len() {
            if shim::fence_is_signaled(tr.active_comps[i].1.raw()) {
                let _ = tr.active_comps.swap_remove(i);
            } else {
                i += 1;
            }
        }
        tr.prune_comp_timing(sep_long, now_mono);
        if rt {
            tr.active_rt
                .retain(|(_, f)| !shim::fence_is_signaled(f.raw()));
            let _ = tr.active_rt.push_within_capacity((vm_id, fence.clone()));
        }
        let _ = tr.comp_timing.push_within_capacity(ClassicCompTiming {
            vm_id,
            fence: fence.clone(),
            slot: slot.clone(),
            published_ns: now_mono,
        });
        let _ = tr.active_comps.push_within_capacity((vm_id, fence));
    }

    /// Keep the base manager through the retirement of its replacement. SCS
    /// units have separate leases since a VM can alternate between the two.
    pub(crate) fn classic_base_bind(
        &self,
        page: &Arc<crate::vm::ClassicScsFw>,
        fence: &Fence,
    ) -> Option<Arc<crate::vm::ClassicScsFw>> {
        self.classic_base_bound.lock().bind(page, fence)
    }

    /// Classic: SCS unit `k`'s manager page `page` is what firmware's UMA manager table names for
    /// the unit's slot from the command with `fence` on, in the kick gate (`ScsBinding::bind`).
    pub(crate) fn classic_scs_bind(
        &self,
        k: usize,
        page: &Arc<crate::vm::ClassicScsFw>,
        fence: &Fence,
    ) -> Option<Arc<crate::vm::ClassicScsFw>> {
        self.classic_scs_bound.lock().get_mut(k)?.bind(page, fence)
    }

    /// Record a published Classic render of `vm_id`, in the kick gate; reserved by its claim
    /// (`classic_begin_render`) like `classic_note_compute`. `initbm`: it initialized its pair's
    /// parameter buffer, so nothing publishes behind it until it retires.
    pub(crate) fn classic_note_render(&self, vm_id: u32, fence: Fence, mesh: bool, initbm: bool) {
        self.classic_engine_track
            .lock()
            .note_render(vm_id, &fence, mesh, initbm);
    }

    /// Register a retained SKSM queue of `qid`: its QueueRecord's GPU VA (named by a
    /// `ChannelErrorAck`) and its 0x80-byte `PointerBlock` CPU address, so `phase 1 -> 2` recovery
    /// can publish `recovery_target (+0x50) = producer (+0x40)`.
    pub(crate) fn register_sksm_queue(&self, qid: u32, queue_va: u64, pblock_cpu: usize) {
        if qid < MAX_QIDS {
            self.sksm_queue_va[qid as usize].store(queue_va, Ordering::Release);
            self.sksm_pblock_cpu[qid as usize].store(pblock_cpu as u64, Ordering::Release);
        }
    }

    /// Forget a SKSM queue of `qid` once its retained set is freed.
    pub(crate) fn unregister_sksm_queue(&self, qid: u32) {
        if qid < MAX_QIDS {
            self.sksm_pblock_cpu[qid as usize].store(0, Ordering::Release);
            self.sksm_queue_va[qid as usize].store(0, Ordering::Release);
        }
    }

    /// G17P HAL200: log the firmware's recovery table (`PrimaryStatusB::recovery_info`,
    /// `priv_cluster + 0x340 + 0x40b8`, 256 records of `{flags, stamp}`), read while firmware sits
    /// in phase 3, as stock logs it at every recovery (`read_entries`, g17/recovery.rs:486-520;
    /// `entry`, g17/initdata.rs:2122-2142): the walk ends at the first record without VALID (bit
    /// 0); bits 1 and 2 are GUILTY and CANCELLED, bits 4-10 the queue.
    fn log_g17p_recovery_table(&self, priv_cpu: *mut u8, gen: u64) {
        let table_off: usize = if self.spec.is_sksm_v26b123() {
            v26::STATUS_B_OFF + 0x40b8
        } else {
            0x340 + 0x40b8
        };
        const RECORDS: usize = 256;
        const SHOWN: usize = 16;
        if priv_cpu.is_null() || self.raw_dev.is_null() {
            return;
        }
        // SAFETY: `priv_cluster` covers the status block, the table included, while firmware runs.
        let table = unsafe { priv_cpu.add(table_off) };
        shim::flush_inval_range(table, RECORDS * 8);
        // SAFETY: `raw_dev` is live for `Firmware` lifetime.
        let dev: &kernel::device::Device =
            unsafe { kernel::device::Device::from_raw(self.raw_dev) };
        let mut listed = 0usize;
        for i in 0..RECORDS {
            // SAFETY: record `i < RECORDS` lies within the table.
            let (flags, stamp) = unsafe {
                let rec = table.add(i * 8).cast::<u32>();
                (
                    u32::from_le(core::ptr::read_volatile(rec)),
                    u32::from_le(core::ptr::read_volatile(rec.add(1))),
                )
            };
            if flags & 1 == 0 {
                break;
            }
            if listed < SHOWN {
                dev_warn!(
                    dev,
                    "G17P recovery gen {} table record {}: queue {} stamp {:#x} flags {:#x}\n",
                    gen,
                    i,
                    (flags >> 4) & 0x7f,
                    stamp,
                    flags,
                );
            }
            listed += 1;
        }
        dev_warn!(dev, "G17P recovery gen {} table: {} records\n", gen, listed);
    }

    /// G17P: what queue `qid` (of ASID `asid`) did with `n` commands of its `engine` (compute or
    /// render) a restart dropped unexecuted (`Queue::settle_engine`), `what` saying it, with the
    /// set's `members` when it failed (`queue::RestartList`); `words`, the first compute
    /// command's record.
    #[allow(clippy::too_many_arguments)]
    pub(crate) fn note_restart_replay(
        &self,
        qid: u32,
        asid: u32,
        n: usize,
        engine: &str,
        what: &str,
        members: &str,
        words: Option<[u64; 2]>,
    ) {
        if self.raw_dev.is_null() {
            return;
        }
        // SAFETY: `raw_dev` is live for `Firmware` lifetime.
        let dev: &kernel::device::Device =
            unsafe { kernel::device::Device::from_raw(self.raw_dev) };
        let sep = if members.is_empty() { "" } else { ":" };
        match words {
            Some([start, end]) => dev_warn!(
                dev,
                "G17P queue {} (asid {}): {} {} commands a GPU restart dropped unexecuted {} (first compute record [{}, {}]){}{}\n",
                qid,
                asid,
                n,
                engine,
                what,
                start,
                end,
                sep,
                members,
            ),
            None => dev_warn!(
                dev,
                "G17P queue {} (asid {}): {} {} commands a GPU restart dropped unexecuted {}{}{}\n",
                qid,
                asid,
                n,
                engine,
                what,
                sep,
                members,
            ),
        }
    }

    /// G17P: queue `qid` (of ASID `asid`) was closed for its open client after `reset` host
    /// recoveries (`Queue::close_for_open_client`), as stock logs it
    /// (g17/runtime/compute_exit.rs:547-548); `quarantined` when a graph of it went into the
    /// quarantine, its context killed.
    pub(crate) fn note_closed_for_open_client(
        &self,
        qid: u32,
        asid: u32,
        reset: u64,
        quarantined: bool,
    ) {
        if self.raw_dev.is_null() {
            return;
        }
        // SAFETY: `raw_dev` is live for `Firmware` lifetime.
        let dev: &kernel::device::Device =
            unsafe { kernel::device::Device::from_raw(self.raw_dev) };
        dev_warn!(
            dev,
            "G17P queue {} (asid {}) closed for its open client at reset {}: its VM failed as its own; {}\n",
            qid,
            asid,
            reset,
            if quarantined {
                "a graph of it is quarantined"
            } else {
                "its graphs went back"
            },
        );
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

    pub(crate) fn log_m5_render_pool_grown(&self, fs_qid: u32, asid: u32, blocks: usize, va: u64) {
        if !self.raw_dev.is_null() {
            // SAFETY: `raw_dev` is live for `Firmware` lifetime.
            let dev: &kernel::device::Device =
                unsafe { kernel::device::Device::from_raw(self.raw_dev) };
            dev_info!(
                dev,
                "M5 render pool fs_qid={} asid={} grown to {} blocks at {:#x}\n",
                fs_qid,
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
        if self.spec.is_sksm_v26b123() {
            /* V26B123 has a producer at +0x50 and no separate recovery target. */
            return 0;
        }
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
        /* Consume what the event that started this recovery reported, whatever this recovery
         * turns out to be: a later recovery that no RESTART names must not blame whoever holds
         * that QID by then, even when this one never reaches phase 1. */
        let finfo = self.classic_last_fault_info.swap(0, Ordering::AcqRel);
        let faddr = self.classic_last_fault_addr.swap(0, Ordering::AcqRel);
        let blamed_qid = self.classic_last_blamed_qid.swap(-1, Ordering::AcqRel);
        let blamed_gen = self.classic_last_blamed_gen.swap(0, Ordering::AcqRel);
        let fault_gen = self.classic_last_fault_gen.swap(0, Ordering::AcqRel);
        let priv_cpu = self.priv_cpu_ptr.load(Ordering::Acquire) as usize as *mut u8;
        if !priv_cpu.is_null() && self.healthy.load(Ordering::Acquire) {
            let is_classic = self.spec.is_classic();
            let is_m5 = self.spec.is_m5_family();
            let (gen_off, phase_off, kind): (usize, usize, &str) = if is_classic {
                (0x18000 + 0x5180, CLASSIC_RECOVERY_PHASE_OFF, "Classic 27.2")
            } else if is_m5 {
                (0x340 + 0x4ad0, 0x340 + 0x4ae0, "M5 HAL300")
            } else if self.spec.is_sksm_v26b123() {
                (
                    v26::STATUS_B_OFF + 0x48f0,
                    v26::STATUS_B_OFF + 0x4900,
                    "SKSM 26B123",
                )
            } else {
                (0x340 + 0x48f0, G17P_RECOVERY_PHASE_OFF, "G17P HAL200")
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
            };

            /* Step 1: wait for firmware to park at phase 1, within stock's budget (Classic 1 s,
             * g16/recovery/logic.rs RECOVERY_BUDGET_NS; SKSM 10 s, g17/recovery.rs). A notification
             * with no work in flight that never reaches phase 1 is let go after 50 ms (stock
             * phantom_phase0); with work in flight it is waited for. */
            let budget_ms: u32 = if is_classic { 1000 } else { 10_000 };
            let mut phase = read_phase();
            let mut waited_ms = 0u32;
            while phase == 0 && waited_ms < budget_ms && self.healthy.load(Ordering::Acquire) {
                fsleep(Delta::from_millis(1));
                waited_ms += 1;
                phase = read_phase();
                if phase == 0 && waited_ms >= 50 && !self.any_work_in_flight() {
                    break;
                }
            }
            if phase == 0 && waited_ms >= budget_ms {
                /* Work in flight and firmware never parked within the budget: stop the device,
                 * as stock does (g16/recovery.rs:579-613), rather than leave it as it was. */
                self.fail_stop("GPU recovery did not reach phase 1 within its budget");
            }

            if phase == 1 && self.healthy.load(Ordering::Acquire) {
                'phase1: {
                    shim::flush_inval_range(gen_ptr.cast::<u8>(), 64);
                // SAFETY: `gen_ptr` is within live `priv_cluster`.
                let fw_gen = u64::from_le(unsafe { core::ptr::read_volatile(gen_ptr) });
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
                    dev_warn!(
                        dev,
                        "recovery gen={} blamed_qid={} asid={} unit={:#x} {} L{} rsn={} va={:#x}\n",
                        fw_gen,
                        blamed_qid,
                        fault_asid,
                        fault_unit,
                        fault_rw,
                        fault_level,
                        fault_reason,
                        fault_va,
                    );
                    if is_m5 {
                        /* The firmware's recovery record beside the slot mask in PrimaryStatusB,
                         * filled before it parks in phase 1 (stock `g17/fw/m5/initdata.rs`
                         * `M5_RECOVERY_SLOTS_WALKED` .. `M5_RECOVERY_SLOT_MASK`): busy slots
                         * walked, the named slot's word, the reason (`g17/recovery/attribution.rs`
                         * `cause`), its detail (for a page fault, the latched MMU fault status)
                         * and the slot mask. */
                        // SAFETY: `priv_cluster` covers `0x340 + 0x4aa0 + 0x20` and stays valid
                        // until `shutdown()`.
                        let rec = unsafe { priv_cpu.add(0x340 + 0x4aa0) };
                        shim::flush_inval_range(rec, 0x20);
                        // SAFETY: `rec + off` is 4-byte aligned inside the record read above.
                        let rd32 = |off: usize| unsafe {
                            u32::from_le(core::ptr::read_volatile(rec.add(off).cast::<u32>()))
                        };
                        // SAFETY: `rec + off` is 8-byte aligned inside the record read above.
                        let rd64 = |off: usize| unsafe {
                            u64::from_le(core::ptr::read_volatile(rec.add(off).cast::<u64>()))
                        };
                        dev_warn!(
                            dev,
                            "M5 recovery record gen={} reason={} slots_walked={} slot_word={:#x} detail={:#x} slot_mask={:#x}\n",
                            fw_gen,
                            rd32(0x0c),
                            rd32(0x00),
                            rd32(0x08),
                            rd64(0x10),
                            rd64(0x18),
                        );
                    }
                }

                /* G17P: judge the restart from what the halted firmware left, before anything
                 * moves (stock `recovery::service`, g17/recovery.rs:311-366). */
                let verdict = (!is_classic && !is_m5).then(|| {
                    self.g17p_restart_verdict(fw_gen, blamed_qid, blamed_gen, fault_asid, fault_gen)
                });
                /* M5: by the progress rule over the blamed render pair and the running ones, as
                 * on G17P (`m5_restart_verdict`). */
                let m5_guilty = if is_m5 {
                    self.m5_restart_verdict(fw_gen, blamed_qid, blamed_gen, fault_asid)
                } else {
                    0
                };

                /* Wait for any in-progress host kick publishers to drain out of rings/PointerBlocks
                 * before publishing recovery targets and acknowledging phase = 2, as stock's
                 * recovery waits for a publishing submitter on the device mutex. A kick neither
                 * allocates nor waits for the GPU inside the gate (it prepares outside it); only
                 * its doorbells can block, each for at most the mailbox's 500 ms TX timeout
                 * (APPLE_MBOX_TX_TIMEOUT) on a full FIFO. So the wait is not a fixed 500 ms
                 * budget, which turned a recoverable fault into device loss whenever a doorbell
                 * waited; only a kick still inside after `KICK_GATE_DRAIN_MS`, many mailbox
                 * timeouts, is stuck, and would publish after the snapshot below, which G17P
                 * replays and M5 stalls on: the device stops then. */
                let mut drained = false;
                for _ in 0..KICK_GATE_DRAIN_MS {
                    if self.kick_in_flight.load(Ordering::Acquire) == 0 {
                        drained = true;
                        break;
                    }
                    fsleep(Delta::from_millis(1));
                }
                if !drained {
                    self.fail_stop("kick publishers did not leave the kick gate for a recovery");
                }
                if !drained || !self.healthy.load(Ordering::Acquire) {
                    break 'phase1;
                }

                /* G17P: every command still pending was in flight or queued at the restart. Each
                 * is marked now, before firmware resumes, so that none reports success unless it
                 * runs afterwards, whatever its stamp reads later (stock g17/recovery.rs:391-397):
                 * a guilty VM's fails with EIO; an interrupted render with ECANCELED; a render
                 * that had not started runs as usual (`StampSlot::mark_g17p_restart`). */
                let mut restart_counts = (0usize, 0usize);
                if let Some(v) = verdict.as_ref() {
                    for ent in self.slots.lock().iter().flatten() {
                        /* By ASID, only slots registered before the evidence: the ASID may
                         * be bound to another VM since. */
                        let guilty =
                            v.guilty & (1u64 << (ent.asid & 63)) != 0 && ent.reg_gen < v.before;
                        if guilty {
                            ent.slot.note_fault_hardirq(
                                kernel::uapi::drm_aurora_vm_status_code_DRM_AURORA_VM_STATUS_FAULT,
                            );
                        }
                        let (failed, kept) = ent.slot.mark_g17p_restart(guilty);
                        restart_counts.0 += failed;
                        restart_counts.1 += kept;
                    }
                }

                /* On SKSM (G17P HAL200 & M5 HAL300), publish PointerBlock[+0x50] = producer
                 * on all retained queues BEFORE acknowledging phase = 2, as stock does
                 * (g17/queue/render/memory.rs:305-315): G17P firmware then retires the work it
                 * had started without running it again and runs the rest as usual
                 * (g17/replay.rs:41-46); M5 firmware does not stall in phase 2. */
                if !is_classic {
                    self.publish_sksm_recovery_targets();
                }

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
                if recovered {
                    /* G17P: the firmware's recovery table, read in phase 3 as stock reads and
                     * logs it (`read_entries`, g17/recovery.rs:386-397, 486-520): the commands in
                     * flight when firmware stopped, by queue and completion stamp. */
                    if !is_classic && !is_m5 {
                        self.log_g17p_recovery_table(priv_cpu, fw_gen);
                    }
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
                } else {
                    if !self.raw_dev.is_null() {
                        // SAFETY: `raw_dev` is live for `Firmware` lifetime.
                        let dev: &kernel::device::Device =
                            unsafe { kernel::device::Device::from_raw(self.raw_dev) };
                        dev_err!(
                            dev,
                            "{} GPU recovery timed out waiting for phase 3 (phase={})\n",
                            kind,
                            cur,
                        );
                    }
                    /* Firmware failed to finish recovery. */
                    self.fail_stop("GPU recovery did not reach phase 3");
                }

                /* A restarted M5 firmware starts with the cores' gating as the host left it:
                 * drop the hold, as stock does after every recovery (g17/runtime/events.rs:513,
                 * g17/port.rs:435 `reset_m5_history`); the next submission takes it again. */
                if !is_classic {
                    let _tx = self.sksm_tx.lock();
                    self.release_m5_gating_hold();
                }

                /* Step 4: Now that firmware has resumed (and `reset_gen` is updated),
                 * fault ONLY the guilty client(s) matching `blamed_qid` or `fault_asid`
                 * and cancel innocent bystander fences without faulting their VMs. */
                if recovered {
                    /* Only a client firmware names (by queue or ASID) is faulted and sees the fault
                     * address. Without a name nobody is blamed: in-flight work is cancelled and
                     * every VM stays usable, since faulting a bystander would leave it unusable
                     * for good and hand it another client's fault address. Work a stamp cell
                     * shows finished retires as done first. Guilt is decided under the same lock
                     * hold that acts on the slot, so a QID registered again in between is never
                     * blamed for its previous owner, nor an ASID bound to another VM since. */
                    for qid in 0..MAX_QIDS as usize {
                        let slots = self.slots.lock();
                        let Some(ent) = slots[qid].as_ref() else {
                            continue;
                        };
                        /* The restart discarded what firmware ran: a ray traversal the watchdog
                         * failed runs no more, and its queue may be killed when it closes. */
                        ent.slot.end_held_traversal();
                        /* G17P: the commands were marked before firmware resumed. A guilty VM's
                         * all fail now with EIO and a lost device; every other VM's interrupted
                         * ones end with ECANCELED, kept out of its status, in order behind what
                         * retires first, and the rest run (stock `note_interrupted`, `poisons`
                         * and `report`, g17/completion.rs:904-945; g17/recovery.rs:391-397,
                         * 415-425; g17/replay.rs:41-46). */
                        if let Some(v) = verdict.as_ref() {
                            if v.guilty & (1u64 << (ent.asid & 63)) != 0 && ent.reg_gen < v.before {
                                ent.slot.abort_all(EIO);
                                /* Its queue is closed for its open client once this recovery
                                 * ends (`Queue::close_for_open_client`). */
                                ent.slot.kick_worker();
                            } else {
                                // SAFETY: as in `retire_qid_hardirq`.
                                let hw_stamp = unsafe { Self::read_user_stamp(ent) };
                                ent.slot.retire_hardirq(hw_stamp, shim::timer_counter());
                            }
                            continue;
                        }
                        /* M5: every queue of a guilty VM registered before the restart fails, as
                         * stock fails the VM of a blamed render (`settle_render_vm` and
                         * `fail_compute_vm`, g17/runtime/render.rs:1413-1434, g17/runtime.rs:
                         * 3449-3470); a blamed compute queue fails nothing. */
                        let blamed = if is_m5 {
                            m5_guilty & (1u64 << (ent.asid & 63)) != 0 && ent.reg_gen < fault_gen
                        } else {
                            blamed_qid >= 0
                                && ent.reg_gen == blamed_gen
                                && (qid as u32 == blamed_qid as u32
                                    || ent.aux_qid == blamed_qid as u32)
                        };
                        let guilty = blamed
                            || (fault_asid != 0
                                && ent.asid == fault_asid
                                && ent.reg_gen < fault_gen);
                        // SAFETY: as in `retire_qid_hardirq`.
                        let hw_stamp = unsafe { Self::read_user_stamp(ent) };
                        ent.slot.retire_hardirq(hw_stamp, shim::timer_counter());
                        if guilty {
                            ent.slot.note_fault_hardirq(
                                kernel::uapi::drm_aurora_vm_status_code_DRM_AURORA_VM_STATUS_FAULT,
                            );
                            ent.slot.abort_all(EIO);
                        } else {
                            ent.slot.abort_all(ECANCELED);
                        }
                    }
                    if verdict.is_some() && restart_counts != (0, 0) && !self.raw_dev.is_null() {
                        // SAFETY: `raw_dev` is live for `Firmware` lifetime.
                        let dev: &kernel::device::Device =
                            unsafe { kernel::device::Device::from_raw(self.raw_dev) };
                        dev_warn!(
                            dev,
                            "G17P GPU recovery gen {}: {} commands were interrupted and fail; {} renders that had not started run after the restart\n",
                            fw_gen,
                            restart_counts.0,
                            restart_counts.1,
                        );
                    }
                    if !is_classic {
                        self.reclaim_quarantined_sksm();
                    }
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

    /// M5: whose fault firmware restart `fw_gen` blaming `blamed_qid` (registration
    /// `blamed_gen`) is, read while firmware is halted in phase 1, by the progress rule as on
    /// G17P (`g17p_restart_verdict`). What completed before the halt retires first. A page fault
    /// (`fault_asid`) names its VM guilty. Else the suspects are the blamed render pair, when it
    /// has work in flight (`m5_restart_blame`), and every pair with a running render (tiler
    /// started, fragment end unwritten, from the pair's M5 pass records,
    /// `StampSlot::running_start`). A VM that had failed before comes first and alone is guilty;
    /// else a VM is guilty when one of its pairs was a suspect at the previous restart too, with
    /// none of its work run to its end in between (`StampSlot::running_before`). The rest are
    /// collateral: their work in flight fails with ECANCELED, as before, and they keep their
    /// devices. A blamed compute queue makes nobody a suspect.
    ///
    /// Not stock: stock's first blame of a render pair with work in flight fails its VM, as M5
    /// keeps no collateral marks (`m5_restart_blame`). On the J714s integ-7 render-shared row the
    /// firmware's first restart blamed the innocent's pair (queue 6), whose frames were in flight
    /// while the hang client's render ran, and the innocent lost its device; the next restart
    /// blamed the hang's pair (queue 9) again. A render that really hangs never retires, so its
    /// pair is suspected at each restart without progress in between.
    ///
    /// Logged as the G17P verdict is, one line per suspect beside the firmware's blamed queue.
    /// Returns the guilty VMs' ASIDs, one bit each.
    fn m5_restart_verdict(
        &self,
        fw_gen: u64,
        blamed_qid: i32,
        blamed_gen: u64,
        fault_asid: u32,
    ) -> u64 {
        /* The restart's number: the recoveries before it. */
        let restart = self.reset_generation();
        let slots = self.slots.lock();
        /* What completed before the halt retires first: it is the progress a pair made. */
        for ent in slots.iter().flatten() {
            // SAFETY: as in `retire_qid_hardirq`.
            let hw_stamp = unsafe { Self::read_user_stamp(ent) };
            ent.slot.retire_hardirq(hw_stamp, shim::timer_counter());
        }
        let is_render = |e: &SlotEntry| {
            e.watch
                .as_ref()
                .is_some_and(|w| w.sksm.as_ref().is_some_and(|s| s.render))
        };
        let owner = |(q, e): &(usize, &SlotEntry)| {
            e.reg_gen == blamed_gen
                && blamed_qid >= 0
                && (*q as i32 == blamed_qid || e.aux_qid as i32 == blamed_qid)
        };
        let blame = m5_restart_blame(
            blamed_qid,
            slots
                .iter()
                .enumerate()
                .filter_map(|(q, e)| e.as_ref().map(|e| (q, e)))
                .filter(|(_, e)| e.reg_gen == blamed_gen)
                .map(|(q, e)| (q as u32, e.aux_qid, e.asid, e.slot.in_flight())),
        );
        /* Each render pair suspected: its QID, entry, and its running render's tiler start. */
        let suspects = || {
            slots
                .iter()
                .enumerate()
                .filter_map(|(q, e)| e.as_ref().map(|e| (q, e)))
                .filter(|(_, e)| is_render(e))
                .filter_map(move |(q, e)| {
                    let start = e.slot.running_start();
                    let blamed = matches!(blame, M5Blame::Render(_)) && owner(&(q, e));
                    (start.is_some() || blamed).then_some((q, e, start))
                })
        };
        let dev = (!self.raw_dev.is_null()).then(|| {
            // SAFETY: `raw_dev` is live for `Firmware` lifetime.
            unsafe { kernel::device::Device::from_raw(self.raw_dev) }
        });
        let dev: Option<&kernel::device::Device> = dev;
        let now_ns = shim::counter_to_ns(shim::timer_counter(), shim::timer_freq());
        for (qid, e, start) in suspects() {
            let (Some(dev), Some(start)) = (dev, start) else {
                continue;
            };
            let age_us = now_ns.saturating_sub(shim::counter_to_ns(
                start,
                crate::fence::COMMAND_TIMESTAMP_HZ,
            )) / 1000;
            dev_warn!(
                dev,
                "M5 recovery gen {}: running render of asid {} (queues {}/{}): tiler start {} ({} us before the halt)\n",
                fw_gen,
                e.asid,
                e.aux_qid,
                qid,
                start,
                age_us,
            );
        }
        let mut running = 0u64;
        let progress = if fault_asid != 0 {
            None
        } else {
            let v = progress_verdict(suspects().map(|(_, e, start)| {
                if start.is_some() {
                    running |= 1u64 << (e.asid & 63);
                }
                (e.asid, e.slot.running_before(restart), e.slot.vm_failed())
            }));
            for (_, e, _) in suspects() {
                e.slot.note_running(restart);
            }
            v
        };
        drop(slots);
        let guilty = match progress {
            _ if fault_asid != 0 => 1u64 << (fault_asid & 63),
            Some(p) => p.guilty,
            None => 0,
        };
        let Some(dev) = dev else {
            return guilty;
        };
        let line = |asid: u32, is_guilty: bool, why: &str| {
            if is_guilty {
                dev_warn!(
                    dev,
                    "M5 recovery gen {}: firmware blamed queue {}; asid {} guilty: {}; its VM's work fails\n",
                    fw_gen,
                    blamed_qid,
                    asid,
                    why,
                );
            } else {
                dev_warn!(
                    dev,
                    "M5 recovery gen {}: firmware blamed queue {}; asid {} collateral, its work discarded and its device kept: {}\n",
                    fw_gen,
                    blamed_qid,
                    asid,
                    why,
                );
            }
        };
        if fault_asid != 0 {
            line(fault_asid, true, "a GPU page fault of its VM");
        } else if let Some(p) = progress {
            for asid in (0..64u32).filter(|a| p.suspects & (1u64 << a) != 0) {
                let bit = 1u64 << asid;
                let why = if p.guilty & bit == 0 {
                    if running & bit != 0 {
                        "its render was running"
                    } else {
                        "its blamed render was in flight"
                    }
                } else if p.failed != 0 {
                    "its VM had failed before this restart"
                } else {
                    "its render pair was a suspect at the previous restart too, and none of its work ran to its end since"
                };
                line(asid, p.guilty & bit != 0, why);
            }
        } else {
            let why = match blame {
                M5Blame::Compute => "a compute queue, which a restart does not fail",
                M5Blame::Unowned => "no queue holds it",
                M5Blame::Idle | M5Blame::Render(_) => "nothing of it was in flight",
            };
            dev_warn!(
                dev,
                "M5 recovery gen {}: firmware blamed queue {}; no culprit: {}\n",
                fw_gen,
                blamed_qid,
                why,
            );
        }
        guilty
    }

    /// G17P: whose fault a firmware restart is, read while firmware is halted in phase 1. The
    /// restart names a queue (`blamed_qid`, the restart record's stamp field: stock
    /// `Event::Restart`, g17/fw/channels.rs:52-60, `State::request`, g17/recovery.rs:277-301),
    /// which can be a bystander's whose render waits behind the hang. So, in this order:
    /// - What completed before the halt retires now.
    /// - A page fault (`fault_asid`) names its VM: guilty (`fault_override`).
    /// - Else every VM with a running render (tiler started, fragment end unwritten) is
    ///   suspected, by the progress rule (`g17p_progress_verdict`). One whose VM failed before
    ///   comes first and is guilty, as stock's `culprit` takes a VM an earlier recovery found
    ///   guilty. Otherwise only the VM whose render's tiler started first can be, as stock picks
    ///   it, and it is guilty only when one of its render pairs had a running render at the
    ///   previous restart too, with none of the pair's work run to its end in between
    ///   (`StampSlot::running_before`); the rest are collateral, their work discarded and their
    ///   devices kept.
    /// - Without a running render, the blamed pair's oldest fresh render decides as stock's
    ///   `culprit` does: reading unstarted, the firmware's blame stands unconfirmed; with every
    ///   render finished there is no culprit. A blamed compute queue keeps the firmware's blame
    ///   (`host_fallback`). Such blame is collateral the first time, and the pair is marked; a
    ///   later restart that blames it again with none of its work retired in between makes its
    ///   VM guilty (`collateral_before`, `note_collateral`, g17/recovery.rs:171-182; the rule in
    ///   `classify`).
    ///
    /// Stock takes the running render whose tiler started first as the hang and suspects its
    /// VM, collateral once (`culprit`, g17/runtime/render/recovery.rs:96-141); the others wait
    /// behind it. Not stock: what makes that VM guilty. Stock marks only the pairs it suspected
    /// (`note_collateral`) and convicts a pair suspected again before any of its work retired;
    /// here every running pair is marked at each restart (`note_running`), and the suspect is
    /// guilty when its pair was running at the previous restart too. On the J700 integ-4p8 and
    /// integ-11 render-shared rows the earliest tiler start named the innocent at gen 3 and the
    /// hang at gen 4: stock's mark would have left the hang collateral at gen 4 and needed a
    /// third restart, with the integ-11 row's starved innocent still marked from gen 3 for it
    /// (its renders never ran to their end beside the hang). A render that really hangs never
    /// retires, so its pair runs a render at each restart without progress in between, while an
    /// innocent's work runs and retires between restarts. The cost: a slow innocent whose render
    /// started first at a restart, and that was running at the previous one with its pair
    /// retiring nothing in between, is convicted.
    ///
    /// Which pending commands then fail, and which run after the restart, is
    /// `StampSlot::mark_g17p_restart`'s, from the pass records; the firmware's recovery table is
    /// not read. Stock reads firmware slot keys first (`Sources::attribute`,
    /// g17/recovery/attribution.rs:173-214) only on the 26A428 firmware, whose key address it
    /// knows (hw/t8140.rs:453-456); on others the host records decide, as here.
    fn g17p_restart_verdict(
        &self,
        gen: u64,
        blamed_qid: i32,
        blamed_gen: u64,
        fault_asid: u32,
        fault_gen: u64,
    ) -> G17pVerdict {
        let slots = self.slots.lock();
        let verdict_gen = self.slot_reg_gen.load(Ordering::Relaxed);
        /* The restart's number: the recoveries before it. */
        let restart = self.reset_generation();
        for ent in slots.iter().flatten() {
            // SAFETY: as in `retire_qid_hardirq`.
            let hw_stamp = unsafe { Self::read_user_stamp(ent) };
            ent.slot.retire_hardirq(hw_stamp, shim::timer_counter());
        }
        let is_render = |e: &SlotEntry| {
            e.watch
                .as_ref()
                .is_some_and(|w| w.sksm.as_ref().is_some_and(|s| s.render))
        };
        let blamed = slots
            .iter()
            .enumerate()
            .filter_map(|(qid, o)| o.as_ref().map(|e| (qid as i32, e)))
            .find(|&(qid, e)| {
                blamed_qid >= 0
                    && e.reg_gen == blamed_gen
                    && (qid == blamed_qid || e.aux_qid as i32 == blamed_qid)
            })
            .map(|(_, e)| e);
        /* Each running render is logged with how long before the halt its tiler started, on
         * the pass records' timebase, as stock logs its evidence (`render_culprit`,
         * g17/runtime/render/recovery.rs:53-64). */
        let now_ns = shim::counter_to_ns(shim::timer_counter(), shim::timer_freq());
        let running = || {
            slots
                .iter()
                .enumerate()
                .filter_map(|(qid, o)| o.as_ref().map(|e| (qid, e)))
                .filter(|(_, e)| is_render(e))
                .filter_map(|(qid, e)| e.slot.running_start().map(|start| (qid, e, start)))
        };
        for (qid, e, start) in running() {
            if !self.raw_dev.is_null() {
                // SAFETY: `raw_dev` is live for `Firmware` lifetime.
                let dev: &kernel::device::Device =
                    unsafe { kernel::device::Device::from_raw(self.raw_dev) };
                let age_us = now_ns.saturating_sub(shim::counter_to_ns(
                    start,
                    crate::fence::COMMAND_TIMESTAMP_HZ,
                )) / 1000;
                dev_warn!(
                    dev,
                    "G17P recovery gen {}: running render of asid {} (queues {}/{}): tiler start {} ({} us before the halt)\n",
                    gen,
                    e.asid,
                    e.aux_qid,
                    qid,
                    start,
                    age_us,
                );
            }
        }
        let progress = g17p_progress_verdict(running().map(|(_, e, start)| {
            (
                e.asid,
                start,
                e.slot.running_before(restart),
                e.slot.vm_failed(),
            )
        }));
        let (verdict, why) = if fault_asid != 0 {
            (Blame::Guilty(fault_asid), "a GPU page fault of its VM")
        } else if let Some(progress) = progress {
            /* Every running pair is marked: for the progress rule at the next restart, and as
             * stock marks the pairs it suspects. */
            for (_, e, _) in running() {
                e.slot.note_running(restart);
                e.slot.note_collateral();
            }
            (Blame::Running(progress), "")
        } else {
            match blamed {
                None => (Blame::None, "the blamed queue has no owner"),
                Some(e) if !is_render(e) => (
                    Self::unconfirmed(e.asid, core::iter::once(e)),
                    "the firmware's blame of a compute queue",
                ),
                /* Without a running render: the blamed pair's oldest fresh render decides
                 * (stock `culprit`, g17/runtime/render/recovery.rs:136-140, and `host_fallback`,
                 * g17/recovery/attribution.rs:217-226). */
                Some(e) => match e.slot.g17p_front() {
                    Some(crate::fence::G17pFront::Unstarted) => (
                        Self::unconfirmed(e.asid, core::iter::once(e)),
                        "its blamed render reads unstarted",
                    ),
                    Some(crate::fence::G17pFront::Finished) => {
                        (Blame::None, "every render of the blamed pair finished")
                    }
                    Some(crate::fence::G17pFront::Started) | None => (
                        Self::unconfirmed(e.asid, core::iter::once(e)),
                        "the firmware's blame stands",
                    ),
                },
            }
        };
        drop(slots);
        let guilty = match verdict {
            Blame::Guilty(asid) => 1u64 << (asid & 63),
            Blame::Running(p) => p.guilty,
            Blame::Collateral(_) | Blame::None => 0,
        };
        if !self.raw_dev.is_null() {
            // SAFETY: `raw_dev` is live for `Firmware` lifetime.
            let dev: &kernel::device::Device =
                unsafe { kernel::device::Device::from_raw(self.raw_dev) };
            /* One line per VM, each naming the firmware's blame beside it. */
            let line = |asid: u32, is_guilty: bool, why: &str| {
                if is_guilty {
                    dev_warn!(
                        dev,
                        "G17P recovery gen {}: firmware blamed queue {}; asid {} guilty: {}\n",
                        gen,
                        blamed_qid,
                        asid,
                        why,
                    );
                } else {
                    dev_warn!(
                        dev,
                        "G17P recovery gen {}: firmware blamed queue {}; asid {} collateral, its work discarded and its device kept: {}\n",
                        gen,
                        blamed_qid,
                        asid,
                        why,
                    );
                }
            };
            match verdict {
                Blame::Guilty(asid) => line(asid, true, why),
                Blame::Collateral(asid) => line(asid, false, why),
                Blame::Running(p) => {
                    for asid in (0..64u32).filter(|a| p.suspects & (1u64 << a) != 0) {
                        let why = if p.guilty & (1u64 << asid) == 0 {
                            if p.guilty != 0 {
                                "its render was running, behind the guilty VM's"
                            } else {
                                "its render was running"
                            }
                        } else if p.failed != 0 {
                            "its VM had failed before this restart"
                        } else {
                            "its render pair was running at the previous restart too, and none of its work ran to its end since"
                        };
                        line(asid, p.guilty & (1u64 << asid) != 0, why);
                    }
                }
                Blame::None => dev_warn!(
                    dev,
                    "G17P recovery gen {}: firmware blamed queue {}; no culprit: {}\n",
                    gen,
                    blamed_qid,
                    why,
                ),
            }
        }
        G17pVerdict {
            guilty,
            before: if fault_asid != 0 && fault_gen != 0 {
                fault_gen
            } else {
                verdict_gen
            },
        }
    }

    /// Unconfirmed blame of `asid` on its `pairs`: guilty when a restart blamed one of them
    /// before and none of its work retired since; else collateral, and they are marked.
    fn unconfirmed<'a>(asid: u32, pairs: impl Iterator<Item = &'a SlotEntry> + Clone) -> Blame {
        if pairs.clone().any(|e| e.slot.collateral_before()) {
            return Blame::Guilty(asid);
        }
        for e in pairs {
            e.slot.note_collateral();
        }
        Blame::Collateral(asid)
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
        let work_gva = 0x70_0010_0000 + u64::from(qid) * (CL_WORK_TOTAL_BYTES as u64);
        /* The pipe's stamps, threshold, queue state, ring, notifiers and queue info are
         * write-combined, as stock g16 maps a pipe's graph (g16/graph.rs:163-176, 254-260); its work
         * images stay write-back and cleaned per store, as stock's (g16/slots.rs:55-80). */
        let fw_scratch = self.alloc_fw_obj_wc_nosync(CL_PIPE_SCRATCH_BYTES, true)?;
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
            /* Fresh from `fw_alloc`, which zeroes every page it allocates
             * (`alloc_page(__GFP_ZERO)`) and never reuses memory: nothing to clear. */
            let s = core::slice::from_raw_parts_mut(fw_scratch.cpu, CL_PIPE_SCRATCH_BYTES);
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

    /// Check out a device-lifetime Classic 27.2 Render `(TA, FS)` pipe pair for the VM of `uid`
    /// (max 20 active VMs; firmware events `0x58..=0x7f` stay disjoint from Compute events
    /// `15..=46`), as `classic_pair_pick` chooses: a zeroed pair or the VM's own first, so the
    /// lease only maps it, else the lowest free one, so warm device-lifetime pools are reused.
    pub(crate) fn checkout_classic_render_pipe(&self, uid: u64) -> Result<KBox<ClassicRenderPipe>> {
        let mut waited = 0u32;
        let (pair_id, existing) = loop {
            let found = {
                let mut pool = self.classic_render_pipes.lock();
                let mut pairs = [PairLease::Taken; CLASSIC_RENDER_MAX_PAIRS];
                for (id, p) in pairs.iter_mut().enumerate() {
                    if (pool.in_use & (1u32 << id)) == 0 {
                        *p = pair_lease(
                            pool.pipes[id]
                                .as_ref()
                                .and_then(|pipe| pipe.pool.as_ref().map(|rp| rp.owner())),
                        );
                    }
                }
                classic_pair_pick(&pairs, uid).map(|(id, _)| {
                    pool.in_use |= 1u32 << id;
                    (id as u32, pool.pipes[id].take())
                })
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
            /* Write-combined, as stock g16 maps a render pair's graph (g16/graph.rs:351-382); the
             * pass work images stay write-back and cleaned per store (g16/slots.rs:484-521). */
            let rgraph = self.alloc_fw_obj_wc_nosync(CL_R_GRAPH_BYTES, true)?;
            let rwork_gva = 0x70_0200_0000 + u64::from(pair_id) * (CL_R_WORK_TOTAL_BYTES as u64);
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
                /* Fresh from `fw_alloc`, zeroed: nothing to clear. */
                let rs = core::slice::from_raw_parts_mut(rgraph.cpu, CL_R_GRAPH_BYTES);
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
                    scs_mode: false,
                    scs_bound: ScsBinding::NONE,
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
        let dirty = pipe.pool.as_ref().is_some_and(|rp| rp.owner() != 0);
        let id = pipe.pair_id as usize;
        if id < CLASSIC_RENDER_MAX_PAIRS {
            let mut pool = self.classic_render_pipes.lock();
            pool.pipes[id] = Some(pipe);
            pool.in_use &= !(1u32 << id);
        }
        if dirty {
            /* Zero it once firmware may rewrite its allocators (`run_classic_scrub`). */
            let ms = crate::vm::CLASSIC_REINIT_IDLE
                .as_millis_ceil()
                .clamp(1, 1000) as u32;
            shim::delayed_work_arm(self.classic_scrub_work(), ms);
        }
    }

    /// Classic: zero the render pairs VMs gave back, off any KICK, so a lease by another VM only
    /// maps a pair and needs no zeroing of its own (`classic_pair_pick`). Beyond stock, whose
    /// G16 builds a fresh render arena for each VM in its submit ioctl (`RenderArena::new` in
    /// `Cache::prepare`, g16/resources.rs:2676-2684; g16/queue.rs:306-327). A pair is zeroed
    /// once it has been idle `CLASSIC_REINIT_IDLE` (firmware may still use its allocator state
    /// until then, as at a lease) and outside a recovery, held checked out meanwhile, so no
    /// lease sees it before its zeroing has finished. One that fails to zero keeps its owner:
    /// a lease by another VM zeroes it first, as before.
    fn run_classic_scrub(&self) {
        let mut next: Option<Delta> = None;
        loop {
            if self.shutdown_done.load(Ordering::Acquire) || !self.is_healthy() {
                return;
            }
            let Some(_gate) = self.try_enter_kick_gate() else {
                return;
            };
            let now = Instant::now();
            let taken = {
                let mut pool = self.classic_render_pipes.lock();
                let mut found = None;
                for id in 0..CLASSIC_RENDER_MAX_PAIRS {
                    if (pool.in_use & (1u32 << id)) != 0 {
                        continue;
                    }
                    let Some(pipe) = pool.pipes[id].as_ref() else {
                        continue;
                    };
                    if pipe.pool.as_ref().is_none_or(|rp| rp.owner() == 0) {
                        continue;
                    }
                    let idle = pipe.idle_since.map_or(Delta::ZERO, |t| now - t);
                    let left = crate::vm::CLASSIC_REINIT_IDLE - idle;
                    if left.is_negative() || left.is_zero() {
                        pool.in_use |= 1u32 << id;
                        found = pool.pipes[id].take();
                        break;
                    }
                    next = Some(next.map_or(left, |n| n.min(left)));
                }
                found
            };
            let Some(pipe) = taken else {
                break;
            };
            if let Some(rp) = pipe.pool.as_deref() {
                let _ = crate::vm::Vm::scrub_classic_render_pair(rp);
            }
            let id = pipe.pair_id as usize;
            let mut pool = self.classic_render_pipes.lock();
            pool.pipes[id] = Some(pipe);
            pool.in_use &= !(1u32 << id);
        }
        if let Some(delay) = next {
            let ms = delay.as_millis_ceil().clamp(1, i64::from(u32::MAX)) as u32;
            shim::delayed_work_arm(self.classic_scrub_work(), ms);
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
                /* A pool a VM may have written is scrubbed by the scrub worker. */
                let dirty = g.scrub_pending();
                g.ctx.note_retained();
                self.sksm_comp_graphs.lock().put(i, g, Instant::now());
                if dirty {
                    self.arm_sksm_scrub();
                }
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

    /// Whether another context's compute and render run, a command pending on a registered SKSM
    /// slot none of whose QIDs is the context's (`own`), and whether the GPU stalled, retiring
    /// nothing for five seconds (stock `foreign_compute_running`, `kill_unsafe`, `since_retired`,
    /// `LIVENESS_NS`, g17/runtime/compute_exit.rs:699-779).
    fn foreign_work(&self, own: u128, now: u64) -> (bool, bool, bool) {
        let slots = self.slots.lock();
        let (mut compute, mut render, mut retired_at) = (false, false, 0u64);
        for (qid, e) in slots.iter().enumerate() {
            let Some(e) = e.as_ref() else {
                continue;
            };
            retired_at = retired_at.max(e.slot.newest_retired().1);
            let Some(w) = e.watch.as_ref().and_then(|w| w.sksm.as_ref()) else {
                continue;
            };
            let mine = |q: u32| 1u128.checked_shl(q).is_some_and(|bit| own & bit != 0);
            if mine(qid as u32) || (w.render && mine(e.aux_qid)) || e.slot.in_flight() == 0 {
                continue;
            }
            if w.render {
                render = true;
            } else {
                compute = true;
            }
        }
        let stalled = retired_at == 0 || now.saturating_sub(retired_at) >= SKSM_LIVENESS_NS;
        (compute, render, stalled)
    }

    /// `sksm_kill_now` for a kill of the context whose queues are `own`, held `held_ns`.
    fn kill_decision(&self, own: u128, failed: bool, held_ns: u64, now: u64) -> KillNow {
        let (compute, render, stalled) = self.foreign_work(own, now);
        let token = now.saturating_sub(self.kill_beside_at.load(Ordering::Relaxed))
            >= SKSM_KILL_BESIDE_INTERVAL_NS;
        sksm_kill_now(
            self.spec.is_m5_family(),
            failed,
            compute,
            render,
            stalled,
            held_ns,
            token,
            self.ledger.pressed(),
        )
    }

    /// Publish the ContextKill of closed context `ctx` with `cookie`, or hold it while other
    /// contexts' work runs (`sksm_kill_now`), as stock publishes a closed context's kill from its
    /// event worker only then (`service_compute_exit`). A held kill goes on a later quarantine
    /// sweep or watchdog pass (`post_held_kills`); the context's graphs wait in the quarantine
    /// for its acknowledgement meanwhile. `failed`: the context's compute failed.
    pub(crate) fn kill_or_hold(
        &self,
        ctx: &Arc<crate::queue::SksmContext>,
        cookie: u64,
        failed: bool,
    ) {
        ctx.poison();
        let now = crate::fence::now_ns();
        if self.kill_decision(ctx.qid_mask(), failed, 0, now) == KillNow::Hold {
            let kill = HeldKill {
                ctx: ctx.clone(),
                cookie,
                failed,
                since: now,
            };
            if self.held_kills.lock().push(kill, GFP_KERNEL).is_ok() {
                return;
            }
        }
        let _ = self.sksm_context_kill(ctx.scheduler_va(), cookie);
    }

    /// Publish the held kills that may go now (`kill_or_hold`), oldest first. Runs on every
    /// quarantine sweep, which an event pass queues while a killed graph waits there, and on the
    /// progress watchdog's passes, which run while other contexts' commands are pending: a pass
    /// after their work ended, as stock's event worker looks again every `KILL_RETRY_NS`
    /// (`kill_retry_delay`, g17/runtime/compute_exit.rs:715-726).
    fn post_held_kills(&self) {
        loop {
            if !self.is_healthy() || self.is_classic_recovering() {
                return;
            }
            let now = crate::fence::now_ns();
            let (kill, why, held_ns) = {
                let mut held = self.held_kills.lock();
                let mut pick = None;
                for (i, k) in held.iter().enumerate() {
                    let held_ns = now.saturating_sub(k.since);
                    let why = self.kill_decision(k.ctx.qid_mask(), k.failed, held_ns, now);
                    if why != KillNow::Hold {
                        pick = Some((i, why, held_ns));
                        break;
                    }
                }
                let Some((i, why, held_ns)) = pick else {
                    return;
                };
                let Ok(kill) = held.remove(i) else {
                    return;
                };
                (kill, why, held_ns)
            };
            if why == KillNow::Beside {
                self.kill_beside_at.store(now.max(1), Ordering::Relaxed);
            }
            let posted = self.sksm_context_kill(kill.ctx.scheduler_va(), kill.cookie);
            if !self.raw_dev.is_null() {
                // SAFETY: `raw_dev` is live for `Firmware` lifetime.
                let dev: &kernel::device::Device =
                    unsafe { kernel::device::Device::from_raw(self.raw_dev) };
                let failed = if kill.failed {
                    ", its compute failed"
                } else {
                    ""
                };
                let beside = if why == KillNow::Beside {
                    "; beside their compute"
                } else {
                    ""
                };
                let taken = if posted {
                    ""
                } else {
                    "; firmware did not take it"
                };
                dev_warn!(
                    dev,
                    "ContextKill of a closed context (cookie {:#x}{}) published after {} ms held while other contexts' work ran{}{}\n",
                    kill.cookie,
                    failed,
                    held_ns / 1_000_000,
                    beside,
                    taken,
                );
            }
        }
    }

    /// Let quarantined SKSM compute/render graphs go whose firmware contexts have acknowledged
    /// `ContextKill` (`EVENT_TAG_CTX_KILLED`), or, with no kill posted, finished draining or
    /// crossed a full GPU recovery (`reset_generation` advanced); every one once firmware stopped
    /// (`queue::quarantine_settled`). While firmware runs each goes back to its pool, never freed
    /// (`leave_quarantine`, `queue::quarantine_exit`). Runs on the event work, which an event
    /// pass queues while a graph waits (`QuarantineWaiting`), on the channel-ack work and as a
    /// recovery ends; never in a client's checkout or QID allocation, which would wait for the
    /// graph's FreeListRelease round trip (stock `service_compute_pools`).
    pub(crate) fn reclaim_quarantined_sksm(&self) {
        /* A held kill that may go now goes first: its graphs wait here for it. */
        self.post_held_kills();
        let cur_rgen = self.reset_generation();
        let stopped = self.stopped();
        /* After a `fail_stop`, firmware may still run and drain a graph's work; nothing it can
         * still use is freed until it stopped (as for Classic, 90f8436d). */
        if !self.is_healthy() && !self.stopped() {
            return;
        }
        /* A graph leaves for its pool with a FreeListRelease, which no recovery takes (stock
         * publishes no release while one runs, g17/teardown.rs:199-203,
         * g17/runtime/teardown.rs:187). */
        if !stopped && self.is_classic_recovering() {
            return;
        }
        /* Dropping a graph can drop the last reference to its pinned VM: never under the lock. */
        /* A graph whose QID has a channel-error ack firmware has not consumed stays: the ack
         * names its QueueRecord (`channel_ack_pending`). */
        reclaim_ready(
            &self.quarantined_sksm_comp,
            |g| {
                g.can_reclaim(cur_rgen, stopped, |c| self.was_cookie_killed(c))
                    && !self.channel_ack_pending(&[g.qid], false)
            },
            |g| {
                self.sksm_quarantine_waiting.left(g.held_until_stop);
                crate::queue::SksmComputeGraph::leave_quarantine(g, self, stopped)
            },
        );
        reclaim_ready(
            &self.quarantined_sksm_render,
            |g| {
                g.can_reclaim(cur_rgen, stopped, |c| self.was_cookie_killed(c))
                    && !self.channel_ack_pending(&g.qids(), false)
            },
            |g| {
                self.sksm_quarantine_waiting.left(g.held_until_stop);
                crate::queue::SksmRenderGraph::leave_quarantine(g, self, stopped)
            },
        );
    }

    /// Reserve a device-lifetime SKSM Render graph pool slot (`render_checkout_slot`), returning
    /// the graph it holds, if any: warm with a bulk that may go to the next VM as it is, or else
    /// one whose bulk the checkout makes anew (shrunk to its retained set by the idle shrink, or
    /// with a bulk the scrub worker has not finished, `crate::queue::BulkScrub`). It never sweeps
    /// the quarantine (`QuarantineWaiting`).
    pub(crate) fn checkout_sksm_render_slot(
        &self,
    ) -> Result<(u32, Option<KBox<crate::queue::SksmRenderGraph>>)> {
        let mut pool = self.sksm_render_graphs.lock();
        /* `SKSM_RENDER_GRAPH_SLOTS <= u32::BITS`: every occupied slot fits in a `u32`. A warm
         * graph whose bulk is not ready counts as pooled: its bulk is made anew. */
        let warm = pool.graphs.ready() as u32;
        let pooled = pool.graphs.occupied() as u32;
        let id = render_checkout_slot(pool.in_use, warm, pooled).ok_or(ENOSPC)?;
        pool.in_use |= 1u32 << id;
        Ok((id, pool.graphs.take(id as usize)))
    }

    /// An SKSM queue was opened (`open`) or dropped.
    pub(crate) fn note_sksm_queue(&self, open: bool) {
        if open {
            self.sksm_queues.fetch_add(1, Ordering::Relaxed);
        } else {
            self.sksm_queues.fetch_sub(1, Ordering::Relaxed);
        }
    }

    /// The queues holding a second render pair (`queue::Queue::claim_render_sibling`).
    pub(crate) fn render_sibling_owners(&self) -> &Mutex<KVec<crate::queue::SiblingOwner>> {
        &self.render_sibling_owners
    }

    /// Render graphs the open queues may need with `siblings` second pairs claimed: a first pair
    /// for every open queue, the second pairs, and the graphs in the quarantine, as stock counts
    /// an owner's pairs (`total_pair_demand`, g17/queue/admission.rs:628-636).
    pub(crate) fn render_pair_demand(&self, siblings: usize) -> usize {
        let quarantined = self
            .quarantined_sksm_render
            .lock()
            .iter()
            .filter(|g| g.is_some())
            .count();
        self.sksm_queues.load(Ordering::Relaxed) as usize + siblings + quarantined
    }

    /// Reserve `bytes` of GPU VA aligned to `align` in the grown-target arena for a render
    /// graph's records, TPC object or tiler heap extension (`ENOMEM` when no free range holds
    /// them).
    pub(crate) fn alloc_target_va(&self, bytes: u64, align: u64) -> Result<u64> {
        self.sksm_target_arena.lock().alloc(bytes, align)
    }

    /// Give back the grown-target arena range at `gva`.
    pub(crate) fn free_target_va(&self, gva: u64) {
        self.sksm_target_arena.lock().free(gva);
    }

    /// Reserve `bytes` of GPU VA for an M5 compute pool grown for a plan (`ENOMEM` when no free
    /// range holds them).
    pub(crate) fn alloc_pool_va(&self, bytes: u64) -> Result<u64> {
        self.m5_pool_arena.lock().alloc(bytes, PAGE_SIZE as u64)
    }

    /// Give back the M5 compute pools' arena range at `gva`.
    pub(crate) fn free_pool_va(&self, gva: u64) {
        self.m5_pool_arena.lock().free(gva);
    }

    /// Reserve `bytes` of GPU VA aligned to `align` in the M5 render-pool arena for a render
    /// pool's backing (`ENOMEM` when no free range holds it).
    pub(crate) fn alloc_render_pool_va(&self, bytes: u64, align: u64) -> Result<u64> {
        self.sksm_render_pool_arena.lock().alloc(bytes, align)
    }

    /// Give back the render-pool arena range at `gva`.
    pub(crate) fn free_render_pool_va(&self, gva: u64) {
        self.sksm_render_pool_arena.lock().free(gva);
    }

    /// G17P: reserve `bytes` of the pool window for a compute or render pool grown for ray
    /// queries, at the lowest address of either gap that holds them, both kinds alike, as stock
    /// places its pools in one lower window (`Allocator::lower_pool`); `None` while neither has
    /// room, as stock's placement is refused (`place_lower`).
    pub(crate) fn alloc_g17p_pool_va(&self, bytes: u64) -> Result<Option<u64>> {
        if let Some(va) = self
            .m5_pool_arena
            .lock()
            .try_alloc(bytes, PAGE_SIZE as u64)?
        {
            return Ok(Some(va));
        }
        self.sksm_render_pool_arena
            .lock()
            .try_alloc(bytes, PAGE_SIZE as u64)
    }

    /// Give back the pool-window range at `gva`, and run an event pass, which wakes the commands
    /// waiting for room (`Queue::await_fw`), as stock's freed lower VA lets refused placements
    /// try again (`LowerFreed`, g17/freelist.rs:377-389).
    pub(crate) fn free_g17p_pool_va(&self, gva: u64) {
        let mut first = self.m5_pool_arena.lock();
        if first.contains(gva) {
            first.free(gva);
        } else {
            drop(first);
            self.sksm_render_pool_arena.lock().free(gva);
        }
        self.request_event_pass();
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
            /* A bulk a VM may have written is scrubbed by the scrub worker. */
            let dirty = g.as_ref().is_some_and(|graph| graph.scrub_pending());
            let mut pool = self.sksm_render_graphs.lock();
            if let Some(graph) = g {
                graph.ctx.note_retained();
                pool.graphs.put(id, graph, Instant::now());
            }
            pool.in_use &= !(1u32 << id);
            drop(pool);
            if dirty {
                self.arm_sksm_scrub();
            }
        }
    }

    /// Run the idle shrink after `delay`, or at its earlier expiry while it is armed (that run
    /// then re-arms for what is left). Never sleeps.
    pub(crate) fn arm_sksm_idle_shrink(&self, delay: Delta) {
        let ms = delay.as_millis_ceil().clamp(1, i64::from(u32::MAX)) as u32;
        shim::delayed_work_arm(self.sksm_shrink_work(), ms);
    }

    /// `qid`'s next owner is bound to its own scheduler page and firmware has seen it (its M5
    /// install was consumed, or it published and released normally): free each killed page no
    /// QID holds any more.
    pub(crate) fn release_killed_sched_page(&self, qid: u32) {
        self.killed_sched_pages.lock().release(qid);
        loop {
            let page = self.killed_sched_pages.lock().take_released();
            if page.is_none() {
                break;
            }
            drop(page);
        }
    }

    /// Keep the scheduler page of a killed context whose queue records named `qids`
    /// (`KilledSchedPages`).
    pub(crate) fn park_killed_sched_page(&self, qids: u128, page: FwObj) {
        self.killed_sched_pages.lock().park(qids, page);
    }

    /// Whether `va` is a parked killed scheduler page's.
    pub(crate) fn is_killed_sched_page(&self, va: u64) -> bool {
        self.killed_sched_pages.lock().holds_va(va)
    }

    fn channel_ack_work(&self) -> *mut shim::DelayedWorkCtx {
        self.channel_ack_work.load(Ordering::Acquire) as usize as *mut shim::DelayedWorkCtx
    }

    fn sksm_shrink_work(&self) -> *mut shim::DelayedWorkCtx {
        self.sksm_shrink_work.load(Ordering::Acquire) as usize as *mut shim::DelayedWorkCtx
    }

    fn sksm_scrub_work(&self) -> *mut shim::DelayedWorkCtx {
        self.sksm_scrub_work.load(Ordering::Acquire) as usize as *mut shim::DelayedWorkCtx
    }

    /// Run the scrub worker now (`run_sksm_scrub`). Never sleeps.
    fn arm_sksm_scrub(&self) {
        shim::delayed_work_arm(self.sksm_scrub_work(), 0);
    }

    /// SKSM: zero the bulk of the pooled graphs VMs gave back, off any KICK and off the give-back
    /// (queue destroy, file close), so a checkout by the next VM maps a bulk that holds nothing
    /// of the previous owner's with no scrub of its own (`crate::queue::BulkScrub`). As Classic
    /// zeroes the render pairs VMs gave back (`run_classic_scrub`); stock instead gives another
    /// VM a queue only with fresh pool backing (`bind_owner_channel`,
    /// g17/queue/compute.rs:2280-2300). Runs from `sksm_scrub_work` on `system_dfl_wq`, in
    /// process context, under no spinlock, outside a recovery (the kick gate) as the idle shrink.
    ///
    /// A compute pool's job zeroes it through the worker's own references to the BO, without the
    /// pool lock: a checkout of its QID meanwhile replaces the pool rather than wait, and never
    /// maps it. A render graph is held out of its slot, which stays in use, while its whole bulk
    /// is zeroed, records included: a checkout meanwhile takes another slot. A graph whose scrub
    /// fails is not tried again: its next checkout makes its bulk anew. A graph given back while
    /// this runs arms it again.
    fn run_sksm_scrub(&self) {
        let mut tried = 0u64;
        loop {
            if self.shutdown_done.load(Ordering::Acquire) || !self.is_healthy() {
                return;
            }
            let Some(_gate) = self.try_enter_kick_gate() else {
                return;
            };
            /* Compute pools first, then render bulks: render slots are tried as bits 32 and up
             * (`SKSM_COMP_GRAPH_SLOTS <= 32`, `SKSM_RENDER_GRAPH_SLOTS <= 32`). */
            let begun = self.sksm_comp_graphs.lock().begin_scrub(tried);
            if let Some((i, job)) = begun {
                tried |= 1u64 << i;
                let ok = job.run().is_ok();
                self.sksm_comp_graphs.lock().finish_scrub(i, job.gen(), ok);
                continue;
            }
            /* A render graph is held out of its slot, which stays in use, so the worker zeroes
             * its records too; a checkout meanwhile takes another slot, as a Classic lease skips
             * a pair being zeroed. */
            let Some((id, mut g)) = self.take_render_scrub((tried >> 32) as u32) else {
                return;
            };
            tried |= 1u64 << (32 + id);
            g.scrub_given_back();
            self.return_sksm_render_graph(id, Some(g));
        }
    }

    /// The lowest render slot not in use nor in `skip` whose graph's bulk the scrub worker has to
    /// zero, with that graph, held out of the pool with its slot in use until
    /// `return_sksm_render_graph`.
    fn take_render_scrub(&self, skip: u32) -> Option<(u32, KBox<crate::queue::SksmRenderGraph>)> {
        let mut pool = self.sksm_render_graphs.lock();
        /* `SKSM_RENDER_GRAPH_SLOTS <= u32::BITS`: every slot fits in a `u32`. */
        let pick = pool.graphs.scrub_pending() as u32 & !pool.in_use & !skip;
        if pick == 0 {
            return None;
        }
        let id = pick.trailing_zeros();
        let g = pool.graphs.take(id as usize)?;
        pool.in_use |= 1u32 << id;
        Some((id, g))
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
            /* Each step runs outside a recovery or sleep pause (non-blocking kick gate): a
             * recovery restarts installed queues, and `stage_a_pause_sksm()` cancels this work
             * while `sleep_paused` is set. */
            let Some(_gate) = self.try_enter_kick_gate() else {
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
            let Some(_gate) = self.try_enter_kick_gate() else {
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
        g.ctx.poison();
        let mut q = self.quarantined_sksm_render.lock();
        match q.get_mut(slot_id as usize) {
            Some(slot @ None) => {
                self.sksm_quarantine_waiting.entered(g.held_until_stop);
                *slot = Some(g);
            }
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
        g.ctx.poison();
        let idx = g.qid.wrapping_sub(32) as usize;
        let mut q = self.quarantined_sksm_comp.lock();
        match q.get_mut(idx) {
            Some(slot @ None) => {
                self.sksm_quarantine_waiting.entered(g.held_until_stop);
                *slot = Some(g);
            }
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

    /// Whether a Classic 27.2 `qstate` and completion stamp have drained, at one look: true when
    /// they have, or when firmware has stopped (nothing can still use the pipe); false means a job
    /// may still run, or a GPU recovery is rewriting the pipe, and the pipe must not be reused or
    /// its VM freed. Teardown never waits for it: a pipe that has not drained goes to the
    /// quarantine, which gives it back once it has (`reclaim_quarantined_classic`, before the next
    /// lease and when a recovery ends), as stock's teardown leaves a closed VM's slots to the next
    /// pass that finds their work retired (`reclaim_closed_vm_slots`, g16/poll.rs:688-694).
    pub(crate) fn classic_qstate_idle(
        &self,
        qs_cpu: *mut u8,
        stamp_cpu: *mut u8,
        last_target: u32,
    ) -> bool {
        if !self.spec.is_classic() || qs_cpu.is_null() || self.stopped() {
            return true;
        }
        if self.is_classic_recovering() {
            return false;
        }
        let (ring_done, stamp_done) = Self::classic_qstate_state(qs_cpu, stamp_cpu, last_target);
        ring_done && stamp_done
    }

    /// Whether a quarantined Classic pipe can be reused (`classic_pipe_reclaimable` for each of
    /// its queues), given its last job's stamp target and the reset generation that job was
    /// submitted at. Firmware that has stopped cannot use the pipe either.
    fn classic_quarantine_idle(
        &self,
        queues: &[(*mut u8, *mut u8)],
        last_target: u32,
        last_rgen: u64,
    ) -> bool {
        if self.stopped() {
            return true;
        }
        if self.is_classic_recovering() {
            return false;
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
                self.classic_quarantine_waiting.entered(false);
                *slot = Some(ClassicCompQuarantine {
                    pipe,
                    vm,
                    _claim: claim,
                });
                drop(q);
                self.sweep_quarantine_soon();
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
                self.classic_quarantine_waiting.entered(false);
                *slot = Some(ClassicRenderQuarantine {
                    pipe,
                    vm,
                    _claim: Some(claim),
                });
                drop(q);
                self.sweep_quarantine_soon();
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
                self.classic_quarantine_waiting.left(false);
                let ClassicCompQuarantine { pipe, vm, .. } = e;
                let qid = pipe.qid;
                self.finish_slot(pipe.event_id);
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
                self.classic_quarantine_waiting.left(false);
                let ClassicRenderQuarantine { pipe, vm, .. } = e;
                self.finish_slot(pipe.fs_event_id);
                vm.release_quarantined_classic_render(pipe.pair_id);
                self.return_classic_render_pipe(pipe);
                drop(vm);
            },
        );
    }

    /// Publish kernel page-table changes to firmware: mirror the L1 into the secondary ASC's
    /// and invalidate every ASID's translations (`tlbi vmalle1os`).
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

    pub(crate) fn unmap_fw_pages(&self, gpu_va: u64, size: usize) {
        if gpu_va != 0 && size != 0 {
            self.uat
                .unmap_kernel_fw_range(gpu_va.wrapping_sub(self.spec.ttb1_base), size as u64);
            self.uat.sync_and_mirror();
        }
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
        /* An SKSM QID a quarantined compute graph holds comes back on the event work alone
         * (`QuarantineWaiting`). */
        if is_classic {
            self.reclaim_quarantined_classic();
        }
        let floor: u32 = if is_classic { 0 } else { SKSM_COMP_QID_BASE };
        let limit: u32 = if is_classic {
            CLASSIC_COMP_MAX_PIPES as u32
        } else {
            SKSM_COMP_QID_BASE + SKSM_COMP_GRAPH_SLOTS as u32
        };
        let mut waited = 0u32;
        loop {
            let avoid = if is_classic {
                0
            } else {
                avoid_mask(
                    self.killed_sched_pages.lock().killed_mask(),
                    self.spec.is_m5_family(),
                )
            };
            {
                let mut g = self.qids.lock();
                if let Some(q) = pick_qid(&g.bitmap, floor..limit, avoid) {
                    g.bitmap[(q / 64) as usize] |= 1u64 << (q % 64);
                    return Ok(q);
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
    /// On G17P a pair firmware may still have killed is taken only when no other is free
    /// (`avoid_mask`; a killed pair's page is kept under its fragment QID).
    pub(crate) fn alloc_render_qid_pair(&self) -> Result<(u32, u32)> {
        let avoid = avoid_mask(
            self.killed_sched_pages.lock().killed_mask(),
            self.spec.is_m5_family(),
        );
        let mut g = self.qids.lock();
        let free = |g: &QidPool, ta: u32, fs: u32| {
            /* `ta` is even, so both QIDs sit in the same bitmap word. */
            let mask = (1u64 << (ta % 64)) | (1u64 << (fs % 64));
            g.bitmap[(ta / 64) as usize] & mask == 0
        };
        let pairs = || (0..SKSM_RENDER_GRAPH_SLOTS as u32).map(sksm_render_pair_qids);
        let pick = pairs()
            .find(|&(ta, fs)| free(&g, ta, fs) && avoid & (1u128 << fs) == 0)
            .or_else(|| pairs().find(|&(ta, fs)| free(&g, ta, fs)));
        let (ta, fs) = pick.ok_or(ENOSPC)?;
        g.bitmap[(ta / 64) as usize] |= (1u64 << (ta % 64)) | (1u64 << (fs % 64));
        Ok((ta, fs))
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
        watch: Option<ProgressWatch>,
    ) {
        if ev < MAX_QIDS && user_stamp_cpu != 0 {
            let tiling_seen = watch
                .as_ref()
                .filter(|w| w.tiling_stamp_cpu != 0)
                // SAFETY: a watched tiling stamp cell lives as long as the registration.
                .map_or(0, |w| unsafe {
                    Self::read_stamp_word(w.tiling_stamp_cpu as *mut u8)
                });
            let mut slots = self.slots.lock();
            let reg_gen = self.slot_reg_gen.fetch_add(1, Ordering::Relaxed);
            slots[ev as usize] = Some(SlotEntry {
                slot,
                m5_compute: self.spec.is_m5_family() && aux_qid == u32::MAX,
                user_stamp_cpu,
                asid,
                aux_qid,
                reg_gen,
                watch,
                tiling_seen,
                head: HeadWatch::default(),
            });
        }
    }

    /// Read a firmware-written stamp word as it is, for the progress watchdog.
    ///
    /// # Safety
    ///
    /// `p` is a live stamp cell.
    unsafe fn read_stamp_word(p: *mut u8) -> u32 {
        shim::flush_inval_range(p, 64);
        // SAFETY: as the caller guarantees.
        u32::from_le(unsafe { core::ptr::read_volatile(p.cast::<u32>()) })
    }

    /// Classic: check the progress watchdog again after the earliest deadline of the work in
    /// flight. A KICK that published calls this; while the check is pending it does nothing.
    pub(crate) fn arm_progress_watchdog(&self) {
        let w =
            self.progress_watchdog.load(Ordering::Acquire) as usize as *mut shim::DelayedWorkCtx;
        if !w.is_null() && self.is_healthy() {
            let ms = if self.spec.is_classic() {
                crate::module_parameters::hang_timeout_ms.value().max(1)
            } else {
                SKSM_POLL_MS
            };
            shim::delayed_work_arm(w, ms);
        }
    }

    /// The progress watchdog (`progress_watchdog_cb`), in task context. A Classic pipe or pair
    /// whose oldest pending command made no progress (`StampSlot::progress_since`, and a render
    /// pair's tiling stamp) within its timeout, while firmware runs no recovery of its own,
    /// fail-stops the GPU with ETIMEDOUT: every pending fence ends with it and every VM is
    /// lost, so waiters and KICKs end instead of waiting forever. Stock G16 does the same on its administrative
    /// completion-stamp deadline, 5 s by default, after a warning naming the stalled class
    /// (`check_hangs`, g16/recovery.rs:196-300; `g16_deadline_ms` and
    /// `g16_compute_deadline_ms`, asahi_core.rs:269-276): firmware gives the host no way to
    /// kill one context on these parts ("No G15 kill controls are written", g16/recovery.rs:
    /// 1-9). Stock keeps one render deadline for every pair because its renders order across
    /// pairs (g16/poll.rs:2076-2083); drm/aurora's pairs belong to one VM each and never wait
    /// on each other, so each pair has its own, as stock gives each compute pipe one
    /// (g16/recovery.rs:57-59).
    fn check_progress(&self) {
        if !self.is_healthy() {
            return;
        }
        let now = crate::fence::now_ns();
        let recovering = self.is_classic_recovering();
        let mut stalled = None;
        let mut timed_out = None;
        let mut next: Option<u64> = None;
        {
            let mut slots = self.slots.lock();
            /* What the device's work did lately, for the SKSM sharing rule: the newest
             * publication any slot retired and when, and when any slot last retired. */
            let mut facts = RetireFacts::default();
            for e in slots.iter().flatten() {
                let (newest, at) = e.slot.newest_retired();
                if newest > facts.newest {
                    facts.newest = newest;
                    facts.newest_at = at;
                }
                facts.retired_at = facts.retired_at.max(at);
            }
            for i in 0..slots.len() {
                let is_sksm = match slots[i].as_ref().and_then(|e| e.watch.as_ref()) {
                    Some(w) => w.sksm.is_some(),
                    None => continue,
                };
                if is_sksm {
                    /* While firmware recovers, no head moves and nothing is settled: stock's
                     * retirement waits the recovery out too (`retire`, recovery state,
                     * g17/queue/compute.rs:1440-1468). Look again a poll later. */
                    if recovering {
                        let t = now.saturating_add(u64::from(SKSM_POLL_MS) * 1_000_000);
                        next = Some(next.map_or(t, |n| n.min(t)));
                        continue;
                    }
                    match self.check_sksm_head(&mut slots, i, now, facts) {
                        SksmHead::Idle => {}
                        SksmHead::Next(t) => next = Some(next.map_or(t, |n| n.min(t))),
                        SksmHead::TimedOut(t) => {
                            timed_out = Some(t);
                            break;
                        }
                    }
                    continue;
                }
                let Some(e) = slots[i].as_mut() else {
                    continue;
                };
                let Some(mut w) = e.watch.clone() else {
                    continue;
                };
                if w.tiling_stamp_cpu != 0 {
                    // SAFETY: a watched tiling stamp cell lives as long as the registration.
                    let t = unsafe { Self::read_stamp_word(w.tiling_stamp_cpu as *mut u8) };
                    if t != e.tiling_seen {
                        e.tiling_seen = t;
                        e.slot.note_progress(now);
                    }
                }
                let Some(since) = e.slot.progress_since() else {
                    continue;
                };
                if e.slot.head_long() {
                    w.timeout_ms = classic_long_deadline_ms(w.timeout_ms);
                }
                let deadline = since.saturating_add(u64::from(w.timeout_ms) * 1_000_000);
                if now > deadline {
                    stalled = Some((w, e.asid, e.slot.in_flight()));
                    break;
                }
                next = Some(next.map_or(deadline, |n| n.min(deadline)));
            }
            if let Some(t) = timed_out.as_mut() {
                Self::fail_sksm_vm(&slots, t);
            }
        }
        /* A closed context's kill held while this work ran may go now. */
        self.post_held_kills();
        let w =
            self.progress_watchdog.load(Ordering::Acquire) as usize as *mut shim::DelayedWorkCtx;
        if let Some(t) = timed_out {
            self.report_sksm_timeout(&t);
            /* The other queues' heads are looked at again at once. */
            shim::delayed_work_arm(w, 1);
            return;
        }
        if let Some((watch, asid, in_flight)) = stalled {
            /* A recovery firmware started settles the work itself (stock answers it instead,
             * g16/recovery.rs:214-224): look again once it is done. */
            if self.is_classic_recovering() {
                shim::delayed_work_arm(w, watch.timeout_ms.max(1));
                return;
            }
            if self.classic_recovery_phase() != 0 {
                /* Firmware began a recovery no event reported yet: answer it now (stock's
                 * `recovery_pending` reads the phase word too, g16/recovery.rs:166-170). */
                let rw = self.classic_recovery_work.load(Ordering::Acquire) as usize
                    as *mut shim::WorkCtx;
                let _ = shim::work_queue(rw);
                shim::delayed_work_arm(w, watch.timeout_ms.max(1));
                return;
            }
            if !self.raw_dev.is_null() {
                // SAFETY: `raw_dev` is live for `Firmware` lifetime.
                let dev: &kernel::device::Device =
                    unsafe { kernel::device::Device::from_raw(self.raw_dev) };
                let what = if watch.tiling_stamp_cpu != 0 {
                    "render pair"
                } else {
                    "compute pipe"
                };
                dev_warn!(
                    dev,
                    "{} GPU {} {} command has no completion-stamp progress for {} ms (asid {}, {} in flight); execution may still be active\n",
                    self.spec.name,
                    what,
                    watch.unit,
                    watch.timeout_ms,
                    asid,
                    in_flight,
                );
            }
            self.fail_stop_with(
                ETIMEDOUT,
                "administrative command deadline exceeded without firmware recovery; retaining owners and fail-stop (not proof of quiescence)",
            );
            return;
        }
        if let Some(deadline) = next {
            let ms = deadline.saturating_sub(now).div_ceil(1_000_000).max(1);
            shim::delayed_work_arm(w, u32::try_from(ms).unwrap_or(u32::MAX));
        }
    }

    /// One poll of stock G17's watchdog over the oldest pending command of SKSM slot `i`, as
    /// `false_timeout` decides at a scheduler job's expiry (g17/job.rs:612-660). The job
    /// expires [`SKSM_POLL_MS`] after it reached the head of its queue (when the command ahead
    /// of it retired, `StampSlot::progress_since`) and every poll after that. At an expiry it
    /// is renewed, in this order:
    /// - while within its queue's allowance (`Allowance::renew`, g17/timeout.rs:100-107); a
    ///   poll beyond the default allowance counts as a shared renewal (`count_allowance_poll`,
    ///   g17/timeout.rs:205-211);
    /// - while the GPU is shared, at most [`SKSM_SHARED_RENEWALS`] times (`renew_shared`,
    ///   g17/timeout.rs:193-201): on G17P while any command retired within
    ///   [`SKSM_LIVENESS_NS`] (`retiring`); on M5 only while a command published after it
    ///   retired within that time (`overtaken`, g17/timeout.rs:173-187;
    ///   `Backend::renews_shared`, g17/runtime/backend.rs:850-858);
    /// - behind another VM's older pending command (`blocker`, `decide`, g17/timeout.rs:
    ///   333-385): excused while that one is inside its own longer allowance, at most
    ///   [`SKSM_EXCUSE_LIMIT`] polls, and else deferred, at most [`SKSM_MAX_RENEWALS`] polls.
    ///   Past both, stock spares it (fails it with ENODATA, its VM kept); drm/aurora keeps it
    ///   waiting instead, as that blocker's own watchdog settles it.
    ///
    /// Otherwise its own VM's work timed out. A long job, one that traces rays or builds
    /// acceleration structures or comes in the same KICK as one (`StampSlot::set_ray`), first
    /// gets stock's four execution renewals past its allowance (`renew_execution`,
    /// g17/timeout.rs:151-157), and on G17P another queue's long compute job beside it counts as
    /// sharing (`long_job_beside`, g17/runtime/backend.rs:861-869).
    fn check_sksm_head(
        &self,
        slots: &mut [Option<SlotEntry>; MAX_QIDS as usize],
        i: usize,
        now: u64,
        facts: RetireFacts,
    ) -> SksmHead {
        const NS_PER_MS: u64 = 1_000_000;
        let poll_ns = u64::from(SKSM_POLL_MS) * NS_PER_MS;
        let live = |at: u64| at != 0 && now.saturating_sub(at) < SKSM_LIVENESS_NS;
        let Some(e) = slots[i].as_ref() else {
            return SksmHead::Idle;
        };
        let Some(since) = e.slot.progress_since() else {
            if let Some(e) = slots[i].as_mut() {
                e.head = HeadWatch::default();
            }
            return SksmHead::Idle;
        };
        let mut head = if e.head.since == since {
            e.head
        } else {
            sksm_head_watch(since, e.slot.take_head_carry(), poll_ns)
        };
        let decided = if now < head.next_expiry {
            None
        } else {
            let own = e.slot.head_published().unwrap_or(0);
            let asid = e.asid;
            let allowance = sksm_allowance_ms(e.slot.allowance_ms());
            let at_head = now.saturating_sub(head.origin);
            let long = e.slot.head_long();
            /* G17P: other work retiring, or another queue's long compute job running beside this
             * long job, though neither retires until it ends (`long_job_beside`,
             * g17/runtime/backend.rs:861-869). */
            let shared = if self.spec.is_m5_family() {
                own != 0 && facts.newest > own && live(facts.newest_at)
            } else {
                live(facts.retired_at)
                    || (long
                        && slots.iter().enumerate().any(|(j, o)| {
                            j != i
                                && o.as_ref().is_some_and(|o| {
                                    o.watch
                                        .as_ref()
                                        .is_some_and(|w| w.sksm.as_ref().is_some_and(|w| !w.render))
                                        && o.slot.head_long()
                                })
                        }))
            };
            /* Another VM's oldest command published before this one, still pending; `true`
             * while it is inside its own longer allowance. */
            let blocker = slots
                .iter()
                .enumerate()
                .filter(|&(j, _)| j != i)
                .filter_map(|(_, o)| o.as_ref())
                .filter(|o| o.asid != asid && o.watch.as_ref().is_some_and(|w| w.sksm.is_some()))
                .filter_map(|o| Some((o.slot.head_published()?, o)))
                .filter(|&(published, _)| published < own)
                .min_by_key(|&(published, _)| published)
                .map(|(_, o)| {
                    let a = sksm_allowance_ms(o.slot.allowance_ms());
                    let inside = a > SKSM_DEFAULT_ALLOWANCE_MS
                        && o.slot
                            .progress_since()
                            .is_some_and(|s| now.saturating_sub(s) < u64::from(a) * NS_PER_MS);
                    (o.asid, inside)
                });
            let at_head_ms = at_head / NS_PER_MS;
            let renewal = sksm_renewal(
                &mut head,
                at_head_ms,
                allowance,
                long,
                shared,
                blocker.map(|(_, inside)| inside),
            );
            if let Some(why) = renewal {
                head.next_expiry = now.saturating_add(poll_ns);
                e.slot.set_head_watch(head.account());
                if why != Renewal::Allowance {
                    let render = e
                        .watch
                        .as_ref()
                        .and_then(|w| w.sksm.as_ref())
                        .is_some_and(|w| w.render);
                    self.log_sksm_renewal(
                        why,
                        render,
                        asid,
                        i,
                        at_head_ms,
                        allowance,
                        &head,
                        blocker.map(|(b, _)| b),
                    );
                }
                None
            } else {
                let w = e.watch.as_ref().and_then(|w| w.sksm.as_ref());
                Some(SksmTimeout {
                    asid,
                    ev: i as u32,
                    render: w.is_some_and(|w| w.render),
                    kill_ctx: w.and_then(|w| w.kill_ctx.clone()),
                    at_head_ms,
                    allowance_ms: allowance,
                    shared: head.shared,
                    deferrals: head.deferrals,
                    excused: head.excused,
                    failed_commands: 0,
                })
            }
        };
        if let Some(e) = slots[i].as_mut() {
            e.head = head;
        }
        match decided {
            Some(t) => SksmHead::TimedOut(t),
            None => SksmHead::Next(head.next_expiry),
        }
    }

    /// The VM whose command timed out fails, and only it: its status page says so (the client
    /// sees a lost device and every later KICK of it fails), and every pending command of each
    /// of its SKSM queues ends with ETIMEDOUT, as stock fails the queue that timed out and then
    /// the whole VM (`timeout_compute` and `fail_vm`, g17/runtime/compute_control.rs:135-170,
    /// g17/runtime/backend.rs:701-726; `Queue::timeout` and `quarantine`,
    /// g17/queue/compute.rs:2857-2884, 1384-1433; `timeout_render`,
    /// g17/runtime/render/settle.rs:13-31). Their QoS owners stay in the table until firmware
    /// retires them, as stock completes a timed-out command's only then
    /// (`StampSlot::time_out_all`). On G17P each of its queues is then closed for its client,
    /// which still holds it, as stock closes a failed VM's (`close_failed_owners`,
    /// g17/runtime/compute_exit.rs:489-501; `Queue::close_for_open_client`); elsewhere the
    /// queues and what firmware may still use stay as they are until their owner closes them.
    /// Runs under `slots`.
    fn fail_sksm_vm(slots: &[Option<SlotEntry>; MAX_QIDS as usize], t: &mut SksmTimeout) {
        let mut marked = false;
        for o in slots.iter().flatten() {
            if o.asid != t.asid || !o.watch.as_ref().is_some_and(|w| w.sksm.is_some()) {
                continue;
            }
            if !marked {
                o.slot.note_fault_errno_hardirq(
                    kernel::uapi::drm_aurora_vm_status_code_DRM_AURORA_VM_STATUS_FAULT,
                    ETIMEDOUT.to_errno(),
                );
                marked = true;
            }
            t.failed_commands += o.slot.in_flight();
            /* Firmware still holds them: their QoS owners stay until it retires them. */
            o.slot.time_out_all(ETIMEDOUT);
            o.slot.kick_worker();
        }
    }

    /// Say why the watchdog renewed a command past its allowance, at each such expiry, so that a
    /// hang's timeline shows in the log up to its `watchdog gave up` line.
    #[allow(clippy::too_many_arguments)]
    fn log_sksm_renewal(
        &self,
        why: Renewal,
        render: bool,
        asid: u32,
        qid: usize,
        at_head_ms: u64,
        allowance_ms: u32,
        head: &HeadWatch,
        blocker: Option<u32>,
    ) {
        if self.raw_dev.is_null() {
            return;
        }
        // SAFETY: `raw_dev` is live for `Firmware` lifetime.
        let dev: &kernel::device::Device =
            unsafe { kernel::device::Device::from_raw(self.raw_dev) };
        let reason = match why {
            Renewal::Allowance => "inside its allowance",
            Renewal::Execution => "it traces rays or builds acceleration structures",
            Renewal::Replayed => "a restart published it again; its renewals are kept",
            Renewal::Shared => "the GPU is shared",
            Renewal::Excused => "behind another VM's older command inside that one's allowance",
            Renewal::Deferred => "behind another VM's older command",
            Renewal::Waiting => {
                "behind another VM's older command, past its deferrals; that one's watchdog settles it"
            }
        };
        dev_info!(
            dev,
            "watchdog renewed a {} command of asid {} (QID {}): {} (blocker asid {}); at the head {} ms, allowance {} ms, sharing renewals {}/{}, deferrals {}/{}, excused {}/{}\n",
            if render { "render" } else { "compute" },
            asid,
            qid,
            reason,
            blocker.map_or(-1, i64::from),
            at_head_ms,
            allowance_ms,
            head.shared,
            SKSM_SHARED_RENEWALS,
            head.deferrals,
            SKSM_MAX_RENEWALS,
            head.excused,
            SKSM_EXCUSE_LIMIT,
        );
    }

    /// Say why the watchdog failed a VM's work (stock `gave_up`, g17/runtime/backend.rs:
    /// 834-847, and `report_failure`, g17/status.rs:200-240). On M5 a compute command that does
    /// not terminate would keep running, and keep its queue, until its owner closed it: kill its
    /// context now through the ContextKill the queue's teardown sends (`sksm_context_kill`),
    /// as stock kills an open timed-out compute queue's context (`open_timeout_kill`,
    /// g17/queue/compute/exit.rs:162-197; g17/runtime/compute_exit.rs:295-316). The teardown
    /// takes that kill over (`StampSlot::watchdog_kill`), and the quarantine reclaim waits for
    /// its acknowledgement as for any other.
    fn report_sksm_timeout(&self, t: &SksmTimeout) {
        let dev = (!self.raw_dev.is_null()).then(|| {
            // SAFETY: `raw_dev` is live for `Firmware` lifetime.
            unsafe { kernel::device::Device::from_raw(self.raw_dev) }
        });
        let dev: Option<&kernel::device::Device> = dev;
        if let Some(dev) = dev {
            dev_warn!(
                dev,
                "watchdog gave up on a {} command of asid {} (QID {}): at the head {} ms, allowance {} ms, sharing renewals {}/{}, deferrals {}/{}, excused {}/{}\n",
                if t.render { "render" } else { "compute" },
                t.asid,
                t.ev,
                t.at_head_ms,
                t.allowance_ms,
                t.shared,
                SKSM_SHARED_RENEWALS,
                t.deferrals,
                SKSM_MAX_RENEWALS,
                t.excused,
                SKSM_EXCUSE_LIMIT,
            );
            dev_warn!(
                dev,
                "GPU work of a client failed (ETIMEDOUT, asid {}, {} commands in flight); the client sees a lost device\n",
                t.asid,
                t.failed_commands,
            );
        }
        let Some(ref ctx) = t.kill_ctx else {
            return;
        };
        let cookie = SKSM_WATCHDOG_KILL | (u64::from(t.ev) + 1) | (t.at_head_ms << 8);
        let Some(killed) = ctx.watchdog_kill(cookie) else {
            return;
        };
        if let Some(dev) = dev {
            dev_warn!(
                dev,
                "ContextKill of the timed-out compute context of QID {} (cookie {:#x}): {}\n",
                t.ev,
                cookie,
                if killed {
                    "posted"
                } else {
                    "not consumed, left to the queue's teardown"
                },
            );
        }
    }

    /// The error a KICK ends with once the GPU is not healthy: ENODEV while the device goes
    /// away (`shutdown`), EIO after a fail-stop or a firmware crash, as stock's enqueue fails a
    /// job once its device failed (g16/engine.rs:1151-1154).
    pub(crate) fn stopped_error(&self) -> Error {
        if self.shutdown_done.load(Ordering::Acquire) {
            ENODEV
        } else {
            EIO
        }
    }

    #[inline]
    pub(crate) fn is_healthy(&self) -> bool {
        self.healthy.load(Ordering::Acquire) && self.crashed.load(Ordering::Acquire) == 0
    }

    /// Firmware can no longer run anything: it crashed, or `shutdown` stopped its CPUs. Unhealthy
    /// alone is not stopped: a recovery that timed out leaves the ASC running, and what it may
    /// still use stays allocated (stock fail-stop "retains published owners", g16/recovery.rs:9).
    #[inline]
    pub(crate) fn stopped(&self) -> bool {
        self.crashed.load(Ordering::Acquire) != 0 || self.halted.load(Ordering::Acquire)
    }

    #[inline]
    pub(crate) fn compute_ti_spill_launch(&self) -> bool {
        self.profile.compute_ti_spill_launch
    }

    pub(crate) fn fw_version(&self) -> (u32, u32, u32) {
        (self.profile.major, self.profile.minor, self.profile.patch)
    }

    #[inline]
    pub(crate) fn reset_generation(&self) -> u64 {
        self.reset_gen.load(Ordering::Acquire)
    }

    pub(crate) fn sleep_epoch(&self) -> u64 {
        self.sleep_epoch.load(Ordering::Acquire)
    }

    /// Stop using firmware that broke its protocol (stock `fail_stop`, g16/poll.rs:232-235): no
    /// new work, every fence ends with EIO and every VM reads lost, while everything firmware
    /// may still use stays allocated until it stops (`stopped`). Any context.
    pub(crate) fn fail_stop(&self, why: &str) {
        self.fail_stop_with(EIO, why);
    }

    /// Stop the GPU for good, in any context: log why, drop a Classic p-state ceiling to S1,
    /// end every pending fence with `err` and mark every VM lost (so every later KICK, wait and
    /// VM operation fails at once), and send the DRM wedged uevent. Stock's fail-stop does the
    /// same, in this order of log lines (`fail_stop`, `floor_power`, `fail_flights`,
    /// `fail_all_vms`, g16/recovery.rs:302-386; "GPU unusable until reboot", g16/mod.rs:618-631;
    /// `notify_wedged`, g16/poll.rs:519-530).
    pub(crate) fn fail_stop_with(&self, err: Error, why: &str) {
        if !self.healthy.swap(false, Ordering::AcqRel) {
            return;
        }
        self.sleep_paused.store(false, Ordering::Release);
        self.progress.notify();
        let dev: Option<&kernel::device::Device> = (!self.raw_dev.is_null()).then(|| {
            // SAFETY: `raw_dev` is live for `Firmware` lifetime.
            unsafe { kernel::device::Device::from_raw(self.raw_dev) }
        });
        if let Some(dev) = dev {
            dev_err!(dev, "{}\n", why);
        }
        if self.spec.is_classic() {
            self.floor_classic_power(err);
        } else if self.spec.is_m5_family() {
            shim::delayed_work_mod(self.m5_thermal_work(), 0);
        }
        self.fail_all_slots(err, true);
        if let Some(dev) = dev {
            dev_err!(dev, "fail-stop ({:?}); GPU unusable until reboot\n", err);
        }
        let w = self.wedged_work.load(Ordering::Acquire) as usize as *mut shim::WorkCtx;
        let _ = shim::work_queue(w);
    }

    /// A failed device must not stay at its last performance request (stock `floor_power`,
    /// g16/recovery.rs:317-370): stop the p-state governor, write S1 to the Classic Globals
    /// p-state selectors, and log the one fail-stop summary. Nothing firmware-owned is touched.
    fn floor_classic_power(&self, err: Error) {
        let globals = self.classic_globals_cpu.load(Ordering::Acquire) as usize as *mut u8;
        /* No service raises it again (`classic_power_service` returns while not ready). */
        let before = {
            let mut p = self.classic_power.lock();
            p.ready = false;
            p.effective
        };
        let mut written = 0usize;
        if !globals.is_null() {
            // SAFETY: the Globals stay allocated as long as `Firmware` (`init_store`); the
            // selectors lie in their first 0x100 bytes (`boot_classic` step 6 checked the size).
            unsafe {
                for off in CLASSIC_PSTATE_SELECTORS {
                    core::ptr::write_volatile(
                        globals.add(off).cast::<u32>(),
                        CLASSIC_FLOOR_SELECTOR.to_le(),
                    );
                    written += 1;
                }
                shim::clean_range(globals.add(0x80), 64);
            }
        }
        if !self.raw_dev.is_null() {
            // SAFETY: `raw_dev` is live for `Firmware` lifetime.
            let dev: &kernel::device::Device =
                unsafe { kernel::device::Device::from_raw(self.raw_dev) };
            let outcome = if written == CLASSIC_PSTATE_SELECTORS.len() {
                "S1"
            } else {
                "unchanged (Globals unwritable)"
            };
            dev_err!(
                dev,
                "fail-stop ({:?}): host p-state S{} -> {} ({}/{} selectors written)\n",
                err,
                before,
                outcome,
                written,
                CLASSIC_PSTATE_SELECTORS.len(),
            );
        }
    }

    /// The DRM wedged uevent of a fail-stop (`report_wedged_work_cb`), in task context, outside
    /// fence signalling and driver locks (stock `notify_wedged`, g16/poll.rs:519-530).
    fn report_wedged(&self) {
        let target = self.wedge_target.lock().clone();
        let Some(ddev) = target else {
            return;
        };
        if let Err(e) = ddev.report_wedged() {
            if !self.raw_dev.is_null() {
                // SAFETY: `raw_dev` is live for `Firmware` lifetime.
                let dev: &kernel::device::Device =
                    unsafe { kernel::device::Device::from_raw(self.raw_dev) };
                dev_warn!(dev, "could not deliver the wedged uevent ({:?})\n", e);
            }
        }
    }

    /// The registered DRM device, for the wedged uevent of a fail-stop; `shutdown` drops it.
    pub(crate) fn set_wedge_target(&self, ddev: ARef<crate::driver::AuroraDrmDevice>) {
        *self.wedge_target.lock() = Some(ddev);
    }

    /// End every registered slot's pending fences with `err` (EIO also marks every VM lost).
    /// Each slot is acted on under `slots`, as the recovery loop does: once `finish_slot` took it
    /// out, nothing here writes through its VM status page, which may be unmapped right after.
    pub(crate) fn abort_all_slots(&self, err: Error) {
        self.fail_all_slots(err, err == EIO);
    }

    /// `abort_all_slots`, marking every VM lost when `lost`. A fail-stop also says once per VM
    /// whose work it ended that its client sees a lost device (stock `report_failure`,
    /// g17/status.rs:200-240, for each failed flight's VM, g16/recovery.rs:372-386).
    fn fail_all_slots(&self, err: Error, lost: bool) {
        let mut told = 0u64;
        for i in 0..(MAX_QIDS as usize) {
            let slots = self.slots.lock();
            if let Some(ent) = slots[i].as_ref() {
                let in_flight = ent.slot.in_flight();
                if lost {
                    ent.slot.note_fault_hardirq(
                        kernel::uapi::drm_aurora_vm_status_code_DRM_AURORA_VM_STATUS_LOST,
                    );
                    if in_flight != 0 && told & (1u64 << (ent.asid & 63)) == 0 {
                        told |= 1u64 << (ent.asid & 63);
                        if !self.raw_dev.is_null() {
                            // SAFETY: `raw_dev` is live for `Firmware` lifetime.
                            let dev: &kernel::device::Device =
                                unsafe { kernel::device::Device::from_raw(self.raw_dev) };
                            dev_warn!(
                                dev,
                                "GPU work of a client failed ({:?}, asid {}, {} commands in flight on event {}); the client sees a lost device\n",
                                err,
                                ent.asid,
                                in_flight,
                                i,
                            );
                        }
                    }
                }
                ent.slot.abort_all(err);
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

    /// Acquire an open-client admission guard for `AuroraFile::open`. Refuses with `EBUSY`
    /// whenever a Stage A deep-sleep controlled restart is armed, in flight, or failed-pinned.
    pub(crate) fn try_open_client(self: &Arc<Self>) -> Result<ClientOpenGuard> {
        let g = self.stage_a.lock();
        if !g.allows_open() {
            return Err(EBUSY);
        }
        self.open_files.fetch_add(1, Ordering::AcqRel);
        drop(g);
        Ok(ClientOpenGuard(self.clone()))
    }

    // Classic captures its fabric before RTKit starts. Check live peers only after boot.
    fn stage_a_mmio_supported(&self) -> bool {
        let asc = if self.asc_base.is_null() { 0 } else { self.asc_size };
        let sgx = if self.sgx_base.is_null() { 0 } else { self.sgx_size };
        cfg!(CONFIG_APPLE_SOC_SLEEP)
            && crate::sleep::supported(self.spec)
            && crate::sleep::mmio_supported(self.spec, asc, sgx)
    }

    fn stage_a_supported(&self) -> bool {
        self.stage_a_mmio_supported()
            && shim::stage_a_supported(
                self.raw_dev,
                self.spec.is_classic(),
                crate::sleep::STOP_ORDER.map(|role| self.sleep_peer(role)),
            )
    }

    pub(crate) fn stage_a_available(&self) -> bool {
        self.stage_a_supported() && self.stage_a.lock().can_restart(self.spec)
    }

    /// Snapshot every active-client, VM, kick, quarantine, leak, and recovery counter.
    pub(crate) fn stage_a_quiescence(&self) -> crate::sleep::StageAQuiescence {
        let q_classic_comp = self
            .quarantined_classic_comp
            .lock()
            .iter()
            .filter(|e| e.is_some())
            .count() as u32;
        let q_classic_render = self
            .quarantined_classic_render
            .lock()
            .iter()
            .filter(|e| e.is_some())
            .count() as u32;
        let q_sksm_comp = self
            .quarantined_sksm_comp
            .lock()
            .iter()
            .filter(|e| e.is_some())
            .count() as u32;
        let q_sksm_render = self
            .quarantined_sksm_render
            .lock()
            .iter()
            .filter(|e| e.is_some())
            .count() as u32;
        let held_kills = self.held_kills.lock().len() as u32;
        crate::sleep::StageAQuiescence {
            open_files: self.open_files.load(Ordering::Acquire),
            live_vms: self.uat.live_vms(),
            active_kicks: self.kick_in_flight.load(Ordering::Acquire),
            quarantined_classic_comp: q_classic_comp,
            quarantined_classic_render: q_classic_render,
            quarantined_sksm_comp: q_sksm_comp,
            quarantined_sksm_render: q_sksm_render,
            held_kills,
            address_space_leaked: self.uat.address_space_leaked(),
            recovery_active: self.is_classic_recovering(),
            healthy: self.is_healthy(),
            stopped: self.stopped(),
        }
    }

    /// Arm a one-shot Stage A restart across the next genuine deep sleep.
    pub(crate) fn stage_a_arm(&self) -> Result<u64> {
        let mut g = self.stage_a.lock();
        let q = self.stage_a_quiescence();
        let supported = self.stage_a_supported() && g.can_restart(self.spec);
        g.arm(supported, q, shim::sleep_resume_count())
    }

    /// Cancel an armed Stage A restart before `.prepare` begins.
    pub(crate) fn stage_a_cancel(&self) -> Result {
        self.stage_a.lock().cancel()
    }

    /// Snapshot Stage A status for sysfs readout.
    pub(crate) fn stage_a_status(
        &self,
    ) -> (
        &'static str,
        u64,
        u64,
        u64,
        crate::sleep::StageAQuiescence,
        &'static str,
    ) {
        let g = self.stage_a.lock();
        let q = self.stage_a_quiescence();
        (
            g.state_name(),
            g.restart_count(),
            g.epoch(),
            shim::sleep_resume_count(),
            q,
            g.last_outcome(),
        )
    }

    /// Whether the GPU genpd must stay held across `suspend_noirq`.
    pub(crate) fn stage_a_holds_genpd_noirq(&self) -> bool {
        let via_fw = shim::pm_suspend_via_firmware();
        self.stage_a.lock().holds_genpd_noirq(via_fw)
    }

    fn sleep_peer(&self, role: crate::sleep::Asc) -> shim::SleepPeer {
        let (rtk, mbox) = match role {
            crate::sleep::Asc::Gfx => (&self.rtk_pri, self.mbox_pri),
            crate::sleep::Asc::Gfx1 => (&self.rtk_sec, self.mbox_sec),
        };
        shim::SleepPeer {
            rtk: rtk.load(Ordering::Acquire) as usize as *mut bindings::apple_rtkit,
            mbox,
        }
    }

    fn stage_a_register_stop(&self, allow_live: bool) -> Result<*mut c_void> {
        if !self.stage_a_mmio_supported() {
            return Err(ENODEV);
        }
        let peers = crate::sleep::STOP_ORDER.map(|role| self.sleep_peer(role));
        let null = core::ptr::null_mut();
        if self.spec.is_classic() {
            if self.any_work_in_flight() || self.kick_in_flight.load(Ordering::Acquire) != 0 {
                return Err(EBUSY);
            }
            return shim::sleep_commit_prepare(self.raw_dev, peers, null, null);
        }

        // Workers are joined and admission is closed. No queued reply may name a
        // queue record from the old session after its backing has been released.
        let ack = self.channel_acks.lock();
        let pending = ack.head != ack.tail || ack.overflow.iter().any(|&v| v != 0);
        drop(ack);
        let tvb = self.sksm_tvb_queue.lock();
        let pending = pending || tvb.head != tvb.tail;
        drop(tvb);
        if pending || self.any_work_in_flight() {
            return Err(EBUSY);
        }
        let store = self.init_store.lock();
        let data = &store.as_ref().ok_or(ENODEV)?.data;
        // SAFETY: the HAL200 private cluster contains the recovery word and both
        // device-lifetime event states. Neither event consumer runs while parked.
        unsafe {
            let phase = data.priv_cluster.cpu.add(G17P_RECOVERY_PHASE_OFF).cast::<u32>();
            if core::ptr::read_volatile(phase) != 0 {
                return Err(EBUSY);
            }
            for st in [data.event_state, data.sec_event_state] {
                if st.is_null()
                    || core::ptr::read_volatile(&raw const (*st).consumer)
                        != core::ptr::read_volatile(&raw const (*st).producer)
                {
                    return Err(EBUSY);
                }
            }
        }
        let primary = data.pri_ctrl_state;
        let secondary = data.sec_ctrl_state;
        drop(store);
        let tx = self.sksm_tx.lock();
        if tx.work_reserved != [0; 12] {
            return Err(EBUSY);
        }
        // As in G17 sleep_quiet, both DevCtl cursors must have caught up. The
        // control fence alone only witnesses the first one.
        let work = tx.work_states.iter().copied().zip(tx.work_prod);
        // GFX1 only receives its opening record.
        let control = [(primary, tx.devctl_prod), (secondary, 1)];
        for (st, prod) in Iterator::chain(control.into_iter(), work) {
            if st.is_null() {
                return Err(ENODEV);
            }
            // SAFETY: init_store owns these WC states throughout the warm session.
            let (cons, done, published) = unsafe {
                (
                    u32::from_le(core::ptr::read_volatile(&raw const (*st).consumer)),
                    u32::from_le(core::ptr::read_volatile(&raw const (*st).completion)),
                    u32::from_le(core::ptr::read_volatile(&raw const (*st).producer)),
                )
            };
            if cons != published || done != published || published != prod {
                return Err(EBUSY);
            }
        }
        drop(tx);
        let q = self.stage_a_quiescence();
        if !(if allow_live {
            q.is_quiescent_live()
        } else {
            q.is_quiescent()
        }) {
            return Err(EBUSY);
        }
        // SAFETY: both bridge words and the lower gating offset are inside the
        // bound SGX mapping, which stays pinned until after commit_finish.
        let (bridge, gating) = unsafe {
            (
                self.sgx_base.add(regs::SGX_G17_BRIDGE_CTRL_0),
                self.sgx_base.add(regs::SGX_G17_GATING_CTRL),
            )
        };
        shim::sleep_commit_prepare(self.raw_dev, peers, bridge, gating)
    }

    fn stage_a_pause_sksm(&self) {
        self.sksm_parked.store(true, Ordering::Release);
        // Join an event consumer that passed the gate before we closed it.
        drop(self.event_lock.lock());
        for work in [&self.event_pass_work, &self.sksm_event_work, &self.feed_work] {
            shim::work_disable(work.load(Ordering::Acquire) as usize as *mut _);
        }
        let fq = self.feed_qos.load(Ordering::Acquire) as usize as *mut shim::FeedQosCtx;
        let _ = shim::feed_qos_apply(fq, false);
        self.feed_applied.store(false, Ordering::Relaxed);
        // The shared recovery worker can be queued by the last RESTART event.
        // Flush it before checking the firmware's recovery phase and ring cursors.
        shim::work_flush(self.classic_recovery_work.load(Ordering::Acquire) as usize as *mut _);
        shim::hrtimer_cancel(self.stamp_rescan());
        shim::delayed_work_cancel(self.channel_ack_work());
        shim::delayed_work_cancel(self.sksm_scrub_work());
        shim::delayed_work_cancel(self.sksm_shrink_work());
        self.stop_m5_thermal();
        let ctx = self.clpc_ctx.lock().clone();
        if let Some(ctx) = ctx {
            shim::clpc_set_effort(ctx.raw(), core::ptr::null_mut());
        }
    }

    fn stage_a_resume_workers(&self) {
        if self.spec.is_classic() {
            shim::work_enable(self.feed_work.load(Ordering::Acquire) as usize as *mut _);
            self.classic_power_service(false);
            shim::delayed_work_arm(self.classic_scrub_work(), 1);
            return;
        }
        self.restore_clpc_effort();
        for work in [&self.feed_work, &self.sksm_event_work, &self.event_pass_work] {
            shim::work_enable(work.load(Ordering::Acquire) as usize as *mut _);
        }
        self.sksm_parked.store(false, Ordering::Release);
        // Recover notifications masked while parked, including the pre-commit abort path.
        self.request_event_pass();
        shim::work_queue(self.sksm_event_work.load(Ordering::Acquire) as usize as *mut _);
        self.arm_sksm_scrub();
        self.arm_sksm_idle_shrink(Delta::from_millis(1));
    }

    /// RTKit retains InitData, DevCtl and both event consumers. Keep their backing and
    /// cursors pinned, but tear down the work bundle and both completion views while off.
    /// Rebuild the exact PTEs at the same addresses before either ASC can run again.
    fn stage_a_sksm_rings(&self, restore: bool) -> Result {
        let store = self.init_store.lock();
        let owned = store.as_ref().ok_or(ENODEV)?;
        let rings = [
            owned._comp_ring0.as_ref().ok_or(ENODEV)?,
            owned._comp_ring1.as_ref().ok_or(ENODEV)?,
        ];
        if rings.map(|r| r.lower_va) != initdata::LOW_COMPLETION_RINGS {
            return Err(EIO);
        }
        let (bundle, completion) = sksm_ring_ptes(self.spec);
        let upper = [
            (&owned._bundle, bundle),
            (rings[0], completion),
            (rings[1], completion),
        ];
        let unmap = || {
            self.uat.unmap_lower_fw_ranges(&rings.map(|r| (r.lower_va, r.size as u64)));
            for (obj, _) in upper {
                self.uat.unmap_kernel_fw_range(
                    obj.gpu_va.wrapping_sub(self.spec.ttb1_base),
                    obj.size as u64,
                );
            }
            self.uat.sync_and_mirror();
        };
        if !restore {
            unmap();
            return Ok(());
        }
        // PublishedRoots is already adopted. Cold adoption would clear live L1 entries.
        for (obj, attrs) in upper {
            let va = obj.gpu_va.wrapping_sub(self.spec.ttb1_base);
            self.uat
                .map_kernel_fw_pages(va, &obj.pages, attrs)
                .inspect_err(|_| unmap())?;
        }
        for ring in rings {
            self.uat
                .map_lower_fw_pages(ring.lower_va, &ring.pages, PTE_GPU_SHARED_RW)
                .inspect_err(|_| unmap())?;
        }
        self.uat.sync_and_mirror();
        Ok(())
    }

    /// Only after both RUN bits cleared and ps_gfx reached OFF. Settle the mailbox
    /// runtime-PM references without a second register access to the unpowered ASCs.
    fn stage_a_park_sksm(&self, allow_live: bool) -> Result {
        for mbox in [self.mbox_sec, self.mbox_pri] {
            // SAFETY: the provider owns this live mailbox and commit stopped its CPU.
            to_result(unsafe { bindings::apple_mbox_ascwrap_v6_cpu_stopped(mbox.cast()) })?;
        }
        // Idle graphs still own their current QueueRecords, contexts and descriptors.
        // Drop them before draining the retention vector, including parked killed pages.
        self.sksm_comp_graphs.lock().clear();
        self.sksm_render_graphs.lock().graphs.clear();
        self.killed_sched_pages.lock().pages.clear();
        if !allow_live && !self.pool.all_cached_retained() {
            return Err(EBUSY);
        }
        self.stage_a_sksm_rings(false)
    }

    fn stage_a_warm_restart_sksm(&self, saved: u32) -> Result {
        use crate::sleep::WakeStep;

        if !self.stage_a_supported() || !self.is_healthy() || self.stopped() {
            return Err(ENODEV);
        }
        // Shutdown drains RTKit users before freeing either peer.
        let _guard = self.acquire_rtk_pri().ok_or(ENODEV)?;
        let peers = crate::sleep::STOP_ORDER.map(|role| self.sleep_peer(role));
        if peers.iter().any(|peer| peer.rtk.is_null()) {
            return Err(ENODEV);
        }
        let peer_for = |role| match role {
            crate::sleep::Asc::Gfx => peers[0],
            crate::sleep::Asc::Gfx1 => peers[1],
        };
        crate::sleep::wake_g17p(|step| {
            match step {
                WakeStep::Raise => shim::sleep_power_raise(self.raw_dev, saved)?,
                WakeStep::Bridge => {
                    self.sksm_preboot_hw_setup();
                    for off in [regs::SGX_G17_BRIDGE_CTRL_0, regs::SGX_G17_BRIDGE_CTRL_1] {
                        // SAFETY: stage_a_register_stop checked both SGX offsets.
                        if unsafe { bindings::readl(self.sgx_base.add(off).cast()) } & 1 == 0 {
                            return Err(EIO);
                        }
                    }
                }
                WakeStep::Auto => shim::sleep_power_auto_on(self.raw_dev, saved)?,
                WakeStep::Pmp => shim::g17_pmp_restore(self.raw_dev)?,
                WakeStep::Gating => self.sksm_postboot_hw_setup(),
                WakeStep::Rings => self.stage_a_sksm_rings(true)?,
                WakeStep::Restart(role) => {
                    let peer = peer_for(role);
                    // SAFETY: both RTKit handles are pinned from probe. Warm HELLO retains
                    // the endpoints and InitData, so never send a second cold initialization.
                    to_result(unsafe { bindings::apple_rtkit_warm_restart(peer.rtk) })?;
                    shim::mbox_start_cpu(peer.mbox)?;
                    // SAFETY: the corresponding mailbox has asserted RUN.
                    to_result(unsafe { bindings::apple_rtkit_boot(peer.rtk) })?;
                }
                WakeStep::PowerOnDone(role) => {
                    // SAFETY: both live peers completed HELLO with their doorbell endpoints.
                    to_result(unsafe {
                        bindings::apple_rtkit_send_message(
                            peer_for(role).rtk,
                            regs::EP_DOORBELL,
                            regs::RTKIT_MSG_POWER_ON_DONE,
                            core::ptr::null_mut(),
                            false,
                        )
                    })?;
                }
            }
            if !self.is_healthy() {
                return Err(EIO);
            }
            Ok(())
        })?;
        self.pool.reset_cached_released();
        self.sksm_tx.lock().control_released = 0;
        self.sksm_compute_active.store(false, Ordering::Release);
        self.reset_sksm_statistics();
        self.sleep_epoch.fetch_add(1, Ordering::AcqRel);
        self.stage_a_resume_workers();
        Ok(())
    }

    /// Stage C: pause new kick admissions and wait up to 3 s for active kicks and in-flight
    /// firmware work to drain before committing a live-client deep sleep.
    fn stage_c_drain(&self) -> Result {
        const DRAIN_BUDGET_MS: u32 = 3_000;
        const DRAIN_TICK_MS: u32 = 5;

        self.sleep_paused.store(true, Ordering::Release);
        /* Pair with `kick_gate`'s `kick_in_flight.fetch_add(AcqRel)` + `sleep_paused.load`. */
        core::sync::atomic::fence(Ordering::SeqCst);

        let mut waited_ms: u32 = 0;
        loop {
            if !self.is_healthy() || self.stopped() {
                self.sleep_paused.store(false, Ordering::Release);
                self.progress.notify();
                return Err(EIO);
            }
            if self.kick_in_flight.load(Ordering::Acquire) == 0 && !self.any_work_in_flight() {
                return Ok(());
            }
            if waited_ms >= DRAIN_BUDGET_MS {
                self.sleep_paused.store(false, Ordering::Release);
                self.progress.notify();
                return Err(EBUSY);
            }
            fsleep(Delta::from_millis(i64::from(DRAIN_TICK_MS)));
            waited_ms += DRAIN_TICK_MS;
        }
    }

    /// PM `.prepare`: allow automatic live-client deep sleep on supported HAL200 devices
    /// after draining active work; preserve strict armed zero-client Stage A/B elsewhere.
    pub(crate) fn stage_a_prepare(&self) -> Result {
        let via_fw = shim::pm_suspend_via_firmware();
        let allow_auto_live = via_fw
            && crate::sleep::live_clients_supported(self.spec)
            && self.stage_a_available();
        let paused_live = if allow_auto_live && self.stage_a.lock().allows_open() {
            self.stage_c_drain()?;
            true
        } else {
            false
        };
        let action = {
            let mut g = self.stage_a.lock();
            let q = self.stage_a_quiescence();
            match g.begin_prepare_live(via_fw, q, shim::sleep_resume_count(), allow_auto_live) {
                Ok(act) => act,
                Err(e) => {
                    drop(g);
                    if paused_live {
                        self.sleep_paused.store(false, Ordering::Release);
                        self.progress.notify();
                    }
                    return Err(e);
                }
            }
        };
        match action {
            crate::sleep::PrepareAction::SkipNonFirmware => {
                if paused_live {
                    self.sleep_paused.store(false, Ordering::Release);
                    self.progress.notify();
                }
                Ok(())
            }
            crate::sleep::PrepareAction::KeepParked => {
                let res = shim::sleep_power_lower(self.raw_dev);
                if res.is_err() {
                    self.stage_a.lock().park_failed();
                    self.fail_stop("Stage A dark-wake re-sleep power lower failed");
                }
                res
            }
            crate::sleep::PrepareAction::ArmCommitStop { .. } => {
                /* Pause periodic workers so nothing touches registers or rings during suspend. */
                shim::delayed_work_cancel(
                    self.progress_watchdog.load(Ordering::Acquire) as usize
                        as *mut shim::DelayedWorkCtx,
                );
                shim::delayed_work_cancel(self.classic_power_work());
                shim::delayed_work_cancel(self.classic_scrub_work());
                if self.spec.is_classic() {
                    shim::work_disable(self.feed_work.load(Ordering::Acquire) as usize as *mut _);
                    let fq = self.feed_qos.load(Ordering::Acquire) as usize
                        as *mut shim::FeedQosCtx;
                    let _ = shim::feed_qos_apply(fq, false);
                    self.feed_applied.store(false, Ordering::Relaxed);
                }
                // Only SKSM installs a RegionC effort pointer. Classic keeps the same CLPC
                // context across abort and restart, with no pending work or PMGR busy vote.
                let ctx = self.clpc_ctx.lock().clone();
                if let Some(ctx) = ctx {
                    shim::clpc_quiesce(ctx.raw());
                }

                if !self.spec.is_classic() {
                    self.stage_a_pause_sksm();
                }
                match self.stage_a_register_stop(paused_live) {
                    Ok(commit) => {
                        self.stage_a_commit
                            .store(commit as usize as u64, Ordering::Release);
                        Ok(())
                    }
                    Err(e) => {
                        self.stage_a_resume_workers();
                        self.stage_a.lock().abort_prepare_before_commit();
                        if paused_live {
                            self.sleep_paused.store(false, Ordering::Release);
                            self.progress.notify();
                        }
                        Err(e)
                    }
                }
            }
        }
    }

    /// PM `.complete`: finish the commit-time stop handle, verify affirmative physical wake
    /// evidence (`pm_resume_via_firmware()` + resume counter advance), and warm-restart firmware.
    pub(crate) fn stage_a_complete(&self) {
        let commit = self.stage_a_commit.swap(0, Ordering::AcqRel) as usize as *mut c_void;
        let auto_live = self.stage_a.lock().is_auto_live();
        let mut saved_ps = self.stage_a_saved_ps.load(Ordering::Acquire);
        let (commit_ran, commit_ok) = if commit.is_null() {
            (false, false)
        } else {
            let (ran, ok) = shim::sleep_commit_finish(commit, &mut saved_ps);
            let stopped = ran && ok
                && (self.spec.is_classic() || self.stage_a_park_sksm(auto_live).is_ok());
            if stopped {
                // The atomic stop cannot sleep. Drain retained mappings here only after
                // RTKit idle, ASC RUN clear and GFX power-off have all been confirmed.
                if self.pool.all_cached_retained() {
                    self.pool.release_cached();
                }
                self.stage_a_saved_ps.store(saved_ps, Ordering::Release);
            }
            (ran, stopped)
        };
        let resumed_via_fw = shim::pm_resume_via_firmware();
        let post_resume_count = shim::sleep_resume_count();
        let dark_wake = shim::pm_dark_wake();

        let action = self.stage_a.lock().on_complete(
            commit_ran,
            commit_ok,
            resumed_via_fw,
            post_resume_count,
            dark_wake,
        );
        match action {
            crate::sleep::CompleteAction::Noop
            | crate::sleep::CompleteAction::DeferDarkWake => {}
            crate::sleep::CompleteAction::AbortedBeforeStop => {
                self.stage_a_resume_workers();
                self.sleep_paused.store(false, Ordering::Release);
                self.progress.notify();
            }
            crate::sleep::CompleteAction::PinFailed { reason } => {
                if !self.raw_dev.is_null() {
                    // SAFETY: `raw_dev` is live for `Firmware` lifetime.
                    let dev: &kernel::device::Device =
                        unsafe { kernel::device::Device::from_raw(self.raw_dev) };
                    dev_err!(
                        dev,
                        "Stage A S2R restart pinned closed ({}): keeping module pinned\n",
                        reason,
                    );
                }
                self.fail_stop(reason);
                self.sleep_paused.store(false, Ordering::Release);
                self.progress.notify();
            }
            crate::sleep::CompleteAction::WarmRestart { generation } => {
                let res = if self.spec.is_classic() {
                    self.stage_a_warm_restart_classic()
                } else {
                    self.stage_a_warm_restart_sksm(saved_ps)
                };
                let ok = res.is_ok();
                self.stage_a.lock().finish_restart(ok);
                if !ok {
                    self.fail_stop("Stage A/C S2R warm restart failed");
                }
                self.sleep_paused.store(false, Ordering::Release);
                self.progress.notify();
                if !self.raw_dev.is_null() {
                    // SAFETY: `raw_dev` is live for `Firmware` lifetime.
                    let dev: &kernel::device::Device =
                        unsafe { kernel::device::Device::from_raw(self.raw_dev) };
                    match res {
                        Ok(()) => dev_info!(
                            dev,
                            "Stage A S2R warm restart gen={} complete (resumes={})\n",
                            generation,
                            post_resume_count,
                        ),
                        Err(e) => dev_err!(
                            dev,
                            "Stage A S2R warm restart gen={} failed ({:?}): pinned closed\n",
                            generation,
                            e,
                        ),
                    }
                }
            }
        }
    }

    /// Execute the Classic G16G warm firmware restart sequence after a verified physical S2R wake.
    fn stage_a_warm_restart_classic(&self) -> Result {
        if !self.stage_a_supported() || !self.is_healthy() || self.stopped() {
            return Err(ENODEV);
        }
        let guard = self.acquire_rtk_pri().ok_or(ENODEV)?;
        let rtk = guard.ptr;

        /* Invalidate cached Classic UMA manager bindings so next work rebinds cleanly. */
        *self.classic_base_bound.lock() = ScsBinding::NONE;
        *self.classic_scs_bound.lock() = [const { ScsBinding::NONE }; crate::vm::CLASSIC_SCS_UNITS];

        let saved_ps = self.stage_a_saved_ps.load(Ordering::Acquire);
        shim::g16_tvm_enable(self.raw_dev)?;
        shim::sleep_power_raise(self.raw_dev, saved_ps)?;
        // Only a confirmed physical wake reaches here. GFX is active with auto-PM off.
        if !self.sgx_base.is_null() {
            self.stage_a.lock().fabric.restore(
                self.spec,
                self.sgx_size,
                // SAFETY: restore checks the full fabric window in the bound SGX mapping.
                |off| unsafe { bindings::readl(self.sgx_base.add(off).cast()) },
                // SAFETY: the same checked word offsets are used for the ordered writes.
                |off, val| unsafe { bindings::writel(val, self.sgx_base.add(off).cast()) },
            );
        }
        shim::sleep_power_auto_on(self.raw_dev, saved_ps)?;

        if self.asc_base.is_null() || self.asc_size < (regs::ASC_CPU_CONTROL + 4) as u64 {
            return Err(ENODEV);
        }
        // SAFETY: the bound device keeps this checked ASC mapping live.
        let cpu = unsafe { self.asc_base.add(regs::ASC_CPU_CONTROL) };
        // RTKit preserves the rings, restores mailbox enables, asserts RUN and waits for HELLO.
        self.pool.reset_cached_released();
        shim::rtkit_sleep_return(rtk, cpu)?;
        if self.crashed.load(Ordering::Acquire) != 0 || !self.is_healthy() {
            return Err(EIO);
        }
        if self.spec.has_flag(CHIP_F_IDLE_POWER_OFF) {
            let (ctrl_state, devctl_ring) = {
                let store = self.init_store.lock();
                store.as_ref().map_or(
                    (core::ptr::null_mut(), core::ptr::null_mut()),
                    |o| (o.data.pri_ctrl_state, o.data.pri_devctl_ring),
                )
            };
            if !ctrl_state.is_null() && !devctl_ring.is_null() {
                if let Err(e) = self.submit_classic_devctl_rec(
                    rtk,
                    ctrl_state,
                    devctl_ring,
                    abi::DEVCTL_IDLE_POWER_OFF,
                    1,
                ) {
                    if !self.raw_dev.is_null() {
                        // SAFETY: `raw_dev` is live for `Firmware` lifetime.
                        let dev: &kernel::device::Device =
                            unsafe { kernel::device::Device::from_raw(self.raw_dev) };
                        dev_warn!(
                            dev,
                            "Stage A: post-sleep idle_power_off re-arm failed: {:?}\n",
                            e
                        );
                    }
                }
            }
        }
        /* Advance reset_gen so every live VM's ClassicRenderPool scrubs pass slots and emits
         * fresh InitBM on its first post-wake render (stock g16/pools.rs:invalidate()). */
        self.reset_gen.fetch_add(1, Ordering::AcqRel);
        self.stage_a_resume_workers();
        Ok(())
    }

    pub(crate) fn shutdown(&self) {
        if self.shutdown_done.swap(true, Ordering::AcqRel) {
            return;
        }
        // Driver data drops before devres. Drain sysfs callbacks while Firmware is live.
        // The sleep mailbox may have been lost since registration.
        if !self.raw_dev.is_null() {
            shim::stage_a_sysfs_unregister(self.raw_dev);
        }
        let was_healthy = self.healthy.swap(false, Ordering::AcqRel);
        self.sleep_paused.store(false, Ordering::Release);
        self.progress.notify();
        let pending_commit = self.stage_a_commit.swap(0, Ordering::AcqRel) as usize as *mut c_void;
        if !pending_commit.is_null() {
            let mut saved = 0u32;
            let _ = shim::sleep_commit_finish(pending_commit, &mut saved);
        }
        /* The IRQ stops queueing these now; they are freed once RTKit receive is stopped, so
         * an event handler that already loaded a pointer never queues freed work. */
        let work =
            self.classic_recovery_work.swap(0, Ordering::AcqRel) as usize as *mut shim::WorkCtx;
        let classic_reclaim =
            self.classic_reclaim_work.swap(0, Ordering::AcqRel) as usize as *mut shim::WorkCtx;
        let event_work =
            self.sksm_event_work.swap(0, Ordering::AcqRel) as usize as *mut shim::WorkCtx;
        let pass_work =
            self.event_pass_work.swap(0, Ordering::AcqRel) as usize as *mut shim::WorkCtx;
        self.feed.begin_shutdown();
        let feed_work = self.feed_work.swap(0, Ordering::AcqRel) as usize as *mut shim::WorkCtx;
        let feed_qos = self.feed_qos.swap(0, Ordering::AcqRel) as usize as *mut shim::FeedQosCtx;
        shim::feed_qos_begin_stop(feed_qos);
        /* A recovery or SKSM event work item still running finishes now, before anything below
         * tears down what it uses (the RTKit handles, the rings); an IRQ that loaded a pointer
         * before the swap can no longer queue it. Only the kfree waits for the end. */
        shim::work_disable(work);
        shim::work_disable(classic_reclaim);
        shim::work_disable(event_work);
        shim::work_disable(pass_work);
        shim::work_disable(feed_work);
        shim::feed_qos_destroy(feed_qos);
        self.feed_applied.store(false, Ordering::Relaxed);
        /* A queue dropped later may arm the shrink again; it then finds `shutdown_done` set.
         * `Firmware`'s drop frees the work item. */
        shim::delayed_work_cancel(self.sksm_shrink_work());
        shim::delayed_work_cancel(self.sksm_scrub_work());
        shim::delayed_work_cancel(self.channel_ack_work());
        /* Not healthy any more: the watchdog arms no more, and a check returns at once. */
        shim::delayed_work_cancel(
            self.progress_watchdog.load(Ordering::Acquire) as usize as *mut shim::DelayedWorkCtx
        );
        /* A wedged uevent still being sent ends first; then the device it names is let go
         * (it holds this `Firmware` through its registration data). */
        let ww = self.wedged_work.swap(0, Ordering::AcqRel) as usize as *mut shim::WorkCtx;
        shim::work_disable(ww);
        drop(self.wedge_target.lock().take());
        /* Not healthy any more: a rescan that runs from here on returns at once. */
        shim::hrtimer_cancel(self.stamp_rescan());
        shim::delayed_work_cancel(self.m5_idle_work());
        self.stop_m5_thermal();
        shim::delayed_work_cancel(self.classic_power_work());
        shim::delayed_work_cancel(self.classic_scrub_work());
        self.abort_all_slots(ENODEV);
        self.release_m5_gating_hold();

        self.set_clpc_ctx(None);
        let is_classic = self.spec.is_classic();
        let pri = self.rtk_pri.swap(0, Ordering::AcqRel) as *mut bindings::apple_rtkit;
        let sec = self.rtk_sec.swap(0, Ordering::AcqRel) as *mut bindings::apple_rtkit;
        /* Pair with `acquire_rtk_pri()` and wait for active RTKit / kick callers to finish
         * before quiescing and freeing the RTKit handles. */
        core::sync::atomic::fence(Ordering::SeqCst);
        for _ in 0..25_000u32 {
            if self.rtk_users.load(Ordering::Acquire) == 0
                && self.kick_in_flight.load(Ordering::Acquire) == 0
            {
                break;
            }
            fsleep(Delta::from_micros(200));
        }

        /* Phase A: Quiesce primary (GFX) FIRST, then secondary (GFX1).
         * On dual-ASC SKSM chips (G17P/M5), GFX depends on GFX1 during IOP idle. */
        let idle_allowed = self.spec.has_flag(CHIP_F_IDLE_POWER_OFF);
        if idle_allowed && was_healthy {
            /* The boot turned PMGR automatic PM on: the GPU domain goes back to the host's vote
             * before the firmware stops. */
            let _ = shim::set_auto_pm(self.raw_dev, false);
        }
        if !pri.is_null() && is_classic && was_healthy && !idle_allowed {
            /* Release boot-time IDLE_POWER_OFF(0) hold before idling/halting ASC
             * so Classic 27.2 GPU rails quiesce cleanly before ps_gfx power-gates. A firmware
             * the boot already let power the GPU off has nothing to release, and its devctl
             * generation register must not be written while the GPU may be off. */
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
                && self.spec.has_flag(CHIP_F_FABRIC_BRIDGE)
                && !self.sgx_base.is_null()
                && self.sgx_size >= (regs::SGX_G17_GATING_CTRL + 4) as u64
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
        self.halted.store(true, Ordering::Release);

        /* Disable G17 GPU-to-fabric bridge AFTER both ASC CPUs stop and BEFORE
         * apple_rtkit_free releases mailbox power references (required for M5 reprobe). */
        if !is_classic
            && self.spec.has_flag(CHIP_F_FABRIC_BRIDGE)
            && !self.sgx_base.is_null()
            && self.sgx_size >= (regs::SGX_G17_BRIDGE_CTRL_1 + 4) as u64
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
            self.sksm_quarantine_waiting.clear();
            /* Nothing is killed any more: the held kills' contexts go. */
            let held = core::mem::take(&mut *self.held_kills.lock());
            drop(held);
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
            self.classic_quarantine_waiting.clear();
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
        self.trace_state_ptr.store(0, Ordering::Release);
        self.sec_trace_state_ptr.store(0, Ordering::Release);
        self.sec_event_state_ptr.store(0, Ordering::Release);
        self.sec_event_ring_ptr.store(0, Ordering::Release);
        self.pool.release_cached();
        {
            let mut tr = self.classic_engine_track.lock();
            tr.active_comps.clear();
            tr.comp_timing.clear();
            tr.active_rt.clear();
            tr.active_renders.clear();
            tr.active_mesh.clear();
            tr.pub_comps.clear();
            tr.pub_rt.clear();
            tr.pub_long_comps.clear();
            tr.pub_renders.clear();
            tr.pub_mesh.clear();
            tr.long_compute_gap_ns = 0;
        }
        let _ = core::mem::replace(&mut *self.classic_base_bound.lock(), ScsBinding::NONE);
        let _ = core::mem::replace(
            &mut *self.classic_scs_bound.lock(),
            [const { ScsBinding::NONE }; crate::vm::CLASSIC_SCS_UNITS],
        );
        shim::work_destroy(work);
        shim::work_destroy(classic_reclaim);
        shim::work_destroy(event_work);
        shim::work_destroy(pass_work);
        let rtw = self.sksm_rt_worker.swap(0, Ordering::AcqRel) as usize as *mut shim::RtWorkerCtx;
        shim::rt_worker_destroy(rtw);
        shim::work_destroy(feed_work);
        shim::work_destroy(ww);
        self.sksm_bundle_cpu.store(0, Ordering::Release);
    }
}

#[pinned_drop]
impl PinnedDrop for Firmware {
    fn drop(self: Pin<&mut Self>) {
        self.shutdown();
        /* No queue is left to arm the idle shrink: free its work item. */
        let sw = self.sksm_shrink_work.swap(0, Ordering::AcqRel);
        shim::delayed_work_destroy(sw as usize as *mut shim::DelayedWorkCtx);
        let zw = self.sksm_scrub_work.swap(0, Ordering::AcqRel);
        shim::delayed_work_destroy(zw as usize as *mut shim::DelayedWorkCtx);
        let aw = self.channel_ack_work.swap(0, Ordering::AcqRel);
        shim::delayed_work_destroy(aw as usize as *mut shim::DelayedWorkCtx);
        let pw = self.progress_watchdog.swap(0, Ordering::AcqRel);
        shim::delayed_work_destroy(pw as usize as *mut shim::DelayedWorkCtx);
        let rt = self.stamp_rescan.swap(0, Ordering::AcqRel);
        shim::hrtimer_destroy(rt as usize as *mut shim::HrTimerCtx);
        let iw = self.m5_idle_work.swap(0, Ordering::AcqRel);
        shim::delayed_work_destroy(iw as usize as *mut shim::DelayedWorkCtx);
        let tw = self.m5_thermal_work.swap(0, Ordering::AcqRel);
        shim::delayed_work_destroy(tw as usize as *mut shim::DelayedWorkCtx);
        let pw = self.classic_power_work.swap(0, Ordering::AcqRel);
        shim::delayed_work_destroy(pw as usize as *mut shim::DelayedWorkCtx);
        let zw = self.classic_scrub_work.swap(0, Ordering::AcqRel);
        shim::delayed_work_destroy(zw as usize as *mut shim::DelayedWorkCtx);
    }
}
