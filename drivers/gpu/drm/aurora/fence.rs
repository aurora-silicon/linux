// SPDX-License-Identifier: GPL-2.0-only

//! Lock-minimal per-QID hard-IRQ stamp-to-fence retirement ring and
//! avoid-ID hardware flush slot allocator.

use core::sync::atomic::{AtomicBool, AtomicPtr, AtomicU32, AtomicU64, AtomicU8, Ordering};
use kernel::bindings;
use kernel::dma_fence::{Fence, FenceContexts, FenceMemory, FenceObject, FenceOps, RawDmaFence};
use kernel::drm::gem::{BaseObject, IntoGEMObject};
use kernel::prelude::*;
use kernel::sync::aref::ARef;
use kernel::sync::{new_spinlock_irq, Arc, SpinLockIrq};
use kernel::time::{ClockId, Monotonic};
use kernel::uapi;

use crate::gem::AuroraBo;
use crate::qos::{QosOwner, SksmQos};
use crate::shim;

static PUBLICATIONS: AtomicU64 = AtomicU64::new(0);

pub(crate) fn now_ns() -> u64 {
    <Monotonic as ClockId>::ktime_get() as u64
}

/// Persistent `drm_gem_shmem_vmap` over a user timestamp BO, shared via `Arc` between a VM's
/// small LRU cache and in-flight [`TimestampWrite`] records so steady-state timestamped submits
/// avoid per-submit `kzalloc`, `dma_resv_lock`, `vmap`, and `vunmap`.
pub(crate) struct TsVmap {
    bo: ARef<AuroraBo>,
    cookie: *mut shim::GemVmapCookie,
    cpu: *mut u8,
    is_wb: bool,
}

// SAFETY: `TsVmap` owns an `ARef<AuroraBo>` and an immutable `drm_gem_shmem_vmap` torn down only
// in `Drop` (which runs before `bo` is dropped).
unsafe impl Send for TsVmap {}
// SAFETY: `TsVmap` fields are immutable after construction; hard-IRQ timestamp writes are
// single-cell volatile stores to validated offsets.
unsafe impl Sync for TsVmap {}

impl TsVmap {
    pub(crate) fn new(bo: ARef<AuroraBo>) -> Result<Arc<Self>> {
        let is_wb = (bo.flags & uapi::drm_aurora_gem_flags_DRM_AURORA_GEM_WRITEBACK) != 0;
        let (cpu, cookie) = shim::gem_vmap(bo.as_raw()).ok_or(ENOMEM)?;
        Arc::new(
            Self {
                bo,
                cookie,
                cpu,
                is_wb,
            },
            GFP_KERNEL,
        )
        .map_err(|_| ENOMEM)
    }

    #[inline]
    pub(crate) fn is_purged(&self) -> bool {
        self.bo.is_purged()
    }
}

impl Drop for TsVmap {
    fn drop(&mut self) {
        if !self.cookie.is_null() {
            shim::gem_vunmap(self.bo.as_raw(), self.cookie);
            self.cookie = core::ptr::null_mut();
        }
    }
}

pub(crate) struct TimestampWrite {
    vmap: Arc<TsVmap>,
    offset: usize,
    which: usize,
}

impl TimestampWrite {
    pub(crate) fn from_vmap(vmap: Arc<TsVmap>, offset: usize, which: usize) -> Result<Self> {
        if offset.checked_add(8).is_none_or(|e| e > vmap.bo.size()) || which > 3 {
            return Err(EINVAL);
        }
        Ok(Self {
            vmap,
            offset,
            which,
        })
    }

    #[inline]
    pub(crate) fn write_hardirq(&self, ts: u64) {
        let val = ts.max(1).to_le();
        // SAFETY: `offset + 8 <= vmap.bo.size()` was verified in `from_vmap()` and `vmap.cpu`
        // remains vmapped for the lifetime of `self.vmap`.
        unsafe {
            let p = self.vmap.cpu.add(self.offset);
            if ((p as usize) & 7) == 0 {
                core::ptr::write_volatile(p.cast::<u64>(), val);
            } else {
                for (i, b) in val.to_ne_bytes().iter().enumerate() {
                    core::ptr::write_volatile(p.add(i), *b);
                }
            }
            if self.vmap.is_wb {
                shim::clean_range(p, 8);
            }
        }
    }
}

pub(crate) struct TsDropNode {
    pub(crate) writes: KVec<TimestampWrite>,
    next: Option<KBox<TsDropNode>>,
}

impl TsDropNode {
    pub(crate) fn new(writes: KVec<TimestampWrite>) -> Result<KBox<Self>> {
        Ok(KBox::new(Self { writes, next: None }, GFP_KERNEL)?)
    }
}

pub(crate) struct TsDropList {
    head: Option<KBox<TsDropNode>>,
}

impl TsDropList {
    pub(crate) const fn new() -> Self {
        Self { head: None }
    }

    pub(crate) fn push(&mut self, mut node: KBox<TsDropNode>) {
        node.next = self.head.take();
        self.head = Some(node);
    }

    pub(crate) fn take_all(&mut self) -> Self {
        Self {
            head: self.head.take(),
        }
    }

    fn append(&mut self, mut other: Self) {
        while let Some(mut node) = other.head.take() {
            other.head = node.next.take();
            self.push(node);
        }
    }

    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn len(&self) -> usize {
        core::iter::successors(self.head.as_ref(), |node| node.next.as_ref()).count()
    }
}

impl Drop for TsDropList {
    fn drop(&mut self) {
        let mut cur = self.head.take();
        while let Some(mut node) = cur {
            cur = node.next.take();
            drop(node);
        }
    }
}

pub(crate) const REAPER_BO_SLOTS: usize = 64;

struct ReaperState {
    retired: TsDropList,
    bos: KVec<ARef<AuroraBo>>,
    reserved_bos: usize,
}

/// Reserved slot in [`TsReaper`]'s preallocated BO drop queue so direct reclaim can
/// guarantee an infallible, zero-allocation deferred BO release before dropping VM locks.
pub(crate) struct BoDropSlot<'a> {
    reaper: &'a TsReaper,
    armed: bool,
}

impl BoDropSlot<'_> {
    /// Hands `bo` to the reaper work item without allocating or dropping it in caller context.
    pub(crate) fn defer(mut self, bo: ARef<AuroraBo>) {
        self.armed = false;
        {
            let mut st = self.reaper.state.lock();
            st.reserved_bos = st.reserved_bos.saturating_sub(1);
            let _ = st.bos.push_within_capacity(bo);
        }
        shim::work_queue(self.reaper.work.load(Ordering::Acquire));
    }
}

impl Drop for BoDropSlot<'_> {
    fn drop(&mut self) {
        if self.armed {
            let mut st = self.reaper.state.lock();
            st.reserved_bos = st.reserved_bos.saturating_sub(1);
        }
    }
}

/// Frees retired timestamp mappings and purged BO references from a work item, for memory
/// reclaim. Unmapping one and dropping the last reference to an object both take locks
/// (`dma_resv`, `vma_offset_manager`), which the task in reclaim, or one waiting for memory,
/// may hold.
#[pin_data(PinnedDrop)]
pub(crate) struct TsReaper {
    #[pin]
    state: SpinLockIrq<ReaperState>,
    work: AtomicPtr<shim::WorkCtx>,
}

impl TsReaper {
    pub(crate) fn new() -> Result<Pin<KBox<Self>>> {
        let bos = KVec::with_capacity(REAPER_BO_SLOTS, GFP_KERNEL)?;
        let reaper = KBox::pin_init(
            pin_init!(Self {
                state <- new_spinlock_irq!(ReaperState {
                    retired: TsDropList::new(),
                    bos,
                    reserved_bos: 0,
                }),
                work: AtomicPtr::new(core::ptr::null_mut()),
            }),
            GFP_KERNEL,
        )?;
        let ctx = core::ptr::from_ref(&*reaper).cast_mut().cast();
        let work = shim::work_alloc(ts_reaper_cb, ctx);
        if work.is_null() {
            return Err(ENOMEM);
        }
        reaper.work.store(work, Ordering::Release);
        Ok(reaper)
    }

    /// Leaves `retired` to the work item. Neither sleeps nor allocates.
    pub(crate) fn defer(&self, retired: TsDropList) {
        if retired.head.is_none() {
            return;
        }
        self.state.lock().retired.append(retired);
        shim::work_queue(self.work.load(Ordering::Acquire));
    }

    /// Reserve one preallocated slot for deferring an `ARef<AuroraBo>` drop out of reclaim.
    /// Neither sleeps nor allocates.
    pub(crate) fn try_reserve_bo(&self) -> Option<BoDropSlot<'_>> {
        let mut st = self.state.lock();
        if st.bos.len().saturating_add(st.reserved_bos) >= st.bos.capacity() {
            return None;
        }
        st.reserved_bos += 1;
        Some(BoDropSlot {
            reaper: self,
            armed: true,
        })
    }

    /// Waits for the work item and returns the number of items it left.
    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn flush(&self) -> usize {
        shim::work_flush(self.work.load(Ordering::Acquire));
        let st = self.state.lock();
        st.retired.len() + st.bos.len()
    }
}

#[pinned_drop]
impl PinnedDrop for TsReaper {
    fn drop(self: Pin<&mut Self>) {
        /* Waits for a running pass. Mappings and BOs still queued are freed with `state`. */
        shim::work_destroy(self.work.load(Ordering::Acquire));
    }
}

extern "C" fn ts_reaper_cb(ctx: *mut core::ffi::c_void) {
    // SAFETY: `ctx` is the pinned `TsReaper` that owns this work item and destroys it, waiting for
    // this callback, before it goes away.
    let reaper = unsafe { &*ctx.cast::<TsReaper>() };
    loop {
        let mut bos: [Option<ARef<AuroraBo>>; 16] = [const { None }; 16];
        let mut n = 0usize;
        let retired = {
            let mut st = reaper.state.lock();
            while n < bos.len() {
                let Some(bo) = st.bos.pop() else { break };
                bos[n] = Some(bo);
                n += 1;
            }
            st.retired.take_all()
        };
        let done = n == 0 && retired.head.is_none();
        drop(retired);
        drop(bos);
        if done {
            break;
        }
    }
}

#[derive(Clone, Copy)]
pub(crate) enum FwTimes {
    None,
    M5Compute([u64; 2]),
    G17pCompute([u64; 2]),
    G17pRender(*const u64),
    M5Render(*const u64),
    ClassicCompute(*const u8),
    ClassicRender(*const u8),
    /// Tier 3 WC timestamp pointers read in hardirq on retirement: compute `[start, end]`, or
    /// `(ta [start, end], fs [start, end])`.
    Tier3Compute(*const u8),
    Tier3Render(*const u8, *const u8),
}

impl FwTimes {
    fn stages(self, t: &[u64; 4]) -> [bool; 2] {
        let stage_ok = |s: u64, e: u64| s != 0 && e >= s;
        match self {
            Self::None => [false, false],
            Self::M5Compute(_)
            | Self::G17pCompute(_)
            | Self::ClassicCompute(_)
            | Self::Tier3Compute(_) => [stage_ok(t[0], t[1]), false],
            Self::G17pRender(_) => {
                let ok = stage_ok(t[0], t[1]) && stage_ok(t[2], t[3]);
                [ok, ok]
            }
            Self::M5Render(_) | Self::ClassicRender(_) | Self::Tier3Render(_, _) => {
                [stage_ok(t[0], t[1]), stage_ok(t[2], t[3])]
            }
        }
    }

    fn valid(self, t: &[u64; 4]) -> bool {
        match (self, self.stages(t)) {
            (
                Self::M5Compute(_)
                | Self::G17pCompute(_)
                | Self::ClassicCompute(_)
                | Self::Tier3Compute(_),
                [first, _],
            ) => first,
            (_, [first, fragment]) => first && fragment,
        }
    }

    pub(crate) fn user_ns(self, t: Option<&[u64; 4]>, retired_ns: u64) -> [u64; 4] {
        let Some(t) = t else {
            return [retired_ns; 4];
        };
        let ns = |tick| shim::counter_to_ns(tick, COMMAND_TIMESTAMP_HZ);
        match self.stages(t) {
            [true, true] => [ns(t[0]), ns(t[1]), ns(t[2]), ns(t[3])],
            [true, false] => {
                let (start, end) = (ns(t[0]), ns(t[1]));
                let fragment = retired_ns.max(end);
                [start, end, fragment, fragment]
            }
            [false, true] => {
                let (start, end) = (ns(t[2]), ns(t[3]));
                let ts = if t[0] != 0 && t[0] <= t[2] { ns(t[0]) } else { retired_ns.min(start) };
                let te = retired_ns.min(start).max(ts);
                [ts, te, start, end]
            }
            [false, false] => [retired_ns; 4],
        }
    }

    fn words(self) -> Option<[u64; 4]> {
        let read_pair = |p: *const u8| -> [u64; 2] {
            let mut out = [0u64; 2];
            for (v, o) in out.iter_mut().zip([0usize, 8]) {
                // SAFETY: `p` covers the 16-byte WC stamp pair while the command can retire.
                let (lo, hi) = unsafe {
                    (
                        core::ptr::read_volatile(p.add(o).cast::<u32>()),
                        core::ptr::read_volatile(p.add(o + 4).cast::<u32>()),
                    )
                };
                *v = u64::from(u32::from_le(lo)) | (u64::from(u32::from_le(hi)) << 32);
            }
            out
        };
        let (p, offs, cached): (*const u8, &[usize], bool) = match self {
            Self::None => return None,
            Self::M5Compute([start, end]) | Self::G17pCompute([start, end]) => {
                return Some([start, end, 0, 0]);
            }
            Self::Tier3Render(ta, fs) => {
                shim::dsb_ld();
                let [t0, t1] = read_pair(ta);
                let [f0, f1] = read_pair(fs);
                return Some([t0, t1, f0, f1]);
            }
            Self::G17pRender(p) => (p.cast(), &[0, 8], false),
            Self::M5Render(p) => (p.cast(), &[0, 8, 0x10, 0x18], false),
            Self::ClassicCompute(p) => (p, &[0, 8], true),
            Self::ClassicRender(p) => (p, &[0, 8, 0x20, 0x28], false),
            Self::Tier3Compute(p) => (p, &[0, 8], false),
        };
        if cached {
            shim::flush_inval_range(p, offs[offs.len() - 1] + 8);
        } else if matches!(self, Self::ClassicRender(_) | Self::Tier3Compute(_)) {
            shim::dsb_ld();
        } else {
            core::sync::atomic::fence(Ordering::Acquire);
        }
        let mut w = [0u64; 4];
        for (v, &o) in w.iter_mut().zip(offs) {
            // SAFETY: the record holds the u64 at `o` and stays mapped while the command can
            let (lo, hi) = unsafe {
                (
                    core::ptr::read_volatile(p.add(o).cast::<u32>()),
                    core::ptr::read_volatile(p.add(o + 4).cast::<u32>()),
                )
            };
            *v = u64::from(u32::from_le(lo)) | (u64::from(u32::from_le(hi)) << 32);
        }
        Some(match self {
            Self::G17pRender(_) => [w[0], w[0], w[0], w[1]],
            _ => w,
        })
    }

