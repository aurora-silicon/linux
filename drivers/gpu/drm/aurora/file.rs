// SPDX-License-Identifier: GPL-2.0-only

//! Per-client DRM file state and all 12 pure v2.0 Aurora UAPI ioctl handlers.
//!
//! Locking contract:
//!   - `GET_INFO` and `GET_TIME`: 100% LOCKLESS.
//!   - `VM_BIND`: brief per-file lookup lock -> drop -> per-VM `Mutex`.
//!   - `KICK`: brief per-file lookup lock -> drop -> per-queue `Mutex`.
//!   - ZERO global device mutex on any ioctl hot path.

use core::sync::atomic::Ordering;
use kernel::bindings;
use kernel::drm;
use kernel::drm::gem::BaseObject;
use kernel::mm::Mm;
use kernel::prelude::*;
use kernel::sync::aref::ARef;
use kernel::sync::{new_mutex, Arc, Mutex};
use kernel::time::Delta;
use kernel::uaccess::UserSlice;
use kernel::uapi;

use crate::chip::{ChipSpec, PAGE_SIZE};
use crate::driver::{AuroraDrmDevice, AuroraDrmDriver, AuroraRegData};
use crate::fence::{
    EngineTime, TsDropList, TsReaper, ENGINE_COMPUTE, ENGINE_RENDER, ENGINE_TILING,
};
use crate::fw::Firmware;
use crate::gem::{self, AuroraBo};
use crate::queue::Queue;
use crate::vm::{OpenPairStep, Vm};

const MAX_VM_BIND_OPS: usize = 1024;
const MAX_KICK_SYNCS: usize = 4096;
/// Maximum live VMs a single DRM file descriptor may hold (`VM_CREATE`).
const MAX_VMS_PER_FILE: usize = 64;
/// Device-wide pool of live VM objects shared across processes (`QuotaKind::VmObject`).
const MAX_DEVICE_VMS: u32 = 512;

/// Return `DRM_AURORA_FEAT_ORDERED_PARTIAL_RENDERS` when `spec`'s submission tier keeps every
/// fragment pass (including tiler-heap OOM partial renders) ordered behind its fragment priors.
#[inline]
pub(crate) fn ordered_partial_renders_feat(spec: &ChipSpec) -> u64 {
    if spec.ordered_partial_renders() {
        u64::from(uapi::drm_aurora_feat_compat_flags_DRM_AURORA_FEAT_ORDERED_PARTIAL_RENDERS)
    } else {
        0
    }
}

/// Allocate a non-zero u32 ID from `counter`, skipping `0` on wrap-around.
#[inline]
pub(crate) fn alloc_nonzero_id(counter: &core::sync::atomic::AtomicU32) -> u32 {
    loop {
        let id = counter.fetch_add(1, Ordering::Relaxed);
        if id != 0 {
            return id;
        }
    }
}

/// Device-wide pools whose entries VMs and queues hold.
#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(crate) enum QuotaKind {
    /// A user ASID, held by a VM from its first queue to its last (`vm::AsidBinding`).
    Vm,
    /// A compute QID (a Classic compute pipe or an SKSM compute graph slot), held by a queue, or
    /// by the Classic pipe that a VM's queues share once the queue that opened it is gone.
    Queue,
    /// An SKSM render graph (one `(TA, FS)` QID pair), held by a queue.
    SksmRenderGraph,
    /// A Classic render `(TA, FS)` pipe pair, held by a VM.
    ClassicRenderPair,
    /// A live `Vm` object created via `VM_CREATE` (bounds unqueued VM allocations).
    VmObject,
    /// A queue's second SKSM render graph, only there for speed: it has to fit into the share
    /// beside the first ones, but never counts against one of them.
    SksmSecondGraph,
    /// An open SKSM queue (may stay open with `NO_QID` while idle QIDs are parked).
    SksmQueue,
}

impl QuotaKind {
    /// Held for as long as a VM has queues, not given back between jobs: an ASID, and a
    /// Classic render pair, which a VM keeps until its last queue detaches (stock
    /// `queue_share.rs` `may_take_held`, :56-61).
    pub(crate) const fn kept(self) -> bool {
        matches!(
            self,
            Self::Vm | Self::ClassicRenderPair | Self::VmObject | Self::SksmQueue
        )
    }
}

const QUOTA_KINDS: usize = 7;

/// Entries of the device's pools one process holds.
struct ProcessShare {
    /// The process's `mm_struct` address, 0 for a kernel thread.
    key: usize,
    /// Keeps the `mm_struct`, and with it `key`, from being reused while entries count.
    _mm: Option<ARef<Mm>>,
    held: [u32; QUOTA_KINDS],
}

impl ProcessShare {
    /// The entries that count when a process asks for one more of `kind`.
    fn counted(&self, kind: QuotaKind) -> u32 {
        let first = match kind {
            QuotaKind::SksmSecondGraph => self.held[QuotaKind::SksmRenderGraph as usize],
            _ => 0,
        };
        self.held[kind as usize] + first
    }
}

/// Entries kept free for the other processes once one process holds half of a `pool`.
#[inline]
pub(crate) const fn share_reserve(pool: u32) -> u32 {
    let r = pool / 8;
    if r == 0 {
        1
    } else {
        r
    }
}

/// Whether a process holding `held` of the `total` entries of a `pool` counted device-wide may
/// take another (stock `queue_share.rs` `may_take`). A process may always hold half of the
/// pool; beyond that it needs `share_reserve` left free for the others, unless no other process
/// holds any (`held == total`). Entries a process keeps for as long as it keeps a VM (`keep`,
/// stock `may_take_held`) always leave the reserve, so a client started before the compositor
/// cannot take every ASID.
#[inline]
pub(crate) const fn may_take(held: u32, total: u32, pool: u32, keep: bool) -> bool {
    held < pool / 2
        || (!keep && held == total)
        || pool.saturating_sub(total.saturating_add(1)) >= share_reserve(pool)
}

/// The device's pools shared between processes, as stock `queue_share.rs` shares queues.
///
/// Entries count, device-wide, against the process (its `mm`) that took them, for as long as
/// they are out of their pool: a pipe, pair or graph the driver had to quarantine keeps its
/// claim until it is reclaimed, and a VM's ASID claim stays while its ASID is bound, even after
/// `VM_DESTROY` while a queue still holds the VM. Opening the device again changes nothing.
#[pin_data]
pub(crate) struct FileQuota {
    pools: [u32; QUOTA_KINDS],
    #[pin]
    processes: Mutex<KVec<ProcessShare>>,
}

impl FileQuota {
    pub(crate) fn new(spec: &ChipSpec) -> Result<Arc<Self>> {
        Arc::pin_init(
            pin_init!(Self {
                pools: [
                    spec.user_asid_count() as u32,
                    spec.queue_pool(),
                    crate::fw::SKSM_RENDER_GRAPH_SLOTS as u32,
                    crate::fw::CLASSIC_RENDER_MAX_PAIRS as u32,
                    MAX_DEVICE_VMS,
                    crate::fw::SKSM_RENDER_GRAPH_SLOTS as u32,
                    crate::fw::SKSM_QUEUE_LIMIT as u32,
                ],
                processes <- new_mutex!(KVec::new()),
            }),
            GFP_KERNEL,
        )
    }

    /// Size of the device-wide pool of `kind`.
    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn pool(&self, kind: QuotaKind) -> u32 {
        self.pools[kind as usize]
    }

    /// Entries of `kind` the current process holds now.
    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn held(&self, kind: QuotaKind) -> u32 {
        let key = current_key().0;
        self.processes
            .lock()
            .iter()
            .find(|p| p.key == key)
            .map_or(0, |p| p.held[kind as usize])
    }

    /// Take one entry of `kind` for the current process, or fail with `ENOSPC` when `may_take`
    /// refuses it. The entry is given back when the returned claim is dropped.
    pub(crate) fn claim(self: &Arc<Self>, kind: QuotaKind) -> Result<QuotaClaim> {
        let (key, mm) = current_key();
        self.claim_as(key, mm, kind)
    }

    /// As [`FileQuota::claim`], for the process `key` names.
    pub(crate) fn claim_as(
        self: &Arc<Self>,
        key: usize,
        mm: Option<ARef<Mm>>,
        kind: QuotaKind,
    ) -> Result<QuotaClaim> {
        let k = kind as usize;
        let mut procs = self.processes.lock();
        let total = procs.iter().map(|p| p.counted(kind)).sum::<u32>();
        let idx = procs.iter().position(|p| p.key == key);
        let held = idx.map_or(0, |i| procs[i].counted(kind));
        if !may_take(held, total, self.pools[k], kind.kept()) {
            return Err(ENOSPC);
        }
        match idx {
            Some(i) => procs[i].held[k] += 1,
            None => {
                let mut held = [0; QUOTA_KINDS];
                held[k] = 1;
                procs.push(ProcessShare { key, _mm: mm, held }, GFP_KERNEL)?;
            }
        }
        Ok(QuotaClaim {
            quota: self.clone(),
            key,
            kind,
        })
    }
}

/// The current process's key and an `mm` reference that keeps it from being reused.
fn current_key() -> (usize, Option<ARef<Mm>>) {
    let mm = kernel::current!().mm().map(|mm| ARef::from(&**mm));
    (mm.as_ref().map_or(0, |mm| mm.as_raw() as usize), mm)
}

/// The current process's `mm` key, without taking an extra `mm` reference.
pub(crate) fn current_mm_key() -> usize {
    kernel::current!().mm().map_or(0, |mm| (&**mm).as_raw() as usize)
}

/// One pool entry counted against the process that took it until dropped. It moves with the
/// entry: into a quarantine slot when the driver has to keep the entry out of use.
pub(crate) struct QuotaClaim {
    quota: Arc<FileQuota>,
    key: usize,
    kind: QuotaKind,
}

impl QuotaClaim {
    /// The process key (`mm_struct` address, or `0` for a kernel thread) this claim counts against.
    pub(crate) fn key(&self) -> usize {
        self.key
    }

    /// The claim of a graph that goes into the quarantine. A second render graph cannot come back
    /// for a first one from there, so it counts as one from now on.
    pub(crate) fn quarantined(mut self) -> Self {
        if self.kind == QuotaKind::SksmSecondGraph {
            let mut procs = self.quota.processes.lock();
            if let Some(p) = procs.iter_mut().find(|p| p.key == self.key) {
                let second = &mut p.held[QuotaKind::SksmSecondGraph as usize];
                *second = second.saturating_sub(1);
                p.held[QuotaKind::SksmRenderGraph as usize] += 1;
            }
            drop(procs);
            self.kind = QuotaKind::SksmRenderGraph;
        }
        self
    }
}

