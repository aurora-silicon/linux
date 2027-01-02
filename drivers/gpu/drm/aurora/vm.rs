// SPDX-License-Identifier: GPL-2.0-only

//! Per-VM virtual address space with single-lock, single-TLBI batched VM_BIND
//! and lockless atomic read-only status page updates.
//!

use core::mem::ManuallyDrop;
use core::sync::atomic::{AtomicBool, AtomicU32, AtomicU64, AtomicU8, Ordering};
use kernel::alloc::kvec::PushError;
use kernel::bindings;
use kernel::device::{Bound, Device};
use kernel::dma_fence::{Fence, RawDmaFence};
use kernel::drm::gem::{BaseObject, IntoGEMObject};
use kernel::prelude::*;
use kernel::rbtree::{RBTree, RBTreeNodeReservation};
use kernel::sync::aref::ARef;
use kernel::sync::{new_mutex, new_spinlock, Arc, Mutex, MutexGuard, SpinLock};
use kernel::time::{Delta, Instant, Monotonic};
use kernel::uapi;

use crate::abi::{put_u32, put_u64};
use crate::chip::{ChipSpec, PAGE_SIZE};
use crate::driver::AuroraDrmDevice;
use crate::fence::{EngineTime, FwTimes, StampSlot, TsReaper, TsVmap};
use crate::file::{FileQuota, QuotaClaim, QuotaKind};
use crate::fw::{
    ClassicCompPipe, ClassicRenderPipe, Firmware, FwObj, ProgressWatch,
    CL_R_FS_QSTATE_OFF, CL_R_FS_USER_STAMP_OFF, CL_R_TA_QSTATE_OFF, CL_R_TA_USER_STAMP_OFF,
    CL_USER_STAMP_OFF,
};
use crate::gem::{self, AuroraBo};
use crate::shim::{self, PinnedPages};
use crate::target::{target_arena_end, target_arena_start, VaArena};
use crate::uat::{
    encode_user_pte, PgTable, PtAllocNeed, PtPrealloc, Uat, CONST_SCRATCH, CONST_ZERO,
    PTE_GPU_CACHED_RW, PTE_GPU_FW_SHARED_RW, PTE_GPU_FW_USER_RW, PTE_GPU_SHARED_RO,
    PTE_GPU_SHARED_RW, PTE_NG,
};


mod bind;
mod classic_compute;
mod classic_render;
mod mappings;
mod residency;
mod tier3;
mod wn;
#[cfg(CONFIG_KUNIT = "y")]
mod kunit;

pub(crate) use self::classic_compute::{
    COMPUTE_LIST_BYTES, CLASSIC_SCS_UNITS, ClassicScsFw, ClassicScsRender, ClassicComputeLease,
    ComputeShare,
};
#[cfg(CONFIG_KUNIT = "y")]
pub(crate) use self::classic_compute::{
    classic_compute_client_ranges, classic_compute_scratch_ranges, classic_scs_render_ranges,
    pick_classic_compute_scratch, CLASSIC_SCS_UMA_BASE, classic_scs_pool_gva,
    classic_scs_ranges_with_sizes, classic_scs_ranges_with_ctx, classic_scs_ranges,
    classic_scs_pte, encode_classic_compute_uma_manager,
};
use self::classic_compute::{
    VmClassicComputeState, VmClassicScs, CLASSIC_SCS_RENDER_RECORDS_GVA, R_AUX_OFF,
};
#[cfg(CONFIG_KUNIT = "y")]
use self::classic_compute::{UMA_SEEDS, CLASSIC_SCS_RENDER_POOL_GVA};
pub(crate) use self::classic_render::{
    CLASSIC_RENDER_SLOTS, CLASSIC_RENDER_INITIAL_SLOTS, CLASSIC_TPC_BYTES,
    CLASSIC_TILEMAP_BYTES, PB_HEAP_BLOCK_BYTES, CLASSIC_CT_BYTES, CLASSIC_REINIT_IDLE,
    classic_render_client_ranges, ClassicRenderManagers, ClassicRenderPool,
    classic_render_drained, OpenPairStep, classic_uma_qword, ClassicRenderLock,
    VmClassicRenderState, CLASSIC_MAX_TA_RING_ENTRIES,
};
#[cfg(CONFIG_KUNIT = "y")]
pub(crate) use self::classic_render::{
    PB_HEAP_TIER1_BLOCKS, PB_HEAP_MAX_BLOCKS, PB_HEAP_BYTES, PB_HEAP_MAX_BYTES,
    PB_HEAP_EXT_RANGES, PB_HEAP_TIER_BLOCKS, classic_pb_target_tier, classic_pb_tier_eligible,
    classic_pb_ext_index,
    CLASSIC_CT_PTE, classic_gpu_only_pte, CLASSIC_PASS_SLOT_BYTES, classic_render_base_bytes,
    classic_render_pool_bytes, CLASSIC_RENDER_BASE_BYTES, CLASSIC_RENDER_POOL_BYTES,
    classic_render_target_slots, CLASSIC_RENDER_CLIENT_RANGES,
    CLASSIC_MAX_FS_RING_ENTRIES, prepare_unlocked, kick_lease, hold_idle_pair,
    classic_ready_inline, classic_uma_seed_qword, classic_recovery_scrub, classic_initbm,
    CLASSIC_SLOT_SPIN_ITERS, CLASSIC_SLOT_SETTLE_LIMIT_NS, ClassicSlotSettle,
    classic_slot_settle_step, classic_slot_gate,
};
use self::classic_render::{
    PB_HEAP_GVA, R_POOL_GVA, R_STATE_GVA, R_LIST_GVA, R_AUX_GVA, R_PB_PAGES_GVA,
    R_PASS_BASE_GVA, RenderPairClaim,
};
#[cfg(CONFIG_KUNIT = "y")]
pub(crate) use self::mappings::{
    MAX_FOOTPRINT_OBJECTS, coalesce_va_ranges, downgrade_cached_range,
};
pub(crate) use self::mappings::{
    ObjectSpans, VmMapping, Mappings, TlbiSpans, BindBreaks, downgrade_cached_range_spans,
};
use self::mappings::{
    BoCountNode, MapNode, SPARE_MAP_NODES, bind_prealloc_deficits, bind_retry_node_targets,
    reserve_bo_count_nodes, reserve_map_nodes,
    next_disjoint_run, reclaim_bind_batch_pt_noalloc, tlbi_bind_batch, unmap_ranges, MAX_TS_VMAPS,
    TsVmapCache,
};
#[cfg(CONFIG_KUNIT = "y")]
use self::mappings::{
    MAX_COALESCED_TLBI_RANGES, DISJOINT_RUN_UNORDERED_CAP, reclaim_bind_batch_pt, TsVmapEntry,
};
pub(crate) use self::residency::Residency;
#[cfg(CONFIG_KUNIT = "y")]
pub(crate) use self::residency::{
    idle_timers_elapsed, pick_victim_by_target, IDLE_RECLAIM_MS, RESTORE_BACKOFF_MS,
};
use self::tier3::VmTier3RenderScratch;
#[cfg(CONFIG_KUNIT = "y")]
pub(crate) use self::wn::SKSM_WN_COUNT;
pub(crate) use self::wn::{WnLease, WnTable};

