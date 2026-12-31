// SPDX-License-Identifier: GPL-2.0-only

//! Classic (M3/M4 G15/G16) engine admission, pipes, kick gate, scrub, and quarantine.

use super::*;

/* Classic compute pipe: uncached WC status page vs ASC-cached (0x443) work/queue graph. */
pub(crate) const CL_PIPE_SCRATCH_BYTES: usize = 0x4000;

pub(crate) const CL_USER_STAMP_OFF: usize = 0x0000;

pub(crate) const CL_THRESHOLD_OFF: usize = 0x0080;

pub(crate) const CL_QSTATE_OFF: usize = 0x0100;

/* Keep compute notifiers in uncached WC scratch (matching asahi/g15 NOTIFIER_CACHED = 2). */
pub(crate) const CL_NOTIFIER_OFF: usize = 0x1000;

pub(crate) const CL_PIPE_CACHED_BYTES: usize = 0x8000;

pub(crate) const CL_FW_STAMP_OFF: usize = 0x0000;

pub(crate) const CL_JOB_LIST_OFF: usize = 0x0100;

pub(crate) const CL_RING_OFF: usize = 0x0200;

pub(crate) const CL_QINFO_OFF: usize = 0x2000;

const _: () = assert!(CL_QSTATE_OFF + 0x80 <= CL_NOTIFIER_OFF);

const _: () = assert!(CL_NOTIFIER_OFF + 0x600 <= CL_PIPE_SCRATCH_BYTES);

const _: () = assert!(CL_RING_OFF + 256 * 8 <= CL_QINFO_OFF);

const _: () = assert!(CL_QINFO_OFF + 0x24c0 <= CL_PIPE_CACHED_BYTES);

pub(crate) const CL_WORK_BASE_GVA: u64 = 0x70_0010_0000;

pub(crate) const CL_WORK_SLOTS: usize = 64;

pub(crate) const CL_WORK_SLOT_STRIDE: usize = 0x4000;

pub(crate) const CL_WORK_TOTAL_BYTES: usize = CL_WORK_SLOTS * CL_WORK_SLOT_STRIDE;

/// Maximum ring entries a single Classic compute submit can append (up to 2 barriers + 1 work).
pub(crate) const CLASSIC_MAX_COMP_RING_ENTRIES: u32 = 3;

/* Classic render pipe: uncached WC status page vs ASC-cached (0x443) work/notifier graph. */
pub(crate) const CL_R_GRAPH_BYTES: usize = 0x4000;

pub(crate) const CL_R_TA_USER_STAMP_OFF: usize = 0x0000;

pub(crate) const CL_R_FS_USER_STAMP_OFF: usize = 0x0040;

pub(crate) const CL_R_THRESHOLD_OFF: usize = 0x0100;

pub(crate) const CL_R_TA_QSTATE_OFF: usize = 0x0140;

pub(crate) const CL_R_FS_QSTATE_OFF: usize = 0x01c0;

pub(crate) const CL_R_CACHED_BYTES: usize = 0x8000;

pub(crate) const CL_R_FS_FW_STAMP_OFF: usize = 0x0000;

pub(crate) const CL_R_TA_FW_STAMP_OFF: usize = 0x0080;

pub(crate) const CL_R_TA_JOB_LIST_OFF: usize = 0x0100;

pub(crate) const CL_R_FS_JOB_LIST_OFF: usize = 0x0180;

pub(crate) const CL_R_TA_RING_OFF: usize = 0x0800;

pub(crate) const CL_R_FS_RING_OFF: usize = 0x1000;

pub(crate) const CL_R_TA_NOTIFIER_OFF: usize = 0x2000;

pub(crate) const CL_R_FS_NOTIFIER_OFF: usize = 0x2800;

pub(crate) const CL_R_TA_QINFO_OFF: usize = 0x3000;

pub(crate) const CL_R_FS_QINFO_OFF: usize = 0x5800;

const _: () = assert!(CL_R_FS_QSTATE_OFF + 0x80 <= CL_R_GRAPH_BYTES);

const _: () = assert!(CL_R_FS_FW_STAMP_OFF + 0x80 <= CL_R_TA_FW_STAMP_OFF);

const _: () = assert!(CL_R_TA_FW_STAMP_OFF + 0x80 <= CL_R_TA_JOB_LIST_OFF);

const _: () = assert!(CL_R_FS_RING_OFF + 256 * 8 <= CL_R_TA_NOTIFIER_OFF);

const _: () = assert!(CL_R_TA_NOTIFIER_OFF + 0x600 <= CL_R_FS_NOTIFIER_OFF);

const _: () = assert!(CL_R_FS_NOTIFIER_OFF + 0x600 <= CL_R_TA_QINFO_OFF);

const _: () = assert!(CL_R_TA_QINFO_OFF + 0x24c0 <= CL_R_FS_QINFO_OFF);

const _: () = assert!(CL_R_FS_QINFO_OFF + 0x24c0 <= CL_R_CACHED_BYTES);

pub(crate) const CL_R_WORK_BASE_GVA: u64 = 0x70_0210_0000;

pub(crate) const CL_R_WORK_SLOT_STRIDE: usize = 0x8000;

pub(crate) const CL_R_WORK_TOTAL_BYTES: usize =
    crate::vm::CLASSIC_RENDER_SLOTS * CL_R_WORK_SLOT_STRIDE;

pub(crate) const CLASSIC_ACTIVITY_PAGE: usize = 0x2c000 / PAGE_SIZE;

#[inline]
pub(crate) const fn classic_priv_cluster_pte(page: usize) -> u64 {
    if page == CLASSIC_ACTIVITY_PAGE { PTE_FW_CACHED_RW } else { PTE_FW_SHARED_RW }
}

#[inline]
pub(crate) const fn classic_boot_reg_pte(page: usize) -> u64 {
    if page == 0 { PTE_FW_CACHED_RW } else { PTE_FW_SHARED_RW }
}

pub(crate) const CLASSIC_DRAIN_POLL_US: i64 = 250;

/// Returns `true` when the Classic 256-entry compute work ring has headroom for one submit and
/// (when `slot_used`) firmware has dequeued the previous occupant of that slot.
#[inline]
pub(crate) const fn classic_comp_ring_ready(
    head: u32, rd: u32, slot_head: u32, slot_used: bool,
) -> bool {
    if slot_used {
        crate::vm::Vm::classic_ring_slot_ready(head, rd, slot_head, CLASSIC_MAX_COMP_RING_ENTRIES)
    } else {
        (head.wrapping_sub(rd) & 0xff) <= 0xff - CLASSIC_MAX_COMP_RING_ENTRIES
    }
}

/// Lifetime pin for a Classic compute pipe whose `fw_scratch` stamp VA and `event_id`
/// are referenced by an in-flight cross-queue firmware barrier.
pub(crate) struct ClassicPipePin {
    pub(crate) pins: AtomicU32,
    pub(crate) vm_id: AtomicU32,
    pub(crate) event_id: u32,
    pub(crate) user_stamp_va: u64,
    pub(crate) rgen: AtomicU64,
    pub(crate) scratch_cpu: usize,
    pub(crate) cached_cpu: usize,
    pub(crate) work_cpu: usize,
    pub(crate) work_gpu_va: u64,
    pub(crate) fw_stamp_va: u64,
}

impl ClassicPipePin {
    pub(crate) fn new(event_id: u32, user_stamp_va: u64) -> Result<Arc<Self>> {
        Self::new_with_diag(event_id, user_stamp_va, 0, 0, 0, 0, 0)
    }

    pub(crate) fn new_with_diag(
        event_id: u32,
        user_stamp_va: u64,
        scratch_cpu: usize,
        cached_cpu: usize,
        work_cpu: usize,
        work_gpu_va: u64,
        fw_stamp_va: u64,
    ) -> Result<Arc<Self>> {
        Ok(Arc::new(
            Self {
                pins: AtomicU32::new(0),
                vm_id: AtomicU32::new(0),
                event_id,
                user_stamp_va,
                rgen: AtomicU64::new(0),
                scratch_cpu,
                cached_cpu,
                work_cpu,
                work_gpu_va,
                fw_stamp_va,
            },
            GFP_KERNEL,
        )?)
    }

    #[inline]
    pub(crate) fn pin_count(&self) -> u32 {
        self.pins.load(Ordering::Acquire)
    }
}

pub(crate) struct ClassicPipePinGuard(pub(crate) Arc<ClassicPipePin>);

impl ClassicPipePinGuard {
    #[inline]
    pub(crate) fn user_stamp_va(&self) -> u64 {
        self.0.user_stamp_va
    }

    #[inline]
    pub(crate) fn event_id(&self) -> u32 {
        self.0.event_id
    }
}

impl Drop for ClassicPipePinGuard {
    fn drop(&mut self) {
        self.0.pins.fetch_sub(1, Ordering::AcqRel);
    }
}

pub(crate) struct ClassicCompPipe {
    pub(crate) qid: u32,
    pub(crate) event_id: u32,
    pub(crate) fw_scratch: FwObj,
    pub(crate) fw_cached: FwObj,
    pub(crate) work_obj: FwObj,
    pub(crate) work_gva: u64,
    pub(crate) head: u32,
    pub(crate) submitted: u64,
    pub(crate) stamp_base: u64,
    pub(crate) last_target: u32,
    pub(crate) last_rgen: u64,
    pub(crate) slot_head: [u32; CL_WORK_SLOTS],
    pub(crate) slot_used: u64,
    pub(crate) registered: bool,
    pub(crate) pin: Arc<ClassicPipePin>,
    pub(crate) comp_template: KVBox<crate::template::ClassicComputeTemplate>,
}

impl ClassicCompPipe {
    #[inline]
    pub(crate) fn clear_slots(&mut self) {
        self.slot_used = 0;
        self.slot_head = [0; CL_WORK_SLOTS];
        self.comp_template.invalidate_all();
    }

    #[inline]
    pub(crate) fn ring_slot_ready(&self, cslot: usize) -> bool {
        let s = cslot % CL_WORK_SLOTS;
        // SAFETY: `CL_QSTATE_OFF + 0x30 + 4 <= CL_PIPE_SCRATCH_BYTES`.
        let rd = unsafe {
            u32::from_le(core::ptr::read_volatile(
                self.fw_scratch.cpu.add(CL_QSTATE_OFF + 0x30).cast::<u32>(),
            ))
        };
        let used = (self.slot_used & (1u64 << s)) != 0;
        classic_comp_ring_ready(self.head, rd, self.slot_head[s], used)
    }
}

pub(crate) struct ClassicRenderPipe {
    pub(crate) pair_id: u32,
    pub(crate) ta_event_id: u32,
    pub(crate) fs_event_id: u32,
    pub(crate) rgraph: FwObj,
    pub(crate) rgraph_cached: FwObj,
    pub(crate) rwork: FwObj,
    pub(crate) rwork_gva: u64,
    pub(crate) ta_head: u32,
    pub(crate) fs_head: u32,
    pub(crate) submitted: u64,
    pub(crate) next_slot: usize,
    pub(crate) stamp_base: u64,
    pub(crate) last_target: u32,
    pub(crate) tiling: crate::queue::TilingWaits,
    pub(crate) tilemaps: crate::queue::ClassicTilemaps,
    pub(crate) last_rgen: u64,
    pub(crate) slot_target: [Option<u32>; crate::vm::CLASSIC_RENDER_SLOTS],
    pub(crate) slot_ta_head: [u32; crate::vm::CLASSIC_RENDER_SLOTS],
    pub(crate) slot_fs_head: [u32; crate::vm::CLASSIC_RENDER_SLOTS],
    pub(crate) registered: bool,
    pub(crate) pool: Option<KBox<crate::vm::ClassicRenderPool>>,
    /// The managers of a trimmed `pool`, for the next one.
    pub(crate) managers: Option<KBox<crate::vm::ClassicRenderManagers>>,
    pub(crate) idle_since: Option<Instant<Monotonic>>,
    pub(crate) scs_mode: bool,
    pub(crate) scs_bound: ScsBinding,
    pub(crate) render_template: KVBox<crate::template::ClassicRenderTemplate>,
}

impl ClassicRenderPipe {
    /// Keeps the managers of the pool that was taken out and trimmed, for the next pool.
    pub(crate) fn keep_managers(&mut self, managers: KBox<crate::vm::ClassicRenderManagers>) {
        self.managers = Some(managers);
        self.next_slot = 0;
        self.render_template.invalidate_all();
    }
}

pub(crate) const CLASSIC_RENDER_MAX_PAIRS: usize = 20;

/// The lowest returned pair or unheld graph gets a longer reuse window than the others, and so
/// does the pool of a pair that an open VM still holds.
pub(crate) const WARM_POOL_IDLE: Delta = Delta::from_millis(30_000);

pub(crate) const CLASSIC_RENDER_TRIM_IDLE: Delta = Delta::from_millis(5000);

pub(crate) const CLASSIC_COMP_MAX_PIPES: usize = 32;

const _: () = {
    assert!(CL_WORK_SLOTS <= 64);
    assert!(CL_WORK_SLOTS <= crate::fence::STAMP_RING_SIZE);
    assert!(CL_WORK_SLOTS * (CLASSIC_MAX_COMP_RING_ENTRIES as usize) < 0x100);
    assert!(crate::initdata::CLASSIC_LOWER_PARAM_VA + 0x8000 <= CL_WORK_BASE_GVA);
    assert!(
        CL_WORK_BASE_GVA + (CLASSIC_COMP_MAX_PIPES as u64) * (CL_WORK_TOTAL_BYTES as u64)
            <= CL_R_WORK_BASE_GVA
    );
    assert!(
        CL_R_WORK_BASE_GVA
            + (CLASSIC_RENDER_MAX_PAIRS as u64) * (CL_R_WORK_TOTAL_BYTES as u64)
            <= 0x70_0400_0000
    );
};

pub(super) struct ClassicCompQuarantine {
    pub(super) pipe: KBox<ClassicCompPipe>,
    pub(super) vm: Arc<crate::vm::Vm>,
    _claim: Option<QuotaClaim>,
}

pub(super) struct ClassicRenderQuarantine {
    pub(super) pipe: KBox<ClassicRenderPipe>,
    pub(super) vm: Arc<crate::vm::Vm>,
    _claim: Option<QuotaClaim>,
}

pub(crate) struct QuarantineWaiting(pub(super) AtomicU32);

impl QuarantineWaiting {
    pub(crate) const fn new() -> Self { Self(AtomicU32::new(0)) }

    pub(crate) fn entered(&self, held_until_stop: bool) {
        if !held_until_stop { self.0.fetch_add(1, Ordering::Relaxed); }
    }

    pub(crate) fn left(&self, held_until_stop: bool) {
        if !held_until_stop { self.0.fetch_sub(1, Ordering::Relaxed); }
    }

    /// A graph in quarantine stays there until firmware stops for good.
    /// Returns `true` when this call newly transitioned the graph into the held state.
    pub(crate) fn hold(&self, held_until_stop: &mut bool) -> bool {
        if *held_until_stop {
            return false;
        }
        self.left(false);
        *held_until_stop = true;
        true
    }

    pub(crate) fn sweep_due(&self) -> bool { self.0.load(Ordering::Relaxed) != 0 }

    pub(crate) fn clear(&self) { self.0.store(0, Ordering::Relaxed); }
}

