// SPDX-License-Identifier: GPL-2.0-only

//! Per-VM virtual address space with single-lock, single-TLBI batched VM_BIND
//! and lockless atomic read-only status page updates.
//!
//! Concurrency invariant: ZERO global device lock on VM_BIND. Each VM owns its
//! own `Mutex<VmInner>` and `PgTable`, so concurrent clients bind completely
//! in parallel.

use core::mem::ManuallyDrop;
use core::sync::atomic::{AtomicBool, AtomicU32, AtomicU64, AtomicU8, Ordering};
use kernel::alloc::kvec::PushError;
use kernel::bindings;
use kernel::device::{Bound, Device};
use kernel::dma_fence::Fence;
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
use crate::fence::{EngineTime, FwTimes, StampSlot};
use crate::file::{FileQuota, QuotaClaim, QuotaKind};
use crate::fw::{
    ClassicRenderPipe, Firmware, FwObj, CLASSIC_DRAIN_POLLS, CLASSIC_DRAIN_POLL_US,
    CL_R_FS_QSTATE_OFF, CL_R_FS_USER_STAMP_OFF, CL_R_TA_QSTATE_OFF, CL_R_TA_USER_STAMP_OFF,
};
use crate::gem::{self, AuroraBo};
use crate::shim::{self, PinnedPages};
use crate::target::{target_arena_end, target_arena_start, VaArena};
use crate::uat::{
    encode_user_pte, PgTable, Uat, CONST_SCRATCH, CONST_ZERO, PTE_GPU_FW_SHARED_RW,
    PTE_GPU_SHARED_RO, PTE_GPU_SHARED_RW, PTE_NG,
};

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

const COMPUTE_POOL_BYTES: usize = 0x0200_0000; /* 32 MiB */
pub(crate) const COMPUTE_STATE_BYTES: usize = 0x0002_0000; /* 128 KiB (8192 x 8 B seeds) */
pub(crate) const COMPUTE_LIST_BYTES: usize = 0x0000_4000; /* 16 KiB (16 x 64 B rows) */
/// UMA freelist seeds: one per 4 KiB of the 32 MiB pool.
const UMA_SEEDS: usize = COMPUTE_POOL_BYTES / 0x1000;
const COMPUTE_PREEMPT_BYTES: usize = 0x0000_4000;
const COMPUTE_AUX_BYTES: usize = 0x0000_4000;
const COMPUTE_CTX_STORE_BYTES: usize = 0x0004_0000; /* 256 KiB */
const C_POOL_GVA: u64 = 0x70_0400_0000;
const C_STATE_GVA: u64 = 0x70_0600_0000;
const C_LIST_GVA: u64 = 0x70_0602_0000;
const C_PREEMPT_GVA: u64 = 0x70_0603_0000;
const C_AUX_GVA: u64 = 0x70_0604_0000;
const C_CTX_STORE_GVA: u64 = 0x70_0608_0000;

pub(crate) const CLASSIC_RENDER_SLOTS: usize = 8;
pub(crate) const CLASSIC_TPC_BYTES: usize = 0x0020_0000; /* 2 MiB */
pub(crate) const CLASSIC_TILEMAP_BYTES: usize = 0x0010_0000; /* 1 MiB */
const PB_HEAP_BLOCKS: u32 = 512; /* 64 MiB (512 x 128 KiB blocks = 2048 x 32 KiB pages) */
const PB_HEAP_BYTES: usize = (PB_HEAP_BLOCKS as usize) * 0x20000;
const PB_HEAP_GVA: u64 = 0x70_c000_0000;
const R_POOL_GVA: u64 = 0x70_1000_0000;
const R_STATE_GVA: u64 = 0x70_1200_0000;
const R_LIST_GVA: u64 = 0x70_1202_0000;
const R_AUX_GVA: u64 = 0x70_1203_0000;
const R_PB_PAGES_GVA: u64 = 0x70_1204_0000;
const R_PASS_BASE_GVA: u64 = 0x70_2000_0000;
const R_PASS_STRIDE_GVA: u64 = 0x0080_0000;
/// How long a Classic render pair stays idle before its allocators are rewritten for another VM:
/// drm/asahi's G15 `DRAIN_IDLE_NS` (g15/pools/growth.rs), the idle time before it re-initializes
/// its render allocators at a client boundary. A re-initialization there with no idle time
/// faulted at the PB heap base at a client switch; with 50 ms of idle none did.
pub(crate) const CLASSIC_REINIT_IDLE: Delta = Delta::from_millis(50);
/// Shmem BOs of one Classic render pass slot, in allocation order: pre 0..2, heap metadata, aux,
/// scene list, TPC and tilemap.
const CLASSIC_PASS_SLOT_BOS: [usize; 8] = [
    0x4000,
    0x4000,
    0x4000,
    0x4000,
    0x20000,
    0x4000,
    CLASSIC_TPC_BYTES,
    CLASSIC_TILEMAP_BYTES,
];

/// Shmem bytes of one Classic render pair's pool (PB heap, UMA pool, state and list, and the
/// pass slots). The pool lives as long as the device; it is charged to the device memory budget
/// like user BOs.
pub(crate) const CLASSIC_RENDER_POOL_BYTES: usize = {
    let mut slot = 0;
    let mut i = 0;
    while i < CLASSIC_PASS_SLOT_BOS.len() {
        slot += CLASSIC_PASS_SLOT_BOS[i];
        i += 1;
    }
    PB_HEAP_BYTES
        + COMPUTE_POOL_BYTES
        + COMPUTE_STATE_BYTES
        + COMPUTE_LIST_BYTES
        + CLASSIC_RENDER_SLOTS * slot
};

/// Shmem bytes of one VM's Classic compute pool (pool, its state and list, preemption buffer and
/// context store), charged to the device memory budget like user BOs.
const CLASSIC_COMPUTE_VM_BYTES: usize = COMPUTE_POOL_BYTES
    + COMPUTE_STATE_BYTES
    + COMPUTE_LIST_BYTES
    + COMPUTE_PREEMPT_BYTES
    + COMPUTE_CTX_STORE_BYTES;

/* Each pass slot maps pre/heap/scene/aux/list/TPC/tilemap inside its first 3.5 MiB:
 * the tilemap at +0x28_0000 is the highest object and ends the span. */
const R_PASS_SPAN_BYTES: u64 = 0x28_0000 + CLASSIC_TILEMAP_BYTES as u64;

/// Every client-VM range a Classic render pair maps (`ensure_classic_render_ready`): the six
/// pool ranges plus one span per pass slot. Built without allocation so teardown cannot fail.
pub(crate) const CLASSIC_RENDER_CLIENT_RANGES: [(u64, u64); 6 + CLASSIC_RENDER_SLOTS] = {
    let mut r = [(0u64, 0u64); 6 + CLASSIC_RENDER_SLOTS];
    r[0] = (PB_HEAP_GVA, PB_HEAP_BYTES as u64);
    r[1] = (R_POOL_GVA, COMPUTE_POOL_BYTES as u64);
    r[2] = (R_STATE_GVA, COMPUTE_STATE_BYTES as u64);
    r[3] = (R_LIST_GVA, COMPUTE_LIST_BYTES as u64);
    r[4] = (R_AUX_GVA, PAGE_SIZE as u64);
    r[5] = (R_PB_PAGES_GVA, 0x8000);
    let mut s = 0;
    while s < CLASSIC_RENDER_SLOTS {
        r[6 + s] = (
            R_PASS_BASE_GVA + (s as u64) * R_PASS_STRIDE_GVA,
            R_PASS_SPAN_BYTES,
        );
        s += 1;
    }
    r
};

/// Every client-VM range of a VM's private Classic compute pool (`ensure_classic_compute_mapped`).
const CLASSIC_COMPUTE_CLIENT_RANGES: [(u64, u64); 6] = [
    (C_POOL_GVA, COMPUTE_POOL_BYTES as u64),
    (C_STATE_GVA, COMPUTE_STATE_BYTES as u64),
    (C_LIST_GVA, COMPUTE_LIST_BYTES as u64),
    (C_PREEMPT_GVA, COMPUTE_PREEMPT_BYTES as u64),
    (C_CTX_STORE_GVA, COMPUTE_CTX_STORE_BYTES as u64),
    (C_AUX_GVA, COMPUTE_AUX_BYTES as u64),
];

#[derive(Copy, Clone)]
pub(crate) struct ClassicRenderAcquire {
    pub(crate) uma_mgr_fw: u64,
    pub(crate) uma_aux_fw: [u64; 2],
    pub(crate) uma_gpu: u64,
    pub(crate) pb_mgr_fw: u64,
    pub(crate) pb_init_blocks: u32,
    pub(crate) parameter_id: u32,
    pub(crate) uma_submitted: u64,
    pub(crate) init_buffer: bool,
    pub(crate) scene_cpu: *mut u8,
    pub(crate) scene_fw: u64,
    pub(crate) tpc_gva: u64,
    pub(crate) tpc_fw: u64,
    pub(crate) tilemap_gva: u64,
    pub(crate) heap_gva: u64,
    pub(crate) scene_user_gva: u64,
    pub(crate) scene_list_gva: u64,
    pub(crate) scratch_fw: u64,
    pub(crate) pre_gva: [u64; 3],
    pub(crate) aux_gva: u64,
}

/// RAII guard for a Classic G16G TTB1 firmware alias of a pass slot's TPC pages.
/// Declared before `tpc: PinnedPages` so TTB1 is unmapped and TLB-invalidated before the
/// physical pages are returned to the kernel allocator.
struct ClassicTpcFwMapping {
    fw: Arc<Firmware>,
    gpu_va: u64,
    size: usize,
}

impl Drop for ClassicTpcFwMapping {
    fn drop(&mut self) {
        self.fw.unmap_fw_pages(self.gpu_va, self.size);
    }
}

/// One pass slot's objects, in pinned pages (`PinnedPages`) except the scenes.
struct ClassicRenderPassSlot {
    pre0: PinnedPages,
    pre1: PinnedPages,
    pre2: PinnedPages,
    heap_meta: PinnedPages,
    aux: PinnedPages,
    scene_list: PinnedPages,
    /* Dropped BEFORE `tpc` so TTB1 never retains dangling PTEs to freed TPC pages. */
    _tpc_fw_map: Option<ClassicTpcFwMapping>,
    tpc: PinnedPages,
    tilemap: PinnedPages,
    scene_user_fw: FwObj,
    scene_fw: FwObj,
    tpc_fw: u64,
    tpc_gva: u64,
    tilemap_gva: u64,
    heap_gva: u64,
    scene_user_gva: u64,
    scene_list_gva: u64,
    pre_gva: [u64; 3],
    aux_gva: u64,
}

pub(crate) struct ClassicRenderPool {
    fw: Arc<Firmware>,
    pb_heap: PinnedPages,
    uma_pool: PinnedPages,
    uma_state: PinnedPages,
    uma_list: PinnedPages,
    uma_aux_fw: FwObj,
    uma_desc_fw: FwObj,
    uma_submitted_fw: FwObj,
    pb_pages_fw: FwObj,
    pb_blocks_fw: FwObj,
    pb_ring_fw: FwObj,
    pb_counter_fw: FwObj,
    pb_mgr_fw: FwObj,
    parameter_id: u32,
    is_g15_abi: bool,
    uma_submitted: AtomicU64,
    /// The reset generation of the pair's last render (`classic_render_acquire`).
    last_reset_gen: AtomicU64,
    /// The reset generation its pass buffers were last zeroed for (`scrub_classic_render_slots`):
    /// after a GPU recovery they are zeroed once before the next render (`recovery_scrub_pending`).
    scrubbed_rgen: AtomicU64,
    last_vm_id: AtomicU32,
    /// `Vm::uid` of the VM whose data may be in the pool's client-visible pages (0 = none): the
    /// pool is scrubbed before it is mapped into any other VM. Serialized by the leasing VM's
    /// `classic_render_pipe`.
    owner_vm_uid: AtomicU64,
    slots: KVec<ClassicRenderPassSlot>,
    /// `CLASSIC_RENDER_POOL_BYTES` held against the device memory budget.
    _charge: gem::MemReservation,
}

/// The backlog worker's preparation of state behind `lock` without holding it, a VM's Classic
/// render pair (`Vm::ensure_classic_render_ready`): if `needed` says so under the lock, mark
/// `preparing` and take the state out; `prepare` it unlocked, which returns what to put back,
/// also on error; then, under the lock, put it back, `finish` it (the short map) and clear
/// `preparing`. A KICK that looks meanwhile (`kick_lease`) takes the lock at once, sees the mark
/// and keeps its render for the worker. With nothing needed, only `finish` runs, under the lock.
pub(crate) fn prepare_unlocked<T>(
    lock: &Mutex<Option<T>>,
    preparing: &AtomicBool,
    needed: impl FnOnce(Option<&T>) -> bool,
    prepare: impl FnOnce(Option<T>) -> (Option<T>, Result),
    finish: impl FnOnce(&mut Option<T>) -> Result,
) -> Result {
    let taken = {
        let mut g = lock.lock();
        if !needed((*g).as_ref()) {
            return finish(&mut g);
        }
        preparing.store(true, Ordering::Release);
        g.take()
    };
    let (back, res) = prepare(taken);
    let mut g = lock.lock();
    if let Some(b) = back {
        /* Preparers take turns and a KICK puts nothing here while marked: it is empty. */
        if kernel::warn_on!(g.is_some()) {
            core::mem::forget(b);
        } else {
            *g = Some(b);
        }
    }
    let res = res.and_then(|()| finish(&mut g));
    preparing.store(false, Ordering::Release);
    res
}

/// A KICK's look at a VM's Classic render pair (`Vm::ensure_classic_render_ready`): `None` while
/// a backlog worker prepares it (`prepare_unlocked`), so the KICK keeps its render for the worker
/// instead of waiting; else what `f` makes of it, under the lock.
pub(crate) fn kick_lease<T, R>(
    lock: &Mutex<Option<T>>,
    preparing: &AtomicBool,
    f: impl FnOnce(&mut Option<T>) -> R,
) -> Option<R> {
    let mut g = lock.lock();
    if preparing.load(Ordering::Acquire) {
        return None;
    }
    Some(f(&mut g))
}

/// Whether the Classic pair a VM holds needs nothing prepared before a KICK renders on it
/// (`Vm::ensure_classic_render_ready`): its pool is made (`pool`) and mapped here (`mapped`), and
/// its pass buffers need no zeroing after a GPU recovery (`recovery_scrub`,
/// `classic_recovery_scrub`). Leasing, making the pool, zeroing and mapping, which takes about
/// 2 ms for a pair's 122 MiB, are the backlog worker's: a KICK never maps.
pub(crate) const fn classic_ready_inline(pool: bool, mapped: bool, recovery_scrub: bool) -> bool {
    pool && mapped && !recovery_scrub
}

/// The `q`th 64-bit word of a Classic UMA pool's freelist (`list` false: one seed per 4 KiB page
/// of the 32 MiB pool at `pool_gva`, then zeroes) or page list (`list`: one row per 2 MiB, 64
/// bytes apart, then zeroes), as a freshly created pool has them (`Vm::seed_uma_tables`).
pub(crate) const fn classic_uma_seed_qword(list: bool, q: usize, pool_gva: u64) -> u64 {
    classic_uma_qword(list, q, pool_gva, UMA_SEEDS as u32)
}

/// `classic_uma_seed_qword` for a pool of `seeds` 4 KiB seeds in whole 2 MiB rows: its freelist
/// holds every seed in its first `seeds` records, its page list every row (stock
/// `init_uma_pool`, `init_uma_rows`, g16/slots.rs:208-238).
pub(crate) const fn classic_uma_qword(list: bool, q: usize, pool_gva: u64, seeds: u32) -> u64 {
    let rows = (seeds / crate::rt::classic::SEEDS_PER_ROW) as usize;
    if !list {
        if q < seeds as usize {
            pool_gva + (q as u64) * 0x1000
        } else {
            0
        }
    } else if q % 8 == 0 && q / 8 < rows {
        (1u64 << 61) | (pool_gva + ((q / 8) as u64) * 0x20_0000)
    } else {
        0
    }
}

/// Whether a Classic pair's pass buffers (TPC and scenes) are to be zeroed before its next render
/// after a GPU recovery: no render published in the current reset generation `cur_rgen`
/// (`rendered_rgen`), and not zeroed for it yet (`scrubbed_rgen`). The backlog worker zeroes
/// them; a KICK keeps such a render for it (`Vm::ensure_classic_render_ready`).
pub(crate) const fn classic_recovery_scrub(
    rendered_rgen: u64,
    scrubbed_rgen: u64,
    cur_rgen: u64,
) -> bool {
    rendered_rgen != cur_rgen && scrubbed_rgen != cur_rgen
}

impl ClassicRenderPool {
    /// Whether its pass buffers are to be zeroed after a GPU recovery before its next render
    /// (`classic_recovery_scrub`).
    pub(crate) fn recovery_scrub_pending(&self) -> bool {
        classic_recovery_scrub(
            self.last_reset_gen.load(Ordering::Acquire),
            self.scrubbed_rgen.load(Ordering::Acquire),
            self.fw.reset_generation(),
        )
    }

    /// The `Vm::uid` of the VM whose data the pool's pages may hold (0: none, zeroed or never
    /// written).
    pub(crate) fn owner(&self) -> u64 {
        self.owner_vm_uid.load(Ordering::Acquire)
    }

    /// Where firmware writes the TA and FS ticks of the pass in slot `rslot`: its scene's
    /// +0x600 (stock g16/encode/render.rs:216-223, g16/poll.rs:2125-2131).
    pub(crate) fn pass_ticks(&self, rslot: usize) -> FwTimes {
        let Some(sl) = self.slots.get(rslot % CLASSIC_RENDER_SLOTS) else {
            return FwTimes::None;
        };
        // SAFETY: a pass slot's scene is 16 KiB, mapped for the pool's lifetime.
        let ticks = unsafe { sl.scene_fw.cpu.add(0x600) };
        FwTimes::ClassicRender(ticks)
    }
}

#[derive(Copy, Clone)]
pub(crate) struct ClassicComputePoolRefs {
    pub(crate) pool_state_gva: u64,
    pub(crate) page_list_gva: u64,
    pub(crate) preempt_gva: u64,
    pub(crate) aux_gva: u64,
    pub(crate) context_store_gva: u64,
    pub(crate) aux_fw: u64,
    pub(crate) descriptor_fw: u64,
    pub(crate) counter_fw: u64,
    pub(crate) its_fw: u64,
    pub(crate) uma_slot: u32,
}

/// The compute manager's cursors refer to the freelist in this VM. A new VM
/// maps fresh pages at the same addresses and must start with fresh cursors.
struct VmClassicComputeState {
    manager: Arc<ClassicScsFw>,
    its_fw: FwObj,
    submitted: u64,
    /// The pool's pages, counted against the device memory budget as user BOs are.
    _charge: gem::MemReservation,
    pool: PinnedPages,
    pool_state: PinnedPages,
    page_list: PinnedPages,
    preempt: PinnedPages,
    context_store: PinnedPages,
    aux_fw: FwObj,
}

/// Classic: the SCS-capable compute units a VM gets with its first command with scratch (stock
/// `SCS_COMPUTE_UNITS`, g16/hw.rs:1631-1634).
pub(crate) const CLASSIC_SCS_UNITS: usize = 2;

/// Classic SCS unit `k`'s UMA pool, then its freelist, in its 256 MiB window (stock
/// `client::scs_compute_pool`, g16/hw.rs:1384-1398).
pub(crate) const fn classic_scs_pool_gva(k: usize) -> u64 {
    0x70_6000_0000 + (k as u64) * crate::rt::classic::POOL_WINDOW
}

/// Classic SCS unit `k`'s list, preemption, auxiliary and context records, in its own 64 MiB
/// interval at the base unit's offsets from its state (stock `client::scs_compute_records`,
/// g16/hw.rs:1336-1348).
pub(crate) const fn classic_scs_records_gva(k: usize) -> u64 {
    0x70_b800_0000 + (k as u64) * 0x400_0000
}
const C_LIST_OFF: u64 = C_LIST_GVA - C_STATE_GVA;
const C_PREEMPT_OFF: u64 = C_PREEMPT_GVA - C_STATE_GVA;
const C_AUX_OFF: u64 = C_AUX_GVA - C_STATE_GVA;
const C_CTX_STORE_OFF: u64 = C_CTX_STORE_GVA - C_STATE_GVA;
const _: () = assert!(
    C_LIST_OFF == 0x2_0000
        && C_PREEMPT_OFF == 0x3_0000
        && C_AUX_OFF == 0x4_0000
        && C_CTX_STORE_OFF == 0x8_0000
);
/* Both units' windows fit before 0x70_8000_0000 and their records before the PB heap. */
const _: () = assert!(
    classic_scs_pool_gva(CLASSIC_SCS_UNITS) <= 0x70_8000_0000
        && classic_scs_records_gva(CLASSIC_SCS_UNITS - 1)
            + C_CTX_STORE_OFF
            + COMPUTE_CTX_STORE_BYTES as u64
            <= PB_HEAP_GVA
);