const DEFAULT_KERNEL_HOLE_START: u64 = 0x70_0000_0000;

const DEFAULT_KERNEL_HOLE_END: u64 = 0x71_0000_0000;

const SKSM_COMPACT_RESV_START: u64 = 0x10_0200_0000;

const M5_COMP_RESV_START: u64 = 0x11_0400_0000;

const M5_COMP_RESV_END: u64 = 0x11_8400_0000;

const M5_REND_RESV_START: u64 = 0x12_0000_0000;

const M5_REND_RESV_END: u64 = 0x13_0000_0000;

pub(crate) const M5_CANONICAL_RESV_START: u64 = 0x80_0000_0000;

pub(crate) const M5_CANONICAL_RESV_END: u64 = 0x90_0000_0000;

const VALID_VM_PROT: u32 = uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_READ
    | uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_WRITE
    | uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_CACHED;

const MAX_CACHED_INTERNAL_RANGES: usize =
    1 + crate::v27_2_rt::RENDER_PASS_SLOTS + 1 + CLASSIC_SCS_UNITS + 1;

struct CachedInternalRanges {
    ranges: [(u64, u64); MAX_CACHED_INTERNAL_RANGES],
    len: usize,
    downgraded: bool,
}

impl CachedInternalRanges {
    const fn new() -> Self {
        Self {
            ranges: [(0, 0); MAX_CACHED_INTERNAL_RANGES],
            len: 0,
            downgraded: false,
        }
    }

    fn as_slice(&self) -> &[(u64, u64)] {
        &self.ranges[..self.len]
    }

    fn record(&mut self, va: u64, size: u64) {
        if size == 0 {
            return;
        }
        for entry in &mut self.ranges[..self.len] {
            if entry.0 == va {
                entry.1 = size;
                return;
            }
        }
        if self.len < MAX_CACHED_INTERNAL_RANGES {
            self.ranges[self.len] = (va, size);
            self.len += 1;
        } else {
            kernel::warn_on!(true);
        }
    }

    fn remove(&mut self, va: u64) {
        if let Some(i) = self.ranges[..self.len].iter().position(|r| r.0 == va) {
            self.len -= 1;
            self.ranges[i] = self.ranges[self.len];
            self.ranges[self.len] = (0, 0);
        }
    }

    fn downgrade_before_unbind(&mut self, pt: &mut PgTable, tlbi: impl FnOnce()) -> bool {
        if self.downgraded
            || !downgrade_cached_internal_ranges_for_drop(pt, self.as_slice())
        {
            return false;
        }
        let _ = pt.take_need_full_tlbi();
        shim::dsb_sy();
        self.downgraded = true;
        tlbi();
        true
    }

    fn restore_after_downgrade(&mut self, pt: &mut PgTable, tlbi: Option<impl FnOnce()>) -> bool {
        if !self.downgraded {
            return false;
        }
        let upgraded = upgrade_cached_internal_ranges(pt, self.as_slice());
        if upgraded {
            shim::dsb_sy();
            if let Some(tlbi) = tlbi {
                tlbi();
            }
        }
        upgraded
    }
}

struct VmInner {
    pt: ManuallyDrop<PgTable>,
    mappings: Mappings,
    binding: AsidBinding,
    binding_claim: Option<QuotaClaim>,
    cached_internal: CachedInternalRanges,
}

#[derive(Debug)]
pub(crate) struct AsidBinding {
    asid: u32,
    queues: u32,
}

impl AsidBinding {
    pub(crate) const fn new() -> Self {
        Self { asid: 0, queues: 0 }
    }

    #[inline]
    pub(crate) const fn asid(&self) -> u32 {
        self.asid
    }

    pub(crate) fn attach(&mut self, bind: impl FnOnce() -> Result<u32>) -> Result<u32> {
        if self.asid == 0 {
            self.asid = bind()?;
        }
        self.queues += 1;
        Ok(self.asid)
    }

    pub(crate) fn detach(&mut self, pinned: bool, unbind: impl FnOnce(u32) -> bool) -> Option<u32> {
        self.queues = self.queues.saturating_sub(1);
        self.release(pinned, unbind)
    }

    /// Give the ASID back unless a queue or `pinned` still holds it.
    pub(crate) fn release(
        &mut self, pinned: bool, unbind: impl FnOnce(u32) -> bool,
    ) -> Option<u32> {
        if self.queues != 0 || pinned || self.asid == 0 || !unbind(self.asid) {
            return None;
        }
        Some(core::mem::replace(&mut self.asid, 0))
    }
}

/// What to do with a Tier 3 VM whose last queue has closed.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum ParkVerdict {
    /// Firmware is done with the VM: free everything.
    Release,
    /// Firmware may still use the VM: hold it and look again later.
    Keep,
    /// Firmware failed and can no longer say when it is done: `Vm`'s drop keeps the ASID, page
    /// tables and internal pools for good.
    Abandon,
}

impl ParkVerdict {
    /// `quarantined`: a wait for this VM has expired. A failed firmware also clears its slots, so
    /// `idle` proves nothing about such a VM then.
    pub(crate) const fn new(
        halted: bool, idle: bool, quarantined: bool, healthy: bool, shutting_down: bool,
    ) -> Self {
        if halted || (idle && (healthy || !quarantined)) {
            Self::Release
        } else if healthy || shutting_down {
            Self::Keep
        } else {
            Self::Abandon
        }
    }
}