    fn unexecuted(self, ticks: Option<&[u64; 4]>) -> bool {
        match (self, ticks) {
            (Self::G17pCompute(_), Some(t)) => t[0] == t[1],
            (Self::G17pRender(_), Some(t)) => t[0] == t[3],
            _ => false,
        }
    }
}

pub(crate) const COMMAND_TIMESTAMP_HZ: u64 = 24_000_000;

pub(crate) const ENGINE_TILING: usize = 0;
pub(crate) const ENGINE_RENDER: usize = 1;
pub(crate) const ENGINE_COMPUTE: usize = 2;

// Retirements from different pipes can arrive in either order. Keep the most
// recent disjoint spans per file and engine. Once a span leaves the window,
// freeze the prefix through its end so a late record cannot bill it again.
struct BusyTime {
    spans: KVec<(u64, u64)>,
    through: u64,
    ticks: u64,
}

impl BusyTime {
    fn new() -> Result<Self> {
        Ok(Self {
            spans: KVec::with_capacity(STAMP_RING_SIZE, GFP_KERNEL)?,
            through: 0,
            ticks: 0,
        })
    }

    fn add_union(&mut self, mut start: u64, mut end: u64) {
        if start == 0 || end <= start || end - start > COMMAND_TIMESTAMP_HZ * DISCONTINUITY_S {
            return;
        }
        let spans = &mut self.spans;
        if let Some(&(_, last)) = spans.last() {
            if last.saturating_sub(end) > COMMAND_TIMESTAMP_HZ * DISCONTINUITY_S {
                spans.clear();
                self.through = 0;
            }
        }
        start = start.max(self.through);
        if start >= end {
            return;
        }

        let mut i = spans.partition_point(|&(_, e)| e < start);
        let first = i;
        let mut overlap = 0;
        while let Some(&(s, e)) = spans.get(i) {
            if s > end {
                break;
            }
            start = start.min(s);
            end = end.max(e);
            overlap += e - s;
            i += 1;
        }
        if i != first {
            spans[first] = (start, end);
            spans.drain(first + 1..i);
        } else {
            if spans.len() == spans.capacity() {
                if i == 0 {
                    return;
                }
                self.through = spans[0].1;
                let _ = spans.remove(0);
                i -= 1;
            }
            let _ = spans.insert_within_capacity(i, (start, end));
        }
        self.ticks = self.ticks.saturating_add(end - start - overlap);
    }
}

fn advance_covered(covered: &mut [u64; 3], engine: usize, start: u64, end: u64) {
    if start == 0 || end <= start {
        return;
    }
    let mark = &mut covered[engine];
    let limit = COMMAND_TIMESTAMP_HZ * DISCONTINUITY_S;
    let from = if mark.saturating_sub(start) > limit { start } else { start.max(*mark) };
    if from < end {
        *mark = end;
    }
}

/// On G17P, firmware records compute `t[0]` before stamp waits resolve and reports render passes
/// as `[TA_start, FS_end]` across any dependency wait gap. Clamp `start` forward against any
/// waited producer's retired firmware end tick (when present at retire time; late-arriving compute
/// records do not retroactively publish `end_ticks` after the fence leaves the slot) and this
/// slot's already-covered engine mark (ignoring discontinuities past `DISCONTINUITY_S`), capped at
/// `end` so a valid measured pass never turns unmeasured.
fn clamp_g17p_start(fw_times: FwTimes, start: u64, end: u64, dep_end: u64, covered: u64) -> u64 {
    if !matches!(fw_times, FwTimes::G17pCompute(_) | FwTimes::G17pRender(_))
        || start == 0
        || end <= start
    {
        return start;
    }
    let limit = COMMAND_TIMESTAMP_HZ * DISCONTINUITY_S;
    let mut floor = start;
    for mark in [dep_end, covered] {
        if mark > floor && mark.saturating_sub(start) <= limit {
            floor = mark;
        }
    }
    floor.min(end)
}

const DISCONTINUITY_S: u64 = 60;
const KICK_MASK: u64 = (1 << 40) - 1;

// The SKSM dependency word identifies a firmware kick, not a CPU fence or
// stamp slot. In particular the render slot's QID can differ from the FS QID.
const fn kick_id(qid: u32, kick: u64) -> u64 {
    ((qid as u64) << 40) | (kick & KICK_MASK)
}

#[derive(Clone, Copy)]
pub(crate) struct EngineKick(u16);

impl EngineKick {
    const NONE: Self = Self(0);
    const PRESENT: u16 = 1 << 14;
    const WAITED: u16 = 1 << 15;
    const QID_MASK: u16 = Self::PRESENT - 1;

    pub(crate) const fn new(qid: u32) -> Self {
        Self(((qid as u16) & Self::QID_MASK) | Self::PRESENT)
    }

    const fn from_option(src: Option<Self>) -> Self {
        match src {
            Some(s) => s,
            None => Self::NONE,
        }
    }

    const fn into_option(self) -> Option<Self> {
        if self.0 & Self::PRESENT != 0 {
            Some(self)
        } else {
            None
        }
    }

    const fn qid(self) -> u32 {
        (self.0 & Self::QID_MASK) as u32
    }

    const fn waited(self) -> bool {
        self.0 & Self::WAITED != 0
    }

    fn set_waited(&mut self) {
        self.0 |= Self::WAITED;
    }
}

const _: () = assert!(crate::chip::MAX_QIDS <= EngineKick::QID_MASK as u32);

// One parent, the other compute channels, both render pairs and imported waits.
const MAX_WAITS: usize = crate::queue::FW_WAITS + crate::queue::COMPUTE_CHANNELS_MAX + 2;

struct ComputeWait {
    id: u64,
    deps: [u64; MAX_WAITS],
    count: usize,
    start: u64,
    end: u64,
}

struct EngineStats {
    busy: [BusyTime; 3],
    retired: [u64; crate::chip::MAX_QIDS as usize],
    waits: KVec<ComputeWait>,
}

impl EngineStats {
    // An IRQ may deliver the consumer record before the producer retires.
    // Resolve only explicit completion waits, never unrelated overlapping work.
    fn complete(&mut self, src: EngineKick, kick: u64, start: u64, end: u64) {
        let qid = src.qid();
        let id = kick_id(qid, kick);
        if let Some(last) = self.retired.get_mut(qid as usize) {
            *last = (*last).max(kick);
        }
        let mut i = 0;
        while i < self.waits.len() {
            let w = &mut self.waits[i];
            if w.id == id {
                w.start = w.start.max(start);
                w.end = end;
            }
            let mut j = 0;
            while j < w.count {
                if w.deps[j] == id {
                    w.start = w.start.max(end);
                    w.count -= 1;
                    w.deps[j] = w.deps[w.count];
                } else {
                    j += 1;
                }
            }
            if w.count == 0 && w.end != 0 {
                self.busy[ENGINE_COMPUTE].add_union(w.start, w.end);
                self.waits.swap_remove(i);
            } else {
                i += 1;
            }
        }
        if !src.waited() && start != 0 {
            self.busy[ENGINE_COMPUTE].add_union(start, end);
        }
    }
}

#[pin_data]
pub(crate) struct EngineTime {
    #[pin]
    stats: SpinLockIrq<EngineStats>,
}

impl EngineTime {
    pub(crate) fn new(admission_stamps: bool) -> Result<Arc<Self>> {
        let busy = [BusyTime::new()?, BusyTime::new()?, BusyTime::new()?];
        let waits = if admission_stamps {
            KVec::with_capacity(STAMP_RING_SIZE, GFP_KERNEL)?
        } else {
            KVec::new()
        };
        Arc::pin_init(
            pin_init!(Self {
                stats <- new_spinlock_irq!(EngineStats {
                    busy,
                    retired: [0; crate::chip::MAX_QIDS as usize],
                    waits,
                }),
            }),
            GFP_KERNEL,
        )
    }

    pub(crate) fn ns(&self, engine: usize) -> u64 {
        shim::counter_to_ns(self.stats.lock().busy[engine].ticks, COMMAND_TIMESTAMP_HZ)
    }

    // Called before publishing a compute kick. A dependency already retired
    // at this point cannot delay its admission. Keep no fence references.
    pub(crate) fn wait_for(
        &self, qid: u32, kick: u64, parent: u64, deps: &[(u32, u64, u64)],
    ) -> EngineKick {
        let mut src = EngineKick::new(qid);
        if parent == 0 && deps.is_empty() {
            return src;
        }
        let mut stats = self.stats.lock();
        let mut w = ComputeWait {
            id: kick_id(qid, kick),
            deps: [0; MAX_WAITS],
            count: 0,
            start: 0,
            end: 0,
        };
        let prior = (parent != 0).then_some((qid, parent));
        let waits = deps.iter().map(|&(q, ts, _)| (q, ts));
        for (q, ts) in Iterator::chain(prior.into_iter(), waits) {
            let Some(&last) = stats.retired.get(q as usize) else { continue };
            // Imported firmware fences carry just the low 40 bits.
            let delta = ts.wrapping_sub(last) & KICK_MASK;
            if last != 0 && (delta == 0 || delta > KICK_MASK / 2) {
                continue;
            }
            src.set_waited();
            let Some(dep) = w.deps.get_mut(w.count) else { return src };
            *dep = kick_id(q, ts);
            w.count += 1;
        }
        if w.count != 0 {
            // A lost timestamp must not pin storage or turn an admission
            // into execution. Retain the waited bit even on eviction.
            if stats.waits.len() == stats.waits.capacity() {
                let _ = stats.waits.remove(0);
            }
            let _ = stats.waits.push_within_capacity(w);
        }
        src
    }

    fn charge(&self, compute: bool, src: Option<EngineKick>, kick: u64, t: &[u64; 4]) {
        let mut stats = self.stats.lock();
        if compute {
            if let Some(src) = src {
                if t[0] != 0 && t[1] > t[0] {
                    stats.complete(src, kick, t[0], t[1]);
                }
            } else {
                stats.busy[ENGINE_COMPUTE].add_union(t[0], t[1]);
            }
        } else {
            stats.busy[ENGINE_TILING].add_union(t[0], t[1]);
            stats.busy[ENGINE_RENDER].add_union(t[2], t[3]);
            if let Some(src) = src {
                if t[2] != 0 && t[3] > t[2] {
                    stats.complete(src, kick, 0, t[3]);
                }
            }
        }
    }
}

pub(crate) const STAMP_RING_SIZE: usize = 64;
const STAMP_RING_MASK: usize = STAMP_RING_SIZE - 1;

pub(crate) struct AuroraFenceData {
    pub(crate) is_compute: bool,
    source: [AtomicU64; 3],
    end_ticks: AtomicU64,
}

/// Memory for the fence of one command.
pub(crate) type StampMemory = FenceMemory<AuroraFenceData>;

static AURORA_FENCE_OPS: AtomicPtr<bindings::dma_fence_ops> = AtomicPtr::new(core::ptr::null_mut());

const SOURCE_VALID: u64 = 1 << 63;
const SOURCE_RENDER: u64 = 1 << 62;
const SOURCE_HOST_TS: u64 = 1 << 61;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) struct FwSource {
    pub(crate) qid: u32,
    pub(crate) ts: u64,
    pub(crate) render: bool,
    pub(crate) vm: u32,
    pub(crate) gen: u64,
    pub(crate) has_host_ts: bool,
}

impl FwSource {
    pub(crate) const fn dep_word(&self) -> u64 {
        kick_id(self.qid & 0xff, self.ts)
    }
}

/// # Safety
///
/// `raw` is a live fence the caller holds a reference to.
unsafe fn aurora_data<'a>(raw: *mut bindings::dma_fence) -> Option<&'a AuroraFenceData> {
    let ops = AURORA_FENCE_OPS.load(Ordering::Relaxed);
    // SAFETY: `raw` is live (caller); `ops` is set once a fence is initialized.
    if ops.is_null() || unsafe { (*raw).ops } != ops.cast_const() {
        return None;
    }
    // SAFETY: a fence with these ops is the first field of a `#[repr(C)] FenceObject` that
    Some(unsafe { &**raw.cast::<FenceObject<AuroraFenceData>>() })
}

pub(crate) fn export_source(fence: &Fence, src: FwSource) {
    // SAFETY: `fence` holds a reference.
    if let Some(d) = unsafe { aurora_data(fence.raw()) } {
        d.source[1].store(u64::from(src.vm), Ordering::Relaxed);
        d.source[2].store(src.gen, Ordering::Relaxed);
        let render = if src.render { SOURCE_RENDER } else { 0 };
        let host_ts = if src.has_host_ts { SOURCE_HOST_TS } else { 0 };
        d.source[0].store(src.dep_word() | render | host_ts | SOURCE_VALID, Ordering::Release);
    }
}

/// # Safety
///
/// `raw` is a live fence the caller holds a reference to.
pub(crate) unsafe fn fw_source(raw: *mut bindings::dma_fence) -> Option<FwSource> {
    // SAFETY: as the caller guarantees.
    let d = unsafe { aurora_data(raw) }?;
    let word = d.source[0].load(Ordering::Acquire);
    if word & SOURCE_VALID == 0 {
        return None;
    }
    Some(FwSource {
        qid: ((word >> 40) & 0xff) as u32,
        ts: word & ((1 << 40) - 1),
        render: word & SOURCE_RENDER != 0,
        vm: d.source[1].load(Ordering::Relaxed) as u32,
        gen: d.source[2].load(Ordering::Relaxed),
        has_host_ts: word & SOURCE_HOST_TS != 0,
    })
}