/// Every client-VM range of SCS unit `k` with a pool of `seeds`, in the order
/// `ensure_classic_scs` maps them: pool, freelist, list, preemption buffer, context store and
/// auxiliary record.
pub(crate) const fn classic_scs_ranges(k: usize, seeds: u32) -> [(u64, u64); 6] {
    let pool = classic_scs_pool_gva(k);
    let pool_bytes = seeds as u64 * crate::rt::classic::SEED_BYTES;
    let r = classic_scs_records_gva(k);
    [
        (pool, pool_bytes),
        (pool + pool_bytes, crate::rt::classic::freelist_bytes(seeds)),
        (r + C_LIST_OFF, COMPUTE_LIST_BYTES as u64),
        (r + C_PREEMPT_OFF, COMPUTE_PREEMPT_BYTES as u64),
        (r + C_CTX_STORE_OFF, COMPUTE_CTX_STORE_BYTES as u64),
        (r + C_AUX_OFF, COMPUTE_AUX_BYTES as u64),
    ]
}

/// Encode a Classic compute UMA manager (`d`, at least 0xa0 bytes) at `desc_va` for UMA slot
/// `uma_slot`: its freelist at `state_gva` of `records`, `seeds` seeds, its page list at
/// `list_gva` and their valid rows, its submission counter at `counter_va` (stock
/// `compute_uma_manager_image`, g16/fw/buffer.rs:210-258). +0x00 names the manager itself, as
/// the slot can outlive any work descriptor.
#[allow(clippy::too_many_arguments)]
pub(crate) fn encode_classic_compute_uma_manager(
    d: &mut [u8],
    desc_va: u64,
    uma_slot: u32,
    state_gva: u64,
    list_gva: u64,
    counter_va: u64,
    seeds: u32,
    records: u32,
) {
    d.fill(0);
    put_u64(d, 0x00, desc_va);
    put_u32(d, 0x08, uma_slot);
    put_u32(d, 0x10, 2);
    put_u64(d, 0x14, state_gva);
    put_u32(d, 0x1c, records);
    put_u32(d, 0x24, seeds);
    put_u32(d, 0x2c, seeds);
    put_u64(d, 0x30, list_gva);
    put_u32(d, 0x40, 4);
    put_u32(d, 0x48, crate::rt::classic::row_words(seeds));
    put_u64(d, 0x4c, counter_va);
    put_u32(d, 0x5c, 1); /* COMPUTE_EXCLUSION */
    put_u32(d, 0x84, 1);
    put_u32(d, 0x94, 2);
}

/// The firmware page of a Classic UMA manager: the manager at 0 and the submission
/// counter the host writes at +0x100, write-combined (stock `ComputeSlot::new_in`'s
/// `uma_page`, g16/slots.rs:306-313). Firmware's UMA manager table may still name it once its
/// VM is gone, until a later command on its slot retires: `ScsBinding` keeps
/// it until then, as stock's `uma_lease` does (g16/slots.rs:101-105).
pub(crate) struct ClassicScsFw {
    page: FwObj,
}

/// Offset of the submission counter in a Classic manager page.
const UMA_COUNTER_OFF: usize = 0x100;

/// The base pool always occupies slot 1. Its VM-local freelist and page list
/// have fixed virtual addresses, but each manager needs its own counter.
/// Clear the counter together with the manager, including its saved cursors.
pub(crate) fn init_classic_base_manager(bytes: &mut [u8], va: u64) {
    encode_classic_compute_uma_manager(
        bytes,
        va,
        1,
        C_STATE_GVA,
        C_LIST_GVA,
        va + UMA_COUNTER_OFF as u64,
        UMA_SEEDS as u32,
        crate::rt::classic::freelist_records(UMA_SEEDS as u32),
    );
}

/// One Classic SCS-capable compute unit of a VM (stock `ComputeSlot::new_in` with
/// `Placement::Scs`, g16/slots.rs:258-372): a UMA pool of the set's seeds with its freelist and
/// page list, its own manager in UMA slot 1 + its index, and its own preemption, context and
/// auxiliary records.
struct ClassicScsUnit {
    fw: Arc<ClassicScsFw>,
    its_fw: FwObj,
    aux_fw: FwObj,
    pool: PinnedPages,
    freelist: PinnedPages,
    page_list: PinnedPages,
    preempt: PinnedPages,
    context_store: PinnedPages,
    /// Commands published on the unit: the counter firmware reads.
    submitted: u64,
}

/// A VM's Classic SCS-capable compute units, made on the backlog worker at its first command
/// with scratch and kept until the VM goes, as stock keeps them (`ready.compute_scs`,
/// g16/resources.rs:2626-2645, given back only at `close`, 2430-2465). They never grow: a later
/// command that needs more seeds is refused (E2BIG).
struct VmClassicScs {
    /// The units' pages, counted against the device memory budget as user BOs are.
    _charge: gem::MemReservation,
    seeds: u32,
    units: KVec<ClassicScsUnit>,
    /// The unit the next command runs on.
    next: usize,
}

/// Classic: the SCS-capable render allocator's UMA pool, then its freelist, in its 256 MiB window
/// after the PB heap window (stock `client::scs_render_pool(0)`, g16/hw.rs:1384-1400).
const CLASSIC_SCS_RENDER_POOL_GVA: u64 = 0x70_d000_0000;
/// Its list and auxiliary records, past the render pair's own in the pair's interval, at their
/// offsets from its state (stock `client::scs_render_records(0)`, g16/hw.rs:1376-1381, 1402-1404).
const CLASSIC_SCS_RENDER_RECORDS_GVA: u64 = R_POOL_GVA + 0x210_0000;
const R_LIST_OFF: u64 = R_LIST_GVA - R_STATE_GVA;
const R_AUX_OFF: u64 = R_AUX_GVA - R_STATE_GVA;
const _: () = assert!(
    R_LIST_OFF == 0x2_0000
        && R_AUX_OFF == 0x3_0000
        && CLASSIC_SCS_RENDER_POOL_GVA == PB_HEAP_GVA + 0x1000_0000
        && CLASSIC_SCS_RENDER_POOL_GVA + crate::rt::classic::POOL_WINDOW <= DEFAULT_KERNEL_HOLE_END
        && CLASSIC_SCS_RENDER_RECORDS_GVA > R_PB_PAGES_GVA + 0x8000
        && CLASSIC_SCS_RENDER_RECORDS_GVA + R_AUX_OFF + PAGE_SIZE as u64 <= R_PASS_BASE_GVA
);

/// Every client-VM range of a Classic SCS render allocator with a pool of `seeds`, in the order
/// `ensure_classic_scs_render` maps them: pool, freelist, list and auxiliary record.
pub(crate) const fn classic_scs_render_ranges(seeds: u32) -> [(u64, u64); 4] {
    let pool_bytes = seeds as u64 * crate::rt::classic::SEED_BYTES;
    let r = CLASSIC_SCS_RENDER_RECORDS_GVA;
    [
        (CLASSIC_SCS_RENDER_POOL_GVA, pool_bytes),
        (
            CLASSIC_SCS_RENDER_POOL_GVA + pool_bytes,
            crate::rt::classic::freelist_bytes(seeds),
        ),
        (r + R_LIST_OFF, COMPUTE_LIST_BYTES as u64),
        (r + R_AUX_OFF, PAGE_SIZE as u64),
    ]
}

/// A VM's Classic SCS-capable render allocator (stock `ScsPools`, a render arena's `scs`,
/// g16/resources.rs:1677-1690, 1743-1766; `Allocator::new_at` with `Placement::Scs`,
/// g16/pools.rs:271-379): renders with scratch run on it in place of their pair's own UMA pool,
/// with the pair's PB slot, heap and UMA slot. Made on the backlog worker at the VM's first such
/// render, sized for its queue's reservation, and kept until the VM goes, as stock keeps it with
/// the arena; it never grows (E2BIG).
pub(crate) struct ClassicScsRender {
    /// Its pages, counted against the device memory budget as user BOs are.
    _charge: gem::MemReservation,
    seeds: u32,
    fw: Arc<ClassicScsFw>,
    aux_fw: FwObj,
    pool: PinnedPages,
    freelist: PinnedPages,
    page_list: PinnedPages,
    /// Commands published on it: the counter firmware reads.
    submitted: u64,
    /// The pair (`parameter_id`) its manager names, once written (`prepare_classic_scs_render`).
    param: Option<u32>,
}

/// Backing GEM object identity and clipped byte range `[start, end)` covered by a render
/// attachment VA interval, used by `Footprint::overlaps()` to order same-VM aliases mapped at
/// disjoint VAs (drm/asahi #5645).
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub(crate) struct ObjSpan {
    pub(crate) object: usize,
    pub(crate) start: u64,
    pub(crate) end: u64,
}

pub(crate) const MAX_FOOTPRINT_OBJECTS: usize = 16;

#[derive(Clone, Copy)]
pub(crate) struct ObjectSpans {
    pub(crate) spans: [ObjSpan; MAX_FOOTPRINT_OBJECTS],
    pub(crate) count: usize,
    pub(crate) any: bool,
    pub(crate) overflow: bool,
}

impl ObjectSpans {
    pub(crate) const fn empty() -> Self {
        Self {
            spans: [ObjSpan {
                object: 0,
                start: 0,
                end: 0,
            }; MAX_FOOTPRINT_OBJECTS],
            count: 0,
            any: false,
            overflow: false,
        }
    }

    pub(crate) fn push(&mut self, object: usize, start: u64, end: u64) {
        if end <= start {
            return;
        }
        self.any = true;
        if let Some(slot) = self.spans.get_mut(self.count) {
            *slot = ObjSpan { object, start, end };
            self.count += 1;
        } else {
            self.overflow = true;
        }
    }
}

/// A user mapping of `size` bytes at the VA `Mappings` keys it by.
pub(crate) struct VmMapping {
    pub(crate) size: u64,
    pub(crate) bo_offset: u64,
    pub(crate) prot: u32,
    pub(crate) single_page: bool,
    pub(crate) _bo: Option<ARef<AuroraBo>>,
}

impl VmMapping {
    /// The part of this mapping (which starts at `start`) from `at` on, holding its own BO
    /// reference.
    fn tail_from(&self, start: u64, end: u64, at: u64) -> Self {
        Self {
            size: end - at,
            bo_offset: if self.single_page {
                self.bo_offset
            } else {
                self.bo_offset.saturating_add(at - start)
            },
            prot: self.prot,
            single_page: self.single_page,
            _bo: self._bo.clone(),
        }
    }
}

type MapNode = RBTreeNodeReservation<u64, VmMapping>;

/// Nodes a VM keeps reserved between VM_BIND batches, so that a steady map/unmap pattern
/// allocates none.
const SPARE_MAP_NODES: usize = 16;

/// A VM's user mappings, ordered by start VA. Mappings never overlap, so the ones a range
/// touches are found in O(log n) plus one step per mapping touched (stock keeps them in
/// drm_gpuvm's interval tree, `mmu.rs`). Every insertion takes a node reserved beforehand
/// (`reserve`) and removing a mapping keeps its node for the next one, so changing the mappings
/// never allocates: a VM_BIND batch's commit cannot fail.
pub(crate) struct Mappings {
    tree: RBTree<u64, VmMapping>,
    spare: KVec<MapNode>,
}

impl Mappings {
    pub(crate) fn new() -> Self {
        Self {
            tree: RBTree::new(),
            spare: KVec::new(),
        }
    }

    /// Reserve nodes for `inserts` more insertions.
    pub(crate) fn reserve(&mut self, inserts: usize, gfp: kernel::alloc::Flags) -> Result {
        if self.spare.len() >= inserts {
            return Ok(());
        }
        self.spare
            .reserve(inserts.max(SPARE_MAP_NODES) - self.spare.len(), gfp)?;
        while self.spare.len() < inserts {
            let node = MapNode::new(gfp)?;
            if let Err(PushError(node)) = self.spare.push_within_capacity(node) {
                drop(node);
                return Err(ENOMEM);
            }
        }
        Ok(())
    }

    /// Free reserved nodes beyond the few kept for the next batch.
    pub(crate) fn trim(&mut self) {
        self.spare.truncate(SPARE_MAP_NODES);
    }

    /// Start VA of the last mapping that begins at or before `va`.
    fn last_at_or_before(&self, va: u64) -> Option<u64> {
        match self.tree.cursor_lower_bound(&va) {
            Some(c) if *c.current().0 == va => Some(va),
            Some(c) => c.peek_prev().map(|(k, _)| *k),
            None => self.tree.cursor_back().map(|c| *c.current().0),
        }
    }

    /// Start VA of the last mapping that begins before `va`.
    #[inline]
    fn start_before(&self, va: u64) -> Option<u64> {
        self.last_at_or_before(va.checked_sub(1)?)
    }

    /// The mapping that holds `va`, and its start VA.
    pub(crate) fn find(&self, va: u64) -> Option<(u64, &VmMapping)> {
        let start = self.last_at_or_before(va)?;
        let m = self.tree.get(&start)?;
        (start.saturating_add(m.size) > va).then_some((start, m))
    }

    /// Call `f` for every mapping overlapping `[va, va + size)`, in VA order.
    pub(crate) fn for_each_overlapping(
        &mut self,
        va: u64,
        size: u64,
        mut f: impl FnMut(u64, &VmMapping),
    ) {
        if self.tree.is_empty() || size == 0 {
            return;
        }
        let end = va.saturating_add(size);
        let mut cur = self.tree.cursor_lower_bound_mut(&va);
        match cur {
            Some(ref c) => {
                if let Some((&prev_va, prev_m)) = c.peek_prev() {
                    if prev_va.saturating_add(prev_m.size) > va {
                        f(prev_va, prev_m);
                    }
                }
            }
            None => {
                if let Some(c) = self.tree.cursor_back_mut() {
                    let (&prev_va, prev_m) = c.current();
                    if prev_va.saturating_add(prev_m.size) > va {
                        f(prev_va, prev_m);
                    }
                }
                return;
            }
        }
        while let Some(c) = cur {
            let (&start, m) = c.current();
            if start >= end {
                break;
            }
            f(start, m);
            cur = c.move_next();
        }
    }

    /// Number of mappings `[va, va + size)` overlaps and whether any of them is GPU-cached.
    pub(crate) fn count_overlapping_cached(&mut self, va: u64, size: u64) -> (usize, bool) {
        let cached = uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_CACHED;
        let mut n = 0usize;
        let mut any_cached = false;
        self.for_each_overlapping(va, size, |_, m| {
            n += 1;
            if m.prot & cached != 0 {
                any_cached = true;
            }
        });
        (n, any_cached)
    }

    /// Number of mappings `[va, va + size)` overlaps: the most a `clear` of it can remove.
    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn count_overlapping(&mut self, va: u64, size: u64) -> usize {
        self.count_overlapping_cached(va, size).0
    }

    /// Insert `m` at `va`, which no mapping overlaps, with a reserved node. Never allocates.
    pub(crate) fn insert(&mut self, va: u64, m: VmMapping) {
        match self.spare.pop() {
            Some(node) => {
                self.tree.insert(node.into_node(va, m));
            }
            None => {
                /* Unreachable: the caller reserved a node for every insertion. Keep the BO
                 * reference: the range's PTEs point at its pages. */
                kernel::pr_warn_once!(
                    "drm_aurora: no reserved mapping node, leaking a BO reference\n"
                );
                core::mem::forget(m);
            }
        }
    }

    /// Remove `[va, va + size)` from the mappings, trimming or splitting partly covered ones
    /// (a split takes one reserved node). The BO references of the mappings it removes go to
    /// `dead`, which needs room for one per mapping removed (`count_overlapping`), so that
    /// they outlive the caller's TLB invalidation; their nodes are kept for later insertions.
    /// Returns whether any mapping overlapped. Never allocates.
    pub(crate) fn clear(&mut self, va: u64, size: u64, dead: &mut KVVec<ARef<AuroraBo>>) -> bool {
        let end = va.saturating_add(size);
        let mut hit = false;
        if let Some(start) = self.start_before(va) {
            let mut split = None;
            if let Some(m) = self.tree.get_mut(&start) {
                let m_end = start.saturating_add(m.size);
                if m_end > va {
                    hit = true;
                    if m_end > end {
                        split = Some(m.tail_from(start, m_end, end));
                    }
                    m.size = va - start;
                }
            }
            if let Some(right) = split {
                /* The mapping holds the whole range: nothing else overlaps it. */
                self.insert(end, right);
                return true;
            }
        }
        let mut cur = self.tree.cursor_lower_bound_mut(&va);
        while let Some(mut c) = cur {
            let start = *c.current().0;
            /* After removing the last mapping, the cursor moves back before `va`. */
            if start < va || start >= end {
                break;
            }
            hit = true;
            let m_end = start.saturating_add(c.current().1.size);
            if m_end > end {
                /* Only the last mapping can reach past the range: it starts at `end` now. */
                let tail = c.current().1.tail_from(start, m_end, end);
                let (_, node) = c.remove_current();
                self.tree
                    .insert(node.into_reservation().into_node(end, tail));
                break;
            }
            let bo = c.current_mut().1._bo.take();
            let (next, node) = c.remove_current();
            if let Some(bo) = bo {
                if let Err(PushError(bo)) = dead.push_within_capacity(bo) {
                    /* Unreachable with the room the caller reserves. Dropping the BO reference
                     * before the TLBI could free pages the GPU still reaches. */
                    kernel::pr_warn_once!("drm_aurora: unbind list full, leaking a BO reference\n");
                    core::mem::forget(bo);
                }
            }
            /* Without room the node is simply freed. */
            let _ = self.spare.push_within_capacity(node.into_reservation());
            cur = next;
        }
        hit
    }

    /// Every mapping with its start VA, in VA order.
    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn iter(&self) -> impl Iterator<Item = (u64, &VmMapping)> {
        self.tree.iter().map(|(k, m)| (*k, m))
    }

    /// Whether no mapping is left.
    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn is_empty(&self) -> bool {
        self.tree.is_empty()
    }

    /// Take every mapping out, leaving none.
    pub(crate) fn take_all(&mut self) -> RBTree<u64, VmMapping> {
        core::mem::take(&mut self.tree)
    }
}

/// Track unmaps whose translations can survive until the final batch TLBI.
/// Constant zero and scratch leaves are absent from the BO mapping tree,
/// so use the page table itself to detect replacements.
#[derive(Default)]
pub(crate) struct BindBreaks {
    pending: Option<(u64, u64)>,
}

impl BindBreaks {
    /// Clear and clean old leaves. Return the range to invalidate before
    /// installing a mapping, including earlier unmaps it intersects.
    pub(crate) fn clear(
        &mut self,
        pt: &mut PgTable,
        va: u64,
        size: u64,
        unmap: bool,
    ) -> Option<(u64, u64)> {
        let end = va + size;
        if pt.clear_range(va, size) != 0 {
            self.pending = Some(match self.pending {
                Some((lo, hi)) => (lo.min(va), hi.max(end)),
                None => (va, end),
            });
        }
        let (lo, hi) = self.pending?;
        if unmap || end <= lo || va >= hi {
            return None;
        }
        self.pending = None;
        Some((lo, hi - lo))
    }
}

/// Downgrade every GPU-cached user leaf overlapping `[va, va + size)` to uncached in `pt`
/// (`PgTable::reprot_user`), leaving uncached leaves and non-overlapping portions untouched.
/// Returns `Some((lo, hi))` covering the rewritten span if any cached leaf overlapped, else
/// `None` (zero extra work on uncached/sparse ranges).
pub(crate) fn downgrade_cached_range(
    pt: &mut PgTable,
    mappings: &mut Mappings,
    va: u64,
    size: u64,
) -> Option<(u64, u64)> {
    let cached = uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_CACHED;
    let end = va.saturating_add(size);
    let mut lo = u64::MAX;
    let mut hi = 0u64;
    mappings.for_each_overlapping(va, size, |m_va, m| {
        if m.prot & cached == 0 {
            return;
        }
        let ov_lo = va.max(m_va);
        let ov_hi = end.min(m_va.saturating_add(m.size));
        if ov_lo < ov_hi {
            pt.reprot_user(ov_lo, ov_hi - ov_lo, m.prot & !cached);
            lo = lo.min(ov_lo);
            hi = hi.max(ov_hi);
        }
    });
    (lo < hi).then_some((lo, hi))
}

/// A Classic VM's render pair claim state (`Vm::classic_render_claim`).
struct RenderPairClaim {
    /// The VM holds its pair (`classic_render_pipe`).
    leased: bool,
    /// The claim a KICK took for the backlog worker's lease (`claim_classic_render_at_kick`).
    kept: Option<QuotaClaim>,
}