/// A VM as [`ParkedVms`] sees it.
pub(crate) trait Parkable {
    /// While set, the VM keeps its ASID after its last queue and when it is dropped.
    fn set_quarantined(&self, on: bool);
    /// Give the ASID and its quota claim back unless a queue holds them again.
    fn release_binding(&self);
}

/// VMs that lost their last queue while firmware could still use them. Each keeps its ASID, page
/// tables, pools and quota claims until firmware is done with it.
///
/// The list has room for every ASID from the start: the event worker takes its lock and also
/// answers firmware recovery, so nothing may wait for memory under it.
///
/// The quarantine flag of a VM without queues changes only under `list`, together with its
/// place in there.
#[pin_data]
pub(crate) struct ParkedVms<T: Parkable> {
    #[pin]
    list: Mutex<KVec<Arc<T>>>,
    len: AtomicU32,
}

impl<T: Parkable> ParkedVms<T> {
    /// `list` is empty, with room for `MAX_ASIDS` VMs.
    pub(crate) fn new(list: KVec<Arc<T>>) -> impl PinInit<Self> {
        pin_init!(Self { list <- new_mutex!(list), len: AtomicU32::new(0) })
    }

    /// Lockless.
    #[inline]
    pub(crate) fn is_empty(&self) -> bool {
        self.len.load(Ordering::Relaxed) == 0
    }

    /// Apply `verdict` to `vm`, whose last queue is closing. Returns whether it is parked.
    pub(crate) fn settle(&self, vm: &Arc<T>, verdict: impl FnOnce(&T) -> ParkVerdict) -> bool {
        let mut list = self.list.lock();
        let verdict = verdict(vm);
        vm.set_quarantined(verdict != ParkVerdict::Release);
        let at = list.iter().position(|v| Arc::ptr_eq(v, vm));
        let left = match (verdict, at) {
            (ParkVerdict::Keep, None) => {
                /* Fails only without room. Then the VM stays quarantined, and its drop leaks it. */
                let _ = list.push_within_capacity(vm.clone());
                None
            }
            (ParkVerdict::Keep, Some(_)) | (_, None) => None,
            (_, Some(i)) => Some(list.swap_remove(i)),
        };
        self.len.store(list.len() as u32, Ordering::Relaxed);
        drop(list);
        drop(left);
        verdict == ParkVerdict::Keep
    }

    /// Let go of every parked VM that `verdict` does not keep. May drop the last reference to it.
    pub(crate) fn reclaim(&self, verdict: impl Fn(&T) -> ParkVerdict) {
        let mut next = 0;
        loop {
            let (vm, verdict) = {
                let mut list = self.list.lock();
                let Some(v) = list.get(next).map(|vm| verdict(vm)) else { return };
                if v == ParkVerdict::Keep {
                    next += 1;
                    continue;
                }
                let vm = list.swap_remove(next);
                if v == ParkVerdict::Release {
                    vm.set_quarantined(false);
                }
                self.len.store(list.len() as u32, Ordering::Relaxed);
                (vm, v)
            };
            if verdict == ParkVerdict::Release {
                vm.release_binding();
            }
            drop(vm);
        }
    }
}

impl Parkable for Vm {
    fn set_quarantined(&self, on: bool) {
        self.quarantined.store(on, Ordering::Release);
    }

    fn release_binding(&self) {
        self.drop_binding(false);
    }
}

/// Count one queue of a VM out of `active`, and run `last` if no other is left. `quarantine`: a
/// wait for its work expired.
fn count_queue_out(
    active: &AtomicU32,
    quarantined: &AtomicBool,
    quarantine: bool,
    last: impl FnOnce(),
) {
    if quarantine {
        quarantined.store(true, Ordering::Release);
    }
    if active.fetch_sub(1, Ordering::AcqRel) == 1 {
        last();
    }
}

/// A queue under construction. If that fails after the VM's other queues have closed, dropping
/// this closes the VM's last queue and may wait for firmware, as `Queue`'s drop does.
pub(crate) struct QueueAttach(Option<(Arc<Vm>, Arc<Firmware>)>);

impl QueueAttach {
    pub(crate) fn new(
        vm: Arc<Vm>,
        fw: Arc<Firmware>,
        witnessed: u64,
        names: u64,
    ) -> Result<Self> {
        vm.attach_queue(witnessed, names)?;
        Ok(Self(Some((vm, fw))))
    }

    pub(crate) fn keep(mut self) {
        self.0 = None;
    }
}

impl Drop for QueueAttach {
    fn drop(&mut self) {
        if let Some((vm, fw)) = self.0.take() {
            Vm::note_queue_detached(&vm, &fw, false);
        }
    }
}

static NEXT_VM_UID: AtomicU64 = AtomicU64::new(1);

/// Pages charged to the client whose VM they are for ([`Vm::charge_grown`]).
struct GrownPages {
    mem: PinnedPages,
    _charge: gem::MemReservation,
}

impl core::ops::Deref for GrownPages {
    type Target = PinnedPages;
    fn deref(&self) -> &PinnedPages { &self.mem }
}