pub(crate) fn reclaim_ready<T, S, const N: usize>(
    slots: &Mutex<S>,
    ready: impl Fn(&T) -> bool,
    mut release: impl FnMut(T),
) where
    S: core::ops::DerefMut<Target = [Option<T>; N]>,
{
    const_assert!(N <= 64);
    let mut candidates = 0u64;
    {
        let q = slots.lock();
        for (i, e) in q.iter().enumerate() {
            if e.as_ref().is_some_and(&ready) { candidates |= 1u64 << i; }
        }
    }
    while candidates != 0 {
        let i = candidates.trailing_zeros() as usize;
        candidates &= candidates - 1;
        let taken = {
            let mut q = slots.lock();
            match q.get_mut(i) {
                Some(e) if e.as_ref().is_some_and(&ready) => e.take(),
                _ => None,
            }
        };
        if let Some(e) = taken { release(e); }
    }
}

/// A submitted Classic stamp wraps through zero every 2^24 kicks.
pub(crate) fn classic_stamp_done(current: u32, target: Option<u32>) -> bool {
    target.is_none_or(|value| current.wrapping_sub(value) < 0x8000_0000)
}

pub(crate) fn classic_pipe_reclaimable(
    ring_done: bool, stamp_done: bool, last_rgen: u64, cur_rgen: u64,
) -> bool { ring_done && (stamp_done || cur_rgen > last_rgen) }

pub(super) struct ClassicRenderPipePool {
    pub(super) in_use: u32,
    pub(super) pipes: [Option<KBox<ClassicRenderPipe>>; CLASSIC_RENDER_MAX_PAIRS],
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum PairLease {
    Taken,
    New,
    Owned(u64),
}

pub(crate) const fn pair_lease(pool_owner: Option<u64>) -> PairLease {
    match pool_owner {
        Some(o) => PairLease::Owned(o),
        None => PairLease::New,
    }
}

pub(crate) fn classic_pair_ready(pairs: &[PairLease], uid: u64) -> Option<usize> {
    pairs.iter().position(|p| matches!(*p, PairLease::Owned(o) if o == 0 || o == uid))
}

pub(crate) fn classic_pair_pick(pairs: &[PairLease], uid: u64) -> Option<(usize, bool)> {
    if let Some(i) = classic_pair_ready(pairs, uid) { return Some((i, false)); }
    pairs.iter()
        .position(|p| *p != PairLease::Taken).map(|i| (i, matches!(pairs[i], PairLease::Owned(_))))
}

#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(crate) enum CachedPairStep {
    Scrub(usize),
    Trim(usize),
    Wait(Option<Delta>),
}

/// What the scrub work does next with the cached render pairs. `pairs[i]` is the owner of
/// cached pair `i`'s pool (0 once scrubbed) and how long the pair has been idle, or `None` if it
/// is leased, has no pool or was never built. A pair a VM rendered on is scrubbed
/// `CLASSIC_REINIT_IDLE` after it came back. The lowest scrubbed pair gets `WARM_POOL_IDLE`
/// from return, the rest `CLASSIC_RENDER_TRIM_IDLE`. Pressure bypasses both idle deadlines.
pub(crate) fn cached_pair_step_ex(
    pairs: &[Option<(u64, Delta)>], trim: bool, keep_warm: bool,
) -> CachedPairStep {
    let mut next: Option<Delta> = None;
    let mut due = None;
    let mut delay = WARM_POOL_IDLE;
    for (id, pair) in pairs.iter().enumerate() {
        let Some((owner, idle)) = *pair else { continue; };
        let left = if owner != 0 {
            let left = crate::vm::CLASSIC_REINIT_IDLE - idle;
            if left <= Delta::ZERO { return CachedPairStep::Scrub(id); }
            left
        } else {
            let left = if keep_warm { delay - idle } else { Delta::ZERO };
            delay = CLASSIC_RENDER_TRIM_IDLE;
            if left > Delta::ZERO {
                left
            } else if !trim {
                CLASSIC_RENDER_TRIM_IDLE
            } else {
                due = due.or(Some(id));
                continue;
            }
        };
        next = Some(next.map_or(left, |n| n.min(left)));
    }
    due.map_or(CachedPairStep::Wait(next), CachedPairStep::Trim)
}

#[cfg(CONFIG_KUNIT = "y")]
pub(crate) fn cached_pair_step(pairs: &[Option<(u64, Delta)>], trim: bool) -> CachedPairStep {
    cached_pair_step_ex(pairs, trim, true)
}

struct ClassicGateData;

#[vtable]
impl FenceOps for ClassicGateData {
    fn get_driver_name<'a>(self: &'a FenceObject<Self>) -> &'a CStr {
        c"aurora-agx"
    }

    fn get_timeline_name<'a>(self: &'a FenceObject<Self>) -> &'a CStr {
        c"aurora-classic-turn"
    }
}

#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(crate) enum ClassicWaitKind {
    Compute { rt: bool },
    LongCompute { rt: bool },
    Render { mesh: bool, initbm: bool },
}

impl ClassicWaitKind {
    #[inline]
    const fn concurrent_render(self) -> bool {
        matches!(self, Self::Render { mesh: false, initbm: false })
    }
}

struct ClassicDrain {
    queue: u32,
    waits: Option<Fence>,
    since: u64,
}

pub(crate) struct ClassicEngineTrack {
    pub(super) active_comps: KVec<(u32, Fence)>,
    pub(super) comp_timing: KVec<ClassicCompTiming>,
    pub(super) active_rt: KVec<(u32, Fence)>,
    pub(super) pub_rt: KVec<u32>,
    pub(super) pub_long_comps: KVec<u32>,
    pub(super) long_compute_gap_ns: u64,
    sep_long: bool,
    pub(super) active_renders: KVec<(u32, Fence)>,
    pub(super) active_mesh: KVec<(u32, Fence)>,
    pub(super) pub_comps: KVec<u32>,
    pub(super) pub_renders: KVec<u32>,
    pub(super) pub_mesh: KVec<u32>,
    waiting: KVec<ClassicWaiter>,
    initbm: Option<Fence>,
    drain_for: Option<ClassicDrain>,
    contended_ns: Option<u64>,
    pub_turn: u64,
    next_waiter_seq: u64,
    gate_ctx: FenceContexts,
}

/// Per-flight timing record for an active Classic compute command.
pub(crate) struct ClassicCompTiming {
    pub(crate) vm_id: u32,
    pub(crate) queue: u32,
    pub(crate) fence: Fence,
    pub(crate) slot: Arc<StampSlot>,
    pub(crate) owner: Arc<ComputeOwner>,
    pub(crate) published_ns: u64,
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
    list.retain(|(id, f)| {
        if shim::fence_is_signaled(f.raw()) {
            return false;
        }
        if *id == vm_id {
            *to_wait = Some(f.clone());
        }
        true
    });
}

#[derive(Copy, Clone)]
pub(crate) struct ClassicTurn {
    pub(crate) queue: u32,
    pub(crate) prio: u8,
}

struct ClassicWaiter {
    queue: u32,
    vm_id: u32,
    prio: u8,
    seq: u64,
    kind: ClassicWaitKind,
    ewma_us: u32,
    gate: Option<Fence>,
    since: u64,
    since_turn: u64,
}

/// Publications a waiting Classic queue may wait before its effective priority rises one level
/// (stock `AGE_TURNS`, g16/engine.rs, linux#5432 / linux#5581).
pub(crate) const CLASSIC_AGE_TURNS: u64 = 64;

/// Effective priority class (smaller = higher priority) after waiting `waited_turns` publications.
pub(crate) fn classic_effective_prio(prio: u8, waited_turns: u64) -> u8 {
    let levels = u8::try_from(waited_turns / CLASSIC_AGE_TURNS).unwrap_or(u8::MAX);
    prio.saturating_sub(levels)
}

pub(crate) const CLASSIC_WAITER_GRACE_NS: u64 = 20_000_000;

/// Window during which the Classic engine stays contended after another VM waits behind published
/// work (drm/asahi #5417 `SHARE_WINDOW_NS = 500 ms`, bridging compositor pauses).
pub(crate) const CLASSIC_SHARE_WINDOW_NS: u64 = 500_000_000;

/// Whether the Classic compute share budget is currently contended at `now`.
pub(crate) const fn classic_share_contended(contended_ns: Option<u64>, now: u64) -> bool {
    match contended_ns {
        Some(at) => now.saturating_sub(at) < CLASSIC_SHARE_WINDOW_NS,
        None => false,
    }
}

/// Contended in-flight compute budget (us): while another VM recently contended for the engine,
/// keep total estimated in-flight compute per VM within ~4 ms (under half a 120 Hz frame) so a
/// compositor returning from a pause never waits behind stacked 10-40 ms dispatches (#5417),
/// while ~0.7-1.3 ms compute dispatches keep pipelining across depths.
pub(crate) const CLASSIC_CONTENDED_BUDGET_US: u32 = 4_000;

/// Whether a Classic compute claim of `vm_id` must wait behind its own in-flight compute so
/// waiting peer VMs (e.g. a compositor) can enter promptly (#5417):
/// - Always caps to 1 in-flight when another VM currently has a live waiter (`peer_waiting`).
/// - Under recent contention (`contended`), caps long compute (`is_long`) or dispatches with
///   `ewma_us >= CLASSIC_CONTENDED_BUDGET_US` to 1 in-flight, unknown history (`ewma_us == 0`)
///   to 2 in-flight, and shorter light compute to `CLASSIC_CONTENDED_BUDGET_US / ewma_us`
///   (clamped to `1..=64`).
pub(crate) const fn classic_compute_share_capped(
    contended: bool,
    peer_waiting: bool,
    is_long: bool,
    ewma_us: u32,
    own_flights: usize,
) -> bool {
    if own_flights == 0 {
        return false;
    }
    if peer_waiting {
        return true;
    }
    if !contended {
        return false;
    }
    if is_long || ewma_us >= CLASSIC_CONTENDED_BUDGET_US {
        return true;
    }
    let cap = if ewma_us == 0 {
        2usize
    } else {
        let n = (CLASSIC_CONTENDED_BUDGET_US / ewma_us) as usize;
        if n < 1 { 1 } else if n > 64 { 64 } else { n }
    };
    own_flights >= cap
}

pub(crate) const fn classic_waiter_live(waits: Option<bool>, since: u64, now: u64) -> bool {
    match waits {
        Some(false) => true,
        _ => now.saturating_sub(since) < CLASSIC_WAITER_GRACE_NS,
    }
}

/// Select a fault `(status, addr)` from scanned SGX fault bank entries `(status, addr)`:
/// returns `(first_status, first_addr, false)` when all latched entries (`status & 1 != 0`) agree
/// on the faulting ASID (`(status >> 17) & 0x3f`), `(0, 0, true)` when latched banks disagree
/// (ambiguous blame, linux#5865), and `(0, 0, false)` when no bank is latched.
pub(crate) fn select_unambiguous_fault(entries: &[(u64, u64)]) -> (u64, u64, bool) {
    let asid_of = |st: u64| ((st >> 17) & 0x3f) as u32;
    let mut first: Option<(u64, u64, u32)> = None;
    for &(st, addr) in entries {
        if st & 1 == 0 { continue; }
        let asid = asid_of(st);
        match first {
            None => first = Some((st, addr, asid)),
            Some((_, _, prev)) if prev != asid => return (0, 0, true),
            Some(_) => {}
        }
    }
    match first {
        Some((st, addr, _)) => (st, addr, false),
        None => (0, 0, false),
    }
}

pub(crate) fn classic_outranked(
    vm_id: u32, prio: u8, waiters: impl IntoIterator<Item = (u32, u8)>,
) -> bool { waiters.into_iter().any(|(v, p)| v != vm_id && p < prio) }

// Keep publication order so a compute claimant can wait for the oldest or newest flight.
fn sweep_signaled(list: &mut KVec<(u32, Fence)>) {
    list.retain(|(_, f)| !shim::fence_is_signaled(f.raw()));
}

fn other_vms_fences(list: &mut KVec<(u32, Fence)>, vm_id: u32, to_wait: &mut Option<Fence>) {
    list.retain(|(id, f)| {
        if shim::fence_is_signaled(f.raw()) {
            return false;
        }
        if *id != vm_id {
            *to_wait = Some(f.clone());
        }
        true
    });
}

fn note_newest(list: &mut KVec<(u32, Fence)>, vm_id: u32, fence: &Fence) {
    list.retain(|(id, f)| *id != vm_id && !shim::fence_is_signaled(f.raw()));
    let _ = list.push_within_capacity((vm_id, fence.clone()));
}

impl ClassicEngineTrack {
    #[inline(never)]
    pub(crate) fn new() -> Result<Self> {
        // One waiter or outstanding claim per queue. Compute runs on one VM at a time,
        // with a stamp ring per active pipe. Render keeps only the newest fence per VM.
        // Include claims that have published their fence but have yet to drop their guard.
        const QUEUES: usize = CLASSIC_COMP_MAX_PIPES;
        const COMPUTE: usize =
            crate::chip::CLASSIC_VM_COMPUTE_PIPES * crate::fence::STAMP_RING_SIZE + QUEUES;
        const RENDER: usize = CLASSIC_RENDER_MAX_PAIRS + QUEUES;
        Ok(Self {
            active_comps: KVec::with_capacity(COMPUTE, GFP_KERNEL)?,
            comp_timing: KVec::with_capacity(COMPUTE, GFP_KERNEL)?,
            active_rt: KVec::with_capacity(COMPUTE, GFP_KERNEL)?,
            pub_rt: KVec::with_capacity(QUEUES, GFP_KERNEL)?,
            pub_long_comps: KVec::with_capacity(QUEUES, GFP_KERNEL)?,
            long_compute_gap_ns: 0,
            sep_long: false,
            active_renders: KVec::with_capacity(RENDER, GFP_KERNEL)?,
            active_mesh: KVec::with_capacity(RENDER, GFP_KERNEL)?,
            pub_comps: KVec::with_capacity(QUEUES, GFP_KERNEL)?,
            pub_renders: KVec::with_capacity(QUEUES, GFP_KERNEL)?,
            pub_mesh: KVec::with_capacity(QUEUES, GFP_KERNEL)?,
            waiting: KVec::with_capacity(QUEUES, GFP_KERNEL)?,
            initbm: None,
            drain_for: None,
            contended_ns: None,
            pub_turn: 0,
            next_waiter_seq: 1,
            gate_ctx: FenceContexts::new(
                1,
                c"aurora-classic-turn",
                kernel::static_lock_class!(),
            )?,
        })
    }

    #[inline(never)]
    pub(super) fn new_boxed() -> Result<KBox<Self>> {
        Ok(KBox::new(Self::new()?, GFP_KERNEL)?)
    }

    fn alloc_gate(gate_ctx: &FenceContexts) -> Option<Fence> {
        gate_ctx
            .new_fence_with_flags(0, ClassicGateData, GFP_NOWAIT)
            .ok()
            .map(|f| Fence::from_fence(&f))
    }

    fn sweep_active(&mut self) {
        sweep_signaled(&mut self.active_comps);
        if !self.comp_timing.is_empty() {
            self.prune_comp_timing(crate::fence::now_ns());
        }
        sweep_signaled(&mut self.active_rt);
        sweep_signaled(&mut self.active_renders);
        sweep_signaled(&mut self.active_mesh);
        if self.initbm.as_ref().is_some_and(|f| shim::fence_is_signaled(f.raw())) {
            self.initbm = None;
        }
    }