/// What `Vm::lock_classic_render` gives a Classic render.
pub(crate) enum ClassicRenderLock<'a> {
    /// The pair, locked for one render, and the reset generation it is clean for.
    Locked(MutexGuard<'a, Option<VmClassicRenderState>>, u64),
    /// The render is kept for the backlog worker, behind this fence if any: its pass slot's last
    /// job has not finished, or, without one, the pair needs preparing or the job's TA stamp and
    /// read cursors are still to follow its fence.
    Kept(Option<Fence>),
}

/// Whether a render initializes its pair's parameter buffer (`InitBM`): the pair's first render
/// since its allocators were written (`submitted`, the pair's UMA counter, is 0), the first after a
/// GPU recovery (`reset_changed`), or the first of another VM (`last_vm` is not `vm`).
pub(crate) const fn classic_initbm(
    submitted: u64,
    reset_changed: bool,
    last_vm: u32,
    vm: u32,
) -> bool {
    submitted == 0 || reset_changed || last_vm != vm
}

/// What a render whose pass slot's last job has `oldest` as the pair's oldest pending fence
/// (none once it signalled, while the job's TA stamp and read cursors follow) does: wait behind
/// it (`Some`), from a KICK always, or poll the slot (`None`), on the backlog worker only. A KICK
/// never waits.
pub(crate) fn classic_slot_gate(oldest: Option<Fence>, from_kick: bool) -> Option<Option<Fence>> {
    match oldest {
        Some(f) => Some(Some(f)),
        None if from_kick => Some(None),
        None => None,
    }
}

pub(crate) struct VmClassicRenderState {
    pub(crate) fw: Arc<Firmware>,
    pub(crate) pipe: KBox<ClassicRenderPipe>,
    pub(crate) stamp_slot: Arc<StampSlot>,
    pub(crate) last_render_had_initbm: bool,
    /// The pair counts against the owning file's share of Classic render pairs; the claim moves
    /// into the quarantine if the pair has to be kept out of use.
    claim: QuotaClaim,
}

struct VmInner {
    /// Dropped explicitly in `Vm::drop` once no ASID points at it, or leaked on purpose while
    /// firmware may still walk it.
    pt: ManuallyDrop<PgTable>,
    mappings: Mappings,
    /// The ASID the page tables are bound to. Changed only with this lock held, so a mapping
    /// change either sees the ASID it must invalidate or ends before the binding's own
    /// invalidation.
    binding: AsidBinding,
    /// The bound ASID counts against the share of the process whose queue bound it.
    binding_claim: Option<QuotaClaim>,
}

/// When a VM holds a hardware ASID: from the attach of its first queue to the detach of its
/// last, unless a firmware quarantine may still run work under it, which keeps it until the VM
/// is freed. Only a queue's work runs in a VM's context, so a VM without one holds none, as in
/// stock: G16 binds a VM's TTBAT slot with its first queue (g16/vm.rs:17-23, 509-530) and G17
/// leases a VM's execution context with its first queue (g17/runtime.rs:1582-1632). Every queue
/// holds a compute QID for its lifetime, so the VMs that hold an ASID never outnumber the
/// device's 32 queues and quarantines: the number of VMs is not bounded by the ASIDs.
#[derive(Debug)]
pub(crate) struct AsidBinding {
    /// The bound ASID, 0 for none (user ASIDs start at 1).
    asid: u32,
    queues: u32,
}

impl AsidBinding {
    pub(crate) const fn new() -> Self {
        Self { asid: 0, queues: 0 }
    }

    /// The bound ASID, 0 for none.
    #[inline]
    pub(crate) const fn asid(&self) -> u32 {
        self.asid
    }

    /// A queue attaches. The first binds an ASID with `bind`; on failure nothing changes.
    pub(crate) fn attach(&mut self, bind: impl FnOnce() -> Result<u32>) -> Result<u32> {
        if self.asid == 0 {
            self.asid = bind()?;
        }
        self.queues += 1;
        Ok(self.asid)
    }

    /// A queue detaches. When it was the last and the ASID is not `pinned` by a quarantine,
    /// the ASID goes back with `unbind`, which returns false when the TTBAT entry could not be
    /// cleared: the ASID is then kept, and given back by a later detach or when the VM is freed.
    /// Returns the ASID given back.
    pub(crate) fn detach(&mut self, pinned: bool, unbind: impl FnOnce(u32) -> bool) -> Option<u32> {
        self.queues = self.queues.saturating_sub(1);
        if self.queues != 0 || pinned || self.asid == 0 || !unbind(self.asid) {
            return None;
        }
        Some(core::mem::replace(&mut self.asid, 0))
    }
}

/// A queue's attachment to its VM (`Vm::attach_queue`) while the queue is being created: undone
/// when dropped, unless the created queue `keep`s it (and detaches itself when dropped).
pub(crate) struct QueueAttach(Option<Arc<Vm>>);

impl QueueAttach {
    /// `witnessed` and `names`: as `Vm::attach_queue` takes them.
    pub(crate) fn new(vm: Arc<Vm>, witnessed: u64, names: u64) -> Result<Self> {
        vm.attach_queue(witnessed, names)?;
        Ok(Self(Some(vm)))
    }

    pub(crate) fn keep(mut self) {
        self.0 = None;
    }
}

impl Drop for QueueAttach {
    fn drop(&mut self) {
        if let Some(vm) = self.0.take() {
            Vm::note_queue_detached(&vm, false);
        }
    }
}

/// Source of `Vm::uid`. 64 bits never wrap in practice, unlike the 32-bit UAPI VM id.
static NEXT_VM_UID: AtomicU64 = AtomicU64::new(1);

/// WorkNodes per VM: indices 0..63 (`0x40 + idx`, `idx == 63` never used).
pub(crate) const SKSM_WN_COUNT: usize = 63;

/// What a WorkNode waits on: the stamp of the last command sharing it retiring on `slot`, and
/// firmware counting `min_comp` completions, every kick of its commands, in the WorkNode (`comp`,
/// at `+0x0c`); or that command ending without the count, cancelled by a recovery or failed
/// (`StampSlot::settled_unfinished`). While `open`, the KICK that took it may still add commands
/// to it (stock's work-state lease, held by its submission: g17/context.rs:1166-1172). The
/// WorkNode is initialized again when it is next used, as stock does (g17/context.rs:163-178).
#[derive(Clone, Copy)]
pub(crate) struct WnLease {
    pub(crate) slot: *const StampSlot,
    pub(crate) stamp: u64,
    pub(crate) comp: *const u32,
    pub(crate) min_comp: u32,
    pub(crate) open: bool,
}

impl WnLease {
    fn completed(&self) -> bool {
        if self.open {
            return false;
        }
        // SAFETY: a queue gives back its leases (`release_sksm_wns_of`) before its stamp slot
        // and the graph holding the WorkNode can go away.
        unsafe {
            let slot = &*self.slot;
            slot.settled_unfinished(self.stamp)
                || (slot.retired_lockless() >= self.stamp
                    && u32::from_le(core::ptr::read_volatile(self.comp)) >= self.min_comp)
        }
    }
}

pub(crate) struct WnTable {
    claimed: u64,
    lease: [Option<WnLease>; SKSM_WN_COUNT],
}

impl WnTable {
    /// No WorkNode claimed.
    pub(crate) const fn new() -> Self {
        Self {
            claimed: 0,
            lease: [None; SKSM_WN_COUNT],
        }
    }

    /// `Vm::claim_sksm_wn` on this table.
    pub(crate) fn claim(&mut self, wn_next: &mut u32) -> Option<(usize, u32)> {
        for _ in 0..64 {
            let word = *wn_next;
            let next = word.wrapping_add(1);
            *wn_next = if next < 0x40 { 0x40 } else { next };
            let idx = (word & 63) as usize;
            if idx >= SKSM_WN_COUNT {
                continue;
            }
            let bit = 1u64 << idx;
            if self.claimed & bit != 0 {
                /* Claimed by a kick still preparing (no lease yet), or still in flight. */
                if !self.lease[idx].is_some_and(|l| l.completed()) {
                    continue;
                }
                self.lease[idx] = None;
            }
            self.claimed |= bit;
            return Some((idx, word));
        }
        None
    }

    /// `Vm::release_sksm_wn` on this table.
    pub(crate) fn release(&mut self, idx: usize) {
        if idx < SKSM_WN_COUNT {
            self.claimed &= !(1u64 << idx);
            self.lease[idx] = None;
        }
    }
}

// SAFETY: the leases' pointers stay valid while held (`WnLease::completed`); the table is only
// touched under its lock.
unsafe impl Send for WnTable {}

#[pin_data(PinnedDrop)]
pub(crate) struct Vm {
    pub(crate) id: u32,
    /// Unique for the driver's lifetime; decides whether pooled pages change owner.
    uid: u64,
    /// Lock-free copy of the bound ASID (`VmInner::binding`), stable while a queue is attached.
    asid: AtomicU32,
    /// The bound ASID's reuse generation (`Uat::alloc_asid`): the firmware's allocation
    /// generation of the context, stable while a queue is attached.
    asid_generation: AtomicU8,
    /// The bound ASID's binding generation (`Uat::alloc_asid`), which Classic commands carry.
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
    /// Ledger reservation covering the pinned status, scratch, and L0 page-table pages.
    _reservation: gem::MemReservation,
    /// Per-process / device-wide VM object quota claim.
    _vm_claim: QuotaClaim,
    owner_file: *mut bindings::drm_file,
    active_queues: AtomicU32,
    /// A firmware quarantine may hold this VM (set once, never cleared).
    quarantined: AtomicBool,
    /// The newest control-ring fence a user of this VM's ASID left (`note_asid_fence`): its ASID
    /// is handed out again only after firmware shows that progress, where another is free.
    asid_fence: AtomicU64,
    /// Userspace can no longer reach this VM: it was destroyed or its file was closed.
    user_released: AtomicBool,
    /// The VM's SKSM WorkNodes: indices are per address space, so every queue of the VM claims
    /// from this one table, and any of them takes back a lease whose command completed.
    #[pin]
    sksm_wn: SpinLock<WnTable>,
    classic_render_mapped_pair: AtomicU32,
    /// M5: the part of this VM's compact window its render graphs' grown target objects take VA
    /// from (`target.rs`). A leaf lock: held only to pick or give back a range.
    #[pin]
    target_window: Mutex<VaArena>,
    #[pin]
    classic_compute_state: Mutex<Option<KBox<VmClassicComputeState>>>,
    /// Set once `classic_compute_state` holds the VM's compute pool, mapped: a KICK checks it
    /// without the lock a first compute's allocation holds (`classic_compute_ready`).
    classic_compute_mapped: AtomicBool,
    /// Classic: the VM's SCS-capable compute units (`ensure_classic_scs`).
    #[pin]
    classic_scs: Mutex<Option<KBox<VmClassicScs>>>,
    /// The seeds of `classic_scs`'s pools once made and mapped, else 0: a KICK checks it without
    /// the lock their allocation holds (`classic_scs_seeds`).
    classic_scs_seeds: AtomicU32,
    /// Classic: the VM's SCS-capable render allocator (`ensure_classic_scs_render`).
    #[pin]
    classic_scs_render: Mutex<Option<KBox<ClassicScsRender>>>,
    /// Its seeds once made and mapped, else 0, and the pair its manager names, else `u32::MAX`
    /// (`classic_scs_render_ready`).
    classic_scs_render_seeds: AtomicU32,
    classic_scs_render_param: AtomicU32,
    #[pin]
    pub(crate) classic_render_pipe: Mutex<Option<VmClassicRenderState>>,
    /// Set, under `classic_render_pipe`, while a backlog worker prepares the pair without that
    /// lock (`prepare_unlocked`): a KICK keeps its render for the worker instead of waiting.
    classic_render_preparing: AtomicBool,
    /// Taken by backlog workers only, for a whole preparation: the VM's queues prepare its pair
    /// one at a time, and a KICK never waits for this.
    #[pin]
    classic_render_prep: Mutex<()>,
    /// Whether the VM holds its render pair, and the claim a KICK took for a pair the backlog
    /// worker leases (`claim_classic_render_at_kick`). A leaf lock but for the quota's, taken
    /// after `classic_render_pipe` where both are held.
    #[pin]
    classic_render_claim: Mutex<RenderPairClaim>,
    #[pin]
    inner: Mutex<VmInner>,
}

// SAFETY: `Vm` synchronizes page tables via per-VM `Mutex` and status page via volatile atomics.
unsafe impl Send for Vm {}
// SAFETY: All interior state is synchronized.
unsafe impl Sync for Vm {}

/// Whether an abandoned VM (released by userspace, no active queues, held by a firmware
/// quarantine) should have its user mappings rewritten to its scratch page immediately.
///
/// On SKSM (G17P / M5), closing a context with in-flight work sends a `ContextKill` to firmware;
/// evicting user BOs frees memory while the killed context drains. On Classic 27.2 there is no
/// `ContextKill`: quarantined pipes keep executing their submitted job until it finishes naturally
/// (or firmware recovery aborts a hang), so rewriting user mappings to the non-executable zeroed
/// scratch page while the job runs causes GPU page faults and resets. Classic keeps its mappings
/// until `Firmware::reclaim_quarantined_classic` drops the VM once the pipe drains.
#[inline]
pub(crate) const fn should_evict_abandoned_vm(
    is_classic: bool,
    user_released: bool,
    quarantined: bool,
    active_queues: u32,
) -> bool {
    !is_classic && user_released && quarantined && active_queues == 0
}