#[pin_data(PinnedDrop)]
pub(crate) struct Vm {
    pub(crate) id: u32,
    uid: u64,
    asid: AtomicU32,
    asid_generation: AtomicU8,
    binding_generation: AtomicU8,
    pub(crate) kernel_start: u64,
    pub(crate) kernel_end: u64,
    raw_dev: *mut bindings::device,
    spec: &'static ChipSpec,
    uat: Arc<Uat>,
    quota: Arc<FileQuota>,
    scratch_page_cpu: *mut u8,
    scratch_page_dma: u64,
    pub(crate) status_bo: ARef<AuroraBo>,
    pub(crate) status_mmap_offset: u64,
    status_vmap: kernel::drm::gem::shmem::VMapOwned<gem::AuroraGemData, PAGE_SIZE>,
    _reservation: gem::MemReservation,
    _vm_claim: QuotaClaim,
    owner_file: *mut bindings::drm_file,
    active_queues: AtomicU32,
    residency: Residency,
    last_submit: AtomicU64,
    last_restore: AtomicU64,
    ledger: Arc<gem::Ledger>,
    file_mem: Arc<gem::FileMem>,
    quarantined: AtomicBool,
    asid_fence: AtomicU64,
    user_released: AtomicBool,
    #[pin]
    sksm_wn: SpinLock<WnTable>,
    #[pin]
    ts_vmaps: Mutex<TsVmapCache<Arc<TsVmap>>>,
    /// Monotonic counter bumped whenever user mappings or their backing residency change, so
    /// a `lookup_ts_vmap_at_va` cache miss never inserts a stale VA entry after dropping `inner`.
    ts_vmaps_gen: AtomicU64,
    /// True while any BO has >= 2 live mappings in this VM, any `single_page` mapping exists, or
    /// the alias tracker fell back fail-closed. When false, VA overlap is identical to BO overlap
    /// and `fill_attachment_objects()` skips `Vm::inner` and RBTree walks.
    alias_active: AtomicBool,
    /// Monotonically bumped whenever a new BO alias, `single_page` mapping, or previously-unmapped
    /// BO remap occurs (or when mappings are evicted), so live renders spanning an alias
    /// transition fail closed.
    alias_epoch: AtomicU64,
    classic_render_mapped_pair: AtomicU32,
    has_classic_render_ts: AtomicBool,
    #[pin]
    target_window: Mutex<VaArena>,
    #[pin]
    tier3_comp_preempt: Mutex<Option<(u64, PinnedPages)>>,
    tier3_comp_preempt_mapped: AtomicBool,
    #[pin]
    classic_compute_state: Mutex<Option<KBox<VmClassicComputeState>>>,
    classic_compute_mapped: AtomicBool,
    #[pin]
    classic_compute_share: Mutex<ComputeShare<Arc<ClassicComputeLease>, QuotaClaim>>,
    #[pin]
    tier3_render_scratch: Mutex<Option<VmTier3RenderScratch>>,
    tier3_render_epoch: AtomicU64,
    tier3_render_mapped_slots: AtomicU8,
    #[pin]
    classic_scs: Mutex<Option<KBox<VmClassicScs>>>,
    classic_scs_seeds: AtomicU32,
    #[pin]
    classic_scs_render: Mutex<Option<KBox<ClassicScsRender>>>,
    classic_scs_render_seeds: AtomicU32,
    classic_scs_render_param: AtomicU32,
    #[pin]
    pub(crate) classic_render_pipe: Mutex<Option<VmClassicRenderState>>,
    classic_render_preparing: AtomicBool,
    #[pin]
    classic_render_prep: Mutex<()>,
    #[pin]
    classic_render_claim: Mutex<RenderPairClaim>,
    #[pin]
    inner: Mutex<VmInner>,
}

// SAFETY: `Vm` synchronizes page tables via per-VM `Mutex` and status page via volatile atomics.
unsafe impl Send for Vm {}

// SAFETY: All interior state is synchronized.
unsafe impl Sync for Vm {}

#[inline]
pub(crate) const fn should_evict_abandoned_vm(
    is_classic: bool, user_released: bool, quarantined: bool, active_queues: u32,
) -> bool {
    !is_classic && user_released && quarantined && active_queues == 0
}

impl Vm {
    #[allow(clippy::too_many_arguments)]
    pub(crate) fn new(
        ddev: &AuroraDrmDevice, raw_dev: *mut bindings::device,
        owner_file: *mut bindings::drm_file, spec: &'static ChipSpec, uat: Arc<Uat>,
        quota: Arc<FileQuota>, vm_claim: QuotaClaim, ledger: &Arc<gem::Ledger>,
        file_mem: &Arc<gem::FileMem>, id: u32, req_kstart: u64, req_kend: u64,
    ) -> Result<Arc<Self>> {
        let mask = (PAGE_SIZE as u64) - 1;
        let (kstart, kend) = if req_kstart == 0 && req_kend == 0 {
            if DEFAULT_KERNEL_HOLE_END <= spec.vm_end
                && DEFAULT_KERNEL_HOLE_START >= spec.vm_start
                && (DEFAULT_KERNEL_HOLE_END - DEFAULT_KERNEL_HOLE_START) >= spec.vm_kernel_min_size
            {
                (DEFAULT_KERNEL_HOLE_START, DEFAULT_KERNEL_HOLE_END)
            } else {
                let ks = spec.vm_end.saturating_sub(spec.vm_kernel_min_size) & !mask;
                (ks, spec.vm_end & !mask)
            }
        } else {
            if (req_kstart & mask) != 0
                || (req_kend & mask) != 0
                || req_kend <= req_kstart
                || req_kstart < spec.vm_start
                || req_kend > spec.vm_end
                || (req_kend - req_kstart) < spec.vm_kernel_min_size
            {
                return Err(EINVAL);
            }
            (req_kstart, req_kend)
        };

        /* Scratch page + root L1 page table; `status_bo` carries its own reservation. */
        let reservation =
            gem::MemReservation::user_pinned(ledger, (2 * PAGE_SIZE) as u64, file_mem)?;

        let status_bo = gem::create_internal_bo(ddev, PAGE_SIZE, true, ledger, file_mem)?;
        let status_mmap_offset = status_bo.create_mmap_offset()?;
        let status_vmap = status_bo.owned_vmap::<PAGE_SIZE>()?;

        let ptr = status_vmap.addr.cast::<uapi::drm_aurora_vm_status_page>();
        // SAFETY: `status_vmap` is a 16 KiB pinned mapping owned by `Vm`.
        unsafe {
            core::ptr::write_bytes(ptr.cast::<u8>(), 0, PAGE_SIZE);
            core::ptr::write_volatile(&raw mut (*ptr).deferred_ok, 1);
            core::ptr::write_volatile(
                &raw mut (*ptr).status,
                uapi::drm_aurora_vm_status_code_DRM_AURORA_VM_STATUS_OK,
            );
        }

        let ts_vmaps = TsVmapCache::new_preallocated()?;
        let mappings = Mappings::with_spare_capacity(SPARE_MAP_NODES, GFP_KERNEL_ACCOUNT)?;

        let (scratch_page_cpu, scratch_page_dma) = shim::pt_alloc(raw_dev).ok_or(ENOMEM)?;
        shim::clean_range(scratch_page_cpu, PAGE_SIZE);
        let pt = match PgTable::new_user_with_l1(raw_dev, spec.uat_l1_entries()) {
            Ok(mut pt) => {
                pt.native_gpu = spec.has_flag(crate::chip::CHIP_F_NATIVE_GPU_PERMS);
                pt
            }
            Err(e) => {
                shim::dma_free(raw_dev, PAGE_SIZE, scratch_page_cpu, scratch_page_dma);
                return Err(e);
            }
        };

        let uid = NEXT_VM_UID.fetch_add(1, Ordering::Relaxed);
        let vm = match Arc::pin_init(
            pin_init!(Self {
                id,
                uid,
                asid: AtomicU32::new(0),
                asid_generation: AtomicU8::new(0),
                binding_generation: AtomicU8::new(0),
                kernel_start: kstart,
                kernel_end: kend,
                raw_dev,
                spec,
                uat,
                quota,
                scratch_page_cpu,
                scratch_page_dma,
                status_bo,
                status_mmap_offset,
                status_vmap,
                _reservation: reservation,
                _vm_claim: vm_claim,
                owner_file,
                active_queues: AtomicU32::new(0),
                residency: Residency::new(),
                last_submit: AtomicU64::new(0),
                last_restore: AtomicU64::new(0),
                ledger: ledger.clone(),
                file_mem: file_mem.clone(),
                quarantined: AtomicBool::new(false),
                asid_fence: AtomicU64::new(0),
                user_released: AtomicBool::new(false),
                sksm_wn <- new_spinlock!(WnTable::new()),
                ts_vmaps <- new_mutex!(ts_vmaps),
                ts_vmaps_gen: AtomicU64::new(0),
                alias_active: AtomicBool::new(false),
                alias_epoch: AtomicU64::new(0),
                classic_render_mapped_pair: AtomicU32::new(u32::MAX),
                has_classic_render_ts: AtomicBool::new(false),
                target_window <- new_mutex!(VaArena::new(
                    target_arena_start(true, spec.is_g17p_silicon()),
                    target_arena_end(true, spec.is_g17p_silicon()),
                )),
                tier3_comp_preempt <- new_mutex!(None),
                tier3_comp_preempt_mapped: AtomicBool::new(false),
                classic_compute_state <- new_mutex!(None),
                classic_compute_mapped: AtomicBool::new(false),
                classic_compute_share <- new_mutex!(ComputeShare::new()),
                tier3_render_scratch <- new_mutex!(None),
                tier3_render_epoch: AtomicU64::new(u64::MAX),
                tier3_render_mapped_slots: AtomicU8::new(0),
                classic_scs <- new_mutex!(None),
                classic_scs_seeds: AtomicU32::new(0),
                classic_scs_render <- new_mutex!(None),
                classic_scs_render_seeds: AtomicU32::new(0),
                classic_scs_render_param: AtomicU32::new(u32::MAX),
                classic_render_pipe <- new_mutex!(None),
                classic_render_preparing: AtomicBool::new(false),
                classic_render_prep <- new_mutex!(()),
                classic_render_claim <- new_mutex!(RenderPairClaim {
                    leased: false,
                    kept: None,
                }),
                inner <- new_mutex!(VmInner {
                    pt: ManuallyDrop::new(pt),
                    mappings,
                    binding: AsidBinding::new(),
                    binding_claim: None,
                    cached_internal: CachedInternalRanges::new(),
                }),
            }),
            GFP_KERNEL,
        ) {
            Ok(vm) => vm,
            Err(e) => {
                shim::dma_free(raw_dev, PAGE_SIZE, scratch_page_cpu, scratch_page_dma);
                return Err(e);
            }
        };
        vm.uat.note_vm_created();
        crate::shim::vma_allow(vm.status_bo.as_raw(), owner_file)?;
        Ok(vm)
    }