impl Drop for QuotaClaim {
    fn drop(&mut self) {
        let gone = {
            let mut procs = self.quota.processes.lock();
            let Some(i) = procs.iter().position(|p| p.key == self.key) else {
                return;
            };
            let k = self.kind as usize;
            procs[i].held[k] = procs[i].held[k].saturating_sub(1);
            (procs[i].held == [0; QUOTA_KINDS]).then(|| procs.swap_remove(i))
        };
        /* The `mm` reference goes outside the lock. */
        drop(gone);
    }
}

pub(crate) type Queues = Arc<Mutex<KVec<Arc<Queue>>>>;
pub(crate) type Candidates = Arc<Mutex<KVec<(Arc<Vm>, Queues)>>>;

/// A scan borrows the list, but closing the file must still destroy its
/// queues on the closing task, outside the list lock.
struct FileQueues(Queues);

impl Drop for FileQueues {
    fn drop(&mut self) {
        let queues = core::mem::take(&mut *self.0.lock());
        drop(queues);
    }
}

/// Linux `SHRINK_STOP` (`~0UL`): tell `mm/shrinker.c` this pass cannot make progress.
const SHRINK_STOP: kernel::ffi::c_ulong = kernel::ffi::c_ulong::MAX;

fn queues_drained(fw: &Firmware, vm: &Arc<Vm>, queues: &Queues, attached: u32) -> bool {
    // A VM between queues has no queue to check firmware state.
    if attached == 0 && (!fw.is_healthy() || fw.stopped()) {
        return false;
    }
    if fw.spec().is_tier3() && !fw.tier3_vm_idle_trylock(vm.uid()) {
        return false;
    }
    let Some(qs) = queues.try_lock() else {
        return false;
    };
    let mut count = 0;
    for q in qs.iter().filter(|q| Arc::ptr_eq(&q.vm, vm)) {
        if !q.idle_for_reclaim() {
            return false;
        }
        count += 1;
    }
    // Includes queues between attachment and publication, and queues
    // removed from the file but still draining in their destructor.
    count == attached
}

/// Takes the retired timestamp mappings of `vms`, which pin the pages of their objects.
fn take_retired_timestamps(fw: &Firmware, vms: &[(Arc<Vm>, Queues)]) -> TsDropList {
    let mut retired = TsDropList::new();
    if fw.spec().is_tier3() {
        fw.take_tier3_timestamps_trylock(&mut retired);
    }
    for (vm, queues) in vms {
        if fw.spec().is_classic() {
            vm.take_classic_render_timestamps_trylock(&mut retired);
        }
        if let Some(qs) = queues.try_lock() {
            for q in qs.iter().filter(|q| Arc::ptr_eq(&q.vm, vm)) {
                q.take_retired_timestamps_trylock(&mut retired);
            }
        }
    }
    retired
}

/// Calls `free` on each item in ascending `key` order (oldest idle first) without allocating,
/// passing the bytes still wanted, until `target` bytes are freed. Returns the bytes freed.
fn free_from_oldest<T>(
    items: &[T],
    target: u64,
    key: impl Fn(&T) -> u64,
    mut free: impl FnMut(&T, u64) -> u64,
) -> u64 {
    if target == 0 || items.is_empty() {
        return 0;
    }
    const BITSET_WORDS: usize = (MAX_DEVICE_VMS as usize).div_ceil(64);
    let mut visited = [0u64; BITSET_WORDS];
    let limit = items.len().min(BITSET_WORDS * 64);
    let mut freed = 0u64;

    for _ in 0..limit {
        if freed >= target {
            return freed;
        }
        let mut best: Option<(usize, u64)> = None;
        for (idx, item) in items[..limit].iter().enumerate() {
            if visited[idx / 64] & (1u64 << (idx % 64)) != 0 {
                continue;
            }
            let k = key(item);
            if best.is_none_or(|(_, best_k)| k < best_k) {
                best = Some((idx, k));
            }
        }
        let Some((idx, _)) = best else { break };
        visited[idx / 64] |= 1u64 << (idx % 64);
        freed = freed.saturating_add(free(&items[idx], target - freed));
    }
    for item in items.get(limit..).unwrap_or(&[]) {
        if freed >= target {
            break;
        }
        freed = freed.saturating_add(free(item, target - freed));
    }
    freed
}

/// Non-blocking async kick of idle SKSM scratch pools (warm cached graphs and idle open queues),
/// ordered oldest idle VM first, up to `target` bytes. Never waits on firmware or takes blocking
/// locks, so it is safe from direct reclaim (`IdleShrinker::scan`). Returns bytes newly scheduled
/// for teardown by this call (`false -> true` pressure transitions only, so follow-up scans do not
/// stall behind an already-pending worker).
fn trigger_idle_scratch_reclaim(
    fw: &Firmware,
    vms: &[(Arc<Vm>, Queues)],
    exclude_uid: Option<u64>,
    target: u64,
) -> u64 {
    if target == 0 || !fw.is_sksm() || !fw.is_healthy() || fw.stopped() {
        return 0;
    }
    let mut kicked = 0u64;
    let warm = fw.reclaimable_warm_scratch_bytes_trylock();
    if warm > 0 && fw.request_pressure_shrink() {
        kicked = kicked.saturating_add(warm);
    }
    if kicked >= target {
        return kicked;
    }
    let rem = target.saturating_sub(kicked);
    let queue_kicked = free_from_oldest(
        vms,
        rem,
        |(vm, _)| vm.last_submit(),
        |(vm, queues), want| {
            if exclude_uid.is_some_and(|own| vm.uid() == own) {
                return 0;
            }
            let Some(qs) = queues.try_lock() else {
                return 0;
            };
            let mut vm_kicked = 0u64;
            for q in qs.iter().filter(|q| Arc::ptr_eq(&q.vm, vm)) {
                if vm_kicked >= want {
                    break;
                }
                let q_bytes = q.reclaimable_scratch_bytes_trylock();
                if q_bytes > 0 && q.try_request_tvb_pressure_shrink() {
                    vm_kicked = vm_kicked.saturating_add(q_bytes);
                }
            }
            vm_kicked
        },
    );
    if queue_kicked > 0 {
        let _ = fw.request_pressure_shrink();
    }
    kicked.saturating_add(queue_kicked)
}

/// Frees GPU memory in three stages:
/// 1. Objects userspace advised `DONTNEED` (and spare PT pages) on any VM, oldest idle first, up
///    to `purge_target`.
/// 2. Non-blocking async reclaim of idle SKSM scratch pools (even when `swap_free == 0`).
/// 3. Preserved idle private BOs of idle VMs other than `exclude_uid`, oldest idle first, up to
///    `idle_after_purge(purged, scratch_kicked)`.
///
/// Returns `(total_sync_freed, target_met)`.
/// Direct reclaim gets here with any lock held, so this only tries the locks it needs and drops
/// no reference to a VM, a queue or an object. `release` gets the retired timestamp mappings
/// before stage 3, and must leave them to a work item if it runs in reclaim.
fn reclaim_vms_split(
    fw: &Firmware,
    vms: &[(Arc<Vm>, Queues)],
    exclude_uid: Option<u64>,
    purge_target: u64,
    idle_after_purge: impl FnOnce(u64, u64) -> u64,
    reaper: Option<&TsReaper>,
    release: impl FnOnce(TsDropList),
) -> (u64, bool) {
    let purged = free_from_oldest(
        vms,
        purge_target,
        |(vm, _)| vm.last_submit(),
        |(vm, _), want| vm.purge_advised_pages(want, reaper),
    );
    if purged >= purge_target {
        return (purged, true);
    }
    let scratch_kicked = trigger_idle_scratch_reclaim(
        fw,
        vms,
        exclude_uid,
        purge_target.saturating_sub(purged),
    );
    let idle_target = idle_after_purge(purged, scratch_kicked);
    if idle_target == 0 {
        return (purged, purged.saturating_add(scratch_kicked) >= purge_target);
    }
    release(take_retired_timestamps(fw, vms));
    let evicted = free_from_oldest(
        vms,
        idle_target,
        |(vm, _)| vm.last_submit(),
        |(vm, queues), want| {
            if exclude_uid.is_some_and(|own| vm.uid() == own) {
                return 0;
            }
            vm.reclaim_idle(want, gem::SHRINK_BO_BYTES, |attached| {
                queues_drained(fw, vm, queues, attached)
            })
        },
    );
    (purged.saturating_add(evicted), evicted >= idle_target)
}

/// Deduplicate items by `key` and sum `missing` bytes across a batch so duplicate BO aliases
/// in a single `VM_BIND` batch are never double-counted.
fn dedup_unpopulated_sum<T, K: PartialEq>(
    items: &[T],
    key: impl Fn(&T) -> Option<K>,
    missing: impl Fn(&T) -> u64,
) -> u64 {
    let mut total = 0u64;
    for (i, item) in items.iter().enumerate() {
        let m = missing(item);
        if m == 0 {
            continue;
        }
        let Some(k) = key(item) else { continue };
        if !items[..i].iter().any(|prev| key(prev).as_ref() == Some(&k)) {
            total = total.saturating_add(m);
        }
    }
    total
}

/// Deduplicate BO pointers across a `VM_BIND` batch and sum net newly populated shmem bytes
/// (`net_unpopulated_bytes()`), avoiding double-counting aliases or already-resident BOs.
fn vm_bind_unpopulated_bytes(
    ops: &[(uapi::drm_aurora_vm_bind_op, Option<ARef<AuroraBo>>)],
) -> u64 {
    dedup_unpopulated_sum(
        ops,
        |(_, bo)| bo.as_ref().map(|b| core::ptr::from_ref(&**b) as usize),
        |(_, bo)| bo.as_ref().map_or(0, |b| b.net_unpopulated_bytes()),
    )
}

/// Preserved-BO eviction target for `IdleShrinker::scan`: 0 when swap is unavailable or no
/// private BO backing is held; otherwise remaining target after `DONTNEED` purges and newly
/// scheduled async SKSM scratch teardown.
#[inline]
const fn shrinker_preserved_target(
    target: u64,
    purged: u64,
    scratch_kicked: u64,
    has_swap: bool,
    held_bytes: u64,
) -> u64 {
    if !has_swap || held_bytes == 0 {
        0
    } else {
        target.saturating_sub(purged).saturating_sub(scratch_kicked)
    }
}