fn record_fence_end_ticks(fence: &Fence, end_ticks: u64) {
    if end_ticks == 0 {
        return;
    }
    // SAFETY: `fence` holds a live reference.
    if let Some(d) = unsafe { aurora_data(fence.raw()) } {
        d.end_ticks.store(end_ticks, Ordering::Release);
    }
}

fn producer_end_ticks(producers: &[Option<Fence>; 2]) -> u64 {
    let mut latest = 0u64;
    for p in producers.iter().flatten() {
        // SAFETY: `p` holds a live reference.
        if let Some(d) = unsafe { aurora_data(p.raw()) } {
            latest = latest.max(d.end_ticks.load(Ordering::Acquire));
        }
    }
    latest
}

impl AuroraFenceData {
    pub(crate) const fn new(is_compute: bool) -> Self {
        Self {
            is_compute,
            source: [const { AtomicU64::new(0) }; 3],
            end_ticks: AtomicU64::new(0),
        }
    }
}

#[vtable]
impl FenceOps for AuroraFenceData {
    fn get_driver_name<'a>(self: &'a FenceObject<Self>) -> &'a CStr {
        c"aurora-agx"
    }

    fn get_timeline_name<'a>(self: &'a FenceObject<Self>) -> &'a CStr {
        if self.is_compute {
            c"aurora-compute"
        } else {
            c"aurora-render"
        }
    }
}

/// The Classic queue a compute command came from. Queues that share a compute pipe share its
/// stamp slot, but each keeps its own duration history and deadline.
pub(crate) struct ComputeOwner {
    /// EWMA of the queue's recent compute execution durations in microseconds (50% step, stock
    /// `QueueState::compute_ewma_us`, linux#5575 / linux#5589).
    ewma_us: AtomicU32,
    timeout_ms: u32,
}

impl ComputeOwner {
    pub(crate) fn new(timeout_ms: u32) -> Result<Arc<Self>> {
        Ok(Arc::new(
            Self {
                ewma_us: AtomicU32::new(0),
                timeout_ms,
            },
            GFP_KERNEL,
        )?)
    }

    /// 0 before any completion.
    pub(crate) fn ewma_us(&self) -> u32 {
        self.ewma_us.load(Ordering::Relaxed)
    }

    /// Called under the stamp slot's lock.
    fn note_duration_us(&self, us: u32) {
        let next = note_compute_ewma_us(self.ewma_us(), us);
        self.ewma_us.store(next, Ordering::Relaxed);
    }
}

struct StampEntry {
    stamp_value: u64,
    fence: Option<Fence>,
    /// Stays until the entry is reused, so retirement in hardirq never frees it.
    owner: Option<Arc<ComputeOwner>>,
    failed: Option<Error>,
    /// Deferred error delivered when hardware retires the stamp (`mark_entry_failed`).
    pending_err: Option<Error>,
    timestamps: Option<KBox<TsDropNode>>,
    is_compute: bool,
    fw_times: FwTimes,
    engine_kick: EngineKick,
    kick: u64,
    published: u64,
    /// Monotonic timestamp (`now_ns`) when the entry was committed to the slot.
    published_ns: u64,
    unstarted_at_restart: bool,
    recovery_cancelled: bool,
    restart_suspect: bool,
    qos: [QosOwner; 2],
    qos_owners: u8,
    released: bool,
    replays: u8,
    ticks: *const u64,
    watch: Option<WatchAccount>,
    watch_carried: bool,
    firmware_consumer: bool,
    producers: [Option<Fence>; 2],
    classic_pins: [Option<crate::fw::ClassicPipePinGuard>; 2],
    initbm: bool,
    long: bool,
    traversal: bool,
}

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub(crate) struct WatchAccount {
    pub(crate) origin: u64,
    pub(crate) shared: u8,
    pub(crate) deferrals: u8,
    pub(crate) excused: u32,
    pub(crate) execution: u8,
}