    pub(crate) fn alloc_window_va(&self, bytes: u64, align: u64) -> Result<u64> {
        self.target_window.lock().alloc(bytes, align)
    }

    pub(crate) fn free_window_va(&self, gva: u64) {
        self.target_window.lock().free(gva);
    }

    pub(crate) fn window_bytes(&self) -> u64 {
        self.target_window.lock().bytes()
    }

    pub(crate) fn window_free(&self) -> u64 {
        self.target_window.lock().largest_free()
    }

    /// Unique monotonic identifier of this VM (never wraps).
    #[inline]
    pub(crate) fn uid(&self) -> u64 {
        self.uid
    }

    /// Arch-timer tick of this VM's most recent GPU submission (0 if never submitted).
    #[inline]
    pub(crate) fn last_submit(&self) -> u64 {
        self.last_submit.load(Ordering::Relaxed)
    }

    /// The ASID this VM's work runs under: stable while a queue is attached (`attach_queue`).
    #[inline]
    pub(crate) fn asid(&self) -> u32 {
        self.asid.load(Ordering::Acquire)
    }

    #[inline]
    pub(crate) fn asid_generation(&self) -> u8 {
        self.asid_generation.load(Ordering::Acquire)
    }

    #[inline]
    pub(crate) fn binding_generation(&self) -> u8 {
        self.binding_generation.load(Ordering::Acquire)
    }

    #[inline]
    pub(crate) fn mark_binding_published(&self) {
        self.uat.mark_binding_published(self.asid());
    }

    #[inline]
    fn tlbi_bound(&self, asid: u32) {
        if asid != 0 {
            self.uat.tlbi_asid(asid);
        }
    }

    #[inline]
    fn tlbi_range_or_dsb(&self, asid: u32, va: u64, size: u64) {
        if asid != 0 {
            self.uat.tlbi_range(asid, va, size);
        } else {
            shim::dsb_sy();
        }
    }

    pub(crate) fn attach_queue(&self, witnessed: u64, names: u64) -> Result {
        let mut g = self.inner.lock();
        let VmInner {
            pt,
            binding,
            binding_claim,
            cached_internal,
            ..
        } = &mut *g;
        let mut generation = None;
        let asid = binding.attach(|| {
            let claim = self.quota.claim(QuotaKind::Vm)?;
            let _ = cached_internal.restore_after_downgrade(pt, None::<fn()>);
            let (asid, asid_generation, binding_generation) =
                self.uat.alloc_asid(pt.l1_dma, witnessed, names, self.uid)?;
            cached_internal.downgraded = false;
            *binding_claim = Some(claim);
            generation = Some((asid_generation, binding_generation));
            Ok(asid)
        })?;
        if cached_internal.downgraded {
            let _ = cached_internal.restore_after_downgrade(pt, Some(|| self.uat.tlbi_asid(asid)));
            cached_internal.downgraded = false;
        }
        if let Some((asid_generation, binding_generation)) = generation {
            self.asid_generation.store(asid_generation, Ordering::Release);
            self.binding_generation.store(binding_generation, Ordering::Release);
        }
        pt.live_asid = asid as u8;
        self.asid.store(asid, Ordering::Release);
        self.active_queues.fetch_add(1, Ordering::AcqRel);
        Ok(())
    }