    /// Prune signaled compute timing records; when a long compute retires on a chip that keeps
    /// renders apart from long compute, open the `CLASSIC_LONG_COMPUTE_GAP_NS` window.
    fn prune_comp_timing(&mut self, now_mono: u64) {
        let mut i = 0usize;
        while i < self.comp_timing.len() {
            if shim::fence_is_signaled(self.comp_timing[i].fence.raw()) {
                let done = self.comp_timing.swap_remove(i);
                if self.sep_long && classic_sends_long_compute(done.owner.ewma_us()) {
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

    fn same_vm_long_compute(&self, vm_id: u32, now_mono: u64) -> Option<Fence> {
        let mut blocker: Option<Fence> = None;
        for c in self.comp_timing.iter() {
            if c.vm_id == vm_id && !shim::fence_is_signaled(c.fence.raw()) {
                let started_ns = c.published_ns.max(c.slot.retired_at_ns());
                if classic_compute_is_long(c.owner.ewma_us(), started_ns, now_mono) {
                    blocker = Some(c.fence.clone());
                }
            }
        }
        blocker
    }

    /// Whether `queue` published the active compute `fence`. The queues of a VM can share a
    /// pipe, so the fence context does not tell.
    pub(crate) fn published_by(&self, queue: u32, fence: &Fence) -> bool {
        self.comp_timing.iter().any(|c| c.queue == queue && c.fence.raw() == fence.raw())
    }

    fn prune_drain(&mut self, now: u64) {
        let Some(d) = self.drain_for.as_mut() else { return; };
        if d.waits.as_ref().is_some_and(|f| shim::fence_is_signaled(f.raw())) {
            d.waits = None;
            d.since = now;
        }
        let sleeping = self.waiting.iter().any(|w| w.queue == d.queue && w.gate.is_some());
        if !sleeping && !classic_waiter_live(d.waits.as_ref().map(|_| false), d.since, now) {
            self.drain_for = None;
        }
    }

    pub(crate) fn note_contention(&mut self, now: u64) {
        self.contended_ns = Some(now);
    }

    pub(crate) fn is_contended(&self, now: u64) -> bool {
        classic_share_contended(self.contended_ns, now)
    }

    /// Whether a fresh/unwoken arrival of `queue`/`kind` conflicts with another queue's active
    /// woken grace window (`gate.is_none()` within `CLASSIC_WAITER_GRACE_NS`).
    pub(crate) fn has_woken_conflict(
        &self,
        queue: u32,
        kind: ClassicWaitKind,
        now: u64,
    ) -> bool {
        if self
            .waiting
            .iter()
            .any(|w| w.queue == queue && w.gate.is_none())
        {
            return false;
        }
        self.waiting.iter().any(|o| {
            o.queue != queue
                && o.gate.is_none()
                && now.saturating_sub(o.since) < CLASSIC_WAITER_GRACE_NS
                && !(o.kind.concurrent_render() && kind.concurrent_render())
        })
    }

    /// Whether a Classic compute claim of `vm_id` must yield to a conflicting waiting queue:
    /// - Yields to any conflicting waiter holding active woken grace (`gate.is_none()`) unless
    ///   `turn.queue` itself was just woken.
    /// - While contended (`is_contended(now)`), yields to any other VM's waiting queue with
    ///   equal or higher effective priority that is ahead of `turn.queue` (or any such waiter
    ///   when `turn.queue` is not yet in `waiting`), so a compute stream released from the
    ///   share cap cannot reclaim the engine ahead of a waiting peer VM for
    ///   `CLASSIC_AGE_TURNS` publications.
    /// - When `is_long` is true on a chip that separates same-VM renders from long compute,
    ///   also yields to any waiting or woken same-VM non-long queue (renders or short compute)
    ///   with equal or higher effective priority ahead of `turn.queue`, preventing long compute
    ///   from starving same-VM work after `long_compute_gap_ns` expires.
    /// - While contended, same-VM short queues rotate with short peers and long queues
    ///   with long peers by effective priority, then arrival order, letting the depth-2
    ///   pipeline drain for a directed handoff.
    /// - While contended, a short compute claimant still runs ahead of a freshly parked
    ///   equal-priority same-VM `LongCompute` waiter (preserving render-adjacent compute
    ///   blits), but yields to a same-VM `LongCompute` waiter with strictly higher effective
    ///   priority, or one that has aged by at least `CLASSIC_AGE_TURNS` publications to equal
    ///   effective priority, bounding short-to-long starvation.
    pub(crate) fn compute_yields_to_waiter(
        &self,
        turn: ClassicTurn,
        vm_id: u32,
        is_long: bool,
        now: u64,
    ) -> bool {
        let me = self.waiting.iter().find(|w| w.queue == turn.queue);
        if me.is_some_and(|m| m.gate.is_none()) {
            return false;
        }
        let my_waited = me.map_or(0, |m| self.pub_turn.saturating_sub(m.since_turn));
        let my_eff = classic_effective_prio(turn.prio, my_waited);
        let contended = self.is_contended(now);
        self.waiting.iter().any(|w| {
            if w.queue == turn.queue {
                return false;
            }
            let w_waited = self.pub_turn.saturating_sub(w.since_turn);
            let w_eff = classic_effective_prio(w.prio, w_waited);
            let same_vm_long_yield = is_long
                && w.vm_id == vm_id
                && !matches!(w.kind, ClassicWaitKind::LongCompute { .. });
            let same_vm_contended_comp = contended
                && w.vm_id == vm_id
                && (matches!(w.kind, ClassicWaitKind::Compute { .. })
                    || (is_long && matches!(w.kind, ClassicWaitKind::LongCompute { .. })));
            let same_vm_short_to_long = contended
                && !is_long
                && w.vm_id == vm_id
                && matches!(w.kind, ClassicWaitKind::LongCompute { .. })
                && (w_eff < my_eff || (w_eff == my_eff && w_waited >= CLASSIC_AGE_TURNS));
            if w.vm_id == vm_id
                && !same_vm_long_yield
                && !same_vm_contended_comp
                && !same_vm_short_to_long
            {
                return false;
            }
            if w.gate.is_none() && now.saturating_sub(w.since) < CLASSIC_WAITER_GRACE_NS {
                return true;
            }
            if !contended && !same_vm_long_yield {
                return false;
            }
            if w_eff < my_eff {
                return true;
            }
            w_eff == my_eff && me.is_none_or(|m| w.seq < m.seq)
        })
    }

    /// Whether a Classic render claim of `vm_id` must yield to a conflicting waiting queue:
    /// - Yields to any conflicting waiter holding active woken grace (`gate.is_none()`) unless
    ///   `turn.queue` itself was just woken (subsuming `has_woken_conflict`).
    /// - While contended (`is_contended(now)`), yields to any conflicting peer-VM waiter
    ///   (`Compute`, `LongCompute`, `Mesh`, `InitBM`, or any peer waiter when this render is
    ///   `mesh || initbm`) with strictly higher effective priority, or equal effective priority
    ///   ahead of `turn.queue` (or any such waiter when `turn.queue` is not yet in `waiting`),
    ///   preventing a continuous render stream from starving peer-VM commands for
    ///   `CLASSIC_AGE_TURNS` render publications while preserving concurrent non-mesh renders.
    /// - When `self.sep_long` separates same-VM renders from long compute and the tracker is
    ///   contended, yields to a same-VM `LongCompute` waiter with strictly higher effective
    ///   priority, or one that has aged by at least `CLASSIC_AGE_TURNS` publications to equal
    ///   effective priority ahead of `turn.queue`, bounding same-VM render-to-long starvation.
    pub(crate) fn render_yields_to_waiter(
        &self,
        turn: ClassicTurn,
        vm_id: u32,
        mesh: bool,
        initbm: bool,
        now: u64,
    ) -> bool {
        if self.waiting.is_empty() {
            return false;
        }
        let kind = ClassicWaitKind::Render { mesh, initbm };
        if self.has_woken_conflict(turn.queue, kind, now) {
            return true;
        }
        if !self.is_contended(now) {
            return false;
        }
        let me = self.waiting.iter().find(|w| w.queue == turn.queue);
        if me.is_some_and(|m| m.gate.is_none()) {
            return false;
        }
        let my_waited = me.map_or(0, |m| self.pub_turn.saturating_sub(m.since_turn));
        let my_eff = classic_effective_prio(turn.prio, my_waited);
        self.waiting.iter().any(|w| {
            if w.queue == turn.queue || w.gate.is_none() {
                return false;
            }
            if w.kind.concurrent_render() && kind.concurrent_render() {
                return false;
            }
            let w_waited = self.pub_turn.saturating_sub(w.since_turn);
            let w_eff = classic_effective_prio(w.prio, w_waited);
            let same_vm_long = self.sep_long
                && w.vm_id == vm_id
                && matches!(w.kind, ClassicWaitKind::LongCompute { .. });
            if w.vm_id == vm_id && !same_vm_long {
                return false;
            }
            if same_vm_long {
                return w_eff < my_eff
                    || (w_eff == my_eff
                        && w_waited >= CLASSIC_AGE_TURNS
                        && me.is_none_or(|m| w.seq < m.seq));
            }
            if w_eff < my_eff {
                return true;
            }
            w_eff == my_eff && me.is_none_or(|m| w.seq < m.seq)
        })
    }

    pub(crate) fn drain_holder(&mut self, queue: u32, now: u64) -> bool {
        self.prune_drain(now);
        self.drain_for.as_ref().is_some_and(|d| d.queue != queue)
    }

    fn is_drain_owner(&self, queue: u32) -> bool {
        self.drain_for.as_ref().is_some_and(|d| d.queue == queue)
    }

    pub(crate) fn hold_drain(&mut self, turn: ClassicTurn, waits: Option<Fence>, now: u64) {
        self.drain_for = Some(ClassicDrain {
            queue: turn.queue,
            waits,
            since: now,
        });
    }

    pub(crate) fn release_drain(&mut self, queue: u32) {
        if self.drain_for.as_ref().is_some_and(|w| w.queue == queue) { self.drain_for = None; }
    }

    pub(crate) fn initbm_blocker(&mut self) -> Option<Fence> {
        if self.initbm.as_ref().is_some_and(|f| shim::fence_is_signaled(f.raw())) {
            self.initbm = None;
        }
        self.initbm.clone()
    }

    pub(crate) fn engine_busy(&mut self, to_wait: &mut Option<Fence>) -> bool {
        for list in [&mut self.active_comps, &mut self.active_renders] {
            sweep_signaled(list);
            if let Some((_, f)) = list.last() {
                *to_wait = Some(f.clone());
            }
        }
        to_wait.is_some() || !self.pub_comps.is_empty() || !self.pub_renders.is_empty()
    }

    fn prune_waiters(&mut self, now: u64) {
        let mut i = 0usize;
        while i < self.waiting.len() {
            let w = &self.waiting[i];
            // Never drop a waiter still sleeping on its directed gate fence.
            if w.gate.is_some() || classic_waiter_live(None, w.since, now) {
                i += 1;
            } else {
                let _ = self.waiting.swap_remove(i);
            }
        }
    }

    /// Register or refresh `turn.queue` and return its directed wake gate fence
    /// (falling back to `fallback` only on atomic OOM).
    pub(crate) fn register_waiter(
        &mut self,
        turn: ClassicTurn,
        vm_id: u32,
        kind: ClassicWaitKind,
        fallback: Option<Fence>,
        now: u64,
    ) -> Option<Fence> {
        self.register_waiter_ewma(turn, vm_id, kind, 0, fallback, now)
    }

    pub(crate) fn register_waiter_ewma(
        &mut self,
        turn: ClassicTurn,
        vm_id: u32,
        kind: ClassicWaitKind,
        ewma_us: u32,
        fallback: Option<Fence>,
        now: u64,
    ) -> Option<Fence> {
        if let Some(w) = self.waiting.iter_mut().find(|w| w.queue == turn.queue) {
            w.vm_id = vm_id;
            w.prio = turn.prio;
            w.kind = kind;
            w.ewma_us = ewma_us;
            w.since = now;
            if w.gate
                .as_ref()
                .is_some_and(|f| !shim::fence_is_signaled(f.raw()))
            {
                return w.gate.clone();
            }
            let gate = Self::alloc_gate(&self.gate_ctx);
            w.gate = gate.clone();
            return gate.or(fallback);
        }
        let Some(gate) = Self::alloc_gate(&self.gate_ctx) else {
            return fallback;
        };
        let seq = self.next_waiter_seq;
        self.next_waiter_seq = self.next_waiter_seq.wrapping_add(1).max(1);
        let waiter = ClassicWaiter {
            queue: turn.queue,
            vm_id,
            prio: turn.prio,
            seq,
            kind,
            ewma_us,
            gate: Some(gate.clone()),
            since: now,
            since_turn: self.pub_turn,
        };
        if self.waiting.push_within_capacity(waiter).is_ok() {
            Some(gate)
        } else {
            gate.signal();
            fallback
        }
    }

    fn remove_waiter(&mut self, queue: u32) -> Option<Fence> {
        let mut own = None;
        let mut i = 0usize;
        while i < self.waiting.len() {
            if self.waiting[i].queue == queue {
                own = self.waiting.swap_remove(i).gate;
            } else {
                i += 1;
            }
        }
        own
    }

    fn compute_waiter_blocked(
        &self,
        vm_id: u32,
        peer_waiting: bool,
        is_long: bool,
        ewma_us: u32,
        now: u64,
    ) -> bool {
        let own_active = self.active_comps.iter().filter(|(id, _)| *id == vm_id).count();
        let own_pub = self.pub_comps.iter().filter(|&&id| id == vm_id).count();
        classic_compute_share_capped(
            self.is_contended(now),
            peer_waiting,
            is_long,
            ewma_us,
            own_active.saturating_add(own_pub),
        )
    }

    fn waiter_blocked(&self, w: &ClassicWaiter, now: u64) -> bool {
        if self.initbm.is_some() {
            return true;
        }
        if self.drain_for.as_ref().is_some_and(|d| d.queue != w.queue) {
            return true;
        }
        if !self.is_drain_owner(w.queue)
            && self.outranked(ClassicTurn { queue: w.queue, prio: w.prio }, w.vm_id)
        {
            return true;
        }
        let woken_conflict = self.waiting.iter().any(|o| {
            o.queue != w.queue
                && o.gate.is_none()
                && now.saturating_sub(o.since) < CLASSIC_WAITER_GRACE_NS
                && !(o.kind.concurrent_render() && w.kind.concurrent_render())
        });
        if woken_conflict {
            return true;
        }
        let other_fences = |list: &KVec<(u32, Fence)>| list.iter().any(|(id, _)| *id != w.vm_id);
        let other_pub = |list: &KVec<u32>| list.iter().any(|&id| id != w.vm_id);
        match w.kind {
            ClassicWaitKind::Compute { rt } => {
                if other_fences(&self.active_comps)
                    || other_fences(&self.active_renders)
                    || other_pub(&self.pub_comps)
                    || other_pub(&self.pub_renders)
                {
                    return true;
                }
                let contended_blocker = self.waiting.iter().any(|o| {
                    o.vm_id != w.vm_id
                        || (o.queue != w.queue
                            && matches!(o.kind, ClassicWaitKind::LongCompute { .. }))
                });
                if self.compute_waiter_blocked(w.vm_id, contended_blocker, false, w.ewma_us, now) {
                    return true;
                }
                if rt {
                    self.active_comps.iter().any(|(id, _)| *id == w.vm_id)
                } else {
                    self.active_rt.iter().any(|(id, _)| *id == w.vm_id)
                        || self.pub_rt.contains(&w.vm_id)
                }
            }
            ClassicWaitKind::LongCompute { rt } => {
                if other_fences(&self.active_comps)
                    || other_pub(&self.pub_comps)
                    || !self.active_renders.is_empty()
                    || !self.pub_renders.is_empty()
                {
                    return true;
                }
                let peer_waiting = self.waiting.iter().any(|o| o.vm_id != w.vm_id);
                if self.compute_waiter_blocked(
                    w.vm_id,
                    peer_waiting,
                    true,
                    CLASSIC_CONTENDED_BUDGET_US,
                    now,
                ) {
                    return true;
                }
                if self.long_compute_gap_ns != 0
                    && crate::fence::now_ns() < self.long_compute_gap_ns
                    && self.waiting.iter().any(|o| {
                        o.queue != w.queue && !matches!(o.kind, ClassicWaitKind::LongCompute { .. })
                    })
                {
                    return true;
                }
                if rt {
                    self.active_comps.iter().any(|(id, _)| *id == w.vm_id)
                } else {
                    self.active_rt.iter().any(|(id, _)| *id == w.vm_id)
                        || self.pub_rt.contains(&w.vm_id)
                }
            }
            ClassicWaitKind::Render { mesh, initbm } => {
                if initbm
                    && (!self.active_comps.is_empty()
                        || !self.active_renders.is_empty()
                        || !self.pub_comps.is_empty()
                        || !self.pub_renders.is_empty())
                {
                    return true;
                }
                if other_fences(&self.active_comps)
                    || other_pub(&self.pub_comps)
                    || (self.sep_long
                        && (self.pub_long_comps.contains(&w.vm_id)
                            || (!self.comp_timing.is_empty()
                                && self
                                    .same_vm_long_compute(w.vm_id, crate::fence::now_ns())
                                    .is_some())))
                {
                    return true;
                }
                if !self.is_drain_owner(w.queue)
                    && self.render_yields_to_waiter(
                        ClassicTurn { queue: w.queue, prio: w.prio },
                        w.vm_id,
                        mesh,
                        initbm,
                        now,
                    )
                {
                    return true;
                }
                if mesh {
                    other_fences(&self.active_renders) || other_pub(&self.pub_renders)
                } else {
                    other_fences(&self.active_mesh) || other_pub(&self.pub_mesh)
                }
            }
        }
    }

    /// Returns true while at least one waiter is parked on its directed gate.
    pub(crate) fn has_pending_waiters(&self) -> bool {
        self.waiting.iter().any(|w| w.gate.is_some())
    }

    /// Returns the remaining nanoseconds until the earliest grace reservation
    /// expires while at least one waiter is sleeping on its directed gate, or
    /// `Some(0)` if a sleeping waiter is already unblocked (for example after a
    /// bounded wake batch). Returns `None` when no waiter is sleeping on a gate
    /// or every sleeping waiter is blocked solely by active hardware/publish work.
    /// While the long-compute gap alone keeps an idle engine from a sleeping `LongCompute`
    /// waiter, returns the time left in the gap (at most one grace period).
    pub(crate) fn next_grace_delay_ns(&self, now: u64) -> Option<u64> {
        if !self.has_pending_waiters() {
            return None;
        }
        let mut min_rem: Option<u64> = None;
        let mut note = |since: u64| {
            let rem = since
                .saturating_add(CLASSIC_WAITER_GRACE_NS)
                .saturating_sub(now);
            min_rem = Some(min_rem.map_or(rem, |cur| cur.min(rem)));
        };
        for w in self.waiting.iter() {
            if w.gate.is_none() {
                note(w.since);
            }
        }
        if let Some(d) = self.drain_for.as_ref() {
            let sleeping = self
                .waiting
                .iter()
                .any(|w| w.queue == d.queue && w.gate.is_some());
            if !sleeping && d.waits.as_ref().is_none_or(|f| shim::fence_is_signaled(f.raw())) {
                note(d.since);
            }
        }
        if min_rem.is_some() {
            return min_rem;
        }
        // Read before the check below, so a gap that ends in between is not missed.
        let gap = self.long_compute_gap_ns.saturating_sub(crate::fence::now_ns());
        if self
            .waiting
            .iter()
            .any(|w| w.gate.is_some() && !self.waiter_blocked(w, now))
        {
            return Some(0);
        }
        // With the engine idle, nothing retires to end the long-compute gap for a sleeping
        // LongCompute waiter. Capped, so a pending gap timer never delays a grace expiry.
        let idle = self.active_comps.is_empty()
            && self.active_renders.is_empty()
            && self.pub_comps.is_empty()
            && self.pub_renders.is_empty();
        (idle
            && gap != 0
            && self
                .waiting
                .iter()
                .any(|w| w.gate.is_some() && matches!(w.kind, ClassicWaitKind::LongCompute { .. })))
        .then(|| gap.min(CLASSIC_WAITER_GRACE_NS))
    }

    fn take_one_wake_locked(&mut self, now: u64) -> Option<Fence> {
        let mut best: Option<(usize, u8, u64)> = None;
        for (idx, w) in self.waiting.iter().enumerate() {
            if w.gate.is_none() || self.waiter_blocked(w, now) {
                continue;
            }
            let eff = classic_effective_prio(w.prio, self.pub_turn.saturating_sub(w.since_turn));
            if best.is_none_or(|(_, bp, bs)| (eff, w.seq) < (bp, bs)) {
                best = Some((idx, eff, w.seq));
            }
        }
        let (idx, _, _) = best?;
        let w = &mut self.waiting[idx];
        w.since = now;
        w.gate.take()
    }

    /// Select and pop directed gate fences for all mutually compatible
    /// highest-priority, earliest-queued eligible waiters (up to `out.len()`),
    /// returning `(count, next_grace_delay_ns)`. Caller signals `out[..count]`
    /// and arms the grace-expiry timer after releasing the lock.
    pub(crate) fn take_next_wakes(
        &mut self,
        now: u64,
        out: &mut [Option<Fence>],
    ) -> (usize, Option<u64>) {
        self.sweep_active();
        self.prune_drain(now);
        self.prune_waiters(now);
        let mut n = 0usize;
        while n < out.len() {
            let Some(gate) = self.take_one_wake_locked(now) else {
                break;
            };
            out[n] = Some(gate);
            n += 1;
        }
        (n, self.next_grace_delay_ns(now))
    }

    /// Select and pop the directed gate fence of the single highest-priority,
    /// earliest-queued eligible waiter. Caller signals the returned fence
    /// after releasing the lock.
    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn take_next_wake(&mut self, now: u64) -> Option<Fence> {
        let mut gate = [None];
        self.take_next_wakes(now, &mut gate);
        gate[0].take()
    }

    /// Broadcast drain for error/reset/recovery/S2R/shutdown: clears `drain_for`
    /// and drains up to `out.len()` waiter gates without allocating.
    pub(crate) fn drain_all_gates(&mut self, out: &mut [Option<Fence>]) -> usize {
        self.drain_for = None;
        let mut n = 0usize;
        while n < out.len() {
            let Some(w) = self.waiting.pop() else { break; };
            if let Some(gate) = w.gate {
                out[n] = Some(gate);
                n += 1;
            }
        }
        n
    }

    pub(crate) fn forget_waiter_batch(
        &mut self,
        queue: u32,
        now: u64,
        out: &mut [Option<Fence>],
    ) -> (Option<Fence>, usize, Option<u64>) {
        self.release_drain(queue);
        let own = self.remove_waiter(queue);
        let (n, delay) = self.take_next_wakes(now, out);
        (own, n, delay)
    }

    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn forget_waiter(&mut self, queue: u32, now: u64) -> (Option<Fence>, Option<Fence>) {
        let mut gate = [None];
        let (own, _, _) = self.forget_waiter_batch(queue, now, &mut gate);
        (own, gate[0].take())
    }

    /// A publishing claim counts against the budget even before it has a fence.
    /// Wait for the first free slot to refill the pipeline, or drain for a peer.
    pub(crate) fn compute_share_blocker(
        &self,
        vm_id: u32,
        peer_waiting: bool,
        is_long: bool,
        ewma_us: u32,
        now: u64,
    ) -> Option<Option<Fence>> {
        let contended = self.is_contended(now);
        if !contended && !peer_waiting {
            return None;
        }
        let mut own_active = 0usize;
        let mut oldest_own_comp = None;
        let mut newest_own_comp = None;
        for (id, f) in &self.active_comps {
            if *id == vm_id && !shim::fence_is_signaled(f.raw()) {
                own_active += 1;
                oldest_own_comp.get_or_insert(f);
                newest_own_comp = Some(f);
            }
        }
        let own_pub = self.pub_comps.iter().filter(|&&id| id == vm_id).count();
        let own_flights = own_active.saturating_add(own_pub);
        if !classic_compute_share_capped(contended, peer_waiting, is_long, ewma_us, own_flights) {
            return None;
        }
        let wait_fence = if peer_waiting { newest_own_comp } else { oldest_own_comp };
        Some(wait_fence.cloned())
    }

    /// Check same-VM compute blockers (`rt_compute_blocker`, `pub_rt`,
    /// `vm_pipe_blocker`) that do not park on a `ClassicEngineTrack` gate.
    pub(crate) fn compute_local_blocker(
        &mut self,
        vm_id: u32,
        pipe: u64,
        rt: bool,
        limit: usize,
        now: u64,
    ) -> Option<Option<Fence>> {
        sweep_signaled(&mut self.active_comps);
        sweep_signaled(&mut self.active_rt);
        // The pipe limit allows reuse of the same pipe. Keep contended RT at one flight.
        if rt && self.is_contended(now) {
            if let Some((_, f)) = self.active_comps.iter().find(|(id, _)| *id == vm_id) {
                return Some(Some(f.clone()));
            }
        }
        if let Some(f) = rt_compute_blocker(&self.active_comps, &self.active_rt, vm_id, rt) {
            return Some(Some(f));
        }
        if !rt && self.pub_rt.contains(&vm_id) {
            return Some(None);
        }
        vm_pipe_blocker(&self.active_comps, &self.pub_comps, vm_id, pipe, limit)
    }

    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn note_compute_for_test(&mut self, vm_id: u32, fence: Fence, rt: bool) -> Result {
        if rt {
            self.active_rt.push((vm_id, fence.clone()), GFP_KERNEL)?;
        }
        self.active_comps.push((vm_id, fence), GFP_KERNEL)?;
        Ok(())
    }

    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn note_render_for_test(
        &mut self, vm_id: u32, fence: Fence, mesh: bool, initbm: bool,
    ) -> Result {
        self.active_renders.reserve(1, GFP_KERNEL)?;
        if mesh {
            self.active_mesh.reserve(1, GFP_KERNEL)?;
        }
        self.note_render(vm_id, &fence, mesh, initbm);
        Ok(())
    }

    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn waiter_count_for_test(&self) -> usize {
        self.waiting.len()
    }

    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn set_sep_long_for_test(&mut self, sep_long: bool) {
        self.sep_long = sep_long;
    }

    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn set_long_compute_gap_for_test(&mut self, deadline_ns: u64) {
        self.long_compute_gap_ns = deadline_ns;
    }

    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn advance_pub_turn_for_test(&mut self, turns: u64) {
        self.pub_turn = self.pub_turn.wrapping_add(turns);
    }

    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn note_comp_timing_for_test(&mut self, timing: ClassicCompTiming) -> Result {
        self.comp_timing.push(timing, GFP_KERNEL)?;
        Ok(())
    }

    pub(crate) fn outranked(&self, turn: ClassicTurn, vm_id: u32) -> bool {
        let my_waited = self
            .waiting
            .iter()
            .find(|w| w.queue == turn.queue)
            .map_or(0, |w| self.pub_turn.saturating_sub(w.since_turn));
        let my_eff = classic_effective_prio(turn.prio, my_waited);
        classic_outranked(
            vm_id,
            my_eff,
            self.waiting.iter().map(|w| {
                (
                    w.vm_id,
                    classic_effective_prio(w.prio, self.pub_turn.saturating_sub(w.since_turn)),
                )
            }),
        )
    }

    pub(crate) fn render_blockers(
        &mut self, vm_id: u32, mesh: bool, to_wait: &mut Option<Fence>,
    ) -> bool {
        other_vms_fences(&mut self.active_comps, vm_id, to_wait);
        if mesh {
            other_vms_fences(&mut self.active_renders, vm_id, to_wait);
        } else { other_vms_fences(&mut self.active_mesh, vm_id, to_wait); }
        let other = |list: &KVec<u32>| list.iter().any(|&id| id != vm_id);
        other(&self.pub_comps) || other(&self.pub_mesh) || (mesh && other(&self.pub_renders))
    }

    // Called under classic_engine_track's IRQ spinlock. Reserve a fence slot for
    // every pending publisher before recording either half of a paired claim.
    pub(super) fn claim(
        vm_id: u32, active: &KVec<(u32, Fence)>, pending: &mut KVec<u32>,
        extra: Option<(&KVec<(u32, Fence)>, &mut KVec<u32>)>,
    ) -> Result {
        if active.capacity() - active.len() <= pending.len()
            || pending.len() == pending.capacity() {
            return Err(ENOMEM);
        }
        if let Some((special, claims)) = extra {
            if special.capacity() - special.len() <= claims.len() { return Err(ENOMEM); }
            claims.push_within_capacity(vm_id).map_err(|_| ENOMEM)?;
        }
        pending.push_within_capacity(vm_id).map_err(|_| ENOMEM)
    }

    pub(crate) fn claim_render(&mut self, vm_id: u32, mesh: bool) -> Result {
        Self::claim(
            vm_id, &self.active_renders, &mut self.pub_renders,
            mesh.then_some((&self.active_mesh, &mut self.pub_mesh)),
        )
    }

    pub(crate) fn claim_compute(&mut self, vm_id: u32, rt: bool, long_compute: bool) -> Result {
        if self.comp_timing.capacity() - self.comp_timing.len() <= self.pub_comps.len() {
            return Err(ENOMEM);
        }
        if long_compute && self.pub_long_comps.len() == self.pub_long_comps.capacity() {
            return Err(ENOMEM);
        }
        Self::claim(
            vm_id, &self.active_comps, &mut self.pub_comps,
            rt.then_some((&self.active_rt, &mut self.pub_rt)),
        )?;
        if long_compute {
            let _ = self.pub_long_comps.push_within_capacity(vm_id);
        }
        Ok(())
    }

    pub(crate) fn release_render(&mut self, vm_id: u32, mesh: bool) {
        remove_vm(&mut self.pub_renders, vm_id);
        if mesh { remove_vm(&mut self.pub_mesh, vm_id); }
    }

    pub(crate) fn note_compute_locked(
        &mut self,
        sep_long: bool,
        rt: bool,
        timing: ClassicCompTiming,
    ) {
        self.sep_long = sep_long;
        sweep_signaled(&mut self.active_comps);
        self.prune_comp_timing(timing.published_ns);
        let (vm_id, fence) = (timing.vm_id, timing.fence.clone());
        if rt {
            sweep_signaled(&mut self.active_rt);
            let _ = self.active_rt.push_within_capacity((vm_id, fence.clone()));
        }
        self.pub_turn = self.pub_turn.wrapping_add(1);
        let _ = self.comp_timing.push_within_capacity(timing);
        let _ = self.active_comps.push_within_capacity((vm_id, fence));
    }

    pub(crate) fn note_render(&mut self, vm_id: u32, fence: &Fence, mesh: bool, initbm: bool) {
        self.pub_turn = self.pub_turn.wrapping_add(1);
        note_newest(&mut self.active_renders, vm_id, fence);
        if mesh { note_newest(&mut self.active_mesh, vm_id, fence); }
        if initbm { self.initbm = Some(fence.clone()); }
    }
}

fn remove_vm(list: &mut KVec<u32>, vm_id: u32) {
    if let Some(pos) = list.iter().position(|&id| id == vm_id) { let _ = list.swap_remove(pos); }
}

pub(super) const KICK_GATE_DRAIN_MS: u32 = 5000;

pub(crate) fn vm_pipe_blocker(
    active: &[(u32, Fence)], claims: &[u32], vm_id: u32, pipe: u64, limit: usize,
) -> Option<Option<Fence>> {
    let mut others: [(u64, u64, Option<&Fence>); crate::chip::CLASSIC_VM_COMPUTE_PIPES] =
        [(0, 0, None); crate::chip::CLASSIC_VM_COMPUTE_PIPES];
    let mut n = 0;
    for (_, f) in active.iter().filter(|e| e.0 == vm_id) {
        let (ctx, seqno) = shim::fence_context_seqno(f.raw());
        if ctx == pipe { return None; }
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

pub(crate) fn rt_compute_blocker(
    active: &[(u32, Fence)], active_rt: &[(u32, Fence)], vm_id: u32, rt: bool,
) -> Option<Fence> {
    let is_rt = |f: &Fence| active_rt.iter().any(|(_, r)| r.raw() == f.raw());
    active.iter().filter(|(id, f)| *id == vm_id && !shim::fence_is_signaled(f.raw()))
        .find(|(_, f)| is_rt(f) != rt).map(|(_, f)| f.clone())
}

pub(crate) struct ScsBinding {
    pub(super) bound: Option<Arc<crate::vm::ClassicScsFw>>,
    replaced: Option<(Arc<crate::vm::ClassicScsFw>, Fence)>,
}

impl ScsBinding {
    pub(crate) const NONE: Self = Self { bound: None, replaced: None };

    pub(crate) fn bound_ptr(&self) -> u64 {
        self.bound.as_ref().map_or(0, |b| Arc::as_ptr(b) as usize as u64)
    }

    pub(crate) fn has_replaced(&self) -> bool {
        self.replaced.is_some()
    }

    pub(crate) fn bind(
        &mut self, page: &Arc<crate::vm::ClassicScsFw>, fence: &Fence,
    ) -> Option<Arc<crate::vm::ClassicScsFw>> {
        let mut freed = None;
        if self.replaced.as_ref().is_some_and(|(_, f)| shim::fence_is_signaled(f.raw())) {
            freed = self.replaced.take().map(|(p, _)| p);
        }
        if self.bound.as_ref().is_some_and(|b| Arc::ptr_eq(b, page)) { return freed; }
        if let Some(old) = self.bound.replace(page.clone()) {
            if self.replaced.is_none() {
                self.replaced = Some((old, fence.clone()));
            } else { core::mem::forget(old); }
        }
        freed
    }
}

pub(crate) const fn classic_long_deadline_ms(ms: u32) -> u32 {
    const LONG_DEADLINE_MS: u32 = 10_000;
    if ms == 0 || ms >= LONG_DEADLINE_MS { ms } else { LONG_DEADLINE_MS }
}

#[derive(Clone)]
pub(crate) enum MeshAdmission {
    Admitted,
    Behind(Option<Fence>),
}

pub(crate) fn mesh_behind(fence: Option<Fence>, from_kick: bool) -> Option<MeshAdmission> {
    match fence {
        Some(f) => Some(MeshAdmission::Behind(Some(f))),
        None if from_kick => Some(MeshAdmission::Behind(None)),
        None => None,
    }
}

/// Asks `refused_by`, which names the job in the way, until the command is admitted or the caller
/// has a fence to wait for. `before_wait` runs right before each sleep on a job that is not
/// committed yet: its submitter may need what the caller holds, such as the kick gate of a
/// deferred doorbell.
pub(crate) fn admit_or_wait(
    wait_ms: u32, from_kick: bool, mut before_wait: impl FnMut(),
    mut refused_by: impl FnMut() -> Result<Option<Job>>,
) -> Result<MeshAdmission> {
    loop {
        let Some(other) = refused_by()? else { return Ok(MeshAdmission::Admitted); };
        if let Some(behind) = mesh_behind(other.fence(), from_kick) { return Ok(behind); }
        before_wait();
        other.wait_committed(wait_ms)?;
    }
}

const CLASSIC_WAKE_BATCH: usize = 16;

enum ClassicBegin {
    Held,
    Blocked(Option<Fence>),
}

pub(crate) enum ClassicClaim<'a> {
    Held(ClassicSubmitGuard<'a>),
    Blocked(Option<Fence>),
}

pub(crate) struct ClassicSubmitGuard<'a> {
    fw: &'a Firmware,
    vm_id: u32,
    queue: u32,
    is_compute: bool,
    mesh: bool,
    rt: bool,
    long_compute: bool,
    released: bool,
}

impl ClassicSubmitGuard<'_> {
    fn release_locked(&self, tr: &mut ClassicEngineTrack) {
        if self.is_compute {
            remove_vm(&mut tr.pub_comps, self.vm_id);
            if self.rt { remove_vm(&mut tr.pub_rt, self.vm_id); }
            if self.long_compute { remove_vm(&mut tr.pub_long_comps, self.vm_id); }
        } else {
            tr.release_render(self.vm_id, self.mesh);
        }
    }

    fn wake_locked(
        &self,
        tr: &mut ClassicEngineTrack,
        wakes: &mut [Option<Fence>; CLASSIC_WAKE_BATCH],
    ) -> (usize, Option<u64>) {
        if tr.waiting.is_empty() {
            return (0, None);
        }
        let res = tr.take_next_wakes(shim::timer_ns(), wakes);
        self.fw.sync_classic_waiter_count(tr);
        res
    }

    pub(crate) fn finish_compute(
        mut self, fence: Fence, slot: &Arc<StampSlot>, owner: &Arc<ComputeOwner>,
    ) {
        debug_assert!(self.is_compute);
        self.released = true;
        let timing = ClassicCompTiming {
            vm_id: self.vm_id,
            queue: self.queue,
            fence,
            slot: slot.clone(),
            owner: owner.clone(),
            published_ns: crate::fence::now_ns(),
        };
        let mut wakes: [Option<Fence>; CLASSIC_WAKE_BATCH] =
            [const { None }; CLASSIC_WAKE_BATCH];
        let (wake_n, grace_delay) = {
            let mut tr = self.fw.classic_engine_track.lock();
            tr.note_compute_locked(
                !self.fw.spec.render_beside_long_compute,
                self.rt,
                timing,
            );
            self.release_locked(&mut tr);
            self.wake_locked(&mut tr, &mut wakes)
        };
        for f in wakes[..wake_n].iter().flatten() { f.signal(); }
        self.fw.arm_classic_waiter_grace(grace_delay);
    }

    pub(crate) fn finish_render(mut self, fence: Fence, initbm: bool) {
        debug_assert!(!self.is_compute);
        self.released = true;
        let mut wakes: [Option<Fence>; CLASSIC_WAKE_BATCH] =
            [const { None }; CLASSIC_WAKE_BATCH];
        let (wake_n, grace_delay) = {
            let mut tr = self.fw.classic_engine_track.lock();
            tr.note_render(self.vm_id, &fence, self.mesh, initbm);
            self.release_locked(&mut tr);
            self.wake_locked(&mut tr, &mut wakes)
        };
        for f in wakes[..wake_n].iter().flatten() { f.signal(); }
        self.fw.arm_classic_waiter_grace(grace_delay);
    }
}

impl Drop for ClassicSubmitGuard<'_> {
    fn drop(&mut self) {
        if self.released {
            return;
        }
        let mut wakes: [Option<Fence>; CLASSIC_WAKE_BATCH] =
            [const { None }; CLASSIC_WAKE_BATCH];
        let (wake_n, grace_delay) = {
            let mut tr = self.fw.classic_engine_track.lock();
            self.release_locked(&mut tr);
            self.wake_locked(&mut tr, &mut wakes)
        };
        for f in wakes[..wake_n].iter().flatten() { f.signal(); }
        self.fw.arm_classic_waiter_grace(grace_delay);
    }
}

#[derive(Copy, Clone, PartialEq, Eq, Debug)]
pub(crate) enum KickGateStep {
    Enter,
    Keep,
    Wait,
    /// The work fails with `EIO`.
    Refuse,
}

pub(crate) const fn kick_gate_step(recovering: bool, from_kick: bool) -> KickGateStep {
    match (recovering, from_kick) {
        (false, _) => KickGateStep::Enter,
        (true, true) => KickGateStep::Keep,
        (true, false) => KickGateStep::Wait,
    }
}

/// What a caller of the kick gate does while the driver stops the GPU for a system sleep.
#[derive(Copy, Clone, PartialEq, Eq, Debug)]
pub(crate) enum AtSleep {
    Leave,
    Wait,
    /// Answers firmware for work it already has. The drain waits for that work, so the gate stays
    /// open to this caller until the drain is over.
    ServeDrain,
}

/// `paused`: no new work goes to firmware. `drained`: firmware has none left either. `refused`: a
/// refused sleep left firmware stopped with user space running, and nothing says when it is back.
pub(crate) const fn kick_gate_sleep_step(
    paused: bool, drained: bool, refused: bool, at_sleep: AtSleep,
) -> KickGateStep {
    match (paused, at_sleep) {
        (false, _) => KickGateStep::Enter,
        _ if refused => KickGateStep::Refuse,
        (true, AtSleep::ServeDrain) if !drained => KickGateStep::Enter,
        (true, AtSleep::Leave | AtSleep::ServeDrain) => KickGateStep::Keep,
        (true, AtSleep::Wait) => KickGateStep::Wait,
    }
}

pub(crate) struct KickGateGuard<'a> {
    fw: &'a Firmware,
}

impl Drop for KickGateGuard<'_> {
    fn drop(&mut self) { self.fw.kick_in_flight.fetch_sub(1, Ordering::Release); }
}

#[inline]
pub(crate) fn pin_classic_producer_in(
    table: &[Option<Arc<ClassicPipePin>>],
    event_id: u32,
    vm_id: u32,
    rgen: u64,
) -> Option<ClassicPipePinGuard> {
    let idx = event_id as usize;
    if vm_id == 0 || idx >= table.len() {
        return None;
    }
    let pin = table[idx].as_ref()?;
    if pin.event_id != event_id
        || pin.vm_id.load(Ordering::Acquire) != vm_id
        || pin.rgen.load(Ordering::Acquire) != rgen
    {
        return None;
    }
    pin.pins.fetch_add(1, Ordering::AcqRel);
    Some(ClassicPipePinGuard(Arc::clone(pin)))
}

#[inline]
pub(crate) fn clear_classic_producer_vm(
    _table: &[Option<Arc<ClassicPipePin>>],
    pin: &ClassicPipePin,
) {
    pin.vm_id.store(0, Ordering::Release);
}

impl Firmware {
    pub(crate) fn classic_next_draw_uuid(&self) -> u32 {
        let draw = self.classic_draws.fetch_add(1, Ordering::Relaxed) + 1;
        (draw as u32).wrapping_add(1)
    }