/// Total reclaimable pages reported by `IdleShrinker::count`: always includes `DONTNEED` /
/// spare PT pages and idle SKSM scratch pool pages, and includes preserved idle private BOs
/// only when swap is available (`has_swap`).
#[inline]
const fn shrinker_count_pages(
    dontneed_and_spare_pages: u64,
    scratch_bytes: u64,
    preserved_pages: u64,
    has_swap: bool,
) -> u64 {
    let base = dontneed_and_spare_pages.saturating_add(scratch_bytes / PAGE_SIZE as u64);
    if has_swap {
        base.saturating_add(preserved_pages)
    } else {
        base
    }
}

/// Whether `IdleShrinker::scan` asks the Classic scrub work to trim idle render pools: only when
/// the scan fell short of `target`. `trigger_idle_scratch_reclaim` does this for SKSM, and Tier 3
/// has no pool work to ask.
#[inline]
const fn shrinker_trims_classic_pools(spec: &ChipSpec, freed: u64, target: u64) -> bool {
    freed < target && spec.is_classic()
}

/// Frees the render pool of the first of `vms` that has submitted nothing for `idle`, or tells
/// when to look again. Walks the list in place, as `IdleShrinker::scan` does: with a reference of
/// its own, the work item could be left to free a VM, and with it the firmware it runs for.
pub(crate) fn trim_idle_render_pool(
    fw: &Firmware, vms: &Candidates, idle: Delta,
) -> OpenPairStep {
    let Some(list) = vms.try_lock() else { return OpenPairStep::Wait(idle) };
    let mut next = OpenPairStep::Skip;
    for (vm, queues) in list.iter() {
        let step = vm.trim_idle_classic_render(idle, |attached| {
            queues_drained(fw, vm, queues, attached)
        });
        if step == OpenPairStep::Trim {
            return step;
        }
        next = next.earliest(step);
    }
    next
}

/// Device-wide OS memory shrinker reclaiming idle private GPU VMs under host/CPU pressure.
struct IdleShrinker {
    candidates: Candidates,
    fw: Arc<Firmware>,
    ledger: Arc<gem::Ledger>,
    /// Dropped after `shrinker_free`, so no scan can still add to it.
    reaper: Pin<KBox<TsReaper>>,
    raw: *mut bindings::shrinker,
}

// SAFETY: Shrinker core serializes callback lifetimes until `shrinker_free` returns;
// all inner fields are `Arc`-backed and internally synchronized.
unsafe impl Send for IdleShrinker {}
// SAFETY: Callbacks use only atomic loads and non-blocking `try_lock` operations.
unsafe impl Sync for IdleShrinker {}

impl IdleShrinker {
    fn new(
        candidates: Candidates,
        fw: Arc<Firmware>,
        ledger: Arc<gem::Ledger>,
    ) -> Result<KBox<Self>> {
        let mut owner = KBox::new(
            Self {
                candidates,
                fw,
                ledger,
                reaper: TsReaper::new()?,
                raw: core::ptr::null_mut(),
            },
            GFP_KERNEL,
        )?;
        // SAFETY: Static NUL-terminated name with no format specifiers.
        let raw = unsafe { bindings::shrinker_alloc(0, c"aurora-idle-vm".as_char_ptr()) };
        if raw.is_null() {
            return Err(ENOMEM);
        }
        owner.raw = raw;
        // SAFETY: Newly allocated shrinker is exclusively owned prior to registration;
        // `owner` lives in a stable `KBox` until `Drop` calls `shrinker_free(raw)`.
        unsafe {
            (*raw).count_objects = Some(Self::count);
            (*raw).scan_objects = Some(Self::scan);
            (*raw).private_data = core::ptr::from_ref(&*owner).cast_mut().cast();
            (*raw).seeks = 2;
            (*raw).batch = 256;
            bindings::shrinker_register(raw);
        }
        Ok(owner)
    }

    /// Count reclaimable pages across idle private GPU VMs and idle SKSM scratch pools.
    /// Strictly read-only: zero state mutation and zero background teardown scheduling.
    ///
    /// # Safety
    ///
    /// `raw` must be this owner's live registered shrinker with valid `private_data`.
    unsafe extern "C" fn count(
        raw: *mut bindings::shrinker,
        _sc: *mut bindings::shrink_control,
    ) -> kernel::ffi::c_ulong {
        // SAFETY: Registered shrinker keeps `owner` alive until `shrinker_free` drains callbacks.
        let owner = unsafe { &*((*raw).private_data as *const Self) };
        if !owner.fw.is_healthy() || owner.fw.stopped() {
            return 0;
        }
        let Some(list) = owner.candidates.try_lock() else {
            return 0;
        };
        let has_swap = crate::shim::swap_free_bytes() > 0;
        let include_preserved = has_swap && owner.ledger.held_bytes() != 0;
        let mut scratch_bytes = owner.fw.reclaimable_warm_scratch_bytes_trylock();
        let mut pages = 0u64;
        for (vm, queues) in list.iter() {
            if let Some(qs) = queues.try_lock() {
                for q in qs.iter().filter(|q| Arc::ptr_eq(&q.vm, vm)) {
                    scratch_bytes =
                        scratch_bytes.saturating_add(q.reclaimable_scratch_bytes_trylock());
                }
            }
            pages = pages.saturating_add(vm.reclaim_idle_count(
                gem::SHRINK_BO_BYTES,
                include_preserved,
                |attached| queues_drained(&owner.fw, vm, queues, attached),
            ));
        }
        pages = shrinker_count_pages(pages, scratch_bytes, 0, has_swap);
        kernel::ffi::c_ulong::try_from(pages).unwrap_or(kernel::ffi::c_ulong::MAX - 2)
    }

    /// Reclaim DONTNEED purges, idle SKSM scratch pools, and (only when swap is available)
    /// preserved idle private GPU VM pages under kernel memory pressure.
    ///
    /// # Safety
    ///
    /// `raw` must be this owner's live registered shrinker and `sc` must be valid.
    unsafe extern "C" fn scan(
        raw: *mut bindings::shrinker,
        sc: *mut bindings::shrink_control,
    ) -> kernel::ffi::c_ulong {
        // SAFETY: Registered shrinker keeps `owner` alive until `shrinker_free` drains callbacks.
        let owner = unsafe { &*((*raw).private_data as *const Self) };
        if !owner.fw.is_healthy() || owner.fw.stopped() {
            return SHRINK_STOP;
        }
        // SAFETY: Shrinker core passes a valid `shrink_control`.
        let nr_to_scan = unsafe { (*sc).nr_to_scan };
        let target = u64::try_from(nr_to_scan)
            .unwrap_or(u64::MAX)
            .saturating_mul(PAGE_SIZE as u64);
        if target == 0 {
            return 0;
        }
        let has_swap = crate::shim::swap_free_bytes() > 0;
        /* Walk the list in place, as `count` does. A VM is only destroyed after `UserVm::drop`
         * has taken it off the list, so none can go away here. With references of its own, this
         * could be left to free one, which takes locks that the allocation in reclaim may hold. */
        let total_freed = {
            let Some(list) = owner.candidates.try_lock() else {
                return SHRINK_STOP;
            };
            reclaim_vms_split(
                &owner.fw,
                &list,
                None,
                target,
                |purged, scratch_kicked| {
                    shrinker_preserved_target(
                        target,
                        purged,
                        scratch_kicked,
                        has_swap,
                        owner.ledger.held_bytes(),
                    )
                },
                Some(&owner.reaper),
                |retired| owner.reaper.defer(retired),
            )
            .0
        };
        if shrinker_trims_classic_pools(owner.fw.spec(), total_freed, target) {
            /* Only queues the scrub work, which frees the pools outside reclaim. */
            let _ = owner.fw.request_pressure_shrink();
        }
        let pages = total_freed / PAGE_SIZE as u64;
        if pages == 0 {
            SHRINK_STOP
        } else {
            kernel::ffi::c_ulong::try_from(pages).unwrap_or(kernel::ffi::c_ulong::MAX - 2)
        }
    }
}

impl Drop for IdleShrinker {
    fn drop(&mut self) {
        if !self.raw.is_null() {
            // SAFETY: Sole owner of registration; drains all callbacks before drop finishes.
            unsafe { bindings::shrinker_free(self.raw) };
        }
    }
}

/// The device's VMs whose memory can be reclaimed, by the OS shrinker or before an allocation.
pub(crate) struct IdleVms {
    candidates: Candidates,
    _shrinker: Option<KBox<IdleShrinker>>,
}

impl IdleVms {
    pub(crate) fn new(fw: Arc<Firmware>, ledger: Arc<gem::Ledger>) -> Result<Self> {
        let candidates = Arc::pin_init(new_mutex!(KVec::new()), GFP_KERNEL)?;
        /* Without a capacity, submits do not hold the VM's residency, which the trim relies on. */
        let shrinker = if ledger.capacity != 0 {
            if fw.spec().is_classic() {
                fw.set_idle_vms(candidates.clone());
            }
            Some(IdleShrinker::new(candidates.clone(), fw, ledger)?)
        } else {
            None
        };
        Ok(Self {
            candidates,
            _shrinker: shrinker,
        })
    }

    fn snapshot_candidates(&self) -> KVec<(Arc<Vm>, Queues)> {
        /* An ioctl may free a VM, so it can work on references and leave the list unlocked. Wait
         * for a shrinker scan that has the list: skipping the pass could refuse an allocation
         * that idle memory still covers. */
        let mut snapshot = KVec::new();
        let list = self.candidates.lock();
        for (vm, queues) in list.iter() {
            if snapshot.push((vm.clone(), queues.clone()), GFP_KERNEL).is_err() {
                break;
            }
        }
        snapshot
    }

    /// Unthrottled fallback reclaim run once on real headroom shortfall. Purges `DONTNEED`
    /// buffers up to `adm.shortfall` (freeing RAM 1:1), kicks idle SKSM scratch pools, and
    /// (when swap is usable) evicts oldest idle VMs up to `adm.idle_target_after_purge(purged)`.
    pub(crate) fn reclaim_shortfall(
        &self,
        reg: &AuroraRegData<'_>,
        exclude_uid: Option<u64>,
        adm: gem::PrivateAdmission,
    ) {
        if reg.ledger.pressed() {
            let _ = reg.fw.request_pressure_shrink();
        }
        if adm.shortfall == 0 || !reg.ledger.has_reclaimable_activity() {
            return;
        }
        let snapshot = self.snapshot_candidates();
        let (_freed, met) = reclaim_vms_split(
            &reg.fw,
            &snapshot,
            exclude_uid,
            adm.shortfall,
            |purged, _scratch_kicked| adm.idle_target_after_purge(purged),
            None,
            drop,
        );
        if !met {
            let _ = reg.fw.request_pressure_shrink();
        }
    }