    fn detach_binding(&self) {
        self.drop_binding(true);
    }

    fn drop_binding(&self, queue_closed: bool) {
        let claim = {
            let mut g = self.inner.lock();
            let VmInner {
                pt,
                binding,
                binding_claim,
                cached_internal,
                ..
            } = &mut *g;
            let pinned = self.quarantined.load(Ordering::Acquire);
            let fence = self.asid_fence.load(Ordering::Acquire);
            let unbind = |asid| {
                let _ = cached_internal.downgrade_before_unbind(pt, || self.uat.tlbi_asid(asid));
                self.uat.free_asid(asid, fence)
            };
            let freed = if queue_closed {
                binding.detach(pinned, unbind)
            } else {
                binding.release(pinned, unbind)
            };
            if freed.is_none() {
                return;
            }
            pt.live_asid = 0;
            self.asid.store(0, Ordering::Release);
            binding_claim.take()
        };
        drop(claim);
    }

    /// A queue of `vm` is gone. On Tier 3 the last one waits for firmware to finish with the VM.
    pub(crate) fn note_queue_detached(vm: &Arc<Vm>, fw: &Firmware, quarantine_vm: bool) {
        count_queue_out(&vm.active_queues, &vm.quarantined, quarantine_vm, || {
            if vm.spec.is_tier3() {
                fw.settle_tier3_vm(vm);
            }
            Self::release_classic_render(vm);
            vm.evict_if_abandoned();
        });
        vm.detach_binding();
    }

    pub(crate) fn note_asid_fence(&self, fence: u64) {
        self.asid_fence.fetch_max(fence, Ordering::AcqRel);
    }

    pub(crate) fn is_quarantined(&self) -> bool {
        self.quarantined.load(Ordering::Acquire)
    }

    pub(crate) fn note_quarantine(&self) {
        self.quarantined.store(true, Ordering::Release);
    }

    pub(crate) fn note_user_released(vm: &Arc<Vm>) {
        vm.user_released.store(true, Ordering::Release);
        vm.evict_if_abandoned();
    }

    fn evict_if_abandoned(&self) {
        if should_evict_abandoned_vm(
            self.spec.is_classic_or_tier3(),
            self.user_released.load(Ordering::Acquire),
            self.quarantined.load(Ordering::Acquire),
            self.active_queues.load(Ordering::Acquire),
        ) {
            self.evict_user_mappings_to_scratch();
        }
    }

    fn zero_internal(mem: &PinnedPages, len: usize) -> Result {
        mem.zero(0, len)
    }

    /// Map each of `ranges` to its `pages`, range `i` with the leaf attributes `pte(i)`.
    fn map_ranges(
        pt: &mut PgTable, ranges: &[(u64, u64)], pages: &[&[u64]], pte: fn(usize) -> u64,
    ) -> Result {
        for (i, (&range, p)) in ranges.iter().zip(pages.iter()).enumerate() {
            Self::map_within_attr(pt, range, range.0, p, pte(i))?;
        }
        Ok(())
    }

    fn map_internal_ranges(
        &self, ranges: &[(u64, u64)], pages: &[&[u64]], pte: fn(usize) -> u64,
    ) -> Result {
        let map_res: Result<u32> = (|| {
            let mut g = self.inner.lock();
            Self::map_ranges(&mut g.pt, ranges, pages, pte)?;
            Ok(g.binding.asid())
        })();
        match map_res {
            Ok(asid) => {
                self.tlbi_bound(asid);
                Ok(())
            }
            Err(e) => {
                self.unmap_internal_ranges(ranges);
                Err(e)
            }
        }
    }

    pub(crate) fn map_internal_pages_with_prot(
        &self, gva: u64, pages: &[u64], attrs: u64,
    ) -> Result {
        self.map_internal_batch(&[(gva, pages, attrs)])
    }

    /// Map multiple internal driver VA ranges into this VM under one page-table
    /// lock and one coalesced ASID TLBI, preallocating page tables outside `Vm::inner`.
    /// All-or-nothing: any partial prefix is unmapped before releasing the lock if an entry fails.
    pub(crate) fn map_internal_batch(&self, entries: &[(u64, &[u64], u64)]) -> Result {
        if entries.is_empty() {
            return Ok(());
        }
        let mut pt_prealloc = PtPrealloc::new(self.raw_dev, true, true);
        let mut attempt = 0u32;
        let (res, mut freed_l3, asid) = loop {
            let mut need_pt = PtAllocNeed::default();
            let mut need_alloc = false;
            let outcome = {
                let mut g = self.inner.lock();
                let mut seen_l1 = 0u64;
                let mut inspect_res = Ok(());
                for &(gva, pages, _) in entries {
                    let Some(size) = (pages.len() as u64).checked_mul(PAGE_SIZE as u64) else {
                        inspect_res = Err(EINVAL);
                        break;
                    };
                    if size == 0 {
                        inspect_res = Err(EINVAL);
                        break;
                    }
                    g.pt.inspect_reclaim(gva, size, &mut need_pt);
                    if let Err(e) =
                        g.pt.inspect_prepare(gva, size, true, &mut seen_l1, &mut need_pt)
                    {
                        inspect_res = Err(e);
                        break;
                    }
                }
                if let Err(e) = inspect_res {
                    Some((Err(e), KVec::new(), g.binding.asid()))
                } else {
                    need_pt.freed_pt = need_pt.freed_pt.saturating_add(need_pt.pages);
                    let (_, _, need_pre_pages) = bind_prealloc_deficits(
                        attempt,
                        0,
                        0,
                        0,
                        0,
                        need_pt.pages,
                        g.pt.spare_pages(),
                    );
                    let have_freed_cap = g
                        .pt
                        .freed_pt_capacity()
                        .max(pt_prealloc.freed_pt_capacity());
                    if pt_prealloc.pages_len() < need_pre_pages
                        || pt_prealloc.l2_indices_len() < need_pt.l2_indices
                        || have_freed_cap < need_pt.freed_pt
                    {
                        need_pt.pages = need_pre_pages;
                        need_alloc = true;
                        None
                    } else {
                        g.pt.attach_freed_pt_buf(&mut pt_prealloc.freed_pt);
                        let mut res = Ok(());
                        let mut mapped = 0usize;
                        for &(gva, pages, attrs) in entries {
                            if let Err(e) =
                                g.pt.map_fw_pages_from(gva, pages, attrs, &mut pt_prealloc)
                            {
                                let mut unmapped = false;
                                for &(u_gva, u_pages, _) in &entries[..mapped] {
                                    let size = (u_pages.len() as u64) * (PAGE_SIZE as u64);
                                    if size != 0 {
                                        let cleared = g.pt.clear_range(u_gva, size);
                                        let _ = g.pt.reclaim_empty_noalloc(u_gva, size);
                                        if cleared != 0 {
                                            unmapped = true;
                                        }
                                    }
                                }
                                if unmapped {
                                    shim::dsb_sy();
                                }
                                res = Err(e);
                                break;
                            }
                            mapped += 1;
                        }
                        g.pt.absorb_prealloc_spare(&mut pt_prealloc);
                        Some((res, g.pt.take_freed_pt(), g.binding.asid()))
                    }
                }
            };
            if let Some(done) = outcome {
                break done;
            }
            if !need_alloc {
                break (Err(ENOMEM), KVec::new(), 0);
            }
            if shim::cond_resched_or_fatal() {
                break (Err(EINTR), KVec::new(), 0);
            }
            pt_prealloc.reserve(need_pt)?;
            attempt = attempt.saturating_add(1);
        };
        self.tlbi_bound(asid);
        self.free_reclaimed_l3(&mut freed_l3);
        drop(pt_prealloc);
        res
    }