impl StampEntry {
    const fn empty() -> Self {
        Self {
            stamp_value: 0,
            fence: None,
            owner: None,
            failed: None,
            pending_err: None,
            timestamps: None,
            is_compute: false,
            fw_times: FwTimes::None,
            engine_kick: EngineKick::NONE,
            kick: 0,
            published: 0,
            published_ns: 0,
            unstarted_at_restart: false,
            recovery_cancelled: false,
            restart_suspect: false,
            qos: [QosOwner::NONE; 2],
            qos_owners: 0,
            released: false,
            replays: 0,
            ticks: core::ptr::null(),
            watch: None,
            watch_carried: false,
            firmware_consumer: false,
            producers: [None, None],
            classic_pins: [None, None],
            initbm: false,
            long: false,
            traversal: false,
        }
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum G17pFront {
    Started,
    Unstarted,
    Finished,
}

fn g17p_pass(p: *const u64) -> [u64; 2] {
    core::sync::atomic::fence(Ordering::Acquire);
    // SAFETY: a G17P render's pass record is two u64s, mapped while the command can retire.
    unsafe {
        [
            u64::from_le(core::ptr::read_volatile(p)),
            u64::from_le(core::ptr::read_volatile(p.add(1))),
        ]
    }
}

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub(crate) struct ReplayGroup {
    pub(crate) innocent: bool,
    pub(crate) abandoned: bool,
    pub(crate) exhausted: bool,
    pub(crate) ran: bool,
    pub(crate) lost: bool,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum ReplayDecision {
    Replay,
    Wait,
    Refuse,
    Fail,
}

pub(crate) fn decide_replay(groups: impl Iterator<Item = ReplayGroup>) -> ReplayDecision {
    let mut front_exhausted = None;
    let mut successor_exhausted = false;
    let mut dropped = false;
    let mut unordered = false;
    for group in groups {
        if !group.innocent {
            return ReplayDecision::Refuse;
        }
        if group.ran {
            if !dropped {
                return ReplayDecision::Wait;
            }
            unordered = true;
            continue;
        }
        if group.lost {
            dropped = true;
            unordered = true;
            continue;
        }
        if !group.abandoned {
            return ReplayDecision::Wait;
        }
        dropped = true;
        match front_exhausted {
            None => front_exhausted = Some(group.exhausted),
            Some(_) => successor_exhausted |= group.exhausted,
        }
    }
    if unordered {
        return ReplayDecision::Fail;
    }
    match front_exhausted {
        Some(true) => ReplayDecision::Replay,
        Some(false) if !successor_exhausted => ReplayDecision::Replay,
        _ => ReplayDecision::Refuse,
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum RestartRecord {
    Render([u64; 2]),
    Compute([u64; 2]),
    None,
}

pub(crate) const MAX_REPLAYS: u8 = 3;

const CANCELLED_TICKS: u64 = 1;

pub(crate) fn restart_group(
    record: RestartRecord, covered: bool, kept: bool, failed: bool, replays: u8,
) -> ReplayGroup {
    let mut group = ReplayGroup {
        innocent: !failed,
        exhausted: replays >= MAX_REPLAYS,
        ..ReplayGroup::default()
    };
    if failed || !covered {
        return group;
    }
    let (ran, untouched) = match record {
        RestartRecord::Render([start, end]) => (start != 0 && end != 0, start == 0 && end == 0),
        RestartRecord::Compute([start, end]) => {
            let unexecuted =
                start == end || (start != 0 && end >= start && end - start <= CANCELLED_TICKS);
            (!unexecuted && start != 0 && end > start, start == end)
        }
        RestartRecord::None => (false, false),
    };
    if ran {
        group.ran = true;
    } else if kept && untouched {
        group.abandoned = true;
    } else {
        group.lost = true;
    }
    group
}

pub(crate) fn consumed(mut group: ReplayGroup, consumer: bool) -> ReplayGroup {
    if consumer && group.abandoned {
        group.abandoned = false;
        group.lost = true;
    }
    group
}

pub(crate) fn recovery_cancelled_group(mut group: ReplayGroup, cancelled: bool) -> ReplayGroup {
    if cancelled && group.ran {
        group.ran = false;
        group.lost = true;
    }
    group
}

#[derive(Clone, Copy, Debug)]
pub(crate) struct SetMember {
    pub(crate) published: u64,
    pub(crate) stamp: u64,
    pub(crate) group: ReplayGroup,
    pub(crate) kept_compute: bool,
    pub(crate) waiting_ring_drain: bool,
    pub(crate) live_uncovered: bool,
    pub(crate) released: bool,
    pub(crate) words: Option<[u64; 2]>,
}

pub(crate) struct Parked {
    pub(crate) stamp: u64,
    pub(crate) fence: Fence,
    pub(crate) timestamps: Option<KBox<TsDropNode>>,
    pub(crate) replays: u8,
    pub(crate) watch: Option<WatchAccount>,
}

fn g17p_ticks(p: *const u64) -> [u64; 2] {
    g17p_pass(p)
}

enum PrepFence {
    New(StampMemory),
    Replay(Fence),
}

pub(crate) struct StampPrep {
    fence: Option<PrepFence>,
    is_compute: bool,
    replays: u8,
    watch: Option<WatchAccount>,
    pub(crate) barriers: u8,
    pub(crate) owner: Option<Arc<ComputeOwner>>,
}

struct StampSlotInner {
    next_stamp: u64,
    retired_stamp: u64,
    head: usize,
    tail: usize,
    ring: [StampEntry; STAMP_RING_SIZE],
    retired_ts: TsDropList,
    vm_status_ptr: *mut uapi::drm_aurora_vm_status_page,
    usage: Option<Arc<EngineTime>>,
    covered: [u64; 3],
    failed_unsettled: u64,
    host_ts_through: u64,
    late_kicks: [LateKick; LATE_KICKS],
    late_next: usize,
    qos: Option<Arc<SksmQos>>,
    worker: *mut core::ffi::c_void,
    kept_at: u64,
    watch: bool,
    held_qos: [HeldQos; STAMP_RING_SIZE],
    held_qos_len: usize,
    initbm_live: Option<Arc<AtomicU32>>,
    held_traversal: u64,
}

#[derive(Copy, Clone)]
struct LateKick {
    kick: u64,
    src: EngineKick,
    dep_end: u64,
    g17p: bool,
}

impl LateKick {
    const NONE: Self = Self {
        kick: 0,
        src: EngineKick::NONE,
        dep_end: 0,
        g17p: false,
    };
}

#[derive(Copy, Clone)]
struct HeldQos {
    stamp: u64,
    qos: [QosOwner; 2],
    n: u8,
}

impl HeldQos {
    const NONE: Self = Self {
        stamp: 0,
        qos: [QosOwner::NONE; 2],
        n: 0,
    };
}

impl Drop for StampSlotInner {
    fn drop(&mut self) {
        while self.tail != self.head {
            self.leaves(self.tail & STAMP_RING_MASK);
            self.tail = self.tail.wrapping_add(1);
        }
        self.complete_held_qos(None);
    }
}

impl StampSlotInner {
    fn any_recovery_cancelled(&self) -> bool {
        let mut i = self.tail;
        while i != self.head {
            if self.ring[i & STAMP_RING_MASK].recovery_cancelled {
                return true;
            }
            i = i.wrapping_add(1);
        }
        false
    }

    fn leaves(&mut self, idx: usize) {
        self.ring[idx].restart_suspect = false;
        let n = core::mem::take(&mut self.ring[idx].qos_owners);
        if n != 0 {
            if let Some(qos) = self.qos.as_ref() {
                qos.complete(&self.ring[idx].qos[..usize::from(n)]);
            }
        }
        if core::mem::take(&mut self.ring[idx].initbm) {
            if let Some(live) = self.initbm_live.as_ref() {
                live.fetch_sub(1, Ordering::AcqRel);
            }
        }
    }

    fn leaves_into(&mut self, idx: usize, batch: &mut SignalBatch) {
        self.ring[idx].restart_suspect = false;
        let n = core::mem::take(&mut self.ring[idx].qos_owners);
        if n != 0 {
            batch.push_qos(self.qos.as_ref(), &self.ring[idx].qos[..usize::from(n)]);
        }
        if core::mem::take(&mut self.ring[idx].initbm) {
            if let Some(live) = self.initbm_live.as_ref() {
                live.fetch_sub(1, Ordering::AcqRel);
            }
        }
    }

    fn hold_qos(&mut self, idx: usize) {
        let n = core::mem::take(&mut self.ring[idx].qos_owners);
        if n == 0 {
            return;
        }
        let held = HeldQos {
            stamp: self.ring[idx].stamp_value,
            qos: self.ring[idx].qos,
            n,
        };
        if let Some(h) = self.held_qos.get_mut(self.held_qos_len) {
            *h = held;
            self.held_qos_len += 1;
        } else if let Some(qos) = self.qos.as_ref() {
            qos.complete(&held.qos[..usize::from(n)]);
        }
    }

    fn complete_held_qos(&mut self, upto: Option<u64>) {
        let mut i = 0;
        while i < self.held_qos_len {
            let Some(h) = self.held_qos.get(i).copied() else {
                break;
            };
            if upto.is_some_and(|s| h.stamp > s) {
                i += 1;
                continue;
            }
            if let Some(qos) = self.qos.as_ref() {
                qos.complete(&h.qos[..usize::from(h.n)]);
            }
            self.held_qos_len -= 1;
            let last = self.held_qos.get(self.held_qos_len).copied();
            if let (Some(slot), Some(last)) = (self.held_qos.get_mut(i), last) {
                *slot = last;
            }
        }
    }

    /// Move completed held QoS entries into `batch`. Returns `true` when all eligible entries
    /// were drained, or `false` if `batch` ran out of QoS capacity.
    fn drain_held_qos_into(&mut self, upto: Option<u64>, batch: &mut SignalBatch) -> bool {
        let mut i = 0;
        while i < self.held_qos_len {
            let Some(h) = self.held_qos.get(i).copied() else {
                break;
            };
            if upto.is_some_and(|s| h.stamp > s) {
                i += 1;
                continue;
            }
            if !batch.can_push_qos(self.qos.as_ref(), usize::from(h.n)) {
                return false;
            }
            batch.push_qos(self.qos.as_ref(), &h.qos[..usize::from(h.n)]);
            self.held_qos_len -= 1;
            let last = self.held_qos.get(self.held_qos_len).copied();
            if let (Some(slot), Some(last)) = (self.held_qos.get_mut(i), last) {
                *slot = last;
            }
        }
        true
    }
}

pub(crate) const SIGNAL_BATCH_SIZE: usize = 32;
const QOS_BATCH_SIZE: usize = SIGNAL_BATCH_SIZE * 3;

/// Stack-buffered retired fences and SKSM QoS completions collected while `Firmware::slots` and
/// `StampSlot::inner` are held, then flushed strictly outside both locks.
pub(crate) struct SignalBatch {
    fences: [Option<Fence>; SIGNAL_BATCH_SIZE],
    len: usize,
    qos: Option<Arc<SksmQos>>,
    qos_owners: [QosOwner; QOS_BATCH_SIZE],
    qos_len: usize,
}

impl SignalBatch {
    pub(crate) const fn new() -> Self {
        Self {
            fences: [const { None }; SIGNAL_BATCH_SIZE],
            len: 0,
            qos: None,
            qos_owners: [QosOwner::NONE; QOS_BATCH_SIZE],
            qos_len: 0,
        }
    }

    #[inline]
    pub(crate) fn is_full(&self) -> bool {
        self.len >= SIGNAL_BATCH_SIZE || self.qos_len + 2 > QOS_BATCH_SIZE
    }

    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn len(&self) -> usize {
        self.len
    }

    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn qos_len(&self) -> usize {
        self.qos_len
    }

    #[inline]
    fn can_push_qos(&self, qos: Option<&Arc<SksmQos>>, n: usize) -> bool {
        if n == 0 {
            return true;
        }
        let Some(q) = qos else {
            return true;
        };
        if self.qos_len + n > QOS_BATCH_SIZE {
            return false;
        }
        if self.qos_len != 0 {
            if let Some(existing) = self.qos.as_ref() {
                if !Arc::ptr_eq(existing, q) {
                    return false;
                }
            }
        }
        true
    }

    #[inline]
    fn can_push_entry(&self, has_fence: bool, qos: Option<&Arc<SksmQos>>, qos_n: usize) -> bool {
        (!has_fence || self.len < SIGNAL_BATCH_SIZE) && self.can_push_qos(qos, qos_n)
    }

    #[inline]
    fn push_fence(&mut self, fence: Fence) -> usize {
        let idx = self.len;
        self.fences[idx] = Some(fence);
        self.len = idx + 1;
        idx
    }

    #[inline]
    fn fence_at(&self, idx: usize) -> Option<&Fence> {
        self.fences.get(idx).and_then(Option::as_ref)
    }

    #[inline]
    fn push_qos(&mut self, qos: Option<&Arc<SksmQos>>, owners: &[QosOwner]) {
        if owners.is_empty() {
            return;
        }
        let Some(q) = qos else {
            return;
        };
        if self.qos.as_ref().is_none_or(|cur| !Arc::ptr_eq(cur, q)) {
            self.qos = Some(Arc::clone(q));
        }
        let end = self.qos_len + owners.len();
        self.qos_owners[self.qos_len..end].copy_from_slice(owners);
        self.qos_len = end;
    }

    /// Complete all buffered SKSM QoS owners and signal all buffered fences.
    /// Must be called strictly outside `Firmware::slots` and `StampSlot::inner`.
    #[inline(never)]
    pub(crate) fn flush(&mut self) {
        let qn = core::mem::take(&mut self.qos_len);
        if qn != 0 {
            if let Some(qos) = self.qos.take() {
                qos.complete(&self.qos_owners[..qn]);
            }
        } else {
            self.qos = None;
        }
        let fn_len = core::mem::take(&mut self.len);
        if fn_len != 0 {
            shim::signal_draining(&mut self.fences[..fn_len]);
        }
    }
}

impl Drop for SignalBatch {
    fn drop(&mut self) {
        if self.len != 0 || self.qos_len != 0 {
            self.flush();
        }
    }
}

const LATE_KICKS: usize = 16;

pub(crate) const fn stamp_covers(raw: u32, published: u64) -> bool {
    let delta = raw.wrapping_sub((published as u32) << 8);
    delta & 0xff == 0 && delta < 0x8000_0000
}

#[inline]
pub(crate) fn m5_stamp_covers(raw: u32, published: u64) -> bool {
    if !stamp_covers(raw, published) {
        return false;
    }
    core::sync::atomic::fence(Ordering::Acquire);
    true
}

#[inline]
pub(crate) fn m5_compute_stamp(raw: u32, retired: u64) -> u64 {
    if m5_stamp_covers(raw, retired.wrapping_add(1)) {
        u64::from(raw >> 8)
    } else {
        retired & 0x00ff_ffff
    }
}

pub(crate) fn m5_render_stamp(ta: u32, fs: u32, retired: u64) -> u64 {
    let next = retired.wrapping_add(1);
    if !stamp_covers(ta, next) || !stamp_covers(fs, next) {
        return retired & 0x00ff_ffff;
    }
    let common = if stamp_newer(ta, fs) { fs } else { ta };
    core::sync::atomic::fence(Ordering::Acquire);
    u64::from(common >> 8)
}

pub(crate) const fn stamp_newer(a: u32, b: u32) -> bool {
    let delta = a.wrapping_sub(b);
    delta != 0 && delta < 0x8000_0000
}

// SAFETY: `vm_status_ptr` points to a pinned shmem vmap detached under `SpinLockIrq` before drop;
unsafe impl Send for StampSlotInner {}

#[pin_data]
pub(crate) struct StampSlot {
    qid: u32,
    fence_ctx: FenceContexts,
    #[pin]
    inner: SpinLockIrq<StampSlotInner>,
    settled_unfinished: AtomicU64,
    retired_mirror: AtomicU64,
    progress_ns: AtomicU64,
    newest_retired: AtomicU64,
    retired_at_ns: AtomicU64,
    allowance_ms: AtomicU32,
    compute_fault: AtomicU64,
    timed_out: AtomicBool,
    collateral: AtomicU64,
    running_restart: AtomicU64,
    running_mark: AtomicU64,
    newest_executed: AtomicU64,
    heavy_run: AtomicU8,
    has_recovery_cancelled: AtomicBool,
}

/// Update a queue's compute execution duration EWMA (microseconds) using stock's symmetric 50%
/// step clamped to `1..=100_000` us (`QueueState::note_compute_us`, g16/queue.rs).
pub(crate) const fn note_compute_ewma_us(prev: u32, us: u32) -> u32 {
    let clamped = if us < 1 {
        1
    } else if us > 100_000 {
        100_000
    } else {
        us
    };
    if prev == 0 {
        clamped
    } else {
        prev.saturating_add(clamped) / 2
    }
}

const SIBLING_EXECUTION_TICKS: u64 = 100_000 * COMMAND_TIMESTAMP_HZ / 1_000_000_000;
const SIBLING_SUSTAINED_KICKS: u8 = 2;

pub(crate) fn heavy_run(run: u8, start: u64, end: u64) -> u8 {
    if end < start {
        0
    } else if end - start >= SIBLING_EXECUTION_TICKS {
        run.saturating_add(1).min(SIBLING_SUSTAINED_KICKS * 2)
    } else {
        run.saturating_sub(1)
    }
}

const RENDER_SIBLING_EXECUTION_TICKS: u64 = 20_000 * COMMAND_TIMESTAMP_HZ / 1_000_000_000;

pub(crate) fn render_heavy_run(run: u8, start: u64, end: u64) -> u8 {
    if start == 0 || end.saturating_sub(start) < RENDER_SIBLING_EXECUTION_TICKS {
        0
    } else {
        run.saturating_add(1)
    }
}

// SAFETY: All interior state is synchronized by `SpinLockIrq`.
unsafe impl Sync for StampSlot {}
// SAFETY: Owned by a queue or device slot table.
unsafe impl Send for StampSlot {}

/// Preserves the earliest non-zero firmware start timestamp across compute preemption/resume.
#[inline]
pub(crate) const fn merge_earliest_start(old: u64, new: u64) -> u64 {
    if old != 0 && new != 0 {
        if old < new { old } else { new }
    } else if old != 0 {
        old
    } else {
        new
    }
}

impl StampSlot {
    #[inline(never)]
    pub(crate) fn new_arc_with_base(
        qid: u32,
        base_stamp: u64,
        vm_status_ptr: *mut uapi::drm_aurora_vm_status_page,
    ) -> Result<Arc<Self>> {
        Arc::pin_init(Self::new_with_base(qid, base_stamp, vm_status_ptr), GFP_KERNEL)
    }

    pub(crate) fn new(
        qid: u32,
        vm_status_ptr: *mut uapi::drm_aurora_vm_status_page,
    ) -> impl PinInit<Self, Error> {
        Self::new_with_base(qid, 0, vm_status_ptr)
    }

    pub(crate) fn new_with_base(
        qid: u32,
        base_stamp: u64,
        vm_status_ptr: *mut uapi::drm_aurora_vm_status_page,
    ) -> impl PinInit<Self, Error> {
        try_pin_init!(Self {
            qid,
            fence_ctx: FenceContexts::new(2, c"aurora-qid", kernel::static_lock_class!())?,
            inner <- new_spinlock_irq!(StampSlotInner {
                next_stamp: base_stamp,
                retired_stamp: base_stamp,
                head: 0,
                tail: 0,
                ring: [const { StampEntry::empty() }; STAMP_RING_SIZE],
                retired_ts: TsDropList::new(),
                vm_status_ptr,
                usage: None,
                covered: [0; 3],
                failed_unsettled: 0,
                host_ts_through: 0,
                late_kicks: [LateKick::NONE; LATE_KICKS],
                late_next: 0,
                qos: None,
                worker: core::ptr::null_mut(),
                kept_at: 0,
                watch: false,
                held_qos: [HeldQos::NONE; STAMP_RING_SIZE],
                held_qos_len: 0,
                initbm_live: None,
                held_traversal: 0,
            }),
            settled_unfinished: AtomicU64::new(0),
            retired_mirror: AtomicU64::new(base_stamp),
            progress_ns: AtomicU64::new(0),
            newest_retired: AtomicU64::new(0),
            retired_at_ns: AtomicU64::new(0),
            allowance_ms: AtomicU32::new(0),
            compute_fault: AtomicU64::new(0),
            timed_out: AtomicBool::new(false),
            collateral: AtomicU64::new(0),
            running_restart: AtomicU64::new(0),
            running_mark: AtomicU64::new(0),
            newest_executed: AtomicU64::new(0),
            heavy_run: AtomicU8::new(0),
            has_recovery_cancelled: AtomicBool::new(false),
        })
    }

    /// Monotonic timestamp (`now_ns`) when this slot last retired a command (0 before any).
    pub(crate) fn retired_at_ns(&self) -> u64 {
        self.retired_at_ns.load(Ordering::Relaxed)
    }

    /// Return the `dma_fence` context ID used for live stamps on this slot.
    pub(crate) fn fence_context(&self) -> u64 {
        /* Context 0 is always valid because `FenceContexts::new(2, ...)` succeeded at init. */
        self.fence_ctx.context_id(0).unwrap_or(0)
    }

    /// Allocate an already-signaled error fence on a dedicated context so it never
    /// signals a higher seqno ahead of live in-flight stamps on context 0.
    pub(crate) fn ended_fence(&self, err: Error) -> Result<Fence> {
        let fobj = self.fence_ctx.new_fence(1, AuroraFenceData::new(true))?;
        let fence = Fence::from_fence(&fobj);
        fence.set_error(err);
        fence.signal();
        Ok(fence)
    }

    #[inline]
    pub(crate) fn current_stamp(&self) -> u64 {
        self.inner.lock().next_stamp
    }

    #[inline]
    pub(crate) fn retired_lockless(&self) -> u64 {
        self.retired_mirror.load(Ordering::Acquire)
    }

    #[inline]
    pub(crate) fn settled_unfinished(&self, stamp: u64) -> bool {
        self.settled_unfinished.load(Ordering::Acquire) >= stamp
    }

    #[inline]
    pub(crate) fn has_recovery_cancelled(&self) -> bool {
        self.has_recovery_cancelled.load(Ordering::Acquire)
    }

    pub(crate) fn has_recovery_cancelled_through(&self, stamp: u64) -> bool {
        if !self.has_recovery_cancelled() {
            return false;
        }
        let g = self.inner.lock();
        let mut i = g.tail;
        while i != g.head {
            let e = &g.ring[i & STAMP_RING_MASK];
            if e.stamp_value > stamp {
                break;
            }
            if e.recovery_cancelled {
                return true;
            }
            i = i.wrapping_add(1);
        }
        false
    }

    pub(crate) fn latest_recovery_cancelled_fence(&self) -> Option<Fence> {
        let g = self.inner.lock();
        let mut i = g.head;
        while i != g.tail {
            i = i.wrapping_sub(1);
            let e = &g.ring[i & STAMP_RING_MASK];
            if e.recovery_cancelled && e.fence.is_some() {
                return e.fence.clone();
            }
        }
        None
    }

    pub(crate) fn set_usage(&self, usage: Arc<EngineTime>) {
        self.inner.lock().usage = Some(usage);
    }

    pub(crate) fn detach_pages(&self) {
        self.inner.lock().vm_status_ptr = core::ptr::null_mut();
    }

    #[inline]
    pub(crate) fn set_base(&self, base_stamp: u64) {
        let mut g = self.inner.lock();
        if g.head == g.tail && base_stamp > g.next_stamp {
            g.next_stamp = base_stamp;
            g.retired_stamp = base_stamp;
            self.retired_mirror.store(base_stamp, Ordering::Release);
        }
    }

    pub(crate) fn note_fault_hardirq(&self, vm_status: u32) {
        let errno = if vm_status == uapi::drm_aurora_vm_status_code_DRM_AURORA_VM_STATUS_LOST {
            ENODEV.to_errno()
        } else {
            EIO.to_errno()
        };
        self.note_fault_errno_hardirq(vm_status, errno);
    }

    pub(crate) fn note_fault_errno_hardirq(&self, vm_status: u32, errno: i32) {
        let g = self.inner.lock();
        let ptr = g.vm_status_ptr;
        if !ptr.is_null() {
            // SAFETY: `vm_status_ptr` is valid while attached under `SpinLockIrq`, held here; its
            unsafe {
                let _ = core::sync::atomic::AtomicI32::from_ptr(&raw mut (*ptr).error)
                    .compare_exchange(0, errno, Ordering::Release, Ordering::Relaxed);
                core::ptr::write_volatile(&raw mut (*ptr).status, vm_status);
            }
        }
        drop(g);
    }

    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn push(&self, is_compute: bool) -> Result<(Fence, u64)> {
        let mut prep = self.prepare(is_compute)?;
        self.push_full(&mut prep, None, FwTimes::None)
    }

    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn push_compute(&self, owner: &Arc<ComputeOwner>) -> Result<(Fence, u64)> {
        let mut prep = self.prepare(true)?;
        prep.owner = Some(owner.clone());
        self.push_full(&mut prep, None, FwTimes::None)
    }

    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn prepare(&self, is_compute: bool) -> Result<StampPrep> {
        self.prepare_with_flags(is_compute, GFP_KERNEL)
    }

    pub(crate) fn prepare_with_flags(
        &self,
        is_compute: bool,
        flags: kernel::alloc::Flags,
    ) -> Result<StampPrep> {
        self.prepare_in(is_compute, StampMemory::new(flags)?)
    }

    /// Prepares a stamp in memory from `reserve`. Callers hold the queue mutex, so once the
    /// reserve is empty this allocates without reclaim and can fail.
    #[inline(never)]
    pub(crate) fn prepare_reserved(
        &self,
        is_compute: bool,
        reserve: &mut KVVec<StampMemory>,
    ) -> Result<StampPrep> {
        match reserve.pop() {
            Some(memory) => self.prepare_in(is_compute, memory),
            None => self.prepare_with_flags(is_compute, GFP_NOWAIT),
        }
    }

    fn prepare_in(&self, is_compute: bool, memory: StampMemory) -> Result<StampPrep> {
        Ok(StampPrep {
            fence: Some(PrepFence::New(memory)),
            is_compute,
            replays: 0,
            watch: None,
            barriers: 0,
            owner: None,
        })
    }

    pub(crate) fn prepare_replay(
        &self, fence: &Fence, is_compute: bool, replays: u8, watch: Option<WatchAccount>,
    ) -> StampPrep {
        StampPrep {
            fence: Some(PrepFence::Replay(fence.clone())),
            is_compute,
            replays,
            watch,
            barriers: 0,
            owner: None,
        }
    }

    pub(crate) fn push_full(
        &self, prep: &mut StampPrep, timestamps: Option<KBox<TsDropNode>>, fw_times: FwTimes,
    ) -> Result<(Fence, u64)> {
        let (fence, stamp, _) = self.push_full_with_depth(prep, timestamps, fw_times)?;
        Ok((fence, stamp))
    }

    /// Pushes a stamp and returns `(fence, stamp, prev_in_flight)` under one `SpinLockIrq`
    /// acquisition so callers do not need a separate `in_flight()` lock beforehand.
    pub(crate) fn push_full_with_depth(
        &self, prep: &mut StampPrep, timestamps: Option<KBox<TsDropNode>>, fw_times: FwTimes,
    ) -> Result<(Fence, u64, usize)> {
        let is_compute = prep.is_compute;
        let mut g = self.inner.lock();
        let prev_in_flight = g.head.wrapping_sub(g.tail);
        if prev_in_flight >= STAMP_RING_SIZE {
            return Err(ENOSPC);
        }
        let prep_fence = prep.fence.take().ok_or(EINVAL)?;
        let (fence, new_ops) = match prep_fence {
            PrepFence::New(memory) => {
                let fobj =
                    self.fence_ctx.new_fence_in(0, AuroraFenceData::new(is_compute), memory)?;
                // SAFETY: `fobj` is a live, initialized fence.
                let ops = unsafe { (*fobj.raw()).ops };
                (Fence::from_fence(&fobj), Some(ops))
            }
            PrepFence::Replay(f) => (f, None),
        };
        g.next_stamp = g.next_stamp.wrapping_add(1);
        let stamp = g.next_stamp;
        if timestamps.is_some() {
            g.host_ts_through = stamp;
        }
        if prev_in_flight == 0 {
            self.progress_ns.store(now_ns(), Ordering::Relaxed);
        }
        let idx = g.head & STAMP_RING_MASK;
        let mut old = core::mem::replace(
            &mut g.ring[idx],
            StampEntry {
                stamp_value: stamp,
                fence: Some(fence.clone()),
                owner: prep.owner.take(),
                failed: None,
                pending_err: None,
                timestamps,
                is_compute,
                fw_times,
                engine_kick: EngineKick::NONE,
                kick: 0,
                published: PUBLICATIONS.fetch_add(1, Ordering::Relaxed) + 1,
                published_ns: now_ns(),
                unstarted_at_restart: false,
                recovery_cancelled: false,
                restart_suspect: false,
                qos: [QosOwner::NONE; 2],
                qos_owners: 0,
                released: false,
                replays: prep.replays,
                ticks: core::ptr::null(),
                watch: prep.watch,
                watch_carried: prep.watch.is_some(),
                firmware_consumer: false,
                producers: [None, None],
                classic_pins: [None, None],
                initbm: false,
                long: false,
                traversal: false,
            },
        );
        g.head = g.head.wrapping_add(1);
        if let Some(ts) = old.timestamps.take() {
            g.retired_ts.push(ts);
        }
        drop(g);
        if let Some(ops) = new_ops {
            AURORA_FENCE_OPS.store(ops.cast_mut(), Ordering::Relaxed);
        }
        shim::trace_publish(u8::from(is_compute), self.qid, stamp, &fence, prep.barriers);
        Ok((fence, stamp, prev_in_flight))
    }

    pub(crate) fn rollback(&self, stamp: u64, err: Error) -> bool {
        let (fence, replayed, pins) = {
            let mut g = self.inner.lock();
            if g.head == g.tail || g.next_stamp != stamp {
                return false;
            }
            let idx = g.head.wrapping_sub(1) & STAMP_RING_MASK;
            if g.ring[idx].stamp_value != stamp {
                return false;
            }
            let fence = g.ring[idx].fence.take();
            let pins = [
                g.ring[idx].classic_pins[0].take(),
                g.ring[idx].classic_pins[1].take(),
            ];
            if let Some(ts) = g.ring[idx].timestamps.take() {
                g.retired_ts.push(ts);
            }
            g.leaves(idx);
            let replayed = g.ring[idx].replays != 0;
            g.head = g.head.wrapping_sub(1);
            g.next_stamp = g.next_stamp.wrapping_sub(1);
            if g.head == g.tail {
                self.progress_ns.store(0, Ordering::Relaxed);
            }
            (fence, replayed, pins)
        };
        drop(pins);
        if let Some(f) = fence.filter(|_| !replayed) {
            f.set_error(err);
            f.signal();
        }
        true
    }

    pub(crate) fn defer_timestamps(&self, ts: KBox<TsDropNode>) {
        self.inner.lock().retired_ts.push(ts);
    }

    pub(crate) fn drain_retired_timestamps(&self) {
        let drops = self.inner.lock().retired_ts.take_all();
        drop(drops);
    }

    /// Moves the retired timestamp mappings to `into` without freeing any, for memory reclaim.
    pub(crate) fn take_retired_timestamps(&self, into: &mut TsDropList) {
        let retired = self.inner.lock().retired_ts.take_all();
        into.append(retired);
    }

    pub(crate) fn drain_retired_timestamps_pending(&self) -> bool {
        let (drops, pending) = {
            let mut g = self.inner.lock();
            (g.retired_ts.take_all(), g.host_ts_through > g.retired_stamp)
        };
        drop(drops);
        pending
    }

    pub(crate) fn pending_fence(&self, stamp: u64) -> Option<Fence> {
        let g = self.inner.lock();
        let mut i = g.tail;
        while i != g.head {
            let e = &g.ring[i & STAMP_RING_MASK];
            if e.stamp_value == stamp {
                return e.fence.clone();
            }
            i = i.wrapping_add(1);
        }
        None
    }

    /// Finds the pending fence for `stamp` and marks it as having a firmware consumer in one
    /// `SpinLockIrq` acquisition.
    pub(crate) fn pending_fence_and_note_consumer(&self, stamp: u64) -> Option<Fence> {
        let mut g = self.inner.lock();
        let mut i = g.tail;
        while i != g.head {
            let e = &mut g.ring[i & STAMP_RING_MASK];
            if e.stamp_value == stamp {
                let f = e.fence.clone();
                if f.is_some() {
                    e.firmware_consumer = true;
                }
                return f;
            }
            i = i.wrapping_add(1);
        }
        None
    }

    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn set_kick(&self, stamp: u64, kick: u64) {
        let mut g = self.inner.lock();
        if g.head == g.tail {
            return;
        }
        let idx = g.head.wrapping_sub(1) & STAMP_RING_MASK;
        if g.ring[idx].stamp_value == stamp {
            g.ring[idx].kick = kick;
        }
    }

    pub(crate) fn set_ray(&self, stamp: u64, long: bool, traversal: bool) {
        let mut g = self.inner.lock();
        if g.head == g.tail {
            return;
        }
        let idx = g.head.wrapping_sub(1) & STAMP_RING_MASK;
        if g.ring[idx].stamp_value == stamp {
            g.ring[idx].long = long;
            g.ring[idx].traversal = traversal;
        }
    }

    /// Sets submission metadata (firmware identity, flags, optional ticks and optional
    /// host `timestamps`) on the newest stamp entry in one `SpinLockIrq` acquisition. Returns
    /// `timestamps` untouched if `stamp` is no longer at the ring head.
    #[allow(clippy::too_many_arguments)]
    pub(crate) fn set_submit_meta(
        &self,
        stamp: u64,
        engine_kick: Option<EngineKick>,
        kick: u64,
        long: bool,
        traversal: bool,
        ticks: *const u64,
        timestamps: Option<KBox<TsDropNode>>,
    ) -> Option<KBox<TsDropNode>> {
        let mut g = self.inner.lock();
        if g.head == g.tail {
            return timestamps;
        }
        let idx = g.head.wrapping_sub(1) & STAMP_RING_MASK;
        if g.ring[idx].stamp_value != stamp {
            return timestamps;
        }
        g.ring[idx].engine_kick = EngineKick::from_option(engine_kick);
        g.ring[idx].kick = kick;
        g.ring[idx].long = long;
        g.ring[idx].traversal = traversal;
        if !ticks.is_null() {
            g.ring[idx].ticks = ticks;
        }
        if let Some(ts) = timestamps {
            g.ring[idx].timestamps = Some(ts);
            g.host_ts_through = stamp;
        }
        None
    }

    pub(crate) fn head_long(&self) -> bool {
        let g = self.inner.lock();
        g.head != g.tail && g.ring[g.tail & STAMP_RING_MASK].long
    }

    /// The deadline of the queue whose command is at the front, which is the one running.
    pub(crate) fn head_timeout_ms(&self) -> Option<u32> {
        let g = self.inner.lock();
        if g.head == g.tail {
            return None;
        }
        let owner = g.ring[g.tail & STAMP_RING_MASK].owner.as_ref();
        owner.map(|o| o.timeout_ms)
    }

    pub(crate) fn traversal_running(&self) -> bool {
        let g = self.inner.lock();
        if g.held_traversal != 0 {
            return true;
        }
        let mut i = g.tail;
        while i != g.head {
            let e = &g.ring[i & STAMP_RING_MASK];
            if e.traversal && e.failed.is_none() {
                return true;
            }
            i = i.wrapping_add(1);
        }
        false
    }

    pub(crate) fn set_qos(&self, stamp: u64, qos: &Arc<SksmQos>, owners: &[QosOwner]) -> bool {
        let mut g = self.inner.lock();
        if g.head == g.tail || owners.len() > 2 {
            return false;
        }
        let idx = g.head.wrapping_sub(1) & STAMP_RING_MASK;
        if g.ring[idx].stamp_value != stamp {
            return false;
        }
        if g.qos.is_none() {
            g.qos = Some(qos.clone());
        }
        g.ring[idx].qos[..owners.len()].copy_from_slice(owners);
        g.ring[idx].qos_owners = owners.len() as u8;
        true
    }

    pub(crate) fn surviving_kick(&self) -> Option<u64> {
        let g = self.inner.lock();
        let mut i = g.head;
        while i != g.tail {
            i = i.wrapping_sub(1);
            let e = &g.ring[i & STAMP_RING_MASK];
            if e.failed.is_none() && e.unstarted_at_restart && !e.recovery_cancelled && e.kick != 0 {
                return Some(e.kick);
            }
        }
        None
    }

    pub(crate) fn set_replay_worker(&self, worker: *mut core::ffi::c_void) {
        self.inner.lock().worker = worker;
    }

    pub(crate) fn kick_worker(&self) {
        let g = self.inner.lock();
        if !g.worker.is_null() {
            // SAFETY: a set `worker` is its queue's live backlog, cleared under this lock before
            unsafe { shim::backlog_kick_raw(g.worker) };
        }
    }

    pub(crate) fn watch_restart(&self, on: bool) {
        self.inner.lock().watch = on;
    }

    pub(crate) fn note_initbm(&self, stamp: u64, live: &Arc<AtomicU32>) {
        let mut g = self.inner.lock();
        if g.head == g.tail {
            return;
        }
        let idx = g.head.wrapping_sub(1) & STAMP_RING_MASK;
        if g.ring[idx].stamp_value != stamp || g.ring[idx].initbm {
            return;
        }
        if g.initbm_live.is_none() {
            g.initbm_live = Some(live.clone());
        }
        g.ring[idx].initbm = true;
        live.fetch_add(1, Ordering::AcqRel);
    }

    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn set_ticks(&self, stamp: u64, ticks: *const u64) {
        let mut g = self.inner.lock();
        if g.head == g.tail {
            return;
        }
        let idx = g.head.wrapping_sub(1) & STAMP_RING_MASK;
        if g.ring[idx].stamp_value == stamp {
            g.ring[idx].ticks = ticks;
        }
    }

    pub(crate) fn attach_timestamps(
        &self,
        stamp: u64,
        timestamps: Option<KBox<TsDropNode>>,
    ) -> Option<KBox<TsDropNode>> {
        let timestamps = timestamps?;
        let mut g = self.inner.lock();
        let idx = g.head.wrapping_sub(1) & STAMP_RING_MASK;
        if g.head == g.tail || g.ring[idx].stamp_value != stamp {
            return Some(timestamps);
        }
        g.ring[idx].timestamps = Some(timestamps);
        g.host_ts_through = stamp;
        None
    }

    pub(crate) fn kept_since(&self) -> Option<u64> {
        let g = self.inner.lock();
        let mut i = g.tail;
        while i != g.head {
            let e = &g.ring[i & STAMP_RING_MASK];
            if e.unstarted_at_restart && !e.released && e.failed.is_none() {
                return Some(g.kept_at);
            }
            i = i.wrapping_add(1);
        }
        None
    }

    pub(crate) fn restart_set(&self, out: &mut KVec<SetMember>, ring_drained: bool) {
        let g = self.inner.lock();
        let mut i = g.tail;
        while i != g.head {
            let e = &g.ring[i & STAMP_RING_MASK];
            i = i.wrapping_add(1);
            let covered =
                e.stamp_value <= g.retired_stamp || (e.recovery_cancelled && ring_drained);
            let record = match e.fw_times {
                FwTimes::G17pRender(p) => RestartRecord::Render(g17p_pass(p)),
                FwTimes::G17pCompute(_) if !e.ticks.is_null() => {
                    RestartRecord::Compute(g17p_ticks(e.ticks))
                }
                _ => RestartRecord::None,
            };
            let kept = e.unstarted_at_restart && !e.released;
            let waiting_ring_drain = e.recovery_cancelled
                && e.stamp_value > g.retired_stamp
                && !ring_drained
                && kept
                && e.failed.is_none();
            let live_uncovered =
                !e.recovery_cancelled && e.stamp_value > g.retired_stamp && e.failed.is_none();
            let words = match record {
                RestartRecord::Compute(w) => Some(w),
                _ => None,
            };
            let member = SetMember {
                published: e.published,
                stamp: e.stamp_value,
                words,
                group: consumed(
                    recovery_cancelled_group(
                        restart_group(record, covered, kept, e.failed.is_some(), e.replays),
                        e.recovery_cancelled,
                    ),
                    e.firmware_consumer,
                ),
                kept_compute: kept
                    && !covered
                    && e.failed.is_none()
                    && matches!(e.fw_times, FwTimes::G17pCompute(_)),
                waiting_ring_drain,
                live_uncovered,
                released: e.released,
            };
            if out.push_within_capacity(member).is_err() {
                break;
            }
        }
    }

    pub(crate) fn release_kept(&self, through: u64, ring_drained: bool) {
        {
            let mut g = self.inner.lock();
            let mut i = g.tail;
            while i != g.head {
                let e = &mut g.ring[i & STAMP_RING_MASK];
                i = i.wrapping_add(1);
                if e.unstarted_at_restart && e.published <= through {
                    e.released = true;
                }
            }
        }
        self.retire_to(None, shim::timer_counter(), ring_drained, &mut |_, _, _| {});
    }

    pub(crate) fn take_set(&self, out: &mut KVec<Parked>) {
        let mut g = self.inner.lock();
        let mut cleared_cancelled = false;
        while g.tail != g.head {
            let idx = g.tail & STAMP_RING_MASK;
            let Some(fence) = g.ring[idx].fence.take() else {
                cleared_cancelled |= g.ring[idx].recovery_cancelled;
                g.ring[idx].recovery_cancelled = false;
                g.leaves(idx);
                g.tail = g.tail.wrapping_add(1);
                continue;
            };
            let e = &mut g.ring[idx];
            let parked = Parked {
                stamp: e.stamp_value,
                fence,
                timestamps: e.timestamps.take(),
                replays: e.replays,
                watch: e.watch,
            };
            e.unstarted_at_restart = false;
            cleared_cancelled |= e.recovery_cancelled;
            e.recovery_cancelled = false;
            e.released = false;
            g.leaves(idx);
            self.settled_unfinished.fetch_max(parked.stamp, Ordering::AcqRel);
            if let Err(back) = out.push_within_capacity(parked) {
                let back = back.0;
                let e = &mut g.ring[idx];
                e.fence = Some(back.fence);
                e.timestamps = back.timestamps;
                e.failed = Some(ENODATA);
                break;
            }
            g.tail = g.tail.wrapping_add(1);
        }
        if cleared_cancelled {
            self.has_recovery_cancelled
                .store(g.any_recovery_cancelled(), Ordering::Release);
        }
        g.kept_at = 0;
        if g.tail == g.head {
            self.progress_ns.store(0, Ordering::Relaxed);
        }
    }

    pub(crate) fn note_compute_record(&self, kick: u64, start: u64, end: u64) {
        if start == 0 || end < start {
            return;
        }
        let mut g = self.inner.lock();
        let mut i = g.tail;
        while i != g.head {
            let e = &mut g.ring[i & STAMP_RING_MASK];
            if e.kick != 0 && e.kick & KICK_MASK == kick {
                match e.fw_times {
                    FwTimes::M5Compute([old_s, old_e]) => {
                        e.fw_times = FwTimes::M5Compute([
                            merge_earliest_start(old_s, start),
                            old_e.max(end),
                        ]);
                    }
                    FwTimes::G17pCompute([old_s, old_e]) => {
                        e.fw_times = FwTimes::G17pCompute([
                            merge_earliest_start(old_s, start),
                            old_e.max(end),
                        ]);
                    }
                    _ => {}
                }
                return;
            }
            i = i.wrapping_add(1);
        }
        let inner = &mut *g;
        if end == start {
            return;
        }
        if let Some(late) = inner
            .late_kicks
            .iter_mut()
            .find(|k| k.kick != 0 && k.kick & KICK_MASK == kick)
        {
            let entry = *late;
            *late = LateKick::NONE;
            let eff_start = if entry.g17p {
                clamp_g17p_start(
                    FwTimes::G17pCompute([start, end]),
                    start,
                    end,
                    entry.dep_end,
                    inner.covered[ENGINE_COMPUTE],
                )
            } else {
                start
            };
            if entry.g17p {
                advance_covered(&mut inner.covered, ENGINE_COMPUTE, eff_start, end);
            }
            if let Some(usage) = inner.usage.as_ref() {
                usage.charge(true, entry.src.into_option(), entry.kick, &[eff_start, end, 0, 0]);
            }
        }
    }

    pub(crate) fn awaits_compute_record(&self, hw_stamp: u64) -> bool {
        let g = self.inner.lock();
        let delta = (hw_stamp as u32).wrapping_sub(g.retired_stamp as u32) & 0x00ff_ffff;
        if delta == 0 || delta >= 0x0080_0000 {
            return false;
        }
        let target = g.retired_stamp.wrapping_add(u64::from(delta));
        let mut i = g.tail;
        while i != g.head {
            let e = &g.ring[i & STAMP_RING_MASK];
            if e.stamp_value > target {
                break;
            }
            if e.failed.is_none()
                && matches!(e.fw_times, FwTimes::M5Compute([0, _]) | FwTimes::G17pCompute([0, _]))
            {
                return true;
            }
            i = i.wrapping_add(1);
        }
        false
    }

    pub(crate) fn host_timestamps_pending(&self) -> bool {
        let g = self.inner.lock();
        g.host_ts_through > g.retired_stamp
    }

    pub(crate) fn host_timestamps_writer(&self) -> Option<Fence> {
        let g = self.inner.lock();
        if g.host_ts_through <= g.retired_stamp || g.head == g.tail {
            return None;
        }
        let mut i = g.tail;
        while i != g.head {
            let e = &g.ring[i & STAMP_RING_MASK];
            if e.stamp_value == g.host_ts_through {
                if let Some(f) = e.fence.as_ref() {
                    return Some(f.clone());
                }
                break;
            }
            i = i.wrapping_add(1);
        }
        g.ring[g.head.wrapping_sub(1) & STAMP_RING_MASK]
            .fence
            .clone()
    }

    pub(crate) fn in_flight(&self) -> usize {
        let g = self.inner.lock();
        g.head.wrapping_sub(g.tail)
    }

    /// Pending count and last issued and retired stamps at the same instant.
    pub(crate) fn flight_snapshot(&self) -> (usize, u64, u64) {
        let g = self.inner.lock();
        (g.head.wrapping_sub(g.tail), g.next_stamp, g.retired_stamp)
    }

    pub(crate) fn progress_since(&self) -> Option<u64> {
        let g = self.inner.lock();
        let since = self.progress_ns.load(Ordering::Relaxed);
        (g.head != g.tail && since != 0).then_some(since)
    }

    pub(crate) fn head_published(&self) -> Option<u64> {
        let g = self.inner.lock();
        (g.head != g.tail).then(|| g.ring[g.tail & STAMP_RING_MASK].published)
    }

    pub(crate) fn set_head_watch(&self, account: WatchAccount) {
        let mut g = self.inner.lock();
        if g.head != g.tail {
            let idx = g.tail & STAMP_RING_MASK;
            g.ring[idx].watch = Some(account);
        }
    }

    pub(crate) fn take_head_carry(&self) -> Option<WatchAccount> {
        let mut g = self.inner.lock();
        if g.head == g.tail {
            return None;
        }
        let idx = g.tail & STAMP_RING_MASK;
        let e = &mut g.ring[idx];
        if !core::mem::take(&mut e.watch_carried) {
            return None;
        }
        e.watch
    }

    pub(crate) fn newest_retired(&self) -> (u64, u64) {
        (self.newest_retired.load(Ordering::Relaxed), self.retired_at_ns.load(Ordering::Relaxed))
    }

    pub(crate) fn running_start(&self) -> Option<u64> {
        let g = self.inner.lock();
        let mut i = g.tail;
        while i != g.head {
            let e = &g.ring[i & STAMP_RING_MASK];
            let [start, end] = match e.fw_times {
                FwTimes::G17pRender(p) => g17p_pass(p),
                FwTimes::M5Render(_) => match e.fw_times.words() {
                    Some([start, _, _, end]) => [start, end],
                    None => [0, 0],
                },
                _ => return None,
            };
            if e.failed.is_none() && !e.recovery_cancelled && start != 0 && end == 0 {
                return Some(start);
            }
            i = i.wrapping_add(1);
        }
        None
    }

    pub(crate) fn g17p_front(&self) -> Option<G17pFront> {
        let g = self.inner.lock();
        let mut fresh = false;
        let mut i = g.tail;
        while i != g.head {
            let e = &g.ring[i & STAMP_RING_MASK];
            let FwTimes::G17pRender(p) = e.fw_times else {
                return None;
            };
            i = i.wrapping_add(1);
            if e.failed.is_some() || e.recovery_cancelled {
                continue;
            }
            fresh = true;
            match g17p_pass(p) {
                [0, 0] => return Some(G17pFront::Unstarted),
                [s, e] if s != 0 && e != 0 => {}
                _ => return Some(G17pFront::Started),
            }
        }
        fresh.then_some(G17pFront::Finished)
    }

    pub(crate) fn mark_g17p_restart(&self, guilty: bool) -> (usize, usize) {
        let mut g = self.inner.lock();
        let (mut failed, mut kept) = (0, 0);
        let mut i = g.tail;
        while i != g.head {
            let e = &mut g.ring[i & STAMP_RING_MASK];
            i = i.wrapping_add(1);
            if e.failed.is_some() {
                continue;
            }
            let keep = match (guilty, e.fw_times) {
                (true, _) => Err(EIO),
                (false, FwTimes::G17pRender(p)) => match g17p_pass(p) {
                    [0, 0] => Ok(true),
                    [s, end] if s != 0 && end != 0 => {
                        if e.recovery_cancelled {
                            Err(ECANCELED)
                        } else {
                            Ok(false)
                        }
                    }
                    _ => Err(ECANCELED),
                },
                (false, FwTimes::G17pCompute(_)) if !e.ticks.is_null() => {
                    match restart_group(
                        RestartRecord::Compute(g17p_ticks(e.ticks)),
                        true,
                        true,
                        false,
                        0,
                    ) {
                        ReplayGroup {
                            abandoned: true, ..
                        } => Ok(true),
                        _ => Err(ECANCELED),
                    }
                }
                (false, _) => Err(ECANCELED),
            };
            match keep {
                Ok(true) => {
                    e.unstarted_at_restart = true;
                    e.released = false;
                    kept += 1;
                }
                Ok(false) => {}
                Err(err) => {
                    e.failed = Some(err);
                    failed += 1;
                }
            }
        }
        if kept != 0 {
            g.kept_at = now_ns();
            if !g.worker.is_null() {
                // SAFETY: a set `worker` is its queue's live backlog, cleared under this lock
                unsafe { shim::backlog_kick_raw(g.worker) };
            }
        }
        (failed, kept)
    }

    /// Marks an in-flight command listed as `VALID | CANCELLED` in the G17P recovery table.
    /// Firmware may drain the item ring for these commands without advancing `user_stamp`;
    /// `restart_set` treats them as covered so `settle_engine` settles them after the
    /// abandon grace window instead of waiting forever until the watchdog times out.
    pub(crate) fn note_recovery_cancelled(&self, stamp_seq: u32) -> bool {
        let seq = stamp_seq & 0x00ff_ffff;
        let mut g = self.inner.lock();
        let mut i = g.tail;
        while i != g.head {
            let e = &mut g.ring[i & STAMP_RING_MASK];
            i = i.wrapping_add(1);
            if ((e.stamp_value as u32) & 0x00ff_ffff) == seq {
                let fresh = !e.recovery_cancelled;
                e.recovery_cancelled = true;
                if fresh {
                    self.has_recovery_cancelled.store(true, Ordering::Release);
                }
                if fresh && e.unstarted_at_restart && !e.released && e.failed.is_none() {
                    g.kept_at = now_ns();
                    if !g.worker.is_null() {
                        // SAFETY: a set `worker` is its queue's live backlog, cleared under this
                        // lock before `close_backlog` joins it.
                        unsafe { shim::backlog_kick_raw(g.worker) };
                    }
                }
                return fresh;
            }
        }
        false
    }

    /// Marks the Classic compute commands still pending when a recovery starts. While it
    /// restarts, the firmware can move the stamps of compute commands it cancelled to their
    /// targets without running them, so for these a reached stamp does not prove the command
    /// ran: only its ticks do. One that retires without valid ticks fails with `ECANCELED`,
    /// as does one with no ticks to read (a sampler heap shares their words, `FwTimes::None`).
    /// Called before the firmware restarts, after the commands it already completed retired.
    pub(crate) fn mark_classic_restart(&self) -> usize {
        let mut g = self.inner.lock();
        let mut marked = 0;
        let mut i = g.tail;
        while i != g.head {
            let e = &mut g.ring[i & STAMP_RING_MASK];
            i = i.wrapping_add(1);
            if e.is_compute && e.failed.is_none() {
                e.restart_suspect = true;
                marked += 1;
            }
        }
        marked
    }

    pub(crate) fn fail_kept_compute(&self, err: Error) {
        {
            let mut g = self.inner.lock();
            let retired = g.retired_stamp;
            let mut i = g.tail;
            while i != g.head {
                let e = &mut g.ring[i & STAMP_RING_MASK];
                i = i.wrapping_add(1);
                if e.unstarted_at_restart
                    && !e.released
                    && e.failed.is_none()
                    && e.stamp_value > retired
                    && matches!(e.fw_times, FwTimes::G17pCompute(_))
                {
                    e.failed = Some(err);
                }
            }
        }
        self.retire_to(None, shim::timer_counter(), false, &mut |_, _, _| {});
    }

    /// Fails kept recovery-cancelled entries whose item ring did not finish draining within the
    /// settle deadline, without advancing `settled_unfinished` or replaying them.
    pub(crate) fn fail_kept_recovery_cancelled(&self, err: Error) {
        {
            let mut g = self.inner.lock();
            let retired = g.retired_stamp;
            let mut i = g.tail;
            while i != g.head {
                let e = &mut g.ring[i & STAMP_RING_MASK];
                i = i.wrapping_add(1);
                if e.unstarted_at_restart
                    && !e.released
                    && e.failed.is_none()
                    && e.recovery_cancelled
                    && e.stamp_value > retired
                {
                    e.failed = Some(err);
                }
            }
        }
        self.retire_to(None, shim::timer_counter(), false, &mut |_, _, _| {});
    }

    pub(crate) fn note_collateral(&self) {
        let newest = self.newest_executed.load(Ordering::Acquire);
        self.collateral.store(newest + 1, Ordering::Release);
    }

    pub(crate) fn collateral_before(&self) -> bool {
        let mark = self.collateral.load(Ordering::Acquire);
        mark != 0 && self.newest_executed.load(Ordering::Acquire) + 1 == mark
    }

    pub(crate) fn note_running(&self, restart: u64) {
        let newest = self.newest_executed.load(Ordering::Acquire);
        self.running_restart.store(restart, Ordering::Relaxed);
        self.running_mark.store(newest + 1, Ordering::Release);
    }

    pub(crate) fn running_before(&self, restart: u64) -> bool {
        let mark = self.running_mark.load(Ordering::Acquire);
        mark != 0
            && self.running_restart.load(Ordering::Relaxed).wrapping_add(1) == restart
            && self.newest_executed.load(Ordering::Acquire) + 1 == mark
    }

    pub(crate) fn vm_failed(&self) -> bool {
        let g = self.inner.lock();
        let ptr = g.vm_status_ptr;
        // SAFETY: `vm_status_ptr` is valid while attached under `SpinLockIrq`, held here.
        !ptr.is_null()
            && unsafe { core::ptr::read_volatile(&raw const (*ptr).status) }
                != uapi::drm_aurora_vm_status_code_DRM_AURORA_VM_STATUS_OK
    }

    pub(crate) fn set_allowance(&self, ms: u32) {
        self.allowance_ms.store(ms, Ordering::Relaxed);
    }

    pub(crate) fn allowance_ms(&self) -> u32 {
        self.allowance_ms.load(Ordering::Relaxed)
    }

    pub(crate) fn note_compute_fault(&self, stamp: u32) {
        let new = (1u64 << 32) | u64::from(stamp);
        let mut old = self.compute_fault.load(Ordering::Acquire);
        while old == 0 || stamp_newer(stamp, old as u32) {
            match self.compute_fault.compare_exchange_weak(
                old,
                new,
                Ordering::AcqRel,
                Ordering::Acquire,
            ) {
                Ok(_) => return,
                Err(seen) => old = seen,
            }
        }
    }

    pub(crate) fn compute_fault(&self) -> Option<u32> {
        let v = self.compute_fault.load(Ordering::Acquire);
        (v != 0).then_some(v as u32)
    }

    pub(crate) fn timed_out(&self) -> bool {
        self.timed_out.load(Ordering::Acquire)
    }

    pub(crate) fn note_progress(&self, now: u64) {
        let g = self.inner.lock();
        if g.head != g.tail {
            self.progress_ns.store(now, Ordering::Relaxed);
        }
    }

    pub(crate) fn sustained(&self) -> bool {
        self.heavy_run.load(Ordering::Relaxed) >= SIBLING_SUSTAINED_KICKS
    }

    pub(crate) fn oldest_pending(&self) -> Option<Fence> {
        let g = self.inner.lock();
        if g.head == g.tail {
            return None;
        }
        g.ring[g.tail & STAMP_RING_MASK].fence.clone()
    }

    pub(crate) fn latest_pending(&self) -> Option<Fence> {
        let g = self.inner.lock();
        if g.head == g.tail {
            return None;
        }
        g.ring[g.head.wrapping_sub(1) & STAMP_RING_MASK]
            .fence
            .clone()
    }

    pub(crate) fn note_firmware_consumer(&self, producer: &Fence) {
        let mut g = self.inner.lock();
        let mut i = g.tail;
        while i != g.head {
            let idx = i & STAMP_RING_MASK;
            if g.ring[idx]
                .fence
                .as_ref()
                .is_some_and(|f| f.raw() == producer.raw())
            {
                g.ring[idx].firmware_consumer = true;
                return;
            }
            i = i.wrapping_add(1);
        }
    }

    pub(crate) fn set_classic_pin(&self, stamp: u64, pin: crate::fw::ClassicPipePinGuard) {
        let mut g = self.inner.lock();
        let mut i = g.tail;
        while i != g.head {
            let idx = i & STAMP_RING_MASK;
            if g.ring[idx].stamp_value == stamp {
                for dst in g.ring[idx].classic_pins.iter_mut() {
                    if dst.is_none() {
                        *dst = Some(pin);
                        return;
                    }
                }
                return;
            }
            i = i.wrapping_add(1);
        }
        drop(g);
        drop(pin);
    }

    pub(crate) fn has_initbm_pending(&self) -> bool {
        let g = self.inner.lock();
        let mut i = g.tail;
        while i != g.head {
            if g.ring[i & STAMP_RING_MASK].initbm {
                return true;
            }
            i = i.wrapping_add(1);
        }
        false
    }

    /// True while the oldest pending command waits in firmware on an unsignaled producer fence.
    pub(crate) fn head_waiting_on_producer(&self) -> bool {
        let g = self.inner.lock();
        if g.head == g.tail {
            return false;
        }
        g.ring[g.tail & STAMP_RING_MASK]
            .producers
            .iter()
            .flatten()
            .any(|p| !shim::fence_is_signaled(p.raw()))
    }

    pub(crate) fn set_producer(&self, stamp: u64, producer: &Fence) {
        let mut g = self.inner.lock();
        let mut i = g.tail;
        while i != g.head {
            let idx = i & STAMP_RING_MASK;
            if g.ring[idx].stamp_value == stamp {
                let slot = &mut g.ring[idx].producers;
                if slot.iter().flatten().any(|p| p.raw() == producer.raw()) {
                    return;
                }
                for dst in slot.iter_mut() {
                    if dst.is_none() {
                        *dst = Some(producer.clone());
                        return;
                    }
                }
                return;
            }
            i = i.wrapping_add(1);
        }
    }

    /// Attaches up to two distinct `producers` to `stamp`, optionally marks an own-slot firmware
    /// consumer fence, and reports whether host timestamps remain pending on this slot — all
    /// under one `SpinLockIrq` acquisition.
    pub(crate) fn finish_producers_and_ts_pending(
        &self,
        stamp: u64,
        producers: &[Option<&Fence>],
        own_consumer: Option<&Fence>,
    ) -> bool {
        let mut g = self.inner.lock();
        if let Some(own) = own_consumer {
            let mut i = g.tail;
            while i != g.head {
                let idx = i & STAMP_RING_MASK;
                if g.ring[idx]
                    .fence
                    .as_ref()
                    .is_some_and(|f| f.raw() == own.raw())
                {
                    g.ring[idx].firmware_consumer = true;
                    break;
                }
                i = i.wrapping_add(1);
            }
        }
        if producers.iter().any(Option::is_some) {
            let mut i = g.tail;
            while i != g.head {
                let idx = i & STAMP_RING_MASK;
                if g.ring[idx].stamp_value == stamp {
                    let slot = &mut g.ring[idx].producers;
                    for producer in producers.iter().flatten() {
                        if slot.iter().flatten().any(|p| p.raw() == producer.raw()) {
                            continue;
                        }
                        if let Some(dst) = slot.iter_mut().find(|d| d.is_none()) {
                            *dst = Some((*producer).clone());
                        } else {
                            break;
                        }
                    }
                    break;
                }
                i = i.wrapping_add(1);
            }
        }
        g.host_ts_through > g.retired_stamp
    }

    pub(crate) fn retire_hardirq(&self, hw_stamp: u64, gpu_ts: u64) -> u32 {
        self.retire_to(Some(hw_stamp), gpu_ts, false, &mut |_, _, _| {})
    }

    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn retire_hardirq_with_feed(
        &self, hw_stamp: u64, gpu_ts: u64, mut on_pass: impl FnMut(u64, u64, bool),
    ) -> u32 {
        self.retire_to(Some(hw_stamp), gpu_ts, false, &mut on_pass)
    }

    pub(crate) fn retire_hardirq_into(
        &self,
        hw_stamp: u64,
        gpu_ts: u64,
        batch: &mut SignalBatch,
        mut on_pass: impl FnMut(u64, u64, bool),
    ) -> (u32, bool) {
        self.retire_to_batch(Some(hw_stamp), gpu_ts, false, batch, &mut on_pass)
    }

    /// Mark the matching in-flight stamp entry failed without retiring it early, so callers
    /// that wait for firmware queue retirement (`retired_cursor`) still deliver `err` on the
    /// fence once hardware retires the slot.
    pub(crate) fn mark_entry_failed(&self, hw_stamp: u64, err: Error) -> bool {
        let mut g = self.inner.lock();
        let delta = (hw_stamp as u32).wrapping_sub(g.retired_stamp as u32) & 0x00ff_ffff;
        if delta == 0 || delta >= 0x0080_0000 {
            return false;
        }
        let target = g.retired_stamp.wrapping_add(u64::from(delta));
        let mut i = g.tail;
        while i != g.head {
            let idx = i & STAMP_RING_MASK;
            if g.ring[idx].stamp_value == target {
                g.ring[idx].pending_err = Some(err);
                return true;
            }
            i = i.wrapping_add(1);
        }
        false
    }

    pub(crate) fn fail_entry(&self, hw_stamp: u64, err: Error) -> bool {
        {
            let mut g = self.inner.lock();
            let delta = (hw_stamp as u32).wrapping_sub(g.retired_stamp as u32) & 0x00ff_ffff;
            if delta == 0 || delta >= 0x0080_0000 {
                return false;
            }
            let target = g.retired_stamp.wrapping_add(u64::from(delta));
            let mut i = g.tail;
            loop {
                if i == g.head {
                    return false;
                }
                let idx = i & STAMP_RING_MASK;
                if g.ring[idx].stamp_value == target {
                    g.ring[idx].failed = Some(err);
                    break;
                }
                i = i.wrapping_add(1);
            }
        }
        self.retire_to(None, 0, false, &mut |_, _, _| {});
        true
    }

    fn retire_to(
        &self, hw_stamp: Option<u64>, gpu_ts: u64, ring_drained: bool,
        on_pass: &mut dyn FnMut(u64, u64, bool),
    ) -> u32 {
        let mut total = 0u32;
        let mut apply_hw = hw_stamp;
        let mut batch = SignalBatch::new();
        loop {
            let (retired, more) =
                self.retire_to_batch(apply_hw.take(), gpu_ts, ring_drained, &mut batch, on_pass);
            total = total.saturating_add(retired);
            batch.flush();
            if !more {
                break;
            }
        }
        total
    }

    fn retire_to_batch(
        &self, hw_stamp: Option<u64>, gpu_ts: u64, ring_drained: bool,
        batch: &mut SignalBatch, on_pass: &mut dyn FnMut(u64, u64, bool),
    ) -> (u32, bool) {
        const RETIRE_BATCH: usize = 8;
        let trace_on = shim::trace_complete_enabled();
        let mut total_retired = 0u32;
        let mut apply_hw = hw_stamp;

        loop {
            let mut retired = 0u32;
            let mut newest = 0u64;
            let mut executed = 0u64;
            let retired_hw: u64;
            let mut more = false;
            let mut batch_full = false;
            let mut to_drop_pins: [Option<crate::fw::ClassicPipePinGuard>; RETIRE_BATCH * 2] =
                [const { None }; RETIRE_BATCH * 2];
            let mut to_trace: [(u64, u64, u64, Option<usize>); RETIRE_BATCH] =
                [(0, 0, 0, None); RETIRE_BATCH];

            {
                let mut g = self.inner.lock();
                let mut cleared_cancelled = false;
                let prev_retired_ns = self.retired_at_ns.load(Ordering::Relaxed);
                if let Some(hw) = apply_hw.take() {
                    let delta = (hw as u32).wrapping_sub(g.retired_stamp as u32) & 0x00ff_ffff;
                    if delta != 0 && delta < 0x0080_0000 {
                        g.retired_stamp = g.retired_stamp.wrapping_add(u64::from(delta));
                    }
                }

                while g.tail != g.head {
                    let idx = g.tail & STAMP_RING_MASK;
                    let stamp = g.ring[idx].stamp_value;
                    let e = &g.ring[idx];
                    if e.failed.is_none() && !e.recovery_cancelled && stamp > g.retired_stamp {
                        break;
                    }
                    if e.failed.is_none()
                        && e.unstarted_at_restart
                        && !e.released
                        && !g.worker.is_null()
                    {
                        // SAFETY: a set `worker` is its queue's live backlog, cleared under
                        // this lock.
                        unsafe { shim::backlog_kick_raw(g.worker) };
                        break;
                    }
                    if retired as usize == RETIRE_BATCH {
                        more = true;
                        break;
                    }
                    if !batch.can_push_entry(
                        e.fence.is_some(),
                        g.qos.as_ref(),
                        usize::from(e.qos_owners),
                    ) {
                        more = true;
                        batch_full = true;
                        break;
                    }
                    let pending_err = g.ring[idx].pending_err.take();
                    let mut failed = g.ring[idx].failed.take().or(pending_err);
                    let recovery_cancelled = g.ring[idx].recovery_cancelled;
                    let fw_times = g.ring[idx].fw_times;
                    let words = if failed.is_none() && !recovery_cancelled {
                        fw_times.words()
                    } else {
                        None
                    };
                    let mut ticks = words.filter(|t| fw_times.valid(t));
                    if recovery_cancelled && failed.is_none() {
                        failed = Some(ECANCELED);
                        ticks = None;
                    }
                    if fw_times.unexecuted(ticks.as_ref())
                        || (failed.is_none() && ticks.is_none() && g.ring[idx].unstarted_at_restart)
                    {
                        failed = Some(ENODATA);
                        ticks = None;
                    }
                    if failed.is_none() && ticks.is_none() && g.ring[idx].restart_suspect {
                        failed = Some(ECANCELED);
                    }
                    if failed.is_none()
                        && g.ring[idx]
                            .producers
                            .iter()
                            .flatten()
                            .any(|p| shim::fence_error(p.raw()) < 0)
                    {
                        failed = Some(ECANCELED);
                        ticks = None;
                    }
                    if stamp > g.retired_stamp {
                        g.retired_stamp = stamp;
                    }
                    if failed.is_some() {
                        if recovery_cancelled && ring_drained {
                            self.settled_unfinished.fetch_max(stamp, Ordering::AcqRel);
                            if g.failed_unsettled <= stamp {
                                g.failed_unsettled = 0;
                            }
                        } else {
                            g.failed_unsettled = stamp;
                        }
                    } else if g.failed_unsettled != 0 && stamp > g.failed_unsettled {
                        self.settled_unfinished.fetch_max(g.failed_unsettled, Ordering::AcqRel);
                        g.failed_unsettled = 0;
                    }
                    let is_compute = g.ring[idx].is_compute;
                    let dep_end = if failed.is_none() {
                        producer_end_ticks(&g.ring[idx].producers)
                    } else {
                        0
                    };
                    let engine = if is_compute { ENGINE_COMPUTE } else { ENGINE_RENDER };
                    let slot_covered = g.covered[engine];
                    let clamped_words = words.map(|mut t| {
                        match fw_times {
                            FwTimes::G17pCompute(_) => {
                                t[0] = clamp_g17p_start(
                                    fw_times, t[0], t[1], dep_end, slot_covered,
                                );
                            }
                            FwTimes::G17pRender(_) => {
                                let s = clamp_g17p_start(
                                    fw_times, t[0], t[3], dep_end, slot_covered,
                                );
                                t = [s, s, s, t[3]];
                            }
                            _ => {}
                        }
                        t
                    });
                    let clamped_ticks = clamped_words.filter(|t| fw_times.valid(t));
                    let run = self.heavy_run.load(Ordering::Relaxed);
                    // Skip shadowed passes whose clamped interval collapsed to zero so an
                    // overlapped pass does not reset sustained()/heavy_run on a busy GPU.
                    let run = match (is_compute, clamped_ticks.as_ref(), clamped_words.as_ref()) {
                        (true, Some(t), _) if t[1] > t[0] => Some(heavy_run(run, t[0], t[1])),
                        (false, _, Some(t)) if failed.is_none() && t[3] > t[0] => {
                            Some(render_heavy_run(run, t[0], t[3]))
                        }
                        _ => None,
                    };
                    if let Some(run) = run {
                        self.heavy_run.store(run, Ordering::Relaxed);
                    }
                    let inner = &mut *g;
                    if let Some(t) = clamped_words.as_ref() {
                        if failed.is_none() {
                            if let Some(usage) = inner.usage.as_ref() {
                                let entry = &inner.ring[idx];
                                usage.charge(
                                    is_compute,
                                    entry.engine_kick.into_option(),
                                    entry.kick,
                                    t,
                                );
                            }
                            if matches!(fw_times, FwTimes::G17pCompute(_) | FwTimes::G17pRender(_))
                            {
                                if is_compute {
                                    advance_covered(&mut inner.covered, ENGINE_COMPUTE, t[0], t[1]);
                                } else {
                                    advance_covered(&mut inner.covered, ENGINE_TILING, t[0], t[1]);
                                    advance_covered(&mut inner.covered, ENGINE_RENDER, t[2], t[3]);
                                }
                            }
                        }
                    }
                    if failed.is_none() {
                        let raw_pass = match (is_compute, ticks.as_ref(), words.as_ref()) {
                            (true, Some(t), _) if t[0] != 0 && t[1] > t[0] => Some((t[0], t[1])),
                            (false, _, Some(t)) if t[0] != 0 && t[3] > t[0] => Some((t[0], t[3])),
                            (false, _, Some(t)) if t[2] != 0 && t[3] > t[2] => Some((t[2], t[3])),
                            _ => None,
                        };
                        let pass = raw_pass.map(|(raw_s, raw_e)| {
                            (
                                clamp_g17p_start(fw_times, raw_s, raw_e, dep_end, slot_covered),
                                raw_e,
                            )
                        });
                        if let (Some((_, raw_e)), Some(f)) =
                            (raw_pass, inner.ring[idx].fence.as_ref())
                        {
                            record_fence_end_ticks(f, raw_e);
                        }
                        let cur_now_ns = if pass.is_none() && (gpu_ts != 0 || is_compute) {
                            now_ns()
                        } else {
                            0
                        };
                        if let Some((start, end)) = pass {
                            on_pass(start, end, true);
                        } else {
                            let mut synthetic = None;
                            if gpu_ts != 0 {
                                let started = inner.ring[idx].published_ns.max(prev_retired_ns);
                                if started != 0 {
                                    let dur_ns = cur_now_ns.saturating_sub(started).max(1);
                                    let delta_ticks =
                                        shim::ns_to_counter(dur_ns, COMMAND_TIMESTAMP_HZ).max(1);
                                    /*
                                     * `on_pass` takes firmware ticks; `gpu_ts` is the host
                                     * counter.
                                     */
                                    let end = crate::qos::firmware_time(gpu_ts, shim::timer_freq());
                                    let start = end.saturating_sub(delta_ticks);
                                    if start != 0 && end > start {
                                        synthetic = Some((start, end));
                                    }
                                }
                            }
                            if let Some((start, end)) = synthetic {
                                on_pass(start, end, false);
                            } else {
                                on_pass(0, 0, false);
                            }
                        }
                        let owner = inner.ring[idx].owner.as_ref().filter(|_| is_compute);
                        if let Some(owner) = owner {
                            let dur_us = match pass {
                                Some((start, end)) if end > start => {
                                    (shim::counter_to_ns(
                                        end - start,
                                        COMMAND_TIMESTAMP_HZ,
                                    ) / 1000)
                                        .max(1)
                                        .min(u64::from(u32::MAX)) as u32
                                }
                                Some(_) => 0,
                                None => {
                                    let started = inner.ring[idx]
                                        .published_ns
                                        .max(prev_retired_ns);
                                    if started != 0 {
                                        (cur_now_ns.saturating_sub(started) / 1000)
                                            .min(u64::from(u32::MAX)) as u32
                                    } else {
                                        0
                                    }
                                }
                            };
                            if dur_us != 0 {
                                owner.note_duration_us(dur_us);
                            }
                        }
                    } else {
                        on_pass(0, 0, false);
                    }
                    if failed.is_none()
                        && inner.ring[idx].kick != 0
                        && matches!(
                            inner.ring[idx].fw_times,
                            FwTimes::M5Compute([0, _]) | FwTimes::G17pCompute([0, _])
                        )
                    {
                        let at = inner.late_next % LATE_KICKS;
                        let entry = &inner.ring[idx];
                        let is_g17p = matches!(entry.fw_times, FwTimes::G17pCompute(_));
                        let entry_kick = entry.kick;
                        let entry_src = entry.engine_kick;
                        inner.late_kicks[at] = LateKick {
                            kick: entry_kick,
                            src: entry_src,
                            dep_end,
                            g17p: is_g17p,
                        };
                        inner.late_next = inner.late_next.wrapping_add(1);
                    }
                    if let Some(ts_node) = g.ring[idx].timestamps.take() {
                        if failed.is_none() {
                            let ts_val = shim::counter_to_ns(gpu_ts, shim::timer_freq());
                            let ns = fw_times.user_ns(words.as_ref(), ts_val);
                            for tw in ts_node.writes.iter() {
                                tw.write_hardirq(ns[tw.which]);
                            }
                        }
                        g.retired_ts.push(ts_node);
                    }
                    let fence = g.ring[idx].fence.take();
                    if let (Some(f), Some(err)) = (fence.as_ref(), failed) {
                        f.set_error(err);
                    }
                    let fence_idx = fence.map(|f| batch.push_fence(f));
                    if trace_on {
                        let (gs, ge) = match (is_compute, words.as_ref()) {
                            (true, Some(t)) => (t[0], t[1]),
                            (false, Some(t)) => (t[0], t[3]),
                            _ => (0, 0),
                        };
                        if let Some(slot) = to_trace.get_mut(retired as usize) {
                            *slot = (stamp, gs, ge, fence_idx);
                        }
                    }
                    let pb = (retired as usize) * 2;
                    to_drop_pins[pb] = g.ring[idx].classic_pins[0].take();
                    to_drop_pins[pb + 1] = g.ring[idx].classic_pins[1].take();
                    newest = newest.max(g.ring[idx].published);
                    if failed.is_none() {
                        executed = executed.max(g.ring[idx].published);
                    }
                    g.ring[idx].unstarted_at_restart = false;
                    cleared_cancelled |= recovery_cancelled;
                    g.ring[idx].recovery_cancelled = false;
                    g.leaves_into(idx, batch);
                    g.tail = g.tail.wrapping_add(1);
                    retired += 1;
                }
                if cleared_cancelled {
                    self.has_recovery_cancelled
                        .store(g.any_recovery_cancelled(), Ordering::Release);
                }
                if !more && g.held_qos_len != 0 {
                    let retired_s = g.retired_stamp;
                    if !g.drain_held_qos_into(Some(retired_s), batch) {
                        more = true;
                        batch_full = true;
                    }
                }
                retired_hw = g.retired_stamp;
                if !more && g.held_traversal != 0 && g.held_traversal <= g.retired_stamp {
                    g.held_traversal = 0;
                }
                self.retired_mirror.store(g.retired_stamp, Ordering::Release);
                if (total_retired + retired) != 0
                    && (!more || batch_full)
                    && g.watch
                    && !g.worker.is_null()
                {
                    // SAFETY: a set `worker` is its queue's live backlog, cleared under this lock
                    unsafe { shim::backlog_kick_raw(g.worker) };
                }
                if retired != 0 {
                    let now = now_ns();
                    let since = if g.head == g.tail { 0 } else { now };
                    self.progress_ns.store(since, Ordering::Relaxed);
                    self.newest_retired.fetch_max(newest, Ordering::Relaxed);
                    self.newest_executed.fetch_max(executed, Ordering::Release);
                    self.retired_at_ns.store(now, Ordering::Relaxed);
                }
            }
            drop(to_drop_pins);

            if trace_on && retired != 0 {
                for &(stamp, gs, ge, fi) in to_trace.iter().take(retired as usize) {
                    shim::trace_complete(
                        self.qid,
                        stamp,
                        retired_hw,
                        gs,
                        ge,
                        fi.and_then(|i| batch.fence_at(i)),
                    );
                }
            }

            total_retired += retired;
            if !more || batch_full {
                return (total_retired, more);
            }
        }
    }

    pub(crate) fn abort_all(&self, err: Error) {
        self.abort(err, false);
    }

    pub(crate) fn time_out_all(&self, err: Error) {
        self.abort(err, true);
    }

    pub(crate) fn end_held_traversal(&self) {
        self.inner.lock().held_traversal = 0;
    }

    fn abort(&self, err: Error, hold_qos: bool) {
        const ABORT_BATCH: usize = 8;
        loop {
            let mut count = 0usize;
            let mut to_signal: [Option<Fence>; ABORT_BATCH] = [const { None }; ABORT_BATCH];
            let mut to_drop_pins: [Option<crate::fw::ClassicPipePinGuard>; ABORT_BATCH * 2] =
                [const { None }; ABORT_BATCH * 2];
            let mut more = false;
            {
                let mut g = self.inner.lock();
                let mut cleared_cancelled = false;
                while g.tail != g.head {
                    if count == ABORT_BATCH {
                        more = true;
                        break;
                    }
                    let idx = g.tail & STAMP_RING_MASK;
                    if let Some(ts_node) = g.ring[idx].timestamps.take() {
                        g.retired_ts.push(ts_node);
                    }
                    if hold_qos {
                        self.timed_out.store(true, Ordering::Release);
                        if g.ring[idx].traversal && g.ring[idx].failed.is_none() {
                            g.held_traversal = g.held_traversal.max(g.ring[idx].stamp_value);
                        }
                    }
                    let pending_err = g.ring[idx].pending_err.take();
                    let e = g.ring[idx].failed.take().or(pending_err).unwrap_or(err);
                    self.settled_unfinished.fetch_max(g.ring[idx].stamp_value, Ordering::AcqRel);
                    if let Some(f) = g.ring[idx].fence.take() {
                        f.set_error(e);
                        to_signal[count] = Some(f);
                    }
                    let pb = count * 2;
                    to_drop_pins[pb] = g.ring[idx].classic_pins[0].take();
                    to_drop_pins[pb + 1] = g.ring[idx].classic_pins[1].take();
                    if hold_qos {
                        g.hold_qos(idx);
                    }
                    g.ring[idx].unstarted_at_restart = false;
                    cleared_cancelled |= g.ring[idx].recovery_cancelled;
                    g.ring[idx].recovery_cancelled = false;
                    g.leaves(idx);
                    g.tail = g.tail.wrapping_add(1);
                    count += 1;
                }
                if cleared_cancelled {
                    self.has_recovery_cancelled
                        .store(g.any_recovery_cancelled(), Ordering::Release);
                }
                if !more {
                    self.progress_ns.store(0, Ordering::Relaxed);
                }
            }
            drop(to_drop_pins);
            for f in to_signal[..count].iter_mut() {
                if let Some(fence) = f.take() {
                    fence.signal();
                }
            }
            if !more {
                break;
            }
        }
    }
}