    /// Reclaim idle memory for kernel scratch / tiler-heap growth when either the 7/8 RAM
    /// aggregate budget (`growth_capacity_shortfall`) or physical headroom (`adm.shortfall`)
    /// is short.
    pub(crate) fn reclaim_for_growth(
        &self,
        reg: &AuroraRegData<'_>,
        exclude_uid: Option<u64>,
        bytes: u64,
        adm: gem::PrivateAdmission,
    ) {
        if reg.ledger.pressed() {
            let _ = reg.fw.request_pressure_shrink();
        }
        let cap_shortfall = reg.ledger.growth_capacity_shortfall(bytes);
        let purge_target = adm.shortfall.max(cap_shortfall);
        if purge_target == 0 || !reg.ledger.has_reclaimable_activity() {
            return;
        }
        let has_swap = crate::shim::swap_free_bytes() > 0;
        let snapshot = self.snapshot_candidates();
        let (_freed, met) = reclaim_vms_split(
            &reg.fw,
            &snapshot,
            exclude_uid,
            purge_target,
            |purged, _scratch_kicked| {
                if !has_swap {
                    0
                } else {
                    let cap_rem = cap_shortfall.saturating_sub(purged);
                    adm.idle_target_after_purge(purged).max(cap_rem)
                }
            },
            None,
            drop,
        );
        if !met {
            let _ = reg.fw.request_pressure_shrink();
        }
    }
}

/// A VM in a file's VM list. Dropping it (`VM_DESTROY` or closing the file) tells the VM that
/// userspace can no longer reach it.
struct UserVm(Arc<Vm>, Option<Candidates>);

impl Drop for UserVm {
    fn drop(&mut self) {
        if let Some(pool) = &self.1 {
            let mut list = pool.lock();
            if let Some(i) = list.iter().position(|(vm, _)| Arc::ptr_eq(vm, &self.0)) {
                list.swap_remove(i);
            }
        }
        Vm::note_user_released(&self.0);
    }
}

#[pin_data]
pub(crate) struct AuroraFile {
    #[pin]
    vms: Mutex<KVec<UserVm>>,
    queues: FileQueues,
    quota: Arc<FileQuota>,
    /// Busy time of this file's commands, from firmware ticks.
    usage: Arc<EngineTime>,
    /// Memory of the BOs this file created.
    mem: Arc<gem::FileMem>,
    /// Engines with busy time in fdinfo: render and compute on G17P, whose render ticks span
    /// the whole pass; tiling too on Classic and M5, whose TA has its own.
    engines: &'static [(&'static CStr, usize)],
    /// The device's firmware, for the state frequency fdinfo prints.
    fw: Arc<Firmware>,
    /// Open-file count guard for Stage A zero-client quiescence.
    _client_guard: crate::fw::ClientOpenGuard,
}

impl drm::file::DriverFile for AuroraFile {
    type Driver = AuroraDrmDriver;

    fn open(device: &AuroraDrmDevice<drm::Registered>) -> Result<Pin<KBox<Self>>> {
        const G17P: &[(&CStr, usize)] = &[(c"render", ENGINE_RENDER), (c"compute", ENGINE_COMPUTE)];
        const TILING: &[(&CStr, usize)] = &[
            (c"render", ENGINE_RENDER),
            (c"compute", ENGINE_COMPUTE),
            (c"tiling", ENGINE_TILING),
        ];
        let (quota, spec, fw) =
            device.registration_data_with(|reg| (reg.quota.clone(), reg.spec, reg.fw.clone()));
        let client_guard = fw.try_open_client()?;
        let engines = if spec.has_flag(crate::chip::CHIP_F_TA_TICKS) {
            TILING
        } else {
            G17P
        };
        let usage = EngineTime::new(spec.is_m5_family())?;
        let mem = Arc::new(gem::FileMem::new(), GFP_KERNEL)?;
        let queues = Arc::pin_init(new_mutex!(KVec::new()), GFP_KERNEL)?;
        KBox::pin_init(
            pin_init!(Self {
                vms <- new_mutex!(KVec::new()),
                queues: FileQueues(queues),
                quota,
                usage,
                mem,
                engines,
                fw,
                _client_guard: client_guard,
            }),
            GFP_KERNEL,
        )
    }

    fn as_raw(&self) -> *mut bindings::drm_file {
        core::ptr::null_mut()
    }

    fn memory_stats(&self) -> Option<drm::file::MemoryStats> {
        let (total, resident) = self.mem.bytes();
        Some(drm::file::MemoryStats {
            private: total,
            resident: Some(resident),
            purgeable: Some(self.mem.purgeable()),
            ..Default::default()
        })
    }

    fn engine_stats(&self, mut emit: impl FnMut(&CStr, u64)) {
        for &(name, engine) in self.engines {
            emit(name, self.usage.ns(engine));
        }
    }

    /// One clock drives every engine (stock `file.rs:747-750`).
    fn engine_frequency(&self) -> Option<(Option<u64>, u64)> {
        self.fw.engine_frequency()
    }
}

impl AuroraFile {
    fn find_vm(&self, vm_id: u32) -> Result<Arc<Vm>> {
        let g = self.vms.lock();
        g.iter()
            .find(|v| v.0.id == vm_id)
            .map(|v| v.0.clone())
            .ok_or(ENOENT)
    }

    fn find_queue(&self, queue_id: u32) -> Result<Arc<Queue>> {
        let g = self.queues.0.lock();
        g.iter().find(|q| q.id == queue_id).cloned().ok_or(ENOENT)
    }

    /* 1. DRM_IOCTL_AURORA_GET_INFO (LOCKLESS) */
    pub(crate) fn get_info(
        _dev: &AuroraDrmDevice<drm::Registered>,
        reg: &AuroraRegData<'_>,
        args: &mut uapi::drm_aurora_device_info,
        _file: &drm::File<Self>,
    ) -> Result<u32> {
        let req_size = args.size;
        let expected = core::mem::size_of::<uapi::drm_aurora_device_info>() as u32;
        if req_size != 0 && req_size < expected {
            return Err(EINVAL);
        }
        reg.topo
            .fill_device_info(reg.spec, reg.fw.fw_version(), args);
        if reg.ledger.capacity != 0 {
            (args.memory_limit, args.client_memory_limit) = reg.ledger.commitment_limits();
        }
        /* Every queue takes the hint; only SKSM queues use it (sharing WorkNodes). */
        args.feat_compat |=
            u64::from(uapi::drm_aurora_feat_compat_flags_DRM_AURORA_FEAT_COMPUTE_NO_QUERY_ACCESS);
        if reg.spec.is_tier3() {
            args.feat_compat |=
                u64::from(uapi::drm_aurora_feat_compat_flags_DRM_AURORA_FEAT_SCRATCH_HELPERS);
        }
        if reg.spec.compute_placement() {
            args.feat_compat |=
                u64::from(uapi::drm_aurora_feat_compat_flags_DRM_AURORA_FEAT_COMPUTE_PLACEMENT);
        }
        if reg.spec.compute_channels() > 1 {
            args.feat_compat |=
                u64::from(uapi::drm_aurora_feat_compat_flags_DRM_AURORA_FEAT_COMPUTE_MULTI_CHANNEL);
        }
        if reg.compute_policy.is_some() {
            args.feat_compat |=
                u64::from(uapi::drm_aurora_feat_compat_flags_DRM_AURORA_FEAT_COMPUTE_RESOURCES);
        }
        if reg.spec.is_hal400()
            && crate::hal400::UmaPlan::for_topology(
                reg.topo.num_cores_total,
                reg.fw.g18_dir_lanes(),
            )
            .is_ok()
        {
            args.feat_compat |= u64::from(
                uapi::drm_aurora_feat_compat_flags_DRM_AURORA_FEAT_G18_COMPUTE_RESOURCES,
            ) | uapi::DRM_AURORA_FEAT_G18_CONSTANT_SCRATCH as u64
                | u64::from(
                    uapi::drm_aurora_feat_compat_flags_DRM_AURORA_FEAT_G18_GRAPHICS_SCRATCH,
                )
                | u64::from(
                    uapi::drm_aurora_feat_compat_flags_DRM_AURORA_FEAT_G18_GRAPHICS_SCRATCH_WIDE,
                );
            if crate::ring::g18_ray_query(reg.spec, crate::ring::g18_ray_query_param()) {
                args.feat_compat |= u64::from(
                    uapi::drm_aurora_feat_compat_flags_DRM_AURORA_FEAT_G18_COMPUTE_RAY_QUERY,
                );
            }
        }
        if reg.fw.compute_ti_spill_launch() {
            args.feat_compat |= u64::from(
                uapi::drm_aurora_feat_compat_flags_DRM_AURORA_FEAT_COMPUTE_TI_SPILL_LAUNCH,
            );
        }
        args.feat_compat |=
            crate::ring::ray_query_features(reg.spec, reg.compute_policy.is_some());
        /* Every M5 takes render programs too, version 2 with mesh and object stages included, and
         * binds the mesh rendering buffer to task stages, its render pools built to their plans
         * (stock `M5_FEATURES`, g17/mod.rs:1332-1343, 3305-3311). */
        if reg.compute_policy.is_some() {
            args.feat_compat |=
                u64::from(uapi::drm_aurora_feat_compat_flags_DRM_AURORA_FEAT_RENDER_RESOURCES)
                    | u64::from(
                        uapi::drm_aurora_feat_compat_flags_DRM_AURORA_FEAT_RENDER_RESOURCES_V2,
                    )
                    | u64::from(
                        uapi::drm_aurora_feat_compat_flags_DRM_AURORA_FEAT_TASK_MESH_STORAGE,
                    );
        }
        /* Split passes can depend on attachments even on a single M5 render pair. */
        let pairs = reg.spec.queue_render_pairs(reg.topo.num_clusters_total, reg.topo.num_cores_total);
        let render_limits = crate::ring::RenderLimits::for_queue(reg.spec, pairs);
        if render_limits.attachments {
            args.feat_compat |=
                u64::from(uapi::drm_aurora_feat_compat_flags_DRM_AURORA_FEAT_RENDER_ATTACHMENTS);
        }
        if render_limits.compute_attachments {
            args.feat_compat |=
                u64::from(uapi::drm_aurora_feat_compat_flags_DRM_AURORA_FEAT_COMPUTE_ATTACHMENTS);
        }
        if render_limits.zls_depth_only {
            args.feat_compat |=
                u64::from(uapi::drm_aurora_feat_compat_flags_DRM_AURORA_FEAT_ZLS_DEPTH_ONLY);
        }
        if render_limits.takes_split_empty_tiles() {
            args.feat_compat |=
                u64::from(uapi::drm_aurora_feat_compat_flags_DRM_AURORA_FEAT_SPLIT_EMPTY_TILES);
        }
        /* Where kicks wait in firmware for other queues' compute, which then needs the flush. */
        if reg.spec.compute_visible_completion() {
            args.feat_compat |= u64::from(
                uapi::drm_aurora_feat_compat_flags_DRM_AURORA_FEAT_COMPUTE_VISIBLE_COMPLETION,
            );
        }
        /* M5 renders take compressed multisample depth and stencil as they take compressed
         * single-sample ones: the ZLS control and the compression bases and strides go to the
         * render's registers as userspace gives them, and its partial renders keep the
         * compression (`cmd::encode_sksm_render_m5`), the forms stock admits with its
         * M5_DEPTH/STENCIL_MSAA_COMPRESSION bits (asahi m5_render_submission.rs:10-110). */
        if reg.spec.has_flag(crate::chip::CHIP_F_MSAA_ZLS_COMP) {
            args.feat_compat |=
                u64::from(uapi::drm_aurora_feat_compat_flags_DRM_AURORA_FEAT_MSAA_ZLS_COMPRESSION);
        }
        args.feat_compat |=
            u64::from(uapi::drm_aurora_feat_compat_flags_DRM_AURORA_FEAT_VM_STATUS_ERROR);
        /* Every tier waits for the render a compute's prior_render names (`ring::render_target`). */
        args.feat_compat |=
            u64::from(uapi::drm_aurora_feat_compat_flags_DRM_AURORA_FEAT_COMPUTE_RENDER_PRIOR);
        /* Tiling can start beside a later fragment pass the render does not need. */
        if render_limits.render_prior {
            args.feat_compat |=
                u64::from(uapi::drm_aurora_feat_compat_flags_DRM_AURORA_FEAT_EXACT_RENDER_PRIOR);
        }
        /* Every fragment pass (including OOM partial renders) stays behind its fragment priors. */
        args.feat_compat |= ordered_partial_renders_feat(reg.spec);
        args.feat_compat |=
            u64::from(uapi::drm_aurora_feat_compat_flags_DRM_AURORA_FEAT_KICK_NO_QUERY_ACCESS)
                | u64::from(
                    uapi::drm_aurora_feat_compat_flags_DRM_AURORA_FEAT_EXACT_COMPUTE_PRIOR,
                )
                | u64::from(
                    uapi::drm_aurora_feat_compat_flags_DRM_AURORA_FEAT_QUEUE_PROGRESS_TIMELINE,
                )
                | u64::from(uapi::drm_aurora_feat_compat_flags_DRM_AURORA_FEAT_GEM_MADVISE);
        Ok(0)
    }