    pub(crate) fn classic_next_compute_index(&self) -> u32 {
        self.classic_computes.fetch_add(1, Ordering::Relaxed) as u32
    }

    pub(crate) fn classic_initbm_live(&self) -> &Arc<AtomicU32> { &self.classic_initbm_live }

    pub(crate) fn classic_initbm_in_flight(&self) -> bool {
        self.classic_initbm_live.load(Ordering::Acquire) != 0
    }

    pub(super) fn classic_scrub_work(&self) -> *mut shim::DelayedWorkCtx {
        load_ptr::<shim::DelayedWorkCtx>(&self.classic_scrub_work)
    }

    pub(super) fn classic_waiter_work(&self) -> *mut shim::DelayedWorkCtx {
        load_ptr::<shim::DelayedWorkCtx>(&self.classic_waiter_work)
    }

    #[inline]
    pub(crate) fn is_classic_recovering(&self) -> bool {
        self.classic_recovery_active.load(Ordering::Acquire)
    }

    pub(super) fn classic_recovery_phase(&self) -> u32 {
        let priv_cpu = load_ptr::<u8>(&self.priv_cpu_ptr);
        if priv_cpu.is_null() || !self.spec.is_classic() { return 0; }
        // SAFETY: `priv_cluster` covers the phase word and stays valid until `shutdown()`.
        unsafe {
            let p = priv_cpu.add(CLASSIC_RECOVERY_PHASE_OFF);
            shim::flush_inval_range(p, 64);
            u32::from_le(core::ptr::read_volatile(p.cast::<u32>()))
        }
    }