    /// Charge an object of this VM whose size its client's commands choose, before it is
    /// allocated. ENOMEM refuses it.
    pub(crate) fn charge_grown(&self, bytes: u64) -> Result<gem::MemReservation> {
        gem::MemReservation::grown(&self.ledger, bytes, &self.file_mem, shim::mem_headroom)
    }

    /// As [`Self::charge_grown`], running shortfall reclaim and rechecking once on headroom
    /// shortfall before refusing with `ENOMEM`. Must be called outside `self.inner`.
    pub(crate) fn charge_grown_with_reclaim(
        &self,
        ddev: &AuroraDrmDevice<kernel::drm::Registered>,
        bytes: u64,
    ) -> Result<gem::MemReservation> {
        gem::MemReservation::grown_with_reclaim(
            &self.ledger,
            bytes,
            &self.file_mem,
            shim::mem_headroom,
            |adm| {
                ddev.registration_data_with(|reg| {
                    reg.idle.reclaim_shortfall(reg, Some(self.uid), adm);
                });
            },
        )
    }

    fn grown_pages(&self, bytes: usize) -> Result<GrownPages> {
        let charge = self.charge_grown(bytes as u64)?;
        Ok(GrownPages { mem: PinnedPages::new(self.raw_dev, bytes)?, _charge: charge })
    }

    pub(crate) fn map_internal_pages(&self, gva: u64, pages: &[u64]) -> Result {
        self.map_internal_pages_with_prot(gva, pages, PTE_GPU_SHARED_RW)
    }

    /// Map GPU-only internal backing with full GPU L2 + SLC write-back caching (`PTE_ATTR_CACHED`).
    /// Must only be used for pages that neither the CPU nor ASC firmware access while mapped.
    pub(crate) fn map_internal_cached_pages(&self, gva: u64, pages: &[u64]) -> Result {
        self.map_internal_pages_with_prot(gva, pages, PTE_GPU_CACHED_RW)
    }

    /// Map a contiguous SKSM USC pool backing split at `table_bytes` (page-aligned):
    /// `[0, table_bytes)` stays uncached (`PTE_GPU_SHARED_RW`, CPU-seeded tables) while
    /// `[table_bytes, len)` maps GPU L2 + SLC write-back cached (`PTE_GPU_CACHED_RW`, GPU-only
    /// USC scratch and RT traversal blocks), under one VM page-table lock and one ASID TLBI.
    pub(crate) fn map_internal_split_pool_pages(
        &self,
        gva: u64,
        pages: &[u64],
        table_bytes: usize,
    ) -> Result {
        if table_bytes % PAGE_SIZE != 0 {
            return Err(EINVAL);
        }
        let split = table_bytes / PAGE_SIZE;
        if split > pages.len() {
            return Err(EINVAL);
        }
        let (tables, blocks) = pages.split_at(split);
        match (tables.is_empty(), blocks.is_empty()) {
            (false, false) => self.map_internal_batch(&[
                (gva, tables, PTE_GPU_SHARED_RW),
                (gva + table_bytes as u64, blocks, PTE_GPU_CACHED_RW),
            ]),
            (false, true) => self.map_internal_pages(gva, tables),
            (true, false) => self.map_internal_cached_pages(gva, blocks),
            (true, true) => Ok(()),
        }
    }

    pub(crate) fn map_internal_ro_pages(&self, gva: u64, pages: &[u64]) -> Result {
        self.map_internal_pages_with_prot(gva, pages, PTE_GPU_SHARED_RO)
    }

    pub(crate) fn map_internal_fw_pages(&self, gva: u64, pages: &[u64]) -> Result {
        self.map_internal_pages_with_prot(gva, pages, PTE_GPU_FW_SHARED_RW | PTE_NG)
    }

    pub(super) fn record_cached_internal_ranges(&self, ranges: &[(u64, u64)]) {
        let mut g = self.inner.lock();
        for &(va, size) in ranges {
            g.cached_internal.record(va, size);
        }
    }

    /// Unmap internal driver VA ranges from this VM with one coalesced ASID TLBI
    /// and reclaim emptied L3 tables strictly after invalidation.
    pub(crate) fn unmap_internal_ranges(&self, ranges: &[(u64, u64)]) {
        let mut removed = false;
        let mut freed_l3 = unmap_ranges(&self.uat, ranges, |step| {
            let mut g = self.inner.lock();
            if !removed {
                for &(va, _) in ranges {
                    g.cached_internal.remove(va);
                }
                removed = true;
            }
            step(&mut g.pt);
            g.binding.asid()
        });
        self.free_reclaimed_l3(&mut freed_l3);
    }

    fn map_within_attr(
        pt: &mut PgTable, (r_va, r_size): (u64, u64), va: u64, pages: &[u64], attr: u64,
    ) -> Result {
        let span = (pages.len() as u64).checked_mul(PAGE_SIZE as u64).ok_or(EINVAL)?;
        let end = va.checked_add(span).ok_or(EINVAL)?;
        if va < r_va || end > r_va.saturating_add(r_size) {
            return Err(EINVAL);
        }
        pt.map_fw_pages(va, pages, attr)
    }