    /* 2. DRM_IOCTL_AURORA_GET_TIME (LOCKLESS) */
    pub(crate) fn get_time(
        _dev: &AuroraDrmDevice<drm::Registered>,
        _reg: &AuroraRegData<'_>,
        args: &mut uapi::drm_aurora_get_time,
        _file: &drm::File<Self>,
    ) -> Result<u32> {
        if args.flags != 0 {
            return Err(EINVAL);
        }
        args.gpu_timestamp = crate::shim::timer_ns();
        Ok(0)
    }

    /* 3. DRM_IOCTL_AURORA_VM_CREATE */
    pub(crate) fn vm_create(
        dev: &AuroraDrmDevice<drm::Registered>,
        reg: &AuroraRegData<'_>,
        args: &mut uapi::drm_aurora_vm_create,
        file: &drm::File<Self>,
    ) -> Result<u32> {
        if args.flags != 0 {
            return Err(EINVAL);
        }
        let inner = file.inner();
        if inner.vms.lock().len() >= MAX_VMS_PER_FILE {
            return Err(ENOSPC);
        }
        let vm_claim = inner.quota.claim(QuotaKind::VmObject)?;
        let vm_id = alloc_nonzero_id(&reg.next_vm_id);
        let raw_file = core::ptr::from_ref::<drm::File<Self>>(file) as *mut bindings::drm_file;
        let vm = Vm::new(
            dev,
            reg.raw_dev,
            raw_file,
            reg.spec,
            reg.uat.clone(),
            inner.quota.clone(),
            vm_claim,
            &reg.ledger,
            &inner.mem,
            vm_id,
            args.kernel_start,
            args.kernel_end,
        )?;
        let status_off = vm.status_mmap_offset;
        let kstart = vm.kernel_start;
        let kend = vm.kernel_end;

        let mut unpublished_vm: Option<Arc<Vm>> = None;
        let mut unpublished_user_vm: Option<UserVm> = None;
        let push_res: Result = {
            let mut vms = inner.vms.lock();
            if vms.len() >= MAX_VMS_PER_FILE {
                unpublished_vm = Some(vm);
                Err(ENOSPC)
            } else if vms.reserve(1, GFP_KERNEL).is_err() {
                unpublished_vm = Some(vm);
                Err(ENOMEM)
            } else {
                let pool = if reg.ledger.capacity != 0 {
                    match reg
                        .idle
                        .candidates
                        .lock()
                        .push((vm.clone(), inner.queues.0.clone()), GFP_KERNEL)
                    {
                        Ok(()) => Some(reg.idle.candidates.clone()),
                        Err(_) => None,
                    }
                } else {
                    None
                };
                if reg.ledger.capacity != 0 && pool.is_none() {
                    unpublished_vm = Some(vm);
                    Err(ENOMEM)
                } else if let Err(push_err) = vms.push_within_capacity(UserVm(vm, pool)) {
                    unpublished_user_vm = Some(push_err.0);
                    Err(ENOMEM)
                } else {
                    Ok(())
                }
            }
        };
        /* Drop unpublished VM outside `inner.vms` so `UserVm::drop` never runs under lock. */
        drop(unpublished_user_vm);
        drop(unpublished_vm);
        push_res?;

        args.vm_id = vm_id;
        args.kernel_start = kstart;
        args.kernel_end = kend;
        args.status_mmap_offset = status_off;
        Ok(0)
    }

    /* 4. DRM_IOCTL_AURORA_VM_DESTROY */
    pub(crate) fn vm_destroy(
        _dev: &AuroraDrmDevice<drm::Registered>,
        _reg: &AuroraRegData<'_>,
        args: &mut uapi::drm_aurora_vm_destroy,
        file: &drm::File<Self>,
    ) -> Result<u32> {
        if args.flags != 0 {
            return Err(EINVAL);
        }
        let removed = {
            let inner = file.inner();
            let mut g = inner.vms.lock();
            let pos = g.iter().position(|v| v.0.id == args.vm_id).ok_or(ENOENT)?;
            g.swap_remove(pos)
        };
        /* Outside the list lock: this may evict the VM's user mappings or free it. */
        drop(removed);
        Ok(0)
    }

    /* 5. DRM_IOCTL_AURORA_VM_BIND (synchronous: single per-VM lock, single coalesced TLBI) */
    pub(crate) fn vm_bind(
        dev: &AuroraDrmDevice<drm::Registered>,
        reg: &AuroraRegData<'_>,
        args: &mut uapi::drm_aurora_vm_bind,
        file: &drm::File<Self>,
    ) -> Result<u32> {
        let trace = crate::shim::trace_vm_bind_enabled();
        if trace {
            crate::shim::trace_vm_bind(0, args.num_ops, 0, 0, 0);
        }
        let res = Self::vm_bind_inner(dev, reg, args, file, trace);
        if trace {
            let err = res.as_ref().err().map_or(0, |e| e.to_errno());
            crate::shim::trace_vm_bind(9, args.num_ops, 0, 0, err);
        }
        res
    }

    fn vm_bind_inner(
        dev: &AuroraDrmDevice<drm::Registered>,
        reg: &AuroraRegData<'_>,
        args: &uapi::drm_aurora_vm_bind,
        file: &drm::File<Self>,
        trace: bool,
    ) -> Result<u32> {
        if args.flags != 0 || args.num_ops == 0 || (args.num_ops as usize) > MAX_VM_BIND_OPS {
            return Err(EINVAL);
        }
        let expected_stride = core::mem::size_of::<uapi::drm_aurora_vm_bind_op>() as u32;
        let stride = if args.op_stride == 0 {
            expected_stride
        } else if args.op_stride != expected_stride {
            return Err(EINVAL);
        } else {
            args.op_stride
        };

        let vm = file.inner().find_vm(args.vm_id)?;
        let bound_dev: &kernel::device::Device<kernel::device::Bound> = dev.as_ref().as_ref();
        let n = args.num_ops as usize;
        let total_bytes = n.checked_mul(stride as usize).ok_or(EINVAL)?;
        let mut reader = UserSlice::new(
            kernel::uaccess::UserPtr::from_addr(args.ops_ptr as usize),
            total_bytes,
        )
        .reader();

        /* A small batch, as most are, is read in one copy onto the stack, as KICK's syncs are. */
        const STACK_OPS: usize = 8;
        if n <= STACK_OPS {
            // SAFETY: `drm_aurora_vm_bind_op` is a plain-old-data UAPI struct.
            let mut raw: [uapi::drm_aurora_vm_bind_op; STACK_OPS] = unsafe { core::mem::zeroed() };
            // SAFETY: `raw` is contiguous POD memory covering `total_bytes` (`n * stride`, where
            // `stride` is the struct's size).
            let bytes = unsafe {
                core::slice::from_raw_parts_mut(raw.as_mut_ptr().cast::<u8>(), total_bytes)
            };
            reader.read_slice(bytes)?;
            let mut ops: [(uapi::drm_aurora_vm_bind_op, Option<ARef<AuroraBo>>); STACK_OPS] =
                core::array::from_fn(|i| (raw[i], None));
            let ops = ops.get_mut(..n).ok_or(EINVAL)?;
            for (op, bo) in ops.iter_mut() {
                *bo = Self::bind_op_bo(file, &vm, op)?;
            }
            let unresident = vm_bind_unpopulated_bytes(ops);
            if unresident != 0 && reg.ledger.capacity != 0 {
                gem::admit_private_with_reclaim(
                    &reg.ledger,
                    &file.inner().mem,
                    unresident,
                    crate::shim::mem_headroom,
                    |adm| reg.idle.reclaim_shortfall(reg, Some(vm.uid()), adm),
                )?;
            }
            if trace {
                crate::shim::trace_vm_bind(1, args.num_ops, 0, 0, 0);
            }
            vm.bind_batch(bound_dev, ops)?;
            return Ok(0);
        }

        // SAFETY: `drm_aurora_vm_bind_op` is a plain-old-data UAPI struct with no implicit padding.
        let mut raw_ops: KVec<uapi::drm_aurora_vm_bind_op> =
            KVec::from_elem(unsafe { core::mem::zeroed() }, n, GFP_KERNEL)?;
        // SAFETY: `raw_ops` is contiguous POD memory covering `total_bytes` (`n * stride`, where
        // `stride` is the struct's size).
        let raw_bytes = unsafe {
            core::slice::from_raw_parts_mut(raw_ops.as_mut_ptr().cast::<u8>(), total_bytes)
        };
        reader.read_slice(raw_bytes)?;

        let mut ops: KVec<(uapi::drm_aurora_vm_bind_op, Option<ARef<AuroraBo>>)> =
            KVec::with_capacity(n, GFP_KERNEL)?;
        for op in raw_ops {
            let bo_opt = Self::bind_op_bo(file, &vm, &op)?;
            ops.push((op, bo_opt), GFP_KERNEL)?;
        }
        let unresident = vm_bind_unpopulated_bytes(&ops);
        if unresident != 0 && reg.ledger.capacity != 0 {
            gem::admit_private_with_reclaim(
                &reg.ledger,
                &file.inner().mem,
                unresident,
                crate::shim::mem_headroom,
                |adm| reg.idle.reclaim_shortfall(reg, Some(vm.uid()), adm),
            )?;
        }
        if trace {
            crate::shim::trace_vm_bind(1, args.num_ops, 0, 0, 0);
        }
        vm.bind_batch(bound_dev, &ops)?;
        Ok(0)
    }