    pub(crate) fn enter_kick_gate(&self) -> Result<KickGateGuard<'_>> {
        self.kick_gate_inner(false, AtSleep::Wait)?.ok_or(EIO)
    }

    pub(crate) fn try_enter_kick_gate(&self) -> Option<KickGateGuard<'_>> {
        self.kick_gate_inner(true, AtSleep::Leave).ok().flatten()
    }

    /// For a reply that work in flight waits for: `None` once a system sleep has drained the GPU.
    pub(super) fn serve_kick_gate(&self, from_kick: bool) -> Result<Option<KickGateGuard<'_>>> {
        self.kick_gate_inner(from_kick, AtSleep::ServeDrain)
    }

    pub(crate) fn kick_gate(&self, from_kick: bool) -> Result<Option<KickGateGuard<'_>>> {
        self.kick_gate_inner(from_kick, if from_kick { AtSleep::Leave } else { AtSleep::Wait })
    }

    fn sleep_step(&self, at_sleep: AtSleep) -> KickGateStep {
        kick_gate_sleep_step(
            self.sleep_paused.load(Ordering::Acquire),
            self.sleep_drained.load(Ordering::Acquire),
            self.sleep_refused.load(Ordering::Acquire),
            at_sleep,
        )
    }

    fn kick_gate_inner(
        &self, from_kick: bool, at_sleep: AtSleep,
    ) -> Result<Option<KickGateGuard<'_>>> {
        let mut waited_ms: u32 = 0;
        loop {
            match self.sleep_step(at_sleep) {
                KickGateStep::Refuse => return Err(EIO),
                KickGateStep::Keep => return Ok(None),
                KickGateStep::Wait => {
                    if !self.healthy.load(Ordering::Acquire) { return Err(EIO); }
                    if shim::cond_resched_or_fatal() { return Err(EINTR); }
                    fsleep(Delta::from_millis(5));
                    continue;
                }
                KickGateStep::Enter => {}
            }
            let recovering = self.classic_recovery_active.load(Ordering::Acquire);
            match kick_gate_step(recovering, from_kick) {
                KickGateStep::Refuse => return Err(EIO),
                KickGateStep::Keep => return Ok(None),
                KickGateStep::Wait => {
                    if !self.healthy.load(Ordering::Acquire) { return Err(EIO); }
                    if waited_ms >= 12_000 { return Err(ETIMEDOUT); }
                    if shim::cond_resched_or_fatal() { return Err(EINTR); }
                    fsleep(Delta::from_millis(1));
                    waited_ms += 1;
                    continue;
                }
                KickGateStep::Enter => {}
            }
            self.kick_in_flight.fetch_add(1, Ordering::AcqRel);
            /* Pairs with the fences in `stage_c_drain`. */
            core::sync::atomic::fence(Ordering::SeqCst);
            if !self.classic_recovery_active.load(Ordering::Acquire)
                && self.sleep_step(at_sleep) == KickGateStep::Enter {
                return Ok(Some(KickGateGuard { fw: self }));
            }
            self.kick_in_flight.fetch_sub(1, Ordering::Release);
        }
    }

    #[inline(never)]
    pub(crate) fn admit_mesh(
        &self, vm_id: u32, exclusive: bool, ticket: &mut Option<Ticket>, wait_ms: u32,
        from_kick: bool, before_wait: impl FnMut(),
    ) -> Result<MeshAdmission> {
        if ticket.is_none() {
            if !exclusive && !self.mesh_busy.load(Ordering::Acquire) {
                return Ok(MeshAdmission::Admitted);
            }
            *ticket = Some(Ticket::new(Job::new()?));
        }
        let job = ticket.as_ref().and_then(Ticket::job).ok_or(EINVAL)?.clone();
        admit_or_wait(wait_ms, from_kick, before_wait, || {
            if !self.is_healthy() { return Err(EIO); }
            let mut st = self.mesh_admission.lock();
            let client = u64::from(vm_id);
            let blocker = if exclusive {
                st.exclusive(client, &job, Job::ended)
            } else { st.compute(client, &job, Job::ended) };
            self.mesh_busy.store(st.busy(), Ordering::Release);
            Ok(blocker)
        })
    }

    fn arm_classic_waiter_grace(&self, delay_ns: Option<u64>) {
        let Some(ns) = delay_ns else { return; };
        if !self.spec.is_classic()
            || !self.is_healthy()
            || self.shutdown_done.load(Ordering::Acquire)
        {
            return;
        }
        let w = self.classic_waiter_work();
        if w.is_null() { return; }
        if ns == 0 {
            shim::delayed_work_mod(w, 0);
        } else {
            let ms = ns.div_ceil(1_000_000).saturating_add(1).min(u64::from(u32::MAX)) as u32;
            shim::delayed_work_arm(w, ms);
        }
    }

    #[inline]
    pub(crate) fn classic_waiter_count(&self) -> u32 {
        self.classic_waiter_count.load(Ordering::Acquire)
    }

    #[inline]
    fn sync_classic_waiter_count(&self, tr: &ClassicEngineTrack) {
        let n = tr.waiting.iter().filter(|w| w.gate.is_some()).count() as u32;
        if self.classic_waiter_count.load(Ordering::Relaxed) != n {
            self.classic_waiter_count.store(n, Ordering::SeqCst);
        }
    }

    pub(super) fn classic_wake_next_waiter(&self) {
        if !self.spec.is_classic() { return; }
        // Pair with the SeqCst fence after waiter registration in classic_begin_* so an
        // empty fast-path skip can never miss a sleeping waiter after retiring a stamp.
        core::sync::atomic::fence(Ordering::SeqCst);
        if self.classic_waiter_count.load(Ordering::Acquire) == 0 { return; }
        let mut wakes: [Option<Fence>; CLASSIC_WAKE_BATCH] =
            [const { None }; CLASSIC_WAKE_BATCH];
        let (wake_n, grace_delay) = {
            let mut tr = self.classic_engine_track.lock();
            let res = tr.take_next_wakes(shim::timer_ns(), &mut wakes);
            self.sync_classic_waiter_count(&tr);
            res
        };
        for f in wakes[..wake_n].iter().flatten() { f.signal(); }
        self.arm_classic_waiter_grace(grace_delay);
    }

    pub(super) fn classic_wake_all_waiters(&self) {
        if !self.spec.is_classic() { return; }
        loop {
            let mut batch: [Option<Fence>; CLASSIC_WAKE_BATCH] =
                [const { None }; CLASSIC_WAKE_BATCH];
            let n = {
                let mut tr = self.classic_engine_track.lock();
                let n = tr.drain_all_gates(&mut batch);
                self.sync_classic_waiter_count(&tr);
                n
            };
            for f in batch[..n].iter().flatten() {
                f.signal();
            }
            if n < batch.len() { break; }
        }
    }

    #[inline(never)]
    pub(crate) fn classic_begin_compute(
        &self, vm_id: u32, pipe: u64, turn: ClassicTurn, rt: bool, ewma_us: u32,
    ) -> Result<ClassicClaim<'_>> {
        if !self.is_healthy() { return Err(EIO); }
        let sep_long = !self.spec.render_beside_long_compute;
        let is_long = sep_long && classic_sends_long_compute(ewma_us);
        let kind = if is_long {
            ClassicWaitKind::LongCompute { rt }
        } else {
            ClassicWaitKind::Compute { rt }
        };
        let now = shim::timer_ns();
        let now_mono = crate::fence::now_ns();
        let mut wakes: [Option<Fence>; CLASSIC_WAKE_BATCH] =
            [const { None }; CLASSIC_WAKE_BATCH];
        let mut wake_n = 0usize;
        let mut own_gate: Option<Fence> = None;
        let mut grace_delay: Option<u64> = None;
        let outcome = {
            let mut tr = self.classic_engine_track.lock();
            tr.sep_long = sep_long;
            tr.prune_waiters(now);
            tr.prune_comp_timing(now_mono);
            let parked = if let Some(f) = tr.initbm_blocker() {
                Some(tr.register_waiter_ewma(turn, vm_id, kind, ewma_us, Some(f), now))
            } else if tr.drain_holder(turn.queue, now) {
                Some(tr.register_waiter_ewma(turn, vm_id, kind, ewma_us, None, now))
            } else {
                let mut to_wait: Option<Fence> = None;
                other_vms_fences(&mut tr.active_comps, vm_id, &mut to_wait);
                other_vms_fences(&mut tr.active_renders, vm_id, &mut to_wait);
                if is_long {
                    same_vm_fences(&mut tr.active_renders, vm_id, &mut to_wait);
                }
                if let Some(f) = to_wait {
                    tr.note_contention(now);
                    Some(tr.register_waiter_ewma(turn, vm_id, kind, ewma_us, Some(f), now))
                } else if tr.pub_comps.iter().any(|&id| id != vm_id)
                    || tr.pub_renders.iter().any(|&id| id != vm_id)
                    || (is_long && tr.pub_renders.contains(&vm_id))
                {
                    tr.note_contention(now);
                    Some(tr.register_waiter_ewma(turn, vm_id, kind, ewma_us, None, now))
                } else {
                    None
                }
            };
            if let Some(gate) = parked {
                self.sync_classic_waiter_count(&tr);
                core::sync::atomic::fence(Ordering::SeqCst);
                tr.sweep_active();
                if tr.waiting.iter().any(|w| w.gate.is_some() && !tr.waiter_blocked(w, now)) {
                    let (n, delay) = tr.take_next_wakes(now, &mut wakes);
                    wake_n = n;
                    grace_delay = delay;
                    self.sync_classic_waiter_count(&tr);
                } else {
                    grace_delay = tr.next_grace_delay_ns(now);
                }
                Ok(ClassicBegin::Blocked(gate))
            } else if is_long
                && now_mono < tr.long_compute_gap_ns
                && tr.waiting.iter().any(|w| {
                    w.queue != turn.queue && !matches!(w.kind, ClassicWaitKind::LongCompute { .. })
                })
            {
                let (own, n, delay) = tr.forget_waiter_batch(turn.queue, now, &mut wakes);
                self.sync_classic_waiter_count(&tr);
                own_gate = own;
                wake_n = n;
                grace_delay = delay;
                Ok(ClassicBegin::Blocked(None))
            } else {
                let peer_waiting = tr.compute_yields_to_waiter(turn, vm_id, is_long, now);
                let limit = if rt { 1 } else { usize::from(self.spec.vm_compute_pipes) };
                let blocker = tr
                    .compute_share_blocker(vm_id, peer_waiting, is_long, ewma_us, now)
                    .or_else(|| tr.compute_local_blocker(vm_id, pipe, rt, limit, now));
                if let Some(wait_fence) = blocker {
                    // Keep a different queue's place in the same-VM rotation. A stream
                    // waiting for its own work can sleep directly on the retiring fence.
                    if !peer_waiting
                        && tr.is_contended(now)
                        && wait_fence.as_ref().is_some_and(|f| !tr.published_by(turn.queue, f))
                    {
                        let gate = tr.register_waiter_ewma(turn, vm_id, kind, ewma_us, wait_fence, now);
                        self.sync_classic_waiter_count(&tr);
                        core::sync::atomic::fence(Ordering::SeqCst);
                        let (n, delay) = tr.take_next_wakes(now, &mut wakes);
                        self.sync_classic_waiter_count(&tr);
                        wake_n = n;
                        grace_delay = delay;
                        Ok(ClassicBegin::Blocked(gate))
                    } else {
                        let (own, n, delay) = tr.forget_waiter_batch(turn.queue, now, &mut wakes);
                        self.sync_classic_waiter_count(&tr);
                        own_gate = own;
                        wake_n = n;
                        grace_delay = delay;
                        Ok(ClassicBegin::Blocked(wait_fence))
                    }
                } else if tr.outranked(turn, vm_id) || peer_waiting {
                    let gate = tr.register_waiter_ewma(turn, vm_id, kind, ewma_us, None, now);
                    self.sync_classic_waiter_count(&tr);
                    core::sync::atomic::fence(Ordering::SeqCst);
                    let (n, delay) = tr.take_next_wakes(now, &mut wakes);
                    self.sync_classic_waiter_count(&tr);
                    wake_n = n;
                    grace_delay = delay;
                    Ok(ClassicBegin::Blocked(gate))
                } else {
                    own_gate = tr.remove_waiter(turn.queue);
                    let reserve = tr.claim_compute(vm_id, rt, is_long);
                    if reserve.is_err() {
                        tr.release_drain(turn.queue);
                        let (n, delay) = tr.take_next_wakes(now, &mut wakes);
                        wake_n = n;
                        grace_delay = delay;
                    }
                    self.sync_classic_waiter_count(&tr);
                    reserve.map(|()| ClassicBegin::Held)
                }
            }
        };
        if let Some(f) = own_gate { f.signal(); }
        for f in wakes[..wake_n].iter().flatten() { f.signal(); }
        if self.classic_waiter_count.load(Ordering::Acquire) != 0 {
            self.flush_classic_tx_coalesced();
        }
        self.arm_classic_waiter_grace(grace_delay);
        match outcome? {
            ClassicBegin::Blocked(f) => Ok(ClassicClaim::Blocked(f)),
            ClassicBegin::Held => Ok(ClassicClaim::Held(ClassicSubmitGuard {
                fw: self,
                vm_id,
                queue: turn.queue,
                is_compute: true,
                mesh: false,
                rt,
                long_compute: is_long,
                released: false,
            })),
        }
    }

    pub(crate) fn classic_forget_waiter(&self, queue: u32) {
        let mut wakes: [Option<Fence>; CLASSIC_WAKE_BATCH] =
            [const { None }; CLASSIC_WAKE_BATCH];
        let (own, wake_n, grace_delay) = {
            let mut tr = self.classic_engine_track.lock();
            let res = tr.forget_waiter_batch(queue, shim::timer_ns(), &mut wakes);
            self.sync_classic_waiter_count(&tr);
            res
        };
        if let Some(f) = own { f.signal(); }
        for f in wakes[..wake_n].iter().flatten() { f.signal(); }
        self.arm_classic_waiter_grace(grace_delay);
    }

    #[inline(never)]
    pub(crate) fn classic_begin_render(
        &self, vm_id: u32, mesh: bool, initbm: bool, turn: ClassicTurn,
    ) -> Result<ClassicClaim<'_>> {
        if !self.is_healthy() { return Err(EIO); }
        let kind = ClassicWaitKind::Render { mesh, initbm };
        let now = shim::timer_ns();
        let now_mono = crate::fence::now_ns();
        let sep_long = !self.spec.render_beside_long_compute;
        let mut wakes: [Option<Fence>; CLASSIC_WAKE_BATCH] =
            [const { None }; CLASSIC_WAKE_BATCH];
        let mut wake_n = 0usize;
        let mut own_gate: Option<Fence> = None;
        let mut grace_delay: Option<u64> = None;
        let outcome = {
            let mut tr = self.classic_engine_track.lock();
            tr.sep_long = sep_long;
            tr.prune_waiters(now);
            tr.prune_comp_timing(now_mono);
            let parked = if let Some(f) = tr.initbm_blocker() {
                Some(tr.register_waiter(turn, vm_id, kind, Some(f), now))
            } else if tr.drain_holder(turn.queue, now) {
                Some(tr.register_waiter(turn, vm_id, kind, None, now))
            } else {
                let mut to_wait: Option<Fence> = None;
                if initbm && tr.engine_busy(&mut to_wait) {
                    tr.hold_drain(turn, to_wait.clone(), now);
                    Some(tr.register_waiter(turn, vm_id, kind, to_wait, now))
                } else {
                    let mut peer = tr.render_blockers(vm_id, mesh, &mut to_wait);
                    if sep_long {
                        if let Some(f) = tr.same_vm_long_compute(vm_id, now_mono) {
                            to_wait = Some(f);
                        }
                        if tr.pub_long_comps.contains(&vm_id) {
                            peer = true;
                        }
                    }
                    if let Some(f) = to_wait {
                        tr.note_contention(now);
                        Some(tr.register_waiter(turn, vm_id, kind, Some(f), now))
                    } else if peer
                        || (!tr.is_drain_owner(turn.queue)
                            && (tr.outranked(turn, vm_id)
                                || tr.render_yields_to_waiter(turn, vm_id, mesh, initbm, now)))
                    {
                        if peer {
                            tr.note_contention(now);
                        }
                        Some(tr.register_waiter(turn, vm_id, kind, None, now))
                    } else {
                        None
                    }
                }
            };
            if let Some(gate) = parked {
                self.sync_classic_waiter_count(&tr);
                core::sync::atomic::fence(Ordering::SeqCst);
                tr.sweep_active();
                if tr.waiting.iter().any(|w| w.gate.is_some() && !tr.waiter_blocked(w, now)) {
                    let (n, delay) = tr.take_next_wakes(now, &mut wakes);
                    wake_n = n;
                    grace_delay = delay;
                    self.sync_classic_waiter_count(&tr);
                } else {
                    grace_delay = tr.next_grace_delay_ns(now);
                }
                Ok(ClassicBegin::Blocked(gate))
            } else {
                own_gate = tr.remove_waiter(turn.queue);
                let claimed = tr.claim_render(vm_id, mesh);
                tr.release_drain(turn.queue);
                if claimed.is_err() {
                    let (n, delay) = tr.take_next_wakes(now, &mut wakes);
                    wake_n = n;
                    grace_delay = delay;
                }
                self.sync_classic_waiter_count(&tr);
                claimed.map(|()| ClassicBegin::Held)
            }
        };
        if let Some(f) = own_gate { f.signal(); }
        for f in wakes[..wake_n].iter().flatten() { f.signal(); }
        if self.classic_waiter_count.load(Ordering::Acquire) != 0 {
            self.flush_classic_tx_coalesced();
        }
        self.arm_classic_waiter_grace(grace_delay);
        match outcome? {
            ClassicBegin::Blocked(f) => Ok(ClassicClaim::Blocked(f)),
            ClassicBegin::Held => Ok(ClassicClaim::Held(ClassicSubmitGuard {
                fw: self,
                vm_id,
                queue: turn.queue,
                is_compute: false,
                mesh,
                rt: false,
                long_compute: false,
                released: false,
            })),
        }
    }

    pub(crate) fn classic_base_bind(
        &self, page: &Arc<crate::vm::ClassicScsFw>, fence: &Fence,
    ) -> Option<Arc<crate::vm::ClassicScsFw>> {
        let ptr = Arc::as_ptr(page) as usize as u64;
        if self.classic_base_bound_ptr.load(Ordering::Acquire) == ptr
            && !self.classic_base_has_replaced.load(Ordering::Acquire)
        {
            return None;
        }
        let mut guard = self.classic_base_bound.lock();
        let freed = guard.bind(page, fence);
        self.classic_base_bound_ptr.store(guard.bound_ptr(), Ordering::Release);
        self.classic_base_has_replaced.store(guard.has_replaced(), Ordering::Release);
        freed
    }

    pub(crate) fn classic_scs_bind(
        &self, k: usize, page: &Arc<crate::vm::ClassicScsFw>, fence: &Fence,
    ) -> Option<Arc<crate::vm::ClassicScsFw>> {
        self.classic_scs_bound.lock().get_mut(k)?.bind(page, fence)
    }

    pub(crate) fn register_classic_producer(&self, pin: &Arc<ClassicPipePin>) {
        let idx = pin.event_id as usize;
        if idx < MAX_QIDS as usize {
            self.classic_producers.lock()[idx] = Some(Arc::clone(pin));
        }
    }

    pub(crate) fn pin_classic_producer(
        &self, event_id: u32, vm_id: u32, rgen: u64,
    ) -> Option<ClassicPipePinGuard> {
        let idx = event_id as usize;
        if vm_id == 0 || idx >= MAX_QIDS as usize {
            return None;
        }
        let table = self.classic_producers.lock();
        pin_classic_producer_in(&table[..], event_id, vm_id, rgen)
    }

    pub(crate) fn checkout_classic_comp_pipe(&self, qid: u32) -> Result<KBox<ClassicCompPipe>> {
        if (qid as usize) >= CLASSIC_COMP_MAX_PIPES { return Err(EINVAL); }
        let mut waited = 0u32;
        let existing = loop {
            let pinned = {
                let mut pipes = self.classic_comp_pipes.lock();
                if pipes[qid as usize].as_ref().is_some_and(|p| p.pin.pin_count() > 0) {
                    true
                } else {
                    break pipes[qid as usize].take();
                }
            };
            if pinned {
                if waited >= 250 || !self.is_healthy() {
                    return Err(EBUSY);
                }
                waited += 1;
                fsleep(Delta::from_millis(2));
            }
        };
        if let Some(pipe) = existing {
            return Ok(pipe);
        }
        let is_g15_abi = self.spec.is_classic_g15();
        let event_id = 15 + qid;
        let work_gva = CL_WORK_BASE_GVA + u64::from(qid) * (CL_WORK_TOTAL_BYTES as u64);
        let fw_scratch = self.alloc_fw_obj_wc_nosync(CL_PIPE_SCRATCH_BYTES, true)?;
        let fw_cached = self.alloc_fw_obj_wb_fw_cached_device_nosync(CL_PIPE_CACHED_BYTES)?;
        /* Keep compute work_obj upper alias uncached so host reads of CL_COMPUTE_TICKS_OFF
         * (0x7ec) always observe firmware-written ticks without ASC cache staleness (#5487). */
        let work_obj = self.alloc_fw_obj_with_lower_nosync(CL_WORK_TOTAL_BYTES, work_gva)?;
        self.sync_and_tlbi_fw();
        let base = fw_scratch.gpu_va;
        let cbase = fw_cached.gpu_va;
        let threshold_va = base + CL_THRESHOLD_OFF as u64;
        let qstate_va = base + CL_QSTATE_OFF as u64;
        let job_list_va = cbase + CL_JOB_LIST_OFF as u64;
        let ring_va = cbase + CL_RING_OFF as u64;
        let qinfo_va = cbase + CL_QINFO_OFF as u64;
        let sched_ctx_va = self.classic_sched_ctx_va();
        // SAFETY: `fw_scratch.cpu` (`0x4000`) and `fw_cached.cpu` (`0x8000`) are distinct DMA objs.
        unsafe {
            let s = core::slice::from_raw_parts_mut(fw_scratch.cpu, CL_PIPE_SCRATCH_BYTES);
            put_u64(s, CL_THRESHOLD_OFF, 1);
            put_u32(s, CL_QSTATE_OFF + 0x50, 256); /* CAP */
            let c = core::slice::from_raw_parts_mut(fw_cached.cpu, CL_PIPE_CACHED_BYTES);
            put_u64(c, CL_JOB_LIST_OFF + 0x08, job_list_va);
            for eng in 0..3usize {
                let off = CL_NOTIFIER_OFF + eng * 0x200;
                crate::cmd::encode_classic_notifier(
                    &mut s[off..off + 0x118], threshold_va + (eng as u64) * 8, 1,
                );
            }
            put_u64(s, CL_NOTIFIER_OFF + 0x400, threshold_va);
            crate::cmd::encode_classic_qinfo(
                &mut c[CL_QINFO_OFF..CL_QINFO_OFF + 0x24c0], is_g15_abi, qstate_va, ring_va,
                job_list_va, qinfo_va, sched_ctx_va,
            );
        }
        fw_cached.clean_all();
        shim::dsb_sy();
        let comp_template = crate::template::ClassicComputeTemplate::new()?;
        let pin = ClassicPipePin::new_with_diag(
            event_id,
            base + CL_USER_STAMP_OFF as u64,
            fw_scratch.cpu as usize,
            fw_cached.cpu as usize,
            work_obj.cpu as usize,
            work_obj.gpu_va,
            cbase + CL_FW_STAMP_OFF as u64,
        )?;
        self.register_classic_producer(&pin);
        Ok(KBox::new(
            ClassicCompPipe {
                qid, event_id, fw_scratch, fw_cached, work_obj, work_gva, head: 0, submitted: 0,
                stamp_base: 0, last_target: 0, last_rgen: 0, slot_head: [0; CL_WORK_SLOTS],
                slot_used: 0, registered: false, pin, comp_template,
            },
            GFP_KERNEL,
        )?)
    }

    pub(super) fn dump_classic_comp_timeout(
        &self,
        dev: &kernel::device::Device,
        event_id: u32,
        retired: u64,
        in_flight: usize,
    ) {
        let pin = {
            let table = self.classic_producers.lock();
            table.get(event_id as usize).and_then(|s| s.clone())
        };
        let Some(pin) = pin else { return; };
        if pin.scratch_cpu == 0 || pin.cached_cpu == 0 || pin.work_cpu == 0 {
            return;
        }
        let sc = pin.scratch_cpu as *const u8;
        let cc = pin.cached_cpu as *mut u8;
        let wc = pin.work_cpu as *const u8;
        shim::flush_inval_range(cc, CL_PIPE_CACHED_BYTES);
        let rd32 = |p: *const u8, off: usize| -> u32 {
            // SAFETY: caller guarantees `off + 4` is in bounds of the pinned DMA object.
            unsafe { u32::from_le(core::ptr::read_volatile(p.add(off).cast::<u32>())) }
        };
        let rd64_u32 = |p: *const u8, off: usize| -> u64 {
            let lo = u64::from(rd32(p, off));
            let hi = u64::from(rd32(p, off + 4));
            lo | (hi << 32)
        };
        let user_stamp = rd32(sc, CL_USER_STAMP_OFF);
        let fw_stamp = rd32(cc.cast_const(), CL_FW_STAMP_OFF);
        let thresh = rd64_u32(sc, CL_THRESHOLD_OFF);
        let dn = rd32(sc, CL_QSTATE_OFF);
        let rd = rd32(sc, CL_QSTATE_OFF + 0x30);
        let wr = rd32(sc, CL_QSTATE_OFF + 0x40);
        let cap = rd32(sc, CL_QSTATE_OFF + 0x50);
        let notif_ctx = rd32(sc, CL_NOTIFIER_OFF + 0x400 + 0x24);
        let (fi, fa, fc) = self.classic_read_fault_regs();
        dev_warn!(
            dev,
            "classic diag ev {}: user_stamp={:#x} (va={:#x}) fw_stamp={:#x} (va={:#x}) thresh={} qstate(dn={} rd={} wr={} cap={}) notif_ctx={:#x} fault=({:#x},{:#x},{}) retired={} in_flight={}\n",
            event_id, user_stamp, pin.user_stamp_va, fw_stamp, pin.fw_stamp_va, thresh, dn, rd, wr, cap, notif_ctx, fi, fa, fc, retired, in_flight,
        );
        let span = (wr.wrapping_sub(dn) & 0xff).min(15) as i32;
        for delta in -2i32..=span {
            let idx = (dn as i32).wrapping_add(delta) as u32 & 0xff;
            let va = rd64_u32(cc.cast_const(), CL_RING_OFF + (idx as usize) * 8);
            if va >= pin.work_gpu_va && va < pin.work_gpu_va + CL_WORK_TOTAL_BYTES as u64 {
                let rel = (va - pin.work_gpu_va) as usize;
                let slot = rel / CL_WORK_SLOT_STRIDE;
                let off = rel % CL_WORK_SLOT_STRIDE;
                if off >= 0x3000 {
                    let b_op = rd32(wc, rel);
                    let b_sva = rd64_u32(wc, rel + 0x04);
                    let b_wait = rd32(wc, rel + 0x14);
                    let b_ev = rd32(wc, rel + 0x20);
                    let b_own = rd32(wc, rel + 0x24);
                    let b_hold = rd32(wc, rel + 0x3c);
                    dev_warn!(
                        dev,
                        "classic diag ring[{}]: BARRIER slot={} off={:#x} op={} wait_va={:#x} wait={:#x} ev={} own={:#x} hold={}\n",
                        idx, slot, off, b_op, b_sva, b_wait, b_ev, b_own, b_hold,
                    );
                } else {
                    let w_off = slot * CL_WORK_SLOT_STRIDE;
                    let st = rd32(wc, w_off + 0x810);
                    let cidx = rd32(wc, w_off + 0x938);
                    let ts0 = rd64_u32(wc, w_off + 0x7ec);
                    let ts1 = rd64_u32(wc, w_off + 0x7f4);
                    let cdm_end = rd64_u32(wc, w_off + 0x7a0);
                    let w76c = rd32(wc, w_off + 0x76c);
                    let w770 = rd32(wc, w_off + 0x770);
                    let w82c = rd32(wc, w_off + 0x82c);
                    dev_warn!(
                        dev,
                        "classic diag ring[{}]: WORK slot={} stamp={:#x} cidx={} ticks=({:#x}..{:#x}) cdm_end={:#x} w76c={:#x} w770={:#x} w82c={:#x}\n",
                        idx, slot, st, cidx, ts0, ts1, cdm_end, w76c, w770, w82c,
                    );
                }
            } else {
                dev_warn!(dev, "classic diag ring[{}]: va={:#x}\n", idx, va);
            }
        }
        let min_st = (retired as u32).wrapping_mul(0x100);
        let max_st = (retired.wrapping_add(in_flight as u64 + 1) as u32).wrapping_mul(0x100);
        for slot in 0..CL_WORK_SLOTS {
            let w_off = slot * CL_WORK_SLOT_STRIDE;
            let st = rd32(wc, w_off + 0x810);
            if st.wrapping_sub(min_st) <= max_st.wrapping_sub(min_st) {
                let cidx = rd32(wc, w_off + 0x938);
                let ts0 = rd64_u32(wc, w_off + 0x7ec);
                let ts1 = rd64_u32(wc, w_off + 0x7f4);
                let cdm_end = rd64_u32(wc, w_off + 0x7a0);
                let w76c = rd32(wc, w_off + 0x76c);
                let w770 = rd32(wc, w_off + 0x770);
                let w82c = rd32(wc, w_off + 0x82c);
                dev_warn!(
                    dev,
                    "classic diag slot[{}]: stamp={:#x} (delta={}) cidx={} ticks=({:#x}..{:#x}) cdm_end={:#x} w76c={:#x} w770={:#x} w82c={:#x}\n",
                    slot, st, st.wrapping_sub(min_st) / 0x100, cidx, ts0, ts1, cdm_end, w76c, w770, w82c,
                );
            }
        }
    }

    pub(crate) fn return_classic_comp_pipe(&self, mut pipe: KBox<ClassicCompPipe>) {
        // Clear vm_id under the leaf producer-table lock before recycling so active
        // consumers cannot re-pin and pin_classic_producer cannot race 0 -> 1.
        {
            let table = self.classic_producers.lock();
            clear_classic_producer_vm(&table[..], &pipe.pin);
        }
        pipe.clear_slots();
        let qid = pipe.qid as usize;
        if qid < CLASSIC_COMP_MAX_PIPES { self.classic_comp_pipes.lock()[qid] = Some(pipe); }
    }

    #[inline(never)]
    pub(crate) fn checkout_classic_render_pipe(&self, uid: u64) -> Result<KBox<ClassicRenderPipe>> {
        let mut waited = 0u32;
        let (pair_id, existing) = loop {
            let found = {
                let mut pool = self.classic_render_pipes.lock();
                let mut pairs = [PairLease::Taken; CLASSIC_RENDER_MAX_PAIRS];
                for (id, p) in pairs.iter_mut().enumerate() {
                    if (pool.in_use & (1u32 << id)) == 0 {
                        *p = pair_lease(
                            pool.pipes[id].as_ref()
                                .and_then(|pipe| pipe.pool.as_ref().map(|rp| rp.owner())),
                        );
                    }
                }
                classic_pair_pick(&pairs, uid).map(|(id, _)| {
                    pool.in_use |= 1u32 << id;
                    (id as u32, pool.pipes[id].take())
                })
            };
            if let Some(pair) = found { break pair; }
            if waited >= 250 || !self.is_healthy() { return Err(ENOSPC); }
            waited += 1;
            fsleep(Delta::from_millis(2));
        };
        if let Some(pipe) = existing { return Ok(pipe); }
        let init_res: Result<KBox<ClassicRenderPipe>> = (|| {
            let is_g15_abi = self.spec.is_classic_g15();
            let (ta_event_id, fs_event_id) = if pair_id < 8 {
                (0x70 + 2 * pair_id, 0x71 + 2 * pair_id)
            } else { (0x58 + 2 * (pair_id - 8), 0x59 + 2 * (pair_id - 8)) };
            let rgraph = self.alloc_fw_obj_wc_nosync(CL_R_GRAPH_BYTES, true)?;
            let rgraph_cached = self.alloc_fw_obj_wb_fw_cached_device_nosync(CL_R_CACHED_BYTES)?;
            let rwork_gva = CL_R_WORK_BASE_GVA
                + u64::from(pair_id) * (CL_R_WORK_TOTAL_BYTES as u64);
            let rwork = self.alloc_fw_obj_with_lower_wb_fw_cached_device_nosync(
                CL_R_WORK_TOTAL_BYTES, rwork_gva,
            )?;
            self.sync_and_tlbi_fw();
            let rbase = rgraph.gpu_va;
            let rcbase = rgraph_cached.gpu_va;
            let r_thresh_va = rbase + CL_R_THRESHOLD_OFF as u64;
            let ta_qs_va = rbase + CL_R_TA_QSTATE_OFF as u64;
            let fs_qs_va = rbase + CL_R_FS_QSTATE_OFF as u64;
            let ta_jl_va = rcbase + CL_R_TA_JOB_LIST_OFF as u64;
            let fs_jl_va = rcbase + CL_R_FS_JOB_LIST_OFF as u64;
            let ta_rg_va = rcbase + CL_R_TA_RING_OFF as u64;
            let fs_rg_va = rcbase + CL_R_FS_RING_OFF as u64;
            let ta_qi_va = rcbase + CL_R_TA_QINFO_OFF as u64;
            let fs_qi_va = rcbase + CL_R_FS_QINFO_OFF as u64;
            let sched_ctx_va = self.classic_sched_ctx_va();
            // SAFETY: `rgraph.cpu` (`0x4000`) and `rgraph_cached.cpu` (`0x8000`) are distinct objs.
            unsafe {
                let rs = core::slice::from_raw_parts_mut(rgraph.cpu, CL_R_GRAPH_BYTES);
                put_u64(rs, CL_R_THRESHOLD_OFF, 2);
                put_u64(rs, CL_R_THRESHOLD_OFF + 8, 2);
                put_u32(rs, CL_R_TA_QSTATE_OFF + 0x50, 256);
                put_u32(rs, CL_R_FS_QSTATE_OFF + 0x50, 256);
                let rc = core::slice::from_raw_parts_mut(rgraph_cached.cpu, CL_R_CACHED_BYTES);
                put_u64(rc, CL_R_TA_JOB_LIST_OFF + 0x08, ta_jl_va);
                put_u64(rc, CL_R_FS_JOB_LIST_OFF + 0x08, fs_jl_va);
                for eng in 0..3usize {
                    let off = CL_R_TA_NOTIFIER_OFF + eng * 0x200;
                    crate::cmd::encode_classic_notifier(
                        &mut rc[off..off + 0x118], r_thresh_va + (eng as u64) * 8, 1,
                    );
                }
                for eng in 0..3usize {
                    let off = CL_R_FS_NOTIFIER_OFF + eng * 0x200;
                    crate::cmd::encode_classic_notifier(
                        &mut rc[off..off + 0x118], r_thresh_va + (eng as u64) * 8, 1,
                    );
                }
                crate::cmd::encode_classic_qinfo(
                    &mut rc[CL_R_TA_QINFO_OFF..CL_R_TA_QINFO_OFF + 0x24c0], is_g15_abi, ta_qs_va,
                    ta_rg_va, ta_jl_va, ta_qi_va, sched_ctx_va,
                );
                crate::cmd::encode_classic_qinfo(
                    &mut rc[CL_R_FS_QINFO_OFF..CL_R_FS_QINFO_OFF + 0x24c0], is_g15_abi, fs_qs_va,
                    fs_rg_va, fs_jl_va, fs_qi_va, sched_ctx_va,
                );
            }
            rgraph_cached.clean_all();
            shim::dsb_sy();
            let render_template = crate::template::ClassicRenderTemplate::new()?;
            let slot = KBox::<ClassicRenderPipe>::new_uninit(GFP_KERNEL)?;
            Ok(slot.write(ClassicRenderPipe {
                pair_id, ta_event_id, fs_event_id, rgraph, rgraph_cached, rwork, rwork_gva,
                ta_head: 0,
                fs_head: 0, submitted: 0, next_slot: 0, stamp_base: 0, last_target: 0,
                tiling: crate::queue::TilingWaits::default(),
                tilemaps: crate::queue::ClassicTilemaps::new(), last_rgen: 0,
                slot_target: [None; crate::vm::CLASSIC_RENDER_SLOTS],
                slot_ta_head: [0; crate::vm::CLASSIC_RENDER_SLOTS],
                slot_fs_head: [0; crate::vm::CLASSIC_RENDER_SLOTS], registered: false,
                pool: None, managers: None, idle_since: None, scs_mode: false,
                scs_bound: ScsBinding::NONE, render_template,
            }))
        })();
        if init_res.is_err() {
            let mut pool = self.classic_render_pipes.lock();
            pool.in_use &= !(1u32 << pair_id);
        }
        init_res
    }

    #[inline(never)]
    pub(crate) fn return_classic_render_pipe(&self, mut pipe: KBox<ClassicRenderPipe>) {
        pipe.idle_since = Some(Instant::now());
        let owner = pipe.pool.as_ref().map(|rp| rp.owner());
        let id = pipe.pair_id as usize;
        if id < CLASSIC_RENDER_MAX_PAIRS {
            let mut pool = self.classic_render_pipes.lock();
            pool.pipes[id] = Some(pipe);
            pool.in_use &= !(1u32 << id);
        }
        let ms = |d: Delta| d.as_millis_ceil().clamp(1, i64::from(u32::MAX)) as u32;
        match owner {
            /* A trim armed earlier must not hold the scrub back. */
            Some(o) if o != 0 => {
                let delay = ms(crate::vm::CLASSIC_REINIT_IDLE);
                shim::delayed_work_mod(self.classic_scrub_work(), delay);
            }
            Some(_) => self.arm_classic_trim(),
            None => {}
        }
    }

    /// Has the scrub work look for render pools that open VMs no longer use.
    pub(crate) fn arm_classic_trim(&self) {
        let ms = CLASSIC_RENDER_TRIM_IDLE.as_millis_ceil() as u32;
        shim::delayed_work_arm(self.classic_scrub_work(), ms);
    }

    pub(crate) fn set_idle_vms(&self, vms: crate::file::Candidates) {
        self.idle_vms.populate(vms);
    }

    fn classic_render_quarantined(&self) -> bool {
        self.quarantined_classic_render.lock().iter().any(Option::is_some)
    }

    /// Ask the idle pool work item to drop even the last warm cached graph or
    /// Classic render pool immediately under memory pressure. Lockless and safe
    /// to call from reclaim paths. Returns `true` when this call newly armed
    /// pressure shrink (transitioned `false -> true`).
    pub(crate) fn request_pressure_shrink(&self) -> bool {
        if self.spec.is_tier3()
            || self.shutdown_done.load(Ordering::Acquire)
            || !self.is_healthy()
        {
            return false;
        }
        if self.pressure_shrink.swap(true, Ordering::AcqRel) {
            return false;
        }
        if self.spec.is_classic() {
            shim::delayed_work_mod(self.classic_scrub_work(), 0);
        } else {
            shim::delayed_work_mod(self.sksm_shrink_work(), 0);
        }
        true
    }

    /// Scrubs the cached render pairs VMs rendered on and frees the pools of the idle ones
    /// ([`cached_pair_step_ex`]), then those of open VMs that stopped submitting
    /// ([`crate::vm::Vm::trim_idle_classic_render`]). None is freed while a render pair is
    /// quarantined after a hang. The kick gate keeps GPU recovery and system sleep out meanwhile.
    pub(super) fn run_classic_scrub(&self) {
        let mut pressed = false;
        let mut next = loop {
            if self.shutdown_done.load(Ordering::Acquire) || !self.is_healthy() { return; }
            let Some(_gate) = self.try_enter_kick_gate() else { return; };
            pressed |= self.pressure_shrink.swap(false, Ordering::AcqRel);
            let trim = !self.classic_render_quarantined();
            let now = Instant::now();
            let (step, mut pipe) = {
                let mut pool = self.classic_render_pipes.lock();
                let mut pairs = [None; CLASSIC_RENDER_MAX_PAIRS];
                for (id, pair) in pairs.iter_mut().enumerate() {
                    if (pool.in_use & (1u32 << id)) != 0 { continue; }
                    let Some(pipe) = pool.pipes[id].as_ref() else { continue; };
                    let idle = pipe.idle_since.map_or(Delta::ZERO, |t| now - t);
                    *pair = pipe.pool.as_ref().map(|rp| (rp.owner(), idle));
                }
                let step = cached_pair_step_ex(&pairs, trim, !pressed);
                let id = match step {
                    CachedPairStep::Scrub(id) | CachedPairStep::Trim(id) => id,
                    CachedPairStep::Wait(next) => break next,
                };
                let Some(pipe) = pool.pipes[id].take() else { break None; };
                pool.in_use |= 1u32 << id;
                (step, pipe)
            };
            if let CachedPairStep::Trim(_) = step {
                if let Some(rp) = pipe.pool.take() {
                    pipe.keep_managers(crate::vm::ClassicRenderPool::trim(rp));
                }
            } else if pipe.pool.is_some() {
                if trim && pipe.pool.as_deref_mut().is_some_and(|rp| rp.trim_extra_slots()) {
                    pipe.next_slot = 0;
                    pipe.slot_target[crate::vm::CLASSIC_RENDER_INITIAL_SLOTS..].fill(None);
                    pipe.render_template.invalidate_from(crate::vm::CLASSIC_RENDER_INITIAL_SLOTS);
                }
                if let Some(rp) = pipe.pool.as_deref() {
                    let _ = crate::vm::Vm::scrub_classic_render_pair(rp);
                    pipe.render_template.invalidate_all();
                }
            }
            let id = pipe.pair_id as usize;
            let mut pool = self.classic_render_pipes.lock();
            pool.pipes[id] = Some(pipe);
            pool.in_use &= !(1u32 << id);
        };
        next = next.map(|n| n.min(CLASSIC_RENDER_TRIM_IDLE));
        let idle = if pressed { CLASSIC_RENDER_TRIM_IDLE } else { WARM_POOL_IDLE };
        while let Some(vms) = self.idle_vms.as_ref() {
            if self.shutdown_done.load(Ordering::Acquire) || !self.is_healthy() { return; }
            let Some(_gate) = self.try_enter_kick_gate() else { return; };
            let step = if self.classic_render_quarantined() {
                OpenPairStep::Wait(CLASSIC_RENDER_TRIM_IDLE)
            } else {
                crate::file::trim_idle_render_pool(self, vms, idle)
            };
            match step {
                OpenPairStep::Trim => {}
                OpenPairStep::Wait(w) => {
                    next = Some(next.map_or(w, |n| n.min(w)));
                    break;
                }
                OpenPairStep::Skip => break,
            }
        }
        if let Some(delay) = next {
            shim::delayed_work_arm(self.classic_scrub_work(), delay.as_millis_ceil() as u32);
        }
    }

    fn classic_qstate_state(
        qs_cpu: *mut u8, stamp_cpu: *mut u8, last_target: Option<u32>,
    ) -> (bool, bool) {
        // SAFETY: `qs_cpu` covers 0x60 B of DMA memory; `stamp_cpu` (if non-null) covers 64 B.
        unsafe {
            shim::flush_inval_range(qs_cpu, 0x60);
            let dn = u32::from_le(core::ptr::read_volatile(qs_cpu.cast::<u32>()));
            let rd = u32::from_le(core::ptr::read_volatile(qs_cpu.add(0x30).cast::<u32>()));
            let wr = u32::from_le(core::ptr::read_volatile(qs_cpu.add(0x40).cast::<u32>()));
            let stamp_ok = if stamp_cpu.is_null() {
                true
            } else {
                shim::flush_inval_range(stamp_cpu, 64);
                let cur = u32::from_le(core::ptr::read_volatile(stamp_cpu.cast::<u32>()));
                classic_stamp_done(cur, last_target)
            };
            (dn == wr && rd == wr, stamp_ok)
        }
    }

    pub(crate) fn classic_qstate_idle(
        &self, qs_cpu: *mut u8, stamp_cpu: *mut u8, last_target: Option<u32>,
    ) -> bool {
        if !self.spec.is_classic() || qs_cpu.is_null() || self.stopped() { return true; }
        if self.is_classic_recovering() { return false; }
        let (ring_done, stamp_done) = Self::classic_qstate_state(qs_cpu, stamp_cpu, last_target);
        ring_done && stamp_done
    }

    pub(crate) fn classic_comp_pipe_idle(&self, pipe: &ClassicCompPipe) -> bool {
        // SAFETY: both offsets lie within `fw_scratch` (`CL_PIPE_SCRATCH_BYTES`).
        unsafe {
            self.classic_qstate_idle(
                pipe.fw_scratch.cpu.add(CL_QSTATE_OFF),
                pipe.fw_scratch.cpu.add(CL_USER_STAMP_OFF),
                (pipe.submitted != 0).then_some(pipe.last_target),
            )
        }
    }

    fn classic_quarantine_idle(
        &self, queues: &[(*mut u8, *mut u8)], last_target: Option<u32>, last_rgen: u64,
    ) -> bool {
        if self.stopped() { return true; }
        if self.is_classic_recovering() { return false; }
        let cur_rgen = self.reset_generation();
        queues.iter().all(|&(qs, stamp)| {
            let (ring_done, stamp_done) = Self::classic_qstate_state(qs, stamp, last_target);
            classic_pipe_reclaimable(ring_done, stamp_done, last_rgen, cur_rgen)
        })
    }

    pub(crate) fn quarantine_classic_comp_pipe(
        &self, pipe: KBox<ClassicCompPipe>, vm: Arc<crate::vm::Vm>, claim: Option<QuotaClaim>,
    ) {
        let mut q = self.quarantined_classic_comp.lock();
        match q.get_mut(pipe.qid as usize) {
            Some(slot @ None) => {
                self.classic_quarantine_waiting.entered(false);
                *slot = Some(ClassicCompQuarantine {
                    pipe, vm, _claim: claim,
                });
                drop(q);
                self.sweep_quarantine_soon();
            }
            _ => {
                drop(q);
                pr_warn!(
                    "drm_aurora: classic compute pipe {} already quarantined, leaking it\n",
                    pipe.qid
                );
                core::mem::forget(claim);
                let _ = KBox::into_raw(pipe);
                let _ = Arc::into_raw(vm);
            }
        }
    }

    pub(crate) fn quarantine_classic_render_pipe(
        &self, pipe: KBox<ClassicRenderPipe>, vm: Arc<crate::vm::Vm>, claim: QuotaClaim,
    ) {
        let mut q = self.quarantined_classic_render.lock();
        match q.get_mut(pipe.pair_id as usize) {
            Some(slot @ None) => {
                self.classic_quarantine_waiting.entered(false);
                *slot = Some(ClassicRenderQuarantine {
                    pipe, vm,
                    _claim: Some(claim),
                });
                drop(q);
                self.sweep_quarantine_soon();
            }
            _ => {
                drop(q);
                pr_warn!(
                    "drm_aurora: classic render pair {} already quarantined, leaking it\n",
                    pipe.pair_id
                );
                core::mem::forget(claim);
                let _ = KBox::into_raw(pipe);
                let _ = Arc::into_raw(vm);
            }
        }
    }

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
                self.classic_quarantine_idle(
                    &qs, (e.pipe.submitted != 0).then_some(e.pipe.last_target), e.pipe.last_rgen,
                )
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
                        ( e.pipe.rgraph.cpu.add(CL_R_TA_QSTATE_OFF),
                        e.pipe.rgraph.cpu.add(CL_R_TA_USER_STAMP_OFF), ), (
                        e.pipe.rgraph.cpu.add(CL_R_FS_QSTATE_OFF),
                        e.pipe.rgraph.cpu.add(CL_R_FS_USER_STAMP_OFF), ),
                    ]
                };
                self.classic_quarantine_idle(
                    &qs, (e.pipe.submitted != 0).then_some(e.pipe.last_target), e.pipe.last_rgen,
                )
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
}