    fn map_within(pt: &mut PgTable, range: (u64, u64), va: u64, pages: &[u64]) -> Result {
        Self::map_within_attr(pt, range, va, pages, PTE_GPU_SHARED_RW)
    }

    #[inline]
    pub(crate) fn status_page_ptr(&self) -> *mut uapi::drm_aurora_vm_status_page {
        self.status_vmap
            .addr
            .cast::<uapi::drm_aurora_vm_status_page>()
    }

    #[inline]
    pub(crate) fn is_faulted(&self) -> bool {
        let ptr = self.status_page_ptr();
        // SAFETY: `status_vmap` is valid for the lifetime of `Vm`.
        let st = unsafe { core::ptr::read_volatile(&raw const (*ptr).status) };
        st != uapi::drm_aurora_vm_status_code_DRM_AURORA_VM_STATUS_OK
    }
}

#[inline]
const fn should_keep_quarantined_vm_on_drop(is_tier3: bool, quarantined: bool) -> bool {
    /* `ParkedVms` clears the flag of a Tier 3 VM once firmware is done with it, so one that is
     * dropped with the flag set was abandoned with work still running. Classic and SKSM keep
     * `vm.quarantined` set even after their quarantine containers finish draining and drop the
     * last `Arc<Vm>`. */
    is_tier3 && quarantined
}

#[allow(clippy::too_many_arguments)]
fn complete_vm_drop<I>(
    uat: &Uat,
    vm_id: u32,
    is_tier3: bool,
    quarantined: bool,
    undrained_classic_render: bool,
    asid: u32,
    asid_fence: u64,
    internal: I,
    free_asid: impl FnOnce(&Uat, u32, u64) -> bool,
    evict_user: impl FnOnce(),
    destroy_pt: impl FnOnce(),
) -> bool {
    let mut keep_address_space =
        should_keep_quarantined_vm_on_drop(is_tier3, quarantined) || undrained_classic_render;
    if keep_address_space {
        kernel::pr_warn_once!(
            "drm_aurora: VM {} freed with GPU work still running; keeping its address space\n",
            vm_id
        );
    } else if asid != 0 && !free_asid(uat, asid, asid_fence) {
        kernel::pr_warn_once!(
            "drm_aurora: could not detach ASID {} from its page tables; keeping them\n",
            asid
        );
        keep_address_space = true;
    }
    if keep_address_space {
        core::mem::forget(internal);
        uat.note_address_space_leaked();
        evict_user();
        uat.note_vm_dropped();
        return true;
    }
    destroy_pt();
    drop(internal);
    uat.note_vm_dropped();
    false
}

fn downgrade_cached_internal_ranges_for_drop(
    pt: &mut PgTable,
    cached_ranges: &[(u64, u64)],
) -> bool {
    let mut downgraded = false;
    for &(va, size) in cached_ranges {
        if size != 0 && pt.downgrade_cached_range(va, size) != 0 {
            downgraded = true;
        }
    }
    downgraded
}

fn upgrade_cached_internal_ranges(pt: &mut PgTable, cached_ranges: &[(u64, u64)]) -> bool {
    let mut upgraded = false;
    for &(va, size) in cached_ranges {
        if size != 0 && pt.upgrade_cached_range(va, size) != 0 {
            upgraded = true;
        }
    }
    upgraded
}

#[pinned_drop]
impl PinnedDrop for Vm {
    fn drop(self: Pin<&mut Self>) {
        let vm = &*self;
        let mut undrained_classic_render = false;
        let classic_render = vm.classic_render_pipe.lock().take();
        if let Some(mut st) = classic_render {
            kernel::warn_on!(true);
            let drained = Self::classic_render_idle(&st);
            if drained {
                Self::retire_classic_render_slot(&mut st);
            } else {
                st.stamp_slot.detach_pages();
            }
            let VmClassicRenderState {
                fw, pipe, claim, ..
            } = st;
            if drained {
                if vm
                    .classic_render_mapped_pair
                    .swap(u32::MAX, Ordering::AcqRel)
                    != u32::MAX
                {
                    vm.unmap_classic_render_ranges();
                }
                fw.return_classic_render_pipe(pipe);
                drop(claim);
            } else {
                undrained_classic_render = true;
                core::mem::forget(claim);
                let _ = KBox::into_raw(pipe);
            }
        }
        crate::shim::vma_revoke(vm.status_bo.as_raw(), vm.owner_file);
        let asid = vm.inner.lock().binding.asid();
        let asid_fence = vm.asid_fence.load(Ordering::Acquire);
        let internal = (
            vm.tier3_comp_preempt.lock().take(),
            vm.classic_compute_state.lock().take(),
            vm.tier3_render_scratch.lock().take(),
            vm.classic_scs.lock().take(),
            vm.classic_scs_render.lock().take(),
        );
        complete_vm_drop(
            &vm.uat,
            vm.id,
            vm.spec.is_tier3(),
            vm.quarantined.load(Ordering::Acquire),
            undrained_classic_render,
            asid,
            asid_fence,
            internal,
            |uat, a, fence| {
                let downgraded = {
                    let mut g = vm.inner.lock();
                    let VmInner {
                        pt,
                        cached_internal,
                        ..
                    } = &mut *g;
                    let d = !cached_internal.downgraded
                        && downgrade_cached_internal_ranges_for_drop(
                            pt,
                            cached_internal.as_slice(),
                        );
                    if d {
                        let _ = pt.take_need_full_tlbi();
                        shim::dsb_sy();
                        cached_internal.downgraded = true;
                    }
                    d
                };
                if downgraded {
                    vm.tlbi_bound(a);
                }
                uat.free_asid(a, fence)
            },
            || {
                core::mem::forget(vm.inner.lock().binding_claim.take());
                vm.evict_user_mappings_to_scratch();
            },
            || {
                // SAFETY: the ASID no longer points at the page tables and nothing else uses them.
                unsafe { ManuallyDrop::drop(&mut vm.inner.lock().pt) };
                shim::dma_free(
                    vm.raw_dev,
                    PAGE_SIZE,
                    vm.scratch_page_cpu,
                    vm.scratch_page_dma,
                );
            },
        );
    }
}