    /// The BO a VM_BIND op maps, looked up and checked against `vm`; none for other ops.
    fn bind_op_bo(
        file: &drm::File<Self>,
        vm: &Vm,
        op: &uapi::drm_aurora_vm_bind_op,
    ) -> Result<Option<ARef<AuroraBo>>> {
        if op.pad != 0 {
            return Err(EINVAL);
        }
        match op.op {
            uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_MAP
            | uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_MAP_SINGLE_PAGE => {
                let bo = AuroraBo::lookup_handle(file, op.handle)?;
                if (bo.owner_vm_id != 0 && bo.owner_vm_id != vm.id) || !bo.permits_vm(vm.uid()) {
                    return Err(EACCES);
                }
                if (bo.flags & uapi::drm_aurora_gem_flags_DRM_AURORA_GEM_USERPTR_RO) != 0
                    && (op.prot & uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_WRITE) != 0
                {
                    return Err(EACCES);
                }
                Ok(Some(bo))
            }
            _ => Ok(None),
        }
    }

    /* 6. DRM_IOCTL_AURORA_GEM_CREATE (+ optional atomic BIND_ON_CREATE) */
    pub(crate) fn gem_create(
        dev: &AuroraDrmDevice<drm::Registered>,
        reg: &AuroraRegData<'_>,
        args: &mut uapi::drm_aurora_gem_create,
        file: &drm::File<Self>,
    ) -> Result<u32> {
        let valid_flags = uapi::drm_aurora_gem_flags_DRM_AURORA_GEM_WRITEBACK
            | uapi::drm_aurora_gem_flags_DRM_AURORA_GEM_VM_PRIVATE
            | uapi::drm_aurora_gem_flags_DRM_AURORA_GEM_BIND_ON_CREATE;
        if (args.flags & !valid_flags) != 0 || args.size == 0 {
            return Err(EINVAL);
        }

        let bind_on_create =
            (args.flags & uapi::drm_aurora_gem_flags_DRM_AURORA_GEM_BIND_ON_CREATE) != 0;
        let vm_private = (args.flags & uapi::drm_aurora_gem_flags_DRM_AURORA_GEM_VM_PRIVATE) != 0;
        let owner_vm_id = if vm_private { args.vm_id } else { 0 };

        let vm_opt = if bind_on_create || vm_private {
            if args.vm_id == 0 {
                return Err(EINVAL);
            }
            Some(file.inner().find_vm(args.vm_id)?)
        } else {
            None
        };

        let private_uid = vm_opt
            .as_ref()
            .filter(|_| vm_private && reg.ledger.capacity != 0)
            .map(|vm| vm.uid());
        let bo = gem::create_user_bo(
            dev,
            args.size as usize,
            args.flags,
            owner_vm_id,
            private_uid,
            &reg.ledger,
            &file.inner().mem,
            |aligned_size| {
                // Check physical + swap-backed headroom; reclaim only on real shortfall.
                gem::admit_private_with_reclaim(
                    &reg.ledger,
                    &file.inner().mem,
                    aligned_size,
                    crate::shim::mem_headroom,
                    |adm| reg.idle.reclaim_shortfall(reg, vm_opt.as_ref().map(|v| v.uid()), adm),
                )
            },
        )?;
        let aligned_size = bo.size() as u64;
        if private_uid.is_none() && bind_on_create && reg.ledger.capacity != 0 {
            gem::admit_private_with_reclaim(
                &reg.ledger,
                &file.inner().mem,
                aligned_size,
                crate::shim::mem_headroom,
                |adm| reg.idle.reclaim_shortfall(reg, vm_opt.as_ref().map(|v| v.uid()), adm),
            )?;
        }

        if bind_on_create {
            if let Some(ref vm) = vm_opt {
                let bound_dev: &kernel::device::Device<kernel::device::Bound> =
                    dev.as_ref().as_ref();
                vm.bind_bo(
                    bound_dev,
                    &bo,
                    args.bind_va,
                    0,
                    aligned_size,
                    args.bind_prot,
                    false,
                )?;
            }
        }

        let handle = match bo.create_handle(file) {
            Ok(h) => h,
            Err(e) => {
                if bind_on_create {
                    if let Some(ref vm) = vm_opt {
                        let bound_dev: &kernel::device::Device<kernel::device::Bound> =
                            dev.as_ref().as_ref();
                        let unmap_pri = uapi::drm_aurora_vm_bind_op {
                            op: uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_UNMAP,
                            va: args.bind_va,
                            size: aligned_size,
                            ..Default::default()
                        };
                        let _ = vm.bind_batch(bound_dev, &[(unmap_pri, None)]);
                    }
                }
                return Err(e);
            }
        };
        args.handle = handle;
        args.size = aligned_size;
        Ok(0)
    }

    /* 7. DRM_IOCTL_AURORA_GEM_USERPTR */
    pub(crate) fn gem_userptr(
        dev: &AuroraDrmDevice<drm::Registered>,
        reg: &AuroraRegData<'_>,
        args: &mut uapi::drm_aurora_gem_userptr,
        file: &drm::File<Self>,
    ) -> Result<u32> {
        let valid_flags = uapi::drm_aurora_gem_flags_DRM_AURORA_GEM_VM_PRIVATE
            | uapi::drm_aurora_gem_flags_DRM_AURORA_GEM_USERPTR_RO
            | uapi::drm_aurora_gem_flags_DRM_AURORA_GEM_BIND_ON_CREATE;
        if (args.flags & !valid_flags) != 0 {
            return Err(EINVAL);
        }
        let _ = gem::validate_userptr_range(args.userptr, args.size)?;
        let bind_on_create =
            (args.flags & uapi::drm_aurora_gem_flags_DRM_AURORA_GEM_BIND_ON_CREATE) != 0;
        let vm_private = (args.flags & uapi::drm_aurora_gem_flags_DRM_AURORA_GEM_VM_PRIVATE) != 0;
        let readonly = (args.flags & uapi::drm_aurora_gem_flags_DRM_AURORA_GEM_USERPTR_RO) != 0;
        if bind_on_create
            && readonly
            && (args.bind_prot & uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_WRITE) != 0
        {
            return Err(EACCES);
        }

        let owner_vm_id = if vm_private { args.vm_id } else { 0 };
        let vm_opt = if vm_private || bind_on_create {
            if args.vm_id == 0 {
                return Err(EINVAL);
            }
            Some(file.inner().find_vm(args.vm_id)?)
        } else {
            None
        };

        /* Charge the memory reservation before checking headroom so oversized or over-limit
         * requests cannot evict other clients before failing with ENOMEM. Reclaim runs only
         * when physical headroom is actually short. */
        let (size_usize, reservation) = gem::admit_userptr_and_reclaim(
            args.userptr,
            args.size,
            &reg.ledger,
            &file.inner().mem,
            || {
                if reg.ledger.pressed() {
                    let _ = reg.fw.request_pressure_shrink();
                }
                let reserve = reg.ledger.client_headroom_reserve(&file.inner().mem, args.size);
                let adm = reg.ledger.headroom_admission(
                    args.size,
                    reserve,
                    crate::shim::mem_headroom,
                );
                if adm.shortfall > 0 {
                    reg.idle.reclaim_shortfall(reg, vm_opt.as_ref().map(|v| v.uid()), adm);
                }
            },
        )?;
        let bo = gem::create_userptr_bo(
            dev,
            reg.raw_dev,
            args.userptr,
            args.size,
            size_usize,
            args.flags,
            owner_vm_id,
            reservation,
        )?;
        if bind_on_create {
            if let Some(ref vm) = vm_opt {
                let bound_dev: &kernel::device::Device<kernel::device::Bound> =
                    dev.as_ref().as_ref();
                vm.bind_bo(
                    bound_dev,
                    &bo,
                    args.bind_va,
                    0,
                    args.size,
                    args.bind_prot,
                    false,
                )?;
            }
        }
        args.handle = match bo.create_handle(file) {
            Ok(h) => h,
            Err(e) => {
                if bind_on_create {
                    if let Some(ref vm) = vm_opt {
                        let unmap = uapi::drm_aurora_vm_bind_op {
                            op: uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_UNMAP,
                            va: args.bind_va,
                            size: args.size,
                            ..Default::default()
                        };
                        let bound_dev: &kernel::device::Device<kernel::device::Bound> =
                            dev.as_ref().as_ref();
                        let _ = vm.bind_batch(bound_dev, &[(unmap, None)]);
                    }
                }
                return Err(e);
            }
        };
        Ok(0)
    }

    /* 8. DRM_IOCTL_AURORA_GEM_MMAP_OFFSET */
    pub(crate) fn gem_mmap_offset(
        _dev: &AuroraDrmDevice<drm::Registered>,
        _reg: &AuroraRegData<'_>,
        args: &mut uapi::drm_aurora_gem_mmap_offset,
        file: &drm::File<Self>,
    ) -> Result<u32> {
        if args.flags != 0 {
            return Err(EINVAL);
        }
        let bo = AuroraBo::lookup_handle(file, args.handle)?;
        if bo.userptr.is_some() {
            return Err(EINVAL);
        }
        args.offset = bo.create_mmap_offset()?;
        Ok(0)
    }