impl Vm {
    #[allow(clippy::too_many_arguments)]
    pub(crate) fn new(
        ddev: &AuroraDrmDevice,
        raw_dev: *mut bindings::device,
        owner_file: *mut bindings::drm_file,
        spec: &'static ChipSpec,
        uat: Arc<Uat>,
        quota: Arc<FileQuota>,
        vm_claim: QuotaClaim,
        ledger: &Arc<gem::Ledger>,
        file_mem: &Arc<gem::FileMem>,
        id: u32,
        req_kstart: u64,
        req_kend: u64,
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

        /* Charge the pinned status BO, scratch page, and L0 page table against the client/device
         * ledger before allocating them. */
        let reservation =
            gem::MemReservation::user_pinned(ledger, (3 * PAGE_SIZE) as u64, file_mem)?;

        let status_bo = gem::create_internal_bo(ddev, PAGE_SIZE, true)?;
        let status_mmap_offset = status_bo.create_mmap_offset()?;
        let status_vmap = status_bo.owned_vmap::<PAGE_SIZE>()?;

        /* Initialize RO VM status page */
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

        let (scratch_page_cpu, scratch_page_dma) = shim::pt_alloc(raw_dev).ok_or(ENOMEM)?;
        shim::clean_range(scratch_page_cpu, PAGE_SIZE);
        let pt = match PgTable::new_user(raw_dev) {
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
                quarantined: AtomicBool::new(false),
                asid_fence: AtomicU64::new(0),
                user_released: AtomicBool::new(false),
                sksm_wn <- new_spinlock!(WnTable::new()),
                classic_render_mapped_pair: AtomicU32::new(u32::MAX),
                target_window <- new_mutex!(VaArena::new(
                    target_arena_start(true),
                    target_arena_end(true),
                )),
                classic_compute_state <- new_mutex!(None),
                classic_compute_mapped: AtomicBool::new(false),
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
                    mappings: Mappings::new(),
                    binding: AsidBinding::new(),
                    binding_claim: None,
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

    /// Reserve `bytes` of GPU VA on an `align` boundary in this VM's grown-target window
    /// (`ENOMEM` when no free range holds them).
    pub(crate) fn alloc_window_va(&self, bytes: u64, align: u64) -> Result<u64> {
        self.target_window.lock().alloc(bytes, align)
    }

    /// Give back the grown-target window range at `gva`.
    pub(crate) fn free_window_va(&self, gva: u64) {
        self.target_window.lock().free(gva);
    }

    /// Bytes the grown-target window spans.
    pub(crate) fn window_bytes(&self) -> u64 {
        self.target_window.lock().bytes()
    }

    /// Bytes of the largest free range in the grown-target window.
    pub(crate) fn window_free(&self) -> u64 {
        self.target_window.lock().largest_free()
    }

    /// The ASID this VM's work runs under: stable while a queue is attached (`attach_queue`).
    #[inline]
    pub(crate) fn asid(&self) -> u32 {
        self.asid.load(Ordering::Acquire)
    }

    /// The bound ASID's reuse generation (`asid`), which names the VM's context to firmware.
    #[inline]
    pub(crate) fn asid_generation(&self) -> u8 {
        self.asid_generation.load(Ordering::Acquire)
    }

    /// The bound ASID's binding generation (`asid`), which names the root's incarnation to
    /// Classic firmware (stock `VmBind::generation`).
    #[inline]
    pub(crate) fn binding_generation(&self) -> u8 {
        self.binding_generation.load(Ordering::Acquire)
    }

    /// A Classic command of this VM goes to firmware with `binding_generation`
    /// (`Uat::mark_binding_published`).
    #[inline]
    pub(crate) fn mark_binding_published(&self) {
        self.uat.mark_binding_published(self.asid());
    }

    /// Invalidate `asid`, an ASID read under `inner`: none when the VM held none, since
    /// binding an ASID invalidates it whole and giving one back invalidated it already.
    #[inline]
    fn tlbi_bound(&self, asid: u32) {
        if asid != 0 {
            self.uat.tlbi_asid(asid);
        }
    }

    /// Invalidate `[va, va + size)` on `asid`, or emit `dsb sy` when unbound (`asid == 0`) so
    /// cleaned PTE writes reach the PoC before subsequent overwrites.
    #[inline]
    fn tlbi_range_or_dsb(&self, asid: u32, va: u64, size: u64) {
        if asid != 0 {
            self.uat.tlbi_range(asid, va, size);
        } else {
            shim::dsb_sy();
        }
    }

    /// A queue attaches to this VM. The first one binds the VM's page tables to an ASID
    /// (`AsidBinding`), which counts against the current process's share of ASIDs: the one given
    /// back longest ago that firmware's control-ring progress `witnessed` is past and that no
    /// pooled graph's record `names` (`uat::pick_asid`). `ENOSPC` when every ASID is held, or
    /// this process holds its share. Undone by `note_queue_detached`.
    pub(crate) fn attach_queue(&self, witnessed: u64, names: u64) -> Result {
        let mut g = self.inner.lock();
        let VmInner {
            pt,
            binding,
            binding_claim,
            ..
        } = &mut *g;
        let mut generation = None;
        let asid = binding.attach(|| {
            let claim = self.quota.claim(QuotaKind::Vm)?;
            let (asid, asid_generation, binding_generation) =
                self.uat.alloc_asid(pt.l1_dma, witnessed, names, self.uid)?;
            *binding_claim = Some(claim);
            generation = Some((asid_generation, binding_generation));
            Ok(asid)
        })?;
        if let Some((asid_generation, binding_generation)) = generation {
            self.asid_generation
                .store(asid_generation, Ordering::Release);
            self.binding_generation
                .store(binding_generation, Ordering::Release);
        }
        self.asid.store(asid, Ordering::Release);
        self.active_queues.fetch_add(1, Ordering::AcqRel);
        Ok(())
    }

    /// A queue detached: when it was the last and no quarantine may still run work in this
    /// VM, give its ASID back.
    fn detach_binding(&self) {
        let claim = {
            let mut g = self.inner.lock();
            let pinned = self.quarantined.load(Ordering::Acquire);
            let fence = self.asid_fence.load(Ordering::Acquire);
            if g.binding
                .detach(pinned, |asid| self.uat.free_asid(asid, fence))
                .is_none()
            {
                return;
            }
            self.asid.store(0, Ordering::Release);
            g.binding_claim.take()
        };
        drop(claim);
    }

    /// Claim the next WorkNode word from `wn_next` (`0x40, 0x41, ..., 0x7e, 0x80, ...`, skipping
    /// `idx == 63`) whose index no command of the VM holds: free, or leased by a command that
    /// completed, which is taken back here. Only the candidates are looked at, without any
    /// slot's IRQ-off lock (`StampSlot::retired_lockless`), so a claim costs one VM lock and
    /// usually one check. `release_sksm_wn` gives it back if the command never commits,
    /// `lease_sksm_wn` keeps it until the command completed. `None`: all 63 are in flight.
    pub(crate) fn claim_sksm_wn(&self, wn_next: &mut u32) -> Option<(usize, u32)> {
        self.sksm_wn.lock().claim(wn_next)
    }

    pub(crate) fn release_sksm_wn(&self, idx: usize) {
        self.sksm_wn.lock().release(idx);
    }

    /// A committed command holds WorkNode `idx` until `lease` says it completed.
    pub(crate) fn lease_sksm_wn(&self, idx: usize, lease: WnLease) {
        if idx < SKSM_WN_COUNT {
            self.sksm_wn.lock().lease[idx] = Some(lease);
        }
    }

    /// Another committed command, with `stamp`, shares the open WorkNode `idx`, whose commands
    /// now count `min_comp` kicks in all (stock `WorkStateLease::add_submitted_kicks`).
    pub(crate) fn extend_sksm_wn(&self, idx: usize, stamp: u64, min_comp: u32) {
        if let Some(lease) = self
            .sksm_wn
            .lock()
            .lease
            .get_mut(idx)
            .and_then(Option::as_mut)
        {
            lease.stamp = stamp;
            lease.min_comp = min_comp;
        }
    }

    /// No further command joins WorkNode `idx`: it goes back once its commands completed (stock
    /// drops a submission's work-state lease with it, g17/context.rs:1391-1400).
    pub(crate) fn close_sksm_wn(&self, idx: usize) {
        if let Some(lease) = self
            .sksm_wn
            .lock()
            .lease
            .get_mut(idx)
            .and_then(Option::as_mut)
        {
            lease.open = false;
        }
    }

    /// The fence of the pending command holding one of this VM's WorkNodes with the fewest
    /// commands of its queue ahead of it, to wait for when no WorkNode is free.
    pub(crate) fn sksm_wn_holder_fence(&self) -> Option<Fence> {
        let t = self.sksm_wn.lock();
        let ahead = |l: &WnLease| {
            // SAFETY: as in `WnLease::completed`.
            l.stamp
                .saturating_sub(unsafe { &*l.slot }.retired_lockless())
        };
        /* An open WorkNode goes back only once its KICK closed it, whatever its fences do. */
        let lease = t
            .lease
            .iter()
            .flatten()
            .filter(|l| !l.open && !l.completed())
            .min_by_key(|l| ahead(l))?;
        // SAFETY: as in `WnLease::completed`.
        unsafe { &*lease.slot }.pending_fence(lease.stamp)
    }

    /// Give back the WorkNodes the commands of `slot` lease: its queue goes away, after its
    /// work drained.
    pub(crate) fn release_sksm_wns_of(&self, slot: &StampSlot) {
        let mut t = self.sksm_wn.lock();
        for idx in 0..SKSM_WN_COUNT {
            if t.lease[idx].is_some_and(|l| core::ptr::eq(l.slot, slot)) {
                t.lease[idx] = None;
                t.claimed &= !(1u64 << idx);
            }
        }
    }

    /// Detach a queue from `vm`. `quarantine_vm` means the queue left a pipe or graph in a
    /// firmware quarantine that now holds `vm`. When the last queue detaches, the VM gives back
    /// its Classic render pair (quarantining it, which holds `vm` too, if its last job has not
    /// finished) and then its ASID, unless a quarantine holds the VM.
    pub(crate) fn note_queue_detached(vm: &Arc<Vm>, quarantine_vm: bool) {
        if quarantine_vm {
            vm.quarantined.store(true, Ordering::Release);
        }
        let prev = vm.active_queues.fetch_sub(1, Ordering::AcqRel);
        if prev == 1 {
            Self::release_classic_render(vm);
            vm.evict_if_abandoned();
        }
        vm.detach_binding();
    }

    /// Firmware may have seen this VM's ASID up to now: once given back, the ASID waits for the
    /// control-ring progress `fence` (`Firmware::control_fence`), as stock fences a returned
    /// application context by the firmware's progress when its last hold went
    /// (`ContextHold::drop`, mmu.rs:1669-1683).
    pub(crate) fn note_asid_fence(&self, fence: u64) {
        self.asid_fence.fetch_max(fence, Ordering::AcqRel);
    }

    /// A graph of a queue that keeps running went to a firmware quarantine holding `vm`.
    pub(crate) fn note_quarantine(&self) {
        self.quarantined.store(true, Ordering::Release);
    }

    /// Userspace can no longer reach `vm` (`VM_DESTROY` or file close).
    pub(crate) fn note_user_released(vm: &Arc<Vm>) {
        vm.user_released.store(true, Ordering::Release);
        vm.evict_if_abandoned();
    }

    /// A VM that userspace has released and no queue uses can still be held by a firmware
    /// quarantine, possibly for a long time. On SKSM its user mappings then go to its scratch
    /// page, so user BOs are freed now, while `TTB0[asid]` and the internal PTEs stay valid for
    /// firmware. Classic keeps user mappings live until the quarantined pipe drains and is
    /// reclaimed (`should_evict_abandoned_vm`). A VM userspace still holds is never evicted: its
    /// mappings are its owner's to change.
    fn evict_if_abandoned(&self) {
        if should_evict_abandoned_vm(
            self.spec.is_classic(),
            self.user_released.load(Ordering::Acquire),
            self.quarantined.load(Ordering::Acquire),
            self.active_queues.load(Ordering::Acquire),
        ) {
            self.evict_user_mappings_to_scratch();
        }
    }

    /// Wait up to 12 s for a Classic GPU recovery in progress to finish.
    fn wait_classic_recovery(fw: &Firmware) {
        if fw.is_classic_recovering() {
            for _ in 0..12_000 {
                if !fw.is_classic_recovering() || !fw.is_healthy() {
                    break;
                }
                kernel::time::delay::fsleep(kernel::time::Delta::from_millis(1));
            }
        }
    }

    /// Whether a Classic render pair's TA and FS queues have drained, at one look
    /// (`Firmware::classic_qstate_idle`). False means a job may still be running.
    fn classic_render_idle(st: &VmClassicRenderState) -> bool {
        // SAFETY: offsets lie within `rgraph` (`CL_R_GRAPH_BYTES` = 0x9000).
        unsafe {
            let ta = st.fw.classic_qstate_idle(
                st.pipe.rgraph.cpu.add(CL_R_TA_QSTATE_OFF),
                st.pipe.rgraph.cpu.add(CL_R_TA_USER_STAMP_OFF),
                st.pipe.last_target,
            );
            let fs = st.fw.classic_qstate_idle(
                st.pipe.rgraph.cpu.add(CL_R_FS_QSTATE_OFF),
                st.pipe.rgraph.cpu.add(CL_R_FS_USER_STAMP_OFF),
                st.pipe.last_target,
            );
            ta && fs
        }
    }

    /// End a drained Classic render pair's fences (`Firmware::finish_slot`): work its FS
    /// completion stamp shows finished retires as done, anything else is cancelled.
    fn retire_classic_render_slot(st: &mut VmClassicRenderState) {
        st.fw.finish_slot(st.pipe.fs_event_id);
        st.stamp_slot.detach_pages();
        st.pipe.stamp_base = st.stamp_slot.current_stamp();
    }

    /// Give back the VM's Classic render pair once no queue is attached. If its last job has
    /// not finished, the pair stays mapped here and out of use, and the firmware quarantine
    /// pins this VM (ASID and page tables) until the job is done or a GPU recovery retires it.
    fn release_classic_render(vm: &Arc<Vm>) {
        let _prep = vm.classic_render_prep.lock();
        let st = {
            let mut guard = vm.classic_render_pipe.lock();
            /* A queue that attached meanwhile keeps the pair. */
            if vm.active_queues.load(Ordering::Acquire) != 0 {
                return;
            }
            /* The pair goes, and with it a claim a KICK took for one never leased. */
            {
                let mut c = vm.classic_render_claim.lock();
                c.leased = false;
                drop(c.kept.take());
            }
            guard.take()
        };
        let Some(mut st) = st else {
            return;
        };
        let drained = Self::classic_render_idle(&st);
        if drained {
            Self::retire_classic_render_slot(&mut st);
        } else {
            /* The job may still run: its fences stay pending, and the pair's slot stays
             * registered so they end when it completes or a GPU recovery drops it. The
             * quarantine reclaim finishes the slot. */
            st.pipe.stamp_base = st.stamp_slot.current_stamp();
        }
        let VmClassicRenderState {
            fw, pipe, claim, ..
        } = st;
        if drained {
            if vm.classic_render_mapped_pair.load(Ordering::Acquire) != u32::MAX {
                vm.unmap_classic_render_ranges();
                vm.classic_render_mapped_pair
                    .store(u32::MAX, Ordering::Release);
            }
            fw.return_classic_render_pipe(pipe);
        } else {
            vm.quarantined.store(true, Ordering::Release);
            /* The pair keeps counting against this VM's file until it is reclaimed. */
            fw.quarantine_classic_render_pipe(pipe, vm.clone(), claim);
        }
    }

    /// Called before this VM leases a render pair, without its render lock (the reclaim takes
    /// it to unmap a pair). Gives back idle quarantined pairs. A pair this VM gave back while its
    /// last job was still running stays quarantined and mapped here, at the addresses every pair
    /// uses; another pair must not be mapped over it while that job may run. The lease waits
    /// until that pair is reclaimed: its job finishes, or a GPU recovery retires it (a recovery
    /// in progress reclaims when it ends, so none is polled meanwhile). A refused kick is a lost
    /// device to Mesa, so the wait has no time limit; a fatal signal ends it (EINTR), and so does
    /// firmware marked unhealthy with the pair still mapped (EIO, as the kick itself fails then).
    fn reclaim_before_lease(&self, fw: &Firmware) -> Result {
        fw.reclaim_quarantined_classic();
        while self.classic_render_mapped_pair.load(Ordering::Acquire) != u32::MAX {
            if !fw.is_healthy() {
                return Err(EIO);
            }
            if shim::cond_resched_or_fatal() {
                return Err(EINTR);
            }
            kernel::time::delay::fsleep(Delta::from_micros(crate::fw::CLASSIC_DRAIN_POLL_US));
            if !fw.is_classic_recovering() {
                fw.reclaim_quarantined_classic();
            }
        }
        Ok(())
    }

    /// Called when firmware reclaims this VM's quarantined render pair `pair_id`: unmap it.
    /// A VM leases no other pair while this one is still mapped (`reclaim_before_lease`).
    pub(crate) fn release_quarantined_classic_render(&self, pair_id: u32) {
        /* Serialized by the quarantined pair's unique ownership in `fw`: no other pair can be
         * leased or mapped while `classic_render_mapped_pair == pair_id` (`reclaim_before_lease`).
         * Unmap before clearing `classic_render_mapped_pair` without holding `classic_render_pipe`
         * so `classic_render_pipe` never nests `vm.inner`. */
        if self.classic_render_mapped_pair.load(Ordering::Acquire) == pair_id {
            self.unmap_classic_render_ranges();
            let _ = self.classic_render_mapped_pair.compare_exchange(
                pair_id,
                u32::MAX,
                Ordering::AcqRel,
                Ordering::Acquire,
            );
        }
    }

    /// Refuse user binds once userspace released the VM (checked under `inner`): a bind that
    /// raced with `VM_DESTROY` must not add mappings after an eviction to the scratch page.
    #[inline]
    fn check_user_reachable(&self) -> Result {
        if self.user_released.load(Ordering::Acquire) {
            return Err(ENOENT);
        }
        Ok(())
    }

    pub(crate) fn evict_user_mappings_to_scratch(&self) {
        let rw = uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_READ
            | uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_WRITE;
        let cached = uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_CACHED;
        let (evicted, asid) = {
            let mut g = self.inner.lock();
            let old = g.mappings.take_all();
            let asid = g.binding.asid();
            let mut downgraded = false;
            for (&va, m) in old.iter() {
                if m.prot & cached != 0 {
                    g.pt.reprot_user(va, m.size, m.prot & !cached);
                    downgraded = true;
                }
            }
            if downgraded {
                self.tlbi_bound(asid);
                if asid == 0 {
                    shim::dsb_sy();
                }
            }
            let scratch = self.scratch_page_dma;
            /* A listed mapping's tables exist: this rewrite cannot fail or stop half-way. */
            for (&va, m) in old.iter() {
                g.pt.write_user(va, m.size, rw, |_| scratch);
            }
            (old, asid)
        };
        if !evicted.is_empty() {
            self.tlbi_bound(asid);
            drop(evicted);
        }
    }

    #[inline]
    pub(crate) fn va_overlaps_reserved(
        spec: &ChipSpec,
        kstart: u64,
        kend: u64,
        va: u64,
        end: u64,
    ) -> bool {
        if va < kend && end > kstart {
            return true;
        }
        /* Classic & G17P internal aperture [0x70_0000_0000..0x71_0000_0000) (all non-M5 chips) */
        if !spec.is_m5_family() && va < DEFAULT_KERNEL_HOLE_END && end > DEFAULT_KERNEL_HOLE_START {
            return true;
        }
        /* SKSM (G17P & M5) render compact internal window: the render graphs' slices from
         * 0x10_0200_0000 (`target_arena_start`) and the grown-target arena above them, to
         * 0x10_8000_0000 on G17P and 0x11_0000_0000 on M5 (`target.rs`). */
        if !spec.is_classic()
            && va < target_arena_end(spec.is_m5_family())
            && end > SKSM_COMPACT_RESV_START
        {
            return true;
        }
        /* M5 compute & render auxiliary USC pool + canonical control ring apertures */
        if spec.is_m5_family()
            && ((va < M5_COMP_RESV_END && end > M5_COMP_RESV_START)
                || (va < M5_REND_RESV_END && end > M5_REND_RESV_START)
                || (va < M5_CANONICAL_RESV_END && end > M5_CANONICAL_RESV_START))
        {
            return true;
        }
        false
    }

    #[inline]
    pub(crate) fn validate_user_prot(prot: u32, require_access: bool) -> Result {
        if (prot & !VALID_VM_PROT) != 0 {
            return Err(EINVAL);
        }
        if require_access
            && (prot
                & (uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_READ
                    | uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_WRITE))
                == 0
        {
            return Err(EINVAL);
        }
        Ok(())
    }

    #[inline]
    fn validate_va(&self, va: u64, size: u64) -> Result {
        let mask = (PAGE_SIZE as u64) - 1;
        if size == 0 || (va & mask) != 0 || (size & mask) != 0 {
            return Err(EINVAL);
        }
        let end = va.checked_add(size).ok_or(EINVAL)?;
        if va < self.spec.vm_start || end > self.spec.vm_end {
            return Err(EINVAL);
        }
        if Self::va_overlaps_reserved(self.spec, self.kernel_start, self.kernel_end, va, end) {
            return Err(EINVAL);
        }
        Ok(())
    }

    #[inline]
    fn free_reclaimed_l3(&self, freed: &mut KVec<(*mut u8, u64)>) {
        for &(cpu, dma) in freed.iter() {
            shim::dma_free(self.raw_dev, PAGE_SIZE, cpu, dma);
        }
        freed.clear();
    }

    #[inline]
    fn validate_bo_prot(bo: &AuroraBo, prot: u32) -> Result {
        if (bo.flags & uapi::drm_aurora_gem_flags_DRM_AURORA_GEM_USERPTR_RO) != 0
            && (prot & uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_WRITE) != 0
        {
            return Err(EACCES);
        }
        Ok(())
    }

    #[inline]
    fn effective_bo_prot(bo: &AuroraBo, prot: u32) -> u32 {
        /* Shared / PRIME / scanout and userptr BOs must stay coherent-uncached (stock
         * `allows_cached_user_bind`, gem.rs). */
        if (bo.flags & uapi::drm_aurora_gem_flags_DRM_AURORA_GEM_VM_PRIVATE) == 0
            || bo.userptr.is_some()
        {
            prot & !uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_CACHED
        } else {
            prot
        }
    }

    /// Map `size` bytes of `bo` at `va`: a one-op `bind_batch`.
    #[allow(clippy::too_many_arguments)]
    pub(crate) fn bind_bo(
        &self,
        bound_dev: &Device<Bound>,
        bo: &ARef<AuroraBo>,
        va: u64,
        bo_offset: u64,
        size: u64,
        prot: u32,
        single_page: bool,
    ) -> Result {
        let op = uapi::drm_aurora_vm_bind_op {
            op: if single_page {
                uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_MAP_SINGLE_PAGE
            } else {
                uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_MAP
            },
            prot,
            bo_offset,
            va,
            size,
            ..Default::default()
        };
        self.bind_batch(bound_dev, &[(op, Some(bo.clone()))])
    }

    /// Apply a VM_BIND batch under one VM lock.
    ///
    /// Every op is validated and its pages resolved first. Under the lock, every table the
    /// batch writes into is allocated (`PgTable::prepare`); only then are leaf entries and the
    /// mapping list changed, in a pass that cannot fail or stop on a signal. A failed batch
    /// therefore changes nothing a client can observe. The batch's whole span is invalidated
    /// (Apple UAT caches negative translations, so fresh maps need it too), and emptied tables
    /// and replaced BO references are released only after that.
    pub(crate) fn bind_batch(
        &self,
        bound_dev: &Device<Bound>,
        ops: &[(uapi::drm_aurora_vm_bind_op, Option<ARef<AuroraBo>>)],
    ) -> Result {
        if ops.is_empty() {
            return Ok(());
        }
        let trace = shim::trace_vm_bind_enabled();
        /* The pages each map op maps: on the stack for a small batch, as most are. */
        const STACK_OPS: usize = 8;
        let mut stack: [Option<gem::BoPages<'_>>; STACK_OPS] = core::array::from_fn(|_| None);
        let mut heap: KVVec<Option<gem::BoPages<'_>>> = KVVec::new();
        let pages = if ops.len() <= STACK_OPS {
            stack.get_mut(..ops.len()).ok_or(EINVAL)?
        } else {
            heap.reserve(ops.len(), GFP_KERNEL)?;
            for _ in 0..ops.len() {
                heap.push(None, GFP_KERNEL)?;
            }
            &mut heap[..]
        };
        for ((op, bo_opt), slot) in ops.iter().zip(pages.iter_mut()) {
            self.validate_va(op.va, op.size)?;
            *slot = match op.op {
                uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_MAP
                | uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_MAP_SINGLE_PAGE => {
                    let single_page = op.op
                        == uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_MAP_SINGLE_PAGE;
                    Self::validate_user_prot(op.prot, true)?;
                    let bo = bo_opt.as_ref().ok_or(EINVAL)?;
                    Self::validate_bo_prot(bo, op.prot)?;
                    Some(gem::bo_pages(
                        bo,
                        bound_dev,
                        op.bo_offset,
                        op.size,
                        single_page,
                    )?)
                }
                uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_MAP_ZERO
                | uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_MAP_SCRATCH
                | uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_UNMAP => {
                    Self::validate_user_prot(op.prot, false)?;
                    None
                }
                _ => return Err(EINVAL),
            };
        }

        /* Sum op pages (`validate_va` rejected zero, unaligned, and overflowing ranges). */
        let total_pages = ops.iter().fold(0u64, |n, (op, _)| {
            n.saturating_add(op.size / PAGE_SIZE as u64)
        });
        /* `aurora_vm_bind` stages 2-8: the batch's op count and bytes / page size. */
        let stage = |phase: u8, value: u64, res: Option<&Result>| {
            if trace {
                let err = res
                    .and_then(|r| r.as_ref().err())
                    .map_or(0, |e| e.to_errno());
                shim::trace_vm_bind(phase, ops.len() as u32, total_pages, value, err);
            }
        };
        stage(2, total_pages.saturating_mul(PAGE_SIZE as u64), None);

        let mut dropped: KVVec<ARef<AuroraBo>> = KVVec::new();
        let (res, mut freed_l3) = {
            let mut g = self.inner.lock();
            stage(3, 0, None);
            g.pt.trace_clean = trace;
            let res = self.apply_batch(&mut g, ops, pages, &mut dropped, &stage);
            g.pt.trace_clean = false;
            g.mappings.trim();
            for (op, _) in ops {
                g.pt.reclaim_empty(op.va, op.size);
            }
            stage(6, 0, None);
            /* Invalidate every op's range, on every path, under the lock that orders it with
             * the binding: unbound, the tables are walked under no ASID, and binding one
             * invalidates it whole. Fall back to a single full-ASID invalidation when the
             * batch has more than 16 ops or the sum of op sizes exceeds 2048 pages (32 MiB),
             * not merely because two small ops sit far apart. Emptied tables are reused or
             * freed only after this. */
            let asid = g.binding.asid();
            if asid != 0 {
                if ops.len() > 16 || total_pages > 2048 {
                    self.uat.tlbi_asid(asid);
                } else {
                    for (op, _) in ops {
                        self.uat.tlbi_range(asid, op.va, op.size);
                    }
                }
            }
            stage(7, u64::from(asid), None);
            let freed = g.pt.take_freed_pt();
            (res, g.pt.keep_spare(freed))
        };
        self.free_reclaimed_l3(&mut freed_l3);
        drop(dropped);
        stage(8, 0, Some(&res));
        res
    }

    /// The fallible prepare pass of `bind_batch`, then its commit, which cannot fail. On error
    /// nothing a client can observe changed. BO references of the mappings the batch removes go
    /// to `dropped`.
    fn apply_batch(
        &self,
        g: &mut VmInner,
        ops: &[(uapi::drm_aurora_vm_bind_op, Option<ARef<AuroraBo>>)],
        pages: &[Option<gem::BoPages<'_>>],
        dropped: &mut KVVec<ARef<AuroraBo>>,
        stage: &dyn Fn(u8, u64, Option<&Result>),
    ) -> Result {
        self.check_user_reachable()?;
        /* Each op inserts at most two mappings: itself and one split remainder. A mapping
         * the batch removes overlaps an op now, or an earlier op of the batch inserted it. */
        let mut maps = 0usize;
        let mut removable = 0usize;
        let mut any_cached = false;
        for (op, _) in ops {
            maps += usize::from(matches!(
                op.op,
                uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_MAP
                    | uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_MAP_SINGLE_PAGE
            ));
            let (ov, ov_cached) = g.mappings.count_overlapping_cached(op.va, op.size);
            removable = removable.saturating_add(ov);
            any_cached |= ov_cached;
        }
        let inserts = ops.len().saturating_add(maps);
        /* A single op removes only mappings that overlapped it before it. */
        let later = if ops.len() > 1 { inserts } else { 0 };
        dropped.reserve(removable.saturating_add(later), GFP_KERNEL)?;
        g.mappings.reserve(inserts, GFP_KERNEL_ACCOUNT)?;

        /* `MAP_ZERO` and `MAP_SCRATCH` map every page to one leaf: whole 32 MiB slots link a
         * constant table of it (`PgTable::write_const`). An unmap that clears part of a slot needs
         * a table of the slot's own; in a batch, an earlier op may link a constant table there. */
        let zero_pte = encode_user_pte(
            self.uat.zero_page_dma,
            uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_READ,
        );
        let scratch_pte = encode_user_pte(
            self.scratch_page_dma,
            uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_READ
                | uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_WRITE,
        );
        let batch = ops.len() > 1;
        ops.iter().try_for_each(|(op, _)| {
            /* A batch can be killed between its ops here, before anything is written;
             * the write pass below never stops (stock pgtable.rs:1225-1263). */
            if shim::cond_resched_or_fatal() {
                return Err(EINTR);
            }
            match op.op {
                uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_UNMAP => {
                    g.pt.prepare_clear(op.va, op.size, batch)
                }
                uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_MAP_ZERO => {
                    g.pt.prepare_const(op.va, op.size, CONST_ZERO, zero_pte)
                }
                uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_MAP_SCRATCH => {
                    g.pt.prepare_const(op.va, op.size, CONST_SCRATCH, scratch_pte)
                }
                _ => g.pt.prepare(op.va, op.size),
            }
        })?;
        stage(4, 0, None);
        g.pt.clean_ticks = 0;

        /* Stock requires downgrading GPU-cached user leaves to uncached + TLBI before clearing or
         * overwriting them (`unmap_gpuva`, mmu.rs:1112-1160; remap hole, :1020-1045). Runs only
         * after all fallible checks above succeeded and only when cached mappings actually overlap
         * (zero extra overhead on uncached/zero/sparse ops). */
        let cached_bit = uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_CACHED;
        let asid = g.binding.asid();
        if any_cached {
            let mut dg_lo = u64::MAX;
            let mut dg_hi = 0u64;
            for (op, _) in ops {
                if let Some((lo, hi)) =
                    downgrade_cached_range(&mut g.pt, &mut g.mappings, op.va, op.size)
                {
                    dg_lo = dg_lo.min(lo);
                    dg_hi = dg_hi.max(hi);
                }
            }
            if dg_lo < dg_hi {
                self.tlbi_range_or_dsb(asid, dg_lo, dg_hi - dg_lo);
            }
        }

        /* Bounding box of cached mappings inserted by earlier ops in this same batch, so an
         * intra-batch cached-map followed by an overlapping unmap/overwrite still downgrades. */
        let mut batch_cached: Option<(u64, u64)> = None;
        let mut breaks = BindBreaks::default();
        for ((op, bo_opt), pages) in ops.iter().zip(pages) {
            if let Some((bc_lo, bc_hi)) = batch_cached {
                let op_end = op.va + op.size;
                if op.va < bc_hi && op_end > bc_lo {
                    if let Some((lo, hi)) =
                        downgrade_cached_range(&mut g.pt, &mut g.mappings, op.va, op.size)
                    {
                        self.tlbi_range_or_dsb(asid, lo, hi - lo);
                    }
                }
            }
            let unmap = op.op == uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_UNMAP;
            if let Some((va, size)) = breaks.clear(&mut g.pt, op.va, op.size, unmap) {
                self.tlbi_range_or_dsb(asid, va, size);
            }
            let mapped_bo = match op.op {
                uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_MAP => {
                    let prot = bo_opt
                        .as_ref()
                        .map_or(op.prot, |b| Self::effective_bo_prot(b, op.prot));
                    if let Some(pages) = pages {
                        let mut stream = pages.stream();
                        g.pt.write_user(op.va, op.size, prot, |i| stream.page(i));
                    }
                    Some((prot, false))
                }
                uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_MAP_SINGLE_PAGE => {
                    let prot = bo_opt
                        .as_ref()
                        .map_or(op.prot, |b| Self::effective_bo_prot(b, op.prot));
                    if let Some(pages) = pages {
                        let page = pages.stream().page(0);
                        g.pt.write_user(op.va, op.size, prot, |_| page);
                    }
                    Some((prot, true))
                }
                /* Read-only zero page; read-write scratch page; never GPU-cached. */
                uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_MAP_ZERO => {
                    g.pt.write_const(op.va, op.size, CONST_ZERO);
                    None
                }
                uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_MAP_SCRATCH => {
                    g.pt.write_const(op.va, op.size, CONST_SCRATCH);
                    None
                }
                _ => None, // UNMAP was cleared above.
            };
            g.mappings.clear(op.va, op.size, dropped);
            if let Some((prot, single_page)) = mapped_bo {
                if prot & cached_bit != 0 {
                    let op_end = op.va + op.size;
                    batch_cached = Some(match batch_cached {
                        Some((lo, hi)) => (lo.min(op.va), hi.max(op_end)),
                        None => (op.va, op_end),
                    });
                }
                g.mappings.insert(
                    op.va,
                    VmMapping {
                        size: op.size,
                        bo_offset: op.bo_offset,
                        prot,
                        single_page,
                        _bo: bo_opt.clone(),
                    },
                );
            }
        }
        stage(5, g.pt.clean_ticks, None);
        Ok(())
    }

    /// Zero the first `len` bytes of `bo` page by page (no vmap of the whole BO). Fails if the
    /// pages cannot be pinned, so callers never hand unscrubbed pages to another VM.
    fn zero_internal(mem: &PinnedPages, len: usize) -> Result {
        mem.zero(0, len)
    }

    /// Seed a UMA freelist (8192 x 4 KiB pages of the 32 MiB pool at `pool_gva`) and its page
    /// list (16 x 2 MiB rows), as a freshly created pool has them: the whole of both objects,
    /// encoded in place a few KiB at a time (`classic_uma_seed_qword`), as stock seeds a UMA
    /// pool in its objects in small chunks (`init_uma_pool`, `init_uma_rows`,
    /// g16/slots.rs:208-238). It used to encode both into kvmalloc'd temporaries first: the
    /// 128 KiB one tried a high-order allocation, which wakes kswapd and kcompactd when it fails,
    /// then fell back to vmalloc and vfree, on a VM's first compute.
    pub(crate) fn seed_uma_tables(
        state: &PinnedPages,
        list: &PinnedPages,
        pool_gva: u64,
    ) -> Result {
        const CHUNK: usize = 0x1000;
        let mut chunk: KVec<u8> = KVec::with_capacity(CHUNK, GFP_KERNEL)?;
        chunk.resize(CHUNK, 0, GFP_KERNEL)?;
        for (mem, bytes, is_list) in [
            (state, COMPUTE_STATE_BYTES, false),
            (list, COMPUTE_LIST_BYTES, true),
        ] {
            let mut at = 0usize;
            while at < bytes {
                let n = (bytes - at).min(CHUNK);
                for i in 0..n / 8 {
                    put_u64(
                        &mut chunk,
                        i * 8,
                        classic_uma_seed_qword(is_list, at / 8 + i, pool_gva),
                    );
                }
                mem.write(at, &chunk[..n])?;
                at += n;
            }
        }
        Ok(())
    }

    /// Encode a fresh Classic render UMA manager into `d` (its whole page): slot `uma_slot`, the
    /// freelist at `R_STATE_GVA` (an entry per 8 bytes of the state BO, `UMA_SEEDS` of them
    /// seeds, all available) and the pool table at `R_LIST_GVA`, counter at `counter_va`. Every
    /// other byte is zero, so none of the cursors firmware keeps here survives.
    pub(crate) fn encode_classic_uma_manager(
        d: &mut [u8],
        desc_va: u64,
        uma_slot: u32,
        counter_va: u64,
    ) {
        d.fill(0);
        put_u64(d, 0x00, desc_va);
        put_u32(d, 0x08, uma_slot);
        put_u32(d, 0x10, 2);
        put_u64(d, 0x14, R_STATE_GVA);
        put_u32(d, 0x1c, (COMPUTE_STATE_BYTES / 8) as u32);
        put_u32(d, 0x24, UMA_SEEDS as u32);
        put_u32(d, 0x2c, UMA_SEEDS as u32);
        put_u64(d, 0x30, R_LIST_GVA);
        put_u32(d, 0x40, 4);
        put_u32(d, 0x48, 128);
        put_u64(d, 0x4c, counter_va);
        put_u32(d, 0x84, 1);
        put_u32(d, 0x94, 2);
    }

    /// Encode the Classic PB block list (one record per 128 KiB block of the PB heap) into `bb`.
    pub(crate) fn encode_classic_pb_block_list(bb: &mut [u8]) {
        let pb_compact = PB_HEAP_GVA - 0x10_0000_0000;
        bb.fill(0);
        for b in 0..PB_HEAP_BLOCKS {
            let rec = (pb_compact + u64::from(b) * 0x20000) / 0x8000;
            put_u64(bb, (b as usize) * 8, rec);
        }
    }

    /// Write every allocator object of a Classic render pair's pool as a new pool has it: the
    /// render UMA freelist and pool table, UMA manager, counter and aux page, and the PB page
    /// list, block list, block control, counter and manager. Firmware takes UMA seeds from the
    /// freelist at cursors it keeps in the manager, so the freelist is only ever rewritten
    /// together with its manager, as drm/asahi's G15 `Pools::init` does; these objects are
    /// mapped uncached for the firmware, so no cached copy is written back over them. With
    /// `uma_submitted` back at 0 the next render runs InitBM, as a new pool's first render does.
    /// Runs when the pool is created and, with the pair drained and idle for
    /// `CLASSIC_REINIT_IDLE`, before it is mapped into another VM.
    fn init_classic_render_allocators(rp: &ClassicRenderPool) -> Result {
        Self::seed_uma_tables(&rp.uma_state, &rp.uma_list, R_POOL_GVA)?;
        Self::seed_pb_page_list(&rp.pb_pages_fw);
        // SAFETY: `pb_blocks_fw` is a 0x8000-byte and every other object a 16 KiB coherent DMA
        // allocation; the pair is idle and only its holder writes it: the leasing VM under its
        // `classic_render_pipe`, the worker preparing it outside that lock (`prepare_unlocked`),
        // or the scrub worker that checked it out (`Firmware::run_classic_scrub`).
        unsafe {
            Self::encode_classic_uma_manager(
                core::slice::from_raw_parts_mut(rp.uma_desc_fw.cpu, PAGE_SIZE),
                rp.uma_desc_fw.gpu_va,
                33 + rp.parameter_id,
                rp.uma_submitted_fw.gpu_va,
            );
            core::ptr::write_bytes(rp.uma_submitted_fw.cpu, 0, PAGE_SIZE);
            core::ptr::write_bytes(rp.uma_aux_fw.cpu, 0, PAGE_SIZE);
            Self::encode_classic_pb_block_list(core::slice::from_raw_parts_mut(
                rp.pb_blocks_fw.cpu,
                0x8000,
            ));
            let rr = core::slice::from_raw_parts_mut(rp.pb_ring_fw.cpu, PAGE_SIZE);
            rr.fill(0);
            put_u32(rr, 0, PB_HEAP_BLOCKS);
            put_u32(rr, 4, PB_HEAP_BLOCKS);
            let cc = core::slice::from_raw_parts_mut(rp.pb_counter_fw.cpu, PAGE_SIZE);
            cc.fill(0);
            put_u64(cc, 0, 1);
            let mm = core::slice::from_raw_parts_mut(rp.pb_mgr_fw.cpu, PAGE_SIZE);
            mm.fill(0);
            crate::cmd::encode_classic_pb_manager(
                mm,
                rp.is_g15_abi,
                rp.parameter_id,
                rp.pb_pages_fw.gpu_va,
                R_PB_PAGES_GVA,
                rp.pb_blocks_fw.gpu_va,
                rp.pb_ring_fw.gpu_va,
                rp.pb_counter_fw.gpu_va,
                PB_HEAP_BLOCKS,
            );
        }
        for obj in [
            &rp.uma_desc_fw,
            &rp.uma_submitted_fw,
            &rp.uma_aux_fw,
            &rp.pb_blocks_fw,
            &rp.pb_ring_fw,
            &rp.pb_counter_fw,
            &rp.pb_mgr_fw,
        ] {
            obj.clean_all();
        }
        rp.uma_submitted.store(0, Ordering::Release);
        rp.last_vm_id.store(0, Ordering::Release);
        shim::dsb_sy();
        Ok(())
    }

    /// Sleep out what is left of `CLASSIC_REINIT_IDLE` since a render pair went idle (`since`;
    /// `None` for a pair never given back), before its allocators are rewritten for another VM.
    /// Process context, holding only this VM's render lock and the kicking queue's lock: neither
    /// is taken in interrupt context, and GPU recovery takes a VM's render lock only to unmap a
    /// quarantined pair, which a VM leasing a pair does not have (`reclaim_before_lease`).
    pub(crate) fn wait_classic_reinit_idle(since: Option<Instant<Monotonic>>) {
        if let Some(since) = since {
            let left = CLASSIC_REINIT_IDLE - since.elapsed();
            if left > Delta::ZERO {
                kernel::time::delay::fsleep(left);
            }
        }
    }

    /// Seed the Classic PB page list (2048 x u32 32 KiB page records of the PB heap).
    fn seed_pb_page_list(pb_pages_fw: &FwObj) {
        let pb_compact = PB_HEAP_GVA - 0x10_0000_0000;
        // SAFETY: `pb_pages_fw.cpu` is a 0x8000-byte coherent DMA object.
        let pp = unsafe { core::slice::from_raw_parts_mut(pb_pages_fw.cpu, 0x8000) };
        pp.fill(0);
        for i in 0..(PB_HEAP_BLOCKS * 4) {
            let rec = ((pb_compact + u64::from(i) * 0x8000) / 0x8000) as u32;
            put_u32(pp, (i as usize) * 4, rec);
        }
        pb_pages_fw.clean_all();
    }

    /// Lazily create the Classic compute UMA manager and its private TTB0 backing pages.
    /// Every VM owns its own physical compute pool pages — zero cross-VM sharing. On the backlog
    /// worker: about 32 MiB allocated, zeroed and mapped, which a KICK never does
    /// (`classic_compute_ready`). Beyond stock's G16, which makes its pool, of the same size, in
    /// its submit (`SharedComputeUma::new` from `Cache::prepare`, g16/resources.rs:2585-2610;
    /// `POOL_BYTES`, g16/hw.rs:1644).
    pub(crate) fn ensure_classic_compute_mapped(
        &self,
        ddev: &AuroraDrmDevice<kernel::drm::Registered>,
        fw: &Arc<Firmware>,
    ) -> Result {
        let _prep = self.classic_render_prep.lock();
        if self.classic_compute_ready() {
            return Ok(());
        }
        let bound_dev: &Device<Bound> = ddev.as_ref().as_ref();
        /* A kernel object: counted towards the device's limit, never refused (`gem::Ledger`). */
        let charge = ddev.registration_data_with(|reg| {
            gem::MemReservation::kernel(&reg.ledger, CLASSIC_COMPUTE_VM_BYTES as u64)
        });
        let dev = bound_dev.as_raw();
        let pool = PinnedPages::new(dev, COMPUTE_POOL_BYTES)?;
        let pool_state = PinnedPages::new(dev, COMPUTE_STATE_BYTES)?;
        let page_list = PinnedPages::new(dev, COMPUTE_LIST_BYTES)?;
        let preempt = PinnedPages::new(dev, COMPUTE_PREEMPT_BYTES)?;
        let context_store = PinnedPages::new(dev, COMPUTE_CTX_STORE_BYTES)?;

        /* Seed this VM's private pool_state (8192 x 4 KiB freelist entries) & page_list (16 x 2 MiB rows) */
        Self::seed_uma_tables(&pool_state, &page_list, C_POOL_GVA)?;

        /* Write-combined, as stock g16's per-VM objects (g16/object.rs:695-885). */
        let aux_fw = fw.alloc_fw_obj_wc_nosync(COMPUTE_AUX_BYTES, true)?;
        let page = fw.alloc_fw_obj_wc_nosync(PAGE_SIZE, false)?;
        let its_fw = fw.alloc_fw_obj_wc_nosync(PAGE_SIZE, false)?;
        fw.sync_and_tlbi_fw();
        // SAFETY: this new coherent page is private until the first submission.
        unsafe {
            init_classic_base_manager(
                core::slice::from_raw_parts_mut(page.cpu, UMA_COUNTER_OFF + 8),
                page.gpu_va,
            );
        }
        page.clean_range(0, 0x200);
        its_fw.clean_all();
        aux_fw.clean_all();

        /* Box the backing objects before mapping them, so nothing can fail between the
         * mapping and handing ownership to this VM. */
        let state = KBox::new(
            VmClassicComputeState {
                manager: Arc::new(ClassicScsFw { page }, GFP_KERNEL)?,
                its_fw,
                submitted: 0,
                _charge: charge,
                pool,
                pool_state,
                page_list,
                preempt,
                context_store,
                aux_fw,
            },
            GFP_KERNEL,
        )?;

        let map_res: Result<u32> = (|| {
            let mut g = self.inner.lock();
            /* In `CLASSIC_COMPUTE_CLIENT_RANGES` order, which teardown unmaps. */
            for (&range, pages) in CLASSIC_COMPUTE_CLIENT_RANGES.iter().zip([
                state.pool.pages(),
                state.pool_state.pages(),
                state.page_list.pages(),
                state.preempt.pages(),
                state.context_store.pages(),
                state.aux_fw.pages.as_slice(),
            ]) {
                Self::map_within(&mut g.pt, range, range.0, pages)?;
            }
            Ok(g.binding.asid())
        })();
        match map_res {
            Ok(asid) => self.tlbi_bound(asid),
            Err(e) => {
                /* Unmap (with TLBI) before `state` frees the pages. */
                self.unmap_internal_ranges(&CLASSIC_COMPUTE_CLIENT_RANGES);
                return Err(e);
            }
        }
        *self.classic_compute_state.lock() = Some(state);
        self.classic_compute_mapped.store(true, Ordering::Release);
        Ok(())
    }

    /// Whether the VM's Classic compute pool is made and mapped (`ensure_classic_compute_mapped`):
    /// until it is, a KICK keeps the VM's first compute, and the rest of the KICK, for the backlog
    /// worker, which makes it (`Queue::prebuild`).
    pub(crate) fn classic_compute_ready(&self) -> bool {
        self.classic_compute_mapped.load(Ordering::Acquire)
    }

    /// Publish this VM's next submission count and lease the matching manager page.
    pub(crate) fn commit_classic_compute_pool(
        &self,
    ) -> Result<(ClassicComputePoolRefs, Arc<ClassicScsFw>)> {
        let mut guard = self.classic_compute_state.lock();
        let p = (*guard).as_mut().ok_or(ENODEV)?;
        p.submitted = p.submitted.wrapping_add(1);
        let page = &p.manager.page;
        // SAFETY: the counter is inside the page, serialized by this lock. The
        // kick orders this write with the work before publishing either.
        unsafe {
            core::ptr::write_volatile(
                page.cpu.add(UMA_COUNTER_OFF).cast::<u64>(),
                p.submitted.to_le(),
            );
        }
        Ok((
            ClassicComputePoolRefs {
                pool_state_gva: C_STATE_GVA,
                page_list_gva: C_LIST_GVA,
                preempt_gva: C_PREEMPT_GVA,
                aux_gva: C_AUX_GVA,
                context_store_gva: C_CTX_STORE_GVA,
                aux_fw: p.aux_fw.gpu_va,
                descriptor_fw: page.gpu_va,
                counter_fw: page.gpu_va + UMA_COUNTER_OFF as u64,
                its_fw: p.its_fw.gpu_va,
                uma_slot: 1,
            },
            p.manager.clone(),
        ))
    }

    /// The seeds of the VM's Classic SCS-capable pools once made and mapped
    /// (`ensure_classic_scs`), else 0: until then a KICK keeps a command with scratch, and the
    /// rest of the KICK, for the backlog worker, which makes them.
    pub(crate) fn classic_scs_seeds(&self) -> u32 {
        self.classic_scs_seeds.load(Ordering::Acquire)
    }

    /// Make the VM's Classic SCS-capable compute units with pools of `seeds`, and map them, on
    /// the backlog worker, unless the VM has them: stock makes them at the VM's first job with
    /// scratch (`ComputeUnitSet::new_scs`, g16/resources.rs:1157-1190, 2626-2645), on its
    /// first two healthy compute ledger indices (`pick_scs_compute_slots`, 1352-1388), whose
    /// UMA slots are 1 and 2. A pool of 190 MiB on an 18-core M3 Pro is allocated, seeded and
    /// mapped here, which a KICK never does.
    pub(crate) fn ensure_classic_scs(
        &self,
        ddev: &AuroraDrmDevice<kernel::drm::Registered>,
        fw: &Arc<Firmware>,
        seeds: u32,
    ) -> Result {
        use crate::rt::classic;
        let _prep = self.classic_render_prep.lock();
        if self.classic_scs_seeds() != 0 {
            return Ok(());
        }
        /* Stock `Placement::check` (g16/slots.rs:184-200). */
        if seeds <= classic::BASE_SEEDS
            || seeds % classic::SEEDS_PER_ROW != 0
            || seeds > classic::MAX_SCS_SEEDS
        {
            return Err(E2BIG);
        }
        let pool_bytes = usize::try_from(u64::from(seeds) * classic::SEED_BYTES)?;
        let freelist_bytes = usize::try_from(classic::freelist_bytes(seeds))?;
        let unit_bytes = pool_bytes
            + freelist_bytes
            + COMPUTE_LIST_BYTES
            + COMPUTE_PREEMPT_BYTES
            + COMPUTE_CTX_STORE_BYTES;
        /* A kernel object: counted towards the device's limit, never refused (`gem::Ledger`). */
        let charge = ddev.registration_data_with(|reg| {
            gem::MemReservation::kernel(&reg.ledger, (unit_bytes * CLASSIC_SCS_UNITS) as u64)
        });
        let bound_dev: &Device<Bound> = ddev.as_ref().as_ref();
        let dev = bound_dev.as_raw();
        let mut units = KVec::with_capacity(CLASSIC_SCS_UNITS, GFP_KERNEL)?;
        for k in 0..CLASSIC_SCS_UNITS {
            let [(pool_gva, _), (state_gva, _), (list_gva, _), ..] = classic_scs_ranges(k, seeds);
            let pool = PinnedPages::new(dev, pool_bytes)?;
            let freelist = PinnedPages::new(dev, freelist_bytes)?;
            let page_list = PinnedPages::new(dev, COMPUTE_LIST_BYTES)?;
            let preempt = PinnedPages::new(dev, COMPUTE_PREEMPT_BYTES)?;
            let context_store = PinnedPages::new(dev, COMPUTE_CTX_STORE_BYTES)?;
            Self::seed_uma_pool(&freelist, &page_list, pool_gva, seeds)?;
            /* Write-combined, as stock's unit records and UMA page (g16/slots.rs:306-313). */
            let aux_fw = fw.alloc_fw_obj_wc_nosync(COMPUTE_AUX_BYTES, true)?;
            let page = fw.alloc_fw_obj_wc_nosync(PAGE_SIZE, false)?;
            let its_fw = fw.alloc_fw_obj_wc_nosync(PAGE_SIZE, false)?;
            fw.sync_and_tlbi_fw();
            // SAFETY: `page.cpu` is a whole page of coherent DMA memory nothing else uses yet.
            unsafe {
                encode_classic_compute_uma_manager(
                    core::slice::from_raw_parts_mut(page.cpu, 0xa0),
                    page.gpu_va,
                    1 + k as u32,
                    state_gva,
                    list_gva,
                    page.gpu_va + UMA_COUNTER_OFF as u64,
                    seeds,
                    classic::freelist_records(seeds),
                );
            }
            page.clean_range(0, 0x200);
            aux_fw.clean_all();
            its_fw.clean_all();
            units.push(
                ClassicScsUnit {
                    fw: Arc::new(ClassicScsFw { page }, GFP_KERNEL)?,
                    its_fw,
                    aux_fw,
                    pool,
                    freelist,
                    page_list,
                    preempt,
                    context_store,
                    submitted: 0,
                },
                GFP_KERNEL,
            )?;
        }
        /* Box the set before mapping it, so nothing can fail between the mapping and handing
         * it to this VM. */
        let set = KBox::new(
            VmClassicScs {
                _charge: charge,
                seeds,
                units,
                next: 0,
            },
            GFP_KERNEL,
        )?;
        let map_res: Result<u32> = (|| {
            let mut g = self.inner.lock();
            for (k, u) in set.units.iter().enumerate() {
                for (&range, pages) in classic_scs_ranges(k, seeds).iter().zip([
                    u.pool.pages(),
                    u.freelist.pages(),
                    u.page_list.pages(),
                    u.preempt.pages(),
                    u.context_store.pages(),
                    u.aux_fw.pages.as_slice(),
                ]) {
                    Self::map_within(&mut g.pt, range, range.0, pages)?;
                }
            }
            Ok(g.binding.asid())
        })();
        match map_res {
            Ok(asid) => self.tlbi_bound(asid),
            Err(e) => {
                /* Unmap (with TLBI) before `set` frees the pages. */
                self.unmap_classic_scs(seeds);
                return Err(e);
            }
        }
        *self.classic_scs.lock() = Some(set);
        self.classic_scs_seeds.store(seeds, Ordering::Release);
        Ok(())
    }

    /// Unmap every client range of the VM's Classic SCS units with pools of `seeds`.
    fn unmap_classic_scs(&self, seeds: u32) {
        let mut ranges = [(0u64, 0u64); 6 * CLASSIC_SCS_UNITS];
        for (k, chunk) in ranges.chunks_mut(6).enumerate() {
            chunk.copy_from_slice(&classic_scs_ranges(k, seeds));
        }
        self.unmap_internal_ranges(&ranges);
    }

    /// The SCS unit a Classic command with scratch, or of a KICK with one, runs on next, its
    /// counter advanced by one right before publication, as `commit_classic_compute_pool` does
    /// for the VM's base pool: its wire references, its pools' seeds and its manager page, which
    /// firmware's UMA manager table then names (`Firmware::classic_scs_bind`). The VM's units
    /// take the commands in turn, as stock's take its flights (g16/engine.rs:3887-3901).
    pub(crate) fn commit_classic_scs(
        &self,
    ) -> Result<(ClassicComputePoolRefs, u32, usize, Arc<ClassicScsFw>)> {
        let mut guard = self.classic_scs.lock();
        let set = (*guard).as_mut().ok_or(ENODEV)?;
        let seeds = set.seeds;
        let k = set.next % CLASSIC_SCS_UNITS;
        set.next = (k + 1) % CLASSIC_SCS_UNITS;
        let u = set.units.get_mut(k).ok_or(ENODEV)?;
        u.submitted = u.submitted.wrapping_add(1);
        /* Write-combined: ordered with the work by the kick's barrier before it publishes, as
         * the base pool's counter. */
        // SAFETY: the counter lies inside the manager page, written only under this lock.
        unsafe {
            core::ptr::write_volatile(
                u.fw.page.cpu.add(UMA_COUNTER_OFF).cast::<u64>(),
                u.submitted.to_le(),
            );
        }
        let [_, (state_gva, _), (list_gva, _), (preempt_gva, _), (ctx_gva, _), (aux_gva, _)] =
            classic_scs_ranges(k, seeds);
        Ok((
            ClassicComputePoolRefs {
                pool_state_gva: state_gva,
                page_list_gva: list_gva,
                preempt_gva,
                aux_gva,
                context_store_gva: ctx_gva,
                aux_fw: u.aux_fw.gpu_va,
                descriptor_fw: u.fw.page.gpu_va,
                counter_fw: u.fw.page.gpu_va + UMA_COUNTER_OFF as u64,
                its_fw: u.its_fw.gpu_va,
                uma_slot: 1 + k as u32,
            },
            seeds,
            k,
            u.fw.clone(),
        ))
    }

    /// Seed a UMA pool of `seeds` at `pool_gva`: its freelist's first `seeds` records and its
    /// page list's rows, a few KiB at a time (`classic_uma_qword`), as `seed_uma_tables` does
    /// for a base pool. Both objects are zeroed when allocated: what follows stays zero.
    pub(crate) fn seed_uma_pool(
        state: &PinnedPages,
        list: &PinnedPages,
        pool_gva: u64,
        seeds: u32,
    ) -> Result {
        const CHUNK: usize = 512;
        let rows = (seeds / crate::rt::classic::SEEDS_PER_ROW) as usize;
        let mut chunk = [0u8; CHUNK];
        for (mem, bytes, is_list) in [
            (state, seeds as usize * 8, false),
            (list, rows * crate::rt::classic::ROW_STRIDE as usize, true),
        ] {
            if bytes > mem.size() {
                return Err(EINVAL);
            }
            let mut at = 0usize;
            while at < bytes {
                let n = (bytes - at).min(CHUNK);
                for i in 0..n / 8 {
                    put_u64(
                        &mut chunk,
                        i * 8,
                        classic_uma_qword(is_list, at / 8 + i, pool_gva, seeds),
                    );
                }
                mem.write(at, &chunk[..n])?;
                at += n;
            }
        }
        Ok(())
    }

    /// The seeds of the VM's SCS-capable render allocator once made and mapped, else 0.
    pub(crate) fn classic_scs_render_seeds(&self) -> u32 {
        self.classic_scs_render_seeds.load(Ordering::Acquire)
    }

    /// Whether the VM's SCS-capable render allocator serves a render needing `needed` seeds on
    /// the pair `param`: `Ok(true)` when made, large enough and written for that pair;
    /// `Ok(false)` while the backlog worker is to make or write it (`ensure_classic_scs_render`,
    /// `prepare_classic_scs_render`); E2BIG when made smaller, as stock refuses it once the
    /// hardware may hold it (`RenderArena::ensure_scs`, g16/resources.rs:1743-1754).
    pub(crate) fn classic_scs_render_ready(&self, needed: u32, param: u32) -> Result<bool> {
        let seeds = self.classic_scs_render_seeds.load(Ordering::Acquire);
        if seeds != 0 && seeds < needed {
            return Err(E2BIG);
        }
        Ok(seeds != 0 && self.classic_scs_render_param.load(Ordering::Acquire) == param)
    }

    /// Make the VM's SCS-capable render allocator with a pool of `seeds`, seeded and mapped, on
    /// the backlog worker, unless the VM has it (stock `RenderArena::ensure_scs`,
    /// g16/resources.rs:1743-1766, at the VM's first render with scratch, 2689-2695).
    pub(crate) fn ensure_classic_scs_render(
        &self,
        ddev: &AuroraDrmDevice<kernel::drm::Registered>,
        fw: &Arc<Firmware>,
        seeds: u32,
    ) -> Result {
        use crate::rt::classic;
        let _prep = self.classic_render_prep.lock();
        if self.classic_scs_render_seeds() != 0 {
            return Ok(());
        }
        if seeds <= classic::BASE_SEEDS
            || seeds % classic::SEEDS_PER_ROW != 0
            || seeds > classic::MAX_SCS_SEEDS
        {
            return Err(E2BIG);
        }
        let [(pool_gva, pool_bytes), (_, freelist_bytes), ..] = classic_scs_render_ranges(seeds);
        let pool_bytes = usize::try_from(pool_bytes)?;
        let freelist_bytes = usize::try_from(freelist_bytes)?;
        let charge = ddev.registration_data_with(|reg| {
            gem::MemReservation::kernel(
                &reg.ledger,
                (pool_bytes + freelist_bytes + COMPUTE_LIST_BYTES) as u64,
            )
        });
        let bound_dev: &Device<Bound> = ddev.as_ref().as_ref();
        let dev = bound_dev.as_raw();
        let pool = PinnedPages::new(dev, pool_bytes)?;
        let freelist = PinnedPages::new(dev, freelist_bytes)?;
        let page_list = PinnedPages::new(dev, COMPUTE_LIST_BYTES)?;
        Self::seed_uma_pool(&freelist, &page_list, pool_gva, seeds)?;
        let aux_fw = fw.alloc_fw_obj_wc_nosync(PAGE_SIZE, true)?;
        let page = fw.alloc_fw_obj_wc_nosync(PAGE_SIZE, false)?;
        fw.sync_and_tlbi_fw();
        aux_fw.clean_all();
        let set = KBox::new(
            ClassicScsRender {
                _charge: charge,
                seeds,
                fw: Arc::new(ClassicScsFw { page }, GFP_KERNEL)?,
                aux_fw,
                pool,
                freelist,
                page_list,
                submitted: 0,
                param: None,
            },
            GFP_KERNEL,
        )?;
        let ranges = classic_scs_render_ranges(seeds);
        let map_res: Result<u32> = (|| {
            let mut g = self.inner.lock();
            for (&range, pages) in ranges.iter().zip([
                set.pool.pages(),
                set.freelist.pages(),
                set.page_list.pages(),
                set.aux_fw.pages.as_slice(),
            ]) {
                Self::map_within(&mut g.pt, range, range.0, pages)?;
            }
            Ok(g.binding.asid())
        })();
        match map_res {
            Ok(asid) => self.tlbi_bound(asid),
            Err(e) => {
                /* Unmap (with TLBI) before `set` frees the pages. */
                self.unmap_internal_ranges(&ranges);
                return Err(e);
            }
        }
        *self.classic_scs_render.lock() = Some(set);
        self.classic_scs_render_seeds
            .store(seeds, Ordering::Release);
        Ok(())
    }

    /// Write the VM's SCS-capable render allocator's manager for the pair `param` (UMA slot
    /// 33 + `param`, the pair's own), on the backlog worker: as stock's allocator is made for
    /// its PB slot (`uma_manager_image`, g16/pools.rs:352-364). A VM keeps its pair while it
    /// has queues; after a new lease the allocator, idle since its last pair drained, is written
    /// again with its pool seeded afresh (stock `reseed_uma_pool`, g16/slots.rs:258-268).
    pub(crate) fn prepare_classic_scs_render(&self, param: u32) -> Result {
        use crate::rt::classic;
        let mut guard = self.classic_scs_render.lock();
        let set = (*guard).as_mut().ok_or(ENODEV)?;
        if set.param == Some(param) {
            return Ok(());
        }
        let [(pool_gva, _), (state_gva, _), (list_gva, _), _] =
            classic_scs_render_ranges(set.seeds);
        if set.param.is_some() {
            Self::seed_uma_pool(&set.freelist, &set.page_list, pool_gva, set.seeds)?;
            let last = (classic::freelist_records(set.seeds) as usize - 1) * 8;
            set.freelist.zero(last & !(PAGE_SIZE - 1), PAGE_SIZE)?;
        }
        // SAFETY: `page` and `aux_fw` are whole pages of coherent DMA memory no command uses:
        // the allocator is idle.
        unsafe {
            let d = core::slice::from_raw_parts_mut(set.fw.page.cpu, PAGE_SIZE);
            d.fill(0);
            encode_classic_compute_uma_manager(
                d,
                set.fw.page.gpu_va,
                33 + param,
                state_gva,
                list_gva,
                set.fw.page.gpu_va + UMA_COUNTER_OFF as u64,
                set.seeds,
                classic::freelist_records(set.seeds),
            );
            /* A render manager: no compute exclusion (stock `uma_manager_image`). */
            put_u32(d, 0x5c, 0);
            core::ptr::write_bytes(set.aux_fw.cpu, 0, PAGE_SIZE);
        }
        set.fw.page.clean_all();
        set.aux_fw.clean_all();
        set.submitted = 0;
        set.param = Some(param);
        self.classic_scs_render_param
            .store(param, Ordering::Release);
        Ok(())
    }

    /// The VM's SCS-capable render allocator, for a render's acquire under the pair's lock
    /// (`classic_render_acquire`).
    pub(crate) fn lock_classic_scs_render(&self) -> MutexGuard<'_, Option<KBox<ClassicScsRender>>> {
        self.classic_scs_render.lock()
    }

    /// The commands published on the VM's SCS-capable render allocator (0 without one).
    pub(crate) fn classic_scs_render_submitted(&self) -> u64 {
        self.classic_scs_render
            .lock()
            .as_ref()
            .map_or(0, |set| set.submitted)
    }

    /// The manager page of an SCS-capable render allocator, which firmware's table then names.
    pub(crate) fn classic_scs_render_page(set: &ClassicScsRender) -> Arc<ClassicScsFw> {
        set.fw.clone()
    }

    /// Take this VM's render-pair claim (`QuotaKind::ClassicRenderPair`) in a KICK that keeps a
    /// render for the backlog worker, which leases the pair: the claim counts against the
    /// calling process, which the worker is not. Nothing when the VM holds its pair or such a
    /// claim already (`classic_render_claim_at_kick`). A refusal is ENOSPC, as at a direct
    /// render, stock's "no room" for a refused share (g16/vm.rs:309-314).
    pub(crate) fn claim_classic_render_at_kick(&self) -> Result {
        /* Never the pair's own lock, which a render holds across its pass-slot wait. */
        let mut c = self.classic_render_claim.lock();
        if crate::queue::classic_render_claim_at_kick(c.leased, c.kept.is_some()) {
            c.kept = Some(self.quota.claim(QuotaKind::ClassicRenderPair)?);
        }
        Ok(())
    }

    /// Lazily lease this VM's single Classic 27.2 Render `(TA, FS)` pipe pair from `Firmware`,
    /// initialize that pair's device-lifetime PB/UMA pool once, and map its pages into this VM.
    ///
    /// `inline` (a KICK): only when nothing is to be prepared, a pair whose pool holds no VM's
    /// data or this VM's own (`classic_pair_ready`), which the lease only maps; false otherwise,
    /// having left the claim for the backlog worker, which leases, makes the pool, waits out
    /// `CLASSIC_REINIT_IDLE`, zeroes and maps (`Queue::prebuild`). Beyond stock, whose G16 builds
    /// a VM's render arena in its submit ioctl (`Cache::prepare`, g16/resources.rs:2676-2684), as
    /// SKSM builds its graphs on the worker: a KICK never zeroes or allocates a pair's pool, or
    /// waits for one. The worker prepares without the pair's lock, marked preparing
    /// (`prepare_unlocked`): a KICK of another of the VM's queues meanwhile keeps its render
    /// instead of waiting for the preparation.
    pub(crate) fn ensure_classic_render_ready(
        &self,
        ddev: &AuroraDrmDevice<kernel::drm::Registered>,
        fw: &Arc<Firmware>,
        usage: &Arc<EngineTime>,
        inline: bool,
    ) -> Result<bool> {
        if inline {
            return Ok(self.lease_classic_render_inline());
        }
        /* One preparer at a time per VM: another queue's worker waits here, never a KICK. */
        let _prep = self.classic_render_prep.lock();
        if self.classic_render_pipe.lock().is_none() {
            self.reclaim_before_lease(fw)?;
        }
        prepare_unlocked(
            &self.classic_render_pipe,
            &self.classic_render_preparing,
            |st| !st.is_some_and(|st| self.classic_ready_here(st)),
            |taken| self.prepare_classic_pair(ddev, fw, usage, taken),
            |_| Ok(()),
        )?;
        Ok(true)
    }

    /// Whether the pair `st` this VM holds needs nothing prepared: its pool made and mapped here,
    /// and no zeroing after a GPU recovery (`classic_ready_inline`).
    fn classic_ready_here(&self, st: &VmClassicRenderState) -> bool {
        let pool = st.pipe.pool.as_deref();
        classic_ready_inline(
            pool.is_some(),
            self.classic_render_mapped_pair.load(Ordering::Acquire) == st.pipe.pair_id,
            pool.is_some_and(ClassicRenderPool::recovery_scrub_pending),
        )
    }

    /// A KICK's look at the pair (`ensure_classic_render_ready` with `inline`), under the pair's
    /// lock: true only when the VM holds a pair with nothing to prepare (`classic_ready_here`) and
    /// no worker prepares it (`kick_lease`). A KICK never leases, maps or zeroes: false sends the
    /// render to the backlog worker, the claim for a pair taken with it (`claim_classic_render_at_kick`).
    fn lease_classic_render_inline(&self) -> bool {
        kick_lease(
            &self.classic_render_pipe,
            &self.classic_render_preparing,
            |guard| guard.as_ref().is_some_and(|st| self.classic_ready_here(st)),
        )
        .unwrap_or(false)
    }

    /// Take a render pair for this VM (`Firmware::checkout_classic_render_pipe`) under its claim:
    /// on the worker, the one a KICK took (`claim_classic_render_at_kick`). The pair's completion
    /// slot is registered with firmware; nothing is mapped.
    fn lease_classic_pair(
        &self,
        fw: &Arc<Firmware>,
        usage: &Arc<EngineTime>,
    ) -> Result<VmClassicRenderState> {
        /* The claim counts against the calling process: on the worker, the one a KICK took. */
        let kept = self.classic_render_claim.lock().kept.take();
        let claim = match kept {
            Some(claim) => claim,
            None => self.quota.claim(QuotaKind::ClassicRenderPair)?,
        };
        let pipe = fw.checkout_classic_render_pipe(self.uid)?;
        let pair_id = pipe.pair_id;
        let slot = match Arc::pin_init(
            StampSlot::new_with_base(pair_id, pipe.stamp_base, self.status_page_ptr()),
            GFP_KERNEL,
        ) {
            Ok(s) => s,
            Err(e) => {
                fw.return_classic_render_pipe(pipe);
                return Err(e);
            }
        };
        /* Firmware writes each pass's ticks: they count as the VM's file's busy time. */
        slot.set_usage(usage.clone());
        let fs_stamp_cpu = (pipe.rgraph.cpu as usize) + CL_R_FS_USER_STAMP_OFF;
        let watch = crate::fw::ProgressWatch {
            timeout_ms: crate::module_parameters::hang_timeout_ms.value(),
            tiling_stamp_cpu: (pipe.rgraph.cpu as usize) + CL_R_TA_USER_STAMP_OFF,
            unit: pipe.pair_id,
            sksm: None,
        };
        fw.register_slot(
            pipe.fs_event_id,
            slot.clone(),
            fs_stamp_cpu,
            self.asid(),
            pipe.ta_event_id,
            Some(watch),
        );
        Ok(VmClassicRenderState {
            fw: fw.clone(),
            pipe,
            stamp_slot: slot,
            last_render_had_initbm: false,
            claim,
        })
    }

    /// The VM holds its pair now: a claim a KICK took meanwhile is not needed.
    fn note_classic_leased(&self) {
        let mut c = self.classic_render_claim.lock();
        c.leased = true;
        drop(c.kept.take());
    }

    /// The backlog worker's preparation of this VM's pair, without the pair's lock
    /// (`prepare_unlocked`): lease one if the VM holds none, make its pool, zero another VM's
    /// data once the pair has been idle `CLASSIC_REINIT_IDLE` and outside a recovery, and zero its
    /// pass buffers after a GPU recovery.
    /// Returns the pair to put back, also on error: the next try goes on from it.
    fn prepare_classic_pair(
        &self,
        ddev: &AuroraDrmDevice<kernel::drm::Registered>,
        fw: &Arc<Firmware>,
        usage: &Arc<EngineTime>,
        taken: Option<VmClassicRenderState>,
    ) -> (Option<VmClassicRenderState>, Result) {
        let mut st = match taken {
            Some(st) => st,
            None => {
                /* `reclaim_before_lease` left no pair mapped here, and none can be quarantined
                 * while this queue is attached. Never map a second pair over one still mapped. */
                if self.classic_render_mapped_pair.load(Ordering::Acquire) != u32::MAX {
                    return (None, Err(EBUSY));
                }
                match self.lease_classic_pair(fw, usage) {
                    Ok(st) => {
                        self.note_classic_leased();
                        st
                    }
                    Err(e) => return (None, Err(e)),
                }
            }
        };
        if st.pipe.pool.is_none() {
            match Self::create_classic_render_pool(ddev, fw, self.spec, st.pipe.pair_id) {
                Ok(pool) => st.pipe.pool = Some(pool),
                Err(e) => return (Some(st), Err(e)),
            }
        }
        if self.classic_render_mapped_pair.load(Ordering::Acquire) != st.pipe.pair_id {
            if let Some(rp) = st.pipe.pool.as_deref() {
                /* The pair's pages may still hold another VM's data: scrub and re-seed them
                 * before they become visible here. On failure the owner is unchanged. */
                let owner = rp.owner();
                if owner != 0 && owner != self.uid {
                    Self::wait_classic_reinit_idle(st.pipe.idle_since);
                    /* Firmware may still use allocator state while it recovers. */
                    Self::wait_classic_recovery(fw);
                    if let Err(e) = Self::scrub_classic_render_slots(rp, true) {
                        return (Some(st), Err(e));
                    }
                    rp.owner_vm_uid.store(self.uid, Ordering::Release);
                }
            }
        }
        /* A GPU recovery since the pair's last render: its pass buffers are zeroed here, before
         * the render the KICK kept for this (`classic_render_prepare`). */
        if let Some(rp) = st.pipe.pool.as_deref() {
            if rp.recovery_scrub_pending() {
                if let Err(e) = Self::scrub_classic_render_slots(rp, false) {
                    return (Some(st), Err(e));
                }
            }
        }
        /* Mapped here too, still without the pair's lock: a KICK never maps. */
        let mapped = self.map_classic_pair(&st);
        (Some(st), mapped)
    }

    /// Map the pair this VM holds (`st`) here if it is not yet, on the backlog worker, the pair
    /// marked preparing (`prepare_unlocked`). Its pool holds no VM's data, or this VM's own:
    /// other data is zeroed first (`prepare_classic_pair`). On failure nothing is mapped.
    fn map_classic_pair(&self, st: &VmClassicRenderState) -> Result {
        let pair_id = st.pipe.pair_id;
        if self.classic_render_mapped_pair.load(Ordering::Acquire) == pair_id {
            return Ok(());
        }
        let rp = st.pipe.pool.as_deref().ok_or(ENODEV)?;
        match rp.owner() {
            0 => rp.owner_vm_uid.store(self.uid, Ordering::Release),
            owner if owner == self.uid => {}
            _ => return Err(EBUSY),
        }
        let map_res: Result<u32> = (|| {
            let mut g = self.inner.lock();
            /* Every object lies inside a range of `CLASSIC_RENDER_CLIENT_RANGES`, which
             * teardown unmaps: the six pool ranges in order, then one span per pass slot. */
            for (&range, pages) in CLASSIC_RENDER_CLIENT_RANGES.iter().zip([
                rp.pb_heap.pages(),
                rp.uma_pool.pages(),
                rp.uma_state.pages(),
                rp.uma_list.pages(),
                rp.uma_aux_fw.pages.as_slice(),
                rp.pb_pages_fw.pages.as_slice(),
            ]) {
                Self::map_within(&mut g.pt, range, range.0, pages)?;
            }
            for (sl, &span) in rp
                .slots
                .iter()
                .zip(CLASSIC_RENDER_CLIENT_RANGES[6..].iter())
            {
                for (base_va, pages) in [
                    (sl.pre_gva[0], sl.pre0.pages()),
                    (sl.pre_gva[1], sl.pre1.pages()),
                    (sl.pre_gva[2], sl.pre2.pages()),
                    (sl.heap_gva, sl.heap_meta.pages()),
                    (sl.aux_gva, sl.aux.pages()),
                    (sl.scene_list_gva, sl.scene_list.pages()),
                    (sl.tpc_gva, sl.tpc.range(0, CLASSIC_TPC_BYTES)?),
                    (sl.tilemap_gva, sl.tilemap.range(0, CLASSIC_TILEMAP_BYTES)?),
                    (sl.scene_user_gva, sl.scene_user_fw.pages.as_slice()),
                ] {
                    Self::map_within(&mut g.pt, span, base_va, pages)?;
                }
            }
            Ok(g.binding.asid())
        })();
        match map_res {
            Ok(asid) => self.tlbi_bound(asid),
            Err(e) => {
                /* Remove the partial mapping. The VM keeps the leased pair unmapped: the
                 * next render maps it again from the start, and when the VM gives the pair
                 * back nothing of it is left mapped here. */
                self.unmap_classic_render_ranges();
                return Err(e);
            }
        }
        self.classic_render_mapped_pair
            .store(pair_id, Ordering::Release);
        Ok(())
    }

    /// Whether firmware is done with pass slot `rslot`'s last job: both TA and FS completion
    /// stamps and both ring read cursors passed it. The FS stamp ends the job's fence; the TA
    /// stamp (written by RTKit's TA notifier from `ta_work + 0x878`) and the read cursors follow,
    /// and FS's own-TA barrier waits on `ta_fw_stamp`, so all four are checked before
    /// `rwork[rslot]` or `scene[rslot]` is rewritten.
    fn classic_pass_slot_retired(pipe: &ClassicRenderPipe, rslot: usize) -> bool {
        let target = pipe.slot_target[rslot];
        let rg = pipe.rgraph.cpu;
        /* Write-combined: read directly, as stock reads the stamps and read cursors
         * (g16/poll.rs:1511-1556). */
        // SAFETY: offsets lie within `rgraph` (`CL_R_GRAPH_BYTES`).
        let (ta_st, fs_st, ta_rd, fs_rd) = unsafe {
            let rd = |off: usize| u32::from_le(core::ptr::read_volatile(rg.add(off).cast::<u32>()));
            (
                rd(CL_R_TA_USER_STAMP_OFF),
                rd(CL_R_FS_USER_STAMP_OFF),
                rd(CL_R_TA_QSTATE_OFF + 0x30),
                rd(CL_R_FS_QSTATE_OFF + 0x30),
            )
        };
        ta_st.wrapping_sub(target) < 0x8000_0000
            && fs_st.wrapping_sub(target) < 0x8000_0000
            && (ta_rd.wrapping_sub(pipe.slot_ta_head[rslot]) & 0xff) < 0x80
            && (fs_rd.wrapping_sub(pipe.slot_fs_head[rslot]) & 0xff) < 0x80
    }

    /// Lease and map this VM's Classic render pair if needed, then lock it for one render once
    /// the pass slot that render uses is free, and scrub the pass buffers if a GPU recovery
    /// happened since the pair's last render (`classic_render_prepare`). A slot is reused only
    /// after its last job retired, as stock does (`g16/slots.rs`); a recovery since that job
    /// dropped it. Returns the locked pair and the reset generation it is clean for.
    ///
    /// Never waits for the slot's last job: the render is kept behind the pair's oldest pending
    /// fence (`ClassicRenderLock::Kept`), for the backlog worker, as stock's G16 engine keeps a
    /// command pending until its slot is free (g16/engine.rs:3-13). Once that fence has
    /// signalled, the job's TA stamp and the ring read cursors follow within the drain budget a
    /// finishing pipe gets: a KICK (`inline`) keeps the render without a fence, and only the
    /// worker polls them (`classic_slot_gate`). `inline` also keeps a render whose pair needs
    /// preparing first, which the worker does (`ensure_classic_render_ready`).
    /// Lock an already-prepared Classic render pair without allocating memory, acquiring
    /// `vm.inner`, or dropping retired timestamps (`drm_gem_shmem_vunmap`). Used on the
    /// `dma_fence` signaling path and under `Queue::inner`.
    pub(crate) fn lock_classic_render_noalloc(
        &self,
        fw: &Arc<Firmware>,
        inline: bool,
    ) -> Result<ClassicRenderLock<'_>> {
        let mut polls = 0u32;
        loop {
            if !fw.is_healthy() {
                return Err(EIO);
            }
            let guard = self.classic_render_pipe.lock();
            if self.classic_render_preparing.load(Ordering::Acquire) {
                drop(guard);
                return Ok(ClassicRenderLock::Kept(None));
            }
            let Some(st) = guard.as_ref() else {
                return Err(ENOMEM);
            };
            if self.classic_render_mapped_pair.load(Ordering::Acquire) != st.pipe.pair_id {
                return Err(ENOMEM);
            }
            let rp = st.pipe.pool.as_deref().ok_or(ENOMEM)?;
            let rslot = (st.pipe.submitted as usize) % CLASSIC_RENDER_SLOTS;
            let busy = st.pipe.slot_target[rslot] != 0
                && rp.last_reset_gen.load(Ordering::Acquire) == fw.reset_generation()
                && !Self::classic_pass_slot_retired(&st.pipe, rslot);
            if !busy {
                let prepared_rgen = Self::classic_render_prepare(rp)?;
                return Ok(ClassicRenderLock::Locked(guard, prepared_rgen));
            }
            let oldest = st.stamp_slot.oldest_pending();
            let pair = st.pipe.pair_id;
            drop(guard);
            if let Some(gate) = classic_slot_gate(oldest, inline) {
                return Ok(ClassicRenderLock::Kept(gate));
            }
            if polls >= CLASSIC_DRAIN_POLLS {
                fw.log_kick_timeout("classic_pass_slot", pair, self.asid(), 0, 500);
                return Err(ETIMEDOUT);
            }
            polls += 1;
            kernel::time::delay::fsleep(Delta::from_micros(CLASSIC_DRAIN_POLL_US));
        }
    }

    /// Currently mapped Classic render pair ID, if any (lock-free).
    pub(crate) fn classic_render_mapped_pair_id(&self) -> Option<u32> {
        let id = self.classic_render_mapped_pair.load(Ordering::Acquire);
        (id != u32::MAX).then_some(id)
    }

    /// Drain retired host timestamps for the VM's Classic render pair outside `Queue::inner` and
    /// `classic_render_pipe` so `drm_gem_shmem_vunmap()` never runs under either lock.
    pub(crate) fn drain_classic_render_timestamps(&self) {
        let slot = self
            .classic_render_pipe
            .lock()
            .as_ref()
            .map(|st| st.stamp_slot.clone());
        if let Some(slot) = slot {
            slot.drain_retired_timestamps();
        }
    }

    /// Return `(fs_user_stamp_va, last_target, fs_event_id, had_initbm)` for an optional
    /// FS->Compute barrier when this VM has an in-flight Classic render (using `user_stamp`).
    pub(crate) fn classic_render_barrier_info(&self) -> Option<(u64, u32, u32, bool)> {
        let guard = self.classic_render_pipe.lock();
        guard.as_ref().and_then(|st| {
            if st.pipe.submitted > 0 && st.stamp_slot.in_flight() > 0 {
                Some((
                    st.pipe.rgraph.gpu_va + CL_R_FS_USER_STAMP_OFF as u64,
                    st.pipe.last_target,
                    st.pipe.fs_event_id,
                    st.last_render_had_initbm,
                ))
            } else {
                None
            }
        })
    }

    /// `classic_render_barrier_info` for one render: its FS target `target` on pair `pair_id`,
    /// which ran InitBM if `initbm`. None once it cannot be in flight: the VM holds no render in
    /// flight, holds another pair, or holds a lease of the pair whose stamps have not reached
    /// `target` (an earlier lease's render, which ended before the pair went back).
    pub(crate) fn classic_render_barrier_through(
        &self,
        pair_id: u32,
        target: u32,
        initbm: bool,
    ) -> Option<(u64, u32, u32, bool)> {
        let guard = self.classic_render_pipe.lock();
        guard.as_ref().and_then(|st| {
            let live = st.pipe.submitted > 0 && st.stamp_slot.in_flight() > 0;
            let reached = st.pipe.last_target.wrapping_sub(target) < 0x8000_0000;
            (live && st.pipe.pair_id == pair_id && reached).then_some((
                st.pipe.rgraph.gpu_va + CL_R_FS_USER_STAMP_OFF as u64,
                target,
                st.pipe.fs_event_id,
                initbm,
            ))
        })
    }

    pub(crate) fn latest_classic_render_fence(&self) -> Option<Fence> {
        let guard = self.classic_render_pipe.lock();
        guard.as_ref().and_then(|st| st.stamp_slot.latest_pending())
    }

    /// Scrub idle per-pass buffers after GPU recovery (`full_handover == false`: TPC and scene
    /// only), or return the pair to its freshly created state before it is mapped into a
    /// different VM (`full_handover == true`): zero the PB heap, UMA pool and all pass buffers,
    /// and write every allocator object as a new pool has it (`init_classic_render_allocators`):
    /// the previous owner could write the UMA freelist and the page lists, and firmware keeps the
    /// freelist cursors in the UMA manager. Fails if a BO cannot be mapped, so unscrubbed pages
    /// are never handed over.
    /// Zero a pair a VM gave back, off any KICK (`Firmware::run_classic_scrub`), as a lease by
    /// another VM would (`full_handover`), and mark its pool clean: the next lease only maps it.
    pub(crate) fn scrub_classic_render_pair(rp: &ClassicRenderPool) -> Result {
        Self::scrub_classic_render_slots(rp, true)?;
        rp.owner_vm_uid.store(0, Ordering::Release);
        Ok(())
    }

    fn scrub_classic_render_slots(rp: &ClassicRenderPool, full_handover: bool) -> Result {
        /* Sampled first: a recovery while this runs leaves its generation to zero again. */
        let rgen = rp.fw.reset_generation();
        if full_handover {
            Self::zero_internal(&rp.pb_heap, PB_HEAP_BYTES)?;
            Self::zero_internal(&rp.uma_pool, COMPUTE_POOL_BYTES)?;
            Self::init_classic_render_allocators(rp)?;
            for sl in rp.slots.iter() {
                Self::zero_internal(&sl.pre0, CLASSIC_PASS_SLOT_BOS[0])?;
                Self::zero_internal(&sl.pre1, CLASSIC_PASS_SLOT_BOS[1])?;
                Self::zero_internal(&sl.pre2, CLASSIC_PASS_SLOT_BOS[2])?;
                Self::zero_internal(&sl.heap_meta, CLASSIC_PASS_SLOT_BOS[3])?;
                Self::zero_internal(&sl.aux, CLASSIC_PASS_SLOT_BOS[4])?;
                Self::zero_internal(&sl.scene_list, CLASSIC_PASS_SLOT_BOS[5])?;
                Self::zero_internal(&sl.tilemap, CLASSIC_TILEMAP_BYTES)?;
            }
        }
        for sl in rp.slots.iter() {
            Self::zero_internal(&sl.tpc, CLASSIC_TPC_BYTES)?;
            // SAFETY: `scene_user_fw` (0x10000) and `scene_fw` (0x4000) are valid DMA pages.
            unsafe {
                core::ptr::write_bytes(sl.scene_user_fw.cpu, 0, 0x10000);
                core::ptr::write_bytes(sl.scene_fw.cpu, 0, 0x4000);
            }
            sl.scene_user_fw.clean_all();
            sl.scene_fw.clean_all();
        }
        shim::dsb_sy();
        rp.scrubbed_rgen.store(rgen, Ordering::Release);
        Ok(())
    }

    /// Fallible part of a Classic render submission, run before it takes a completion stamp:
    /// scrub the pass buffers if a GPU recovery happened since this pair's last render and the
    /// backlog worker has not (`recovery_scrub_pending`). Returns the reset generation the pair
    /// is clean for, to be passed to `classic_render_acquire`. Caller holds
    /// `self.classic_render_pipe`.
    fn classic_render_prepare(rp: &ClassicRenderPool) -> Result<u64> {
        let cur_rgen = rp.fw.reset_generation();
        if rp.recovery_scrub_pending() {
            Self::scrub_classic_render_slots(rp, false)?;
        }
        Ok(cur_rgen)
    }

    /// Whether the next render of `vm_id` on pair pool `rp`, prepared for reset generation
    /// `prepared_rgen`, initializes the pair's parameter buffer (`InitBM`), as
    /// `classic_render_acquire` will decide: on the VM's SCS-capable allocator by its counter
    /// (`scs_submitted`), and always when it is of the other kind than the pair's last render
    /// (`mode_changed`). The caller holds the pair's lock (`lock_classic_render`), so the decision
    /// holds until that render is published.
    pub(crate) fn classic_render_initbm(
        rp: &ClassicRenderPool,
        vm_id: u32,
        prepared_rgen: u64,
        mode_changed: bool,
        scs_submitted: Option<u64>,
    ) -> bool {
        classic_initbm(
            scs_submitted.unwrap_or_else(|| rp.uma_submitted.load(Ordering::Relaxed)),
            rp.last_reset_gen.load(Ordering::Acquire) != prepared_rgen,
            rp.last_vm_id.load(Ordering::Acquire),
            vm_id,
        ) || mode_changed
    }

    /// Advance this pair's device-lifetime Classic 27.2 Render UMA counter and select the next pass slot.
    /// Caller holds `self.classic_render_pipe` so `uma_submitted`, `init_buffer`, and ring order stay atomic,
    /// and passes the reset generation `classic_render_prepare` returned.
    /// Always emits `InitBM` on first use, after GPU recovery (`reset_gen` change), or whenever a
    /// different VM takes over this render pipe pair (`vm_id` change). Cross-VM scrubbing and the
    /// allocator rewrite already happened in `ensure_classic_render_ready`, before the pair was
    /// mapped into this VM; that rewrite also sets `uma_submitted` back to 0.
    ///
    /// A render on the VM's SCS-capable allocator (`scs`) takes its manager, counter and
    /// auxiliary record in place of the pair's own; a render of the other kind than the pair's
    /// last (`mode_changed`, the pair drained) starts a new InitBM epoch too, as stock binds a
    /// fresh epoch for it (`reusable_mode`, g16/pools.rs:1098-1108).
    #[inline]
    pub(crate) fn classic_render_acquire(
        rp: &ClassicRenderPool,
        vm_id: u32,
        rslot: usize,
        prepared_rgen: u64,
        mode_changed: bool,
        mut scs: Option<&mut ClassicScsRender>,
    ) -> (ClassicRenderAcquire, bool) {
        let reset_changed =
            rp.last_reset_gen.swap(prepared_rgen, Ordering::AcqRel) != prepared_rgen;
        let prev_vm = rp.last_vm_id.swap(vm_id, Ordering::AcqRel);
        let (prev, counter) = match scs.as_deref_mut() {
            Some(s) => {
                let prev = s.submitted;
                s.submitted = prev + 2;
                // SAFETY: the counter lies inside the manager page.
                (prev, unsafe { s.fw.page.cpu.add(UMA_COUNTER_OFF) })
            }
            None => (
                rp.uma_submitted.fetch_add(2, Ordering::Relaxed),
                rp.uma_submitted_fw.cpu,
            ),
        };
        let sub = prev + 2;
        let init_buffer = classic_initbm(prev, reset_changed, prev_vm, vm_id) || mode_changed;
        if init_buffer {
            /* Reset uncached PB block-ring & counter before InitBM (`pb_mgr_fw` and `uma_desc_fw`
             * are only rewritten, with everything they describe, by
             * `init_classic_render_allocators`). */
            // SAFETY: `pb_ring_fw` and `pb_counter_fw` are 16 KiB coherent DMA pages, serialized by `classic_render_pipe`.
            unsafe {
                let rr = core::slice::from_raw_parts_mut(rp.pb_ring_fw.cpu, 0x40);
                rr.fill(0);
                put_u32(rr, 0, PB_HEAP_BLOCKS);
                put_u32(rr, 4, PB_HEAP_BLOCKS);
                let cc = core::slice::from_raw_parts_mut(rp.pb_counter_fw.cpu, 0x40);
                cc.fill(0);
                put_u64(cc, 0, 1);
            }
        }
        /* Write-combined, as these PB and UMA records: ordered by the kick's barrier before it
         * publishes (stock g16/pools.rs:445, 1900-1902). */
        // SAFETY: `counter` is the 8-byte counter of a manager page, serialized by
        // `classic_render_pipe`.
        unsafe {
            core::ptr::write_volatile(counter.cast::<u64>(), sub.to_le());
        }
        let (uma_mgr_fw, aux_fw, uma_gpu) = match scs {
            Some(s) => (
                s.fw.page.gpu_va,
                s.aux_fw.gpu_va,
                CLASSIC_SCS_RENDER_RECORDS_GVA + R_AUX_OFF,
            ),
            None => (rp.uma_desc_fw.gpu_va, rp.uma_aux_fw.gpu_va, R_AUX_GVA),
        };

        let sidx = rslot % CLASSIC_RENDER_SLOTS;
        let sl = &rp.slots[sidx];
        (
            ClassicRenderAcquire {
                uma_mgr_fw,
                uma_aux_fw: [aux_fw + 0x100, aux_fw + 0x200],
                uma_gpu,
                pb_mgr_fw: rp.pb_mgr_fw.gpu_va,
                pb_init_blocks: PB_HEAP_BLOCKS,
                parameter_id: rp.parameter_id,
                uma_submitted: sub,
                init_buffer,
                scene_cpu: sl.scene_fw.cpu,
                scene_fw: sl.scene_fw.gpu_va,
                tpc_gva: sl.tpc_gva,
                tpc_fw: sl.tpc_fw,
                tilemap_gva: sl.tilemap_gva,
                heap_gva: sl.heap_gva,
                scene_user_gva: sl.scene_user_gva,
                scene_list_gva: sl.scene_list_gva,
                scratch_fw: sl.scene_user_fw.gpu_va,
                pre_gva: sl.pre_gva,
                aux_gva: sl.aux_gva,
            },
            reset_changed,
        )
    }

    fn create_classic_render_pool(
        ddev: &AuroraDrmDevice<kernel::drm::Registered>,
        fw: &Arc<Firmware>,
        spec: &'static ChipSpec,
        pair_id: u32,
    ) -> Result<KBox<ClassicRenderPool>> {
        let bound_dev: &Device<Bound> = ddev.as_ref().as_ref();

        /* Allocated once per `pair_id` (`0..CLASSIC_RENDER_MAX_PAIRS`) for the lifetime of
         * `Firmware`. InitBM runs at the pool's first render, after any GPU recovery and after an
         * owner change, which rewrites every allocator object first. */
        let is_g15_abi = spec.is_classic_g15();
        let param_id = pair_id;

        /* A kernel object: counted towards the device's limit, never refused (`gem::Ledger`). */
        let charge = ddev.registration_data_with(|reg| {
            gem::MemReservation::kernel(&reg.ledger, CLASSIC_RENDER_POOL_BYTES as u64)
        });

        let dev = bound_dev.as_raw();
        let pb_heap = PinnedPages::new(dev, PB_HEAP_BYTES)?;
        let uma_pool = PinnedPages::new(dev, COMPUTE_POOL_BYTES)?;
        let uma_state = PinnedPages::new(dev, COMPUTE_STATE_BYTES)?;
        let uma_list = PinnedPages::new(dev, COMPUTE_LIST_BYTES)?;

        /* The UMA and PB records are write-combined, as stock g16 maps its render UMA set and PB
         * records (g16/resources.rs:443-462, 784-823); stock's write-back descriptor, PB manager
         * records and block lists are written only at setup and handover here, with no
         * maintenance either way. */
        let uma_aux_fw = fw.alloc_fw_obj_wc_nosync(PAGE_SIZE, true)?;
        let uma_desc_fw = fw.alloc_fw_obj_wc_nosync(PAGE_SIZE, false)?;
        let uma_submitted_fw = fw.alloc_fw_obj_wc_nosync(PAGE_SIZE, false)?;
        let pb_pages_fw = fw.alloc_fw_obj_wc_nosync(0x8000, true)?;
        let pb_blocks_fw = fw.alloc_fw_obj_wc_nosync(0x8000, false)?;
        let pb_ring_fw = fw.alloc_fw_obj_wc_nosync(PAGE_SIZE, false)?;
        let pb_counter_fw = fw.alloc_fw_obj_wc_nosync(PAGE_SIZE, false)?;
        let pb_mgr_fw = fw.alloc_fw_obj_wc_nosync(PAGE_SIZE, false)?;

        let mut slots: KVec<ClassicRenderPassSlot> =
            KVec::with_capacity(CLASSIC_RENDER_SLOTS, GFP_KERNEL)?;

        for s in 0..CLASSIC_RENDER_SLOTS {
            let base = R_PASS_BASE_GVA + (s as u64) * R_PASS_STRIDE_GVA;
            let pre_gva = [base, base + 0x4000, base + 0x8000];
            let heap_gva = base + 0x10000;
            let scene_user_gva = base + 0x20000;
            let aux_gva = base + 0x30000;
            let scene_list_gva = base + 0x50000;
            let tpc_gva = base + 0x080000;
            let tilemap_gva = base + 0x280000;

            let pre0 = PinnedPages::new(dev, CLASSIC_PASS_SLOT_BOS[0])?;
            let pre1 = PinnedPages::new(dev, CLASSIC_PASS_SLOT_BOS[1])?;
            let pre2 = PinnedPages::new(dev, CLASSIC_PASS_SLOT_BOS[2])?;
            let heap_meta = PinnedPages::new(dev, CLASSIC_PASS_SLOT_BOS[3])?;
            let aux = PinnedPages::new(dev, CLASSIC_PASS_SLOT_BOS[4])?;
            let scene_list = PinnedPages::new(dev, CLASSIC_PASS_SLOT_BOS[5])?;
            let tpc = PinnedPages::new(dev, CLASSIC_PASS_SLOT_BOS[6])?;
            let tilemap = PinnedPages::new(dev, CLASSIC_PASS_SLOT_BOS[7])?;

            /* G15S reads `tpc_gva` from TTB0; only G16G needs a TTB1 firmware TPC alias. */
            let (tpc_fw, tpc_fw_map) = if is_g15_abi {
                (0, None)
            } else {
                let va = fw.map_fw_pages(tpc.range(0, CLASSIC_TPC_BYTES)?, true)?;
                (
                    va,
                    Some(ClassicTpcFwMapping {
                        fw: fw.clone(),
                        gpu_va: va,
                        size: CLASSIC_TPC_BYTES,
                    }),
                )
            };
            /* Write-combined, as stock g16 maps a pass slot's scenes (g16/slots.rs:557-659). */
            let scene_user_fw = fw.alloc_fw_obj_wc_nosync(0x10000, true)?;
            let scene_fw = fw.alloc_fw_obj_wc_nosync(0x4000, true)?;
            scene_user_fw.clean_all();
            scene_fw.clean_all();

            slots.push(
                ClassicRenderPassSlot {
                    pre0,
                    pre1,
                    pre2,
                    heap_meta,
                    aux,
                    scene_list,
                    _tpc_fw_map: tpc_fw_map,
                    tpc,
                    tilemap,
                    scene_user_fw,
                    scene_fw,
                    tpc_fw,
                    tpc_gva,
                    tilemap_gva,
                    heap_gva,
                    scene_user_gva,
                    scene_list_gva,
                    pre_gva,
                    aux_gva,
                },
                GFP_KERNEL,
            )?;
        }

        fw.sync_and_tlbi_fw();

        let pool = KBox::new(
            ClassicRenderPool {
                fw: fw.clone(),
                pb_heap,
                uma_pool,
                uma_state,
                uma_list,
                uma_aux_fw,
                uma_desc_fw,
                uma_submitted_fw,
                pb_pages_fw,
                pb_blocks_fw,
                pb_ring_fw,
                pb_counter_fw,
                pb_mgr_fw,
                parameter_id: param_id,
                is_g15_abi,
                uma_submitted: AtomicU64::new(0),
                last_reset_gen: AtomicU64::new(fw.reset_generation()),
                scrubbed_rgen: AtomicU64::new(fw.reset_generation()),
                last_vm_id: AtomicU32::new(0),
                owner_vm_uid: AtomicU64::new(0),
                slots,
                _charge: charge,
            },
            GFP_KERNEL,
        )?;
        /* Nothing firmware reads is written before this: it is the same write an owner change
         * makes. */
        Self::init_classic_render_allocators(&pool)?;
        Ok(pool)
    }

    /// Map non-contiguous DMA pages into this VM's private kernel aperture with explicit PTE attrs.
    pub(crate) fn map_internal_pages_with_prot(
        &self,
        gva: u64,
        pages: &[u64],
        attrs: u64,
    ) -> Result {
        /* Each table's run of entries is cleaned once, with one barrier at the end
         * (`map_fw_pages`). On error nothing is mapped and the tables it allocated are unlinked:
         * the ASID is invalidated either way before they are freed (stock `rollback_failed_map`,
         * mmu.rs:1164-1190). */
        let (res, mut freed_l3, asid) = {
            let mut g = self.inner.lock();
            let res = g.pt.map_fw_pages(gva, pages, attrs);
            (res, g.pt.take_freed_pt(), g.binding.asid())
        };
        self.tlbi_bound(asid);
        self.free_reclaimed_l3(&mut freed_l3);
        res
    }

    /// Map non-contiguous DMA pages into this VM's private kernel aperture (GPU RW).
    pub(crate) fn map_internal_pages(&self, gva: u64, pages: &[u64]) -> Result {
        self.map_internal_pages_with_prot(gva, pages, PTE_GPU_SHARED_RW)
    }

    /// Map non-contiguous DMA pages into this VM's private kernel aperture (GPU RO).
    pub(crate) fn map_internal_ro_pages(&self, gva: u64, pages: &[u64]) -> Result {
        self.map_internal_pages_with_prot(gva, pages, PTE_GPU_SHARED_RO)
    }

    /// Map non-contiguous DMA pages into this VM's private kernel aperture (FW+GPU RW, non-global).
    pub(crate) fn map_internal_fw_pages(&self, gva: u64, pages: &[u64]) -> Result {
        self.map_internal_pages_with_prot(gva, pages, PTE_GPU_FW_SHARED_RW | PTE_NG)
    }

    /// Unmap internal driver VA ranges from this VM with one coalesced ASID TLBI
    /// and reclaim emptied L3 tables strictly after invalidation.
    pub(crate) fn unmap_internal_ranges(&self, ranges: &[(u64, u64)]) {
        let mut freed_l3: KVec<(*mut u8, u64)>;
        let mut any = false;
        let asid;
        {
            let mut g = self.inner.lock();
            asid = g.binding.asid();
            for &(va, size) in ranges {
                if size != 0 && g.pt.unmap_range(va, size) != 0 {
                    any = true;
                }
            }
            if any {
                shim::dsb_sy();
            }
            freed_l3 = g.pt.take_freed_pt();
        }
        if any || !freed_l3.is_empty() {
            self.tlbi_bound(asid);
        }
        self.free_reclaimed_l3(&mut freed_l3);
    }

    /// Map `pages` at `va` with `PTE_GPU_SHARED_RW`, refusing (`EINVAL`, nothing mapped) unless
    /// they lie inside `range`, the range teardown unmaps.
    fn map_within(pt: &mut PgTable, (r_va, r_size): (u64, u64), va: u64, pages: &[u64]) -> Result {
        let span = (pages.len() as u64)
            .checked_mul(PAGE_SIZE as u64)
            .ok_or(EINVAL)?;
        let end = va.checked_add(span).ok_or(EINVAL)?;
        if va < r_va || end > r_va.saturating_add(r_size) {
            return Err(EINVAL);
        }
        pt.map_fw_pages(va, pages, PTE_GPU_SHARED_RW)
    }

    fn unmap_classic_render_ranges(&self) {
        self.unmap_internal_ranges(&CLASSIC_RENDER_CLIENT_RANGES);
    }

    #[inline]
    pub(crate) fn status_page_ptr(&self) -> *mut uapi::drm_aurora_vm_status_page {
        self.status_vmap
            .addr
            .cast::<uapi::drm_aurora_vm_status_page>()
    }

    /// Whether the VM's status is no longer OK. That is permanent, as stock keeps a VM's
    /// recorded error for good (`VmStatus::record`, g17/status.rs:155-165) and refuses every
    /// later submission on it with EIO (g17/queue/mod.rs:757-759): the client sees a lost device
    /// and creates a new VM. Only the VM a fault or recovery names is faulted (`fw.rs`).
    #[inline]
    pub(crate) fn is_faulted(&self) -> bool {
        let ptr = self.status_page_ptr();
        // SAFETY: `status_vmap` is valid for the lifetime of `Vm`.
        let st = unsafe { core::ptr::read_volatile(&raw const (*ptr).status) };
        st != uapi::drm_aurora_vm_status_code_DRM_AURORA_VM_STATUS_OK
    }

    /// Check that a Classic render's attachment ranges (`[start, end)`), 128-byte granular, are
    /// mapped readable and writable, as stock checks them before firmware takes them
    /// (`check_attachments`, `SpanBatch`, g16/command.rs:933-963, 1074-1097): ENOENT where a
    /// span is not all mapped, else EACCES where a mapping lacks the access.
    pub(crate) fn check_attachments(&self, ranges: &[(u64, u64)]) -> Result {
        let rw = uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_READ
            | uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_WRITE;
        let g = self.inner.lock();
        for &(start, end) in ranges {
            if end > u64::MAX - 127 {
                return Err(EINVAL);
            }
            let first = start & !127;
            let last = (end + 127) & !127;
            if (last - first) / 128 > u64::from(u32::MAX) {
                return Err(EINVAL);
            }
            let mut denied = false;
            let mut va = first;
            while va < last {
                let (m_va, m) = g.mappings.find(va).ok_or(ENOENT)?;
                denied |= m.prot & rw != rw;
                va = m_va.saturating_add(m.size);
            }
            if denied {
                return Err(EACCES);
            }
        }
        Ok(())
    }

    /// Resolve a writable user GPU VA covering an 8-byte timestamp cell to `(bo, byte_offset)`.
    /// Resolve backing GEM object byte spans covered by a render's attachment VA intervals so
    /// same-VM aliases mapped at disjoint VAs still order (drm/asahi #5645).
    pub(crate) fn attachment_objects(&self, ranges: &[(u64, u64)]) -> ObjectSpans {
        let mut out = ObjectSpans::empty();
        if ranges.is_empty() {
            return out;
        }
        let mut g = self.inner.lock();
        for &(va_start, va_end) in ranges {
            if va_end <= va_start {
                continue;
            }
            g.mappings
                .for_each_overlapping(va_start, va_end - va_start, |m_va, m| {
                    let Some(bo) = m._bo.as_ref() else {
                        return;
                    };
                    let ov_start = va_start.max(m_va);
                    let ov_end = va_end.min(m_va.saturating_add(m.size));
                    if ov_end <= ov_start {
                        return;
                    }
                    let (obj_start, obj_end) = if m.single_page {
                        (m.bo_offset, m.bo_offset.saturating_add(PAGE_SIZE as u64))
                    } else {
                        (
                            m.bo_offset.saturating_add(ov_start - m_va),
                            m.bo_offset.saturating_add(ov_end - m_va),
                        )
                    };
                    out.push(bo.as_raw() as usize, obj_start, obj_end);
                });
        }
        out
    }

    pub(crate) fn lookup_bo_at_va(&self, va: u64) -> Option<(ARef<AuroraBo>, usize)> {
        let end = va.checked_add(8)?;
        let g = self.inner.lock();
        let (m_va, m) = g.mappings.find(va)?;
        if end > m_va.saturating_add(m.size)
            || (m.prot & uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_WRITE) == 0
        {
            return None;
        }
        let bo = m._bo.as_ref()?;
        if bo.userptr.is_some() {
            return None;
        }
        let bo_off = if m.single_page {
            let page_off = (va - m_va) & ((PAGE_SIZE as u64) - 1);
            if page_off + 8 > PAGE_SIZE as u64 {
                return None;
            }
            m.bo_offset.checked_add(page_off)?
        } else {
            m.bo_offset.checked_add(va - m_va)?
        };
        let off_usize = usize::try_from(bo_off).ok()?;
        if off_usize.checked_add(8)? <= bo.size() {
            return Some((bo.clone(), off_usize));
        }
        None
    }
}

#[pinned_drop]
impl PinnedDrop for Vm {
    fn drop(self: Pin<&mut Self>) {
        /* Set when firmware may still walk this address space: then the ASID, page tables and
         * scratch page are deliberately leaked instead of freed or reused. */
        let mut keep_address_space = false;
        if let Some(mut st) = self.classic_render_pipe.lock().take() {
            /* Unreachable: only a kick on an attached queue leases a pair, every queue holds
             * this VM, and the last queue to detach gives the pair back
             * (`release_classic_render`). Should it happen anyway, the pair's last job may still
             * run in this address space: the pair then stays out of use and the address space
             * alive rather than either being freed. */
            kernel::warn_on!(true);
            let drained = Self::classic_render_idle(&st);
            if drained {
                Self::retire_classic_render_slot(&mut st);
            } else {
                /* The registration outlives this VM's status page. */
                st.stamp_slot.detach_pages();
            }
            let VmClassicRenderState {
                fw, pipe, claim, ..
            } = st;
            if drained {
                if self
                    .classic_render_mapped_pair
                    .swap(u32::MAX, Ordering::AcqRel)
                    != u32::MAX
                {
                    self.unmap_classic_render_ranges();
                }
                fw.return_classic_render_pipe(pipe);
                drop(claim);
            } else {
                /* A VM cannot pin itself from its own drop: keep the pair out of use for good.
                 * The leaked pair never returns to the pool, so it keeps counting too. */
                keep_address_space = true;
                core::mem::forget(claim);
                let _ = KBox::into_raw(pipe);
            }
        }
        if let Some(_comp) = self.classic_compute_state.lock().take() {
            self.unmap_internal_ranges(&CLASSIC_COMPUTE_CLIENT_RANGES);
        }
        if let Some(scs) = self.classic_scs.lock().take() {
            self.unmap_classic_scs(scs.seeds);
        }
        if let Some(scs) = self.classic_scs_render.lock().take() {
            self.unmap_internal_ranges(&classic_scs_render_ranges(scs.seeds));
        }
        crate::shim::vma_revoke(self.status_bo.as_raw(), self.owner_file);
        let asid = self.inner.lock().binding.asid();
        if keep_address_space {
            kernel::pr_warn_once!(
                "drm_aurora: VM {} freed with GPU work still running; keeping its address space\n",
                self.id
            );
        } else if asid != 0
            && !self
                .uat
                .free_asid(asid, self.asid_fence.load(Ordering::Acquire))
        {
            /* The TTBAT entry still points at these page tables: they must outlive it. */
            kernel::pr_warn_once!(
                "drm_aurora: could not detach ASID {} from its page tables; keeping them\n",
                asid
            );
            keep_address_space = true;
        }
        if keep_address_space {
            self.uat.note_address_space_leaked();
            /* User BOs go away; anything still walking these tables sees only the scratch
             * page, which is kept along with the tables and the ASID. */
            self.evict_user_mappings_to_scratch();
            self.uat.note_vm_dropped();
            return;
        }
        shim::dma_free(
            self.raw_dev,
            PAGE_SIZE,
            self.scratch_page_cpu,
            self.scratch_page_dma,
        );
        // SAFETY: the ASID no longer points at the page tables and nothing else uses them.
        unsafe { ManuallyDrop::drop(&mut self.inner.lock().pt) };
        self.uat.note_vm_dropped();
    }
}