    /* 8b. DRM_IOCTL_AURORA_GEM_MADVISE */
    pub(crate) fn gem_madvise(
        _dev: &AuroraDrmDevice<drm::Registered>,
        _reg: &AuroraRegData<'_>,
        args: &mut uapi::drm_aurora_gem_madvise,
        file: &drm::File<Self>,
    ) -> Result<u32> {
        if args.pad != 0
            || args.madv > uapi::drm_aurora_gem_madv_DRM_AURORA_GEM_MADV_DONTNEED
        {
            return Err(EINVAL);
        }
        let bo = AuroraBo::lookup_handle(file, args.handle)?;
        args.retained = gem::madvise(
            &bo,
            args.madv == uapi::drm_aurora_gem_madv_DRM_AURORA_GEM_MADV_DONTNEED,
        )?;
        Ok(0)
    }

    /* 9. DRM_IOCTL_AURORA_QUEUE_CREATE */
    pub(crate) fn queue_create(
        dev: &AuroraDrmDevice<drm::Registered>,
        reg: &AuroraRegData<'_>,
        args: &mut uapi::drm_aurora_queue_create,
        file: &drm::File<Self>,
    ) -> Result<u32> {
        /* Checked before any claim, as stock checks the request first (file.rs:2043-2080), so a
         * process at its share asking for HIGH without the right sees EACCES, not ENOSPC:
         * REALTIME stays reserved; HIGH needs CAP_SYS_NICE, DRM master on this device, or DRM
         * master of an active KMS display (a compositor that opens the render node). */
        if args.flags != 0
            || args.priority >= uapi::drm_aurora_queue_priority_DRM_AURORA_PRIORITY_REALTIME
            || !crate::ring::valid_usc_exec_base(reg.spec, args.usc_exec_base)
        {
            return Err(EINVAL);
        }
        if args.priority == uapi::drm_aurora_queue_priority_DRM_AURORA_PRIORITY_HIGH
            // SAFETY: `capable()` reads the current ioctl task's credentials.
            && !unsafe { bindings::capable(bindings::CAP_SYS_NICE as i32) }
            && !file.is_current_master()
            && !drm::file::current_is_kms_master()
        {
            return Err(EACCES);
        }
        let render_scs = crate::queue::render_scs_pages(
            reg.spec,
            reg.topo.num_cores_total,
            reg.topo.num_clusters_total,
            args.render_scs_layout,
        )?;
        let vm = file.inner().find_vm(args.vm_id)?;
        /* SKSM queues may stay open with `NO_QID` while idle QIDs are parked, so they hold a
         * `SksmQueue` claim for their lifetime and claim `Queue` only while holding a QID.
         * Classic and Tier 3 queues hold their `Queue` claim for their lifetime (or hand it to
         * a quarantine or shared Classic pipe). */
        let claim = file.inner().quota.claim(if reg.fw.is_sksm() {
            QuotaKind::SksmQueue
        } else {
            QuotaKind::Queue
        })?;
        let queue_id = alloc_nonzero_id(&reg.next_queue_id);
        let raw_file = core::ptr::from_ref::<drm::File<Self>>(file) as *mut bindings::drm_file;
        let q = Queue::new(
            dev,
            raw_file,
            file.inner().quota.clone(),
            claim,
            reg.spec,
            reg.topo.num_clusters_total,
            reg.topo.num_cores_total,
            reg.compute_policy,
            reg.fw.clone(),
            vm,
            queue_id,
            args.usc_exec_base,
            args.compute_timeout_ms,
            render_scs,
            args.priority,
            &file.inner().usage,
            &file.inner().mem,
            args.ring_bytes,
        )?;
        let ring_off = q.ring_mmap_offset;
        let prog_off = q.progress_mmap_offset;
        let ring_sz = q.ring_bytes;

        let mut unpublished_q: Option<Arc<Queue>> = None;
        let push_res: Result = {
            let inner = file.inner();
            let mut qs = inner.queues.0.lock();
            if qs.reserve(1, GFP_KERNEL).is_err() {
                unpublished_q = Some(q);
                Err(ENOMEM)
            } else if let Err(push_err) = qs.push_within_capacity(q) {
                unpublished_q = Some(push_err.0);
                Err(ENOMEM)
            } else {
                Ok(())
            }
        };
        if let Some(q_owned) = unpublished_q {
            /* Tear down outside `queues` lock: `Queue::drop` flushes work and waits on firmware. */
            q_owned.destroy();
            drop(q_owned);
        }
        push_res?;

        args.queue_id = queue_id;
        args.ring_bytes = ring_sz;
        args.ring_mmap_offset = ring_off;
        args.progress_mmap_offset = prog_off;
        Ok(0)
    }

    /* 10. DRM_IOCTL_AURORA_QUEUE_DESTROY */
    pub(crate) fn queue_destroy(
        _dev: &AuroraDrmDevice<drm::Registered>,
        _reg: &AuroraRegData<'_>,
        args: &mut uapi::drm_aurora_queue_destroy,
        file: &drm::File<Self>,
    ) -> Result<u32> {
        if args.flags != 0 {
            return Err(EINVAL);
        }
        let removed = {
            let inner = file.inner();
            let mut g = inner.queues.0.lock();
            let pos = g.iter().position(|q| q.id == args.queue_id).ok_or(ENOENT)?;
            g.swap_remove(pos)
        };
        removed.destroy();
        Ok(0)
    }

    /* 11. DRM_IOCTL_AURORA_KICK (32-byte doorbell, zero global lock) */
    pub(crate) fn kick(
        dev: &AuroraDrmDevice<drm::Registered>,
        _reg: &AuroraRegData<'_>,
        args: &mut uapi::drm_aurora_kick,
        file: &drm::File<Self>,
    ) -> Result<u32> {
        crate::shim::trace_kick(0, args.queue_id, args.out_sync_count, 0);
        let res = Self::kick_inner(dev, args, file);
        let err = match &res {
            Ok(_) => 0,
            Err(e) => e.to_errno(),
        };
        crate::shim::trace_kick(2, args.queue_id, args.out_sync_count, err);
        res
    }

    fn kick_inner(
        dev: &AuroraDrmDevice<drm::Registered>,
        args: &mut uapi::drm_aurora_kick,
        file: &drm::File<Self>,
    ) -> Result<u32> {
        let q = file.inner().find_queue(args.queue_id)?;
        q.kick(dev, file, args)?;
        Ok(0)
    }

    pub(crate) fn with_kick_syncs(
        args: &uapi::drm_aurora_kick,
        run: impl FnOnce(&[uapi::drm_aurora_sync], &[uapi::drm_aurora_sync]) -> Result,
    ) -> Result {
        const VALID_KICK_FLAGS: u64 =
            uapi::drm_aurora_kick_flags_DRM_AURORA_KICK_NO_QUERY_ACCESS as u64;
        if args.flags & !VALID_KICK_FLAGS != 0 {
            return Err(EINVAL);
        }
        let total = (args.in_sync_count as usize)
            .checked_add(args.out_sync_count as usize)
            .ok_or(EINVAL)?;
        if total > MAX_KICK_SYNCS {
            return Err(EINVAL);
        }

        let in_count = args.in_sync_count as usize;

        const STACK_SYNCS: usize = 8;
        if total == 0 {
            return run(&[], &[]);
        }
        if args.syncs_ptr == 0 {
            return Err(EINVAL);
        }
        let sz = core::mem::size_of::<uapi::drm_aurora_sync>();
        let total_bytes = total.checked_mul(sz).ok_or(EINVAL)?;
        let mut reader = UserSlice::new(
            kernel::uaccess::UserPtr::from_addr(args.syncs_ptr as usize),
            total_bytes,
        )
        .reader();

        if total <= STACK_SYNCS {
            // SAFETY: `drm_aurora_sync` is a plain-old-data UAPI struct.
            let mut stack_syncs: [uapi::drm_aurora_sync; STACK_SYNCS] =
                unsafe { core::mem::zeroed() };
            // SAFETY: `stack_syncs` is contiguous POD memory covering `total_bytes` (`total * sz`).
            let raw_bytes = unsafe {
                core::slice::from_raw_parts_mut(stack_syncs.as_mut_ptr().cast::<u8>(), total_bytes)
            };
            reader.read_slice(raw_bytes)?;
            return run(&stack_syncs[..in_count], &stack_syncs[in_count..total]);
        }

        // SAFETY: `drm_aurora_sync` is a plain-old-data UAPI struct with no implicit padding.
        let mut syncs: KVec<uapi::drm_aurora_sync> =
            KVec::from_elem(unsafe { core::mem::zeroed() }, total, GFP_KERNEL)?;
        // SAFETY: `syncs` is contiguous POD memory covering `total_bytes` (`total * sz`).
        let raw_bytes = unsafe {
            core::slice::from_raw_parts_mut(syncs.as_mut_ptr().cast::<u8>(), total_bytes)
        };
        reader.read_slice(raw_bytes)?;

        run(&syncs[..in_count], &syncs[in_count..])
    }
}

#[kernel::macros::kunit_tests(aurora_reclaim)]
mod tests {
    use super::*;
    use crate::fence::{StampSlot, TsDropNode};

    #[test]
    fn test_free_from_reaches_every_item() {
        // One byte from each: no item is out of reach, and none is asked once the target is met.
        let mut items = KVec::with_capacity(MAX_DEVICE_VMS as usize, GFP_KERNEL).unwrap();
        for i in 0..MAX_DEVICE_VMS {
            items.push(i, GFP_KERNEL).unwrap();
        }
        let mut asked = 0u64;
        let freed = free_from_oldest(
            &items,
            500,
            |&i| u64::from(i),
            |&i, want| {
                assert_eq!(want, 500 - u64::from(i));
                asked += 1;
                1
            },
        );
        assert_eq!((freed, asked), (500, 500));

        // Items with nothing to give do not end the walk; an item may free more than asked.
        let gives = [0u64, 3, 0, 9, 1];
        assert_eq!(free_from_oldest(&gives, 10, |_| 0, |give, _| *give), 12);
        assert_eq!(free_from_oldest(&gives, 100, |_| 0, |give, _| *give), 13);
        assert_eq!(free_from_oldest(&gives, 0, |_| 0, |_, _| 1), 0);
    }

    #[test]
    fn test_scan_leaves_retired_timestamps_to_the_worker() {
        let slot = Arc::pin_init(
            StampSlot::new_with_base(0, 0, core::ptr::null_mut()),
            GFP_KERNEL,
        )
        .unwrap();
        let retire = |n: usize| {
            for _ in 0..n {
                slot.defer_timestamps(TsDropNode::new(KVec::new()).unwrap());
            }
        };

        // Taking them frees none, adds to what is there, and leaves the slot empty.
        let mut retired = TsDropList::new();
        retire(3);
        slot.take_retired_timestamps(&mut retired);
        assert_eq!(retired.len(), 3);
        retire(2);
        slot.take_retired_timestamps(&mut retired);
        slot.take_retired_timestamps(&mut retired);
        assert_eq!(retired.len(), 5);

        let reaper = TsReaper::new().unwrap();
        reaper.defer(TsDropList::new());
        reaper.defer(retired);
        assert_eq!(reaper.flush(), 0);

        // Dropping the reaper is safe with mappings still queued.
        let mut retired = TsDropList::new();
        retire(1);
        slot.take_retired_timestamps(&mut retired);
        reaper.defer(retired);
        drop(reaper);
    }

    #[test]
    fn test_ts_reaper_bo_slot_reservation() -> Result {
        let reaper = TsReaper::new()?;
        let mut slots = KVec::with_capacity(crate::fence::REAPER_BO_SLOTS, GFP_KERNEL)?;
        for _ in 0..crate::fence::REAPER_BO_SLOTS {
            let slot = reaper.try_reserve_bo().ok_or(ENOSPC)?;
            slots.push(slot, GFP_KERNEL)?;
        }
        /* Capacity reached: further reservations fail without blocking or allocating. */
        assert!(reaper.try_reserve_bo().is_none());
        /* Dropping an unused slot immediately returns its reservation. */
        drop(slots.pop());
        let again = reaper.try_reserve_bo();
        assert!(again.is_some());
        drop(again);
        drop(slots);
        assert_eq!(reaper.flush(), 0);
        Ok(())
    }

    #[test]
    fn test_oldest_idle_vm_first_ordering() {
        // Out-of-order VMs (id, last_submit, bytes): must visit ascending by last_submit.
        let vms = [(1u32, 500u64, 10u64), (2, 100, 10), (3, 300, 10), (4, 200, 10)];
        let mut order = [0u32; 4];
        let mut n = 0usize;
        let freed = free_from_oldest(
            &vms,
            25,
            |&(_, ts, _)| ts,
            |&(id, _, sz), _| {
                order[n] = id;
                n += 1;
                sz
            },
        );
        assert_eq!(freed, 30);
        assert_eq!(n, 3);
        // Oldest three: id=2 (ts=100), id=4 (ts=200), id=3 (ts=300); id=1 (ts=500) untouched.
        assert_eq!(&order[..3], &[2, 4, 3]);
    }

    #[test]
    fn test_victim_selection_smallest_covering_before_largest() {
        const MIB: u64 = 1 << 20;
        let bos = [
            (true, 2048 * MIB, "2GiB"),
            (true, 64 * MIB, "64MiB"),
            (true, 8 * MIB, "8MiB"),
            (true, 1 * MIB, "1MiB"),
        ];

        // 4 MiB scan picks 8 MiB (smallest >= 4 MiB), NOT 2 GiB!
        assert_eq!(crate::vm::pick_victim_by_target(bos, 4 * MIB), Some("8MiB"));
        // Exact match 64 MiB picks 64 MiB.
        assert_eq!(crate::vm::pick_victim_by_target(bos, 64 * MIB), Some("64MiB"));
        // Target exceeding every single BO (4 GiB) falls back to largest (2 GiB).
        assert_eq!(crate::vm::pick_victim_by_target(bos, 4096 * MIB), Some("2GiB"));

        // Fresh mappings still take priority over stale (already-evicted) aliases.
        let mixed = [
            (false, 8 * MIB, "stale-8MiB"),
            (true, 64 * MIB, "fresh-64MiB"),
        ];
        assert_eq!(crate::vm::pick_victim_by_target(mixed, 4 * MIB), Some("fresh-64MiB"));
    }

    #[test]
    fn test_restore_backoff_suppresses_immediate_re_eviction() {
        let freq = 24_000_000u64; // 24 MHz Apple Silicon arch timer
        let idle_ticks = freq * crate::vm::IDLE_RECLAIM_MS / 1000;
        let backoff_ticks = freq * crate::vm::RESTORE_BACKOFF_MS / 1000;
        let submit_at = 10 * freq;

        // Never restored (last_restore == 0): eligible once 250 ms idle has passed.
        assert!(!crate::vm::idle_timers_elapsed(submit_at + idle_ticks - 1, freq, submit_at, 0));
        assert!(crate::vm::idle_timers_elapsed(submit_at + idle_ticks, freq, submit_at, 0));

        // Restored at t = submit_at: even after 250 ms (and 1999 ms), backoff suppresses eviction.
        let restore_at = submit_at;
        assert!(!crate::vm::idle_timers_elapsed(
            submit_at + idle_ticks,
            freq,
            submit_at,
            restore_at,
        ));
        assert!(!crate::vm::idle_timers_elapsed(
            restore_at + backoff_ticks - 1,
            freq,
            submit_at,
            restore_at,
        ));

        // Once the 2 s restore backoff expires, idle reclaim is allowed again.
        assert!(crate::vm::idle_timers_elapsed(
            restore_at + backoff_ticks,
            freq,
            submit_at,
            restore_at,
        ));
    }

    #[test]
    fn test_shrinker_swap_gating_and_scratch_priority() {
        const MIB: u64 = 1 << 20;
        let pg = PAGE_SIZE as u64;

        // Swapless count: includes DONTNEED/spare and idle SKSM scratch, excludes preserved BOs.
        assert_eq!(
            shrinker_count_pages(16, 64 * MIB, 10_000, false),
            16 + (64 * MIB) / pg
        );
        // With swap: includes preserved BOs too.
        assert_eq!(
            shrinker_count_pages(16, 64 * MIB, 10_000, true),
            16 + (64 * MIB) / pg + 10_000
        );

        // Swapless scan: preserved target is ALWAYS 0 (never evicts preserved BOs).
        assert_eq!(shrinker_preserved_target(128 * MIB, 0, 0, false, 1024 * MIB), 0);

        // With swap: newly kicked idle scratch covers the scan first without evicting
        // preserved BOs.
        assert_eq!(
            shrinker_preserved_target(64 * MIB, 16 * MIB, 64 * MIB, true, 1024 * MIB),
            0
        );
        // Partial purge + partial scratch leaves only the uncovered remainder for preserved BOs.
        assert_eq!(
            shrinker_preserved_target(128 * MIB, 16 * MIB, 48 * MIB, true, 1024 * MIB),
            64 * MIB
        );
        // Follow-up scan when scratch teardown is already pending (scratch_kicked == 0)
        // falls through to preserved BOs so reclaim does not stall.
        assert_eq!(
            shrinker_preserved_target(64 * MIB, 0, 0, true, 1024 * MIB),
            64 * MIB
        );
    }

    #[test]
    fn test_shrinker_trims_classic_pools_on_shortfall() {
        const TARGET: u64 = 256 * PAGE_SIZE as u64;
        let (mut classic, mut tier3, mut sksm) = (0, 0, 0);
        for spec in crate::chip::CHIPS.iter() {
            let trims = |freed| shrinker_trims_classic_pools(spec, freed, TARGET);

            // A scan that met its target never trims, on any chip.
            assert!(!trims(TARGET) && !trims(TARGET + 1));
            // One that fell short trims on Classic chips only.
            assert_eq!(trims(0), spec.is_classic());
            assert_eq!(trims(TARGET - 1), spec.is_classic());

            if spec.is_classic() {
                classic += 1;
            } else if spec.is_tier3() {
                tier3 += 1;
            } else {
                sksm += 1;
            }
        }
        assert!(classic != 0 && tier3 != 0 && sksm != 0);
    }

    #[test]
    fn test_vm_bind_dedup_unpopulated_bytes() {
        const MIB: u64 = 1 << 20;
        // Same BO mapped 3 times (id=1, 256 MiB), already-resident BO (id=2, 0),
        // partially CPU-faulted BO (id=3, 100 MiB missing): total = 356 MiB (no 3x overcount!).
        let batch = [
            (Some(1u32), 256 * MIB),
            (Some(1), 256 * MIB),
            (Some(2), 0),
            (None, 0),
            (Some(3), 100 * MIB),
            (Some(1), 256 * MIB),
        ];
        assert_eq!(
            dedup_unpopulated_sum(&batch, |&(id, _)| id, |&(_, m)| m),
            356 * MIB
        );
        assert_eq!(
            dedup_unpopulated_sum(&[(Some(2u32), 0), (Some(4), 0)], |&(id, _)| id, |&(_, m)| m),
            0
        );
    }

    #[test]
    fn test_idle_pool_warm_bytes_count_has_zero_side_effects() {
        struct MockGraph {
            warm: bool,
            done: bool,
            bytes: u64,
            shrunk: u32,
        }
        impl crate::fw::PooledGraph for MockGraph {
            fn warm(&self) -> bool { self.warm }
            fn warm_bytes(&self) -> u64 { if self.warm { self.bytes } else { 0 } }
            fn firmware_done(&self) -> bool { self.done }
            fn shrink(&mut self) {
                self.warm = false;
                self.shrunk += 1;
            }
        }
        const MIB: u64 = 1 << 20;
        let now = kernel::time::Instant::<kernel::time::Monotonic>::now();
        let mut pool = crate::fw::IdlePool::<MockGraph, 4>::new();
        pool.put(0, MockGraph { warm: true, done: true, bytes: 64 * MIB, shrunk: 0 }, now);
        pool.put(1, MockGraph { warm: true, done: false, bytes: 32 * MIB, shrunk: 0 }, now);
        pool.put(2, MockGraph { warm: true, done: true, bytes: 128 * MIB, shrunk: 0 }, now);
        pool.put(3, MockGraph { warm: false, done: true, bytes: 16 * MIB, shrunk: 0 }, now);

        // Slot 2 held -> only slot 0 (warm & firmware_done & unheld) counts: 64 MiB.
        assert_eq!(pool.warm_bytes(1 << 2), 64 * MIB);
        // Repeated counts have zero side effects (no graph is shrunk or mutated).
        assert_eq!(pool.warm_bytes(0), 192 * MIB);
        assert_eq!(pool.warm_bytes(0), 192 * MIB);
        assert_eq!(pool.warm(), 0b0111);
        let g0 = pool.take(0).unwrap();
        assert!(g0.warm);
        assert_eq!(g0.shrunk, 0);
    }
}
